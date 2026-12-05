/*
 * ota_selfcheck.h — pure pending-verify self-validation decision
 * (spec-ota "Self-validation policy"): the image clears its pending
 * label marker once the push socket has been linked with a sustained
 * clean stream (~1 min). A never-validating image is rolled back by the
 * app-level machinery — the give-up window below and the boot-attempt
 * counter (both corrupt the entry CRC; see ota_otadata.h).
 *
 * Pure on purpose (the receiver's purity pattern): the board glue in
 * ota_board.cpp owns the ESP-IDF calls and hands this helper only
 * timestamps, pinned by the native Unity harness.
 */
#ifndef OTA_SELFCHECK_H
#define OTA_SELFCHECK_H

#include <stdint.h>

/* Sustained-clean-stream window (spec: "on the order of a minute"). */
#define OTA_SELFCHECK_SUSTAINED_MS 60UL * 1000UL

/* Stream-freshness bound (mirrors push_client's 15 s staleness). */
#define OTA_SELFCHECK_FRESH_MS 15UL * 1000UL

/* Bounded give-up (ticket 08 policy, ticket 09 mechanics): how long a
 * pending image may run without validating before CRC-corrupt + reboot
 * to the previous slot. The healthy path finishes well under 90 s, so
 * this only fires on an image that never validates. SAFE-BIAS: a good
 * image behind a longer outage rolls back too, and the server
 * re-offers. Measured from the pump's first tick. */
#define OTA_SELFCHECK_GIVEUP_MS 10UL * 60UL * 1000UL

/* One frame's effect on the unbroken clean-screen run. Recognized OTA
 * frames are transparent (the server interleaves them with screen
 * state during an update); invalid/dropped frames break the run. */
typedef enum {
    OTA_CLEAN_FRAME_VALID_SCREEN = 0,
    OTA_CLEAN_FRAME_TRANSPARENT,
    OTA_CLEAN_FRAME_BREAK,
} ota_clean_frame_t;

/**
 * Whether a pending image has exhausted the give-up window; 0 for
 * first_pump_ms = pump has not run yet (never due).
 */
bool ota_selfcheck_giveup_due(uint32_t now_ms, uint32_t first_pump_ms);

/**
 * Whether a pending image has proven itself and should clear the marker.
 *   now_ms           — the current tick
 *   linked_since_ms  — when the push socket linked (0 = never linked)
 *   clean_since_ms   — start of the CURRENT unbroken run of valid
 *                      screen-state frames (0 = no run in progress). The
 *                      board glue (push_client.cpp) zeroes this whenever
 *                      a frame is rejected (schema, embedded NUL,
 *                      trailing data), an oversized frame is dropped, a
 *                      blank newline arrives, or an OTA frame is dropped
 *                      (unknown op / malformed). Recognized OTA frames
 *                      are transparent: they neither start nor break the
 *                      screen-state run. The sustained window is measured
 *                      over an UNBROKEN clean run (spec-ota story 23),
 *                      so one invalid frame restarts it.
 *   last_valid_ms    — when the last contract-VALID v1 screen-state line
 *                      was processed (0 = none yet this link). The board
 *                      glue advances this only on frames
 *                      push_contract_screen() accepts: malformed,
 *                      wrong-version, and schema-invalid frames, drops,
 *                      and blanks must never advance it. A broken image
 *                      is precisely one that cannot produce valid lines,
 *                      so mere link liveness (any bytes) is not enough
 *                      to commit an update.
 *
 * "Sustained" holds by construction: linked_since resets on every
 * reconnect (which also clears the clean run), and a link whose valid
 * lines stop coming goes stale within OTA_SELFCHECK_FRESH_MS — the
 * board's staleness watchdog reconnects rather than tolerating a gap.
 */
bool ota_selfcheck_valid_due(uint32_t now_ms, uint32_t linked_since_ms,
                             uint32_t clean_since_ms, uint32_t last_valid_ms);

/* Advance the clean-run start for one frame. A valid screen frame starts
 * the run when none is active and preserves it otherwise; a transparent
 * (valid OTA) frame leaves it unchanged; a break zeroes it. */
uint32_t ota_selfcheck_clean_run_update(uint32_t clean_since_ms,
                                        ota_clean_frame_t frame,
                                        uint32_t now_ms);

#endif /* OTA_SELFCHECK_H */
