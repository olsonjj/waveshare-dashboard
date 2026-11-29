/**
 * ota_board.cpp — board-only OTA glue (see ota_board.h). Everything here
 * is a thin adapter over an injected seam; the decisions live in the
 * pure modules (ota_receiver, ota_selfcheck, ota_wire) and are pinned by
 * the native Unity harness. The on-hardware behaviors — flash write,
 * mark-valid, reboot — are exercised by docs/OTA_VALIDATION.md.
 *
 * Radio-quiet: nothing in this file runs per-second. The selfcheck tick
 * early-outs on a RAM flag, and the flash/sha/reboot adapters only run
 * while an OTA transfer is actually flowing.
 */
#include "ota_board.h"

#include <Arduino.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <mbedtls/sha256.h>

#include "dashboard_ui.h"
#include "esp_lv_adapter_arduino.h"
#include "ota_receiver.h"
#include "ota_selfcheck.h"

/* ---------- flash writer: the Arduino `Update` API ---------- */

/* Flash writer adapter: sequential writes into the inactive OTA slot
 * (the dual 6.25 MB app slots the 16 MB partition table already
 * provides — spec-ota "Partition table: unchanged"). Update.end(true)
 * runs the core's own image validation (magic byte + hash) before
 * committing, so a corrupt write can never be bootable. */
class UpdateWriter : public OtaFlashWriter {
public:
    bool begin(size_t image_size) override
    {
        /* Reserve the FULL inactive-partition size, not the offered
         * image size: the offered size is a wire field and the writer
         * must never truncate a legitimate image that happens to be
         * larger than some earlier offer suggested. */
        const esp_partition_t* part = esp_ota_get_next_update_partition(nullptr);
        if (part == nullptr) return false;
        return Update.begin(part->size);
    }
    bool write(const uint8_t* data, size_t len) override
    {
        /* Update's signature takes a non-const pointer but never writes
         * through it (stream-style flash write); the cast is signature
         * reconciliation, not a constness violation. */
        return Update.write(const_cast<uint8_t*>(data), len) == len;
    }
    bool finish() override
    {
        /* true = validate the written image (magic + hash) before
         * setting the bootable flag; the receiver has ALREADY verified
         * the SHA-256 against the offer, so this is a second,
         * independent check */
        return Update.end(true);
    }
    void abort() override
    {
        /* discard the partial write; the running firmware stays the
         * bootable one (a rejected transfer never touches it) */
        Update.abort();
    }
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

static UpdateWriter s_writer;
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
    ota_receiver_init(&s_writer, &s_sha, &s_reboot, ota_board_log);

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
