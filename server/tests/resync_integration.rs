//! Integration test: the resync CLI walker (ticket 04,
//! specs/spec-remote-history.md) driven against the same in-process
//! fake remote as the pusher tests — the fake-socket pattern, reused
//! verbatim from tests/common — plus the ticket-02-style RemoteTable
//! applying the posted upserts, so convergence/duplication is observed
//! as remote state, not module internals.
//!
//! Covers (ticket 04): `--from` walks the inclusive range with
//! pusher-identical shape and auth; days with no local row produce no
//! writes; the run summary reports pushed/skipped/rows (the local half
//! of the discrepancy check); the same-shape guarantee (a resync batch
//! is byte-identical to the pusher's own first-push batch); duplicate /
//! interleaved same-key application converges with no diff (safe to run
//! while the steady-state pusher is active); and the bounded per-batch
//! retry under a failing or hung remote reporting failure for a nonzero
//! exit. The real binary's CLI posture (unset env, --help) is exercised
//! by spawning the built server binary.

use std::time::{Duration, Instant};

use chrono::NaiveDate;

use solar_push_server::buckets::{apply_sample, DayState, Sample};
use solar_push_server::resync::{self, ResyncTarget};
use solar_push_server::store;
use rusqlite::Connection;

use common::{day_with_data, Behavior, FakeRemote, RemoteTable, DATE, TOKEN};

mod common;

/* ---- helpers ---- */

fn d(s: &str) -> NaiveDate {
    NaiveDate::parse_from_str(s, "%Y-%m-%d").unwrap()
}

fn run_target(
    conn: &Connection,
    target: &ResyncTarget,
    url: &str,
) -> resync::Summary {
    let (start, end) = resync::resolve(conn, target)
        .expect("target resolves")
        .expect("the local history is non-empty");
    resync::run(conn, start, end, url, TOKEN).expect("walk completes")
}

/// Seed one local `day` row with deterministic content (buckets 36/37),
/// like the fake harness's `day_with_data` but on an arbitrary date.
fn seed_day(conn: &Connection, date: &str, wh: u32) {
    let mut st = DayState::new(date);
    apply_sample(&mut st, &Sample { wh_today: wh, watts_now: wh, now: 1000 }, date, 36);
    apply_sample(&mut st, &Sample { wh_today: wh + 500, watts_now: wh, now: 1060 }, date, 37);
    store::save_today(conn, &st).unwrap();
}

fn seeded_db(dates: &[(&str, u32)]) -> Connection {
    let conn = store::open(":memory:").expect("in-memory db opens");
    for (date, wh) in dates {
        seed_day(&conn, date, *wh);
    }
    conn
}

/* ---- ticket 04 (a): --from walks the inclusive range, right shape + auth ---- */

#[test]
fn resync_from_walks_the_inclusive_range_with_pusher_shape_and_auth() {
    let remote = FakeRemote::start();
    let conn = seeded_db(&[("2026-11-01", 50_000), ("2026-11-03", 60_000), ("2026-11-05", 70_000)]);

    let target = ResyncTarget::From { from: d("2026-11-01") };
    let s = run_target(&conn, &target, &remote.url);

    assert_eq!(s.days_scanned, 5, "the whole inclusive range is walked");
    assert_eq!(s.days_pushed, 3);
    assert_eq!(s.days_skipped, 2, "2026-11-02 and 2026-11-04 have no local row");
    assert_eq!(remote.count(), 3, "one batch per locally present day, none for gaps");

    // calendar order, pusher shape on every batch: metadata verbatim from
    // each local row (wh+500 is the seeded last_wh), rows for that day only
    for (i, (date, wh)) in [
        ("2026-11-01", 50_000i64),
        ("2026-11-03", 60_000),
        ("2026-11-05", 70_000),
    ]
    .iter()
    .enumerate()
    {
        let (req_line, auth, v) = remote.request(i);
        assert_eq!(req_line, "POST /ingest");
        assert_eq!(auth.as_deref(), Some(&*format!("Bearer {TOKEN}")));
        assert_eq!(v["v"], 1, "the shared ingest contract version");
        // one day's metadata, verbatim from the local row
        assert_eq!(v["days"].as_array().unwrap().len(), 1);
        assert_eq!(v["days"][0]["date"], *date);
        assert_eq!(v["days"][0]["last_wh"], wh + 500);
        // expanded rows for that day only
        let rows = v["rows"].as_array().unwrap();
        assert_eq!(rows.len(), 2, "buckets 36 and 37 of {date}");
        for row in rows {
            assert_eq!(row["date"], *date);
        }
    }
    assert_eq!(s.rows_pushed, 6);
}

