/**
 * dashboard_ui.h — tabbed dashboard: Solar telemetry, History
 * (30-day / 26-week production views), and SYSTEM (on-screen service
 * view + guarded soft-reboot escape hatch). Live data arrives via the
 * push stream setters below; every setter buffers — the 1 Hz coalesce
 * timer applies pending updates in one frame (see dashboard_ui.cpp).
 */
#ifndef DASHBOARD_UI_H
#define DASHBOARD_UI_H

#include <lvgl.h>

/* Creates the three-tab dashboard on the active screen and starts its update timer. */
void dashboard_ui_init(void);

/* Switch tabs programmatically (host simulator / tests). */
void dashboard_ui_select_tab(int idx);

/** Update the Solar tab: current power (W), energy today (Wh), peak (W),
 *  trailing-7-day energy (Wh), and a "last updated" wall-clock string.
 *  Buffers only — applied by the 1 Hz coalesce timer (full-refresh RGB
 *  makes every dirty frame a full-screen render). Under the adapter lock. */
void dashboard_ui_set_solar(uint32_t watts_now, uint32_t wh_today,
                             uint32_t watts_peak, uint32_t wh_7day,
                             const char *updated);

/** Update the generation bar chart: 96 hourly-quarter kWh bars, index 0
 *  = 12:00 AM; negative entries render no bar. Buffers only, coalesced.
 *  Under the adapter lock. */
void dashboard_ui_set_chart(const float kwh[96]);

/** Update the History tab series: 30 daily kWh totals (index 29 = today)
 *  and 26 Mon-Sun weekly totals (index 25 = current week), oldest first;
 *  negative = not recorded (renders as a gap, never 0.0). Buffers only,
 *  coalesced while visible; tab switches re-apply. Under the lock. */
void dashboard_ui_set_history(const float days_kwh[30], const float weeks_kwh[26]);

/** Switch the history chart mode (0 Daily / 1 Weekly). Host simulator /
 *  tests only — LVGL context required, applied immediately. */
void dashboard_ui_set_history_mode(int mode);

/** Show/hide the header "NETWORK LOST" pill (up=true hides). Buffers
 *  only, coalesced. Under the adapter lock. */
void dashboard_ui_set_link(bool up);

/** OTA update view (spec-ota "Board UI"): while a transfer is active the
 *  dashboard yields to a full-screen "Updating Firmware: <fw>" view with
 *  progress percent, a Reconnecting line while the link is down, an
 *  Installing state before the dark commit pass, and a Rebooting state.
 *  Buffers only, coalesced. Under the adapter lock. */
#define DASH_OTA_VIEW_OFF     0 /* live dashboard — no transfer */
#define DASH_OTA_VIEW_ACTIVE  1 /* "Updating Firmware: <fw>" + progress */
#define DASH_OTA_VIEW_REBOOT  2 /* "Rebooting" — the pre-restart notice */
#define DASH_OTA_VIEW_INSTALLING 3 /* "Installing..." — the commit phase; the
                                      panel is blanked (backlight off) for
                                      the pass itself, so this state is
                                      shown BEFORE the dark minute */

/** Set the update view state (see DASH_OTA_VIEW_*); pct shown in the
 *  ACTIVE state; fw is the incoming release identity (plain title when
 *  null/empty). */
void dashboard_ui_set_ota_view(int state, uint8_t pct, const char* fw);

/** Show/hide the full-screen opaque BLACK install-phase fallback blank
 *  (boards without a backlight driver). Applies IMMEDIATELY (the caller
 *  is about to block through the dark minute) — under the adapter lock. */
void dashboard_ui_set_screen_blank(bool blank);

/** Poll-and-consume the SYSTEM tab's soft-reboot request: true once the
 *  on-screen 3 s hold has latched (a single call flips it back to
 *  false). The dashboard shows the DASH_OTA_VIEW_REBOOT "Rebooting"
 *  notice via its coalesce timer before/at the moment this returns
 *  true; the CALLER owns the reboot: log, dwell, esp_restart() from
 *  loop() (the WDT feeder — never from an LVGL event callback). */
bool dashboard_ui_take_reboot_request(void);

#endif // DASHBOARD_UI_H
