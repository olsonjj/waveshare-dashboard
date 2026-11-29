/*
 * ota_selfcheck.h — pure pending-verify self-validation decision.
 *
 * The rollback safety story (specs/spec-ota.md "Self-validation
 * policy"): a newly OTA-booted image starts in the bootloader's
 * ESP_OTA_IMG_PENDING_VERIFY state. It may prove itself — and only
 * then call esp_ota_mark_app_valid_cancel_rollback() — once the push
 * socket is linked AND a sustained clean stream has been received, on
 * the order of a minute. An image that never gets there stays
 * pending-verify, and the bootloader rolls it back to the previous
 * slot on the next reset: a bad or interrupted update can never brick
 * the board.
 *
 * Pure on purpose (the receiver's purity pattern): the board glue in
 * ota_board.cpp owns the ESP-IDF calls and hands this helper only
 * timestamps, so the decision itself is pinned by the native Unity
 * harness (firmware/test/test_ota_selfcheck/).
 */
#ifndef OTA_SELFCHECK_H
#define OTA_SELFCHECK_H

#include <stdint.h>

/* How long the image must hold a linked socket with a clean stream
 * before proving itself (spec: "on the order of a minute"). 60 s is
 * long enough to span many 1 s lines — the "sustained" in sustained
 * clean stream — yet short enough that a healthy image commits well
 * before any human would power-cycle the board. */
#define OTA_SELFCHECK_SUSTAINED_MS 60UL * 1000UL

/* Stream-freshness bound, mirroring push_client's 15 s staleness
 * watchdog: a last line older than this means the link is down (or
 * the watchdog is about to force a reconnect), so the stream is not
 * "clean" right now and the clock must not commit the image. */
#define OTA_SELFCHECK_FRESH_MS 15UL * 1000UL

/**
 * Whether a pending-verify image has proven itself and should call
 * esp_ota_mark_app_valid_cancel_rollback() now.
 *
 * Inputs (all millis()-domain, unsigned so the subtraction is
 * wrap-safe for intervals < 2^32, matching push_client's idiom):
 *   now_ms            — the current tick
 *   linked_since_ms  — when the push socket linked (0 = never linked)
 *   last_line_ms     — when the last complete line arrived (0 = none yet)
 *
 * "Sustained" holds by construction: push_client resets linked_since
 * on every reconnect, and a silent link goes stale and reconnects
 * within OTA_SELFCHECK_FRESH_MS — so "linked for >= 60 s with a fresh
 * last line" can only happen across a genuinely continuous stream. If
 * validation never completes, nothing here ever fires; the
 * bootloader's rollback handles it on the next reset (spec safety).
 */
bool ota_selfcheck_valid_due(uint32_t now_ms, uint32_t linked_since_ms,
                             uint32_t last_line_ms);

#endif /* OTA_SELFCHECK_H */
