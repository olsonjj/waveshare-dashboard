//! resync.rs — the local resync walker (ticket 04,
//! specs/spec-remote-history.md): a CLI path on the existing server
//! binary (`resync --from YYYY-MM-DD` / `resync --full`) that re-walks
//! local `day` rows through the IDENTICAL upsert path as the
//! steady-state pusher — the initial backfill after first deployment
//! and the discrepancy-repair tool whenever local and remote disagree.
//!
//! The walker holds no serialization of its own: every batch is the
//! pusher's own `prepare_full_day` batch (see remote_push.rs), pushed
//! through the same `push` with the same bounded inline retry (3
//! attempts × ~2 s per attempt), so resync and steady-state pushes
//! cannot drift into two JSON shapes.
//!
//! Concurrency posture: resync is safe to run while the steady-state
//! pusher is active. Every write is an idempotent upsert keyed on the
//! remote's `(date, bucket_idx)` (plus the date-keyed metadata sidecar),
//! so two same-key batches — a resync day and a poller batch — applied
//! in any order converge to the same state. This is proven against the
//! RemoteTable harness by
//! `same_key_batches_from_resync_and_pusher_converge_on_the_remote`
//! (tests/resync_integration.rs).
//!
//! The SQL side is read-only: `store::dates_in_range`,
//! `store::local_date_range`, and `store::load_today` only SELECT —
//! schema, pragmas, and write paths in store.rs are untouched. A
//! momentarily busy local DB (the poller's short write lock) surfaces as
//! an error with a nonzero exit; simply re-run, every batch is
//! idempotent.

use std::collections::HashSet;

use chrono::{Days, NaiveDate};
use rusqlite::Connection;

use crate::remote_push::RemotePusher;
use crate::store;

/// What to walk. `From` = `resync --from YYYY-MM-DD`: the inclusive
/// calendar range starting at `from`, up to the latest local day (but
/// never before `from`); `Full` = `resync --full`: the entire local
/// history.
pub enum ResyncTarget {
    From { from: NaiveDate },
    Full,
}

/// What one run did. Counts are calendar days in the inclusive range:
/// each walked day is either pushed (one pusher-shaped batch, possibly a
/// metadata-only one for a rolled-over empty day), skipped (no local row
/// → no writes; also covers a locally corrupt row), or failed (the
/// pusher's bounded retry exhausted).
#[derive(Debug, Default, PartialEq)]
pub struct Summary {
    pub days_scanned: u64,
    pub days_pushed: u64,
    pub rows_pushed: u64,
    pub days_skipped: u64,
    /// Batches that failed after the full bounded retry; the CLI maps
    /// any of these to a nonzero exit.
    pub days_failed: u64,
}

/// The inclusive calendar range to walk, or `None` when the local `day`
/// table is empty (`--from` or `--full`: nothing to push; the CLI says so
/// and exits 0).
pub fn resolve(
    conn: &Connection,
    target: &ResyncTarget,
) -> Result<Option<(NaiveDate, NaiveDate)>, String> {
    // the (earliest, latest) local "YYYY-MM-DD" keys, if any
    let range = || {
        store::local_date_range(conn)
            .map_err(|e| format!("local history scan failed: {e}"))
    };
    Ok(match target {
        ResyncTarget::From { from } => {
            // latest local day, but never before `from`. An empty history
            // is nothing to push — Ok(None), same as `Full` (the CLI says
            // so and exits 0); only an EXISTING unparsable key fails
            // loudly like the `Full` branch — keys are always the
            // server's own ISO dates, anything else is local corruption
            match range()? {
                None => None,
                Some((_, max)) => Some((*from,
                    parse_date(&max).ok_or_else(range_not_parsable)?.max(*from))),
            }
        }
        ResyncTarget::Full => match range()? {
            None => None,
            Some((min, max)) => match (parse_date(&min), parse_date(&max)) {
                (Some(min), Some(max)) => Some((min, max)),
                _ => return Err(range_not_parsable()),
            },
        },
    })
}

fn range_not_parsable() -> String {
    String::from("local `day` key is not YYYY-MM-DD — local corruption")
}

