/**
 * ota_board.cpp — board-only OTA glue (see ota_board.h). Everything here
 * is a thin adapter over an injected seam; the decisions live in the
 * pure modules (ota_receiver, ota_selfcheck, ota_wire) and are pinned by
 * the native Unity harness. The on-hardware behaviors — PSRAM staging,
 * the flash commit, mark-valid, reboot — are exercised by
 * docs/OTA_VALIDATION.md.
 *
 * Radio-quiet: nothing in this file runs per-second. The selfcheck tick
 * early-outs on a RAM flag, and the staging/sha/reboot adapters only
 * run while an OTA transfer is actually flowing (the commit is the one
 * deliberate, bounded exception — see PsramStagingSink::commit).
 */
#include "ota_board.h"

#include <Arduino.h>
#include <Update.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <mbedtls/sha256.h>

#include "dashboard_ui.h"
#include "esp_display_panel.hpp"
#include "esp_lv_adapter_arduino.h"
#include "ota_receiver.h"
#include "ota_selfcheck.h"

/* ---------- staging sink: PSRAM during the transfer, ONE flash pass
 * at the end (ticket 05) ---------- */

/* PSRAM headroom that must survive a `begin`: with the dashboard live,
 * §8 telemetry (GHOSTING_INVESTIGATION) measured ~5.8 MB of 8 MB free
 * (framebuffers ~2.25 MB, LVGL pool + WiFi already resident, zero
 * fragmentation across 9 h). Requiring 1 MB to stay free keeps the
 * update view rendering cleanly through the whole transfer with an
 * order of magnitude margin over everything transient LVGL/ArduinoJson
 * ever allocates there (KBs), while still leaving ~4.8 MB — far more
 * than the ~2 MB images and the 6.25 MB slot ever demand. A reboot
 * mid-transfer discards the buffer like every other OTA state (RAM-only
 * by design); the margin only has to hold within a session. */
static const size_t PSRAM_HEADROOM_BYTES = 1UL * 1024UL * 1024UL;

/* The board's install-phase UX helpers (used by the sink's commit):
 * backlight off before the flash pass, back on after. */
static esp_panel::drivers::Backlight* s_backlight = nullptr;

void ota_board_set_backlight(esp_panel::drivers::Backlight* backlight)
{
    s_backlight = backlight;
}

/* Blank / restore the panel for the commit's duration. Primary path:
 * the board lib's backlight driver (a switch through the CH422G IO
 * expander — an I2C write, milliseconds, and the reboot's panel init
 * re-enables it anyway). Fallback: a full-screen opaque black overlay
 * (a board built without backlight support), which needs one LVGL
 * render pass to flush before the flash erases start. The commit's
 * bus contention (~950 sector erases, 40-60 s) is thereby never
 * visible — the transfer phase stays radio-receive-only. */
static void panel_dark(bool dark)
{
    if (s_backlight != nullptr) {
        if (dark) {
            s_backlight->off();
        } else {
            s_backlight->on();
        }
        return;
    }
    if (esp_lv_adapter_lock(pdMS_TO_TICKS(5000)) == ESP_OK) {
        dashboard_ui_set_screen_blank(dark);
        esp_lv_adapter_unlock();
        /* the overlay is applied by LVGL's own task; one coalesce
         * period is enough for it to render + flush the black frame
         * before the flash pass begins (the backlight path needs no
         * wait — no frame has to be rendered to be invisible) */
        if (dark) delay(1500);
    }
}

/* PSRAM-backed staging sink: the whole image accumulates in one
 * heap_caps SPIRAM allocation during the transfer (hashing as it
 * goes, via the receiver's separate SHA seam); commit() is the ONE
 * flash pass — Update.begin + write-all + end(true) — after the
 * receiver has verified the staged bytes' SHA-256 against the offer.
 * Update.end(true) runs the core's own image validation (magic byte +
 * hash) as defense in depth before the bootable flag is set. */
