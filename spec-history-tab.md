# Spec: History tab — multi-day & multi-week solar production views

**Status:** Implemented & device-verified on `feat/history-tab` (2026-11-28: live v1 stream parses under the 4096 B buffer, tab switch + Daily/Weekly toggles work, synthetic-data dress rehearsal cleaned up)  
**Date:** 2026-11-28  
**Branch:** `feat/history-tab`  
**Extends:** [spec.md](spec.md) ("board is a pure renderer", 1 s complete-state push contract)  
**Coordinate with:** [spec-settings-tab.md](spec-settings-tab.md) (header tab budget preserved)  

---

## Known Assumptions (recorded 2026-11-28, post-review)

- **Timezone coupling:** weekly Mon–Sun boundaries are computed twice —
  server-side from the host clock's local zone (`clock.rs` / `store.rs`)
  and board-side from `TZ_PACIFIC` (`firmware/src/main.cpp`). Both must
  be America/Los_Angeles for the two views to agree. True today (the
  server runs on a Pacific-time host); if the server ever moves (e.g. a
  cloud box in UTC), give the server date math an explicit TZ first —
  until then the weekly view could shift by up to a day.
- **`last_wh` counter resets:** a day spanning an Envoy gateway reboot
  under-reports in the history views (end-of-day counter, not
  pre+post sum — see `store.rs::load_history` doc). Accepted; summing
  the persisted 15-minute buckets instead is the documented upgrade
  path if it ever matters.

---

## Problem Statement

The current dashboard shows **today only**:

- `server/src/main.rs` and `server/src/store.rs` prune every row in `server/data/solar.db` whose date is not today (`DELETE FROM day WHERE date != ?1`), discarding yesterday's yield at midnight and on startup.
- `server/src/contract.rs` (`"v": 1`) carries only live scalars (`watts_now`, `wh_today`, `watts_peak_today`, `wh_7day`) and today's 96 15-minute buckets (`kwh_15m`).
- `firmware/src/dashboard_ui.cpp` has only Tab 0 (`SOLAR TELEMETRY`) active (`GITHUB_TAB_ENABLED 0`). There is no way on the panel to see day-by-day trends over the last month or week-by-week production totals over the last half-year.

---

## Solution Overview

1. **Server persistence (`server/src/store.rs`, `main.rs`):** Retain past days in SQLite instead of pruning them. Compute trailing **30-day** daily totals and trailing **26-week** (Mon–Sun) weekly totals in local Pacific time (`America/Los_Angeles`).
2. **Push contract (`server/src/contract.rs`, `firmware/src/push_client.cpp`):** Keep `"v": 1` with additive fields (`history_days_kwh[30]`, `history_weeks_kwh[26]`), preserving `spec.md`'s complete-state-per-line invariant and non-breaking compatibility with existing boards. Raise `LINE_BUF_LEN` in `push_client.cpp` from `2048` to `4096`.
3. **Board UI (`firmware/src/dashboard_ui.cpp`):** Add Tab 1 (`HISTORY`) in the 52 px header (`x = 278`, `w = 156`) and a History panel (`800 × 428`) with two top summary cards (`132 px` tall, matching Solar) and a `776 × 266` chart card featuring an in-card **Daily / Weekly** toggle.

---

## Locked Design Decisions

