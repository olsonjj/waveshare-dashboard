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
                             uint32_t clean_since_ms, uint32_t last_valid_ms)
{
    /* never linked (or no unbroken clean run / no valid line yet):
     * nothing has been proven */
    if (linked_since_ms == 0 || clean_since_ms == 0 || last_valid_ms == 0)
        return false;

    /* the sustained CLEAN window must have fully elapsed: every frame
     * since clean_since_ms was contract-valid (any invalid one zeroes
     * the run's start in push_client), so this is story 23's unbroken
     * clean stream, not a merely fresh timestamp */
    if (now_ms - clean_since_ms < OTA_SELFCHECK_SUSTAINED_MS) return false;

    /* and a VALID line must have landed recently (see
     * OTA_SELFCHECK_FRESH_MS) — link liveness alone proves nothing */
    if (now_ms - last_valid_ms > OTA_SELFCHECK_FRESH_MS) return false;

    return true;
}

uint32_t ota_selfcheck_clean_run_update(uint32_t clean_since_ms,
                                        ota_clean_frame_t frame,
                                        uint32_t now_ms)
{
    if (frame == OTA_CLEAN_FRAME_BREAK) return 0;
    if (frame == OTA_CLEAN_FRAME_TRANSPARENT) return clean_since_ms;
    /* valid screen frame: start a run if none is active, else hold */
    return clean_since_ms == 0 ? now_ms : clean_since_ms;
}
