/**
 * push_client.cpp — Wi-Fi + TCP socket client for the push architecture.
 *
 * Data flow:
 *   WiFi station (radio-quiet profile ported from the retired data layer)
 *     └─ tick() state machine:  WIFI_CONNECTING → WIFI_BACKOFF → …
 *          └─ once up: connect to PUSH_SERVER_HOST:PUSH_SERVER_PORT
 *               └─ read newline-delimited JSON lines (one per second)
 *                    └─ ArduinoJson → epoch (clock) + ScreenState fields
 *                       → dashboard_ui_set_solar()/_set_chart() (bounded lock)
 *
 * Radio budget: a ~1 s Wi-Fi connect at boot plus millisecond socket
 * receives — the quiet state already proven clean (GHOSTING_INVESTIGATION
 * §8, push-demo experiment). No TLS, no polling, no long radio pulls.
 */
#include "push_client.h"
#include "secrets.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <NetworkClient.h>
#include <WiFi.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <sys/time.h>
#include <time.h>
#include <stdlib.h>

#include "esp_lv_adapter_arduino.h"   // esp_lv_adapter_lock/unlock for UI updates
#include "dashboard_ui.h"
#include "fw_version.h"              // FW_VERSION_IDENT (generated pre-build)
#include "ota_board.h"               // pending-verify selfcheck pump
#include "ota_receiver.h"            // in-session resume state for hello
#include "ota_wire.h"                // ota-line dispatcher + reply formatting
#include "push_framing.h"            // newline framing seam (pure, host-tested)

/* ---------- constants ---------- */

/* backoff keeps the radio OFF between retries: the RGB refresh path
 * shares core 0 with the radio, so scan/handshake bursts must not
 * hammer it (retired data layer's rationale) */
static const uint32_t WIFI_CONNECT_TIMEOUT_MS = 10UL * 1000UL;
static const uint32_t backoff_s[] = {15, 45, 120, 300, 900, 1800};


static const uint32_t SOCK_RETRY_MS = 10UL * 1000UL;

/* Staleness watchdog: the contract is one line per second, so 15 s of
 * silence means a dead server or path. */
static const uint32_t STREAM_STALE_MS = 15UL * 1000UL;

/* Bounded LVGL lock for data->UI calls: a wedged LVGL task must never
 * freeze the data layer — skip/retry the UI update instead. */
static const TickType_t UI_LOCK_TIMEOUT = pdMS_TO_TICKS(5000);

/* one JSON line per second (server/src/contract.rs); oversized lines
 * are dropped whole — the framing seam (push_framing.h) owns that
 * policy, never the truncated contents */
#define N_BUCKETS 96

/* ---------- state ---------- */

enum PushState {
    WIFI_DISABLED,     /* no credentials in secrets.h */
    WIFI_CONNECTING,   /* radio up, awaiting IP */
    WIFI_BACKOFF,      /* radio OFF, waiting to retry */
    SOCK_TRYING,       /* Wi-Fi up, socket down, retrying every 10 s */
    LINKED,            /* socket open, reading the 1 s push stream */
};

static PushState state = WIFI_CONNECTING;
static bool boot_grace = true;   /* only the FIRST handshake is "don't
                                  * alarm"; later ones are real outages */
static uint32_t state_since_ms = 0;
static uint32_t next_action_ms = 0;   /* backoff expiry / socket retry */
static uint32_t wifi_fail_count = 0;
static NetworkClient sock;
static push_line_frame_t s_frame;   /* newline framing: oversized lines are
                                     * dropped whole, never truncated (see
                                     * push_framing.h + test_push_framing) */
/* Last complete line of ANY kind (even an oversized drop): proves the
 * link is alive, nothing more. Feeds the staleness watchdog. */
static uint32_t last_line_ms = 0;
/* Last contract-VALID v1 screen-state line, advanced by process_line
 * only after full deserialization + the "v":1 check pass. The OTA
 * selfcheck must key on THIS, not last_line_ms: a stream of malformed
 * or unknown-version lines keeps the link alive but proves nothing
 * about a pending image's data path, so it must not validate one. */