| Topic | Decision | Rationale / Geometry |
|---|---|---|
| **Daily window** | **30 days** (`N_HIST_DAYS = 30`) | `PLOT_W = 696` → `23 px` slot (`15 px` bar + `8 px` gap, `3 px` side margin); 3× wider than Solar's `5 px` bars. |
| **Weekly window** | **26 weeks** / ½ year (`N_HIST_WEEKS = 26`) | `PLOT_W = 696` → `26 px` slot (`18 px` bar + `8 px` gap, `10 px` side margin). |
| **Top area layout** | **Two summary cards** (`380×132`, `384×132`) | Mirrors Solar tab's `build_power_card` / `build_yield_card` layout and `card_accent`. |
| **Live current period** | **Included** as rightmost bar | Index `29` = Today, index `25` = Current Mon–Sun week (live-updating from `wh_today`), visually highlighted in green (`color_yield()`) vs. amber-yellow gradient for completed bars. |
| **Week boundary** | **Mon–Sun** (ISO week, Pacific TZ) | `chrono::Datelike::iso_week()` / Monday-anchored local Pacific dates. |
| **Contract version** | **Additive on `"v": 1`** | Total payload ~1.1–1.4 KB stays under existing `2048 B` buffer during rollout; board still bumps `LINE_BUF_LEN` to `4096`. |

---

## User Stories

1. As a homeowner, I want to tap `HISTORY` in the header so I can inspect past solar generation without leaving the dashboard.
2. As a homeowner, I want a **Daily** bar chart covering the last **30 days** so I can compare day-to-day production.
3. As a homeowner, I want a **Weekly** bar chart covering the last **26 weeks** (½ year) so I can track seasonal trends.
4. As a homeowner, I want two clear mode buttons (**Daily** and **Weekly**) in the chart card header so switching time scales takes one tap.
5. As a homeowner, I want summary cards showing the **Window Total & Average** and **Best Day / Best Week** for whichever mode is active.
6. As a homeowner, I want Today and the Current Week included live on the right edge of each chart, while missing past days/weeks render empty (`-1.0`) rather than `0.0 kWh`.
7. As an operator, I want `server/data/solar.db` to retain daily rows across midnight rollovers and restarts automatically.

---

## Detailed Design

### 1. Server Persistence & Aggregation (`server/`)

* **Retention (`store.rs`, `main.rs`):**
  * Remove the `store::prune(&conn, &today)` calls from `main.rs` (both startup and rollover) so past `day` rows stay in `solar.db`. Keep `prune_older_than(conn, cutoff_date)` as an optional helper if a future retention cap is wanted (`day` rows are `< 1 KB` each, so 1 year is `< 365 KB`).
  * On midnight rollover in `push.rs` / `main.rs`: `save_today` already persists after every poll; if `rollover_if_new_date` triggers in `push.rs` before the first morning poll, SQLite still holds yesterday's final `last_wh` and `peak_w` untouched.
* **Daily series (`N_HIST_DAYS = 30`):**
  * Compute the 30 local Pacific calendar dates `[today - 29d .. today]`.
  * Query `SELECT date, last_wh FROM day WHERE date >= ?1 AND date <= ?2`.
  * For each date `d`:
    * If `d == today`: use live `st.wh_today as f32 / 1000.0` (if `st.last_wh >= 0` or `st.wh_today > 0`, else `-1.0` before the first sample of the day? Actually `0.0` once `last_wh >= 0`, `-1.0` if no sample recorded yet on that date).
    * For past dates: if row exists and `last_wh >= 0`, `last_wh as f32 / 1000.0`; otherwise `-1.0`.
* **Weekly series (`N_HIST_WEEKS = 26`):**
  * Anchor on the Monday of `today`'s local Pacific week (`week_0_start = monday_of(today)`).
  * Build 26 Mon–Sun buckets `[week_0_start - 25*7d .. week_0_start]`.
  * Query all `day` rows from `earliest_monday` through `today`.
  * Each week sums `last_wh` across any present rows in `[mon .. sun]` (using live `st.wh_today` for `today`). If **zero** days in that week have a valid reading (`last_wh >= 0`), the week entry is `-1.0`; otherwise `sum_wh as f32 / 1000.0`.
* **Caching (`main.rs` / `push.rs`):**
  * Store `history_days_kwh: [f32; 30]` and `history_weeks_kwh: [f32; 26]` on `DayState` (or a `HistoryState` updated at startup, after every poll `save_today`, and on rollover) so the 1 Hz `push.rs` thread never queries SQLite on the 1 s tick.

