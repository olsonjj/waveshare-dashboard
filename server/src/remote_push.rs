//! remote_push.rs — the remote-history pusher (specs/spec-remote-history.md).
//!
//! Runs inside the existing 60 s Envoy poll cycle: after the successful
//! SQLite write the caller snapshots what changed (under the state lock),
//! releases the lock, and lets this module upsert the batch to the
//! configured remote over bearer-token HTTP. Retries are inline and
//! bounded (3 attempts × ~2 s per attempt) so a hung remote can delay
//! only that poll cycle, never the 1 s board feed (which runs on its own
//! thread and shares nothing with a push in flight).
//!
//! One JSON shape serves push, resync, and read (ticket 02 implements
//! `POST /ingest` against it): the `day` table expanded to one row per
//! `(date, bucket_idx)` with nullable kwh/wh_start (`null` = no data —
//! the table's -1 sentinel is NEVER sent as a number), plus day-level
//! metadata (`peak_w`, `last_wh`, `last_ts`) sent verbatim. Date strings
//! are the host-local "YYYY-MM-DD" consumed and sent verbatim, never
//! re-derived.
//!
//! Config: env-only (REMOTE_URL, PUSH_TOKEN, REMOTE_PUSH_INTERVAL_S).
//! Unset/partial config = disabled with a one-time log; poll behavior is
//! otherwise identical.
//!
//! Push pacing (the Neon free-tier CU-hours posture): the remote's
//! Postgres (Neon) sleeps after ~5 idle minutes and every /ingest POST
//! wakes it, so pushes are gated twice:
//!   * interval — at most one push ATTEMPT per REMOTE_PUSH_INTERVAL_S
//!     (default 30 min): the first push after startup is immediate, and
//!     a FAILED attempt counts, so a down remote reconciles at the next
//!     interval instead of retrying every 60 s poll cycle; and
//!   * no-op — a batch with no changed bucket rows AND no changed day
//!     metadata since the last successful push is skipped entirely
//!     (the old metadata-only duplicate upsert kept the DB awake), so
//!     quiet periods let Neon sleep. The snapshot only advances on
//!     success, so whatever is skipped or fails is captured in full by
//!     the next push — a manual `resync` remains the repair path of
//!     last resort.
//! The 60 s Envoy poll, the SQLite saves, and the 1 s board feed are
//! untouched by this gating; only the remote HTTP pushes are.
//! This is NOT the board push contract (`"v": 1` line protocol in
//! push.rs); it merely versions this HTTP payload shape.

use std::time::{Duration, Instant};

use serde::Serialize;

use crate::buckets::{DayState, N_BUCKETS};

pub const INGEST_PATH: &str = "/ingest";

/// Bounded inline retry: 3 attempts with a per-attempt (connect+total)
/// timeout of ~2 s, then give up for the cycle — a hung remote costs at
/// most ~6-7 s, and the next poll cycle retries (once the push interval
/// allows a new attempt — see `RemotePusher::due`).
const PUSH_ATTEMPTS: u32 = 3;
const ATTEMPT_TIMEOUT: Duration = Duration::from_secs(2);
const RETRY_BACKOFF: Duration = Duration::from_millis(250);

/// Default minimum gap between remote push attempts, seconds: 30 minutes
/// (`REMOTE_PUSH_INTERVAL_S`). Chosen so quiet periods outlast Neon's ~5
/// idle-minute compute sleep while keeping the remote at most ~30 min
/// stale after a change.
pub const DEFAULT_PUSH_INTERVAL_S: u64 = 1800;
/// Interval floor, seconds: the steady-state 60 s poll cycle. A 0 or
/// sub-minute value would push every poll and defeat the idle-sleep
/// posture, so it is clamped (with a warning) instead of honored.
pub const MIN_PUSH_INTERVAL_S: u64 = 60;

/// One expanded bucket row: the `day` table's 96-slot series unpacked.
#[derive(Debug, PartialEq, Serialize)]
pub struct BucketRow {
    /// Local date "YYYY-MM-DD", verbatim.
    pub date: String,
    /// 15-minute bucket index, 0..=95.
    pub bucket_idx: u8,
    /// kWh for the bucket; `null` = no data (the day table's -1.0).
    pub kwh: Option<f32>,
    /// Cumulative Wh reading that opened the bucket; `null` = unset.
    pub wh_start: Option<f32>,
}

