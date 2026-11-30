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
#include <esp_partition.h>
#include <mbedtls/sha256.h>

#include "dashboard_ui.h"
#include "esp_display_panel.hpp"
#include "esp_lv_adapter_arduino.h"
#include "ota_otadata.h"
#include "ota_receiver.h"
#include "ota_selfcheck.h"

/* Forward: the otadata lifecycle glue (defined below, before the
 * pending-verify section) — the sink's commit tail calls it. */
static void ota_otadata_arm_pending_verify(void);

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
        if (ok) {
            /* Commit tail (ticket 09): Update.end(true) has just written
             * the new image AND its otadata entry with state VALID — the
             * one state the loader provably boots (the core's install
             * semantics; empirically confirmed E1/E2a). We must NOT
             * touch the state: ticket 08 armed the entry's STATE as
             * PENDING_VERIFY and the loader rejected every such entry
             * (E2b) — no update could ever boot. Instead the
             * pending-verify marker goes into
             * the label region the loader never reads: this entry is
             * "installed but not yet self-validated", the self-check
             * arms from it, and the boot counter will roll it back if
             * it can't validate. Still inside the dark window (one 4 KB
             * erase + a 32-byte write, ~50 ms). A failure here is LOUD
             * but not fatal: the image boots as already-validated (the
             * pre-ticket-08 semantics — no rollback safety for this
             * one install). */
            ota_otadata_arm_pending_verify();
        } else {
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

/* ---------- otadata lifecycle (ticket 08: app-level rollback) ----------
 *
 * The prebuilt stack's install path writes the otadata entry state as
 * VALID at install time, so its pending-verify/rollback chain never
 * runs — proved live 2026-11-29: the step-3 drill re-booted a
 * deliberately un-bootable image on every reset. The app therefore
 * drives the lifecycle itself: the commit tail arms the fresh entry's
 * pending-verify LABEL MARKER (state stays VALID — the ticket-08
 * PENDING_VERIFY state is disproved on hardware, E2b),
 * ota_board_init counts pending-marker boots, the self-check marks
 * success by CLEARING the marker, and failure (never validating within
 * the give-up window, or exhausting the boot attempts) deliberately
 * CORRUPTS the entry's stored CRC — which makes even the plain
 * bootloader fall back to the previous slot, because it rejects
 * CRC-mismatched entries on ota_select_valid's gate (E2c; the
 * adopt-write then self-heals otadata on the fallback boot).
 *
 * The decisions are pure (src/ota_otadata.{h,cpp}, pinned by the
 * native harness against the live-captured otadata fixture); this
 * section is only the esp_partition glue — read the two 32-byte
 * entries, patch in RAM, erase the 4 KB sector, write the entry back
 * (nothing but the entry is ever non-erased in a sector — pinned by a
 * fixture test — so a sector erase never loses anything). */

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

/* Clear the ACTIVE entry's pending marker (label back to 0xff) when
 * the image has proven itself — the entry becomes indistinguishable
 * from a core-written one. Best-effort by design; callers log. */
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
        /* 2026-11-29 drill re-run (docs/drill-2026-11-29-logged-take.md):
         * label debris from a PREVIOUS install lifetime is REACHABLE, not
         * impossible — an exhausted marker (0xA5 + 0xff-2) survives the
         * IDF install's entry write and its adopt-write rebuild, because
         * flash cannot restore 1-bits short of an erase, and nothing
         * else erases this entry's sector. Re-arm instead of refusing:
         * the freshly committed image deserves a fresh pending window,
         * and arm_pending + write_entry's own sector erase is exactly
         * the physical reset (RAM bytes patched to 0xff first, then
         * erase + write lands them on 0xffff). */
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

/* True only when the ACTIVE otadata entry carries the pending marker
 * (label region, ticket 09) — i.e. this boot is a freshly-installed
 * image that has not yet proven itself via the self-check. Read at
 * boot via the boot-count tick (the marker and its counter live in
 * the same entry). RAM-only. Note the running image's state is VALID
 * (the loader's only bootable state) — this marker, not the state, is
 * the pending bit. */
static bool s_pending_verify = false;

/* Boot-count fallback (ticket 08 policy, ticket 09 mechanics): the
 * drill's hung image never reaches the self-check, so recovery is
 * boot-count based. Every pending-marker boot increments the active
 * entry's attempt counter (a flash byte that survives every reset kind
 * — see ota_otadata.h); when the count reaches OTA_BOOT_ATTEMPTS_MAX
 * the entry's CRC is deliberately corrupted and the board reboots —
 * the plain bootloader then picks the previous slot.
 * A manual power-cycle and the WDT reset (ticket 07) both land here. */
/* Mark the ACTIVE entry unbootable by corrupting its stored CRC
 * (ticket 09; load experiment E2c — the loader's CRC gate is the only
 * empirically-proven invalidation) and persist it. esp_restart() by
 * the caller lands on the previous slot, and IDF's adopt-write heals
 * the otadata there. Loud on failure: the entry stays bootable —
 * keep the marker (the counter keeps counting; the next reset also
 * reaches the threshold and retries). */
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

    /* pending detection (ticket 09): the LABEL MARKER, not the image
     * state — the state is VALID (the only bootable one). No marker =
     * nothing pending; every boot lands here. */
    if (!ota_otadata_pending(entries[active])) {
        s_pending_verify = false;
        return;
    }

    /* sanity: the running partition must be the entry's mapped slot —
    * ((seq-1) % num ota slots) by the core's install convention. A
    * mismatch means the marker and the boot it just armed describe
    * different entries (debris, or an unreadable convention) — leave
    * flash alone rather than patch the wrong entry. */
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

    /* Saturating increment: a stale count at or above the threshold
     * must never wrap 255 + 1 back to zero (which would print "boot 0 of
     * 2" and skip the exhausted branch once). Unreachable via this
     * path — every exhausted boot corrupts + reboots — but a corrupt
     * byte must not buy the image a fresh set of attempts either. */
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
        esp_restart();   /* the loader now rejects this entry: previous
                              * slot boots; IDF adopt-writes a fresh entry
                              * for it (self-healing otadata) */
    }

    s_pending_verify = true;
    Serial.printf("[ota] pending-verify boot %u of %u — validates after "
                  "link + sustained stream, or rolls back\n",
                  (unsigned)attempts, (unsigned)OTA_BOOT_ATTEMPTS_MAX);
}