/* ---- ticket 04 (b): --full and missing days; absent days write nothing ---- */

#[test]
fn days_without_a_local_row_produce_no_writes() {
    let remote = FakeRemote::start();
    let conn = seeded_db(&[("2026-11-01", 50_000), ("2026-11-04", 51_000)]);

    let target = ResyncTarget::From { from: d("2026-11-01") };
    let s = run_target(&conn, &target, &remote.url);

    assert_eq!(s.days_scanned, 4);
    assert_eq!(s.days_pushed, 2);
    assert_eq!(s.days_skipped, 2);
    assert_eq!(remote.count(), 2, "no batch (no POST at all) for a missing day");
    // no zero-row batches sneaked in for the gaps: every posted day is local
    let posted: Vec<String> = (0..remote.count())
        .map(|i| {
            let (_, _, v) = remote.request(i);
            v["days"][0]["date"].as_str().unwrap().to_string()
        })
        .collect();
    assert_eq!(posted, vec!["2026-11-01", "2026-11-04"]);
}

#[test]
fn resync_full_walks_the_entire_local_history() {
    let remote = FakeRemote::start();
    let conn = seeded_db(&[("2026-11-01", 50_000), ("2026-11-03", 60_000)]);

    let s = run_target(&conn, &ResyncTarget::Full, &remote.url);

    assert_eq!(s.days_scanned, 3, "earliest..latest inclusive");
    assert_eq!(s.days_pushed, 2);
    assert_eq!(s.days_skipped, 1, "2026-11-02 missing from local history");
    assert_eq!(remote.count(), 2);
    let (first, last) = (remote.request(0), remote.request(1));
    assert_eq!(first.2["days"][0]["date"], "2026-11-01");
    assert_eq!(last.2["days"][0]["date"], "2026-11-03");
}

/* ---- ticket 04 (c): the stdout summary reports pushed/skipped counts ---- */

#[test]
fn resync_summary_reports_pushed_skipped_rows() {
    let remote = FakeRemote::start();
    let conn = seeded_db(&[("2026-11-01", 50_000), ("2026-11-05", 51_000)]);

    let s = run_target(&conn, &ResyncTarget::From { from: d("2026-11-01") }, &remote.url);

    assert_eq!(
        s,
        resync::Summary {
            days_scanned: 5, // 2026-11-01..2026-11-05 (--from runs to the latest local day)
            days_pushed: 2,
            rows_pushed: 4,
            days_skipped: 3,
            days_failed: 0,
        },
        "the summary the CLI prints doubles as the discrepancy checker's counts"
    );
    // the exact line the CLI prints to stdout (main.rs println!'s this)
    let line = resync::format_summary(&d("2026-11-01"), &d("2026-11-05"), &s);
    for want in [
        "days scanned 5",
        "days pushed 2",
        "rows pushed 4",
        "days skipped 3",
        "days failed 0",
    ] {
        assert!(line.contains(want), "summary '{line}' lacks '{want}'");
    }
}

/* ---- ticket 04 (d): a resync batch is byte-identical to the pusher's ---- */