static uint32_t last_valid_screen_ms = 0;
/* Cached endpoint "ip:port" of the LINKED socket, owned by the tick
 * (loop task): a UI-task remoteIP() probe would race the tick's
 * sock.stop()/connect(). Cleared whenever the state machine is not
 * LINKED; written only at link time. */
static char endpoint_cache[24] = "";

static void enter_state(PushState s)
{
    state = s;
    state_since_ms = millis();
}

static uint32_t backoff_delay(void)
{
    uint32_t i = wifi_fail_count > 0 ? wifi_fail_count - 1 : 0;
    if (i >= sizeof(backoff_s) / sizeof(backoff_s[0]))
        i = sizeof(backoff_s) / sizeof(backoff_s[0]) - 1;
    return backoff_s[i] * 1000UL;
}

static void radio_off(void)
{
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
}

static void radio_up_and_connect(void)
{
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);          /* power save perturbed the panel */
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    enter_state(WIFI_CONNECTING);
}

/* ---------- push line handling ---------- */

/* First-ever board TRANSMIT (spec-ota): the build identity, plus
 * ota_resume while a transfer is in flight (see ota_receiver.h). A
 * legacy server simply never reads the socket. */
static void send_hello(void)
{
    const char* resume_fw = nullptr;
    uint32_t resume_offset = 0;
    if (ota_receiver_resume(&resume_fw, &resume_offset)) {
        sock.printf("{\"v\":1,\"hello\":{\"fw\":\"%s\",\"ota_resume\":{\"fw\":\"%s\",\"offset\":%lu}}}\n",
                    FW_VERSION_IDENT, resume_fw, (unsigned long)resume_offset);
    } else {
        sock.printf("{\"v\":1,\"hello\":{\"fw\":\"%s\"}}\n", FW_VERSION_IDENT);
    }
}

/* JSON document from PSRAM (~45 KB internal free; static, reused per
 * line rather than alloc/free each second). */
