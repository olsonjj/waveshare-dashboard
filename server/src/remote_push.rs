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
//!
//! Midnight closeout — the one place the gate could otherwise LOSE data:
//! when a push is deferred (or fails) close to midnight, the 1 s board
//! thread rolls the shared `DayState` to the new date, and a plain
//! `prepare` of the rolled-over state would only ever offer the NEW day —
//! the previous date's final saved rows/metadata would stay remote-less
//! until a manual resync (Greptile P1 on the interval commit). So the
//! poller's cycle entry, `push_cycle`, arms a closeout whenever the last
//! successful push predates the live day, rebuilds the old day from its
//! FINAL SAVED SQLite row (never the already-rolled-over live state),
//! re-diffs it against the snapshot, and COMBINES it with the current
//! cycle's batch into ONE ingest request (the contract's `rows`/`days`
//! arrays already span dates), obeying the same interval gate with no
//! bypass and no extra retry storm. Not-due closeouts stay pending and
//! are rebuilt from SQLite each cycle; failed ones leave the snapshot
//! (and the closeout) untouched, so the next due attempt carries the
//! full old-day tail plus any current data. Boundary honestly stated:
//! this covers the ordinary in-process rollover (one pending old day).
//! A multi-day outage/restart spanning several midnights relies on the
//! documented manual-resync posture — same as before this module gained
//! the gate — with no NEW silent gap: at restart the snapshot is empty,
//! so startup pushes the current day fresh exactly as it always has.
//!
//! The 60 s Envoy poll, the SQLite saves, and the 1 s board feed are
//! untouched by this gating; only the remote HTTP pushes are.
//! This is NOT the board push contract (`"v": 1` line protocol in
//! push.rs); it merely versions this HTTP payload shape.

use std::error::Error as _;
use std::time::{Duration, Instant};

use serde::Serialize;

use crate::buckets::{DayState, N_BUCKETS};
use crate::{elogln, logln};

pub const INGEST_PATH: &str = "/ingest";

/// Bounded inline retry: 3 attempts with a per-attempt (connect+total)
/// timeout of ~2 s, then give up for the cycle — a hung remote costs at
/// most ~6-7 s, and the next poll cycle retries (once the push interval
/// allows a new attempt — see `RemotePusher::due`).
const PUSH_ATTEMPTS: u32 = 3;
const ATTEMPT_TIMEOUT: Duration = Duration::from_secs(2);
const RETRY_BACKOFF: Duration = Duration::from_millis(250);

