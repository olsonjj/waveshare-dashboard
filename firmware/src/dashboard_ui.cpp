/**
 * dashboard_ui.cpp — v2 "Solar Ops" dashboard (800x480, dark theme):
 *   Tab 0 "SOLAR TELEMETRY" — power/yield cards + 96-bucket bar chart.
 *   Tab 1 "HISTORY"         — 30-day / 26-week views + summary cards.
 *   Tab 2 "SYSTEM"          — on-screen service view (the board goes in
 *                             a case): build identity, diagnostics, and
 *                             the hold-3 s soft-reboot escape hatch.
 * Mock values fill the cards until the first push line; a 1 s timer
 * ticks the header clock (TZ set in main.cpp).
 */
#include <time.h>
#include "dashboard_ui.h"
#include "ui_tokens.h"
#include "fw_version.h"   /* generated build identity (SYSTEM tab card) */

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cmath>

#if defined(ARDUINO)
#include <Arduino.h>             /* millis(), ESP heap getters, WiFi.RSSI */
#include <esp_heap_caps.h>
#include <esp_system.h>          /* esp_reset_reason() */
#include <esp_timer.h>           /* 64-bit uptime (millis() wraps ~49.7 d) */
#include <WiFi.h>
#include "push_client.h"         /* link state / endpoint accessors */
#include "ota_board.h"           /* pending-verify state (reboot guard) */
#include "ota_receiver.h"        /* transfer-active probe (reboot guard) */
#include "esp_lv_adapter_arduino.h"  /* bounded lock for the cross-task
                                        reboot-request consume (same
                                        pattern as the setters) */
#endif

using namespace ui;

/* build wall-clock (pre-build generated, pre_build_version.py). Fallback
 * covers a STALE header (generated before FW_BUILD_EPOCH existed and the
 * hostsim runs without a pio build); a header missing entirely is now
 * handled by the hostsim/build.sh stub, not here. */
#ifndef FW_BUILD_EPOCH
#define FW_BUILD_EPOCH (-1LL)
#endif

/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
static void *ui_alloc_bytes(size_t n)
{
#ifdef ARDUINO
    return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return malloc(n);
#endif
}

/* ---------------- small widget helpers ---------------- */
static lv_obj_t *make_panel(lv_obj_t *parent, int w, int h)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_set_size(p, w, h);
    lv_obj_set_style_pad_all(p, 0, 0);   /* children at exact coordinates */
    lv_obj_set_style_radius(p, radius_card, 0);
    lv_obj_set_style_bg_color(p, panel(), 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(p, 1, 0);
    lv_obj_set_style_border_color(p, border(), 0);
    lv_obj_set_style_border_opa(p, 110, 0);
    lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return p;
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *txt, font_e f,
                            lv_color_t color, int x, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, font(f), 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_obj_set_pos(l, x, y);
    return l;
}