### 2. Wire Contract (`server/src/contract.rs`)

Extend `ScreenState` (`"v": 1`) with:

```rust
pub history_days_kwh: Vec<f32>,   // 30 entries: [today-29d .. today], -1.0 = missing
pub history_weeks_kwh: Vec<f32>,  // 26 entries: [this_mon-25w .. this_mon], -1.0 = missing
```

* Serialized JSON size check:
  * Existing fields + 96 × `kwh_15m`: ~690–900 B
  * 30 + 26 history floats + keys: ~400–450 B
  * Total: **~1.1–1.4 KB** per 1 s line.
* Firmware (`firmware/src/push_client.cpp`):
  * Raise `LINE_BUF_LEN` from `2048` to `4096`.
  * Extract `history_days_kwh` (`30`) and `history_weeks_kwh` (`26`), defaulting missing elements to `-1.0f`, and call `dashboard_ui_set_history(days, weeks)` under the existing `esp_lv_adapter_lock` block.

### 3. Board UI (`firmware/src/dashboard_ui.cpp`)

#### Header (`800 × 52`)
* Tab 0 (`SOLAR TELEMETRY`): `x = 12, w = 258`.
* Tab 1 (`HISTORY`): `x = 278, w = 156`, height `44`, `y = 4` (underline `y = 49, w = 156`), with a small bar-chart canvas icon (`20 × 20`) + `"HISTORY"` label (`FONT_TITLE`). Ends at `x = 434`, keeping a `61 px` buffer before `NETWORK LOST` (`x ≈ 495..630`).
* Retires the dead `#if GITHUB_TAB_ENABLED` / `make_gh_icon` / `dashboard_ui_set_pr_count` placeholder code cleanly.

#### History Panel (`panel_history`, `800 × 428` at `(0, 52)`)

1. **Left Summary Card (`380 × 132` at `(12, 10)`):**
   * Accent bar: `color_yield()` (or `solar_amber()`).
   * Title: `"30 DAY TOTAL"` (Daily mode) / `"26 WEEK TOTAL"` (Weekly mode).
   * Top-right pill: coverage count, e.g. `"14 / 30 days"` or `"3 / 26 wks"` (shows immediately how much history has accumulated).
   * Hero value (`FONT_HERO`): total kWh across non-missing bars in the window (e.g. `"412.8"` + `"kWh"` unit, or `"--.-"` if zero days recorded).
   * Bottom stat row: triangle icon + `"Avg 29.5 kWh / day"` (Daily) or `"Avg 137.6 kWh / wk"` (Weekly).

2. **Right Summary Card (`384 × 132` at `(404, 10)`):**
   * Accent bar: `solar_amber()`.
   * Title: `"BEST DAY"` (Daily mode) / `"BEST WEEK"` (Weekly mode).
   * Hero value (`FONT_HERO`): max non-missing value in the active window (e.g. `"34.2"` + `"kWh"` unit).
   * Bottom stat row: triangle icon + date label of that peak (e.g. `"Nov 19"` in Daily mode, `"Wk of Nov 18"` in Weekly mode — computed from `epoch` + index offset via `localtime_r`).

