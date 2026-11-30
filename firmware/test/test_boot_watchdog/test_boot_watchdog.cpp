/*
 * test_boot_watchdog.cpp — host unit tests for the pure boot-watchdog
 * decision (src/boot_watchdog.cpp): the timeout numbers and the wrap-safe
 * overdue interval. The board-only arming glue is covered by
 * docs/OTA_VALIDATION.md step 3.
 */
#include <unity.h>

#include "boot_watchdog.h"

void setUp(void) {}
void tearDown(void) {}

/* ---------------- the trip boundary ---------------- */

void test_not_due_before_the_timeout_elapses(void)
{
    /* a healthy ~1.4-4x-stretched ~100 ms tick must never read overdue */
    TEST_ASSERT_FALSE(boot_wdt_trip_due(1000 + BOOT_WDT_TIMEOUT_MS - 1, 1000));
    TEST_ASSERT_FALSE(boot_wdt_trip_due(1000 + BOOT_WDT_TIMEOUT_MS / 2, 1000));
    TEST_ASSERT_FALSE(boot_wdt_trip_due(1000 + 90UL * 1000UL, 1000));
}

void test_due_at_the_timeout(void)
{
    TEST_ASSERT_TRUE(boot_wdt_trip_due(1000 + BOOT_WDT_TIMEOUT_MS, 1000));
    TEST_ASSERT_TRUE(boot_wdt_trip_due(
        1000 + BOOT_WDT_TIMEOUT_MS + 10UL * 60UL * 1000UL, 1000));
}

void test_wrap_safe_across_millis_rollover(void)
{
    const uint32_t last = 0xFFFF0000UL;
    TEST_ASSERT_FALSE(boot_wdt_trip_due(BOOT_WDT_TIMEOUT_MS - 65536UL - 1UL, last));
    TEST_ASSERT_TRUE(boot_wdt_trip_due(BOOT_WDT_TIMEOUT_MS - 65536UL, last));
    TEST_ASSERT_TRUE(boot_wdt_trip_due(100000UL, last));
}

/* ---------------- pinned constants ---------------- */

void test_the_timeout_constants_match_the_ticket_posture(void)
{
    TEST_ASSERT_EQUAL_UINT(120, BOOT_WDT_TIMEOUT_S);
    TEST_ASSERT_EQUAL_UINT(60, COMMIT_DARK_WINDOW_MAX_S);
    TEST_ASSERT_EQUAL_UINT(120UL * 1000UL, BOOT_WDT_TIMEOUT_MS);
}

void test_timeout_has_at_least_double_the_commit_dark_window(void)
{
    TEST_ASSERT_TRUE(
        BOOT_WDT_TIMEOUT_MS >= 2UL * COMMIT_DARK_WINDOW_MAX_S * 1000UL);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_not_due_before_the_timeout_elapses);
    RUN_TEST(test_due_at_the_timeout);
    RUN_TEST(test_wrap_safe_across_millis_rollover);
    RUN_TEST(test_the_timeout_constants_match_the_ticket_posture);
    RUN_TEST(test_timeout_has_at_least_double_the_commit_dark_window);
    return UNITY_END();
}