void ota_board_init(void)
{
    ota_receiver_init(&s_sink, &s_sha, &s_reboot, ota_board_log);

    /* Pending detection (ticket 09): the otadata label marker, NOT the
     * image state — the running image's state is VALID (the loader's
     * only bootable state) and esp_ota_get_state_partition sees VALID
     * on every boot, which is exactly why the old esp-state read
     * could never arm the self-check either. The boot-count tick owns
     * the detection, counter increment, and threshold rollback (it
     * runs here, as early as setup() reaches us, so even a hang after
     * this point is counted on the next reset); s_pending_verify arms
     * the selfcheck pump. */
    ota_boot_count_tick();
    if (s_pending_verify) {
        Serial.println("[ota] booted in pending-verify (label marker) — "
                       "will mark valid after link + sustained clean stream");
    }
}

/* Give-up window bookkeeping (ticket 08): the clock starts at the
 * pump's first tick (seconds after boot, once push_client is ticking)
 * and measures the WHOLE validation attempt — linked or not, since a
 * broken image that can never link is the prime give-up case.
 * millis()==0 cannot occur at a first tick here (setup is long over);
 * 0 doubles as the "pump has not run yet" sentinel (ota_selfcheck.h).
 * s_selfcheck_giveup_done latches around the give-up restart so a
 * restart-failure edge cannot erase/write otadata on every ~100 ms tick. */
static uint32_t s_selfcheck_first_tick_ms = 0;
static bool s_selfcheck_giveup_done = false;

void ota_board_selfcheck_tick(bool linked, uint32_t linked_since_ms,
                              uint32_t last_line_ms)
{
    if (!s_pending_verify) return;

    if (s_selfcheck_first_tick_ms == 0) {
        s_selfcheck_first_tick_ms = millis();
    }

    /* The success path: the image has linked and received a sustained
     * clean stream (ota_selfcheck's ~60 s window) — clear the pending
     * marker, making the entry indistinguishable from a core-written
     * one. (The image state was VALID from install — the loader's only
     * bootable state — so there is no state to move.) An image that
     * never gets here is caught by the app-level machinery instead:
     * the give-up window below, or the boot-attempt counter on the
     * next reset — the spec's "a bad update can never brick the board"
     * story. */
    if (linked &&
        ota_selfcheck_valid_due(millis(), linked_since_ms, last_line_ms)) {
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

    /* The bounded give-up: a pending image that has run longer than
     * OTA_SELFCHECK_GIVEUP_MS without validating (linked but never
     * holding the stream, or never linking at all) is made unbootable
     * by corrupting its otadata CRC — the loader's empirically-proven
     * rejection gate (E2c) — and rebooted; the previous slot boots,
     * and IDF's adopt-write heals the otadata. Safe-biased by design
     * (spec): a good image behind a longer outage rolls back too, and
     * the server re-offers. */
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
        s_selfcheck_giveup_done = true;   /* unreachable (esp_restart
                                             never returns) */
    }
}

void ota_board_transfer_tick(void)
{
    /* The pure receiver decides on millis(); the adapter's whole job is
     * the one user-facing log the incident deserves (ticket 06). The
     * "dashboard restored" half is performed by the same tick's view
     * sampling (report_ota_view): the receiver just went idle, so the
     * update view drops to the live dashboard on this pass — before
     * this fix a stalled transfer froze that view until a power-cycle. */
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