class PsramAllocator : public ArduinoJson::Allocator {
public:
    void* allocate(size_t n) override
    {
        return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    void deallocate(void* p) override { heap_caps_free(p); }
    void* reallocate(void* p, size_t n) override
    {
        return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
};

/* ---------- OTA line routing (spec-ota wire shapes) ---------- */

/* route one parsed "ota" object through ota_wire.cpp and send the reply
 * back on the same socket; idle board cost is only the key probe in
 * process_line (once per second) */
static void handle_ota_line(JsonDocument& doc)
{
    JsonObjectConst ota = doc["ota"];
    if (ota.isNull()) return;

    OtaWireMsg msg = {};   /* zero fields = null fw/b64/sha; the receiver
                            * rejects a malformed op explicitly */
    msg.op = ota["op"] | (const char*)nullptr;
    msg.fw = ota["fw"] | (const char*)nullptr;
    msg.size = ota["size"] | 0u;
    msg.sha256 = ota["sha256"] | (const char*)nullptr;
    msg.offset = ota["offset"] | 0u;
    msg.b64 = ota["b64"] | (const char*)nullptr;

    char reply[OTA_WIRE_REPLY_MAX];
    size_t reply_len = 0;
    if (!ota_wire_route(&msg, reply, sizeof(reply), &reply_len)) {
        Serial.printf("[push] unknown ota op '%s' — line dropped\n",
                      msg.op ? msg.op : "(none)");
        return;
    }
    /* write failure deliberately ignored: silence trips the staleness
     * watchdog, whose reconnect carries the resume offset — self-heal */
    sock.write((const uint8_t*)reply, reply_len);
}

static void process_line(char *line)
{
    static PsramAllocator alloc;
    static JsonDocument doc(&alloc);
    doc.clear();
    DeserializationError err = deserializeJson(doc, line);
    if (err) {
        /* JSON parse failure, unknown contract version, or a malformed
         * ota op return below — none of them count as a valid
         * screen-state frame for OTA self-validation */
        Serial.printf("[push] JSON parse failed: %s\n", err.c_str());
        return;
    }
    if ((doc["v"] | 0u) != 1u) {
        Serial.println("[push] unknown contract version - line dropped");
        return;
    }

    /* ota lines are routed before screen-state handling: an ota line
     * carries no screen fields, so fall-through would zero the dashboard */
    if (!doc["ota"].isNull()) {
        handle_ota_line(doc);
        return;
    }

    /* the pushed epoch is the ONLY time source; nudge only on > 5 s
     * drift so the RTC isn't stomped mid-render every second */
    time_t epoch = doc["epoch"] | (time_t)0;
    if (epoch > 0) {
        if ((time_t)llabs((long long)(time(nullptr) - epoch)) > 5) {
            struct timeval tv = { epoch, 0 };
            settimeofday(&tv, nullptr);
        }
    }

    /* the line is COMPLETE — a dropped line costs one second, nothing more */
    uint32_t watts_now = doc["watts_now"] | 0u;
    uint32_t wh_today = doc["wh_today"] | 0u;
    uint32_t peak = doc["watts_peak_today"] | 0u;
    uint32_t wh_7day = doc["wh_7day"] | 0u;

    float kwh[N_BUCKETS];
    for (int i = 0; i < N_BUCKETS; i++) kwh[i] = -1.0f;   /* -1 = no bar */
    JsonArrayConst arr = doc["kwh_15m"];
    if (!arr.isNull()) {
        int n = arr.size() < N_BUCKETS ? (int)arr.size() : N_BUCKETS;
        for (int i = 0; i < n; i++) {
            kwh[i] = arr[i] | (-1.0f);
        }
    }

    /* history windows: trailing 30 days / 26 Mon-Sun weeks; -1.0 = not
     * recorded (renders as an empty gap, never a 0.0 kWh bar) */
    static const int N_HIST_DAYS = 30;
    static const int N_HIST_WEEKS = 26;
    float hist_days[N_HIST_DAYS], hist_weeks[N_HIST_WEEKS];
    for (int i = 0; i < N_HIST_DAYS; i++) hist_days[i] = -1.0f;
    for (int i = 0; i < N_HIST_WEEKS; i++) hist_weeks[i] = -1.0f;
    JsonArrayConst hdays = doc["history_days_kwh"];
    if (!hdays.isNull()) {
        int n = hdays.size() < N_HIST_DAYS ? (int)hdays.size() : N_HIST_DAYS;
        for (int i = 0; i < n; i++) hist_days[i] = hdays[i] | (-1.0f);
    }
    JsonArrayConst hwks = doc["history_weeks_kwh"];
    if (!hwks.isNull()) {
        int n = hwks.size() < N_HIST_WEEKS ? (int)hwks.size() : N_HIST_WEEKS;
        for (int i = 0; i < n; i++) hist_weeks[i] = hwks[i] | (-1.0f);
    }

    /* The line is COMPLETE and contract-VALID (v1 screen state, fully
     * deserialized). Only this — never a merely complete frame, never
     * a truncated drop — advances the timestamp a pending-verify image
     * is validated against. */
    last_valid_screen_ms = millis();

    char upd[16] = "--:--";
    if (epoch > 0) {
        struct tm tmv;
        localtime_r(&epoch, &tmv);
        strftime(upd, sizeof(upd), "%I:%M %p", &tmv);
    }

    /* While a transfer is active the full-screen update view owns the
     * screen (spec-ota "Board UI"): lines still parse (staleness
     * watchdog) but the dashboard must not redraw behind the view. */
    if (ota_receiver_progress(nullptr, nullptr)) return;

    if (esp_lv_adapter_lock(UI_LOCK_TIMEOUT) == ESP_OK) {
        dashboard_ui_set_solar(watts_now, wh_today, peak, wh_7day, upd);
        dashboard_ui_set_chart(kwh);
        dashboard_ui_set_history(hist_days, hist_weeks);
        esp_lv_adapter_unlock();
    } else {
        Serial.println("[push] ui lock TIMEOUT - update skipped");
    }
}

/* ---------- link-state reporting (header NETWORK LOST pill) ---------- */

/* Mirror link transitions to the UI, edge-triggered.
 *
 * Retry contract: link_reported is committed only after the UI update
 * succeeds; a lock timeout leaves the edge unconsumed, retried next tick.
 *
 * boot_grace covers only the first handshake at boot; later drop-re-
 * connect cycles are real outages and alarm through the whole retry
 * cycle. */
static bool link_reported = true;

static void report_link(bool up)
{
    if (up == link_reported) return;
    if (esp_lv_adapter_lock(UI_LOCK_TIMEOUT) != ESP_OK) {
        Serial.println("[push] ui lock TIMEOUT - link pill update retried next tick");
        return;   /* edge NOT consumed — retry on the next tick */
    }
    dashboard_ui_set_link(up);
    esp_lv_adapter_unlock();
    link_reported = up;
}

/* OTA update view: same edge-triggered, bounded-lock contract;
 * state/percent probed fresh from the receiver each tick, lock timeout
 * retried next tick (the view can never lag an edge). */
static int ota_view_reported = DASH_OTA_VIEW_OFF;
static uint8_t ota_view_pct_reported = 0;

static void report_ota_view(void)
{
    uint32_t received = 0, size = 0;
    bool active = ota_receiver_progress(&received, &size);
    const char* fw = nullptr;
    if (active) ota_receiver_resume(&fw, nullptr);
    int want = active ? DASH_OTA_VIEW_ACTIVE : DASH_OTA_VIEW_OFF;
    uint8_t pct = 0;
    if (active && size > 0)
        pct = (uint8_t)(received >= size ? 100 : received * 100 / size);
    if (want == ota_view_reported && pct == ota_view_pct_reported) return;
    if (esp_lv_adapter_lock(UI_LOCK_TIMEOUT) != ESP_OK) {
        Serial.println("[push] ui lock TIMEOUT - ota view update retried next tick");
        return;
    }
    dashboard_ui_set_ota_view(want, pct, fw);
    esp_lv_adapter_unlock();
    ota_view_reported = want;
    ota_view_pct_reported = pct;
}

/* ---------- public API ---------- */

void push_client_init(void)
{
    if (strlen(WIFI_SSID) == 0 || strlen(WIFI_PASS) == 0) {
        Serial.println("[push] no WiFi credentials in secrets.h — push client disabled");
        enter_state(WIFI_DISABLED);
        return;
    }

    /* mute chatty radio-driver logs (our own [push] prints unaffected) */
    esp_log_level_set("wifi", ESP_LOG_NONE);
    esp_log_level_set("wifi_init", ESP_LOG_NONE);
    esp_log_level_set("phy", ESP_LOG_NONE);

    WiFi.mode(WIFI_STA);               /* station only */
    WiFi.setAutoReconnect(false);      /* we schedule reconnects ourselves */
    WiFi.setSleep(false);

    WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
        Serial.printf("[push] WiFi connected, IP: %s\n",
                      WiFi.localIP().toString().c_str());
    }, WiFiEvent_t::ARDUINO_EVENT_WIFI_STA_GOT_IP);

