/*
 * test_ota_otadata.cpp — host unit tests for the pure otadata module
 * (src/ota_otadata.cpp, ticket 08's app-level rollback). Every case runs
 * against the LIVE-CAPTURED fixture — a raw 0x2000-byte dump of the
 * board's otadata partition taken 2026-11-29 during the step-3 rollback
 * drill (otadata_capture.bin next to this file; two entries: sector 0
 * seq=3 state=VALID, sector 1 seq=2 state=VALID — the two installs whose
 * both-VALID-at-install-time bytes are the root cause this module fixes).
 * The board-side partition I/O around these decisions (ota_board.cpp) is
 * covered by docs/OTA_VALIDATION.md's hardware runbook instead.
 *
 * The native runner executes with cwd = the firmware/ project dir
 * (verified against the installed platformio), so the fixture is read
 * by its repo-relative path — the .bin stays the single source of truth
 * (no transcribed byte arrays to drift).
 */
#include <unity.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ota_otadata.h"

void setUp(void) {}
void tearDown(void) {}

/* ---------------- the live fixture ---------------- */

/* The full 0x2000-byte capture: entry 0 at 0x0000, entry 1 at 0x1000. */
#define OTA_OTADATA_PARTITION_TEST_BYTES \
    (OTA_OTADATA_ENTRIES * OTA_OTADATA_SECTOR_SIZE)
static uint8_t g_capture[OTA_OTADATA_PARTITION_TEST_BYTES];

/* The live-captured CRC values (xxd of the capture): sector 0
 * seq=3/state=2/crc=0xed4a5011, sector 1 seq=2/state=2/crc=0x55f63774. */
#define LIVE_CRC_SEQ3 0xed4a5011u
#define LIVE_CRC_SEQ2 0x55f63774u


/* Load the capture once per test (setUp would be cleaner but Unity's
 * setUp runs before every test anyway — same cost, less machinery). */
static bool load_capture(void)
{
    static bool loaded = false;
    if (!loaded) {
        FILE* f = fopen(
            "test/test_ota_otadata/otadata_capture.bin", "rb");
        if (f == nullptr) return false;
        size_t n = fread(g_capture, 1, sizeof(g_capture), f);
        fclose(f);
        if (n != sizeof(g_capture)) return false;
        loaded = true;
    }
    return true;
}

/* The two entries of the loaded capture (32 bytes at each sector start;
 * everything past the entries is 0xff — pinned below). */
static const uint8_t* entry(int i)
{
    return g_capture + (size_t)i * OTA_OTADATA_SECTOR_SIZE;
}

/* Local copy of the retired test_patch_entry(): the fixture tests'
 * round-trips need to write legacy state + attempts bytes and recompute
 * the crc; production no longer does (ticket 09's label primitives
 * superseded it — review P2: speculative generality).
 */
static void test_patch_entry(uint8_t entry_dst[OTA_OTADATA_ENTRY_SIZE],
                             uint32_t state, uint8_t attempts)
{
    entry_dst[OTA_OTADATA_STATE_OFF] = (uint8_t)(state & 0xffu);
    entry_dst[OTA_OTADATA_STATE_OFF + 1] = (uint8_t)((state >> 8) & 0xffu);
    entry_dst[OTA_OTADATA_STATE_OFF + 2] = (uint8_t)((state >> 16) & 0xffu);
    entry_dst[OTA_OTADATA_STATE_OFF + 3] = (uint8_t)((state >> 24) & 0xffu);
    entry_dst[OTA_OTADATA_ATTEMPTS_OFF] = (uint8_t)(0xffu - attempts);
    uint32_t crc = ota_otadata_entry_crc(entry_dst);
    entry_dst[OTA_OTADATA_CRC_OFF] = (uint8_t)(crc & 0xffu);
    entry_dst[OTA_OTADATA_CRC_OFF + 1] = (uint8_t)((crc >> 8) & 0xffu);
    entry_dst[OTA_OTADATA_CRC_OFF + 2] = (uint8_t)((crc >> 16) & 0xffu);
    entry_dst[OTA_OTADATA_CRC_OFF + 3] = (uint8_t)((crc >> 24) & 0xffu);
}

/* ---------------- CRC: the formula, pinned on live bytes ---------------- */

