/*
 * ota_otadata.h — pure otadata entry parse/patch (host-testable).
 *
 * The OTA rollback fix (ticket 08): the prebuilt Arduino stack's install
 * path writes the otadata entry's state as VALID at install time, so the
 * bootloader's pending-verify → self-check → rollback chain never runs
 * (proved live in the 2026-11-29 step-3 drill: a deliberately un-bootable
 * image booted again on every reset). The app therefore drives the image
 * validation lifecycle itself — the commit path flips the freshly
 * installed entry to PENDING_VERIFY, the running image marks itself VALID
 * only after the self-check, and a failing/hung image gets marked
 * INVALID so even the plain (non-rollback) bootloader falls back to the
 * previous slot: it selects the highest-sequence entry whose CRC is valid
 * and whose state is not INVALID/ABORTED.
 *
 * This module owns the otadata entry BYTES — layout, validity, CRC, and
 * the boot-attempt counter — with zero ESP-IDF includes so every decision
 * is pinned by the native Unity harness
 * (firmware/test/test_ota_otadata/) against the live-captured fixture.
 * The board glue (ota_board.cpp) owns the esp_partition read/erase/write
 * around these functions.
 *
 * ---- LAYOUT (reverse-engineered from the live capture; hard-pinned) ----
 *
 * Captured 2026-11-29 from the board's otadata partition (flash offset
 * 0xe000, 0x2000 bytes; the copy lives at
 * firmware/test/test_ota_otadata/otadata_capture.bin). Two entries, one
 * at the start of each 4 KB sector; the rest of each sector stays erased
 * (0xff). Per 32-byte entry (little-endian):
 *
 *   0x00  u32  ota_seq   — install counter; the bootloader picks the
 *                          highest valid seq
 *   0x04  20B  label     — unused by this stack (all 0xff in both live
 *                          entries): hosts our boot-attempt counter
 *   0x18  u32  ota_state — 1 PENDING_VERIFY, 2 VALID, 3 INVALID
 *   0x1c  u32  ota_crc   — CRC over ota_seq ONLY (see below)
 *
 * HARD VERSION PIN: these constants are coupled to the installed prebuilt
 * stack — Arduino-ESP32 core 4.30312.261024 (platformio espressif32
 * 8.0.0; libs in ~/.platformio/packages/framework-arduinoespressif32-
 * esp32s3-libs). Verified against that stack's own binaries:
 * bootloader_qio_80m.elf (bootloader_common_ota_select_crc /
 * ota_select_valid) and libapp_update.a (esp_ota_ops.c.obj's 32-byte
 * entry stride, slli a8, index, 5). A core upgrade can change the layout
 * or the CRC — the fixture tests must be re-derived, not trusted.
 *
 * ---- THE CRC FORMULA (resolved by brute force against both live
 * entries, then confirmed in the bootloader's disassembly) ----
 *
 *   crc = crc32_le(0xFFFFFFFF, &ota_seq, 4)
 *
 * where crc32_le is the ESP ROM routine whose seed convention pre-XORs
 * with 0xFFFFFFFF — i.e. a plain reflected CRC-32/IEEE (poly 0xEDB88320)
 * over the 4 little-endian seq bytes with effective init 0x00000000 and
 * final XOR 0xFFFFFFFF (NOT zlib.crc32(seq), which uses init 0xFFFFFFFF
 * and no pre-XOR — the obvious guess that failed in the ticket).
 * Proof of coverage, not just seq: sector 0 of the capture has seq=3
 * state=2 crc=0xed4a5011 and matches; sector 1 has seq=2 state=2
 * crc=0x55f63774 and matches. Because the CRC spans ONLY the seq, a
 * state or boot-counter patch never invalidates the entry — that
 * property is load-bearing (the bootloader validity gate) and pinned by
 * a test.
 */
#ifndef OTA_OTADATA_H
#define OTA_OTADATA_H

#include <stddef.h>
#include <stdint.h>

/* ---- entry layout (see the pin comment above) ---- */

#define OTA_OTADATA_ENTRY_SIZE 32   /* entry stride, bootloader-confirmed */
#define OTA_OTADATA_ENTRIES 2        /* one entry per 4 KB sector            */
#define OTA_OTADATA_SECTOR_SIZE 4096 /* the partition's two erase units     */

/* Field offsets within an entry. */
#define OTA_OTADATA_SEQ_OFF 0x00
#define OTA_OTADATA_LABEL_OFF 0x04    /* 20 bytes: 0x04..0x18 */
#define OTA_OTADATA_STATE_OFF 0x18
#define OTA_OTADATA_CRC_OFF 0x1c