class PsramStagingSink : public OtaStagingSink {
public:
    size_t capacity() const override
    {
        /* the smaller of what PSRAM can hold above the headroom margin
         * and the inactive OTA slot (queried WITHOUT opening the Update
         * handle — this runs at offer time, before anything is staged) */
        const esp_partition_t* part =
            esp_ota_get_next_update_partition(nullptr);
        const size_t slot = (part != nullptr) ? part->size : 0;
        const size_t free_psram =
            heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        const size_t stagable = (free_psram > PSRAM_HEADROOM_BYTES)
                                    ? free_psram - PSRAM_HEADROOM_BYTES
                                    : 0;
        if (slot == 0) return stagable;
        return (stagable < slot) ? stagable : slot;
    }

    bool begin(size_t image_size) override
    {
        if (image_size > capacity()) return false;
        free_buffer();
        buf_ = (uint8_t*)heap_caps_malloc(image_size,
                                          MALLOC_CAP_SPIRAM |
                                              MALLOC_CAP_8BIT);
        size_ = image_size;
        used_ = 0;
        return buf_ != nullptr;
    }

    bool store(const uint8_t* data, size_t len) override
    {
        if (buf_ == nullptr || used_ + len > size_) return false;
        memcpy(buf_ + used_, data, len);
        used_ += len;
        return true;
    }

    bool commit() override
    {
        if (buf_ == nullptr || used_ != size_) return false;

        /* Install-phase UX (spec-ota "Board UI", ticket 05): render the
         * "Installing…" state BEFORE the panel goes dark — the view is
         * buffered like every dashboard change and only applied by the
         * 1 Hz coalesce timer, so give it a beat to apply + render one
         * full frame, then blank, then write. The reboot restores the
         * screen; a commit failure restores it here (the update view
         * ends and the dashboard returns — the firmware never rebooted). */
        if (esp_lv_adapter_lock(pdMS_TO_TICKS(5000)) == ESP_OK) {
            dashboard_ui_set_ota_view(DASH_OTA_VIEW_INSTALLING, 100, nullptr);
            esp_lv_adapter_unlock();
        }
        delay(2000);
        panel_dark(true);

        Serial.printf("[ota] install: committing %lu B to flash (panel dark; ~1 min)\n",
                      (unsigned long)used_);
        /* THE single flash pass of the whole update. Blocking by design:
        * ~950 sector erases at ~45 ms apiece (~40-60 s total) on the
        * shared Octal-SPI bus, all inside this one deliberately dark
        * window instead of smeared across the transfer. The begin uses
        * the STAGED size, not the full partition: the bytes are
        * complete in RAM and already hash-verified against the offer,
        * so there is nothing left to reserve headroom for. */
        bool ok = Update.begin(used_) &&
                  Update.write(buf_, used_) == used_ &&
                  Update.end(true);
        if (!ok) {
            Serial.println("[ota] install: flash commit FAILED — discarding, no reboot");
            Update.abort();
        }

        /* panel back: the reboot notice (~3 s, the receiver's pump) is
         * visible again, and a failed commit ends in a live dashboard */
        panel_dark(false);
        free_buffer();
        return ok;
    }

    void abort() override { free_buffer(); }

private:
    void free_buffer()
    {
        if (buf_ != nullptr) {
            heap_caps_free(buf_);
            buf_ = nullptr;
        }
        size_ = 0;
        used_ = 0;
    }

    uint8_t* buf_ = nullptr;
    size_t size_ = 0;   /* allocated capacity == the offered image size */
    size_t used_ = 0;   /* bytes staged so far == the resume offset */
};

/* ---------- SHA-256: the ESP32 core's mbedtls (software; the S3's
 * hardware SHA peripheral would save nothing at one chunk per line
 * and adds a driver dependency to the radio-quiet build) ---------- */

class MbedtlsSha256 : public OtaSha256 {
public:
    void reset() override
    {
        mbedtls_sha256_starts(&ctx_, 0 /* SHA-256, not SHA-224 */);
    }
    void update(const uint8_t* data, size_t len) override
    {
        mbedtls_sha256_update(&ctx_, data, len);
    }
    void final(uint8_t out[32]) override
    {
        mbedtls_sha256_finish(&ctx_, out);
    }
private:
    mbedtls_sha256_context ctx_{};
};

