/**
 * ota_board.h — board-only OTA glue: receiver seams + pending-verify.
 *
 * Binds the pure receiver state machine (ota_receiver.h) to the real
 * ESP32 facilities — a PSRAM staging buffer for the transfer plus the
 * Arduino `Update` API for the single commit pass (ticket 05: no flash
 * I/O during the transfer; the install phase blanks the panel so its
 * bus contention is never visible), the core's mbedtls SHA-256, and
 * `ESP.restart` — and drives the image-validation lifecycle (ticket 08's
 * policy, ticket 09's mechanics: the prebuilt stack's installs land
 * VALID so its pending-verify/rollback chain never runs — the app itself
 * arms the pending-verify LABEL MARKER at commit (state stays VALID),
 * counts pending boots, marks itself valid by clearing the marker after
 * the self-check, and invalidates a failed pending image by deliberately
 * CORRUPTING the entry's stored CRC (the loader's one proven rejection
 * gate; the IDF adopt-write then self-heals otadata on the fallback
 * boot). The pure decisions live in ota_otadata.h
 * and ota_selfcheck.h; this file is their thin board glue.
 *
 * NOT host-testable by design (Update.h / ESP.restart do not exist off
 * the board): the decision logic it serves is pure and covered by the
 * native Unity harness; this thin adapter is covered by the
 * on-hardware runbook (docs/OTA_VALIDATION.md).
 */
#pragma once

#include <stdint.h>

namespace esp_panel::drivers {
class Backlight;   /* the Waveshare board lib's backlight driver (CH422G
                      IO-expander switch on this board) */
}

/**
 * Bind the receiver's seams to their board adapters and read the
 * running partition's OTA state (boot-time only, before the push
 * client starts). Call once from setup().
 */
void ota_board_init(void);

/**
 * Hand the board lib's backlight driver to the install phase (call from
 * setup() after Board::begin() — the driver only exists once the board
 * object has initialized it). The commit pass blanks the panel through
 * it so the install's flash-erase bus contention is never visible; a
 * null (a board built without backlight support) falls back to an
 * opaque full-screen overlay instead.
 */
void ota_board_set_backlight(esp_panel::drivers::Backlight* backlight);

/**
 * Pending-verify self-validation pump. Call from push_client_tick with
 * the live link/stream timestamps; internally a no-op once the image
 * has proven itself (or was never pending-verify to begin with), so
 * the steady-state cost is a single RAM flag check per tick.
 *
 * linked / linked_since_ms / last_line_ms come from push_client's
 * state machine: linked = socket currently up, linked_since_ms =
 * millis() at link (0 while unlinked), last_line_ms = millis() of the
 * last complete line.
 */
void ota_board_selfcheck_tick(bool linked, uint32_t linked_since_ms,
                              uint32_t last_line_ms);

/**
 * Transfer-inactivity pump (ticket 06). Call from push_client_tick —
 * exactly like the selfcheck pump above: the pure receiver decides on
 * the injected millis(), and this adapter only logs the abort (the
 * update view's own per-tick sampling drops back to the dashboard the
 * same tick, since the receiver just went idle). Internally a no-op
 * unless a transfer is active — a RAM-flag early-out plus one compare
 * per tick in the steady state.
 */
void ota_board_transfer_tick(void);

/**
 * Execute a pending verified-image reboot (the receiver's reboot seam
 * only flags it; the actual notice + ESP.restart happen here, on the
 * tick after the done status line has gone out). No-op unless the
 * receiver requested a reboot. Call from push_client_tick.
 */
void ota_board_reboot_pump(void);