/* THE pin: the derived formula must reproduce BOTH live CRCs exactly.
 * These two asserts are the acceptance evidence for the reverse
 * engineering — if a core upgrade changes the otadata CRC, this is the
 * test that goes red. */
void test_crc_formula_reproduces_both_live_entries(void)
{
    TEST_ASSERT_TRUE(load_capture());
    TEST_ASSERT_EQUAL_HEX32(LIVE_CRC_SEQ3,
                            ota_otadata_entry_crc(entry(0)));
    TEST_ASSERT_EQUAL_HEX32(LIVE_CRC_SEQ2,
                            ota_otadata_entry_crc(entry(1)));
}

/* The formula's discriminating power: the CRC spans ONLY the seq, not
 * the state. Sector 0 (seq=3, state=2) and a hand-built seq=3/state=0
 * entry share a CRC; a seq=2 entry does not. (This is how the formula
 * was proven against the live bytes: sector 1's seq and state coincide
 * at 2, so sector 0's distinct seq=3/state=2 was the entry that ruled
 * out every state-inclusive candidate.) */
void test_crc_covers_seq_only_not_state(void)
{
    uint8_t e[OTA_OTADATA_ENTRY_SIZE];
    memset(e, 0, sizeof(e));
    memcpy(e, entry(0), 4);            /* seq = 3 */
    TEST_ASSERT_EQUAL_HEX32(LIVE_CRC_SEQ3, ota_otadata_entry_crc(e));

    uint8_t e2[OTA_OTADATA_ENTRY_SIZE];
    memset(e2, 0, sizeof(e2));
    memcpy(e2, entry(1), 4);           /* seq = 2 */
    TEST_ASSERT_NOT_EQUAL(LIVE_CRC_SEQ3, ota_otadata_entry_crc(e2));
}

/* ---------------- parsing the live capture ---------------- */

void test_live_entries_parse_as_captured(void)
{
    TEST_ASSERT_TRUE(load_capture());
    TEST_ASSERT_EQUAL_UINT32(3, ota_otadata_seq(entry(0)));
    TEST_ASSERT_EQUAL_UINT32(OTA_OTADATA_IMG_VALID,
                             ota_otadata_state(entry(0)));
    TEST_ASSERT_TRUE(ota_otadata_entry_valid(entry(0)));
    TEST_ASSERT_EQUAL_UINT32(2, ota_otadata_seq(entry(1)));
    TEST_ASSERT_EQUAL_UINT32(OTA_OTADATA_IMG_VALID,
                             ota_otadata_state(entry(1)));
    TEST_ASSERT_TRUE(ota_otadata_entry_valid(entry(1)));
}

/* The active entry of the capture: sector 0's seq=3 beats sector 1's
 * seq=2 — the drill's poison image is what the bootloader was booting
 * on every reset (the root cause). */
void test_active_index_picks_the_highest_seq(void)
{
    TEST_ASSERT_TRUE(load_capture());
    uint8_t entries[OTA_OTADATA_ENTRIES][OTA_OTADATA_ENTRY_SIZE];
    memcpy(entries[0], entry(0), OTA_OTADATA_ENTRY_SIZE);
    memcpy(entries[1], entry(1), OTA_OTADATA_ENTRY_SIZE);
    TEST_ASSERT_EQUAL_INT(0, ota_otadata_active_index(entries,
                                                      OTA_OTADATA_ENTRIES));
}

/* The capture is two entries plus erased flash: the sector tail past
 * each 32-byte entry must be all 0xff, which is what licenses the board
 * glue's erase-the-4KB-sector + write-32-bytes write-back (nothing but
 * the entry itself ever lives in a sector). */
void test_sector_tail_is_all_erased(void)
{
    TEST_ASSERT_TRUE(load_capture());
    for (int s = 0; s < OTA_OTADATA_ENTRIES; s++) {
        const uint8_t* tail = g_capture +
                              (size_t)s * OTA_OTADATA_SECTOR_SIZE +
                              OTA_OTADATA_ENTRY_SIZE;
        for (size_t i = 0; i < OTA_OTADATA_SECTOR_SIZE -
                            OTA_OTADATA_ENTRY_SIZE; i++) {
            if (tail[i] != 0xff) {
                TEST_FAIL_MESSAGE("non-erased byte in the sector tail");
            }
        }
    }
}

/* ---------------- the fallback decision ---------------- */

