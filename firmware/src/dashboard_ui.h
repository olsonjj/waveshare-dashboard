/**
 * dashboard_ui.h — two-tab dashboard: Solar telemetry + History
 * (30-day / 26-week production views). Live data arrives via the push
 * stream setters below; every setter buffers — the 1 Hz coalesce timer
 * applies pending updates in one frame (see dashboard_ui.cpp).
 */
#ifndef DASHBOARD_UI_H
#define DASHBOARD_UI_H

#include <lvgl.h>

/* Creates the two-tab dashboard on the active screen and starts its update timer. */
void dashboard_ui_init(void);

/* Switch tabs programmatically (host simulator / tests). */
void dashboard_ui_select_tab(int idx);

/** Update the Solar tab: current power (W), energy produced today (Wh),
 *  today's peak power (W), energy over the trailing 7 days (Wh), and a
 *  wall-clock string for the last-updated pill ("--:--" when data is
 *  unavailable). Buffers only — applied by the 1 Hz coalesce timer so all
 *  per-second changes share ONE invalidated frame (full-refresh RGB makes
 *  every dirty frame a full-screen render; see dashboard_ui.cpp). Display
 *  latency ≤1 s. Must be called with the LVGL adapter lock held. */
void dashboard_ui_set_solar(uint32_t watts_now, uint32_t wh_today,
                             uint32_t watts_peak, uint32_t wh_7day,
                             const char *updated);

/** Update the generation bar chart: 96 bars, one per 15 minutes, kWh
 *  for that quarter hour, index 0 = 12:00 AM (index = hour*4 + min/15).
 *  Negative entries render no bar (future/unknown bucket); pass nullptr
 *  or an all-negative array to clear all bars. Buffers only — applied by
 *  the 1 Hz coalesce timer (≤1 s display latency), in the same frame as
 *  solar/clock updates. Must be called with the LVGL adapter lock held. */
void dashboard_ui_set_chart(const float kwh[96]);

/** Update the History tab series: 30 daily kWh totals (index 29 = today)
 *  and 26 Mon-Sun weekly kWh totals (index 25 = the current week),
 *  oldest first. Negative entries mean "not recorded" and render no bar
 *  (a missing day/week reads as a gap, never as 0.0). Buffers only —
 *  applied by the 1 Hz coalesce timer while the History tab is visible
 *  (≤1 s display latency); a tab switch re-applies immediately. Must be
 *  called with the LVGL adapter lock held. */
void dashboard_ui_set_history(const float days_kwh[30], const float weeks_kwh[26]);

/** Switch the history chart mode: 0 = Daily (30 days), 1 = Weekly
 *  (26 weeks). Host simulator / tests — on the device the chart card's
 *  DAILY / WEEKLY toggle buttons drive this. Unlike the setters above
 *  this touches live widgets immediately (no buffering), so call it
 *  ONLY from LVGL context — the LVGL task itself, or another task while
 *  holding the esp_lv_adapter lock. */
void dashboard_ui_set_history_mode(int mode);

/** Show/hide the header "NETWORK LOST" pill. up=true hides it (push link
 *  established, or the Wi-Fi handshake is still in progress at boot);
 *  up=false shows it (no credentials, refused, dropped, or stale).
 *  Buffers only — applied by the 1 Hz coalesce timer (≤1 s latency), in
 *  the same frame as other updates. Must be called with the LVGL adapter
 *  lock held. */
void dashboard_ui_set_link(bool up);

/** OTA header pill states (specs/spec-ota.md "Board UI": a minimal
 *  transfer indicator + reboot notice — no new tab, no new screen).
 *  The pill sits right of the HISTORY tab, additive to the header;
 *  when the NETWORK LOST pill is visible (mid-transfer socket drop)
 *  the OTA pill is suppressed — link-down wins (see coalesce_timer_cb). */
#define DASH_OTA_HIDDEN 0
#define DASH_OTA_ACTIVE 1 /* "UPDATE" while chunks are flowing */
#define DASH_OTA_REBOOTING 2 /* the reboot notice just before restart */

/** Show/hide/retask the header OTA pill (see the DASH_OTA_* states).
 *  Edge-driven by push_client (only when the transfer state changes,
 *  never on the 1 s path) and by the reboot adapter's notice.
 *  Buffers only — applied by the 1 Hz coalesce timer (≤1 s latency),
 *  in the same frame as other updates. Must be called with the LVGL
 *  adapter lock held. */
void dashboard_ui_set_ota(int state);

#endif // DASHBOARD_UI_H