/* ---------- reboot: the reboot notice, then ESP.restart ---------- */

/* How long the "REBOOTING" pill is on screen before the restart. Long
 * enough for the 1 Hz coalesce timer to apply the buffered pill text
 * and render one full frame (~1 s worst case) plus a human-visible
 * beat; short enough that the update still feels instant. The reboot
 * itself only ever happens through the receiver's seam — the receiver
 * calls it exclusively after a complete, hash-verified image (the
 * server never issues a reboot; spec-ota "Reboot is device-initiated
 * only"). */
static const uint32_t REBOOT_NOTICE_MS = 3UL * 1000UL;

/* Set by the seam, executed by ota_board_reboot_pump() on the next
 * ~100 ms tick: the receiver calls request() synchronously inside
 * ota_receiver_complete(), and the done status reply is only written
 * to the socket AFTER complete returns — an immediate ESP.restart()
 * would swallow that line and the server would never learn the update
 * finished (nor arm the identity-mismatch expectation). */
static bool s_reboot_pending = false;

class EspReboot : public OtaReboot {
public:
    void request() override
    {
        Serial.println("[ota] verified — reboot pending (status first, then restart)");
        s_reboot_pending = true;
    }
};

/* ---------- adapters + logging ---------- */

static PsramStagingSink s_sink;
static MbedtlsSha256 s_sha;
static EspReboot s_reboot;

static void ota_board_log(const char* line)
{
    Serial.printf("%s\n", line);
}

/* ---------- pending-verify state ---------- */

/* True only when this boot's running partition is in the bootloader's
 * ESP_OTA_IMG_PENDING_VERIFY state (i.e. this image arrived via OTA and
 * has not yet proven itself). RAM-only, read once at boot. */
static bool s_pending_verify = false;

void ota_board_init(void)
{
    ota_receiver_init(&s_sink, &s_sha, &s_reboot, ota_board_log);

    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running != nullptr &&
        esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        s_pending_verify = true;
        Serial.println("[ota] booted in PENDING_VERIFY — will mark valid "
                       "after link + sustained clean stream");
    }
}

void ota_board_selfcheck_tick(bool linked, uint32_t linked_since_ms,
                              uint32_t last_line_ms)
{
    if (!s_pending_verify || !linked) return;

    if (!ota_selfcheck_valid_due(millis(), linked_since_ms, last_line_ms))
        return;

    /* The image has linked and received a sustained clean stream
     * (ota_selfcheck's ~60 s window): commit it. If this never runs —
     * a broken image that cannot link or hold the stream — nothing
     * here fires, the partition stays pending-verify, and the
     * bootloader rolls back to the previous slot on the next reset:
     * the spec's "a bad update can never brick the board" story. */
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        Serial.println("[ota] image self-validated — marked valid "
                       "(rollback cancelled)");
    } else {
        Serial.printf("[ota] mark-valid failed: %d — rollback stays armed\n",
                      (int)err);
        return;   /* retry on a later tick */
    }
    s_pending_verify = false;
}

void ota_board_reboot_pump(void)
{
    if (!s_reboot_pending) return;
    s_reboot_pending = false;   /* idempotent: this pump never runs twice */

    /* the reboot notice: the view switches to its "Rebooting" state
     * (spec user story 5: the reboot is not a surprise). Bounded LVGL
     * lock, same contract as every dashboard setter; on lock failure
     * we reboot anyway — the notice is a courtesy, never a gate. */
    if (esp_lv_adapter_lock(pdMS_TO_TICKS(5000)) == ESP_OK) {
        dashboard_ui_set_ota_view(DASH_OTA_VIEW_REBOOT, 100, nullptr);
        esp_lv_adapter_unlock();
    }
    /* let the 1 Hz coalesce timer apply + render the view before the
     * restart kills the UI task */
    delay(REBOOT_NOTICE_MS);
    Serial.println("[ota] rebooting into the new image");
    ESP.restart();
}