#[test]
fn resync_batch_is_byte_identical_to_the_pushers_first_push() {
    // resync side: one locally present day, walked through the shared path
    let remote = FakeRemote::start();
    let conn = seeded_db(&[(DATE, 50_000)]);
    run_target(&conn, &ResyncTarget::Full, &remote.url);
    assert_eq!(remote.count(), 1);
    let resync_body = remote.body(0);

    // pusher side: a fresh RemotePusher's FIRST cycle over the same state
    // (its snapshot is empty, so it pushes every set bucket — the same
    // full-day batch), posted through the same /ingest contract
    let remote2 = FakeRemote::start();
    let mut pusher = solar_push_server::remote_push::RemotePusher::new(&remote2.url, TOKEN);
    let st = day_with_data(50_000);
    pusher.push(&pusher.prepare(&st));
    let pusher_body = remote2.body(0);

    // byte-equivalent (the same-shape guarantee, no parallel serialization)
    assert_eq!(resync_body, pusher_body);
    let v: serde_json::Value = serde_json::from_str(&pusher_body).unwrap();
    assert_eq!(v["v"], 1);
    assert_eq!(v["rows"].as_array().unwrap().len(), 2);
}

/* ---- ticket 04 (e): same-key concurrent application converges, no diff ---- */

#[test]
fn same_key_batches_from_resync_and_pusher_converge_on_the_remote() {
    let st = day_with_data(50_000);

    // the resync walker's full-day batch for that day
    let remote_r = FakeRemote::start();
    let conn = seeded_db(&[(DATE, 50_000)]);
    run_target(&conn, &ResyncTarget::Full, &remote_r.url);
    let resync_v: serde_json::Value =
        serde_json::from_str(&remote_r.body(0)).expect("resync batch parses");

    // a concurrently-active pusher over the same day: its first cycle
    // posts a batch carrying the SAME (date, bucket_idx) keys with the
    // SAME values, then one mutated bucket in its next cycle
    let remote_p = FakeRemote::start();
    let mut pusher = solar_push_server::remote_push::RemotePusher::new(&remote_p.url, TOKEN);
    pusher.push(&pusher.prepare(&st));
    let mut st2 = st;
    apply_sample(&mut st2, &Sample { wh_today: 51_200, watts_now: 300, now: 1120 }, DATE, 37);
    pusher.push(&pusher.prepare(&st2));
    let duplicate_v: serde_json::Value =
        serde_json::from_str(&remote_p.body(0)).expect("pusher batch parses");
    let steady_v: serde_json::Value =
        serde_json::from_str(&remote_p.body(1)).expect("steady batch parses");
    assert_ne!(resync_v, steady_v, "the steady batch only carries the changed bucket");

    // (e) duplicate/concurrent application, no-diff: two batches holding
    // the same keys (a resync day and the pusher's first cycle over the
    // same state) applied in EITHER order leave IDENTICAL state — one row
    // per (date, bucket_idx), no duplicates (the design note behind
    // "resync is safe to run while the steady-state pusher is active")
    let mut resync_first = RemoteTable::default();
    resync_first.ingest(&resync_v);
    resync_first.ingest(&duplicate_v);
    let mut pusher_first = RemoteTable::default();
    pusher_first.ingest(&duplicate_v);
    pusher_first.ingest(&resync_v);
    assert_eq!(resync_first.rows(), pusher_first.rows(), "no-diff upsert");
    assert_eq!(resync_first.days(), pusher_first.days());
    assert_eq!(resync_first.rows().len(), 2, "no duplicates");
    assert_eq!(resync_first.rows()[&(DATE.to_string(), 36)], (Some(0.0), Some(50_000.0)));
    assert_eq!(resync_first.rows()[&(DATE.to_string(), 37)], (Some(0.5), Some(50_000.0)));
    assert_eq!(resync_first.days()[DATE], (50_000, 50_500, 1060));

    // and even where the two active batches DISAGREE on a key (the pusher
    // watched bucket 37 mutate between cycles while the resync snapshot
    // was older), interleaving still cannot duplicate or corrupt: exactly
    // one row per key survives, and each key holds one of the pushed values
    let mut a = RemoteTable::default();
    a.ingest(&resync_v);
    a.ingest(&steady_v);
    let mut b = RemoteTable::default();
    b.ingest(&steady_v);
    b.ingest(&resync_v);
    assert_eq!(a.rows().len(), 2, "never duplicated across divergent orders");
    assert_eq!(b.rows().len(), 2);
    assert_eq!(a.rows()[&(DATE.to_string(), 36)], (Some(0.0), Some(50_000.0)));
    assert!((a.rows()[&(DATE.to_string(), 37)].0.unwrap() - 1.2).abs() < 1e-6);
    assert!((b.rows()[&(DATE.to_string(), 37)].0.unwrap() - 0.5).abs() < 1e-6);
    let na = a.days().len() == 1 && a.days().contains_key(DATE);
    let nb = b.days().len() == 1 && b.days().contains_key(DATE);
    assert!(na && nb, "exactly one metadata row per date, no duplication");
    let ma = a.days()[DATE];
    let mb = b.days()[DATE];
    // with a divergent value on the key, the upsert's last-write-wins
    // ordering shows in the metadata too — one of the two posted values,
    // never a corrupt blend
    let ok_meta = |m: (u32, i64, i64)| m == (50_000, 50_500, 1060) || m == (50_000, 51_200, 1120);
    assert!(ok_meta(ma), "one of the pushed metadata values: {ma:?}");
    assert!(ok_meta(mb), "one of the pushed metadata values: {mb:?}");
}