/* An INVALID-marked entry is skipped: after the board marks the active
 * entry INVALID, the previous entry becomes the only selectable one —
 * the whole rollback mechanism in one decision. */
void test_invalid_state_makes_the_previous_entry_active(void)
{
    TEST_ASSERT_TRUE(load_capture());
    uint8_t entries[OTA_OTADATA_ENTRIES][OTA_OTADATA_ENTRY_SIZE];
    memcpy(entries[0], entry(0), OTA_OTADATA_ENTRY_SIZE);
    memcpy(entries[1], entry(1), OTA_OTADATA_ENTRY_SIZE);

    test_patch_entry(entries[0], OTA_OTADATA_IMG_INVALID,
                     ota_otadata_boot_attempts(entries[0]));
    TEST_ASSERT_FALSE(ota_otadata_entry_valid(entries[0]));
    TEST_ASSERT_EQUAL_INT(1, ota_otadata_active_index(entries,
                                                      OTA_OTADATA_ENTRIES));
}

/* An entry with a broken CRC is rejected (the erased-sector case and
 * the flash-corruption case share this: the bootloader falls to the
 * other entry). */
void test_broken_crc_entry_is_rejected(void)
{
    TEST_ASSERT_TRUE(load_capture());
    uint8_t entries[OTA_OTADATA_ENTRIES][OTA_OTADATA_ENTRY_SIZE];
    memcpy(entries[0], entry(0), OTA_OTADATA_ENTRY_SIZE);
    memcpy(entries[1], entry(1), OTA_OTADATA_ENTRY_SIZE);

    entries[0][OTA_OTADATA_CRC_OFF] ^= 0x01;
    TEST_ASSERT_FALSE(ota_otadata_entry_valid(entries[0]));
    TEST_ASSERT_EQUAL_INT(1, ota_otadata_active_index(entries,
                                                      OTA_OTADATA_ENTRIES));
}

/* An erased sector (all 0xff — the otadata of a board that never took
 * an OTA update) is not a valid entry and never wins the active scan. */
void test_erased_entry_is_invalid(void)
{
    TEST_ASSERT_TRUE(load_capture());
    uint8_t entries[OTA_OTADATA_ENTRIES][OTA_OTADATA_ENTRY_SIZE];
    memset(entries[0], 0xff, OTA_OTADATA_ENTRY_SIZE);
    memcpy(entries[1], entry(1), OTA_OTADATA_ENTRY_SIZE);
    TEST_ASSERT_FALSE(ota_otadata_entry_valid(entries[0]));
    TEST_ASSERT_EQUAL_INT(1, ota_otadata_active_index(entries,
                                                      OTA_OTADATA_ENTRIES));
    /* nothing valid at all -> NO_ACTIVE */
    memset(entries[1], 0xff, OTA_OTADATA_ENTRY_SIZE);
    TEST_ASSERT_EQUAL_INT(OTA_OTADATA_NO_ACTIVE,
                          ota_otadata_active_index(entries,
                                                   OTA_OTADATA_ENTRIES));
}

/* Sequence wraparound under the module's own unsigned-difference
 * convention: an 0xFFFFFFF0 -> 2 wrap makes 2 the newer entry. A plain
 * high-value comparison would lock the board onto the stale entry for
 * the next ~2^31 installs (the comparison is app-side convention, not
 * bootloader-verified — see ota_otadata.h). */
void test_seq_wraparound_selects_the_newer_entry(void)
{
    uint8_t entries[OTA_OTADATA_ENTRIES][OTA_OTADATA_ENTRY_SIZE];
    memset(entries[0], 0xff, OTA_OTADATA_ENTRY_SIZE);
    memset(entries[1], 0xff, OTA_OTADATA_ENTRY_SIZE);

    uint32_t seqs[2] = {0xFFFFFFF0u, 2u};
    for (int i = 0; i < 2; i++) {
        memcpy(entries[i], &seqs[i], 4);
        test_patch_entry(entries[i], OTA_OTADATA_IMG_VALID, 0);
    }
    TEST_ASSERT_EQUAL_INT(1, ota_otadata_active_index(entries,
                                                      OTA_OTADATA_ENTRIES));
}

/* ---------------- pending marker round-trips (ticket 09) ---------------- */

