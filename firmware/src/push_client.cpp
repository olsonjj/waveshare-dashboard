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

/* ---------- constants ---------- */

/* Wi-Fi connect timeout; failed attempts back off with the radio OFF
 * (same rationale and ladder as the retired data layer: the RGB refresh
 * path shares core 0 with the radio, so scan/handshake bursts must not
 * hammer it). */
static const uint32_t WIFI_CONNECT_TIMEOUT_MS = 10UL * 1000UL;
static const uint32_t backoff_s[] = {15, 45, 120, 300, 900, 1800};

/* Socket reconnect cadence (plain LAN TCP connect: milliseconds of radio). */
static const uint32_t SOCK_RETRY_MS = 10UL * 1000UL;

/* Staleness watchdog: the contract guarantees one line per second, so 15 s
 * of silence means the server died without a FIN/RST (or the path dropped). */
static const uint32_t STREAM_STALE_MS = 15UL * 1000UL;

/* Bounded LVGL lock for data->UI calls: a wedged LVGL task must never
 * freeze the data layer — skip/retry the UI update instead. */
static const TickType_t UI_LOCK_TIMEOUT = pdMS_TO_TICKS(5000);

/* Push contract (server/src/contract.rs): one JSON line per second.
 * 96 float buckets + scalar fields comfortably fit; oversized lines are
 * dropped and logged rather than corrupting the next one. */
#define N_BUCKETS 96
static const size_t LINE_BUF_LEN = 4096;   /* hist arrays: ~1.1-1.4 KB lines */

/* ---------- state ---------- */

enum PushState {
    WIFI_DISABLED,     /* no credentials in secrets.h */
    WIFI_CONNECTING,   /* radio up, awaiting IP */
    WIFI_BACKOFF,      /* radio OFF, waiting to retry */
    SOCK_TRYING,       /* Wi-Fi up, socket down, retrying every 10 s */
    LINKED,            /* socket open, reading the 1 s push stream */
};

static PushState state = WIFI_CONNECTING;
static bool boot_grace = true;   /* only the FIRST Wi-Fi handshake counts as
                                  * "in progress, don't alarm" (boot); mid-run
                                  * handshakes after a drop are a real outage */
static uint32_t state_since_ms = 0;
static uint32_t next_action_ms = 0;   /* backoff expiry / socket retry */
static uint32_t wifi_fail_count = 0;
static NetworkClient sock;
static char line_buf[LINE_BUF_LEN];
static size_t line_len = 0;
static uint32_t last_line_ms = 0;   /* last complete line (staleness watchdog) */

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
    WiFi.setSleep(false);          /* beacon-wake power save perturbed the panel */
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    enter_state(WIFI_CONNECTING);
}

/* ---------- push line handling ---------- */

/* First-ever board TRANSMIT (spec-ota wire shapes): announce the build
 * identity immediately on connect so the server can compare exact
 * strings and decide on an offer. ota_resume appears only while an
 * in-session transfer is still in flight (RAM-only state in the pure
 * receiver, reported to the server so a mid-transfer socket drop picks
 * up from the received offset instead of byte zero). Hello-less servers
 * are unharmed: a legacy server never reads the socket. */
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

/* The push payload is ~900 B; parsing it on the internal heap adds churn
 * to a pool that runs at ~45 KB free, so the JSON document allocates from
 * PSRAM instead (~5.8 MB free — see GHOSTING_INVESTIGATION §8 telemetry).
 * The document is static and cleared per line, so the pool is reused
 * instead of alloc/free every second. */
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

/* One parsed "ota" object, routed through the pure dispatcher
 * (ota_wire.cpp) to the receiver, with the reply line (ota_ack /
 * ota_status) sent straight back on the same socket.
 *
 * Radio-quiet: this is the ONLY per-line OTA cost and it exists only
 * while chunks are actually flowing — a board with no transfer in
 * progress never reaches this code (the single ArduinoJson key probe
 * below in process_line is the entire idle cost, once per second).
 * No per-second work was added anywhere for OTA. */
static void handle_ota_line(JsonDocument& doc)
{
    JsonObjectConst ota = doc["ota"];
    if (ota.isNull()) return;   /* defensive: process_line checked this */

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
    /* reply write result deliberately ignored: a failed write stalls the
     * server's ack window, the stream goes silent, and the staleness
     * watchdog reconnects with the resume offset — the transfer
     * self-heals instead of needing a reply retry path here */
    sock.write((const uint8_t*)reply, reply_len);
}