/// Walk `[start, end]` calendar days: one pusher-shaped batch per
/// locally present day (via the shared `prepare_full_day` + `push`
/// path), nothing at all for absent days. Returns the summary; the CLI
/// prints it (also usable as the local-side half of a discrepancy check,
/// alongside `GET /history` from the remote).
pub fn run(
    conn: &Connection,
    start: NaiveDate,
    end: NaiveDate,
    base_url: &str,
    token: &str,
) -> Result<Summary, String> {
    let present: HashSet<String> = store::dates_in_range(conn, &iso(start), &iso(end))
        .map_err(|e| format!("local history scan failed: {e}"))?
        .into_iter()
        .collect();
    let mut pusher = RemotePusher::new(base_url, token);
    let mut sum = Summary::default();
    let span = end.signed_duration_since(start).num_days().max(0) as u64;
    for i in 0..=span {
        let date = start
            .checked_add_days(Days::new(i))
            .expect("walk stays within real calendar dates");
        let ds = iso(date);
        sum.days_scanned += 1;
        if !present.contains(&ds) {
            sum.days_skipped += 1;
            continue;
        }
        // no separate row decoder: reload the day exactly as at startup.
        // Corrupt blobs read as absent (same posture), so no batch either.
        let Some(st) = store::load_today(conn, &ds) else {
            sum.days_skipped += 1;
            continue;
        };
        let prep = pusher.prepare_full_day(&st);
        let rows = prep.batch().rows.len() as u64;
        if pusher.push(&prep) {
            sum.days_pushed += 1;
            sum.rows_pushed += rows;
        } else {
            sum.days_failed += 1;
        }
    }
    Ok(sum)
}

/// The one-line stdout summary of a run: days scanned, pushed, rows
/// pushed, skipped (the discrepancy checker's local-side counts).
pub fn format_summary(start: &NaiveDate, end: &NaiveDate, s: &Summary) -> String {
    format!(
        "[resync] {}..{} (inclusive): days scanned {}, days pushed {}, \
         rows pushed {}, days skipped {}, days failed {}",
        iso(*start),
        iso(*end),
        s.days_scanned,
        s.days_pushed,
        s.rows_pushed,
        s.days_skipped,
        s.days_failed,
    )
}

/// The CLI exit code: a run that could not push every present day is a
/// failure (the remote may need the run repeated once it heals).
pub fn exit_code(s: &Summary) -> i32 {
    if s.days_failed > 0 {
        1
    } else {
        0
    }
}

fn parse_date(s: &str) -> Option<NaiveDate> {
    NaiveDate::parse_from_str(s, "%Y-%m-%d").ok()
}

fn iso(d: NaiveDate) -> String {
    d.format("%Y-%m-%d").to_string()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::buckets::{apply_sample, DayState, Sample};

    fn mem_db() -> Connection {
        crate::store::open(":memory:").expect("in-memory db opens")
    }

    fn seed(conn: &Connection, date: &str, wh: u32) {
        let mut st = DayState::new(date);
        apply_sample(&mut st, &Sample { wh_today: wh, watts_now: wh, now: 1000 }, date, 36);
        apply_sample(
            &mut st,
            &Sample {
                wh_today: wh + 500,
                watts_now: wh,
                now: 1060,
            },
            date,
            37,
        );
        crate::store::save_today(conn, &st).unwrap();
    }

    fn d(s: &str) -> NaiveDate {
        parse_date(s).unwrap()
    }

    #[test]
    fn resolve_from_bounds_the_walk_at_the_latest_local_day() {
        let conn = mem_db();
        seed(&conn, "2026-11-03", 50_000);
        let r = resolve(&conn, &ResyncTarget::From { from: d("2026-11-01") }).unwrap();
        assert_eq!(r, Some((d("2026-11-01"), d("2026-11-03"))));
        // a --from after the history start still walks up to --from itself
        let r = resolve(&conn, &ResyncTarget::From { from: d("2027-05-01") }).unwrap();
        assert_eq!(r, Some((d("2027-05-01"), d("2027-05-01"))));
    }

    #[test]
    fn resolve_full_is_none_on_no_local_rows() {
        let conn = mem_db();
        assert_eq!(resolve(&conn, &ResyncTarget::Full).unwrap(), None);
    }

    #[test]
    fn resolve_from_is_none_on_no_local_rows() {
        // regression: the `--from` branch used to conflate an empty
        // history with an unparsable key and exit 1 with "local `day`
        // key is not YYYY-MM-DD — local corruption"
        let conn = mem_db();
        let empty = resolve(&conn, &ResyncTarget::From { from: d("2026-11-01") })
            .unwrap();
        assert_eq!(empty, None);
    }

    #[test]
    fn exit_code_is_nonzero_only_when_a_day_failed() {
        let ok = Summary::default();
        assert_eq!(exit_code(&ok), 0);
        assert_eq!(exit_code(&Summary { days_failed: 1, ..Summary::default() }), 1);
    }

    #[test]
    fn summary_line_reports_scanned_pushed_rows_skipped_and_failed() {
        let s = Summary {
            days_scanned: 5,
            days_pushed: 3,
            rows_pushed: 6,
            days_skipped: 2,
            days_failed: 0,
        };
        let line = format_summary(&d("2026-11-01"), &d("2026-11-05"), &s);
        assert_eq!(
            line,
            "[resync] 2026-11-01..2026-11-05 (inclusive): days scanned 5, \
             days pushed 3, rows pushed 6, days skipped 2, days failed 0"
        );
    }
}
