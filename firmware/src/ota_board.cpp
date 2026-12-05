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
#include <Preferences.h>
#include <Update.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <mbedtls/sha256.h>

#include "dashboard_ui.h"
#include "esp_display_panel.hpp"
#include "esp_lv_adapter_arduino.h"
#include "fw_version.h"
#include "ota_otadata.h"
#include "ota_receiver.h"
#include "ota_selfcheck.h"

#include <time.h>

/* Forward: the otadata lifecycle glue (defined below, before the
 * pending-verify section) — the sink's commit tail calls it. */
static void ota_otadata_arm_pending_verify(void);

/* Forward: the SYSTEM tab install stamp — the sink's commit tail also
 * calls this (defined in the install-stamp section below). */
static void ota_installed_stamp(void);

/* ---------- staging sink: PSRAM during the transfer, ONE flash pass
 * at the end (ticket 05) ---------- */

/* PSRAM headroom a `begin` must leave free (≥1 MB keeps the update view
 * rendering through the transfer; ~4.8 MB still remains above it). */
static const size_t PSRAM_HEADROOM_BYTES = 1UL * 1024UL * 1024UL;

/* The board's install-phase UX helpers (used by the sink's commit):
 * backlight off before the flash pass, back on after. */
static esp_panel::drivers::Backlight* s_backlight = nullptr;

void ota_board_set_backlight(esp_panel::drivers::Backlight* backlight)
{
    s_backlight = backlight;
}

/* Blank / restore the panel for the commit's duration. Primary: the
 * backlight driver; fallback: an opaque black overlay (boards without
 * backlight support). The commit's bus contention stays invisible. */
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
        /* let the coalesce timer render + flush the black frame first */
        if (dark) delay(1500);
    }
}

/* PSRAM-backed staging sink; commit() is the ONE flash pass (the
 * receiver has verified the hash; Update.end(true) re-validates as
 * defense in depth). */