/// One day's metadata (the `day` table's scalar columns, verbatim).
#[derive(Debug, PartialEq, Serialize)]
pub struct DayMeta {
    pub date: String,
    /// Highest watts observed the day.
    pub peak_w: u32,
    /// Last accepted cumulative Wh reading; -1 = none yet.
    pub last_wh: i64,
    /// Epoch seconds of the last accepted sample; 0 = unknown.
    pub last_ts: i64,
}

/// The whole upsert batch: one shape for push, resync, and read.
#[derive(Debug, PartialEq, Serialize)]
pub struct IngestBatch {
    /// Payload-shape version (this HTTP ingest contract, ticket 02).
    pub v: u8,
    pub rows: Vec<BucketRow>,
    pub days: Vec<DayMeta>,
}

/// The last-successfully-pushed day, for change detection.
#[derive(Debug, PartialEq, Clone)]
struct PushedDay {
    date: String,
    kwh: [f32; N_BUCKETS],
    wh_start: [f32; N_BUCKETS],
    peak_w: u32,
    last_wh: i64,
    last_ts: i64,
}

impl PushedDay {
    /// Whether `st`'s day identity + metadata (date, peak, last reading,
    /// last timestamp) is unchanged from this snapshot — the metadata half
    /// of the no-op decision (the rows half is the empty diff).
    fn same_day_metadata(&self, st: &DayState) -> bool {
        self.date == st.date
            && self.peak_w == st.peak_w
            && self.last_wh == st.last_wh
            && self.last_ts == st.last_ts
    }
}

/// What one poll cycle would push: the batch plus the snapshot to keep
/// on success, and whether the batch is a NO-OP (nothing to send: zero
/// changed bucket rows and day metadata identical to the last
/// successfully pushed snapshot — the interval gate skips these without
/// recording an attempt). `prepare` runs under the state lock; `push`
/// runs after it is released.
pub struct Prepared {
    batch: IngestBatch,
    pushed: PushedDay,
    no_op: bool,
}

impl Prepared {
    /// The batch to upsert (read-only accessor for non-crate callers,
    /// e.g. the resync walker counting its rows). The JSON shape is the
    /// pusher's own `IngestBatch` — never re-serialized elsewhere.
    pub fn batch(&self) -> &IngestBatch {
        &self.batch
    }

    /// Whether this batch carries nothing the remote does not already
    /// hold (no changed rows, unchanged day metadata, same date).
    pub fn is_no_op(&self) -> bool {
        self.no_op
    }
}

/// The remote pusher. Constructed once at startup (from env); owned by
/// the poll thread, so `snapshot` needs no lock.
pub struct RemotePusher {
    http: reqwest::blocking::Client,
    base_url: String,
    token: String,
    snapshot: Option<PushedDay>,
    /// Minimum gap (env REMOTE_PUSH_INTERVAL_S) between push ATTEMPTS,
    /// successful or not — failed attempts count, so a down remote is
    /// retried at the next interval, not every poll cycle.
    min_interval: Duration,
    /// When the last push attempt was made (None = never, i.e. the first
    /// push after startup is immediate).
    last_attempt: Option<Instant>,
    /// One-time log flag: "change pending, deferred to the interval" —
    /// logged on the FIRST deferred cycle, not every 60 s poll.
    defer_logged: bool,
}

impl RemotePusher {
    /// Config from env: REMOTE_URL (remote base URL), PUSH_TOKEN, and
    /// the optional REMOTE_PUSH_INTERVAL_S gap between pushes. Unset or
    /// partially set URL/token = `None` (disabled), logged once — run
    /// locally with zero setup and identical poll behavior.
    pub fn from_env() -> Option<RemotePusher> {
        from_vars(
            std::env::var("REMOTE_URL").ok(),
            std::env::var("PUSH_TOKEN").ok(),
            std::env::var("REMOTE_PUSH_INTERVAL_S").ok().as_deref(),
        )
    }