/// reqwest's top-level Display is often just "error sending request for url";
/// append the source chain so a failure says whether it was DNS, connect,
/// TLS, or the 2 s timeout that fired.
fn describe_send_error(e: &reqwest::Error) -> String {
    let mut out = e.to_string();
    let mut source = e.source();
    while let Some(cause) = source {
        out.push_str(&format!("\n  caused by: {cause}"));
        source = cause.source();
    }
    let kind = if e.is_timeout() {
        "timeout"
    } else if e.is_connect() {
        "connect"
    } else {
        "request"
    };
    out.push_str(&format!("\n  kind: {kind}"));
    out
}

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
/// `Clone`: a combined closeout batch merges the live day's meta in.
#[derive(Debug, PartialEq, Clone, Serialize)]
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
    /// Set on a combined closeout batch: a successful push settles the
    /// pending closeout (its date is consumed with the snapshot move).
    clears_closeout: bool,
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

    /// Which day this batch's snapshot move lands on (the pushed state's
    /// date) — the poller uses it to detect a midnight split.
    fn pushed_date(&self) -> &str {
        &self.pushed.date
    }

    /// Fold a closeout (previous date) into the cycle's current-day
    /// batch: ONE ingest request — the contract's `rows`/`days` arrays
    /// already span dates, the upsert keys on `(date, bucket_idx)`/date.
    /// Closeout rows ride first; the snapshot on success becomes the
    /// CURRENT day (the closeout settles and its date is consumed).
    fn combined(closeout: Prepared, cur: Prepared) -> Prepared {
        let cur_day = cur.batch.days[0].clone();
        let mut rows = closeout.batch.rows;
        rows.extend(cur.batch.rows);
        let mut days = closeout.batch.days;
        // The closeout is armed from the snapshot, the current day from
        // the live state — different dates by construction; if a future
        // change ever collides, the live day's (newer) metadata wins.
        if days.last().map(|d| d.date.as_str()) == Some(cur_day.date.as_str()) {
            *days.last_mut().expect("non-empty") = cur_day;
        } else {
            days.push(cur_day);
        }
        Prepared {
            batch: IngestBatch { v: 1, rows, days },
            pushed: cur.pushed,
            no_op: false,
            clears_closeout: true,
        }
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
    /// Pending midnight closeout: the date of the last SUCCESSFULLY
    /// pushed day while the live state has already rolled past it (see
    /// the module doc). Rebuilt from SQLite every cycle until settled.
    closeout_date: Option<String>,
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
            closeout_date: None,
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
            clears_closeout: false,
        }
    }

    /// The poller's per-cycle remote step — the single call site in
    /// main.rs. `prep` is this cycle's current-day batch (already
    /// snapshotted under the state lock; `None` when the SQLite save
    /// failed or the poll failed). `load_old` rebuilds a pending
    /// closeout day's FINAL SAVED state from SQLite (never the
    /// already-rolled-over live state). Returns whether the push landed:
    /// true only when a due attempt's POST succeeded — 3 failed attempts
    /// (or a deferred/not-attempted cycle) return false.
    ///
    ///
    /// Order of decisions:
    ///   1. arm: the last successful push predates the live day → a
    ///      midnight rollover split the pending tail across two dates
    ///      (Greptile P1: without this the gate would permanently drop
    ///      the old day's final rows);
    ///   2. no closeout → the ordinary interval-gated path;
    ///   3. a closeout whose rebuilt state matches the snapshot is a
    ///      no-op — dropped WITHOUT consuming an attempt, the current
    ///      day gates normally;
    ///   4. a closeout not yet due stays pending (rebuilt next cycle —
    ///      `load_old` is not even consulted) and sends nothing;
    ///   5. a due closeout is COMBINED with the current-day batch into
    ///      ONE ingest (see `combined`); a current-save failure does not
    ///      block the already-saved old-day tail (it pushes alone);
    ///   6. failure leaves the snapshot AND the closeout untouched, so
    ///      the next due attempt re-diffs the full tail + current data.
    ///
    /// Boundary (honest, documented): a multi-day outage crossing several
    /// midnights closes out only the last-pushed day; anything older
    /// relies on the documented manual-resync posture — unchanged from
    /// before the gate existed, and no NEW gap is introduced (at restart
    /// the snapshot is empty, so startup pushes the current day fresh).
    pub fn push_cycle(
        &mut self,
        prep: Option<Prepared>,
        load_old: impl FnOnce(&str) -> Option<DayState>,
    ) -> bool {
        // 1) arm a closeout while the fresh current-day batch is in hand
        if let Some(cur) = &prep {
            if self.closeout_date.is_none() {
                if let Some(p) = &self.snapshot {
                    if p.date != cur.pushed_date() {
                        logln!(
                            "[remote] midnight closeout armed for {} (live day is already {})",
                            p.date, cur.pushed_date()
                        );
                        self.closeout_date = Some(p.date.clone());
                    }
                }
            }
        }
        // 2) the ordinary path
        let Some(date) = self.closeout_date.clone() else {
            return self.gate_and_push(prep);
        };
        // missing/corrupt old row: refuse to block the current day forever
        let Some(old) = load_old(&date) else {
            elogln!(
                "[remote] closeout {date}: saved SQLite row missing or corrupt — dropping the \
                 closeout so the current day is never blocked; a manual resync can backfill it"
            );
            self.closeout_date = None;
            return self.gate_and_push(prep);
        };
        // 3) the snapshot still sits on `date`, so prepare() is a pure
        // diff of the old day's FINAL saved state against the last push
        let closeout = self.prepare(&old);
        if closeout.is_no_op() {
            logln!(
                "[remote] closeout {date}: final saved state matches the last push — dropped \
                 without consuming an attempt; the current day continues normally"
            );
            self.closeout_date = None;
            return self.gate_and_push(prep);
        }
        // 4) THE SAME gate — no closeout bypass, no retry storm. Not due →
        // the closeout stays pending and is rebuilt from SQLite next cycle.
        if !self.due(&closeout) {
            return false;
        }
        // 5) one ingest request for both dates (2 when prep is None: the
        // already-saved old-day tail still goes out on a save failure)
        let combined = match prep {
            Some(cur) => Prepared::combined(closeout, cur),
            None => closeout,
        };
        // 6) push: on success the snapshot advances past the tail and the
        // closeout settles (`clears_closeout`); on failure neither moves,
        // so the next due attempt rebuilds the full old-day diff
        self.push(&combined)
    }

    /// The plain no-closeout path: interval-gated push of the cycle.
    fn gate_and_push(&mut self, prep: Option<Prepared>) -> bool {
        match prep {
            Some(p) if self.due(&p) => self.push(&p),
            _ => false,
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
                    logln!(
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
                elogln!("[remote] batch serialization failed: {e}");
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
                    if prep.clears_closeout {
                        self.closeout_date = None;
                    }
                    let dates: Vec<&str> = prep.batch.days.iter().map(|d| d.date.as_str()).collect();
                    logln!(
                        "[remote] pushed {} row(s) for {} ({attempt} attempt(s), {:?})",
                        prep.batch.rows.len(),
                        dates.join("+"),
                        started.elapsed()
                    );
                    return true;
                }
                Ok(resp) => err = format!("HTTP {}", resp.status()),
                Err(e) => err = describe_send_error(&e),
            }
            elogln!("[remote] push attempt {attempt}/{PUSH_ATTEMPTS} failed: {err}");
        }
        elogln!(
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
            logln!("[remote] REMOTE_URL/PUSH_TOKEN unset — remote history push disabled");
            None
        }
        _ => {
            elogln!(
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
            elogln!(
                "[remote] REMOTE_PUSH_INTERVAL_S=0 would push every poll — clamped to \
                 {MIN_PUSH_INTERVAL_S}s"
            );
            Duration::from_secs(MIN_PUSH_INTERVAL_S)
        }
        Ok(secs) if secs < MIN_PUSH_INTERVAL_S => {
            elogln!(
                "[remote] REMOTE_PUSH_INTERVAL_S={secs} is under the {MIN_PUSH_INTERVAL_S}s poll \
                 floor — clamped to {MIN_PUSH_INTERVAL_S}s"
            );
            Duration::from_secs(MIN_PUSH_INTERVAL_S)
        }
        Ok(secs) => Duration::from_secs(secs),
        Err(_) => {
            elogln!(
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

    #[test]
    fn send_error_keeps_the_cause_chain() {
        // A dropped localhost listener gives a deterministic connect error
        // without touching the external network.
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        drop(listener);
        let client = reqwest::blocking::Client::builder()
            .timeout(Duration::from_secs(2))
            .build()
            .unwrap();
        let e = client
            .get(format!("http://{addr}/"))
            .send()
            .expect_err("nothing is listening on the dropped port");
        let msg = describe_send_error(&e);
        assert!(msg.contains("error sending request"), "{msg}");
        assert!(msg.contains("\n  caused by:"), "{msg}");
        assert!(msg.contains("\n  kind: connect"), "{msg}");
    }

    /// An in-process HTTP peer (runs until the test binary exits, like
    /// the integration fake's hung threads). Answers status[i] to
    /// request i (the last status repeats), captures every request body,
    /// and hands the bodies back through a shared `Arc<Mutex<Vec<String>>>`
    /// for byte-level payload assertions. The ONLY way push tests advance
    /// a snapshot is a real `push` — the spec keeps tests out of module
    /// internals (Testing Decisions, spec-remote-history.md).
    fn peer(statuses: &[u16]) -> (String, std::sync::Arc<std::sync::Mutex<Vec<String>>>) {
        use std::io::{Read, Write};
        use std::net::TcpListener;
        use std::sync::atomic::{AtomicUsize, Ordering};
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind ephemeral port");
        let port = listener.local_addr().unwrap().port();
        let bodies: std::sync::Arc<std::sync::Mutex<Vec<String>>> = Default::default();
        let canned = bodies.clone();
        let seen = AtomicUsize::new(0);
        let plan: Vec<u16> = statuses.to_vec();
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
                let i = seen.fetch_add(1, Ordering::SeqCst);
                let status = plan.get(i).copied().or_else(|| plan.last().copied()).unwrap_or(500);
                // capture the posted body (headers + 4-byte CRLFCRLF split)
                // before responding, so push() can't race the append.
                let split = buf
                    .windows(4)
                    .position(|w| w == *b"\r\n\r\n")
                    .unwrap_or(buf.len());
                canned.lock().unwrap().push(
                    String::from_utf8_lossy(&buf[split + 4..]).to_string(),
                );
                if status == 200 {
                    let _ = s.write_all(
                        b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                    );
                } else {
                    let _ = s.write_all(
                        format!(
                            "HTTP/1.1 {status} Test\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                        )
                        .as_bytes(),
                    );
                }
            }
        });
        (format!("http://127.0.0.1:{port}"), bodies)
    }

    /// Always-200 peer (the historical helper; wrapper over `peer`).
    fn ok_remote() -> String {
        peer(&[200]).0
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

    /* ---- midnight closeout (review P1) ---- */

    /// The old day's tail, rebuilder for the closeout's `load_old` seam:
    /// what SQLite would hold as the FINAL saved state at that date.
    fn tail_state(date: &str, kwh37: f32) -> DayState {
        let mut st = day(date);
        st.kwh[37] = kwh37;
        st
    }

    fn body_of(bodies: &[String], i: usize) -> serde_json::Value {
        serde_json::from_str(&bodies[i]).expect("pusher posts valid JSON")
    }

    /// THE bug (Greptile P1): a deferred tail close to midnight, then a
    /// rollover — the gate must not drop the previous date's final saved
    /// rows/metadata. The first DUE attempt after the rollover carries
    /// BOTH dates in ONE ingest, and the snapshot advances only on
    /// success. Pre-fix behavior (prepare-the-rolled-over-day only) would
    /// send only the new date here.
    #[test]
    fn rollover_closeout_defers_then_combines_both_dates_when_due() {
        let (url, bodies) = peer(&[200]);
        let mut pusher = RemotePusher::new_with_interval(&url, "t", Duration::from_secs(1800));
        // 23:00 — a push lands; the snapshot sits on the old date
        let st1 = day("2026-11-30");
        assert!(pusher.push(&pusher.prepare(&st1)));
        // 23:40 — the live partial mutates, but the interval defers the push
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(100));
        // midnight — the 1 s board thread rolls the shared state over;
        // the next poll prepares ONLY the new day (the old one is gone
        // from the live state), so the closeout must come from SQLite
        let new_day = day("2026-12-01");
        let prep = pusher.prepare(&new_day);

        // cycle 1 after rollover: NOT due → nothing is sent, and the
        // closeout survives for the next cycle (rebuilt from SQLite then)
        assert!(!pusher.push_cycle(Some(prep), |_| Some(tail_state("2026-11-30", 1.2))));
        assert_eq!(bodies.lock().unwrap().len(), 1, "deferred: no request");

        // the interval elapses: the due attempt combines BOTH dates in
        // ONE ingest — the old day's final tail plus the new day
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(1801));
        assert!(
            pusher.push_cycle(Some(pusher.prepare(&new_day)), |_| {
                Some(tail_state("2026-11-30", 1.2))
            })
        );
        let vbodies = bodies.lock().unwrap();
        assert_eq!(vbodies.len(), 2, "one combined ingest, no per-date storm");
        let v = body_of(&vbodies, 1);
        // rows keyed by BOTH dates: the old day's changed tail (bucket 37)
        // diffed against the snapshot, plus the new day's full fresh set
        let rows = v["rows"].as_array().unwrap();
        let (old, new): (Vec<_>, Vec<_>) = rows
            .iter()
            .partition(|r| r["date"] == "2026-11-30");
        assert_eq!(old.len(), 1, "only the changed old tail row");
        assert_eq!(old[0]["bucket_idx"], 37);
        assert!((old[0]["kwh"].as_f64().unwrap() - 1.2).abs() < 1e-6);
        let mut new_idx: Vec<u8> = new.iter().map(|r| r["bucket_idx"].as_u64().unwrap() as u8).collect();
        new_idx.sort_unstable();
        assert_eq!(new_idx, vec![36, 37], "the new day is still sent");
        assert!(new.iter().all(|r| r["date"] == "2026-12-01"));
        // day metadata for BOTH dates
        let days = v["days"].as_array().unwrap();
        let mut ds: Vec<&str> = days.iter().map(|d| d["date"].as_str().unwrap()).collect();
        ds.sort_unstable();
        assert_eq!(ds, vec!["2026-11-30", "2026-12-01"]);
        drop(vbodies);
        // the closeout settled AND the snapshot moved to the new day:
        // an unchanged repeat of the new day is a plain quiet no-op
        assert!(pusher.prepare(&new_day).is_no_op());
    }

    /// A failed closeout push consumes the attempt (no per-poll retry
    /// storm) but leaves the snapshot AND the pending closeout untouched —
    /// the next due attempt re-diffs and retries the FULL old-day tail.
    #[test]
    fn failed_closeout_reconciles_at_the_next_due_attempt() {
        // first push succeeds; the closeout attempt's 3 retries fail; recover
        let (url, bodies) = peer(&[200, 500, 500, 500, 200]);
        let mut pusher = RemotePusher::new_with_interval(&url, "t", Duration::from_secs(1800));
        let st1 = day("2026-11-30");
        assert!(pusher.push(&pusher.prepare(&st1)));
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(1801));
        let new_day = day("2026-12-01");
        let prep = pusher.prepare(&new_day);

        assert!(!pusher.push_cycle(Some(prep), |_| Some(tail_state("2026-11-30", 1.2))), "all 3 attempts fail");
        assert_eq!(bodies.lock().unwrap().len(), 4, "3 bounded attempts, closeout UNSETTLED");
        assert!(pusher.snapshot.is_some(), "snapshot unchanged from the last success");
        assert_eq!(pusher.snapshot.as_ref().unwrap().date, "2026-11-30");

        // the failed attempt consumed the interval: the next cycle defers
        assert!(!pusher.push_cycle(Some(pusher.prepare(&new_day)), |_| Some(tail_state("2026-11-30", 1.2))));
        assert_eq!(bodies.lock().unwrap().len(), 4, "no per-poll retry storm");

        // the next due attempt reconciles the full tail + the new day
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(1801));
        assert!(
            pusher.push_cycle(Some(pusher.prepare(&new_day)), |_| {
                Some(tail_state("2026-11-30", 1.2))
            })
        );
        let v = body_of(&bodies.lock().unwrap(), 4);
        let rows = v["rows"].as_array().unwrap();
        assert!(rows.iter().any(|r| r["date"] == "2026-11-30" && r["bucket_idx"] == 37));
        assert!(rows.iter().all(|r| r["date"] == "2026-12-01" || (r["date"] == "2026-11-30" && r["bucket_idx"] == 37)));
        assert!(pusher.prepare(&new_day).is_no_op(), "settled on success");
    }

    /// An unchanged old tail (the snapshot already holds the old day's
    /// final state) is a no-op closeout: dropped WITHOUT consuming an
    /// attempt and without blocking the new day, which gates normally.
    #[test]
    fn unchanged_old_tail_is_a_no_op_closeout() {
        let (url, bodies) = peer(&[200]);
        let mut pusher = RemotePusher::new_with_interval(&url, "t", Duration::from_secs(1800));
        // the last successful push IS the old day's final state
        let st1 = day("2026-11-30");
        assert!(pusher.push(&pusher.prepare(&st1)));
        let new_day = day("2026-12-01");
        let prep = pusher.prepare(&new_day);

        // cycle 1: closeout armed then found identical → dropped; the
        // new-day batch is still inside its interval → deferred, no request
        assert!(!pusher.push_cycle(Some(prep), |_| Some(day("2026-11-30"))));
        assert_eq!(bodies.lock().unwrap().len(), 1, "no-request no-op closeout");

        // cycle 2, due: the new day pushes ALONE (no stale old-day rows)
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(1801));
        assert!(pusher.push_cycle(Some(pusher.prepare(&new_day)), |_| Some(day("2026-11-30"))));
        let v = body_of(&bodies.lock().unwrap(), 1);
        assert!(v["rows"].as_array().unwrap().iter().all(|r| r["date"] == "2026-12-01"));
        assert_eq!(v["days"][0]["date"], "2026-12-01");
    }

    /// A current-day SQLite save failure must not block the already-saved
    /// old-day closeout: an earlier cycle armed the closeout (save ok,
    /// gate deferred), then a `prep: None` cycle pushes the tail alone
    /// when due; the snapshot advances only on success, and the next due
    /// cycle lets the new day push normally.
    #[test]
    fn save_failure_does_not_block_the_saved_closeout() {
        let (url, bodies) = peer(&[200, 200]);
        let mut pusher = RemotePusher::new_with_interval(&url, "t", Duration::from_secs(1800));
        let st1 = day("2026-11-30");
        assert!(pusher.push(&pusher.prepare(&st1)));
        let new_day = day("2026-12-01");

        // earlier cycle: save succeeded, closeout armed, gate defers
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(1));
        assert!(!pusher.push_cycle(Some(pusher.prepare(&new_day)), |_| {
            Some(tail_state("2026-11-30", 1.2))
        }));
        assert_eq!(bodies.lock().unwrap().len(), 1, "deferred: no request");

        // THIS cycle's save fails (prep = None) but the interval is due:
        // the already-saved tail still goes out, alone
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(1801));
        assert!(pusher.push_cycle(None, |_| Some(tail_state("2026-11-30", 1.2))));
        let v = body_of(&bodies.lock().unwrap(), 1);
        assert!(v["rows"].as_array().unwrap().iter().all(|r| r["date"] == "2026-11-30"));
        assert_eq!(v["days"][0]["date"], "2026-11-30");
        assert_eq!(
            pusher.snapshot.as_ref().unwrap().date,
            "2026-11-30",
            "snapshot back on the settled old day"
        );

        // next cycle (NOT due): the re-armed closeout finds the tail
        // already pushed = no-op → dropped, nothing sent, no attempt
        pusher.last_attempt = Some(Instant::now());
        assert!(!pusher.push_cycle(Some(pusher.prepare(&new_day)), |_| {
            Some(tail_state("2026-11-30", 1.2))
        }));
        assert_eq!(bodies.lock().unwrap().len(), 2);
        // and when due, the new day pushes normally (closeout is gone)
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(1801));
        assert!(pusher.push_cycle(Some(pusher.prepare(&new_day)), |_| {
            Some(tail_state("2026-11-30", 1.2))
        }));
        let v = body_of(&bodies.lock().unwrap(), 2);
        assert!(v["rows"].as_array().unwrap().iter().all(|r| r["date"] == "2026-12-01"));
    }

    /// A missing/corrupt old row drops the closeout with a clear log and
    /// never blocks the current day: the due push carries the new day alone.
    #[test]
    fn missing_saved_row_drops_the_closeout_without_blocking_the_current_day() {
        let (url, bodies) = peer(&[200]);
        let mut pusher = RemotePusher::new_with_interval(&url, "t", Duration::from_secs(1800));
        let st1 = day("2026-11-30");
        assert!(pusher.push(&pusher.prepare(&st1)));
        pusher.last_attempt = Some(Instant::now() - Duration::from_secs(1801));
        let new_day = day("2026-12-01");
        let mut saw_date = None;
        assert!(pusher.push_cycle(Some(pusher.prepare(&new_day)), |d| {
            saw_date = Some(d.to_string());
            None // the row is missing/corrupt
        }));
        assert_eq!(saw_date.as_deref(), Some("2026-11-30"), "the closeout asks for the OLD date");
        let v = body_of(&bodies.lock().unwrap(), 1);
        assert!(v["rows"].as_array().unwrap().iter().all(|r| r["date"] == "2026-12-01"));
        // the closeout is gone: the next unchanged cycle is a plain no-op
        assert!(pusher.prepare(&new_day).is_no_op());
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
