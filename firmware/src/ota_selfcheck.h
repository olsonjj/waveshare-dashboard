/*
 * ota_selfcheck.h — pure pending-verify self-validation decision.
 *
 * The rollback safety story (specs/spec-ota.md "Self-validation
 * policy"): a newly OTA-installed image booted with the pending label
 * marker armed on its otadata entry (ticket 09: the image STATE stays
 * VALID — the only state the loader boots — the marker is the pending
 * bit). An image validates itself purely app-side — clear the marker
 * — once the push socket is linked AND a sustained clean stream has
 * been received, on the order of a minute. An image that never gets
 * there is rolled back by the APP-LEVEL machinery (the prebuilt
 * stack's own bootloader rollback was proved inert — installs land
 * VALID — and the loader empirically rejects PENDING entries; so the
 * board makes a never-validating image unbootable itself, via the
 * give-up window below and the boot-attempt counter in
 * ota_otadata.h — both corrupt the entry's CRC, the loader's
 * empirically-proven rejection gate — and the previous slot boots,
 * with IDF's adopt-write healing the otadata): a bad or
 * interrupted update can never brick the board.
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

/* Bounded give-up (ticket 08 policy, ticket 09 mechanics): how long a pending (marker-carrying) image may run
 * without validating before the board corrupts the entry's stored CRC
 * (the loader's one proven rejection gate; the adopt-write self-heals)
 * and reboots to
 * the previous slot. The healthy path finishes in well under 90 s
 * (boot + Wi-Fi + the 60 s sustained window), so 10 minutes only ever
 * fires on an image that links-but-never-validates (or cannot link at
 * all) — each Wi-Fi drop restarts the 60 s window, and the bound absorbs
 * a flaky-LAN morning's worth of reconnects before giving up. SAFE-BIAS
 * TRADE-OFF (spec): a genuinely good image behind an outage longer
 * than the bound rolls back instead of validating — deliberately
 * conservative, because the server re-offers and the update simply runs
 * again, while the alternative is an unbounded window in which a broken
 * image never relinquishes the board. Measured from the first
 * selfcheck pump tick (the pump starts once push_client is ticking,
 * within seconds of boot). */
#define OTA_SELFCHECK_GIVEUP_MS 10UL * 60UL * 1000UL

/**
 * Whether a pending (marker-carrying) image has exhausted the give-up window and
 * should be marked invalid + rebooted now. first_pump_ms is the
 * millis() captured at the pump's first tick (0 = the pump has not run
 * yet, in which case the window has trivially not elapsed); the unsigned
 * subtraction is wrap-safe like every other interval here.
 */
bool ota_selfcheck_giveup_due(uint32_t now_ms, uint32_t first_pump_ms);

/**
 * Whether a pending image has proven itself and should clear the marker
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
 * validation never completes, the app-level rollback handles it: the
 * give-up window below, or the boot-attempt counter on the next reset
 * (spec safety).
 */
bool ota_selfcheck_valid_due(uint32_t now_ms, uint32_t linked_since_ms,
                             uint32_t last_line_ms);

#endif /* OTA_SELFCHECK_H */