    /// The enabled constructor: real HTTP with the bounded-attempt
    /// timeouts and the DEFAULT push interval (the env override only
    /// enters through `from_env`). `new`-via-env is the only production
    /// path; tests build it directly against a fake remote.
    pub fn new(base_url: &str, token: &str) -> RemotePusher {
        RemotePusher::new_with_interval(
            base_url,
            token,
            Duration::from_secs(DEFAULT_PUSH_INTERVAL_S),
        )
    }

    /// `new` with an explicit minimum push interval (production: the
    /// parsed REMOTE_PUSH_INTERVAL_S; tests: controlled values).
    pub fn new_with_interval(base_url: &str, token: &str, min_interval: Duration) -> RemotePusher {
        let http = reqwest::blocking::Client::builder()
            .connect_timeout(ATTEMPT_TIMEOUT)
            .timeout(ATTEMPT_TIMEOUT)
            .build()
            .expect("reqwest client builds");
        RemotePusher {
            http,
            base_url: base_url.trim_end_matches('/').to_string(),
            token: token.to_string(),
            snapshot: None,
            min_interval,
            last_attempt: None,
            defer_logged: false,
        }
    }

    /// Diff `st` against the last successfully pushed day: every changed
    /// `(date, bucket_idx)` row plus today's metadata. Cheap and pure —
    /// the caller holds the state lock only for this. An unchanged table
    /// prepares zero rows (the metadata upsert is a harmless duplicate,
    /// idempotent on the remote's `(date, bucket_idx)`/date keys).
    pub fn prepare(&self, st: &DayState) -> Prepared {
        // Only the row predicate differs from the shared full-day entry:
        // same day = diff against what the remote already has, fresh day
        // (first push or local-midnight rollover) = every bucket that
        // holds any data.
        let rows = match &self.snapshot {
            Some(p) if p.date == st.date => {
                let changed = |i: usize| {
                    p.kwh[i] != st.kwh[i] || p.wh_start[i] != st.wh_start[i]
                };
                day_rows(st, changed)
            }
            _ => full_day_rows(st),
        };
        self.prepared(st, rows)
    }

    /// The shared full-day entry (ticket 04): exactly what a FRESH first
    /// push of `st` would send — every bucket holding any data, expanded,
    /// plus the day metadata. Both `prepare`'s fresh-day branch and the
    /// resync walker build their batches through this one collection path
    /// and push both through the same `push` (with the same bounded
    /// retry), so resync cannot drift from the pusher's serialization.
    pub fn prepare_full_day(&self, st: &DayState) -> Prepared {
        self.prepared(st, full_day_rows(st))
    }

    /// The single `Prepared` construction: one `IngestBatch` (one shape
    /// for push and resync) plus the snapshot to advance on success.
    fn prepared(&self, st: &DayState, rows: Vec<BucketRow>) -> Prepared {
        // No-op = nothing new for the remote: zero changed rows AND day
        // metadata identical to the last successful push of the SAME day.
        // A snapshot-less pusher or a fresh (rolled-over) date is never a
        // no-op, even with zero rows (the day row must still be created).
        let no_op = rows.is_empty()
            && self
                .snapshot
                .as_ref()
                .is_some_and(|p| p.same_day_metadata(st));
        Prepared {
            batch: IngestBatch {
                v: 1,
                rows,
                days: vec![DayMeta {
                    date: st.date.clone(),
                    peak_w: st.peak_w,
                    last_wh: st.last_wh,
                    last_ts: st.last_ts,
                }],
            },
            pushed: PushedDay {
                date: st.date.clone(),
                kwh: st.kwh,
                wh_start: st.wh_start,
                peak_w: st.peak_w,
                last_wh: st.last_wh,
                last_ts: st.last_ts,
            },
            no_op,
        }
    }

