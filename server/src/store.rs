//! store.rs — SQLite persistence of today's bucket state.
//!
//! One table, one row per local day (spec "Implementation Decisions"):
//!
//! ```sql
//! CREATE TABLE day (
//!   date       TEXT PRIMARY KEY,   -- 'YYYY-MM-DD' local Pacific
//!   kwh_15m    BLOB,               -- 96 × f32 LE
//!   wh_start   BLOB,               -- 96 × f32 LE, -1 = unset
//!   last_wh    INTEGER,
//!   last_ts    INTEGER,
//!   peak_w     INTEGER
//! );
//! ```
//!
//! A mid-day restart reloads the row for today and continues: the bucket
//! baselines (`wh_start`) and the last accepted sample survive, so no
//! production is double-counted or lost across the restart.
//! Retention: historical `day` rows are kept so `load_history` can
//! compute the trailing 30 daily totals and 26 Mon-Sun weekly totals.

use std::collections::HashMap;

use chrono::{Datelike, Days, NaiveDate};
use rusqlite::{params, Connection};

use crate::buckets::{DayState, N_BUCKETS, N_HIST_DAYS, N_HIST_WEEKS};

pub struct HistorySeries {
    pub days_kwh: [f32; N_HIST_DAYS],
    pub weeks_kwh: [f32; N_HIST_WEEKS],
}

pub fn open(path: &str) -> rusqlite::Result<Connection> {
    let conn = Connection::open(path)?;
    conn.execute(
        "CREATE TABLE IF NOT EXISTS day (
           date       TEXT PRIMARY KEY,
           kwh_15m    BLOB,
           wh_start   BLOB,
           last_wh    INTEGER,
           last_ts    INTEGER,
           peak_w     INTEGER
         )",
        [],
    )?;
    Ok(conn)
}

fn f32_blob(v: &[f32]) -> Vec<u8> {
    let mut b = Vec::with_capacity(v.len() * 4);
    for x in v {
        b.extend_from_slice(&x.to_le_bytes());
    }
    b
}

fn blob_f32(buf: &[u8]) -> Option<[f32; N_BUCKETS]> {
    if buf.len() != N_BUCKETS * 4 {
        return None;
    }
    let mut out = [0.0f32; N_BUCKETS];
    for (i, v) in out.iter_mut().enumerate() {
        let mut b = [0u8; 4];
        b.copy_from_slice(&buf[i * 4..i * 4 + 4]);
        *v = f32::from_le_bytes(b);
    }
    Some(out)
}

/// Load the row for `date`, if present and well-formed. A row whose blobs
/// are the wrong size is treated as absent (fresh start) rather than
/// poisoning the day with half-decoded state.
pub fn load_today(conn: &Connection, date: &str) -> Option<DayState> {
    let row = conn
        .query_row(
            "SELECT kwh_15m, wh_start, last_wh, last_ts, peak_w
               FROM day WHERE date = ?1",
            params![date],
            |r| {
                Ok((
                    r.get::<_, Vec<u8>>(0)?,
                    r.get::<_, Vec<u8>>(1)?,
                    r.get::<_, i64>(2)?,
                    r.get::<_, i64>(3)?,
                    r.get::<_, i64>(4)?,
                ))
            },
        )
        .ok()?;
    let (kwh_b, whs_b, last_wh, last_ts, peak_w) = row;
    let kwh = blob_f32(&kwh_b)?;
    let wh_start = blob_f32(&whs_b)?;
    let mut st = DayState::new(date);
    st.kwh = kwh;
    st.wh_start = wh_start;
    st.last_wh = last_wh;
    st.last_ts = last_ts;
    st.peak_w = peak_w.max(0) as u32;
    // restore the yield card from last_wh (no safe stand-in for the
    // watts_now/wh_7day cards; those stay 0 until the next poll)
    if last_wh >= 0 {
        st.wh_today = last_wh as u32;
    }
    // reconstruct last_bucket so a same-bucket sample keeps its live partial
    st.last_bucket = st
        .wh_start
        .iter()
        .rposition(|w| *w >= 0.0)
        .map(|i| i as i32)
        .unwrap_or(-1);
    Some(st)
}