/* The load-bearing property: the pending marker lives in the LABEL —
 * the image state stays untouched (VALID from install; the loader
 * rejects PENDING entries, E2b) — and the crc is recomputed to the
 * same value the entry already carries (the CRC spans only the seq). */
void test_arm_pending_keeps_state_and_crc(void)
{
    TEST_ASSERT_TRUE(load_capture());
    uint8_t e[OTA_OTADATA_ENTRY_SIZE];
    memcpy(e, entry(0), OTA_OTADATA_ENTRY_SIZE);
    uint32_t crc_before = ota_otadata_entry_crc(e);
    uint32_t state_before = ota_otadata_state(e);

    TEST_ASSERT_FALSE(ota_otadata_pending(e));   /* core-written: no marker */
    ota_otadata_arm_pending(e, 0);

    TEST_ASSERT_TRUE(ota_otadata_pending(e));
    TEST_ASSERT_EQUAL_UINT8(0, ota_otadata_boot_attempts(e));
    TEST_ASSERT_EQUAL_UINT32(state_before, ota_otadata_state(e));   /* UNTOUCHED */
    TEST_ASSERT_EQUAL_HEX32(crc_before, ota_otadata_stored_crc(e));
    TEST_ASSERT_TRUE(ota_otadata_entry_valid(e));   /* still bootable */
}

/* The 2026-11-29 drill re-run's fix (docs/drill-2026-11-29-logged-take.md):
 * an exhausted marker from a PREVIOUS install lifetime is sticky in flash
 * (nothing resets the label byte to more 1-bits short of an erase — the
 * IDF install write and its adopt-write both preserve it). The board
 * layer therefore RE-ARMS over the debris instead of refusing. This pins
 * the seam that re-arm relies on: arm_pending over a stale exhausted
 * marker yields a fresh window. The flash half of the story lives in
 * ota_board.cpp: write_entry's sector erase lands the patched 0xff label
 * bytes on physically erased flash. */
void test_arm_over_stale_exhausted_marker_rearms_fresh(void)
{
    TEST_ASSERT_TRUE(load_capture());
    uint8_t e[OTA_OTADATA_ENTRY_SIZE];
    memcpy(e, entry(0), OTA_OTADATA_ENTRY_SIZE);
    uint32_t state_before = ota_otadata_state(e);

    /* a previous lifetime exhausted its counter on this slot */
    ota_otadata_arm_pending(e, 2);
    TEST_ASSERT_TRUE(ota_otadata_pending(e));
    TEST_ASSERT_EQUAL_UINT8(2, ota_otadata_boot_attempts(e));

    /* the board layer's re-arm: fresh window for the freshly committed
     * image — marker present again, attempts back to 0 (in RAM; the
     * device's write_entry erase makes it true in flash) */
    ota_otadata_arm_pending(e, 0);
    TEST_ASSERT_TRUE(ota_otadata_pending(e));
    TEST_ASSERT_EQUAL_UINT8(0, ota_otadata_boot_attempts(e));
    TEST_ASSERT_EQUAL_UINT32(state_before, ota_otadata_state(e)); /* VALID, untouched */
    TEST_ASSERT_TRUE(ota_otadata_entry_valid(e));                 /* still bootable */
}

void test_pending_round_trip_with_attempts(void)
{
    TEST_ASSERT_TRUE(load_capture());
    uint8_t e[OTA_OTADATA_ENTRY_SIZE];
    memcpy(e, entry(0), OTA_OTADATA_ENTRY_SIZE);

    for (uint8_t a = 0; a <= 254; a++) {
        ota_otadata_arm_pending(e, a);
        TEST_ASSERT_TRUE(ota_otadata_pending(e));
        TEST_ASSERT_EQUAL_UINT8(a, ota_otadata_boot_attempts(e));
        TEST_ASSERT_TRUE(ota_otadata_entry_valid(e));  /* marker never invalids */
    }
    ota_otadata_clear_pending(e);
    TEST_ASSERT_FALSE(ota_otadata_pending(e));
    TEST_ASSERT_TRUE(ota_otadata_entry_valid(e));   /* cleared = still valid */
    TEST_ASSERT_EQUAL_UINT8(0, ota_otadata_boot_attempts(e));  /* erased again */
}

