/*
 * ota_otadata.h — pure otadata entry parse/patch (host-testable), the
 * data half of the app-level rollback (ticket 08; the board glue lives
 * in ota_board.cpp, pinned by the native Unity harness against the
 * live-captured fixture test/test_ota_otadata/otadata_capture.bin).
 *
 * Why the app drives the lifecycle: the prebuilt stack installs entries
 * as VALID, so the loader's own pending-verify/rollback chain never runs
 * (proved live 2026-11-29; see docs/OTA_VALIDATION.md). The pending
 * marker and boot attempts therefore live in the entry's unused label
 * region, and rollback = corrupting the entry's stored CRC, the loader's
 * one empirically-proven rejection gate; IDF's adopt-write heals otadata
 * after the fallback boot.
 *
 * ---- LAYOUT (reverse-engineered from the live capture; hard-pinned) ----
 *
 * Two 32-byte little-endian entries, one per 4 KB sector; the rest of
 * each sector stays erased (0xff):
 *   0x00  u32  ota_seq   — install counter; the loader picks the
 *                          highest valid seq
 *   0x04  20B  label     — unused by this stack (all 0xff live)
 *   0x18  u32  ota_state — 1 PENDING_VERIFY, 2 VALID, 3 INVALID
 *   0x1c  u32  ota_crc   — CRC over ota_seq ONLY
 *
 * HARD VERSION PIN: coupled to the installed prebuilt stack
 * (espressif32 8.0.0). Verified against bootloader_qio_80m.elf and
 * libapp_update.a. A core upgrade can change the layout or the CRC —
 * re-derive the fixture tests, don't trust them.
 *
 * ---- CRC FORMULA (brute-forced against both live entries, confirmed in
 * the bootloader disassembly; coverage pinned by test) ----
 *
 *   crc = reflected CRC-32/IEEE (poly 0xEDB88320) over the 4 LE seq
 *         bytes, effective init 0, final XOR 0xFFFFFFFF
 *   (= the ROM's crc32_le(0xFFFFFFFF, &seq, 4); NOT zlib.crc32(seq))
 *
 * The CRC spans only the seq, so marker/attempts/state patches never
 * invalidate the entry — that property is load-bearing and pinned by
 * a test.
 */
#ifndef OTA_OTADATA_H
#define OTA_OTADATA_H

#include <stddef.h>
#include <stdint.h>

/* ---- entry layout ---- */

#define OTA_OTADATA_ENTRY_SIZE 32   /* entry stride, bootloader-confirmed */
#define OTA_OTADATA_ENTRIES 2        /* one entry per 4 KB sector            */
#define OTA_OTADATA_SECTOR_SIZE 4096 /* the partition's two erase units     */

/* Field offsets within an entry. */
#define OTA_OTADATA_SEQ_OFF 0x00
#define OTA_OTADATA_LABEL_OFF 0x04    /* 20 bytes: 0x04..0x18 */
#define OTA_OTADATA_STATE_OFF 0x18
#define OTA_OTADATA_CRC_OFF 0x1c

/* Boot counter + pending marker, in the otherwise-unused label region
 * (all 0xff in core-written entries; raw flash bytes, not an NVS entry).
 *
 * WHY A LABEL MARKER AND NOT IMAGE STATE (ticket 09; loader behavior
 * settled by controlled esptool experiments 2026-11-29, incl. E2b/E2c):
 * this plain bootloader REJECTS state PENDING_VERIFY, so ticket 08's
 * PENDING installs never booted. The entry therefore STAYS VALID (the
 * state the loader provably boots) and the pending machinery lives
 * where the loader makes no decisions:
 *
 *   label[0]: OTA_OTADATA_PENDING_MARKER (0xA5) = not yet self-validated
 *   label[1]: boot attempts, encoded 0xff - attempts (erased byte = 0)
 *
 * Invalidation = deliberately corrupt the stored CRC (loader rejects on
 * the CRC gate alone; E2c) — the adopt-write then self-heals otadata
 * after the fallback boot. Survives every reset kind (unlike RTC
 * memory), which is what a boot-count policy needs. */
#define OTA_OTADATA_PENDING_OFF 0x04      /* label[0]: marker (see above) */
#define OTA_OTADATA_ATTEMPTS_OFF 0x05      /* label[1]: 0xff - attempts */

/* Image states — plain values mirroring esp_ota_img_states_t (pinned by
 * fixture tests). NOTE: the codebase no longer WRITES these (installs
 * keep the core's VALID; see the label-marker comment); parse/defense
 * only. */
#define OTA_OTADATA_IMG_PENDING_VERIFY 1
#define OTA_OTADATA_IMG_VALID 2
#define OTA_OTADATA_IMG_INVALID 3

/* Selection gate, settled by loader experiments (2026-11-29): an entry
 * is selectable iff seq != 0/0xFFFFFFFF, state not PENDING_VERIFY /
 * INVALID / ABORTED, and the crc matches the seq CRC. Our validity
 * check mirrors it exactly so "the active entry" is always the entry
 * the loader actually boots. */
#define OTA_OTADATA_IMG_ABORTED 4

/* Sentinel for "no active entry" from ota_otadata_active_index(). */
#define OTA_OTADATA_NO_ACTIVE (-1)

/* ---- boot-count policy ---- */

/* Pending-marker boots before the board corrupts the entry CRC and
 * reboots to the previous slot. 2 = exactly one validation attempt
 * (a threshold of 1 would roll an image back before its window); a
 * healthy-but-unvalidated image tripped by a power-cycle is rolled
 * back deliberately, and the server simply re-offers. */
#define OTA_BOOT_ATTEMPTS_MAX 2

/* ---- entry field access ---- */

/* The crc-field value the bootloader requires (header formula). */
uint32_t ota_otadata_entry_crc(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* Whether the entry is selectable (loader gate, mirrored). */
bool ota_otadata_entry_valid(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

uint32_t ota_otadata_seq(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);
uint32_t ota_otadata_state(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* The crc field as stored (what entry_crc must equal for acceptance). */
uint32_t ota_otadata_stored_crc(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* ---- pending-verify marker + attempts (label region; see above) ---- */

/* The marker byte the core never writes. */
#define OTA_OTADATA_PENDING_MARKER 0xA5


bool ota_otadata_pending(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* Boot attempts (label[1], 0xff - n); erased reads as zero. */
uint8_t ota_otadata_boot_attempts(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* RAM patch: set marker + attempts, leave the state alone, recompute
 * the crc (unchanged value — the CRC spans only the seq). */
void ota_otadata_arm_pending(uint8_t entry[OTA_OTADATA_ENTRY_SIZE],
                             uint8_t attempts);

/* RAM patch: clear marker + attempts (label back to 0xff, core-
 * indistinguishable); the state was already VALID from install. */
void ota_otadata_clear_pending(uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* RAM patch: corrupt the stored crc — the loader's one empirically
 * proven invalidation; the adopt-write self-heals otadata after the
 * fallback boot. */
void ota_otadata_corrupt_crc(uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* ---- the decisions the board glue is thin over ---- */

/* Index of the active entry (sector order): the valid entry with the
 * highest seq, using an unsigned-difference wraparound comparison (this
 * module's convention, pinned by test; it can only disagree with the
 * loader after a full u32 seq wrap, unreachable). */
int ota_otadata_active_index(
    const uint8_t entries[][OTA_OTADATA_ENTRY_SIZE], size_t count);

#endif /* OTA_OTADATA_H */