/* Boot counter + pending marker: the otherwise-unused label region
 * (20 bytes, 0x04..0x18; all 0xff in every core-written entry — the
 * mark-valid/invalid rewrites and installs never touch it). Raw flash
 * content in the otadata partition, NOT an NVS entry (the repo's
 * no-NVS invariant is untouched — NVS means the `nvs` partition and
 * its API; this is a byte in a partition the rollback machinery must
 * read/write anyway).
 *
 * WHY A LABEL MARKER AND NOT IMAGE STATE (ticket 09; loader behavior
 * settled by controlled esptool experiments 2026-11-29): this plain
 * bootloader boots an entry whose state is VALID or UNDEFINED and
 * REJECTS state PENDING_VERIFY (E2b: a well-formed seq2/PENDING entry
 * never booted). Ticket 08 armed installs as PENDING_VERIFY, so no
 * update could ever boot — the board fell back to the previous slot
 * every time. The entry therefore STAYS VALID (what the core writes
 * and what the loader provably boots); the pending-verify marker,
 * boot-attempt count, and invalidation all live where the loader does
 * NOT make decisions:
 *
 *   label[0]: OTA_OTADATA_PENDING_MARKER (0xA5) = the entry belongs to
 *             an install that has not yet self-validated; 0xff = none.
 *   label[1]: boot attempts of a marker-carrying entry, encoded
 *             0xff - attempts (an erased byte = 0 attempts; every
 *             increment is a plain decrement of the byte).
 *
 * Invalidation (mark-unbootable) does NOT use image state either:
 * the active entry's stored CRC is deliberately corrupted, which the
 * loader rejects on the CRC gate alone (E2c: VALID + corrupted-crc
 * never booted). The IDF adopt-write then rebuilds a fresh seq1/VALID
 * entry for whichever partition the fallback boot lands on
 * (observed end-to-end) — the otadata self-heals after every
 * rollback; no cleanup logic exists or is needed.
 *
 * It survives every kind of reset (unlike RTC memory, which a power
 * cycle clears) — exactly what a boot-count rollback policy needs. */
#define OTA_OTADATA_BOOT_COUNT_OFF 0x04    /* label[0]: marker (see above) */
#define OTA_OTADATA_ATTEMPTS_OFF 0x05      /* label[1]: 0xff - attempts */

/* Image states — plain values mirroring esp_ota_img_states_t (this
 * header is pure: no ESP-IDF include; the values are pinned by tests
 * against the live capture, which carries state 2 = VALID). NOTE
 * (ticket 09, loader-experiment evidence): the codebase no longer
 * WRITES any of these — installs keep the core-written VALID state
 * (the only state the loader provably boots), the pending-verify
 * marker lives in the label region, and invalidation is CRC
 * corruption. They remain for parsing/defense only. */
#define OTA_OTADATA_IMG_PENDING_VERIFY 1
#define OTA_OTADATA_IMG_VALID 2
#define OTA_OTADATA_IMG_INVALID 3

/* The bootloader's selection gate, as SETTLED BY LOADER EXPERIMENTS
 * (controlled esptool-written entries, 2026-11-29; the earlier
 * disassembly reading that NEW/PENDING/VALID all boot is WRONG on this
 * stack): an entry is selectable iff seq != 0/0xFFFFFFFF, state NOT
 * PENDING_VERIFY / INVALID / ABORTED, and the crc field matches the
 * seq CRC. Our validity check mirrors it exactly so "the entry we
 * consider active" is always the entry the loader will actually boot.
 * (State UNDEFINED/0xffffffff empirically boots too — the first
 * drill's debris did — but writing an UNDEFINED state would be
 * carrying an accident forward; nothing here ever writes state
 * values; installs keep the core's VALID.) */
#define OTA_OTADATA_IMG_ABORTED 4

/* Sentinel for "no active entry" from ota_otadata_active_index(). */
#define OTA_OTADATA_NO_ACTIVE (-1)

/* ---- boot-count policy ---- */