    /// Whether this cycle should attempt the push now (the caller still
    /// decides nothing else — on `true` it calls `push`, which records
    /// the attempt either way). Gating rules:
    ///   * a no-op batch is never due (and never records an attempt);
    ///   * the first non-no-op batch after startup IS (immediate);
    ///   * otherwise at most one attempt per `min_interval` — a failed
    ///     push counts, so the (snapshot-backed, full-diff) reconciliation
    ///     happens at the next interval, not on every poll cycle.
    pub fn due(&mut self, prep: &Prepared) -> bool {
        if prep.is_no_op() {
            return false;
        }
        match self.last_attempt {
            None => true,
            Some(t) if t.elapsed() >= self.min_interval => true,
            Some(t) => {
                if !self.defer_logged {
                    self.defer_logged = true;
                    println!(
                        "[remote] change pending — push deferred until {}s have elapsed since \
                         the last attempt ({}s so far; REMOTE_PUSH_INTERVAL_S = {}s)",
                        self.min_interval.as_secs(),
                        t.elapsed().as_secs(),
                        self.min_interval.as_secs()
                    );
                }
                false
            }
        }
    }

    /// POST the batch to `{REMOTE_URL}/ingest` with the bearer token;
    /// inline bounded retry (PUSH_ATTEMPTS × ATTEMPT_TIMEOUT), then give
    /// up for the cycle with a warning — the next ATTEMPT happens once the
    /// push interval allows (see `due`), and re-diffs from the unchanged
    /// snapshot (which only advances on success), reconciling everything
    /// the failed push missed. Returns whether the push landed.
    ///
    /// Recording the attempt time happens before the first try: a failed
    /// push consumes the interval window exactly like a successful one,
    /// so a down remote never produces a per-poll retry storm.
    pub fn push(&mut self, prep: &Prepared) -> bool {
        self.last_attempt = Some(Instant::now());
        self.defer_logged = false;
        let url = format!("{}{}", self.base_url, INGEST_PATH);
        let body = match serde_json::to_string(&prep.batch) {
            Ok(b) => b,
            Err(e) => {
                eprintln!("[remote] batch serialization failed: {e}");
                return false;
            }
        };
        let started = Instant::now();
        let mut err = String::from("no attempt made");
        for attempt in 1..=PUSH_ATTEMPTS {
            if attempt > 1 {
                std::thread::sleep(RETRY_BACKOFF);
            }
            match self
                .http
                .post(&url)
                .bearer_auth(&self.token)
                .header("Content-Type", "application/json")
                .body(body.clone())
                .send()
            {
                Ok(resp) if resp.status().is_success() => {
                    self.snapshot = Some(prep.pushed.clone());
                    println!(
                        "[remote] pushed {} row(s) for {} ({attempt} attempt(s), {:?})",
                        prep.batch.rows.len(),
                        prep.batch.days[0].date,
                        started.elapsed()
                    );
                    return true;
                }
                Ok(resp) => err = format!("HTTP {}", resp.status()),
                Err(e) => err = e.to_string(),
            }
            eprintln!("[remote] push attempt {attempt}/{PUSH_ATTEMPTS} failed: {err}");
        }
        eprintln!(
            "[remote] push failed after {PUSH_ATTEMPTS} attempts: {err} — deferring to the next poll cycle"
        );
        false
    }
}

/// The disable/set decision, injectable so tests never touch process
/// env. Both vars set = enabled; otherwise disabled with a one-time log.
fn from_vars(
    url: Option<String>,
    token: Option<String>,
    interval: Option<&str>,
) -> Option<RemotePusher> {
    match (url, token) {
        (Some(u), Some(t)) => Some(RemotePusher::new_with_interval(
            u.trim(),
            t.trim(),
            push_interval_var(interval),
        )),
        (None, None) => {
            println!("[remote] REMOTE_URL/PUSH_TOKEN unset — remote history push disabled");
            None
        }
        _ => {
            eprintln!(
                "[remote] REMOTE_URL and PUSH_TOKEN must both be set — remote history push disabled"
            );
            None
        }
    }
}