3. **Chart Card (`776 × 266` at `(12, 154)`):**
   * Title (`(18, 10)`): `"SOLAR GENERATION - 30 DAYS"` / `"SOLAR GENERATION - 26 WEEKS"`.
   * **Top-right Mode Toggle (`y = 8`, right-aligned inside card):**
     * Two clickable pill buttons side by side (`gap = 8 px`):
       * **Daily button** (small 4-bar / day-grid canvas icon + `"DAILY"`): `w ≈ 84, h = 26`.
       * **Weekly button** (small wide-bar / calendar-week canvas icon + `"WEEKLY"`): `w ≈ 94, h = 26`.
     * Active button uses `amber_tint()` fill + `solar_amber()` border/text; inactive uses transparent fill + `border()` outline + `text_dim()`.
   * **Plot container (`CH_W = 748, CH_H = 214`, `PAD_L = 40, PAD_R = 12, PAD_T = 8, PAD_B = 24`, `PLOT_W = 696, PLOT_H = 182`):**
     * 4 dashed horizontal gridlines + solid baseline (same as Solar chart).
     * **Pooled bars (`N_HIST_BARS = 30`):**
       * Daily mode (`30` bars): `slot = 23`, `bar_w = 15`, `x0 = PAD_L + 3 + i * 23 + 4`.
       * Weekly mode (`26` bars, indices `26..29` hidden): `slot = 26`, `bar_w = 18`, `x0 = PAD_L + 10 + i * 26 + 4`.
       * Past bars (`i < last`): `yellow()` → `color_power()` vertical gradient.
       * Current period bar (`i == last`, Today / Current Week): `green()` (or `color_yield()`) fill so live partial data reads clearly as in-progress.
       * Missing entries (`< 0.0f`): hidden (`LV_OBJ_FLAG_HIDDEN`). Minimum `2 px` stub for `0.0 kWh`.
     * **Y-axis scaling (`hist_chart_ymax`):**
       * Daily: `4.0f * ceilf(peak / 4.0f)`, minimum `4.0f` (4 exact integer intervals, e.g. `0/6/12/18/24` or `0/8/16/24/32`).
       * Weekly: `40.0f * ceilf(peak / 40.0f)`, minimum `40.0f` (4 exact integer intervals, e.g. `0/40/80/120/160`).
     * **X-axis labels (`7` reusable label objects):**
       * Daily mode: indices `0, 5, 10, 15, 20, 25, 29` formatted `M/D` (`10/30`, ..., `"Today"` for index `29`), computed from pushed `epoch` via `localtime_r`.
       * Weekly mode (`6` used, 7th hidden): indices `0, 5, 10, 15, 20, 25` formatted `M/D` (Monday date of each week, `"This wk"` for index `25`).

4. **Coalesce & Performance Rules (`PERFORMANCE.md`):**
   * `dashboard_ui_set_history(...)` only buffers into `s_pend_history`.
   * `coalesce_timer_cb` (1 Hz) skips applying `apply_solar`/`apply_chart` when `sel_tab != 0` and skips `apply_history` when `sel_tab != 1`.
   * Switching tabs (`select_tab`) or tapping Daily/Weekly (`hist_mode_cb`) re-applies the latest buffered data immediately in that single render frame.
   * When `sel_tab == 1`, `coalesce_timer_cb` only updates the header clock if seconds changed (already 1 Hz) and skips Solar's `update_now_line()`.

---

## Testing Plan

1. **Rust unit & integration tests (`just test`):**
   * `store.rs`: verify past rows survive startup + midnight rollover (no pruning), 30-day series handles missing days (`-1.0`) vs. `0` Wh days vs. live today, 26-week Mon–Sun aggregation handles partial weeks, month/year boundaries, and empty weeks (`-1.0`).
   * `contract.rs` & `push_integration.rs`: verify `"v": 1` payload includes `history_days_kwh` (len 30) and `history_weeks_kwh` (len 26) and keeps ~1 s cadence.
2. **Host simulator (`cd firmware && ./hostsim/build.sh snap`):**
   * Extend `hostsim/main.cpp` to populate realistic 30-day & 26-week sample arrays (including `-1.0` gaps) and capture PNGs for:
     - Tab 0 (Solar)
     - Tab 1 (History — Daily 30d)
     - Tab 1 (History — Weekly 26w)
   * Visually verify alignment, `NETWORK LOST` header clearance, x/y axis labels, and zero clipping/overlap.
3. **Device verification (`just fw-flash`, `just fw-monitor`):**
   * Confirm live `"v": 1` stream parses cleanly under `LINE_BUF_LEN = 4096`, tab switch & Daily/Weekly touch toggles work smoothly, and no regression to Core 1 idle or panel stability.
