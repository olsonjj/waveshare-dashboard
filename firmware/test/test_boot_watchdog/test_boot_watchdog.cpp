/*
 * test_boot_watchdog.cpp — host unit tests for the pure boot-watchdog
 * decision (src/boot_watchdog.cpp). Pins ticket 07's numbers: a 120 s
 * task-WDT timeout (comfortably over ticket 05's commit dark-minute,
 * which blocks the loop task ~40-60 s and therefore cannot feed) and
 * the wrap-safe "is a feed overdue" interval. The ESP-IDF arming glue
 * (esp_task_wdt_reconfigure / _add / _reset) is board-only and covered
 * by docs/OTA_VALIDATION.md step 3's automated-recovery drill instead.
 */
#include <unity.h>

#include "boot_watchdog.h"

void setUp(void) {}
void tearDown(void) {}

/* ---------------- the trip boundary ---------------- */

void test_not_due_before_the_timeout_elapses(void)
{
    /* feed at t=1000; representative interior points plus the exact
     * boundary-1 all read as fed (the loop feeds every ~100 ms in
     * demand, measured ~1.4–4x stretched by scheduler pressure —
     * NOTES 2026-11-21 — but that is 300x inside this budget, so a
     * healthy tick must never read as overdue) */
    TEST_ASSERT_FALSE(boot_wdt_trip_due(1000 + BOOT_WDT_TIMEOUT_MS - 1, 1000));
    /* interior samples: half the budget, and 90 s in (stretched-scheduler
     * territory, still comfortably inside) */
    TEST_ASSERT_FALSE(boot_wdt_trip_due(1000 + BOOT_WDT_TIMEOUT_MS / 2, 1000));
    TEST_ASSERT_FALSE(boot_wdt_trip_due(1000 + 90UL * 1000UL, 1000));
}

void test_due_at_the_timeout(void)
{
    /* exactly the timeout with no feed since: overdue */
    TEST_ASSERT_TRUE(boot_wdt_trip_due(1000 + BOOT_WDT_TIMEOUT_MS, 1000));
    /* far past it (the hung-image case — anything >= timeout trips) */
    TEST_ASSERT_TRUE(boot_wdt_trip_due(
        1000 + BOOT_WDT_TIMEOUT_MS + 10UL * 60UL * 1000UL, 1000));
}

void test_wrap_safe_across_millis_rollover(void)
{
    /* millis() is uint32 and rolls over: last feed near 2^32, now just
     * past 0 — the unsigned subtraction must read the true (short)
     * interval across the wrap, like every other interval in this repo */
    const uint32_t last = 0xFFFF0000UL; /* 2^32 - 65536 */
    /* true elapsed = now + 65536, so now = 54463 is (timeout - 1) ms —
     * still inside, NOT a trip */
    TEST_ASSERT_FALSE(boot_wdt_trip_due(BOOT_WDT_TIMEOUT_MS - 65536UL - 1UL, last));
    /* now = 54464 → exactly the timeout across the wrap: due */
    TEST_ASSERT_TRUE(boot_wdt_trip_due(BOOT_WDT_TIMEOUT_MS - 65536UL, last));
    /* well past it across the wrap: due */
    TEST_ASSERT_TRUE(boot_wdt_trip_due(100000UL, last));
}

/* ---------------- pinned constants (the ticket's numbers) ---------------- */

void test_the_timeout_constants_match_the_ticket_posture(void)
{
    /* Pin the numbers so a casual edit can't silently weaken the cover:
     * 120 s timeout over ticket 05's documented commit dark-minute
     * bound of 60 s, with 2x headroom by construction. */
    TEST_ASSERT_EQUAL_UINT(120, BOOT_WDT_TIMEOUT_S);
    TEST_ASSERT_EQUAL_UINT(60, COMMIT_DARK_WINDOW_MAX_S);
    TEST_ASSERT_EQUAL_UINT(120UL * 1000UL, BOOT_WDT_TIMEOUT_MS);
}

void test_timeout_has_at_least_double_the_commit_dark_window(void)
{
    /* The commit dark-minute blocks the loop task (the feeder) for up
     * to COMMIT_DARK_WINDOW_MAX_S — the WDT cannot exceed the longest
     * LEGITIMATE blocking window. 2x is the ticket-05-composed minimum
     * ("comfortably exceeds it, e.g. ~120 s"); anything below 2x would
     * start tripping on legitimate installs. */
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
