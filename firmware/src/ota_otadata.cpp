/*
 * ota_otadata.cpp — pure otadata entry parse/patch (host-testable).
 * See ota_otadata.h for the layout pin, the CRC derivation, and the
 * boot-count policy; no Arduino / ESP-IDF includes belong here — the
 * board glue (ota_board.cpp) owns the esp_partition I/O around these
 * functions.
 */
#include "ota_otadata.h"

#include <string.h>

/* Little-endian field loads/stores (the entry is byte-addressed flash
 * content; explicit decode keeps the module endian-clean on any host
 * the native harness runs on). */
static uint32_t rd32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

uint32_t ota_otadata_entry_crc(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE])
{
    /* The ROM's crc32_le(0xFFFFFFFF, seq, 4): the seed convention
     * pre-XORs, so the effective initial register is 0 and the final
     * value is XOR 0xFFFFFFFF (header derivation). Reflected
     * CRC-32/IEEE, byte-at-a-time — 4 bytes, so the table-free loop
     * is the whole cost. */
    uint32_t crc = 0;
    for (int i = 0; i < 4; i++) {
        crc ^= entry[OTA_OTADATA_SEQ_OFF + i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

bool ota_otadata_entry_valid(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE])
{
    const uint32_t seq = rd32(entry + OTA_OTADATA_SEQ_OFF);
    if (seq == 0 || seq == 0xFFFFFFFFu) return false;   /* empty/erased */
    const uint32_t state = rd32(entry + OTA_OTADATA_STATE_OFF);
    /* the loader's gate as SETTLED BY EXPERIMENT (E2a/E2b/E2c): VALID
     * boots, PENDING_VERIFY is rejected (ticket 08's fatal assumption),
     * INVALID/ABORTED rejected (drill debris + disassembly agreement).
     * Our validity check mirrors it exactly so "the entry we consider
     * active" is always the entry the loader will actually boot. */
    if (state == OTA_OTADATA_IMG_PENDING_VERIFY ||
        state == OTA_OTADATA_IMG_INVALID ||
        state == OTA_OTADATA_IMG_ABORTED) {
        return false;
    }
    return rd32(entry + OTA_OTADATA_CRC_OFF) ==
           ota_otadata_entry_crc(entry);
}

uint32_t ota_otadata_seq(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE])
{
    return rd32(entry + OTA_OTADATA_SEQ_OFF);
}

uint32_t ota_otadata_state(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE])
{
    return rd32(entry + OTA_OTADATA_STATE_OFF);
}

uint32_t ota_otadata_stored_crc(
    const uint8_t entry[OTA_OTADATA_ENTRY_SIZE])
{
    return rd32(entry + OTA_OTADATA_CRC_OFF);
}

uint8_t ota_otadata_boot_attempts(
    const uint8_t entry[OTA_OTADATA_ENTRY_SIZE])
{
    /* erased attempts byte (0xff) == zero attempts; every attempt decrements
     * toward zero — see ota_otadata.h's label-region rationale */
    return (uint8_t)(0xffu - entry[OTA_OTADATA_ATTEMPTS_OFF]);
}

/* Whether seq a is strictly newer than seq b by THIS module's
 * unsigned-difference convention (wraparound-safe: the difference fits
 * in the lower half of the u32 range). Not a bootloader-verified
 * semantic — the disagreement would need a full u32 seq wrap, which the
 * once-per-install counter never reaches. Equal seqs are "not newer"
 * (corrupt state; the first-seen entry wins the active_index scan). */
static bool seq_newer(uint32_t a, uint32_t b)
{
    return (uint32_t)(a - b) < 0x80000000u && a != b;
}

int ota_otadata_active_index(
    const uint8_t entries[][OTA_OTADATA_ENTRY_SIZE], size_t count)
{
    int best = OTA_OTADATA_NO_ACTIVE;
    for (size_t i = 0; i < count; i++) {
        if (!ota_otadata_entry_valid(entries[i])) continue;
        if (best == OTA_OTADATA_NO_ACTIVE ||
            seq_newer(ota_otadata_seq(entries[i]),
                      ota_otadata_seq(entries[best]))) {
            best = (int)i;
        }
    }
    return best;
}

/* ---- pending-verify marker + attempts (label region) ---- */

bool ota_otadata_pending(const uint8_t entry[OTA_OTADATA_ENTRY_SIZE])
{
    return entry[OTA_OTADATA_BOOT_COUNT_OFF] == OTA_OTADATA_PENDING_MARKER;
}

void ota_otadata_arm_pending(uint8_t entry[OTA_OTADATA_ENTRY_SIZE],
                             uint8_t attempts)
{
    entry[OTA_OTADATA_BOOT_COUNT_OFF] = OTA_OTADATA_PENDING_MARKER;
    entry[OTA_OTADATA_ATTEMPTS_OFF] = (uint8_t)(0xffu - attempts);
    /* state deliberately untouched (ticket 09: the loader boots VALID
     * and rejects PENDING — the marker, not the state, is our pending
     * bit); the crc spans only the seq so a recompute keeps the entry
     * canonical (unchanged value — pinned by test) */
    wr32(entry + OTA_OTADATA_CRC_OFF, ota_otadata_entry_crc(entry));
}

void ota_otadata_clear_pending(uint8_t entry[OTA_OTADATA_ENTRY_SIZE])
{
    /* back to indistinguishable-from-core: 0xff marker + 0xff attempts
     * (writing 0xff to these flash bytes is a true no-op pattern) */
    entry[OTA_OTADATA_BOOT_COUNT_OFF] = 0xff;
    entry[OTA_OTADATA_ATTEMPTS_OFF] = 0xff;
    wr32(entry + OTA_OTADATA_CRC_OFF, ota_otadata_entry_crc(entry));
}

void ota_otadata_corrupt_crc(uint8_t entry[OTA_OTADATA_ENTRY_SIZE])
{
    /* the ONLY empirically-proven invalidation on this stack (loader
     * experiment E2c): a mismatching crc field makes the loader reject
     * the entry — no state value is touched. The IDF adopt-write then
     * rebuilds otadata on the fallback boot (self-heal). */
    wr32(entry + OTA_OTADATA_CRC_OFF,
         ota_otadata_stored_crc(entry) ^ 0x55AA55AAu);
}

void ota_otadata_patch(uint8_t entry[OTA_OTADATA_ENTRY_SIZE],
                      uint32_t state, uint8_t attempts)
{
    /* legacy: pending-VERIFY states are disproved-on-hardware; kept
     * for the fixture round-trip test only */
    wr32(entry + OTA_OTADATA_STATE_OFF, state);
    entry[OTA_OTADATA_ATTEMPTS_OFF] = (uint8_t)(0xffu - attempts);
    wr32(entry + OTA_OTADATA_CRC_OFF, ota_otadata_entry_crc(entry));
}