/// The REMOTE_PUSH_INTERVAL_S decision, injectable so tests never touch
/// process env: unset = the 30-minute default; parse failure = the
/// default with a warning; values under the 60 s poll floor are clamped
/// up with a warning (0 would push every poll and keep the remote
/// Postgres permanently awake).
fn push_interval_var(raw: Option<&str>) -> Duration {
    let default = Duration::from_secs(DEFAULT_PUSH_INTERVAL_S);
    let Some(raw) = raw else { return default };
    let raw = raw.trim();
    match raw.parse::<u64>() {
        Ok(0) => {
            eprintln!(
                "[remote] REMOTE_PUSH_INTERVAL_S=0 would push every poll — clamped to \
                 {MIN_PUSH_INTERVAL_S}s"
            );
            Duration::from_secs(MIN_PUSH_INTERVAL_S)
        }
        Ok(secs) if secs < MIN_PUSH_INTERVAL_S => {
            eprintln!(
                "[remote] REMOTE_PUSH_INTERVAL_S={secs} is under the {MIN_PUSH_INTERVAL_S}s poll \
                 floor — clamped to {MIN_PUSH_INTERVAL_S}s"
            );
            Duration::from_secs(MIN_PUSH_INTERVAL_S)
        }
        Ok(secs) => Duration::from_secs(secs),
        Err(_) => {
            eprintln!(
                "[remote] REMOTE_PUSH_INTERVAL_S={raw:?} is not an unsigned seconds integer — \
                 using the {DEFAULT_PUSH_INTERVAL_S}s default"
            );
            default
        }
    }
}

/// Every bucket of `st` holding any data — the fresh first-push row set
/// (and the resync walker's row set, via `prepare_full_day`).
fn full_day_rows(st: &DayState) -> Vec<BucketRow> {
    day_rows(st, |i| st.kwh[i] >= 0.0 || st.wh_start[i] >= 0.0)
}

/// The expanded rows selected by `keep` (one shared collection path).
fn day_rows(st: &DayState, keep: impl Fn(usize) -> bool) -> Vec<BucketRow> {
    (0..N_BUCKETS)
        .filter(|&i| keep(i))
        .filter_map(|i| bucket_row(st, i))
        .collect()
}

