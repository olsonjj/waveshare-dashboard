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
#include "ota_selfcheck.h"           // clean-run transition helper
#include "ota_wire.h"                // ota-line dispatcher + reply formatting
#include "push_framing.h"            // newline framing seam (pure, host-tested)
#include "push_contract.h"           // contract schema validation seam (pure)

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
 * policy, never the truncated contents; schema validity is the
 * contract seam's (push_contract.h) */
#define N_BUCKETS PUSH_CONTRACT_BUCKETS  /* dashboard_ui chart arrays */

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
 * only after push_contract_screen() accepts the full frame (schema,
 * types, array shapes, no hidden/trailing bytes). The OTA selfcheck
 * must key on THIS, not last_line_ms: a stream of malformed or
 * unknown-version lines keeps the link alive but proves nothing about
 * a pending image's data path, so it must not validate one. */
static uint32_t last_valid_screen_ms = 0;
/* Start of the CURRENT unbroken run of valid screen-state frames (0 =
 * empty): set on the first valid line after a link/streak reset, zeroed
 * by any rejected frame, oversized drop, or blank newline. This is the
 * "sustained" half of spec-ota story 23 — the selfcheck window measures
 * an UNBROKEN clean run, not merely a fresh last-valid timestamp. */
static uint32_t valid_run_start_ms = 0;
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
 * process_line (once per second). Returns true when the frame was a
 * recognized OTA op (routed, even if the receiver rejected the offer);
 * false means the frame was DROPPED (not an object / unknown op), which
 * breaks the screen clean run. Valid OTA frames are transparent to the
 * clean run; they neither start it nor advance last_valid_screen_ms. */
static bool handle_ota_line(JsonDocument& doc)
{
    JsonObjectConst ota = doc["ota"];
    if (ota.isNull()) return false;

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
        return false;
    }
    /* write failure deliberately ignored: silence trips the staleness
     * watchdog, whose reconnect carries the resume offset — self-heal */
    sock.write((const uint8_t*)reply, reply_len);
    return true;
}

static void process_line(char *line, size_t len)
{
    /* The screen parser and the OTA re-parse share one PSRAM-backed
     * document: screen-state parsing used to live here with this
     * allocator, and the strict validator must not move its per-line
     * allocations into internal RAM. */
    static PsramAllocator alloc;
    static JsonDocument doc(&alloc);

    push_screen_state_t state;
    push_contract_status_t st = push_contract_screen(line, len, &state, doc);
    if (st == PUSH_CONTRACT_OTA_LINE) {
        /* rare frame: re-parse for the ota member (NUL-free and fully
         * consumed by construction — push_contract validated the frame)
         * and route. A re-parse failure or a dropped/unknown OTA op
         * breaks the clean run; a recognized op is transparent to it. */
        doc.clear();
        DeserializationError err = deserializeJson(doc, line, len);
        if (err) {
            Serial.printf("[push] OTA line re-parse failed: %s\n", err.c_str());
            valid_run_start_ms = ota_selfcheck_clean_run_update(
                valid_run_start_ms, OTA_CLEAN_FRAME_BREAK, millis());
            return;
        }
        if (!handle_ota_line(doc)) {
            valid_run_start_ms = ota_selfcheck_clean_run_update(
                valid_run_start_ms, OTA_CLEAN_FRAME_BREAK, millis());
            return;
        }
        /* recognized OTA frames are transparent to the screen run */
        valid_run_start_ms = ota_selfcheck_clean_run_update(
            valid_run_start_ms, OTA_CLEAN_FRAME_TRANSPARENT, millis());
        return;
    }
    if (st != PUSH_CONTRACT_OK) {
        /* a frame that fails the contract is link liveness only — it
         * must NOT advance the OTA validity currency, and it breaks
         * the unbroken valid run (spec-ota story 23) */
        Serial.printf("[push] screen line rejected (%s) — dropped\n",
                      push_contract_status_text(st));
        valid_run_start_ms = ota_selfcheck_clean_run_update(
            valid_run_start_ms, OTA_CLEAN_FRAME_BREAK, millis());
        return;
    }

    /* the pushed epoch is the ONLY time source; nudge only on > 5 s
     * drift so the RTC isn't stomped mid-render every second */
    time_t epoch = (time_t)state.epoch;
    if (epoch > 0) {
        if ((time_t)llabs((long long)(time(nullptr) - epoch)) > 5) {
            struct timeval tv = { epoch, 0 };
            settimeofday(&tv, nullptr);
        }
    }

    char upd[16] = "--:--";
    if (epoch > 0) {
        struct tm tmv;
        localtime_r(&epoch, &tmv);
        strftime(upd, sizeof(upd), "%I:%M %p", &tmv);
    }

    /* The line is COMPLETE and contract-VALID: one v1 JSON object, no
     * trailing or hidden bytes, every screen member present and typed.
     * Only this advances the timestamp a pending-verify image is
     * validated against — and only an UNBROKEN run of these sustains
     * it (spec-ota story 23). */
    last_valid_screen_ms = millis();
    valid_run_start_ms = ota_selfcheck_clean_run_update(
        valid_run_start_ms, OTA_CLEAN_FRAME_VALID_SCREEN,
        last_valid_screen_ms);

    /* While a transfer is active the full-screen update view owns the
     * screen (spec-ota "Board UI"): lines still validate (staleness
     * watchdog + selfcheck currency) but the dashboard must not redraw
     * behind the view. */
    if (ota_receiver_progress(nullptr, nullptr)) return;

    if (esp_lv_adapter_lock(UI_LOCK_TIMEOUT) == ESP_OK) {
        dashboard_ui_set_solar(state.watts_now, state.wh_today,
                               state.watts_peak_today, state.wh_7day, upd);
        dashboard_ui_set_chart(state.kwh_15m);
        dashboard_ui_set_history(state.days_kwh, state.weeks_kwh);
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
                valid_run_start_ms = 0;        /* no clean run yet either */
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
                process_line(s_frame.line, s_frame.delivered);
                last_line_ms = millis();   /* complete frame: link alive */
                break;
            case PUSH_FRAMING_OVERSIZED:
                Serial.printf("[push] line over %u B dropped\n",
                              (unsigned)(PUSH_FRAMING_MAX_LINE - 1));
                last_line_ms = millis();   /* bytes prove the link, not validity */
                valid_run_start_ms = ota_selfcheck_clean_run_update(
                    valid_run_start_ms, OTA_CLEAN_FRAME_BREAK, millis());
                break;
            case PUSH_FRAMING_BLANK:
                last_line_ms = millis();
                valid_run_start_ms = ota_selfcheck_clean_run_update(
                    valid_run_start_ms, OTA_CLEAN_FRAME_BREAK, millis());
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
     * early-outs when idle. The selfcheck keys on valid-line currency
     * (last_valid_screen_ms) AND the unbroken clean run
     * (valid_run_start_ms), never on raw link liveness. */
    ota_board_transfer_tick();
    report_ota_view();
    ota_board_selfcheck_tick(state == LINKED, state_since_ms,
                             valid_run_start_ms, last_valid_screen_ms);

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