/* The other half of the primitive pair: corrupting the stored crc makes
 * the entry INVALID for the loader's gate (E2c: empirically rejected) —
 * and everything else in the entry (seq/state/label) is untouched, so
 * a later reader can still see what it was. */
void test_corrupt_crc_rejects_the_entry(void)
{
    TEST_ASSERT_TRUE(load_capture());
    uint8_t e[OTA_OTADATA_ENTRY_SIZE];
    memcpy(e, entry(0), OTA_OTADATA_ENTRY_SIZE);
    TEST_ASSERT_TRUE(ota_otadata_entry_valid(e));

    ota_otadata_corrupt_crc(e);

    TEST_ASSERT_FALSE(ota_otadata_entry_valid(e));   /* the loader rejects */
    TEST_ASSERT_EQUAL_UINT32(OTA_OTADATA_IMG_VALID, ota_otadata_state(e));
    TEST_ASSERT_EQUAL_UINT32(3, ota_otadata_seq(e));   /* bytes intact */
    TEST_ASSERT_FALSE(ota_otadata_pending(
        e)); /* label untouched — corrupt_crc never touches the label */
    /* and the corruption is not a no-op: the stored crc differs */
    TEST_ASSERT_NOT_EQUAL(ota_otadata_entry_crc(e),
                          ota_otadata_stored_crc(e));
}

void test_clear_pending_on_a_core_written_entry_is_a_noop(void)
{
    TEST_ASSERT_TRUE(load_capture());
    uint8_t e[OTA_OTADATA_ENTRY_SIZE];
    memcpy(e, entry(0), OTA_OTADATA_ENTRY_SIZE);
    uint8_t before[OTA_OTADATA_ENTRY_SIZE];
    memcpy(before, e, OTA_OTADATA_ENTRY_SIZE);

    TEST_ASSERT_FALSE(ota_otadata_pending(e));
    ota_otadata_clear_pending(e);
    /* the whole label is 0xff in core-written entries, so clearing
     * (writing 0xff) changes nothing — byte-identical */
    TEST_ASSERT_EQUAL_UINT8_ARRAY(before, e, OTA_OTADATA_ENTRY_SIZE);
}

/* The policy constants, pinned so a casual edit cannot silently weaken
 * the rollback (mirrors the selfcheck constants test): 2 attempts =
 * exactly one validation window, and the state values must match what
 * the live capture and the bootloader disassembly showed. */
void test_policy_constants(void)
{
    TEST_ASSERT_EQUAL_UINT8(2, OTA_BOOT_ATTEMPTS_MAX);
    TEST_ASSERT_EQUAL_UINT(1, OTA_OTADATA_IMG_PENDING_VERIFY);
    TEST_ASSERT_EQUAL_UINT(2, OTA_OTADATA_IMG_VALID);
    TEST_ASSERT_EQUAL_UINT(3, OTA_OTADATA_IMG_INVALID);
    TEST_ASSERT_EQUAL_UINT(4, OTA_OTADATA_IMG_ABORTED);
    TEST_ASSERT_EQUAL_UINT(32, OTA_OTADATA_ENTRY_SIZE);
    TEST_ASSERT_EQUAL_UINT(24, OTA_OTADATA_STATE_OFF);
    TEST_ASSERT_EQUAL_UINT(28, OTA_OTADATA_CRC_OFF);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_crc_formula_reproduces_both_live_entries);
    RUN_TEST(test_crc_covers_seq_only_not_state);
    RUN_TEST(test_live_entries_parse_as_captured);
    RUN_TEST(test_active_index_picks_the_highest_seq);
    RUN_TEST(test_sector_tail_is_all_erased);
    RUN_TEST(test_invalid_state_makes_the_previous_entry_active);
    RUN_TEST(test_broken_crc_entry_is_rejected);
    RUN_TEST(test_erased_entry_is_invalid);
    RUN_TEST(test_seq_wraparound_selects_the_newer_entry);
    RUN_TEST(test_arm_pending_keeps_state_and_crc);
    RUN_TEST(test_pending_round_trip_with_attempts);
    RUN_TEST(test_arm_over_stale_exhausted_marker_rearms_fresh);
    RUN_TEST(test_corrupt_crc_rejects_the_entry);
    RUN_TEST(test_clear_pending_on_a_core_written_entry_is_a_noop);
    RUN_TEST(test_policy_constants);
    return UNITY_END();
}
