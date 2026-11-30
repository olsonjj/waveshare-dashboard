/*
 * boot_watchdog.h — pure boot-watchdog policy (ticket 07) + the named
 * numbers the arming glue leans on.
 *
 * Coverage scope (docs/NOTES.md, 2026-11-30): the TWDT watches PROCESS
 * liveness — blocks/starvation of the loop task (the feeder) + idle-CPU0
 * starvation — NOT rendering. A frozen LVGL render/scanout path while
 * the loop keeps ticking is the app-level watchdogs' job (push_client
 * staleness, the transfer-stall abort).
 *
 * Rationale: the board is wall-mounted, and any reset of a pending-verify
 * image rolls it back (spec-ota) — the watchdog supplies that reset so a
 * hung bad image self-recovers (docs/OTA_VALIDATION.md step 3).
 *
 * Pure on purpose (the receiver's purity pattern): main.cpp uses only the
 * constants; boot_wdt_trip_due() exists to pin the interval arithmetic in
 * the native Unity harness. No board-side caller — deliberate, the trip
 * decision is hardware-enforced.
 */
#ifndef BOOT_WATCHDOG_H
#define BOOT_WATCHDOG_H

#include <stdint.h>

/* 120 s = 2x the OTA commit dark-minute (COMMIT_DARK_WINDOW_MAX_S), the
 * longest legitimate blocking window of the feeder. */
#define BOOT_WDT_TIMEOUT_S 120

/* Upper bound of the OTA commit dark-minute (ticket 05). */
#define COMMIT_DARK_WINDOW_MAX_S 60

#define BOOT_WDT_TIMEOUT_MS (BOOT_WDT_TIMEOUT_S * 1000UL)

/**
 * Whether a feed is overdue: (now_ms - last_feed_ms) >= the timeout.
 * Wrap-safe unsigned subtraction, like every interval in this repo.
 */
bool boot_wdt_trip_due(uint32_t now_ms, uint32_t last_feed_ms);

#endif /* BOOT_WATCHDOG_H */