/* ---- ticket 04: the bounded retry applies exactly as the pusher's ---- */

#[test]
fn failing_remote_gets_the_same_bounded_per_batch_retry() {
    let remote = FakeRemote::start_with(Behavior::Err500);
    let conn = seeded_db(&[("2026-11-01", 50_000), ("2026-11-03", 60_000)]);

    let s = run_target(&conn, &ResyncTarget::From { from: d("2026-11-01") }, &remote.url);

    assert_eq!(
        remote.count(),
        6,
        "3 bounded attempts per day, per the pusher's contract"
    );
    assert_eq!(s.days_pushed, 0);
    assert_eq!(s.days_failed, 2, "both days report failure");
    assert_eq!(resync::exit_code(&s), 1, "the CLI exits nonzero");
}

#[test]
fn hung_remote_costs_the_same_per_batch_ceiling() {
    let remote = FakeRemote::start_with(Behavior::Hang);
    let conn = seeded_db(&[(DATE, 50_000)]);

    let t0 = Instant::now();
    let s = run_target(&conn, &ResyncTarget::Full, &remote.url);
    let elapsed = t0.elapsed();

    assert_eq!(s.days_failed, 1);
    assert_eq!(
        remote.accepts.load(std::sync::atomic::Ordering::SeqCst),
        3,
        "3 bounded attempts against the hung peer"
    );
    assert!(elapsed >= Duration::from_secs(4), "timeouts actually waited");
    assert!(elapsed < Duration::from_secs(12), "bounded per batch: {elapsed:?}");
    assert_eq!(resync::exit_code(&s), 1, "the CLI exits nonzero");
}

/* ---- the real binary's CLI posture ---- */

fn run_cli(args: &[&str]) -> (bool, String, String) {
    let out = std::process::Command::new(env!("CARGO_BIN_EXE_solar-push-server"))
        .args(args)
        .env_remove("REMOTE_URL")
        .env_remove("PUSH_TOKEN")
        .output()
        .expect("the built binary runs");
    (
        out.status.success(),
        String::from_utf8_lossy(&out.stdout).to_string(),
        String::from_utf8_lossy(&out.stderr).to_string(),
    )
}

#[test]
fn cli_without_env_config_fails_loudly_nonzero_and_pushes_nothing() {
    let (ok, _, err) = run_cli(&["resync", "--full"]);
    assert!(!ok, "unset REMOTE_URL/PUSH_TOKEN must exit nonzero");
    assert!(
        err.contains("REMOTE_URL") && err.contains("PUSH_TOKEN"),
        "clear error naming the missing config, got: {err}"
    );
}

#[test]
fn cli_help_prints_usage_and_the_env_requirement() {
    let (ok, out, _) = run_cli(&["resync", "--help"]);
    assert!(ok, "--help exits 0");
    assert!(
        out.contains("solar-push-server resync --from YYYY-MM-DD")
            && out.contains("solar-push-server resync --full"),
        "usage documented, got: {out}"
    );
    assert!(
        out.contains("REMOTE_URL") && out.contains("PUSH_TOKEN"),
        "the env requirement is documented in the help text"
    );
}