class PsramStagingSink : public OtaStagingSink {
public:
    size_t capacity() const override
    {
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

        /* render "Installing…" before the panel goes dark (the view is
         * coalesced at 1 Hz); the reboot restores the screen, a commit
         * failure restores it here */
        if (esp_lv_adapter_lock(pdMS_TO_TICKS(5000)) == ESP_OK) {
            dashboard_ui_set_ota_view(DASH_OTA_VIEW_INSTALLING, 100, nullptr);
            esp_lv_adapter_unlock();
        }
        delay(2000);
        panel_dark(true);

        Serial.printf("[ota] install: committing %lu B to flash (panel dark; ~1 min)\n",
                      (unsigned long)used_);
        /* THE single flash pass; begin uses the STAGED size (already
        * hash-verified in RAM), not the full partition */
        bool ok = Update.begin(used_) &&
                  Update.write(buf_, used_) == used_ &&
                  Update.end(true);
        if (ok) {
            /* commit tail (ticket 09): the entry's state stays VALID (the
             * loader rejects PENDING entries); the pending-verify marker
             * arms in the label region instead. A failure here boots the
             * image as pre-validated — no rollback safety this install. */
            ota_otadata_arm_pending_verify();
            /* identity-keyed install stamp for the SYSTEM tab's
             * "Updated <date>" (fast NVS write; the panel is dark). */
            ota_installed_stamp();
        } else {
            Serial.println("[ota] install: flash commit FAILED — discarding, no reboot");
            Update.abort();
        }

        /* panel back: reboot notice visible again, failed commit ends
         * in a live dashboard */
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

/* ---------- SHA-256: the core's mbedtls (software suffices at one
 * chunk per line) ---------- */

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

/* "REBOOTING" pill dwell: long enough for the 1 Hz coalesce timer to
 * render it plus a human beat; the reboot only ever follows a complete,
 * hash-verified image (device-initiated only). */
static const uint32_t REBOOT_NOTICE_MS = 3UL * 1000UL;

/* Deferring the restart by one tick lets the done status reply reach
 * the socket — an immediate ESP.restart() would swallow it. */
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

/* ---------- otadata lifecycle (ticket 08: app-level rollback) ----------
 *
 * The app drives the lifecycle: commit tail arms the pending LABEL
 * MARKER (state stays VALID), ota_board_init counts pending boots, the
 * self-check clears the marker on success, and failure corrupts the
 * entry's CRC — the loader's one proven rejection gate — leaving the
 * previous slot to boot while the adopt-write self-heals otadata.
 *
 * Decisions live in ota_otadata.{h,cpp}; this section is only the
 * esp_partition glue (read entries, patch in RAM, erase the 4 KB
 * sector, write back — sector erase is lossless because only the entry
 * is ever non-erased; pinned by a fixture test). */

static const esp_partition_t* otadata_partition(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                    ESP_PARTITION_SUBTYPE_DATA_OTA,
                                    nullptr);
}

static bool otadata_read_entries(
    uint8_t entries[][OTA_OTADATA_ENTRY_SIZE])
{
    const esp_partition_t* part = otadata_partition();
    if (part == nullptr) return false;
    for (size_t i = 0; i < OTA_OTADATA_ENTRIES; i++) {
        if (esp_partition_read(part, i * OTA_OTADATA_SECTOR_SIZE,
                               entries[i],
                               OTA_OTADATA_ENTRY_SIZE) != ESP_OK) {
            return false;
        }
    }
    return true;
}

static bool otadata_write_entry(size_t index,
                                 const uint8_t entry[OTA_OTADATA_ENTRY_SIZE])
{
    const esp_partition_t* part = otadata_partition();
    if (part == nullptr) return false;
    if (esp_partition_erase_range(part, index * OTA_OTADATA_SECTOR_SIZE,
                                  OTA_OTADATA_SECTOR_SIZE) != ESP_OK) {
        return false;
    }
    return esp_partition_write(part, index * OTA_OTADATA_SECTOR_SIZE,
                               entry,
                               OTA_OTADATA_ENTRY_SIZE) == ESP_OK;
}

/* Clear the ACTIVE entry's pending marker once proven (best-effort). */
static bool otadata_clear_pending_marker(void)
{
    uint8_t entries[OTA_OTADATA_ENTRIES][OTA_OTADATA_ENTRY_SIZE];
    if (!otadata_read_entries(entries)) return false;
    int active = ota_otadata_active_index(entries, OTA_OTADATA_ENTRIES);
    if (active == OTA_OTADATA_NO_ACTIVE) return false;
    if (!ota_otadata_pending(entries[active])) return true;   /* nothing to clear */
    ota_otadata_clear_pending(entries[active]);
    return otadata_write_entry((size_t)active, entries[active]);
}

/* Commit tail (ticket 09): write ONLY the label-region pending marker
 * on the freshly written (highest-seq, now-active) entry — the state
 * stays exactly what the core wrote (VALID). */
static void ota_otadata_arm_pending_verify(void)
{
    uint8_t entries[OTA_OTADATA_ENTRIES][OTA_OTADATA_ENTRY_SIZE];
    if (!otadata_read_entries(entries)) {
        Serial.println("[ota] FAILED to arm pending-verify (otadata "
                       "unreadable) — image boots as pre-validated, no "
                       "rollback safety this install ");
        return;
    }
    int active = ota_otadata_active_index(entries, OTA_OTADATA_ENTRIES);
    if (active == OTA_OTADATA_NO_ACTIVE) {
        Serial.println("[ota] FAILED to arm pending-verify (no active "
                       "otadata entry) — image boots as pre-validated, "
                       "no rollback safety this install");
        return;
    }
    if (ota_otadata_pending(entries[active])) {
        /* stale marker from a prior install lifetime survives in flash
         * (bits only reset by erase); re-arm a fresh window — the sector
         * erase below is the physical reset */
        Serial.println("[ota] stale pending marker (prior install's "
                       "label debris) — re-arming a fresh window");
    }
    ota_otadata_arm_pending(entries[active], 0);
    if (!otadata_write_entry((size_t)active, entries[active])) {
        Serial.println("[ota] FAILED to arm pending-verify (otadata "
                       "write failed) — image boots as pre-validated, no "
                       "rollback safety this install");
        return;
    }
    Serial.println("[ota] install armed as pending-verify (label "
                   "marker) — the next boot must self-validate or it "
                   "rolls back");
}

/* ---------- pending-verify state ---------- */

/* True when the ACTIVE otadata entry carries the pending label marker —
 * this boot has not yet proven itself. RAM-only; set by the boot-count
 * tick. The state field stays VALID — the marker is the pending bit. */
static bool s_pending_verify = false;

/* Boot-count fallback: a hung image never reaches the self-check, so
 * every pending-marker boot increments the entry's attempt counter;
 * OTA_BOOT_ATTEMPTS_MAX exhausts into CRC corruption + reboot. */
/* Corrupt the ACTIVE entry's stored CRC (E2c) and persist it; the
 * caller's esp_restart() lands on the previous slot. */
static void ota_board_mark_unbootable(
    uint8_t entries[][OTA_OTADATA_ENTRY_SIZE], size_t active)
{
    ota_otadata_corrupt_crc(entries[active]);
    if (!otadata_write_entry(active, entries[active])) {
        Serial.println("[ota] CRC CORRUPTION FAILED — entry stays "
                       "bootable; the boot counter keeps counting this "
                       "attempt (retry on the next reset)");
    }
}

static void ota_boot_count_tick(void)
{
    uint8_t entries[OTA_OTADATA_ENTRIES][OTA_OTADATA_ENTRY_SIZE];
    if (!otadata_read_entries(entries)) {
        Serial.println("[ota] boot-counter: otadata unreadable — "
                       "boot-count fallback DISABLED this boot");
        return;
    }
    int active = ota_otadata_active_index(entries, OTA_OTADATA_ENTRIES);
    if (active == OTA_OTADATA_NO_ACTIVE) {
        Serial.println("[ota] boot-counter: no active otadata entry — "
                       "boot-count fallback DISABLED this boot");
        return;
    }

    /* pending detection: the LABEL MARKER, not the image state */
    if (!ota_otadata_pending(entries[active])) {
        s_pending_verify = false;
        return;
    }

    /* sanity: the running partition must map to the active entry (core
     * install convention (seq-1) % slots) — never patch the wrong entry */
    const esp_partition_t* running = esp_ota_get_running_partition();
    uint8_t slot = (uint8_t)ESP_PARTITION_SUBTYPE_APP_OTA_0;
    if (running == nullptr) {
        Serial.println("[ota] boot-counter: running partition unknown — "
                       "boot-count fallback DISABLED this boot");
        return;
    }
    uint8_t running_idx = (uint8_t)(running->subtype - slot);
    if ((uint8_t)((ota_otadata_seq(entries[active]) - 1) %
                  OTA_OTADATA_ENTRIES) != running_idx) {
        Serial.println("[ota] boot-counter: active entry does not map to "
                       "the running slot — leaving otadata alone");
        return;
    }

    /* saturating increment: a stale count must not wrap to zero */
    uint8_t attempts = ota_otadata_boot_attempts(entries[active]);
    attempts = (attempts >= OTA_BOOT_ATTEMPTS_MAX)
                   ? OTA_BOOT_ATTEMPTS_MAX
                   : (uint8_t)(attempts + 1);
    ota_otadata_arm_pending(entries[active], attempts);
    if (!otadata_write_entry((size_t)active, entries[active])) {
        Serial.println("[ota] boot-counter: persist FAILED — "
                       "boot-count fallback DISABLED this boot");
        return;
    }

    if (attempts >= OTA_BOOT_ATTEMPTS_MAX) {
        Serial.printf("[ota] %u pending boots without validation — "
                      "corrupting the entry CRC, rebooting to the "
                      "previous slot\n", (unsigned)attempts);
        ota_board_mark_unbootable(entries, (size_t)active);
        esp_restart();
    }

    s_pending_verify = true;
    Serial.printf("[ota] pending-verify boot %u of %u — validates after "
                  "link + sustained stream, or rolls back\n",
                  (unsigned)attempts, (unsigned)OTA_BOOT_ATTEMPTS_MAX);
}

/* ---------- install-time stamp (SYSTEM tab "Updated <date>") ----------
 *
 * Plain NVS info (not the otadata label machinery): ident KEYED, so a
 * stamp is only trusted by the build that wrote it. A manual USB flash
 * leaves the old (ident-mismatched) stamp behind — ota_board_init wipes
 * it on first boot and the UI falls back to the build epoch, which for
 * a manual flash is within minutes of the actual flash. */
static const char *OTA_STAMP_NS = "otainfo";

static void ota_installed_stamp(void)
{
    Preferences prefs;
    if (!prefs.begin(OTA_STAMP_NS, false)) {
        Serial.println("[ota] install stamp: NVS begin failed (non-fatal)");
        return;
    }
    time_t now = time(nullptr);
    prefs.putString("ident", FW_VERSION_IDENT);
    prefs.putBytes("epoch", &now, sizeof(now));
    prefs.end();
}

bool ota_board_installed_at(time_t *out_epoch)
{
    Preferences prefs;
    if (!prefs.begin(OTA_STAMP_NS, true)) return false;
    bool ok = prefs.getString("ident", "") == FW_VERSION_IDENT;
    time_t t = 0;
    if (ok) ok = prefs.getBytes("epoch", &t, sizeof(t)) == sizeof(t) && t > 0;
    prefs.end();
    if (ok && out_epoch != nullptr) *out_epoch = t;
    return ok;
}

static void ota_installed_boot_check(void)
{
    Preferences prefs;
    if (!prefs.begin(OTA_STAMP_NS, false)) return;
    if (prefs.getString("ident", "") != FW_VERSION_IDENT) prefs.clear();
    prefs.end();
}

void ota_board_init(void)
{
    ota_installed_boot_check();
    ota_receiver_init(&s_sink, &s_sha, &s_reboot, ota_board_log);

    /* pending detection via the label marker (the old esp-state read
     * could never arm — the state is VALID on every boot); the boot-count
     * tick runs as early as setup() reaches us */
    ota_boot_count_tick();
    if (s_pending_verify) {
        Serial.println("[ota] booted in pending-verify (label marker) — "
                       "will mark valid after link + sustained clean stream");
    }
}

/* Give-up window bookkeeping: 0 = pump has not run yet; the latch
 * guards otadata writes if a restart ever failed to take. */
static uint32_t s_selfcheck_first_tick_ms = 0;
static bool s_selfcheck_giveup_done = false;

void ota_board_selfcheck_tick(bool linked, uint32_t linked_since_ms,
                              uint32_t clean_since_ms,
                              uint32_t last_valid_screen_ms)
{
    if (!s_pending_verify) return;

    if (s_selfcheck_first_tick_ms == 0) {
        s_selfcheck_first_tick_ms = millis();
    }

    /* success: clear the pending marker (state was VALID from install);
     * non-validation is caught by the give-up window / boot counter */
    if (linked &&
        ota_selfcheck_valid_due(millis(), linked_since_ms, clean_since_ms, last_valid_screen_ms)) {
        if (!otadata_clear_pending_marker()) {
            Serial.println("[ota] pending-marker clear FAILED — logged "
                           "for the runbook; marker persists and the "
                           "boot counter keeps counting this attempt");
            return;   /* retry on a later tick */
        }
        Serial.println("[ota] image self-validated — pending marker "
                       "cleared (committing the update)");
        s_pending_verify = false;
        return;
    }

    /* bounded give-up: corrupt the entry CRC, reboot to the previous
     * slot (safe-biased: the server re-offers a good image) */
    if (!s_selfcheck_giveup_done &&
        ota_selfcheck_giveup_due(millis(), s_selfcheck_first_tick_ms)) {
        Serial.println("[ota] image never validated in the window — "
                       "corrupting the entry CRC, rebooting to the "
                       "previous slot");
        uint8_t entries[OTA_OTADATA_ENTRIES][OTA_OTADATA_ENTRY_SIZE];
        if (otadata_read_entries(entries)) {
            int active = ota_otadata_active_index(entries, OTA_OTADATA_ENTRIES);
            if (active != OTA_OTADATA_NO_ACTIVE &&
                ota_otadata_pending(entries[active])) {
                ota_board_mark_unbootable(entries, (size_t)active);
            }
        }
        esp_restart();
        s_selfcheck_giveup_done = true;   /* unreachable; documents the latch */
    }
}

void ota_board_transfer_tick(void)
{
    /* the adapter's job is the user-facing log (ticket 06); the view
     * sampling in push_client drops the update view on the same pass */
    if (ota_receiver_transfer_tick(millis())) {
        Serial.println("[ota] transfer stalled — aborted, dashboard restored");
    }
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

bool ota_board_pending_verify(void)
{
    return s_pending_verify;
}