/// One expanded row; `None` when the slot holds no data at all (both
/// kwh and wh_start at the -1 sentinel — never sent as numbers).
fn bucket_row(st: &DayState, i: usize) -> Option<BucketRow> {
    let kwh = (st.kwh[i] >= 0.0).then_some(st.kwh[i]);
    let wh_start = (st.wh_start[i] >= 0.0).then_some(st.wh_start[i]);
    if kwh.is_none() && wh_start.is_none() {
        return None;
    }
    Some(BucketRow {
        date: st.date.clone(),
        bucket_idx: i as u8,
        kwh,
        wh_start,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    /// An in-process HTTP peer answering 200 to every request (runs until
    /// the test binary exits, like the integration fake's hung threads).
    /// The ONLY way these tests advance a pusher's snapshot is a real
    /// `push` — the spec keeps tests out of module internals (Testing
    /// Decisions, spec-remote-history.md).
    fn ok_remote() -> String {
        use std::io::{Read, Write};
        use std::net::TcpListener;
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind ephemeral port");
        let port = listener.local_addr().unwrap().port();
        std::thread::spawn(move || {
            for stream in listener.incoming() {
                let Ok(mut s) = stream else { continue };
                let mut buf = Vec::new();
                let mut chunk = [0u8; 1024];
                loop {
                    let n = match s.read(&mut chunk) {
                        Ok(0) | Err(_) => break,
                        Ok(n) => n,
                    };
                    buf.extend_from_slice(&chunk[..n]);
                    if buf.windows(4).any(|w| w == *b"\r\n\r\n") && parse_length(&buf) <= 0 {
                        break;
                    }
                }
                let _ = s
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            }
        });
        format!("http://127.0.0.1:{port}")
    }

    /// -1 = no Content-Length found (or no body pending); callers only
    /// need "is the request fully read". Headers arrive before body, so
    /// a header-only buffer with no length means the read loop is done.
    fn parse_length(buf: &[u8]) -> i64 {
        let head = String::from_utf8_lossy(buf);
        for line in head.lines() {
            let Some((k, v)) = line.split_once(':') else { continue };
            if k.trim().eq_ignore_ascii_case("content-length") {
                let target: i64 = v.trim().parse().unwrap_or(0);
                let Some(split) = buf.windows(4).position(|w| w == *b"\r\n\r\n") else {
                    return -1;
                };
                return target as i64 - (buf.len() - split - 4) as i64;
            }
        }
        -1
    }

    fn day(date: &str) -> DayState {
        let mut st = DayState::new(date);
        st.peak_w = 50_000;
        st.last_wh = 50_500;
        st.last_ts = 1060;
        st.wh_start[36] = 50_000.0; // bucket 36 opens, no energy yet
        st.kwh[36] = 0.0;
        st.wh_start[37] = 50_000.0; // bucket 37: live partial 0.5
        st.kwh[37] = 0.5;
        st
    }

    /// Config decision logic — covers unset/partial/set WITHOUT
    /// process-env mutation (the env wiring itself, `from_env`, is
    /// exercised by the disabled-posture test in the integration file).
    #[test]
    fn config_logic_covers_unset_partial_and_set() {
        let u = Some("http://example.invalid".to_string());
        let t = Some("t".to_string());
        assert!(from_vars(None, None, None).is_none());
        assert!(from_vars(None.clone(), t.clone(), None).is_none());
        assert!(from_vars(u.clone(), None, None).is_none());
        assert!(from_vars(u, t, None).is_some());
    }

    /// Interval parsing (pure, from_vars-style): unset → the 30-min
    /// default, integers pass through, garbage → the default with a
    /// warning, sub-minute values clamp up to the 60 s poll floor.
    #[test]
    fn push_interval_var_covers_default_parse_and_clamp() {
        let d = |s| Duration::from_secs(s);
        // unset = the documented default (30 minutes)
        assert_eq!(push_interval_var(None), d(DEFAULT_PUSH_INTERVAL_S));
        assert_eq!(push_interval_var(Some("")), d(DEFAULT_PUSH_INTERVAL_S));
        // parseable values pass through verbatim (including large ones)
        assert_eq!(push_interval_var(Some("900")), d(900));
        assert_eq!(push_interval_var(Some(" 3600 ")), d(3600));
        // sub-floor values clamp UP to the 60 s poll floor (0 would push
        // every poll and keep the remote Postgres permanently awake)
        assert_eq!(push_interval_var(Some("1")), d(MIN_PUSH_INTERVAL_S));
        assert_eq!(push_interval_var(Some("0")), d(MIN_PUSH_INTERVAL_S));
        assert_eq!(push_interval_var(Some("59")), d(MIN_PUSH_INTERVAL_S));
        assert_eq!(push_interval_var(Some("60")), d(60), "the floor itself passes through");
        // garbage = the default (never a hard failure: the pusher keeps
        // working with the documented posture)
        for junk in ["abc", "-60", "30.5", "1e3"] {
            assert_eq!(
                push_interval_var(Some(junk)),
                d(DEFAULT_PUSH_INTERVAL_S),
                "{junk}"
            );
        }
    }

    /// from_vars threads the interval through: an enabled pusher carries
    /// the parsed value (checked via the gate's due/not-due behavior).
    #[test]
    fn from_vars_builds_the_pusher_with_the_parsed_interval() {
        let u = Some("http://example.invalid".to_string());
        let t = Some("t".to_string());
        let mut pusher = from_vars(u.clone(), t.clone(), Some("900")).unwrap();
        let st = day("2026-11-30");
        let prep = pusher.prepare(&st);
        assert!(pusher.due(&prep), "no attempt yet → due");
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(899));
        assert!(!pusher.due(&prep), "899s < 900s interval → not due");
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(900));
        assert!(pusher.due(&prep), "interval elapsed → due");
    }

    #[test]
    fn first_push_selects_all_set_buckets() {
        let pusher = RemotePusher::new("http://example.invalid", "t");
        let st = day("2026-11-30");
        let prep = pusher.prepare(&st);
        let idxs: Vec<u8> = prep.batch.rows.iter().map(|r| r.bucket_idx).collect();
        assert_eq!(idxs, vec![36, 37]);
        assert_eq!(prep.batch.rows[1].kwh, Some(0.5));
        // day metadata verbatim (the day() helper's values; never faked)
        assert_eq!(prep.batch.days[0].last_wh, 50_500);
        assert_eq!(prep.batch.days[0].peak_w, 50_000);
        assert_eq!(prep.batch.days[0].last_ts, 1060);
    }

    #[test]
    fn steady_state_selects_only_changed_bucket() {
        let url = ok_remote();
        let mut pusher = RemotePusher::new(&url, "t");
        let st = day("2026-11-30");
        let prep = pusher.prepare(&st);
        assert!(pusher.push(&prep), "first cycle pushes through the seam");
        let mut st2 = st;
        st2.kwh[37] = 1.2; // the live partial mutated
        let prep = pusher.prepare(&st2);
        let idxs: Vec<u8> = prep.batch.rows.iter().map(|r| r.bucket_idx).collect();
        assert_eq!(idxs, vec![37]);
        assert!((prep.batch.rows[0].kwh.unwrap() - 1.2).abs() < 1e-7);
        assert_eq!(prep.batch.rows[0].wh_start, Some(50_000.0));
    }

    #[test]
    fn unchanged_day_prepares_zero_rows_metadata_only() {
        let url = ok_remote();
        let mut pusher = RemotePusher::new(&url, "t");
        let st = day("2026-11-30");
        let first = pusher.prepare(&st);
        assert!(pusher.push(&first));
        let prep = pusher.prepare(&st);
        assert!(prep.batch.rows.is_empty(), "duplicate upsert of metadata only");
        assert_eq!(prep.batch.days.len(), 1);
    }

    #[test]
    fn rollover_pushes_the_new_day_fresh() {
        let url = ok_remote();
        let mut pusher = RemotePusher::new(&url, "t");
        let st_old = day("2026-11-30");
        let prep = pusher.prepare(&st_old);
        assert!(pusher.push(&prep));
        let st_new = day("2026-12-01");
        let prep = pusher.prepare(&st_new);
        // all set buckets of the NEW day, keyed with the new date
        let idxs: Vec<u8> = prep.batch.rows.iter().map(|r| r.bucket_idx).collect();
        assert_eq!(idxs, vec![36, 37]);
        assert!(prep.batch.rows.iter().all(|r| r.date == "2026-12-01"));
        assert_eq!(prep.batch.days[0].date, "2026-12-01");
    }

    /* ---- push interval gating (Neon idle-sleep posture) ---- */

    /// No-op detection: after a successful push, the unchanged day
    /// prepares a batch flagged no-op (0 rows AND unchanged metadata);
    /// any changed bucket row or any day-metadata change unflags it; a
    /// fresh (rolled-over) date is never a no-op even with zero rows.
    #[test]
    fn no_op_detection_covers_rows_metadata_and_rollover() {
        let url = ok_remote();
        let mut pusher = RemotePusher::new(&url, "t");
        let st = day("2026-11-30");
        assert!(pusher.push(&pusher.prepare(&st)));

        // exactly the pushed state again → no-op
        assert!(pusher.prepare(&st).is_no_op());

        let peak_before = st.peak_w;

        // a changed bucket row → NOT a no-op (rows non-empty)
        let mut st2 = day("2026-11-30");
        st2.kwh[37] = 1.2;
        // mirror the pushed state's metadata so ONLY the row differs
        st2.peak_w = peak_before;
        st2.last_wh = st.last_wh;
        st2.last_ts = st.last_ts;
        let prep = pusher.prepare(&st2);
        assert!(!prep.is_no_op());
        assert_eq!(prep.batch().rows.len(), 1);

        // metadata change with zero changed rows (f32-quantized kWh was
        // unchanged but the peak rose) → NOT a no-op: metadata-only batch
        let mut st3 = day("2026-11-30");
        st3.peak_w = peak_before + 10;
        st3.last_wh = st.last_wh;
        st3.last_ts = st.last_ts;
        let prep = pusher.prepare(&st3);
        assert!(!prep.is_no_op(), "changed day metadata is not a no-op");
        assert!(prep.batch().rows.is_empty(), "…and rides as metadata-only");
        assert_eq!(prep.batch().days[0].peak_w, peak_before + 10);

        // rollover to a data-less new day: 0 rows but a NEW date → never
        // a no-op (the remote's history_day row must still be created)
        let rolled = DayState::new("2026-12-01");
        let prep = pusher.prepare(&rolled);
        assert!(prep.batch().rows.is_empty());
        assert!(!prep.is_no_op(), "fresh date is never a no-op");
        assert_eq!(prep.batch().days[0].date, "2026-12-01");
    }

    /// Gating: first attempt after startup is immediate; an attempt
    /// (success OR failure) suppresses subsequent attempts until the
    /// interval elapses; no-ops are never due and never consume the
    /// interval window.
    #[test]
    fn gate_covers_first_push_interval_and_noop_suppression() {
        let url = ok_remote();
        let mut pusher = RemotePusher::new_with_interval(&url, "t", Duration::from_secs(1800));
        let st = day("2026-11-30");
        let prep = pusher.prepare(&st);
        assert!(pusher.due(&prep), "first push after startup is immediate");
        assert!(pusher.push(&prep), "the due push lands");

        // the attempt was recorded: due → not due inside the window
        assert!(!pusher.due(&prep), "within the interval: not due");
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(1799));
        assert!(!pusher.due(&prep), "1 s short of the interval: not due");
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(1800));
        assert!(pusher.due(&prep), "interval elapsed: due again");

        // an unchanged day (a real no-op batch) is never due, and does
        // not count as an attempt nor reset the window: the next real
        // change stays deferred with the same remaining window
        pusher.last_attempt = Some(Instant::now());
        assert!(!pusher.due(&pusher.prepare(&st)), "no-op never due");
        let mut st2 = st;
        st2.kwh[37] = 2.0;
        let prep2 = pusher.prepare(&st2);
        assert!(
            !pusher.due(&prep2),
            "changed batch inside the window is deferred, not dropped"
        );

        // snapshot did not move: the next due batch carries the full diff
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(1801));
        assert!(pusher.due(&prep2));
        let idxs: Vec<u8> = prep2.batch().rows.iter().map(|r| r.bucket_idx).collect();
        assert_eq!(idxs, vec![37], "full diff preserved across the deferral");
    }

    /// Failed pushes advance the interval timer (push records the attempt
    /// before the first try), so a down remote is retried at the next
    /// interval, not on every poll cycle: a failed push against a dead
    /// peer still records the attempt, and (unlike the failed pusher) a
    /// successful pusher's snapshot advanced.
    #[test]
    fn failed_push_counts_as_the_attempt_and_reconciles_later() {
        let url = ok_remote();
        let mut pusher = RemotePusher::new_with_interval(&url, "t", Duration::from_secs(1800));
        let st = day("2026-11-30");
        assert!(pusher.push(&pusher.prepare(&st)), "the first push lands");

        // point at a dead port: the push fails, but records the attempt
        let mut dead =
            RemotePusher::new_with_interval("http://127.0.0.1:1", "t", Duration::from_secs(1800));
        let attempt_before = dead.last_attempt;
        assert!(!dead.push(&dead.prepare(&st)), "dead remote: push fails");
        assert_ne!(dead.last_attempt, attempt_before, "failure still records the attempt");

        // the succeeded pusher's snapshot advanced; the failed one's did
        // not — its next due batch is the FULL first-push diff
        assert!(pusher.snapshot.is_some());
        assert!(dead.snapshot.is_none());
    }

    #[test]
    fn ingest_json_shape_is_the_documented_contract() {
        // pins the payload shape ticket 02 implements; the full annotated
        // example lives in the PR description section
        let batch = IngestBatch {
            v: 1,
            rows: vec![
                BucketRow {
                    date: "2026-11-30".to_string(),
                    bucket_idx: 40,
                    kwh: Some(0.25),
                    wh_start: Some(51_230.0),
                },
                BucketRow {
                    date: "2026-11-30".to_string(),
                    bucket_idx: 41,
                    kwh: None,
                    wh_start: None,
                },
            ],
            days: vec![DayMeta {
                date: "2026-11-30".to_string(),
                peak_w: 3840,
                last_wh: 21_651,
                last_ts: 1_795_129_820,
            }],
        };
        let v = serde_json::to_value(&batch).unwrap();
        assert_eq!(
            v,
            serde_json::json!({
                "v": 1,
                "rows": [
                    { "date": "2026-11-30", "bucket_idx": 40, "kwh": 0.25, "wh_start": 51230.0 },
                    { "date": "2026-11-30", "bucket_idx": 41, "kwh": null,  "wh_start": null }
                ],
                "days": [
                    { "date": "2026-11-30", "peak_w": 3840, "last_wh": 21651, "last_ts": 1795129820 }
                ]
            })
        );
    }
}
