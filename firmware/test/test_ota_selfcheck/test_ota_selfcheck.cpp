/*
 * test_ota_selfcheck.cpp — host unit tests for the pending-verify
 * self-validation decision (src/ota_selfcheck.cpp): commit only after a
 * linked socket + a sustained UNBROKEN run of contract-valid screen
 * frames, never on a dead link, garbage traffic, or a too-young clean
 * run. Board-only glue is covered by docs/OTA_VALIDATION.md.
 */
#include <unity.h>

#include "ota_selfcheck.h"

void setUp(void) {}
void tearDown(void) {}

void test_not_due_before_the_sustained_window_elapses(void)
{
    /* clean run + valid line both start with the link */
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(1000 + OTA_SELFCHECK_SUSTAINED_MS - 1,
                                              1000, 1000, 1000 + OTA_SELFCHECK_SUSTAINED_MS - 2));
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(1000 + 59UL * 1000UL, 1000, 1000,
                                              1000 + 59UL * 1000UL));
}

void test_due_at_the_window_with_a_fresh_line(void)
{
    TEST_ASSERT_TRUE(ota_selfcheck_valid_due(1000 + OTA_SELFCHECK_SUSTAINED_MS,
                                             1000, 1000, 1000 + OTA_SELFCHECK_SUSTAINED_MS - 1000));
    TEST_ASSERT_TRUE(ota_selfcheck_valid_due(61000, 1000, 1000, 60500));
}

void test_never_linked_or_no_line_yet_is_not_due(void)
{
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(120000, 0, 1000, 119000));    /* never linked */
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(120000, 1000, 0, 119000));    /* no clean run */
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(120000, 1000, 1000, 0));      /* no valid line yet */
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(0, 0, 0, 0));
}

void test_a_late_clean_run_needs_its_own_full_window(void)
{
    /* regression for story 23's "sustained": garbage traffic for 59 s,
     * one valid line at 59 s (run restarts), more garbage after — the
     * run is 1 s old, NOT 60 s, so the image must not validate yet */
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(61000, 1000, 60000, 60000));
    TEST_ASSERT_TRUE(ota_selfcheck_valid_due(120000, 1000, 60000, 119500));
}

void test_stale_stream_is_not_clean(void)
{
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(120000, 1000, 1000, 104000));
    TEST_ASSERT_TRUE(ota_selfcheck_valid_due(120000, 1000, 1000, 105000));
}

void test_clean_run_transitions(void)
{
    /* valid screen frames start/hold the run; transparent OTA frames
     * leave it untouched; any break zeroes it */
    TEST_ASSERT_EQUAL_UINT32(1000, ota_selfcheck_clean_run_update(
        0, OTA_CLEAN_FRAME_VALID_SCREEN, 1000));
    TEST_ASSERT_EQUAL_UINT32(1000, ota_selfcheck_clean_run_update(
        1000, OTA_CLEAN_FRAME_VALID_SCREEN, 2000));
    TEST_ASSERT_EQUAL_UINT32(1000, ota_selfcheck_clean_run_update(
        1000, OTA_CLEAN_FRAME_TRANSPARENT, 2000));
    TEST_ASSERT_EQUAL_UINT32(0, ota_selfcheck_clean_run_update(
        1000, OTA_CLEAN_FRAME_BREAK, 2000));
}

void test_the_window_constants_match_the_spec_posture(void)
{
    TEST_ASSERT_EQUAL_UINT(60000UL, OTA_SELFCHECK_SUSTAINED_MS);
    TEST_ASSERT_EQUAL_UINT(15000UL, OTA_SELFCHECK_FRESH_MS);
}

/* ---------------- the give-up window (ticket 08) ---------------- */

void test_giveup_not_due_before_the_window_elapses(void)
{
    TEST_ASSERT_FALSE(ota_selfcheck_giveup_due(
        5000 + OTA_SELFCHECK_GIVEUP_MS - 1, 5000));
}

void test_giveup_due_at_the_window(void)
{
    TEST_ASSERT_TRUE(ota_selfcheck_giveup_due(
        5000 + OTA_SELFCHECK_GIVEUP_MS, 5000));
    /* comfortably past it */
    TEST_ASSERT_TRUE(ota_selfcheck_giveup_due(
        5000 + 11UL * 60UL * 1000UL, 5000));
}

void test_giveup_never_fires_before_the_pump_has_run(void)
{
    TEST_ASSERT_FALSE(ota_selfcheck_giveup_due(
        OTA_SELFCHECK_GIVEUP_MS + 1000, 0));
}

void test_giveup_constant_gives_one_full_validation_attempt(void)
{
    TEST_ASSERT_EQUAL_UINT(10UL * 60UL * 1000UL,
                           OTA_SELFCHECK_GIVEUP_MS);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_not_due_before_the_sustained_window_elapses);
    RUN_TEST(test_due_at_the_window_with_a_fresh_line);
    RUN_TEST(test_never_linked_or_no_line_yet_is_not_due);
    RUN_TEST(test_a_late_clean_run_needs_its_own_full_window);
    RUN_TEST(test_stale_stream_is_not_clean);
    RUN_TEST(test_clean_run_transitions);
    RUN_TEST(test_the_window_constants_match_the_spec_posture);
    RUN_TEST(test_giveup_not_due_before_the_window_elapses);
    RUN_TEST(test_giveup_due_at_the_window);
    RUN_TEST(test_giveup_never_fires_before_the_pump_has_run);
    RUN_TEST(test_giveup_constant_gives_one_full_validation_attempt);
    return UNITY_END();
}