/* How many PENDING_VERIFY boots an image gets before the board marks it
 * INVALID and reboots into the previous slot. 2 = exactly one full
 * validation attempt: the first boot of a new image runs with the
 * self-check armed (counter 1), and the NEXT boot that arrives still
 * pending-verify — the drill's hung image, or an owner power-cycle
 * inside the validation window — trips at 2 and rolls back. A threshold
 * of 1 would roll the image back BEFORE it ever got its validation
 * window, so 2 is the minimum that makes the self-check meaningful;
 * each point above 2 doubles how long a broken image can keep the
 * board hung before recovery. SAFE-BIAS TRADE-OFF (recorded in the
 * spec): an owner power-cycle of a HEALTHY-but-not-yet-validated image
 * also trips this — the board rolls back a possibly-good image rather
 * than keep booting a possibly-bad one. That is deliberately safe: the
 * server simply re-offers and the update runs again. */
#define OTA_BOOT_ATTEMPTS_MAX 2

/* ---- entry field access ---- */

/* Reflected CRC-32/IEEE (poly 0xEDB88320) over the seq bytes only,
 * effective init 0, final XOR 0xFFFFFFFF — the live-verified formula
 * (header comment above). This is the value the entry's crc field must
 * carry for the bootloader to consider the entry. */
uint32_t ota_otadata_entry_crc(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* Whether the bootloader would consider this entry selectable:
 * seq != 0 and != 0xFFFFFFFF, state not INVALID/ABORTED, and the crc
 * field matches the seq CRC (the bootloader's own validity gate,
 * mirrored — an INVALID-marked entry is NOT valid, which is what makes
 * the fallback work: the previous entry becomes the only selectable
 * one). */
bool ota_otadata_entry_valid(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

uint32_t ota_otadata_seq(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);
uint32_t ota_otadata_state(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* The crc field as stored in the entry (little-endian u32 at
 * OTA_OTADATA_CRC_OFF) — what ota_otadata_entry_crc must equal for the
 * bootloader to accept the entry. */
uint32_t ota_otadata_stored_crc(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* ---- pending-verify marker + attempts (label region; see above) ---- */

/* The marker byte the core never writes (core-written entries carry
 * all-0xff labels — the live capture and every install since). */
#define OTA_OTADATA_PENDING_MARKER 0xA5

/* Whether this entry carries the "installed but not yet self-
 * validated" marker. */
bool ota_otadata_pending(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* Boot attempts of a marker-carrying entry (label[1], 0xff - n);
 * erased byte reads as zero. Meaningless when !pending(). */
uint8_t ota_otadata_boot_attempts(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* RAM patch: set the marker + attempts, LEAVE THE STATE ALONE, and
 * recompute the crc field (canonical entry; the CRC spans only the
 * seq so the recomputed value equals the stored one — pinned).
 * attempts = 0 writes marker + erased attempts byte. */
void ota_otadata_arm_pending(uint8_t entry[OTA_OTADATA_ENTRY_SIZE],
                             uint8_t attempts);

/* RAM patch: erase the marker + attempts (label bytes back to 0xff —
 * indistinguishable from a core-written entry), state untouched.
 * This is "mark valid as far as our machinery can see"; the image
 * state was already VALID from install. */
void ota_otadata_clear_pending(uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* RAM patch: deliberately corrupt the stored crc field. The loader's
 * CRC gate then rejects the entry (empirical E2c); the IDF adopt-
 * write rebuilds otadata on the fallback boot (self-heal). This is
 * mark-unbootable for a hung/failed update — the ONLY empirically
 * proven invalidation on this stack. */
void ota_otadata_corrupt_crc(uint8_t entry[OTA_OTADATA_ENTRY_SIZE]);

/* ---- the decisions the board glue is thin over ---- */

/* Index of the active entry among `count` entries (sector order): the
 * valid entry with the highest seq. The comparison is THIS module's
 * convention — an unsigned-difference wraparound test — not a verified
 * copy of the bootloader's own comparison arithmetic; the two could
 * disagree only after a full u32 seq wraparound, which the install
 * counter (one increment per install) never reaches, and the wrap
 * behavior is pinned by a test. OTA_OTADATA_NO_ACTIVE if no entry is
 * valid. */
int ota_otadata_active_index(
    const uint8_t entries[][OTA_OTADATA_ENTRY_SIZE], size_t count);

/* Patch an entry in RAM: set state + attempts (LEGACY — pending-
 * arming is disproved-on-hardware, retained only for the fixture
 * parse tests' round-trips; the rollback machinery uses the label
 * primitives above) and recompute the crc field. */
void ota_otadata_patch(uint8_t entry[OTA_OTADATA_ENTRY_SIZE],
                      uint32_t state, uint8_t attempts);

#endif /* OTA_OTADATA_H */