    Serial.printf("[push] connecting to \"%s\", push server %s:%u...\n",
                  WIFI_SSID, PUSH_SERVER_HOST, (unsigned)PUSH_SERVER_PORT);
    radio_up_and_connect();
}

void push_client_tick(void)
{
    /* endpoint cache lifecycle: only the LINKED state keeps it */
    if (state != LINKED && endpoint_cache[0] != '\0') endpoint_cache[0] = '\0';

    switch (state) {
    case WIFI_DISABLED:
        break;

    case WIFI_CONNECTING:
        if (WiFi.status() == WL_CONNECTED) {
            wifi_fail_count = 0;
            boot_grace = false;
            enter_state(SOCK_TRYING);
            next_action_ms = millis();
        } else if (millis() - state_since_ms > WIFI_CONNECT_TIMEOUT_MS) {
            wifi_fail_count++;
            boot_grace = false;
            uint32_t wait = backoff_delay();
            Serial.printf("[push] WiFi connect attempt %lu failed — retry in %lu s\n",
                          (unsigned long)wifi_fail_count, (unsigned long)(wait / 1000));
            radio_off();
            next_action_ms = millis() + wait;
            state = WIFI_BACKOFF;
            state_since_ms = millis();
        }
        break;

    case WIFI_BACKOFF:
        if ((int32_t)(millis() - next_action_ms) >= 0) {
            Serial.println("[push] retrying WiFi...");
            radio_up_and_connect();
        }
        break;

    case SOCK_TRYING:
        if (WiFi.status() != WL_CONNECTED) {
            sock.stop();
            radio_up_and_connect();
            break;
        }
        if ((int32_t)(millis() - next_action_ms) >= 0) {
            Serial.println("[push] connecting to push server...");
            if (sock.connect(PUSH_SERVER_HOST, PUSH_SERVER_PORT)) {
                Serial.println("[push] linked — reading 1 s push stream");
                send_hello();   /* every (re)connect announces the build */
                push_framing_reset(&s_frame);
                last_line_ms = millis();       /* link-liveness grace period */
                last_valid_screen_ms = 0;      /* nothing proven this link */
                snprintf(endpoint_cache, sizeof(endpoint_cache), "%s:%u",
                         sock.remoteIP().toString().c_str(),
                         (unsigned)PUSH_SERVER_PORT);
                enter_state(LINKED);
            } else {
                next_action_ms = millis() + SOCK_RETRY_MS;
            }
        }
        break;

    case LINKED:
        if (WiFi.status() != WL_CONNECTED || !sock.connected()) {
            Serial.println("[push] stream lost — retrying");
            sock.stop();
            enter_state(SOCK_TRYING);
            next_action_ms = millis() + SOCK_RETRY_MS;
            break;
        }
        /* half-open detection: silence = dead server or dropped path */
        if (millis() - last_line_ms > STREAM_STALE_MS) {
            Serial.println("[push] stream stale (no line in 15 s) — reconnecting");
            sock.stop();
            enter_state(SOCK_TRYING);
            next_action_ms = millis();   /* reconnect immediately */
            break;
        }
        /* millisecond-scale: drain whatever has arrived since last tick */
        while (sock.available() > 0) {
            int c = sock.read();
            if (c < 0) break;
            switch (push_framing_feed(&s_frame, (uint8_t)c)) {
            case PUSH_FRAMING_LINE:
                process_line(s_frame.line);
                last_line_ms = millis();   /* complete frame: link alive */
                break;
            case PUSH_FRAMING_OVERSIZED:
                Serial.printf("[push] line over %u B dropped\n",
                              (unsigned)(PUSH_FRAMING_MAX_LINE - 1));
                last_line_ms = millis();   /* bytes prove the link, not validity */
                break;
            case PUSH_FRAMING_BLANK:
                last_line_ms = millis();
                break;
            default:
                break;
            }
        }
        break;
    }

    /* reflect link health on the header pill */
    report_link(state == LINKED || (state == WIFI_CONNECTING && boot_grace));

    /* OTA pumps: stall clock first (its abort drops the update view on
     * this same pass), then the view, then the selfcheck — all RAM-flag
     * early-outs when idle. The selfcheck keys on the last VALID
     * screen-state line, never on raw link liveness. */
    ota_board_transfer_tick();
    report_ota_view();
    ota_board_selfcheck_tick(state == LINKED, state_since_ms, last_valid_screen_ms);

    /* reboot flag from the receiver's seam, after the done status went out */
    ota_board_reboot_pump();
}

/* ---------- link diagnostics accessors (SYSTEM tab) ---------- */

bool push_client_linked(void)
{
    return state == LINKED;
}

uint32_t push_client_last_line_age_s(void)
{
    if (last_line_ms == 0) return 0xFFFFu;   /* no line yet this boot */
    return (millis() - last_line_ms) / 1000UL;
}

void push_client_endpoint(char *out, size_t out_len)
{
    if (out == nullptr || out_len == 0) return;
    snprintf(out, out_len, "%s", endpoint_cache);
}
