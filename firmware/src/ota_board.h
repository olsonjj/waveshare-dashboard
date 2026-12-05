/**
 * ota_board.h — board-only OTA glue: receiver seams + pending-verify.
 *
 * Binds the pure receiver (ota_receiver.h) to PSRAM staging + Update
 * commit + mbedtls SHA-256 + ESP.restart, and drives the image-
 * validation lifecycle (ticket 08 policy, ticket 09 mechanics — see
 * ota_otadata.h). The pure decisions live in ota_otadata.h and
 * ota_selfcheck.h; this file is their thin board glue, covered by the
 * on-hardware runbook (docs/OTA_VALIDATION.md) rather than host tests.
 */
#pragma once

#include <stdint.h>
#include <time.h>

namespace esp_panel::drivers {
class Backlight;   /* the Waveshare board lib's driver (CH422G switch) */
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
 * Pending-verify self-validation pump (no-op once proven, a RAM flag
 * otherwise). Timestamps from push_client's state machine.
 */
void ota_board_selfcheck_tick(bool linked, uint32_t linked_since_ms,
                              uint32_t clean_since_ms,
                              uint32_t last_valid_screen_ms);

/**
 * Transfer-inactivity pump (ticket 06); logs the abort, which the update
 * view's per-tick sampling mirrors by dropping back to the dashboard.
 */
void ota_board_transfer_tick(void);

/**
 * Execute a pending verified-image reboot (the seam only flags it; the
 * notice + ESP.restart run here, after the done status has gone out).
 */
void ota_board_reboot_pump(void);

/**
 * True while this boot is still a pending-verify image (its selfcheck
 * has not yet cleared the marker). The SYSTEM tab's soft-reboot guard:
 * a manual restart inside that window falsely rolls a good image back.
 */
bool ota_board_pending_verify(void);

/**
 * When this build was installed, if it was installed by ON-BOARD OTA:
 * the commit-time wall clock, stamped in NVS and only trusted while the
 * stored identity matches this build (see ota_board.cpp). A manual USB
 * flash has no on-board record — callers fall back to FW_BUILD_EPOCH.
 */
bool ota_board_installed_at(time_t *out_epoch);
