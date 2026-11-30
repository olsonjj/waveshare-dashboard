/*
 * boot_watchdog.cpp — the pure half of the boot watchdog (ticket 07):
 * one wrap-safe interval against the pinned timeout. The board half —
 * esp_task_wdt_reconfigure / _add in setup(), esp_task_wdt_reset per
 * loop() tick — lives in main.cpp and is exercised on hardware per
 * docs/OTA_VALIDATION.md step 3's automated-recovery drill.
 */
#include "boot_watchdog.h"

bool boot_wdt_trip_due(uint32_t now_ms, uint32_t last_feed_ms)
{
    return (now_ms - last_feed_ms) >= BOOT_WDT_TIMEOUT_MS;
}