/// Persist `st` as the row for its date.
pub fn save_today(conn: &Connection, st: &DayState) -> rusqlite::Result<()> {
    conn.execute(
        "INSERT INTO day (date, kwh_15m, wh_start, last_wh, last_ts, peak_w)
           VALUES (?1, ?2, ?3, ?4, ?5, ?6)
           ON CONFLICT(date) DO UPDATE SET
             kwh_15m = excluded.kwh_15m,
             wh_start = excluded.wh_start,
             last_wh = excluded.last_wh,
             last_ts = excluded.last_ts,
             peak_w = excluded.peak_w",
        params![
            st.date,
            f32_blob(&st.kwh),
            f32_blob(&st.wh_start),
            st.last_wh,
            st.last_ts,
            st.peak_w as i64,
        ],
    )?;
    Ok(())
}

/// Retention helper for a future cap; nothing calls this today.
pub fn prune_older_than(conn: &Connection, cutoff: &str) -> rusqlite::Result<usize> {
    conn.execute("DELETE FROM day WHERE date < ?1", params![cutoff])
}

/// Resync (ticket 04, READ-ONLY): the locally present `day` keys
/// ("YYYY-MM-DD") in the inclusive range, in calendar order. Date
/// strings are compared/sorted verbatim ISO keys, never re-derived.
pub fn dates_in_range(conn: &Connection, from: &str, to: &str) -> rusqlite::Result<Vec<String>> {
    let mut stmt =
        conn.prepare("SELECT date FROM day WHERE date >= ?1 AND date <= ?2 ORDER BY date")?;
    let rows = stmt.query_map(params![from, to], |r| r.get::<_, String>(0))?;
    Ok(rows.flatten().collect())
}

/// Resync (ticket 04, READ-ONLY): the full span of local history as
/// (earliest, latest) `day` key, or `None` when the table has no rows.
pub fn local_date_range(conn: &Connection) -> rusqlite::Result<Option<(String, String)>> {
    conn.query_row("SELECT MIN(date), MAX(date) FROM day", [], |r| {
        match (r.get::<_, Option<String>>(0)?, r.get::<_, Option<String>>(1)?) {
            (Some(min), Some(max)) => Ok(Some((min, max))),
            _ => Ok(None),
        }
    })
}