static void process_line(char *line)
{
    static PsramAllocator alloc;
    static JsonDocument doc(&alloc);
    doc.clear();
    DeserializationError err = deserializeJson(doc, line);
    if (err) {
        Serial.printf("[push] JSON parse failed: %s\n", err.c_str());
        return;
    }
    if ((doc["v"] | 0u) != 1u) {
        Serial.println("[push] unknown contract version - line dropped");
        return;
    }

    /* OTA lines ride the same socket (spec-ota) and are routed BEFORE
     * the screen-state handling: an ota line carries no screen fields,
     * so falling through would zero the dashboard once per chunk. The
     * probe is one key lookup on the already-parsed document. */
    if (!doc["ota"].isNull()) {
        handle_ota_line(doc);
        return;
    }

    /* clock: the pushed epoch is the ONLY time source (no build-stamp
     * seed, no SNTP — both are retired). Only nudge when drift > 5 s so
     * the RTC isn't stomped mid-render every second. */
    time_t epoch = doc["epoch"] | (time_t)0;
    if (epoch > 0) {
        if ((time_t)llabs((long long)(time(nullptr) - epoch)) > 5) {
            struct timeval tv = { epoch, 0 };
            settimeofday(&tv, nullptr);
        }
    }

    /* screen state: the line is COMPLETE — nothing is merged or carried
     * across lines, so a dropped line costs one second of freshness. */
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

    /* "last updated" pill: when this line was pushed (local wall time) */
    char upd[16] = "--:--";
    if (epoch > 0) {
        struct tm tmv;
        localtime_r(&epoch, &tmv);
        strftime(upd, sizeof(upd), "%I:%M %p", &tmv);
    }

    /* bounded lock: a wedged LVGL task must never freeze the data layer —
     * skip the UI update this second instead of waiting forever.
     *
     * While a transfer is in progress the full-screen update view owns
     * the screen (spec-ota "Board UI", amended 2026-11-28): the lines
     * still parse — they feed the staleness watchdog, and chunk lines
     * refresh it too — but the live dashboard must not redraw behind
     * the view. The new image's boot re-seeds the dashboard from the
     * live stream; a reject ends the view and normal updates resume. */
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

/* feed one byte; a complete line is processed immediately */
static void feed_byte(uint8_t c)
{
    if (c == '\n') {
        /* an oversized line has been incrementing line_len PAST the
         * buffer while eating bytes; clamp before the NUL write so it
         * stays in bounds (the truncated line is dropped by the length
         * check below anyway — the parser never sees it) */
        if (line_len > LINE_BUF_LEN - 1) line_len = LINE_BUF_LEN - 1;
        if (line_len > 0 && line_buf[line_len - 1] == '\r') line_len--;
        line_buf[line_len] = '\0';
        if (line_len > 0) process_line(line_buf);
        last_line_ms = millis();   /* any complete line proves the stream is alive */
        line_len = 0;
        return;
    }
    if (line_len >= LINE_BUF_LEN - 1) {          /* oversized: drop the line */
        if (line_len == LINE_BUF_LEN - 1)
            Serial.printf("[push] line over %u B dropped\n",
                          (unsigned)(LINE_BUF_LEN - 1));
        line_len++;                              /* keep eating until '\n' */
        return;
    }
    line_buf[line_len++] = (char)c;
}

/* ---------- link-state reporting (header NETWORK LOST pill) ---------- */

/* Mirror link transitions to the UI, edge-triggered: one bounded-lock UI
 * call per transition, nothing per-second.
 *
 * Retry contract: link_reported is committed only AFTER the UI update
 * succeeds. If the 5 s lock times out the edge is not consumed, so the
 * next ~100 ms tick retries — a "lost" transition can never be dropped.
 *
 * WIFI_CONNECTING is reported as up only while boot_grace is set (the
 * first Wi-Fi handshake, i.e. at boot): a normal boot passes through it
 * in ~1 s before SOCK_TRYING, so the pill doesn't flash at boot.
 * boot_grace clears on the first handshake COMPLETING (entering
 * SOCK_TRYING) or the first handshake FAILING (the 10 s connect timeout
 * → WIFI_BACKOFF), either way reporting lost — later handshakes after a
 * mid-run drop are outages and alarm through the whole retry cycle.
 * Any other non-LINKED state (socket refused, stream dropped/stale, no
 * credentials) reports lost. */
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

/* OTA update view: same edge-triggered, bounded-lock contract as
 * report_link. The desired state is probed fresh from the receiver
 * each tick (a RAM-flag compare when idle) so BOTH the transfer edges
 * and the percent changes flow through here — the ota line handler
 * above carries zero UI work, and a lock timeout re-drives the
 * transition on the next tick (the view can never lag an edge). */
static int ota_view_reported = DASH_OTA_VIEW_OFF;
static uint8_t ota_view_pct_reported = 0;

static void report_ota_view(void)
{
    uint32_t received = 0, size = 0;
    bool active = ota_receiver_progress(&received, &size);
    const char* fw = nullptr;   /* the incoming release identity for the view title */
    if (active) ota_receiver_resume(&fw, nullptr);
    int want = active ? DASH_OTA_VIEW_ACTIVE : DASH_OTA_VIEW_OFF;
    uint8_t pct = 0;
    if (active && size > 0)
        pct = (uint8_t)(received >= size ? 100 : received * 100 / size);
    if (want == ota_view_reported && pct == ota_view_pct_reported) return;
    if (esp_lv_adapter_lock(UI_LOCK_TIMEOUT) != ESP_OK) {
        Serial.println("[push] ui lock TIMEOUT - ota view update retried next tick");
        return;   /* edge NOT consumed — retry on the next tick */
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
    WiFi.setAutoReconnect(false);      /* driver-level retry starves the panel
                                        * path; we schedule reconnects instead */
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
    switch (state) {
    case WIFI_DISABLED:
        break;

    case WIFI_CONNECTING:
        if (WiFi.status() == WL_CONNECTED) {
            wifi_fail_count = 0;
            boot_grace = false;   /* first handshake completed — later ones alarm */
            enter_state(SOCK_TRYING);
            next_action_ms = millis();          /* first connect attempt now */
        } else if (millis() - state_since_ms > WIFI_CONNECT_TIMEOUT_MS) {
            wifi_fail_count++;
            boot_grace = false;   /* a FAILED handshake also ends the boot grace,
                                   * so later handshakes alarm during backoff→retry */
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
        if (WiFi.status() != WL_CONNECTED) {    /* link dropped */
            sock.stop();
            radio_up_and_connect();             /* CONNECTING's timeout applies backoff */
            break;
        }
        if ((int32_t)(millis() - next_action_ms) >= 0) {
            Serial.println("[push] connecting to push server...");
            if (sock.connect(PUSH_SERVER_HOST, PUSH_SERVER_PORT)) {
                Serial.println("[push] linked — reading 1 s push stream");
                send_hello();   /* every (re)connect announces the build */
                line_len = 0;
                last_line_ms = millis();   /* grace period starts now */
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
        /* half-open detection: the contract guarantees a line every second,
         * so silence means the server died without a FIN/RST (or the path
         * dropped while WiFi stays associated) — connected() stays true and
         * available() returns 0 forever otherwise. */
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
            feed_byte((uint8_t)c);
        }
        break;
    }

    /* every exit path: reflect link health on the header pill (LINKED is
     * up; the first boot handshake is tolerated; everything else alarms) */
    report_link(state == LINKED || (state == WIFI_CONNECTING && boot_grace));

    /* OTA: pump the transfer-inactivity clock FIRST (a stall abort is
     * terminal: the receiver goes idle this instant, and the view
     * sampling right below drops the update view on this same pass —
     * the incident's symptom was that view never leaving), reconcile
     * the update view's state/percent (a no-op compare when idle), then
     * pump the pending-verify self-validation — each a RAM-flag early-out
     * on every idle tick; never any radio or UI work. */
    ota_board_transfer_tick();
    report_ota_view();
    ota_board_selfcheck_tick(state == LINKED, state_since_ms, last_line_ms);

    /* a verified complete leaves the reboot flagged by the receiver's
     * seam: run it now — after the done status line above has gone out */
    ota_board_reboot_pump();
}