static lv_obj_t *make_pill(lv_obj_t *parent, const char *text, lv_color_t fg,
                           lv_opa_t bg_opa, bool outlined = false,
                           lv_color_t bg = lv_color_black(),
                           font_e fs = FONT_SMALL)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_set_size(p, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(p, 9, 0);
    lv_obj_set_style_pad_ver(p, 4, 0);
    lv_obj_set_style_radius(p, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(p, bg, 0);
    lv_obj_set_style_bg_opa(p, bg_opa, 0);
    if (outlined) {
        lv_obj_set_style_border_color(p, fg, 0);
        lv_obj_set_style_border_width(p, 1, 0);
    } else {
        lv_obj_set_style_border_width(p, 0, 0);
    }
    lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *l = lv_label_create(p);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_color(l, fg, 0);
    lv_obj_set_style_text_font(l, font(fs), 0);
    lv_obj_center(l);
    return p;
}

/* filled "up" triangle (replaces unavailable unicode glyphs) */
static lv_obj_t *make_tri(lv_obj_t *parent, lv_color_t c, int w, int h)
{
    void *buf = ui_alloc_bytes((size_t)w * h * 4);
    lv_obj_t *cv = lv_canvas_create(parent);
    lv_canvas_set_buffer(cv, buf, w, h, LV_IMG_CF_TRUE_COLOR_ALPHA);
    lv_canvas_fill_bg(cv, c, LV_OPA_TRANSP);
    for (int y = 0; y < h; y++) {
        int span = (int)((double)(h - y) / h * w + 0.5);
        int x0 = (w - span) / 2;
        for (int x = x0; x < x0 + span; x++) {
            lv_canvas_set_px_color(cv, x, y, c);
            lv_canvas_set_px_opa(cv, x, y, LV_OPA_COVER);
        }
    }
    lv_obj_clear_flag(cv, LV_OBJ_FLAG_CLICKABLE);
    return cv;
}


static lv_obj_t *make_sun_icon(lv_obj_t *parent)
{
    static uint8_t buf[20 * 20 * 4];
    lv_obj_t *cv = lv_canvas_create(parent);
    lv_canvas_set_buffer(cv, buf, 20, 20, LV_IMG_CF_TRUE_COLOR_ALPHA);
    lv_canvas_fill_bg(cv, lv_color_black(), LV_OPA_TRANSP);
    lv_color_t c = solar_amber();
    for (int y = 0; y < 20; y++) {
        for (int x = 0; x < 20; x++) {
            double dx = x - 9.5, dy = y - 9.5;
            double d = sqrt(dx * dx + dy * dy);
            if (d <= 4.2) {
                lv_canvas_set_px_color(cv, x, y, c);
                lv_canvas_set_px_opa(cv, x, y, LV_OPA_COVER);
            } else if (d >= 6.8 && d <= 9.4) {
                double ang = atan2(dy, dx);
                int k = (int)lround(ang / (M_PI / 4));
                double dev = fabs(ang - k * (M_PI / 4));
                if (dev < 0.26 || fabs(M_PI - dev) < 0.26) {
                    lv_canvas_set_px_color(cv, x, y, c);
                    lv_canvas_set_px_opa(cv, x, y, LV_OPA_COVER);
                }
            }
        }
    }
    lv_obj_clear_flag(cv, LV_OBJ_FLAG_CLICKABLE);
    return cv;
}

/* bar-chart icon, 20x20 (HISTORY tab) */
static lv_obj_t *make_hist_icon(lv_obj_t *parent)
{
    static uint8_t buf[20 * 20 * 4];
    lv_obj_t *cv = lv_canvas_create(parent);
    lv_canvas_set_buffer(cv, buf, 20, 20, LV_IMG_CF_TRUE_COLOR_ALPHA);
    lv_canvas_fill_bg(cv, lv_color_black(), LV_OPA_TRANSP);
    lv_color_t c = solar_amber();
    static const int hgt[4] = {6, 10, 14, 18};
    for (int b = 0; b < 4; b++) {
        for (int y = 19 - hgt[b]; y <= 19; y++) {
            for (int x = b * 5; x <= b * 5 + 2; x++) {
                lv_canvas_set_px_color(cv, x, y, c);
                lv_canvas_set_px_opa(cv, x, y, LV_OPA_COVER);
            }
        }
    }
    lv_obj_clear_flag(cv, LV_OBJ_FLAG_CLICKABLE);
    return cv;
}

/* gear icon, 20x20 (SYSTEM tab) — rastered like the sun/history icons:
 * the panel fonts carry no usable gear glyph. Ring body + 8 teeth +
 * axle hole, same amber as the other tab icons. */
static lv_obj_t *make_gear_icon(lv_obj_t *parent)
{
    static uint8_t buf[20 * 20 * 4];
    lv_obj_t *cv = lv_canvas_create(parent);
    lv_canvas_set_buffer(cv, buf, 20, 20, LV_IMG_CF_TRUE_COLOR_ALPHA);
    lv_canvas_fill_bg(cv, lv_color_black(), LV_OPA_TRANSP);
    lv_color_t c = solar_amber();
    for (int y = 0; y < 20; y++) {
        for (int x = 0; x < 20; x++) {
            double dx = x - 9.5, dy = y - 9.5;
            double d = sqrt(dx * dx + dy * dy);
            bool on = false;
            if (d < 2.2) {
                on = false;                       /* axle hole      */
            } else if (d <= 5.2) {
                on = true;                        /* ring body      */
            } else if (d <= 8.4) {
                double ang = atan2(dy, dx);
                int k = (int)lround(ang / (M_PI / 4));
                double dev = fabs(ang - k * (M_PI / 4));
                on = (dev < 0.30);                /* 8 teeth        */
            }
            if (on) {
                lv_canvas_set_px_color(cv, x, y, c);
                lv_canvas_set_px_opa(cv, x, y, LV_OPA_COVER);
            }
        }
    }
    lv_obj_clear_flag(cv, LV_OBJ_FLAG_CLICKABLE);
    return cv;
}

/* Daily/Weekly toggle icons (12x12): canvas pixels cannot be restyled,
 * so they are re-rastered on state change. */
static uint8_t s_mode_icon_buf[2][12 * 12 * 4];

static void draw_mode_icon(lv_obj_t *cv, bool weekly, lv_color_t c)
{
    lv_canvas_set_buffer(cv, s_mode_icon_buf[weekly ? 1 : 0], 12, 12,
                         LV_IMG_CF_TRUE_COLOR_ALPHA);
    lv_canvas_fill_bg(cv, lv_color_black(), LV_OPA_TRANSP);
    if (!weekly) {
        static const int hgt[4] = {4, 6, 8, 10};
        for (int b = 0; b < 4; b++)
            for (int y = 11 - hgt[b]; y <= 11; y++)
                for (int x = b * 3; x <= b * 3 + 1; x++) {
                    lv_canvas_set_px_color(cv, x, y, c);
                    lv_canvas_set_px_opa(cv, x, y, LV_OPA_COVER);
                }
    } else {
        static const int hgt[3] = {4, 7, 10};
        for (int b = 0; b < 3; b++)
            for (int y = 11 - hgt[b]; y <= 11; y++)
                for (int x = b * 4; x <= b * 4 + 2; x++) {
                    lv_canvas_set_px_color(cv, x, y, c);
                    lv_canvas_set_px_opa(cv, x, y, LV_OPA_COVER);
                }
    }
}


static lv_obj_t *make_dash(lv_obj_t *parent, lv_color_t c, int line_w,
                           int x, int y, int w_pt, int h_pt,
                           int dash_w, int dash_gap)
{
    lv_obj_t *ln = lv_line_create(parent);
    lv_point_t *pts = (lv_point_t *)ui_alloc_bytes(sizeof(lv_point_t) * 2);
    pts[0].x = 0; pts[0].y = 0;
    pts[1].x = (lv_coord_t)w_pt; pts[1].y = (lv_coord_t)h_pt;
    lv_line_set_points(ln, pts, 2);
    lv_obj_set_pos(ln, x, y);
    lv_obj_set_size(ln, w_pt > 0 ? w_pt : 1, h_pt > 0 ? h_pt : 1);
    lv_obj_set_style_line_color(ln, c, 0);
    lv_obj_set_style_line_width(ln, line_w, 0);
    lv_obj_set_style_line_dash_width(ln, dash_w, 0);
    lv_obj_set_style_line_dash_gap(ln, dash_gap, 0);
    lv_obj_clear_flag(ln, LV_OBJ_FLAG_CLICKABLE);
    return ln;
}

/* ------------------------------------------------------------------ */
/* module state & chart geometry                                       */
/* ------------------------------------------------------------------ */
static lv_obj_t *tab_btn[3];
static lv_obj_t *tab_icon[3];    /* canvas icons — dimmed on inactive tabs */
static lv_obj_t *tab_foot[3];    /* bottom strips — square the lower corners */
static lv_obj_t *tab_underline[3];
static lv_obj_t *s_power_val_lbl = nullptr;   /* kW value */
static lv_obj_t *s_power_peak_lbl = nullptr;  /* peak row */
static lv_obj_t *s_power_unit_lbl = nullptr;  /* kW unit; re-aligned each update */
static lv_obj_t *s_yield_val_lbl = nullptr;   /* kWh value */
static lv_obj_t *s_yield_7d_lbl = nullptr;    /* 7-day bottom stat */
static lv_obj_t *s_yield_unit_lbl = nullptr;
static lv_obj_t *s_power_upd_lbl = nullptr;  /* last-updated pill label */
static lv_obj_t *s_link_pill = nullptr;      /* NETWORK LOST pill */
static lv_obj_t *s_ota_view = nullptr;       /* full-screen update view */
static lv_obj_t *s_ota_title_lbl = nullptr;
static lv_obj_t *s_ota_prog_lbl = nullptr;
static lv_obj_t *s_ota_reconn_lbl = nullptr; /* Reconnecting line */
static lv_obj_t *s_screen_blank = nullptr;   /* install-phase black cover */

/* ---- coalesced update buffers ---------------------------------------
 * Full-refresh RGB mode makes every invalidation a full 800x480 re-render
 * + scanout wait, so all public setters only buffer; a single 1 Hz timer
 * applies everything pending in one invalidated frame. */
static struct {
    bool pending;
    uint32_t watts_now, wh_today, watts_peak, wh_7day;
    char updated[16];
} s_pend_solar;
static bool s_pend_chart_pending;
static float s_pend_chart[96];        /* -1.0f = no bar */
static struct { bool pending; bool up; } s_pend_link;
static struct { bool pending; int state; uint8_t pct; char fw[40]; } s_pend_ota;

/* history series (30 days / 26 weeks, -1.0f = not recorded); doubles as
 * the applied state so tab/mode switches re-render without a fresh line */
static float s_hist_days[30];
static float s_hist_weeks[26];
static bool s_hist_pending;

static bool s_solar_ever_set, s_chart_ever_set;

static void apply_chart(const float kwh[96]);
static void apply_history(void);
static void apply_solar(uint32_t, uint32_t, uint32_t, uint32_t, const char *);
static void apply_system(void);
static void cancel_hold(void);

static lv_obj_t *tab_title[3];
static lv_obj_t *panel_solar, *panel_history, *panel_system;
static lv_obj_t *clock_label;
static int sel_tab = 0;

/* plot placed at (14,38) inside the chart card */
static constexpr int CH_W = 748, CH_H = 214;
static constexpr int PAD_L = 40, PAD_R = 12, PAD_T = 8, PAD_B = 24;
static constexpr int PLOT_W = CH_W - PAD_L - PAD_R;   /* 696 */
static constexpr int PLOT_H = CH_H - PAD_T - PAD_B;   /* 182 */

/* 15-minute bar chart, index = hour*4 + min/15. */
static constexpr int N_BUCKETS  = 96;
static constexpr int BAR_SLOT   = PLOT_W / N_BUCKETS;  /* 7 px per bucket */
static constexpr int BAR_W      = 5;                   /* bar width, px  */
static constexpr int N_YLBL     = 5;                   /* 0..ymax, 4 intervals */

static lv_obj_t *s_bucket_bar[N_BUCKETS];   /* bottom-anchored bar objects */
static lv_obj_t *s_y_lbl[N_YLBL];           /* y-axis labels (text only)  */
static lv_obj_t *s_now_line;               /* current-time marker (2 px) */

/* ---- history tab geometry ----------------------------------------
 * One pooled bar set shared by Daily (30 bars) and Weekly (26 bars) in
 * the same plot box; last index = the LIVE period (green). */
static constexpr int N_HIST_DAYS  = 30;
static constexpr int N_HIST_WEEKS = 26;
static constexpr int N_HIST_BARS  = 30;    /* pooled bar objects          */
static constexpr int N_HIST_XLBL  = 7;
static constexpr int HIST_SLOT_D = 23, HIST_BAR_W_D = 15;
static constexpr int HIST_SLOT_W = 26, HIST_BAR_W_W = 18;

static int hist_mode = 0;

static int hist_n(void)     { return hist_mode == 0 ? N_HIST_DAYS : N_HIST_WEEKS; }
static int hist_slot(void)  { return hist_mode == 0 ? HIST_SLOT_D : HIST_SLOT_W; }
static int hist_bar_w(void) { return hist_mode == 0 ? HIST_BAR_W_D : HIST_BAR_W_W; }
static int hist_bar_left(int i)
{
    /* bars centered in slots (mode-dependent side margin) */
    return PAD_L + (hist_mode == 0 ? 3 : 10) + i * hist_slot() + 4;
}

static float hist_chart_ymax(float peak_kwh)
{
    float step = hist_mode == 0 ? 4.0f : 40.0f;
    float ymax = step * ceilf(peak_kwh / step);
    return ymax < step ? step : ymax;
}

static lv_obj_t *s_hist_bar[N_HIST_BARS];
static lv_obj_t *s_hist_y_lbl[N_YLBL];
static lv_obj_t *s_hist_x_lbl[N_HIST_XLBL];
static lv_obj_t *s_hist_title_lbl;
static lv_obj_t *s_hist_mode_btn[2];        /* DAILY / WEEKLY toggle       */
static lv_obj_t *s_hist_mode_lbl[2];
static lv_obj_t *s_hist_mode_icon[2];
static lv_obj_t *s_hist_total_title_lbl;
static lv_obj_t *s_hist_total_pill_lbl;     /* coverage ("14 / 30 days")  */
static lv_obj_t *s_hist_total_val_lbl, *s_hist_total_unit_lbl;
static lv_obj_t *s_hist_total_avg_lbl;
static lv_obj_t *s_hist_best_title_lbl;
static lv_obj_t *s_hist_best_val_lbl, *s_hist_best_unit_lbl;
static lv_obj_t *s_hist_best_date_lbl;

/* ---- system tab (on-screen service / escape hatch) ----------------
 * Values refresh from the 1 Hz coalesce timer while the tab is visible
 * (text labels only); the soft reboot is a 3 s hold with a progress
 * bar; the latch only raises a buffered flag — main.cpp (loop task,
 * the WDT feeder) dwells on the "Rebooting" notice and restarts. */
static constexpr uint32_t REBOOT_HOLD_MS = 3000;
enum {
    SYS_UPTIME = 0, SYS_RESET, SYS_HEAP, SYS_PSRAM,
    SYS_RSSI, SYS_PUSH, SYS_SERVER, SYS_LINE_N
};
static lv_obj_t *s_sys_val[SYS_LINE_N];
static lv_obj_t *s_sys_build_lbl;     /* "Updated/Built <date>" (BUILD IDENTITY card) */
static lv_obj_t *s_reboot_btn, *s_reboot_lbl;
static lv_obj_t *s_reboot_bar;        /* hold progress (hidden unless held) */
static lv_obj_t *s_reboot_hint_lbl;   /* hold instruction or disable reason */
static bool s_hold_active = false;
static uint32_t s_hold_start_ms = 0;
/* buffered soft-reboot request: s_pend_reboot_latch is set by the hold
 * latch and applied by the coalesce timer (which then raises
 * s_reboot_requested for main.cpp's loop to consume) */
static bool s_pend_reboot_latch = false;
static bool s_reboot_requested = false;
static int s_view_applied = DASH_OTA_VIEW_OFF;   /* last applied ota view */

/* Position the current-time line inside the current 15-min bucket's
 * 5-px bar (sweeps flush left→right across the 15 minutes). */
static void update_now_line(void)
{
    if (!s_now_line) return;
    time_t now = time(nullptr);
    struct tm tmbuf;
    localtime_r(&now, &tmbuf);
    int tod = tmbuf.tm_hour * 60 + tmbuf.tm_min;
    int bucket = tod / 15;
    int m = tod % 15;                               /* minutes into block */
    int bar_left = PAD_L + bucket * BAR_SLOT + (BAR_SLOT - BAR_W) / 2;
    int x = bar_left + m * (BAR_W - 2) / 14;        /* flush inside the bar */
    lv_obj_set_pos(s_now_line, x, PAD_T);
}

/* ------------------------------------------------------------------ */
/* tabs                                                                */
/* ------------------------------------------------------------------ */
/* Folder-tab footprint: LVGL v8's radius style is uniform, so a
 * chip-colored strip across the bottom rows squares the lower corners —
 * both idle and active tabs read as tabs anchored to the tab row, not
 * floating rounded buttons. Non-clickable; color tracked in select_tab. */
static void tab_foot_create(lv_obj_t *btn, int idx, int w)
{
    lv_obj_t *foot = lv_obj_create(btn);
    lv_obj_set_size(foot, w, 11);
    lv_obj_set_pos(foot, 0, 44 - 11);
    lv_obj_set_style_radius(foot, 0, 0);
    lv_obj_set_style_bg_opa(foot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(foot, 0, 0);
    lv_obj_set_style_pad_all(foot, 0, 0);
    lv_obj_clear_flag(foot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    tab_foot[idx] = foot;
}

static void select_tab(int idx)
{
    sel_tab = idx;
    for (int i = 0; i < 3; i++) {
        bool on = (i == sel_tab);
        /* idle tabs still read as tabs: a quiet slate chip, one step
         * fainter than the active amber fill */
        lv_obj_set_style_bg_color(tab_btn[i], on ? amber_tint() : tab_idle(), 0);
        lv_obj_set_style_bg_opa(tab_btn[i], LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(tab_foot[i], on ? amber_tint() : tab_idle(), 0);
        lv_obj_set_style_img_opa(tab_icon[i], on ? LV_OPA_COVER : LV_OPA_40, 0);
        lv_obj_set_style_text_color(tab_title[i],
                                    on ? solar_amber() : text_dim(), 0);
        if (on) lv_obj_clear_flag(tab_underline[i], LV_OBJ_FLAG_HIDDEN);
        else    lv_obj_add_flag(tab_underline[i], LV_OBJ_FLAG_HIDDEN);
    }
    /* the incoming panel re-applies the latest buffered data in this
     * single render frame (PERFORMANCE.md) */
    if (sel_tab == 0) {
        lv_obj_clear_flag(panel_solar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(panel_history, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(panel_system, LV_OBJ_FLAG_HIDDEN);
        if (s_solar_ever_set) {
            apply_solar(s_pend_solar.watts_now, s_pend_solar.wh_today,
                        s_pend_solar.watts_peak, s_pend_solar.wh_7day,
                        s_pend_solar.updated);
            s_pend_solar.pending = false;
        }
        if (s_chart_ever_set) {
            apply_chart(s_pend_chart);
            s_pend_chart_pending = false;
        }
    } else if (sel_tab == 1) {
        lv_obj_clear_flag(panel_history, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(panel_solar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(panel_system, LV_OBJ_FLAG_HIDDEN);
        apply_history();
        s_hist_pending = false;
    } else {
        lv_obj_clear_flag(panel_system, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(panel_solar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(panel_history, LV_OBJ_FLAG_HIDDEN);
        apply_system();               /* fresh diagnostics on entry */
    }
}

static void tab_click_cb(lv_event_t *e)
{
    select_tab((int)(intptr_t)lv_event_get_user_data(e));
}

/* Daily/Weekly toggle: re-renders the whole history view in one frame */
static void hist_mode_cb(lv_event_t *e)
{
    int m = (int)(intptr_t)lv_event_get_user_data(e);
    if (m == hist_mode) return;
    hist_mode = m;
    apply_history();
}

/* ------------------------------------------------------------------ */
/* header                                                              */
/* ------------------------------------------------------------------ */
static void build_header(lv_obj_t *scr)
{
    lv_obj_t *header = lv_obj_create(scr);
    lv_obj_set_size(header, 800, 52);
    lv_obj_set_pos(header, 0, 0);
    lv_obj_set_style_bg_color(header, panel_deep(), 0);
    lv_obj_set_style_bg_opa(header, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(header, 0, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    /* --- tab 0: SOLAR TELEMETRY --- */
    lv_obj_t *b0 = lv_btn_create(header);
    tab_btn[0] = b0;
    lv_obj_set_size(b0, 258, 44);
    lv_obj_set_pos(b0, 12, 4);
    lv_obj_set_style_radius(b0, 10, 0);
    lv_obj_set_style_bg_color(b0, amber_tint(), 0);
    lv_obj_set_style_bg_opa(b0, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(b0, 0, 0);
    lv_obj_set_style_border_width(b0, 0, 0);
    lv_obj_set_style_pad_all(b0, 0, 0);

    lv_obj_t *sun = make_sun_icon(b0);
    lv_obj_align(sun, LV_ALIGN_LEFT_MID, 12, 0);
    tab_icon[0] = sun;

    lv_obj_t *t0 = lv_label_create(b0);
    tab_title[0] = t0;
    lv_label_set_text(t0, "SOLAR TELEMETRY");
    lv_obj_set_style_text_font(t0, font(FONT_TITLE), 0);
    lv_obj_set_style_text_color(t0, solar_amber(), 0);
    lv_obj_align_to(t0, sun, LV_ALIGN_OUT_RIGHT_MID, 8, 0);

    lv_obj_t *live = make_pill(b0, "LIVE", lv_color_hex(0x1A1206), LV_OPA_COVER,
                               false, solar_amber());
    lv_obj_align(live, LV_ALIGN_RIGHT_MID, -10, 0);

    lv_obj_add_event_cb(b0, tab_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)0);
    tab_foot_create(b0, 0, 258);

    /* --- tab 1: HISTORY --- */
    lv_obj_t *b1 = lv_btn_create(header);
    tab_btn[1] = b1;
    lv_obj_set_size(b1, 156, 44);
    lv_obj_set_pos(b1, 278, 4);
    lv_obj_set_style_radius(b1, 10, 0);
    lv_obj_set_style_bg_color(b1, amber_tint(), 0);
    lv_obj_set_style_bg_opa(b1, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(b1, 0, 0);
    lv_obj_set_style_border_width(b1, 0, 0);
    lv_obj_set_style_pad_all(b1, 0, 0);

    lv_obj_t *hist_ico = make_hist_icon(b1);
    lv_obj_align(hist_ico, LV_ALIGN_LEFT_MID, 12, 0);
    tab_icon[1] = hist_ico;

    lv_obj_t *t1 = lv_label_create(b1);
    tab_title[1] = t1;
    lv_label_set_text(t1, "HISTORY");
    lv_obj_set_style_text_font(t1, font(FONT_TITLE), 0);
    lv_obj_set_style_text_color(t1, text_dim(), 0);
    lv_obj_align_to(t1, hist_ico, LV_ALIGN_OUT_RIGHT_MID, 8, 0);

    lv_obj_add_event_cb(b1, tab_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    tab_foot_create(b1, 1, 156);

    /* --- underlines (header children; hidden unless active) --- */
    lv_obj_t *ul0 = lv_obj_create(header);
    lv_obj_set_size(ul0, 258, 3);
    lv_obj_set_pos(ul0, 12, 49);
    lv_obj_set_style_bg_color(ul0, solar_amber(), 0);
    lv_obj_set_style_bg_opa(ul0, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(ul0, 0, 0);
    lv_obj_set_style_border_width(ul0, 0, 0);
    lv_obj_clear_flag(ul0, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    tab_underline[0] = ul0;

    lv_obj_t *ul1 = lv_obj_create(header);
    lv_obj_set_size(ul1, 156, 3);
    lv_obj_set_pos(ul1, 278, 49);
    lv_obj_set_style_bg_color(ul1, solar_amber(), 0);
    lv_obj_set_style_bg_opa(ul1, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(ul1, 0, 0);
    lv_obj_set_style_border_width(ul1, 0, 0);
    lv_obj_clear_flag(ul1, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(ul1, LV_OBJ_FLAG_HIDDEN);
    tab_underline[1] = ul1;

    /* --- tab 2: SYSTEM --- */
    lv_obj_t *b2 = lv_btn_create(header);
    tab_btn[2] = b2;
    lv_obj_set_size(b2, 118, 44);
    lv_obj_set_pos(b2, 444, 4);
    lv_obj_set_style_radius(b2, 10, 0);
    lv_obj_set_style_bg_color(b2, amber_tint(), 0);
    lv_obj_set_style_bg_opa(b2, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(b2, 0, 0);
    lv_obj_set_style_border_width(b2, 0, 0);
    lv_obj_set_style_pad_all(b2, 0, 0);

    lv_obj_t *gear = make_gear_icon(b2);
    lv_obj_align(gear, LV_ALIGN_LEFT_MID, 12, 0);
    tab_icon[2] = gear;

    lv_obj_t *t2 = lv_label_create(b2);
    tab_title[2] = t2;
    lv_label_set_text(t2, "SYSTEM");
    lv_obj_set_style_text_font(t2, font(FONT_TITLE), 0);
    lv_obj_set_style_text_color(t2, text_dim(), 0);
    lv_obj_align_to(t2, gear, LV_ALIGN_OUT_RIGHT_MID, 8, 0);

    lv_obj_add_event_cb(b2, tab_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)2);
    tab_foot_create(b2, 2, 118);

    lv_obj_t *ul2 = lv_obj_create(header);
    lv_obj_set_size(ul2, 118, 3);
    lv_obj_set_pos(ul2, 444, 49);
    lv_obj_set_style_bg_color(ul2, solar_amber(), 0);
    lv_obj_set_style_bg_opa(ul2, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(ul2, 0, 0);
    lv_obj_set_style_border_width(ul2, 0, 0);
    lv_obj_clear_flag(ul2, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(ul2, LV_OBJ_FLAG_HIDDEN);
    tab_underline[2] = ul2;

    /* --- right cluster: clock --- */

    s_link_pill = make_pill(header, "NETWORK LOST", color_alert(), opa_tint_14,
                            true, danger_tint(), FONT_BODY);
    /* placement provisional: re-pinned onto the screen (bottom banner)
     * in dashboard_ui_init — the SYSTEM tab collides with this spot */
    lv_obj_align(s_link_pill, LV_ALIGN_RIGHT_MID, -170, 0);
    lv_obj_add_flag(s_link_pill, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *clk = lv_obj_create(header);
    lv_obj_set_size(clk, 118, 32);
    lv_obj_align(clk, LV_ALIGN_RIGHT_MID, -14, 0);
    lv_obj_set_style_pad_all(clk, 0, 0);
    lv_obj_set_style_bg_color(clk, background(), 0);
    lv_obj_set_style_bg_opa(clk, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(clk, radius_ctrl, 0);
    lv_obj_set_style_border_color(clk, border(), 0);
    lv_obj_set_style_border_width(clk, 1, 0);
    lv_obj_clear_flag(clk, LV_OBJ_FLAG_SCROLLABLE);
    clock_label = make_label(clk, "14:38:22", FONT_BODY, text(), 0, 0);
    lv_obj_center(clock_label);
}

/* ------------------------------------------------------------------ */
/* solar tab                                                           */
/* ------------------------------------------------------------------ */
static void card_accent(lv_obj_t *card, lv_color_t c, int h = 106)
{
    lv_obj_t *a = lv_obj_create(card);
    lv_obj_set_size(a, 4, h);
    lv_obj_align(a, LV_ALIGN_LEFT_MID, 2, 0);
    lv_obj_set_style_bg_color(a, c, 0);
    lv_obj_set_style_bg_opa(a, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(a, 2, 0);
    lv_obj_set_style_border_width(a, 0, 0);
    lv_obj_clear_flag(a, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
}

static void build_power_card(lv_obj_t *parent)
{
    lv_obj_t *card = make_panel(parent, 380, 132);
    lv_obj_set_pos(card, 12, 10);
    card_accent(card, color_power());

    lv_obj_t *title_lbl = make_label(card, "CURRENT POWER", FONT_BODY, text_dim(), 20, 10);

    lv_obj_t *pill = make_pill(card, "Last updated: --:--", solar_amber(), opa_tint_14,
                               false, amber_tint());
    lv_obj_align_to(pill, title_lbl, LV_ALIGN_OUT_RIGHT_MID, 10, 0);
    s_power_upd_lbl = lv_obj_get_child(pill, 0);   /* the pill's label */

    lv_obj_t *val = make_label(card, "3.84", FONT_HERO, color_power(), 20, 36);
    s_power_val_lbl = val;
    lv_obj_t *unit = make_label(card, "kW", FONT_TITLE, text_dim(), 0, 0);
    lv_obj_align_to(unit, val, LV_ALIGN_OUT_RIGHT_BOTTOM, 12, -14);
    s_power_unit_lbl = unit;

    lv_obj_t *tri = make_tri(card, green(), 10, 8);
    lv_obj_align(tri, LV_ALIGN_BOTTOM_LEFT, 20, -12);
    lv_obj_t *peak = make_label(card, "Peak -.- kW", FONT_BODY, green(), 0, 0);
    s_power_peak_lbl = peak;
    lv_obj_align_to(peak, tri, LV_ALIGN_OUT_RIGHT_MID, 6, 0);
}

static void build_yield_card(lv_obj_t *parent)
{
    lv_obj_t *card = make_panel(parent, 384, 132);
    lv_obj_set_pos(card, 404, 10);
    card_accent(card, color_yield());

    make_label(card, "TOTAL YIELD TODAY", FONT_BODY, text_dim(), 20, 10);

    lv_obj_t *val = make_label(card, "21.65", FONT_HERO, text(), 20, 36);
    s_yield_val_lbl = val;
    lv_obj_t *unit = make_label(card, "kWh", FONT_TITLE, color_yield(), 0, 0);
    lv_obj_align_to(unit, val, LV_ALIGN_OUT_RIGHT_BOTTOM, 12, -14);
    s_yield_unit_lbl = unit;

    /* bottom stat, mirroring the power card's Peak row */
    lv_obj_t *tri = make_tri(card, green(), 10, 8);
    lv_obj_align(tri, LV_ALIGN_BOTTOM_LEFT, 20, -12);
    lv_obj_t *seven = make_label(card, "7 Day Yield --.-- kWh", FONT_BODY, green(), 0, 0);
    s_yield_7d_lbl = seven;
    lv_obj_align_to(seven, tri, LV_ALIGN_OUT_RIGHT_MID, 6, 0);
}

/* default grid 0..2 kWh in 0.5 steps (also the all-missing fallback) */
static float chart_ymax(float peak_kwh)
{
    /* round up to a 2.0 kWh multiple so the 4-interval labels stay clean */
    float ymax = 2.0f * ceilf(peak_kwh / 2.0f);
    return ymax < 2.0f ? 2.0f : ymax;
}

static void build_chart_card(lv_obj_t *parent)
{
    lv_obj_t *card = make_panel(parent, 776, 266);
    lv_obj_set_pos(card, 12, 154);

    make_label(card, "SOLAR GENERATION - TODAY", FONT_TITLE, text(), 18, 10);

    /* chart-local coordinates for children */
    lv_obj_t *plot = lv_obj_create(card);
    lv_obj_set_size(plot, CH_W, CH_H);
    lv_obj_set_pos(plot, 14, 38);
    lv_obj_set_style_pad_all(plot, 0, 0);
    lv_obj_set_style_bg_opa(plot, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(plot, 0, 0);
    lv_obj_set_style_radius(plot, 0, 0);
    lv_obj_clear_flag(plot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);


    for (int k = 1; k < N_YLBL; k++) {
        make_dash(plot, grid(), 1, PAD_L,
                  PAD_T + PLOT_H - k * PLOT_H / 4, PLOT_W, 0, 3, 5);
    }
    lv_obj_t *base = lv_obj_create(plot);
    lv_obj_set_size(base, PLOT_W, 1);
    lv_obj_set_pos(base, PAD_L, PAD_T + PLOT_H);
    lv_obj_set_style_pad_all(base, 0, 0);
    lv_obj_set_style_bg_color(base, border(), 0);
    lv_obj_set_style_bg_opa(base, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(base, 0, 0);
    lv_obj_set_style_border_width(base, 0, 0);
    lv_obj_clear_flag(base, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    /* current-time marker (positioned each tick; green = live) */
    s_now_line = lv_obj_create(plot);
    lv_obj_set_size(s_now_line, 2, PLOT_H);
    lv_obj_set_pos(s_now_line, PAD_L, PAD_T);
    lv_obj_set_style_pad_all(s_now_line, 0, 0);
    lv_obj_set_style_bg_color(s_now_line, green(), 0);
    lv_obj_set_style_bg_opa(s_now_line, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_now_line, 0, 0);
    lv_obj_set_style_border_width(s_now_line, 0, 0);
    lv_obj_clear_flag(s_now_line, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    update_now_line();

    /* one bottom-anchored bar per bucket; heights set by set_chart */
    for (int i = 0; i < N_BUCKETS; i++) {
        lv_obj_t *b = lv_obj_create(plot);
        lv_obj_set_size(b, BAR_W, 0);
        lv_obj_set_pos(b, PAD_L + i * BAR_SLOT + (BAR_SLOT - BAR_W) / 2,
                       PAD_T + PLOT_H);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_set_style_radius(b, 3, 0);
        lv_obj_set_style_bg_color(b, yellow(), 0);
        lv_obj_set_style_bg_grad_color(b, color_power(), 0);
        lv_obj_set_style_bg_grad_dir(b, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(b, 0, 0);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
        s_bucket_bar[i] = b;
    }

    /* y-axis labels, left gutter, right-aligned */
    for (int k = 0; k < N_YLBL; k++) {
        lv_obj_t *l = lv_label_create(card);
        lv_obj_set_style_text_font(l, font(FONT_BODY), 0);
        lv_obj_set_style_text_color(l, text_faint(), 0);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_size(l, 30, LV_SIZE_CONTENT);
        lv_obj_set_pos(l, 14 + PAD_L - 36,
                       38 + PAD_T + PLOT_H - k * PLOT_H / 4 - 7);
        s_y_lbl[k] = l;
    }

    /* x-axis labels: one every 3 hours = 12 bucket slots */
    static const char *const XTXT[8] =
        {"12a", "3a", "6a", "9a", "12p", "3p", "6p", "9p"};
    for (int k = 0; k < 8; k++) {
        lv_point_t sz;
        lv_txt_get_size(&sz, XTXT[k], font(FONT_SMALL),
                        0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int cx = 14 + PAD_L + k * 12 * BAR_SLOT + BAR_SLOT / 2;
        make_label(card, XTXT[k], FONT_SMALL, text_faint(),
                   cx - sz.x / 2, 38 + PAD_T + PLOT_H + 7);
    }

    apply_chart(nullptr);
}

/* Internal: applies chart state; 1 Hz timer + once at build. */
static void apply_chart(const float kwh[N_BUCKETS])
{
    if (!s_bucket_bar[0] || !s_y_lbl[0]) return;   /* init not run yet */

    float peak = 0.0f;
    if (kwh) {
        for (int i = 0; i < N_BUCKETS; i++) {
            if (kwh[i] > peak) peak = kwh[i];
        }
    }
    float ymax = chart_ymax(peak);

    for (int i = 0; i < N_BUCKETS; i++) {
        lv_obj_t *b = s_bucket_bar[i];
        if (!kwh || kwh[i] < 0.0f) {            /* missing bucket: no bar */
            lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        int h = (int)(kwh[i] / ymax * (float)PLOT_H + 0.5f);
        if (h < 2) h = 2;                        /* visible stub at 0.0 */
        if (h > PLOT_H) h = PLOT_H;
        lv_obj_set_height(b, h);
        lv_obj_set_y(b, PAD_T + PLOT_H - h);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_HIDDEN);
    }

    for (int k = 0; k < N_YLBL; k++) {
        float v = ymax * (float)k / 4.0f;
        char yl[8];
        if (v == floorf(v)) snprintf(yl, sizeof(yl), "%d", (int)v);
        else                snprintf(yl, sizeof(yl), "%.1f", v);
        lv_label_set_text(s_y_lbl[k], yl);
    }
}

/* Public setter: buffers only, applied by the 1 Hz coalesce timer. */
void dashboard_ui_set_chart(const float kwh[N_BUCKETS])
{
    s_chart_ever_set = true;
    for (int i = 0; i < N_BUCKETS; i++)
        s_pend_chart[i] = (kwh && kwh[i] >= 0.0f) ? kwh[i] : -1.0f;
    s_pend_chart_pending = true;
}

/* Public setter: buffers only; negative entries mean "not recorded". */
void dashboard_ui_set_history(const float days_kwh[30], const float weeks_kwh[26])
{
    for (int i = 0; i < N_HIST_DAYS; i++)
        s_hist_days[i] = (days_kwh && days_kwh[i] >= 0.0f)
                           ? days_kwh[i] : -1.0f;
    for (int i = 0; i < N_HIST_WEEKS; i++)
        s_hist_weeks[i] = (weeks_kwh && weeks_kwh[i] >= 0.0f)
                           ? weeks_kwh[i] : -1.0f;
    s_hist_pending = true;
}

/* ------------------------------------------------------------------ */
/* history tab                                                         */
/* ------------------------------------------------------------------ */
static const char *const MONTH_ABBR[12] = {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
};

/* `days_back` calendar days before `today`, local time, hour pinned to
 * noon so a DST fold can't shift the result across a date boundary.
 * mktime normalizes tm_mday/tm_mon/tm_year in place. */
static struct tm local_date_offset(const struct tm *today, int days_back)
{
    struct tm t = *today;
    t.tm_mday -= days_back;
    t.tm_hour = 12;
    t.tm_min = 0;
    t.tm_sec = 0;
    (void)mktime(&t);
    return t;
}

static void style_mode_btn(int i, bool active)
{
    lv_obj_set_style_bg_color(s_hist_mode_btn[i], amber_tint(), 0);
    lv_obj_set_style_bg_opa(s_hist_mode_btn[i],
                            active ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(s_hist_mode_btn[i],
                                  active ? solar_amber() : border(), 0);
    lv_obj_set_style_border_width(s_hist_mode_btn[i], 1, 0);
    lv_obj_set_style_text_color(s_hist_mode_lbl[i],
                                active ? solar_amber() : text_dim(), 0);
    draw_mode_icon(s_hist_mode_icon[i], i == 1,
                   active ? solar_amber() : text_dim());
}

/* Internal: applies the buffered history state; at build, by the 1 Hz
 * timer while visible, and immediately on tab/mode switches. */
static void apply_history(void)
{
    if (!s_hist_bar[0]) return;   /* init not run yet */

    const bool daily = (hist_mode == 0);
    const float *v = daily ? s_hist_days : s_hist_weeks;
    const int n = hist_n();
    const int last = n - 1;

    /* mode chrome */
    lv_label_set_text(s_hist_title_lbl, daily
        ? "SOLAR GENERATION - 30 DAYS" : "SOLAR GENERATION - 26 WEEKS");
    lv_label_set_text(s_hist_total_title_lbl, daily
        ? "30 DAY TOTAL" : "26 WEEK TOTAL");
    lv_label_set_text(s_hist_best_title_lbl, daily
        ? "BEST DAY" : "BEST WEEK");
    /* restyle (re-rasterizing the canvas icons) only on mode switches */
    static int styled_mode = -1;
    if (styled_mode != hist_mode) {
        for (int i = 0; i < 2; i++) style_mode_btn(i, i == hist_mode);
        styled_mode = hist_mode;
    }

    /* window stats */
    float peak = 0.0f, total = 0.0f;
    int count = 0, best = -1;
    for (int i = 0; i < n; i++) {
        if (v[i] >= 0.0f) {
            count++;
            total += v[i];
            if (v[i] > peak) { peak = v[i]; best = i; }
        }
    }
    /* all-zero window: anchor BEST to the live period, not -1 */
    if (count > 0 && best < 0) best = last;
    float ymax = hist_chart_ymax(peak);

    /* completed periods amber gradient, live period green */
    for (int i = 0; i < N_HIST_BARS; i++) {
        lv_obj_t *b = s_hist_bar[i];
        if (i >= n || v[i] < 0.0f) {   /* unused slot / not recorded */
            lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_set_width(b, hist_bar_w());
        lv_obj_set_x(b, hist_bar_left(i));
        if (i == last) {               /* today / current week: live */
            lv_obj_set_style_bg_color(b, color_yield(), 0);
            lv_obj_set_style_bg_grad_dir(b, LV_GRAD_DIR_NONE, 0);
        } else {                        /* completed period */
            lv_obj_set_style_bg_color(b, yellow(), 0);
            lv_obj_set_style_bg_grad_color(b, color_power(), 0);
            lv_obj_set_style_bg_grad_dir(b, LV_GRAD_DIR_VER, 0);
        }
        int h = (int)(v[i] / ymax * (float)PLOT_H + 0.5f);
        if (h < 2) h = 2;               /* visible stub at 0.0 kWh */
        if (h > PLOT_H) h = PLOT_H;
        lv_obj_set_height(b, h);
        lv_obj_set_y(b, PAD_T + PLOT_H - h);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_HIDDEN);
    }

    /* y-axis labels (4 exact intervals, integers in both modes) */
    for (int k = 0; k < N_YLBL; k++) {
        float val = ymax * (float)k / 4.0f;
        char yl[10];
        if (val == floorf(val)) snprintf(yl, sizeof(yl), "%d", (int)val);
        else                     snprintf(yl, sizeof(yl), "%.1f", val);
        lv_label_set_text(s_hist_y_lbl[k], yl);
    }

    /* dates anchor on the wall clock, seeded from the pushed epoch */
    time_t now = time(nullptr);
    struct tm tmbuf;
    localtime_r(&now, &tmbuf);
    struct tm today = tmbuf;
    /* Monday of the current local Mon-Sun week (tm_wday: Sunday = 0) */
    struct tm monday = local_date_offset(&today,
        today.tm_wday == 0 ? 6 : today.tm_wday - 1);
    /* pre-first-push-line the clock reads the epoch (1969/1970): show
     * "--" dates until plausibly synced */
    const bool clock_ok = tmbuf.tm_year + 1900 >= 2020;

    /* x-axis labels: every 5th index + the live period */
    static const int XIDX_D[N_HIST_XLBL] = {0, 5, 10, 15, 20, 25, 29};
    static const int XIDX_W[6]           = {0, 5, 10, 15, 20, 25};
    const int *xidx = daily ? XIDX_D : XIDX_W;
    const int nx = daily ? N_HIST_XLBL : 6;
    for (int k = 0; k < N_HIST_XLBL; k++) {
        lv_obj_t *l = s_hist_x_lbl[k];
        if (k >= nx) {
            lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        int idx = xidx[k];
        char xl[12];
        if (idx == last) {
            snprintf(xl, sizeof(xl), "%s", daily ? "Today" : "This wk");
        } else if (!clock_ok) {
            snprintf(xl, sizeof(xl), "--");   /* pre-clock-sync gap */
        } else if (daily) {
            struct tm t = local_date_offset(&today, last - idx);
            snprintf(xl, sizeof(xl), "%d/%d", t.tm_mon + 1, t.tm_mday);
        } else {
            struct tm t = local_date_offset(&monday, (last - idx) * 7);
            snprintf(xl, sizeof(xl), "%d/%d", t.tm_mon + 1, t.tm_mday);
        }
        lv_label_set_text(l, xl);
        lv_obj_clear_flag(l, LV_OBJ_FLAG_HIDDEN);
        lv_point_t sz;
        lv_txt_get_size(&sz, xl, font(FONT_SMALL),
                        0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int cx = 14 + hist_bar_left(idx) + hist_bar_w() / 2;
        lv_obj_set_pos(l, cx - sz.x / 2, 38 + PAD_T + PLOT_H + 7);
    }

    /* summary cards */
    char buf[40];
    snprintf(buf, sizeof(buf), "%d / %d %s", count, n, daily ? "days" : "wks");
    lv_label_set_text(s_hist_total_pill_lbl, buf);
    if (count == 0) {
        lv_label_set_text(s_hist_total_val_lbl, "--.-");
        lv_label_set_text(s_hist_best_val_lbl, "--.-");
        snprintf(buf, sizeof(buf), "Avg --.- kWh / %s", daily ? "day" : "wk");
        lv_label_set_text(s_hist_total_avg_lbl, buf);
        lv_label_set_text(s_hist_best_date_lbl, "No data yet");
    } else {
        snprintf(buf, sizeof(buf), "%.1f", total);
        lv_label_set_text(s_hist_total_val_lbl, buf);
        snprintf(buf, sizeof(buf), "%.1f", peak);
        lv_label_set_text(s_hist_best_val_lbl, buf);
        snprintf(buf, sizeof(buf), "Avg %.1f kWh / %s",
                 total / count, daily ? "day" : "wk");
        lv_label_set_text(s_hist_total_avg_lbl, buf);
        if (!clock_ok) {
            snprintf(buf, sizeof(buf), "--");
        } else if (daily) {
            struct tm t = local_date_offset(&today, last - best);
            snprintf(buf, sizeof(buf), "%s %d", MONTH_ABBR[t.tm_mon], t.tm_mday);
        } else {
            struct tm t = local_date_offset(&monday, (last - best) * 7);
            snprintf(buf, sizeof(buf), "Wk of %s %d",
                     MONTH_ABBR[t.tm_mon], t.tm_mday);
        }
        lv_label_set_text(s_hist_best_date_lbl, buf);
    }

    lv_obj_align_to(s_hist_total_unit_lbl, s_hist_total_val_lbl,
                    LV_ALIGN_OUT_RIGHT_BOTTOM, 12, -14);
    lv_obj_align_to(s_hist_best_unit_lbl, s_hist_best_val_lbl,
                    LV_ALIGN_OUT_RIGHT_BOTTOM, 12, -14);
}

static void build_history_summary_cards(lv_obj_t *parent)
{
    /* left: window total (accent + unit in yield green) */
    lv_obj_t *card = make_panel(parent, 380, 132);
    lv_obj_set_pos(card, 12, 10);
    card_accent(card, color_yield());

    s_hist_total_title_lbl = make_label(card, "30 DAY TOTAL",
                                        FONT_BODY, text_dim(), 20, 10);
    lv_obj_t *pill = make_pill(card, "0 / 30 days", solar_amber(), opa_tint_14,
                               false, amber_tint());
    lv_obj_align(pill, LV_ALIGN_TOP_RIGHT, -12, 8);
    s_hist_total_pill_lbl = lv_obj_get_child(pill, 0);

    s_hist_total_val_lbl = make_label(card, "--.-", FONT_HERO, text(), 20, 36);
    s_hist_total_unit_lbl = make_label(card, "kWh", FONT_TITLE,
                                       color_yield(), 0, 0);
    lv_obj_align_to(s_hist_total_unit_lbl, s_hist_total_val_lbl,
                    LV_ALIGN_OUT_RIGHT_BOTTOM, 12, -14);

    lv_obj_t *tri = make_tri(card, green(), 10, 8);
    lv_obj_align(tri, LV_ALIGN_BOTTOM_LEFT, 20, -12);
    s_hist_total_avg_lbl = make_label(card, "Avg --.- kWh / day",
                                      FONT_BODY, green(), 0, 0);
    lv_obj_align_to(s_hist_total_avg_lbl, tri, LV_ALIGN_OUT_RIGHT_MID, 6, 0);

    /* right: best day / best week (accent + unit in amber) */
    lv_obj_t *card2 = make_panel(parent, 384, 132);
    lv_obj_set_pos(card2, 404, 10);
    card_accent(card2, solar_amber());

    s_hist_best_title_lbl = make_label(card2, "BEST DAY",
                                       FONT_BODY, text_dim(), 20, 10);
    s_hist_best_val_lbl = make_label(card2, "--.-", FONT_HERO, text(), 20, 36);
    s_hist_best_unit_lbl = make_label(card2, "kWh", FONT_TITLE,
                                       solar_amber(), 0, 0);
    lv_obj_align_to(s_hist_best_unit_lbl, s_hist_best_val_lbl,
                    LV_ALIGN_OUT_RIGHT_BOTTOM, 12, -14);

    lv_obj_t *tri2 = make_tri(card2, green(), 10, 8);
    lv_obj_align(tri2, LV_ALIGN_BOTTOM_LEFT, 20, -12);
    s_hist_best_date_lbl = make_label(card2, "No data yet",
                                      FONT_BODY, green(), 0, 0);
    lv_obj_align_to(s_hist_best_date_lbl, tri2, LV_ALIGN_OUT_RIGHT_MID, 6, 0);
}

static void build_history_chart_card(lv_obj_t *parent)
{
    lv_obj_t *card = make_panel(parent, 776, 266);
    lv_obj_set_pos(card, 12, 154);

    s_hist_title_lbl = make_label(card, "SOLAR GENERATION - 30 DAYS",
                                  FONT_TITLE, text(), 18, 10);

    /* Daily / Weekly mode toggle, top-right (weekly rightmost) */
    static const char *const MTXT[2] = {"DAILY", "WEEKLY"};
    static const int MW[2] = {84, 94};   /* DAILY, WEEKLY */
    for (int i = 0; i < 2; i++) {
        lv_obj_t *b = lv_btn_create(card);
        s_hist_mode_btn[i] = b;
        lv_obj_set_size(b, MW[i], 26);
        lv_obj_set_pos(b, 776 - 12 - MW[1] - (i == 0 ? MW[0] + 8 : 0), 8);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_t *icon = lv_canvas_create(b);
        s_hist_mode_icon[i] = icon;
        lv_obj_set_pos(icon, 8, 7);
        lv_obj_clear_flag(icon, LV_OBJ_FLAG_CLICKABLE);
        draw_mode_icon(icon, i == 1, text_dim());   /* sets the buffer AND
            * the widget size, so the label aligns against real geometry */
        lv_obj_t *l = lv_label_create(b);
        s_hist_mode_lbl[i] = l;
        lv_label_set_text(l, MTXT[i]);
        lv_obj_set_style_text_font(l, font(FONT_BODY), 0);
        lv_obj_align_to(l, icon, LV_ALIGN_OUT_RIGHT_MID, 5, 0);
        lv_obj_add_event_cb(b, hist_mode_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);
    }

    /* plot container: same box & grid as the solar chart */
    lv_obj_t *plot = lv_obj_create(card);
    lv_obj_set_size(plot, CH_W, CH_H);
    lv_obj_set_pos(plot, 14, 38);
    lv_obj_set_style_pad_all(plot, 0, 0);
    lv_obj_set_style_bg_opa(plot, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(plot, 0, 0);
    lv_obj_set_style_radius(plot, 0, 0);
    lv_obj_clear_flag(plot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    for (int k = 1; k < N_YLBL; k++) {
        make_dash(plot, grid(), 1, PAD_L,
                  PAD_T + PLOT_H - k * PLOT_H / 4, PLOT_W, 0, 3, 5);
    }
    lv_obj_t *base = lv_obj_create(plot);
    lv_obj_set_size(base, PLOT_W, 1);
    lv_obj_set_pos(base, PAD_L, PAD_T + PLOT_H);
    lv_obj_set_style_pad_all(base, 0, 0);
    lv_obj_set_style_bg_color(base, border(), 0);
    lv_obj_set_style_bg_opa(base, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(base, 0, 0);
    lv_obj_set_style_border_width(base, 0, 0);
    lv_obj_clear_flag(base, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    /* pooled bars (start in Daily geometry; apply_history restyles) */
    for (int i = 0; i < N_HIST_BARS; i++) {
        lv_obj_t *b = lv_obj_create(plot);
        lv_obj_set_size(b, HIST_BAR_W_D, 0);
        lv_obj_set_pos(b, hist_bar_left(i), PAD_T + PLOT_H);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_set_style_radius(b, 3, 0);
        lv_obj_set_style_bg_color(b, yellow(), 0);
        lv_obj_set_style_bg_grad_color(b, color_power(), 0);
        lv_obj_set_style_bg_grad_dir(b, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(b, 0, 0);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
        s_hist_bar[i] = b;
    }

    /* y-axis labels (card children, left gutter, right-aligned) */
    for (int k = 0; k < N_YLBL; k++) {
        lv_obj_t *l = lv_label_create(card);
        lv_obj_set_style_text_font(l, font(FONT_BODY), 0);
        lv_obj_set_style_text_color(l, text_faint(), 0);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_size(l, 30, LV_SIZE_CONTENT);
        lv_obj_set_pos(l, 14 + PAD_L - 36,
                       38 + PAD_T + PLOT_H - k * PLOT_H / 4 - 7);
        s_hist_y_lbl[k] = l;
    }

    /* x-axis labels: 7 reusable objects, positioned per apply */
    for (int k = 0; k < N_HIST_XLBL; k++) {
        lv_obj_t *l = lv_label_create(card);
        lv_obj_set_style_text_font(l, font(FONT_SMALL), 0);
        lv_obj_set_style_text_color(l, text_faint(), 0);
        lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
        s_hist_x_lbl[k] = l;
    }

    /* pre-data state: empty grid with the daily 0..4 kWh labels */
    apply_history();
}

/* ------------------------------------------------------------------ */
/* system tab (service / escape hatch)                                 */
/* ------------------------------------------------------------------ */

/* Millisecond tick for the hold progress (wrap-safe: unsigned delta). */
static uint32_t ui_ms(void)
{
#if defined(ARDUINO)
    return millis();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u +
                      (uint32_t)(ts.tv_nsec / 1000000u));
#endif
}

/* Human-readable esp_reset_reason() (SYSTEM tab's LAST RESET line). */
#if defined(ARDUINO)
static const char *reset_reason_text(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:   return "Power-on";
    case ESP_RST_EXT:       return "External pin";
    case ESP_RST_SW:        return "Software reboot";
    case ESP_RST_PANIC:     return "Panic";
    case ESP_RST_INT_WDT:   return "Interrupt WDT";
    case ESP_RST_TASK_WDT:  return "Task WDT";
    case ESP_RST_WDT:       return "Other WDT";
    case ESP_RST_BROWNOUT:  return "Brownout";
    case ESP_RST_DEEPSLEEP: return "Deep-sleep wake";
    case ESP_RST_SDIO:      return "SDIO reset";
    case ESP_RST_USB:       return "USB reset";
    case ESP_RST_JTAG:      return "JTAG reset";
    default:                return "Unknown";
    }
}
#endif

/* Soft-reboot guard. The button stays disabled (greyed + a short
 * textual reason) while:
 *   a) this boot is still a pending-verify image whose selfcheck has
 *      not yet cleared — a manual restart inside the window falsely
 *      rolls a good image back, or
 *   b) an OTA transfer/view is active (receiver busy, DASH_OTA_VIEW_*). */
static bool sys_reboot_allowed(char *reason, size_t rlen)
{
#if !defined(ARDUINO)
    (void)reason;
    (void)rlen;
    return true;                       /* hostsim: no data layer */
#else
    if (ota_board_pending_verify()) {
        snprintf(reason, rlen, "Self-check pending - reboot disabled");
        return false;
    }
    if (ota_receiver_progress(nullptr, nullptr)) {
        snprintf(reason, rlen, "OTA transfer in progress");
        return false;
    }
    if (s_view_applied != DASH_OTA_VIEW_OFF) {
        snprintf(reason, rlen, "OTA view active");
        return false;
    }
    return true;
#endif
}

/* Abort the hold: the progress resets (only a full 3 s without release
 * latches the request). */
static void cancel_hold(void)
{
    s_hold_active = false;
    lv_bar_set_value(s_reboot_bar, 0, LV_ANIM_OFF);
    lv_obj_add_flag(s_reboot_bar, LV_OBJ_FLAG_HIDDEN);
}

static void reboot_cb(lv_event_t *e)
{
    switch (lv_event_get_code(e)) {
    case LV_EVENT_PRESSED: {
        char reason[48];
        if (!sys_reboot_allowed(reason, sizeof(reason))) return;
        s_hold_active = true;
        s_hold_start_ms = ui_ms();
        lv_bar_set_value(s_reboot_bar, 0, LV_ANIM_OFF);
        lv_obj_clear_flag(s_reboot_bar, LV_OBJ_FLAG_HIDDEN);
        break;
    }
    case LV_EVENT_RELEASED:
    case LV_EVENT_PRESS_LOST:
        if (s_hold_active) cancel_hold();   /* early release: abort */
        break;
    default:
        break;
    }
}

/* Hold progress tick. Reaching 3 s LATCHES the request — the callback
 * only sets the buffered flag; the coalesce timer flips the update
 * view to DASH_OTA_VIEW_REBOOT and main.cpp (loop task, the WDT
 * feeder) performs esp_restart(). Never a restart from this callback. */
static void hold_timer_cb(lv_timer_t *)
{
    if (!s_hold_active) return;
    char reason[48];
    /* guards can flip mid-hold (pending-verify just validated, an OTA
     * offer arrived) — abort the armed hold if so */
    if (!sys_reboot_allowed(reason, sizeof(reason))) {
        cancel_hold();
        return;
    }
    uint32_t held = ui_ms() - s_hold_start_ms;
    int pct = (int)(held * 100UL / REBOOT_HOLD_MS);
    if (pct > 100) pct = 100;
    lv_bar_set_value(s_reboot_bar, pct, LV_ANIM_OFF);
    if (held >= REBOOT_HOLD_MS) {
        s_hold_active = false;
        lv_obj_add_flag(s_reboot_bar, LV_OBJ_FLAG_HIDDEN);
        s_pend_reboot_latch = true;    /* applied by the coalesce timer */
    }
}

/* Diagnostics refresh: text labels only (full-refresh RGB pattern),
 * driven by the 1 Hz coalesce timer while the tab is visible + once
 * more on tab entry. */
static void apply_system(void)
{
    if (!s_sys_val[0]) return;   /* init not run yet */

    char buf[56];
#if defined(ARDUINO)
    /* esp_timer, not millis(): the 64-bit µs counter must survive an
     * always-on past millis()' 49.7-day wrap — the whole point of a
     * service screen's uptime line. */
    uint64_t up_s = (uint64_t)(esp_timer_get_time() / 1000000LL);
#else
    uint64_t up_s = (uint64_t)(ui_ms() / 1000UL);
#endif
    snprintf(buf, sizeof(buf), "%llud %lluh %llum",
             (unsigned long long)(up_s / 86400ULL),
             (unsigned long long)((up_s % 86400ULL) / 3600ULL),
             (unsigned long long)((up_s % 3600ULL) / 60ULL));
    lv_label_set_text(s_sys_val[SYS_UPTIME], buf);

    char reason[48];
    bool allowed = sys_reboot_allowed(reason, sizeof(reason));
    if (!allowed && s_hold_active) cancel_hold();   /* guard flipped */

    /* install/build wall clock: true commit time for OTA installs (NVS
     * stamp keyed to this build's identity); a manual flash has no
     * on-board record, so it falls back to the build epoch */
    const char *prefix;
    time_t stamp_t = 0;
#if defined(ARDUINO)
    if (ota_board_installed_at(&stamp_t)) {
        prefix = "Updated";
    } else
#endif
    {
        stamp_t = (time_t)FW_BUILD_EPOCH;
        prefix = "Built";
    }
    if (stamp_t > 0) {
        char tbuf[32];
        struct tm tmbuf;
        localtime_r(&stamp_t, &tmbuf);
        strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M", &tmbuf);
        snprintf(buf, sizeof(buf), "%s %s", prefix, tbuf);
    } else {
        snprintf(buf, sizeof(buf), "--");
    }
    lv_label_set_text(s_sys_build_lbl, buf);

#if defined(ARDUINO)
    lv_label_set_text(s_sys_val[SYS_RESET],
                      reset_reason_text(esp_reset_reason()));
    snprintf(buf, sizeof(buf), "%u kB free, %u kB max block",
             (unsigned)(ESP.getFreeHeap() / 1024U),
             (unsigned)(ESP.getMaxAllocHeap() / 1024U));
    lv_label_set_text(s_sys_val[SYS_HEAP], buf);
    if (ESP.getFreePsram() == 0 && ESP.getMaxAllocPsram() == 0)
        snprintf(buf, sizeof(buf), "none");
    else
        snprintf(buf, sizeof(buf), "%u kB free, %u kB max block",
                 (unsigned)(ESP.getFreePsram() / 1024U),
                 (unsigned)(ESP.getMaxAllocPsram() / 1024U));
    lv_label_set_text(s_sys_val[SYS_PSRAM], buf);
    snprintf(buf, sizeof(buf), "%ld dBm", (long)WiFi.RSSI());
    lv_label_set_text(s_sys_val[SYS_RSSI], buf);
    if (push_client_linked())
        snprintf(buf, sizeof(buf), "UP - last line %lus ago",
                 (unsigned long)push_client_last_line_age_s());
    else
        snprintf(buf, sizeof(buf), "DOWN");
    lv_label_set_text(s_sys_val[SYS_PUSH], buf);
    push_client_endpoint(buf, sizeof(buf));
    if (buf[0] == '\0') snprintf(buf, sizeof(buf), "-");
    lv_label_set_text(s_sys_val[SYS_SERVER], buf);
#else
    /* hostsim: no data layer / ESP APIs — placeholders */
    lv_label_set_text(s_sys_val[SYS_RESET], "--");
    lv_label_set_text(s_sys_val[SYS_HEAP], "--");
    lv_label_set_text(s_sys_val[SYS_PSRAM], "--");
    lv_label_set_text(s_sys_val[SYS_RSSI], "--");
    lv_label_set_text(s_sys_val[SYS_PUSH], "--");
    lv_label_set_text(s_sys_val[SYS_SERVER], "--");
#endif

    /* reboot button styling + hint/reason line */
    lv_obj_set_style_bg_color(s_reboot_btn, allowed ? danger_tint()
                                                    : amber_tint(), 0);
    lv_obj_set_style_bg_opa(s_reboot_btn, allowed ? LV_OPA_COVER
                                                  : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(s_reboot_btn, allowed ? danger()
                                                        : border(), 0);
    lv_obj_set_style_text_color(s_reboot_lbl, allowed ? text()
                                                      : text_dim(), 0);
    if (allowed)
        lv_label_set_text(s_reboot_hint_lbl, "Hold 3 s to reboot");
    else
        lv_label_set_text(s_reboot_hint_lbl, reason);
}

static void build_system_panel(lv_obj_t *parent)
{
    /* build identity card (prominent) */
    lv_obj_t *card = make_panel(parent, 776, 110);
    lv_obj_set_pos(card, 12, 10);
    card_accent(card, solar_amber());
    make_label(card, "BUILD IDENTITY", FONT_BODY, text_dim(), 20, 10);
    make_label(card, FW_VERSION_IDENT, FONT_STAT, solar_amber(), 20, 44);
    s_sys_build_lbl = make_label(card, "--", FONT_BODY, text_dim(), 0, 0);
    lv_obj_align(s_sys_build_lbl, LV_ALIGN_TOP_RIGHT, -20, 58);

    /* diagnostics card */
    lv_obj_t *diag = make_panel(parent, 776, 284);
    lv_obj_set_pos(diag, 12, 132);
    card_accent(diag, color_yield(), 280);   /* default 106 fits the small cards */
    make_label(diag, "DIAGNOSTICS", FONT_TITLE, text(), 18, 10);

    static const char *const LBL[SYS_LINE_N] = {
        "UPTIME", "LAST RESET", "HEAP", "PSRAM",
        "WIFI RSSI", "PUSH LINK", "SERVER",
    };
    for (int i = 0; i < SYS_LINE_N; i++) {
        make_label(diag, LBL[i], FONT_BODY, text_faint(), 20, 44 + i * 30);
        s_sys_val[i] = make_label(diag, "--", FONT_BODY, text(),
                                  170, 44 + i * 30);
    }

    /* soft-reboot button + hold progress (right side) */
    s_reboot_btn = lv_btn_create(diag);
    lv_obj_set_size(s_reboot_btn, 200, 54);
    lv_obj_set_pos(s_reboot_btn, 556, 44);
    lv_obj_set_style_radius(s_reboot_btn, radius_ctrl, 0);
    lv_obj_set_style_shadow_width(s_reboot_btn, 0, 0);
    lv_obj_set_style_pad_all(s_reboot_btn, 0, 0);
    s_reboot_lbl = lv_label_create(s_reboot_btn);
    lv_label_set_text(s_reboot_lbl, "REBOOT");
    lv_obj_set_style_text_font(s_reboot_lbl, font(FONT_TITLE), 0);
    lv_obj_center(s_reboot_lbl);
    /* press-and-hold semantics: the three codes explicitly, matching
     * the repo's specific-code event_cb pattern */
    lv_obj_add_event_cb(s_reboot_btn, reboot_cb, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(s_reboot_btn, reboot_cb, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(s_reboot_btn, reboot_cb, LV_EVENT_PRESS_LOST, nullptr);

    s_reboot_bar = lv_bar_create(diag);
    lv_obj_set_size(s_reboot_bar, 200, 10);
    lv_obj_set_pos(s_reboot_bar, 556, 106);
    lv_bar_set_range(s_reboot_bar, 0, 100);
    lv_bar_set_value(s_reboot_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_reboot_bar, border(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_reboot_bar, LV_OPA_40, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_reboot_bar, solar_amber(), LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_reboot_bar, 2, 0);
    lv_obj_add_flag(s_reboot_bar, LV_OBJ_FLAG_HIDDEN);

    s_reboot_hint_lbl = lv_label_create(diag);
    lv_label_set_text(s_reboot_hint_lbl, "Hold 3 s to reboot");
    lv_obj_set_style_text_font(s_reboot_hint_lbl, font(FONT_SMALL), 0);
    lv_obj_set_style_text_color(s_reboot_hint_lbl, text_dim(), 0);
    lv_obj_set_width(s_reboot_hint_lbl, 200);
    lv_label_set_long_mode(s_reboot_hint_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(s_reboot_hint_lbl, 556, 124);
}

/* ------------------------------------------------------------------ */
/* clock + entry points                                                */
/* ------------------------------------------------------------------ */
static void apply_solar(uint32_t watts_now, uint32_t wh_today,
                        uint32_t watts_peak, uint32_t wh_7day,
                        const char *updated)
{
    /* sized over the full uint32 range: exact-fit buffers clipped the
     * unit before */
    char buf[32];
    snprintf(buf, sizeof(buf), "%.2f", watts_now / 1000.0);
    lv_label_set_text(s_power_val_lbl, buf);
    snprintf(buf, sizeof(buf), "%.2f", wh_today / 1000.0);
    lv_label_set_text(s_yield_val_lbl, buf);
    snprintf(buf, sizeof(buf), "Peak %.2f kW", watts_peak / 1000.0);
    lv_label_set_text(s_power_peak_lbl, buf);
    snprintf(buf, sizeof(buf), "7 Day Yield %.2f kWh", wh_7day / 1000.0);
    lv_label_set_text(s_yield_7d_lbl, buf);
    char upd[40];
    snprintf(upd, sizeof(upd), "Last updated: %s", updated ? updated : "--:--");
    lv_label_set_text(s_power_upd_lbl, upd);

    /* align_to is one-shot: re-run it every update or the unit drifts
     * into the resized digits */
    lv_obj_align_to(s_power_unit_lbl, s_power_val_lbl,
                    LV_ALIGN_OUT_RIGHT_BOTTOM, 12, -14);
    lv_obj_align_to(s_yield_unit_lbl, s_yield_val_lbl,
                    LV_ALIGN_OUT_RIGHT_BOTTOM, 12, -14);
}

/* Single 1 Hz apply tick: clock, chart now-line and everything the data
 * layer buffered since the last tick — one dirty region set, one frame. */
static void coalesce_timer_cb(lv_timer_t *)
{
    time_t now = time(nullptr);
    struct tm tmbuf;
    localtime_r(&now, &tmbuf);
    char buf[16];
    strftime(buf, sizeof(buf), "%H:%M:%S", &tmbuf);
    lv_label_set_text(clock_label, buf);

    /* full-refresh RGB: only pay for what is on screen (the hidden
     * tab's updates re-apply on switch) */
    if (sel_tab == 0) {
        update_now_line();
        if (s_pend_solar.pending) {
            apply_solar(s_pend_solar.watts_now, s_pend_solar.wh_today,
                        s_pend_solar.watts_peak, s_pend_solar.wh_7day,
                        s_pend_solar.updated);
            s_pend_solar.pending = false;
        }
        if (s_pend_chart_pending) {
            apply_chart(s_pend_chart);
            s_pend_chart_pending = false;
        }
    }
    if (sel_tab == 1 && s_hist_pending) {
        apply_history();
        s_hist_pending = false;
    }
    if (sel_tab == 2) {
        apply_system();          /* diagnostics + reboot guard at 1 Hz */
    }
    bool latch_applied = false;
    if (s_pend_reboot_latch) {
        /* SYSTEM tab soft reboot latched: flip to the existing
         * "Rebooting" notice through the normal ota-view path below; the
         * flag for main.cpp's loop is raised only after the view applies */
        s_pend_reboot_latch = false;
        s_pend_ota.pending = true;
        s_pend_ota.state = DASH_OTA_VIEW_REBOOT;
        s_pend_ota.pct = 100;
        s_pend_ota.fw[0] = '\0';
        latch_applied = true;
    }
    if (s_pend_link.pending) {
        if (s_link_pill) {
            if (s_pend_link.up)
                lv_obj_add_flag(s_link_pill, LV_OBJ_FLAG_HIDDEN);
            else
                lv_obj_clear_flag(s_link_pill, LV_OBJ_FLAG_HIDDEN);
        }
        s_pend_link.pending = false;
        /* a link transition changes the update view's Reconnecting line:
         * re-apply the view in the same frame */
        s_pend_ota.pending = true;
    }
    if (s_pend_ota.pending) {
        if (s_ota_view) {
            s_view_applied = s_pend_ota.state;
            if (s_pend_ota.state == DASH_OTA_VIEW_OFF) {
                lv_obj_add_flag(s_ota_view, LV_OBJ_FLAG_HIDDEN);
            } else {
                /* REBOOT/INSTALLING: swap the title, drop the percent
                 * line (the only step left / the panel goes dark anyway) */
                if (s_pend_ota.state == DASH_OTA_VIEW_REBOOT) {
                    lv_label_set_text(s_ota_title_lbl, "Rebooting");
                    lv_obj_add_flag(s_ota_prog_lbl, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_add_flag(s_ota_reconn_lbl, LV_OBJ_FLAG_HIDDEN);
                } else if (s_pend_ota.state == DASH_OTA_VIEW_INSTALLING) {
                    lv_label_set_text(s_ota_title_lbl, "Installing...");
                    lv_obj_add_flag(s_ota_prog_lbl, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_add_flag(s_ota_reconn_lbl, LV_OBJ_FLAG_HIDDEN);
                } else {

                    if (s_pend_ota.fw[0] != '\0')
                        lv_label_set_text_fmt(s_ota_title_lbl,
                                              "Updating Firmware: %s",
                                              s_pend_ota.fw);
                    else
                        lv_label_set_text(s_ota_title_lbl, "Updating Firmware");
                    lv_obj_clear_flag(s_ota_prog_lbl, LV_OBJ_FLAG_HIDDEN);
                    char pct[8];
                    snprintf(pct, sizeof(pct), "%u%%", (unsigned)s_pend_ota.pct);
                    lv_label_set_text(s_ota_prog_lbl, pct);
                    /* Reconnecting... iff the link pill is (just applied
                     * as) visible */
                    if (s_link_pill != nullptr &&
                        !lv_obj_has_flag(s_link_pill, LV_OBJ_FLAG_HIDDEN))
                        lv_obj_clear_flag(s_ota_reconn_lbl, LV_OBJ_FLAG_HIDDEN);
                    else
                        lv_obj_add_flag(s_ota_reconn_lbl, LV_OBJ_FLAG_HIDDEN);
                }
                lv_obj_clear_flag(s_ota_view, LV_OBJ_FLAG_HIDDEN);
            }
        }
        s_pend_ota.pending = false;
        if (latch_applied) s_reboot_requested = true;   /* main loop polls */
    }
}

void dashboard_ui_init(void)
{
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, background(), 0);

    /* history buffers start as "nothing recorded" (zero-init would
     * read as 30 zero-kWh days) */
    for (int i = 0; i < N_HIST_DAYS; i++)  s_hist_days[i] = -1.0f;
    for (int i = 0; i < N_HIST_WEEKS; i++) s_hist_weeks[i] = -1.0f;

    build_header(scr);

    panel_solar = lv_obj_create(scr);
    lv_obj_set_size(panel_solar, 800, 428);
    lv_obj_set_pos(panel_solar, 0, 52);
    lv_obj_set_style_bg_opa(panel_solar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(panel_solar, 0, 0);
    lv_obj_set_style_pad_all(panel_solar, 0, 0);
    lv_obj_clear_flag(panel_solar, LV_OBJ_FLAG_SCROLLABLE);

    panel_history = lv_obj_create(scr);
    lv_obj_set_size(panel_history, 800, 428);
    lv_obj_set_pos(panel_history, 0, 52);
    lv_obj_set_style_bg_opa(panel_history, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(panel_history, 0, 0);
    lv_obj_set_style_pad_all(panel_history, 0, 0);
    lv_obj_clear_flag(panel_history, LV_OBJ_FLAG_SCROLLABLE);

    build_power_card(panel_solar);
    build_yield_card(panel_solar);
    build_chart_card(panel_solar);
    build_history_summary_cards(panel_history);
    build_history_chart_card(panel_history);

    panel_system = lv_obj_create(scr);
    lv_obj_set_size(panel_system, 800, 428);
    lv_obj_set_pos(panel_system, 0, 52);
    lv_obj_set_style_bg_opa(panel_system, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(panel_system, 0, 0);
    lv_obj_set_style_pad_all(panel_system, 0, 0);
    lv_obj_clear_flag(panel_system, LV_OBJ_FLAG_SCROLLABLE);
    build_system_panel(panel_system);

    /* NETWORK LOST pill: promoted out of the header — the SYSTEM tab
     * (x=444..562) would collide with its old right-anchored header spot.
     * It re-pins as a bottom-center banner: screen-level alarm, over the
     * card borders only (created before the ota view/blank layers, which
     * still cover it). The header keeps its look for both other tabs. */
    lv_obj_set_parent(s_link_pill, scr);
    lv_obj_align(s_link_pill, LV_ALIGN_BOTTOM_MID, 0, -6);

    /* --- full-screen "Updating Firmware" view (spec-ota "Board UI"):
     * static content behind the transfer; applied by the 1 Hz timer --- */
    s_ota_view = lv_obj_create(scr);
    lv_obj_set_size(s_ota_view, 800, 480);
    lv_obj_set_pos(s_ota_view, 0, 0);
    lv_obj_set_style_bg_color(s_ota_view, background(), 0);
    lv_obj_set_style_bg_opa(s_ota_view, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ota_view, 0, 0);
    lv_obj_set_style_pad_all(s_ota_view, 0, 0);
    lv_obj_clear_flag(s_ota_view, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    s_ota_title_lbl = make_label(s_ota_view, "Updating Firmware",
                                 FONT_TITLE, text(), 0, 0);
    lv_obj_align(s_ota_title_lbl, LV_ALIGN_CENTER, 0, -50);
    s_ota_prog_lbl = make_label(s_ota_view, "0%", FONT_HERO,
                                solar_amber(), 0, 0);
    lv_obj_align(s_ota_prog_lbl, LV_ALIGN_CENTER, 0, 30);
    s_ota_reconn_lbl = make_label(s_ota_view, "Reconnecting...",
                                  FONT_BODY, color_alert(), 0, 0);
    lv_obj_align(s_ota_reconn_lbl, LV_ALIGN_CENTER, 0, 110);
    lv_obj_add_flag(s_ota_reconn_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_ota_view, LV_OBJ_FLAG_HIDDEN);

    /* --- install-phase blank (ticket 05): black cover above even the
     * update view, the fallback for boards without a backlight driver;
     * created last so it stacks on top, applied immediately --- */
    s_screen_blank = lv_obj_create(scr);
    lv_obj_set_size(s_screen_blank, 800, 480);
    lv_obj_set_pos(s_screen_blank, 0, 0);
    lv_obj_set_style_bg_color(s_screen_blank, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_screen_blank, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_screen_blank, 0, 0);
    lv_obj_set_style_pad_all(s_screen_blank, 0, 0);
    lv_obj_clear_flag(s_screen_blank,
                      LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_screen_blank, LV_OBJ_FLAG_HIDDEN);

    select_tab(0);
    lv_timer_create(coalesce_timer_cb, 1000, NULL);
    lv_timer_create(hold_timer_cb, 100, NULL);   /* SYSTEM hold progress */
}

/* used by the host simulator */
void dashboard_ui_select_tab(int idx)
{
    if (idx >= 0 && idx <= 2) select_tab(idx);
}

/* host simulator / tests; the device's toggle buttons drive it */
void dashboard_ui_set_history_mode(int mode)
{
    if (mode != 0 && mode != 1) return;
    if (mode == hist_mode) return;
    hist_mode = mode;
    apply_history();
}

/* link-state hook from push_client; buffers only. Under the adapter lock. */
void dashboard_ui_set_link(bool up)
{
    s_pend_link.pending = true;
    s_pend_link.up = up;
}

/* OTA update-view hook: buffers state/percent/release identity,
 * edge-driven from the tick. Under the adapter lock. */
void dashboard_ui_set_ota_view(int state, uint8_t pct, const char* fw)
{
    s_pend_ota.pending = true;
    s_pend_ota.state = state;
    s_pend_ota.pct = pct;
    /* cap is defensive only; longer identities truncate */
    if (fw != nullptr) {
        strncpy(s_pend_ota.fw, fw, sizeof(s_pend_ota.fw) - 1);
        s_pend_ota.fw[sizeof(s_pend_ota.fw) - 1] = '\0';
    } else {
        s_pend_ota.fw[0] = '\0';
    }
}

/* install-phase blank hook: applies immediately (coalesce latency would
 * let the first erases land on a lit panel). Under the adapter lock. */
void dashboard_ui_set_screen_blank(bool blank)
{
    if (s_screen_blank == nullptr) return;
    if (blank)
        lv_obj_clear_flag(s_screen_blank, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_add_flag(s_screen_blank, LV_OBJ_FLAG_HIDDEN);
}

/* main.cpp (loop task) polls: consume the latched SYSTEM-tab soft
 * reboot. By now the coalesce timer has already applied the
 * "Rebooting" notice (the flag was raised right after the view apply).
 * Cross-task: bounded lock like the setters; on lock failure the flag
 * stays set and the next loop tick retries. */
bool dashboard_ui_take_reboot_request(void)
{
    bool r = false;
#if defined(ARDUINO)
    if (esp_lv_adapter_lock(pdMS_TO_TICKS(250)) != ESP_OK)
        return false;              /* retry on the next loop tick */
#endif
    r = s_reboot_requested;
    s_reboot_requested = false;
#if defined(ARDUINO)
    esp_lv_adapter_unlock();
#endif
    return r;
}

/* Public setter: buffers only, applied by the 1 Hz coalesce timer. */
void dashboard_ui_set_solar(uint32_t watts_now, uint32_t wh_today,
                             uint32_t watts_peak, uint32_t wh_7day,
                             const char *updated)
{
    s_solar_ever_set = true;
    s_pend_solar.watts_now  = watts_now;
    s_pend_solar.wh_today   = wh_today;
    s_pend_solar.watts_peak = watts_peak;
    s_pend_solar.wh_7day    = wh_7day;
    snprintf(s_pend_solar.updated, sizeof(s_pend_solar.updated), "%s",
             updated ? updated : "--:--");
    s_pend_solar.pending = true;
}