/// The trailing 30 daily totals (`days_kwh`, index 29 = `today`) and
/// trailing 26 Mon-Sun weekly totals (`weeks_kwh`, index 25 = current week)
/// from persisted `day` rows plus `today_last_wh` for `today`. Missing days
/// (and weeks with zero recorded days) stay `-1.0`.
///
/// Known accuracy limit (accepted in spec-history-tab.md): `last_wh` is
/// the end-of-day counter, so a day with an Envoy counter reset (gateway
/// reboot / TZ mismatch re-anchor, see `buckets.rs`) under-reports — the
/// day shows the post-reset total, not pre+post. Summing the persisted
/// non-negative `kwh` buckets instead would close that gap if it ever
/// matters on the charts.
pub fn load_history(conn: &Connection, today: &str, today_last_wh: i64) -> HistorySeries {
    let mut out = HistorySeries {
        days_kwh: [-1.0; N_HIST_DAYS],
        weeks_kwh: [-1.0; N_HIST_WEEKS],
    };
    let Ok(today_nd) = NaiveDate::parse_from_str(today, "%Y-%m-%d") else {
        return out;
    };
    let day_start = today_nd - Days::new((N_HIST_DAYS - 1) as u64);
    let this_monday = today_nd - Days::new(today_nd.weekday().num_days_from_monday() as u64);
    let week_start = this_monday - Days::new(((N_HIST_WEEKS - 1) * 7) as u64);
    let earliest = day_start.min(week_start);

    let mut by_date: HashMap<NaiveDate, i64> = HashMap::new();
    if let Ok(mut stmt) =
        conn.prepare("SELECT date, last_wh FROM day WHERE date >= ?1 AND date <= ?2")
    {
        let start_s = earliest.format("%Y-%m-%d").to_string();
        let end_s = today_nd.format("%Y-%m-%d").to_string();
        if let Ok(rows) = stmt.query_map(params![start_s, end_s], |r| {
            Ok((r.get::<_, String>(0)?, r.get::<_, i64>(1)?))
        }) {
            for row in rows.flatten() {
                if row.1 >= 0 {
                    if let Ok(d) = NaiveDate::parse_from_str(&row.0, "%Y-%m-%d") {
                        by_date.insert(d, row.1);
                    }
                }
            }
        }
    }

    if today_last_wh >= 0 {
        by_date.insert(today_nd, today_last_wh);
    } else {
        by_date.remove(&today_nd);
    }

    for i in 0..N_HIST_DAYS {
        let d = day_start + Days::new(i as u64);
        if let Some(&wh) = by_date.get(&d) {
            out.days_kwh[i] = wh as f32 / 1000.0;
        }
    }

    for w in 0..N_HIST_WEEKS {
        let mon = week_start + Days::new((w * 7) as u64);
        let mut sum_wh: i64 = 0;
        let mut count = 0;
        for offset in 0..7 {
            let d = mon + Days::new(offset);
            if let Some(&wh) = by_date.get(&d) {
                sum_wh += wh;
                count += 1;
            }
        }
        if count > 0 {
            out.weeks_kwh[w] = sum_wh as f32 / 1000.0;
        }
    }

    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::buckets::{apply_sample, rollover, Sample};
    use std::time::{SystemTime, UNIX_EPOCH};

    fn tmp_db() -> Connection {
        let path = std::env::temp_dir().join(format!(
            "solar-push-test-{}-{:x}.db",
            std::process::id(),
            SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        open(path.to_str().unwrap()).expect("temp db opens")
    }

    const D1: &str = "2026-11-19";

    #[test]
    fn round_trip_mid_day_restart_resumes_without_double_count() {
        let conn = tmp_db();
        let mut st = DayState::new(D1);
        // morning: two samples in bucket 20 (05:00-05:15)
        apply_sample(
            &mut st,
            &Sample {
                wh_today: 1000,
                watts_now: 100,
                now: 1000,
            },
            D1,
            20,
        );
        apply_sample(
            &mut st,
            &Sample {
                wh_today: 2000,
                watts_now: 200,
                now: 1060,
            },
            D1,
            20,
        );
        assert_eq!(st.kwh[20], 1.0);
        save_today(&conn, &st).unwrap();

        // "restart": reload and keep folding samples in the same bucket
        let mut re = load_today(&conn, D1).expect("row reloads");
        assert_eq!(re.kwh[20], 1.0);
        assert_eq!(re.wh_start[20], 1000.0);
        assert_eq!(re.wh_today, 2000); // card restored from last_wh
        assert_eq!(re.peak_w, 200);
        assert_eq!(re.last_bucket, 20);
        apply_sample(
            &mut re,
            &Sample {
                wh_today: 3000,
                watts_now: 150,
                now: 1120,
            },
            D1,
            20,
        );
        // continued from the persisted baseline: (3000-1000)/1000, no
        // re-seed at 2000 (which would have shown 1.0)
        assert_eq!(re.kwh[20], 2.0);
    }

    #[test]
    fn restart_across_bucket_boundary_within_gate_carries_from_last_wh() {
        let conn = tmp_db();
        let mut st = DayState::new(D1);
        apply_sample(
            &mut st,
            &Sample {
                wh_today: 5000,
                watts_now: 10,
                now: 2000,
            },
            D1,
            40,
        );
        save_today(&conn, &st).unwrap();

        let mut re = load_today(&conn, D1).unwrap();
        // first sample after restart lands in the NEXT bucket 55 s after
        // the stored sample: adjacent and within the 180 s gate
        apply_sample(
            &mut re,
            &Sample {
                wh_today: 6500,
                watts_now: 10,
                now: 2055,
            },
            D1,
            41,
        );
        assert_eq!(re.wh_start[41], 5000.0); // carried across the boundary
        assert_eq!(re.kwh[41], 1.5);
    }

    #[test]
    fn absent_or_corrupt_row_is_fresh_start() {
        let conn = tmp_db();
        assert!(load_today(&conn, D1).is_none());

        conn.execute(
            "INSERT INTO day (date, kwh_15m, wh_start, last_wh, last_ts, peak_w)
               VALUES (?1, x'00', x'00', -1, 0, 0)",
            params![D1],
        )
        .unwrap();
        assert!(load_today(&conn, D1).is_none(), "short blob -> fresh start");
    }

    /// Ticket 04 read-only helpers: present keys in a range and the full
    /// local span (both verbatim ISO strings; schema/write paths untouched).
    #[test]
    fn resync_read_helpers_report_present_dates_and_span() {
        let conn = tmp_db();
        assert_eq!(local_date_range(&conn).unwrap(), None);
        assert!(dates_in_range(&conn, "2026-11-01", "2026-11-30").unwrap().is_empty());

        save_day_wh(&conn, "2026-11-03", 100);
        save_day_wh(&conn, "2026-11-01", 100);
        save_day_wh(&conn, "2026-11-22", 100);

        assert_eq!(
            local_date_range(&conn).unwrap(),
            Some(("2026-11-01".to_string(), "2026-11-22".to_string()))
        );
        assert_eq!(
            dates_in_range(&conn, "2026-11-01", "2026-11-05").unwrap(),
            vec!["2026-11-01".to_string(), "2026-11-03".to_string()]
        );
        assert!(dates_in_range(&conn, "2026-11-05", "2026-11-10").unwrap().is_empty());
    }

    #[test]
    fn other_dates_are_pruned() {
        let conn = tmp_db();
        save_today(&conn, &DayState::new("2026-11-18")).unwrap();
        save_today(&conn, &DayState::new(D1)).unwrap();
        assert_eq!(prune_older_than(&conn, D1).unwrap(), 1);
        assert!(load_today(&conn, D1).is_some());
        assert!(load_today(&conn, "2026-11-18").is_none());
    }

    #[test]
    fn rollover_saves_empty_new_day() {
        let conn = tmp_db();
        let mut st = DayState::new(D1);
        apply_sample(
            &mut st,
            &Sample {
                wh_today: 9000,
                watts_now: 900,
                now: 5000,
            },
            D1,
            50,
        );
        rollover(&mut st, "2026-11-20");
        save_today(&conn, &st).unwrap();
        let re = load_today(&conn, "2026-11-20").unwrap();
        assert!(re.kwh.iter().all(|k| *k < 0.0));
        assert_eq!(re.peak_w, 0);
    }

    fn save_day_wh(conn: &Connection, date: &str, wh: i64) {
        let mut st = DayState::new(date);
        st.last_wh = wh;
        save_today(conn, &st).unwrap();
    }

    #[test]
    fn load_history_computes_30d_and_26w_mon_sun_with_gaps_and_zero_days() {
        let conn = tmp_db();
        // 2026-11-28 is a Saturday (Mon of current week is 2026-11-23).
        // Seed:
        // - 2026-11-28 (today, Sat) -> live override 2500 Wh
        // - 2026-11-25 (Wed, current week) -> 10000 Wh
        // - 2026-11-23 (Mon, current week) -> 0 Wh (recorded zero-production day)
        // - 2026-11-22 (Sun, previous week!) -> 12000 Wh (must NOT bleed into current week)
        // - 2026-11-16 (Mon, previous week) -> 8000 Wh
        // - 2026-10-30 (day index 0 of 30d window ending 2026-11-28) -> 5000 Wh
        // - 2026-10-29 (just outside 30d window, still inside 26w window) -> 7000 Wh
        save_day_wh(&conn, "2026-10-29", 7000);
        save_day_wh(&conn, "2026-10-30", 5000);
        save_day_wh(&conn, "2026-11-16", 8000);
        save_day_wh(&conn, "2026-11-22", 12000);
        save_day_wh(&conn, "2026-11-23", 0);
        save_day_wh(&conn, "2026-11-25", 10000);
        save_day_wh(&conn, "2026-11-28", 1000); // stale DB value overridden by live 2500

        let h = load_history(&conn, "2026-11-28", 2500);
        // 30-day window: [2026-10-30 .. 2026-11-28]
        assert!((h.days_kwh[0] - 5.0).abs() < 1e-6); // 2026-10-30
        assert!(h.days_kwh[1] < 0.0); // 2026-10-31 missing
        assert!((h.days_kwh[23] - 12.0).abs() < 1e-6); // 2026-11-22
        assert_eq!(h.days_kwh[24], 0.0); // 2026-11-23 present with 0 Wh
        assert!((h.days_kwh[26] - 10.0).abs() < 1e-6); // 2026-11-25
        assert!((h.days_kwh[29] - 2.5).abs() < 1e-6); // 2026-11-28 live override

        // 26-week Mon-Sun window: index 25 = 2026-11-23..2026-11-29 (0 + 10000 + 2500 = 12.5 kWh)
        assert!((h.weeks_kwh[25] - 12.5).abs() < 1e-6);
        // index 24 = 2026-11-16..2026-11-22 (8000 + 12000 = 20.0 kWh)
        assert!((h.weeks_kwh[24] - 20.0).abs() < 1e-6);
        // index 23 = 2026-11-09..2026-11-15 (empty -> -1.0)
        assert!(h.weeks_kwh[23] < 0.0);
        // index 21 = 2026-10-26..2026-11-01 (2026-10-29 7000 + 2026-10-30 5000 = 12.0 kWh)
        assert!((h.weeks_kwh[21] - 12.0).abs() < 1e-6);
    }
}
