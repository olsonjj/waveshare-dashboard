/*
 * ota_selfcheck.cpp — pure pending-verify decision (host-testable).
 * See ota_selfcheck.h for the rollback safety rationale; no Arduino /
 * ESP-IDF includes belong here — the board glue (ota_board.cpp)
 * owns esp_ota_mark_app_valid_cancel_rollback().
 */
#include "ota_selfcheck.h"

bool ota_selfcheck_giveup_due(uint32_t now_ms, uint32_t first_pump_ms)
{
    if (first_pump_ms == 0) return false;   /* pump has not run yet */
    return now_ms - first_pump_ms >= OTA_SELFCHECK_GIVEUP_MS;
}

bool ota_selfcheck_valid_due(uint32_t now_ms, uint32_t linked_since_ms,
                             uint32_t last_valid_ms)
{
    /* never linked (or linked in the same instant with no valid line
     * yet): nothing has been proven */
    if (linked_since_ms == 0 || last_valid_ms == 0) return false;

    /* the sustained-clean-stream window must have fully elapsed */
    if (now_ms - linked_since_ms < OTA_SELFCHECK_SUSTAINED_MS) return false;

    /* and a VALID line must have landed recently (see
     * OTA_SELFCHECK_FRESH_MS) — link liveness alone proves nothing */
    if (now_ms - last_valid_ms > OTA_SELFCHECK_FRESH_MS) return false;

    return true;
}
