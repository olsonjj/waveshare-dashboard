/*
 * test_ota_selfcheck.cpp — host unit tests for the pure pending-verify
 * self-validation decision (src/ota_selfcheck.cpp). Pins the spec's
 * rollback-safety story: an image commits itself ONLY after a linked
 * socket plus a sustained clean stream (~60 s), and never on a dead or
 * too-young link. The ESP-IDF glue around this decision
 * (esp_ota_mark_app_valid_cancel_rollback) is board-only and covered
 * by docs/OTA_VALIDATION.md's hardware runbook instead.
 */
#include <unity.h>

#include "ota_selfcheck.h"

void setUp(void) {}
void tearDown(void) {}

/* The boundary the spec names: "on the order of a minute". */
void test_not_due_before_the_sustained_window_elapses(void)
{
    /* linked at t=1000, lines flowing every second, checked at every
     * point up to (not including) the full window */
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(1000 + OTA_SELFCHECK_SUSTAINED_MS - 1,
                                              1000, 1000 + OTA_SELFCHECK_SUSTAINED_MS - 2));
    /* ... and exactly one tick early is still no */
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(1000 + 59UL * 1000UL, 1000,
                                              1000 + 59UL * 1000UL));
}

void test_due_at_the_window_with_a_fresh_line(void)
{
    /* exactly 60 s of link, last line 1 s ago (the 1 s contract): due */
    TEST_ASSERT_TRUE(ota_selfcheck_valid_due(1000 + OTA_SELFCHECK_SUSTAINED_MS,
                                             1000, 1000 + OTA_SELFCHECK_SUSTAINED_MS - 1000));
    /* comfortably past it, stream still fresh */
    TEST_ASSERT_TRUE(ota_selfcheck_valid_due(61000, 1000, 60500));
}

void test_never_linked_or_no_line_yet_is_not_due(void)
{
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(120000, 0, 119000)); /* never linked */
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(120000, 1000, 0));   /* linked, no line yet */
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(0, 0, 0));
}

void test_stale_stream_is_not_clean(void)
{
    /* 60 s of link, but the last line is 16 s old — beyond the 15 s
     * freshness bound (mirrors push_client's staleness watchdog), so
     * the stream is not "sustained clean" right now */
    TEST_ASSERT_FALSE(ota_selfcheck_valid_due(120000, 1000, 104000));
    /* exactly at the bound is still fresh (the watchdog fires AT 15 s) */
    TEST_ASSERT_TRUE(ota_selfcheck_valid_due(120000, 1000, 105000));
}

void test_the_window_constants_match_the_spec_posture(void)
{
    /* "on the order of a minute" and the same staleness bound as
     * push_client — pin the numbers so a casual edit can't silently
     * weaken the rollback self-test */
    TEST_ASSERT_EQUAL_UINT(60000UL, OTA_SELFCHECK_SUSTAINED_MS);
    TEST_ASSERT_EQUAL_UINT(15000UL, OTA_SELFCHECK_FRESH_MS);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_not_due_before_the_sustained_window_elapses);
    RUN_TEST(test_due_at_the_window_with_a_fresh_line);
    RUN_TEST(test_never_linked_or_no_line_yet_is_not_due);
    RUN_TEST(test_stale_stream_is_not_clean);
    RUN_TEST(test_the_window_constants_match_the_spec_posture);
    return UNITY_END();
}
