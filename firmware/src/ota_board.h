/**
 * ota_board.h — board-only OTA glue: receiver seams + pending-verify.
 *
 * Binds the pure receiver state machine (ota_receiver.h) to the real
 * ESP32 facilities — the Arduino `Update` API for flash writes, the
 * core's mbedtls SHA-256, and `ESP.restart` — and owns the bootloader's
 * pending-verify handshake (esp_ota_mark_app_valid_cancel_rollback)
 * through the pure decision in ota_selfcheck.h.
 *
 * NOT host-testable by design (Update.h / ESP.restart do not exist off
 * the board): the decision logic it serves is pure and covered by the
 * native Unity harness; this thin adapter is covered by the
 * on-hardware runbook (docs/OTA_VALIDATION.md).
 */
#pragma once

#include <stdint.h>

/**
 * Bind the receiver's seams to their board adapters and read the
 * running partition's OTA state (boot-time only, before the push
 * client starts). Call once from setup().
 */
void ota_board_init(void);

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
 * Execute a pending verified-image reboot (the receiver's reboot seam
 * only flags it; the actual notice + ESP.restart happen here, on the
 * tick after the done status line has gone out). No-op unless the
 * receiver requested a reboot. Call from push_client_tick.
 */
void ota_board_reboot_pump(void);
