/*
 * boot_watchdog.h — pure boot-watchdog policy (ticket 07) + the named
 * numbers the arming glue leans on.
 *
 * Coverage scope (decided 2026-12-02 with the owner, docs/NOTES.md
 * "2026-12-02: Boot watchdog (ticket 07) — scope decision"): the task
 * watchdog watches PROCESS liveness, NOT rendering. It trips on
 * anything that blocks the loop task (the feeder) — a hang in setup(),
 * a wedged stack call, a stuck mutex wait, `while(true) delay()` —
 * and on core-0 CPU starvation (the boot-time TWDT keeps idle-CPU0
 * subscribed, vendor sdkconfig CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0=y,
 * panic on). A core-1 starver is caught only because the loopTask
 * itself is WDT-subscribed and misses its feeds. A frozen LVGL
 * render/RGB-scanout path while the loop keeps ticking is NOT covered
 * (there is no GPU — display = LVGL task + scanout DMA feeding itself);
 * that class stays the app-level watchdogs' job (push_client's 15 s
 * staleness, the 3 min transfer-stall abort).
 *
 * Why a watchdog at all (owner request, 2026-11-29): the board is
 * wall-mounted; manual power-cycling is unrealistic. ANY reset while a
 * pending-verify image runs rolls back (the loader's rollback trigger
 * is the reset, per specs/spec-ota.md) — the watchdog just supplies
 * the reset automatically, so a hung bad image self-recoveries into
 * the previous slot with no human intervention
 * (docs/OTA_VALIDATION.md step 3's automated-recovery drill).
 *
 * Pure on purpose (the receiver's purity pattern): the wiring owns the
 * time. main.cpp uses only the constants (the hardware TWDT enforces
 * the real interval); boot_wdt_trip_due() exists to pin that interval
 * arithmetic and the constants in the native Unity harness
 * (firmware/test/test_boot_watchdog/) so a casual edit cannot silently
 * weaken the coverage (review note 2026-12-02: no board-side caller —
 * that is deliberate, the trip decision itself is hardware-enforced).
 */
#ifndef BOOT_WATCHDOG_H
#define BOOT_WATCHDOG_H

#include <stdint.h>

/* The task-WDT timeout: 120 s, twice ticket 05's documented worst-case
 * LEGITIMATE blocking window of the loop task — the OTA commit
 * dark-minute (COMMIT_DARK_WINDOW_MAX_S below, measured ~40-60 s on
 * the live 2026-11-29 drill). The feeder cannot feed during that pass
 * (the loop task is blocked), so the timeout MUST exceed it with
 * headroom or every legitimate install would trip the watchdog. 2x is
 * the ticket's chosen posture ("comfortably exceeds it, e.g. ~120 s —
 * a hung boot recovering in 2 minutes is fine for a wall device"). */
#define BOOT_WDT_TIMEOUT_S 120

/* Documented upper bound of the OTA commit dark-minute (ticket 05: the
 * flashing pass that blanks the panel and blocks the loop task while
 * the image is burned). Pinned here only so the timeout's headroom is
 * enforced by construction in the test (2x), not by prose. */
#define COMMIT_DARK_WINDOW_MAX_S 60

/* Millis-domain form of the timeout, used by the reconfigure call. */
#define BOOT_WDT_TIMEOUT_MS (BOOT_WDT_TIMEOUT_S * 1000UL)

/**
 * Whether a feed is overdue: (now_ms - last_feed_ms) >= the timeout.
 * Unsigned subtraction is wrap-safe for intervals < 2^32 across a
 * millis() rollover, matching every other interval in this repo.
 * last_feed_ms is the millis() captured at the last esp_task_wdt_reset()
 * (or at arming, on the board). The board feeds once per loop() tick
 * (~10 Hz demand, measured ~1.4–4× stretched by the LVGL render core —
 * NOTES 2026-11-21), so in health the measured interval sits far below
 * the bound; the bound exists for a hung or starved feed.
 */
bool boot_wdt_trip_due(uint32_t now_ms, uint32_t last_feed_ms);

#endif /* BOOT_WATCHDOG_H */
