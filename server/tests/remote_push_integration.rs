//! Integration test: a fake remote history store (a plain HTTP peer)
//! plays the Vercel ingest endpoint of specs/spec-remote-history.md and
//! asserts on the JSON the real pusher posts — the push_integration.rs
//! fake-socket pattern, with the peer playing the remote instead of the
//! board.
//!
//! Covers (ticket 03): steady-state changed-row push with correct auth,
//! duplicate push no-diff, 500/timeout bounded inline retry + defer to
//! the next cycle, the cycle-budget ceiling under a hung remote, and a
//! 1 s board feed unaffected by a slow remote.

use std::collections::HashMap;
use std::io::{BufRead, BufReader, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use solar_push_server::buckets::{apply_sample, DayState, Sample};
use solar_push_server::push::serve;
use solar_push_server::remote_push::RemotePusher;

const TOKEN: &str = "secret-push-token";
const DATE: &str = "2026-11-30";

/* ---- the fake remote: one HTTP peer, canned behavior per request ---- */

/// What the fake remote saw of one request.
struct FakeReq {
    method: String,
    path: String,
    auth: Option<String>,
    body: String,
}

#[derive(Clone, Copy, PartialEq)]
enum Behavior {
    Ok,
    Err500,
    /// Accept the connection, read the request, and NEVER respond —
    /// exercises the per-attempt timeouts of a hung remote.
    Hang,
}

struct FakeRemote {
    /// Base URL for a RemotePusher (no trailing slash).
    url: String,
    behavior: Arc<Mutex<Behavior>>,
    requests: Arc<Mutex<Vec<FakeReq>>>,
    /// Incremented when a connection is accepted (the hung peer's only
    /// observable request counter).
    accepts: Arc<AtomicUsize>,
}

impl FakeRemote {
    fn start() -> FakeRemote {
        Self::start_with(Behavior::Ok)
    }

    fn start_with(behavior: Behavior) -> FakeRemote {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind ephemeral port");
        let port = listener.local_addr().unwrap().port();
        let remote = FakeRemote {
            url: format!("http://127.0.0.1:{port}"),
            behavior: Arc::new(Mutex::new(behavior)),
            requests: Arc::new(Mutex::new(Vec::new())),
            accepts: Arc::new(AtomicUsize::new(0)),
        };
        let b = remote.behavior.clone();
        let reqs = remote.requests.clone();
        let accepts = remote.accepts.clone();
        // one thread per connection: a hung peer holds its socket open
        // without ever blocking the accept of the retry attempts
        std::thread::spawn(move || {
            for stream in listener.incoming() {
                let Ok(mut stream) = stream else { continue };
                accepts.fetch_add(1, Ordering::SeqCst);
                let b = b.clone();
                let reqs = reqs.clone();
                std::thread::spawn(move || {
                    match read_request(&mut stream) {
                        Some(req) => {
                            reqs.lock().unwrap().push(req);
                            let behavior = *b.lock().unwrap();
                            if behavior == Behavior::Hang {
                                // hold the socket open, never respond; the
                                // client's per-attempt timeout is the way
                                // out. The sleeping thread is daemon-like:
                                // the test binary exits before it ever wakes
                                std::thread::sleep(Duration::from_secs(20));
                                return;
                            }
                            let (code, reason) = if behavior == Behavior::Err500 {
                                (500, "Internal Server Error")
                            } else {
                                (200, "OK")
                            };
                            let _ = stream.write_all(
                                format!(
                                    "HTTP/1.1 {code} {reason}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                                )
                                .as_bytes(),
                            );
                        }
                        None => {}
                    }
                });
            }
        });
        remote
    }

    fn count(&self) -> usize {
        self.requests.lock().unwrap().len()
    }

    fn request(&self, i: usize) -> (String, Option<String>, serde_json::Value) {
        let reqs = self.requests.lock().unwrap();
        assert!(i < reqs.len(), "request {i} not seen yet");
        (
            format!("{} {}", reqs[i].method, reqs[i].path),
            reqs[i].auth.clone(),
            serde_json::from_str(&reqs[i].body).expect("pusher posts valid JSON"),
        )
    }
}

/// Read one HTTP request (headers + Content-Length body) off `stream`.
fn read_request(stream: &mut TcpStream) -> Option<FakeReq> {
    stream.set_read_timeout(Some(Duration::from_secs(30))).ok()?;
    let mut buf = Vec::new();
    let mut chunk = [0u8; 1024];
    // headers: read until the CRLFCRLF terminator appears anywhere in buf
    let split = loop {
        let n = stream.read(&mut chunk).ok()?;
        if n == 0 || buf.len() > 1 << 20 {
            return None;
        }
        buf.extend_from_slice(&chunk[..n]);
        if let Some(pos) = buf.windows(4).position(|w| w == b"\r\n\r\n") {
            break pos;
        }
    };
    let head = String::from_utf8_lossy(&buf[..split]).to_string();
    let mut lines = head.lines();
    let first = lines.next()?;
    let mut parts = first.split_whitespace();
    let method = parts.next()?.to_string();
    let path = parts.next()?.to_string();
    let mut auth = None;
    let mut content_length = 0usize;
    for line in lines {
        let Some((k, v)) = line.split_once(':') else { continue };
        let (k, v) = (k.trim(), v.trim());
        if k.eq_ignore_ascii_case("authorization") {
            auth = Some(v.to_string());
        }
        if k.eq_ignore_ascii_case("content-length") {
            content_length = v.parse().unwrap_or(0);
        }
    }
    let mut body_bytes = buf[split + 4..].to_vec();
    while body_bytes.len() < content_length {
        let n = stream.read(&mut chunk).ok()?;
        if n == 0 {
            break;
        }
        body_bytes.extend_from_slice(&chunk[..n]);
    }
    body_bytes.truncate(content_length);
    Some(FakeReq {
        method,
        path,
        auth,
        body: String::from_utf8_lossy(&body_bytes).to_string(),
    })
}

/* ---- the fake remote's table: applies upserts, ticket-02 style ---- */

/// The remote store, keyed on `(date, bucket_idx)` plus the day sidecar
/// — the same idempotency ticket 02 implements, so a duplicate push can
/// be observed as no-diff.
#[derive(Default)]
struct RemoteTable {
    rows: HashMap<(String, u8), (Option<f64>, Option<f64>)>,
    days: HashMap<String, (u32, i64, i64)>,
}

impl RemoteTable {
    /// Apply one ingest batch like `POST /ingest`'s transactional upsert.
    fn ingest(&mut self, v: &serde_json::Value) {
        for row in v["rows"].as_array().unwrap() {
            let key = (
                row["date"].as_str().unwrap().to_string(),
                row["bucket_idx"].as_u64().unwrap() as u8,
            );
            self.rows
                .insert(key, (row["kwh"].as_f64(), row["wh_start"].as_f64()));
        }
        for day in v["days"].as_array().unwrap() {
            self.days.insert(
                day["date"].as_str().unwrap().to_string(),
                (
                    day["peak_w"].as_u64().unwrap() as u32,
                    day["last_wh"].as_i64().unwrap(),
                    day["last_ts"].as_i64().unwrap(),
                ),
            );
        }
    }
}

/* ---- helpers ---- */

/// A day state with deterministic content on a fixed date (the pusher
/// consumes the date verbatim; it never re-derives one): buckets 36 and
/// 37 hold data, the sample fold is deterministic (fixed epochs).
fn day_with_data(wh: u32) -> DayState {
    let mut st = DayState::new(DATE);
    apply_sample(&mut st, &Sample { wh_today: wh, watts_now: wh, now: 1000 }, DATE, 36);
    apply_sample(&mut st, &Sample { wh_today: wh + 500, watts_now: wh, now: 1060 }, DATE, 37);
    st
}

/* ---- ticket 03 (a): steady state, changed rows only, right auth ---- */

#[test]
fn steady_state_pushes_only_changed_rows_with_bearer_token() {
    let remote = FakeRemote::start();
    let mut pusher = RemotePusher::new(&remote.url, TOKEN);

    let st = day_with_data(50_000);
    let prep = pusher.prepare(&st);
    pusher.push(&prep);
    assert!(remote.count() >= 1, "first cycle pushed");

    let (req_line, auth, v) = remote.request(0);
    assert_eq!(req_line, "POST /ingest");
    assert_eq!(auth.as_deref(), Some(&*format!("Bearer {TOKEN}")));

    assert_eq!(v["v"], 1);
    // first push of a day: every bucket with data, as expanded rows
    let rows = v["rows"].as_array().unwrap();
    assert_eq!(rows.len(), 2, "buckets 36 and 37 hold data");
    assert_eq!(rows[0]["date"], DATE);
    assert_eq!(rows[0]["bucket_idx"], 36);
    assert!((rows[0]["kwh"].as_f64().unwrap()).abs() < 1e-9);
    assert!((rows[0]["wh_start"].as_f64().unwrap() - 50_000.0).abs() < 1e-4);
    assert_eq!(rows[1]["bucket_idx"], 37);
    assert!((rows[1]["kwh"].as_f64().unwrap() - 0.5).abs() < 1e-6);
    // day-level metadata rides along
    assert_eq!(
        v["days"][0],
        serde_json::json!({
            "date": DATE, "peak_w": 50_000, "last_wh": 50_500, "last_ts": 1060
        })
    );

    // steady state: one cycle later, only the mutating bucket is sent
    let mut st2 = st;
    apply_sample(&mut st2, &Sample { wh_today: 51_200, watts_now: 300, now: 1120 }, DATE, 37);
    let n_before = remote.count();
    let prep = pusher.prepare(&st2);
    pusher.push(&prep);
    let (_, _, v) = remote.request(n_before);
    let rows = v["rows"].as_array().unwrap();
    assert_eq!(rows.len(), 1, "only the changed bucket, got {rows:?}");
    assert_eq!(rows[0]["bucket_idx"], 37);
    assert!((rows[0]["kwh"].as_f64().unwrap() - 1.2).abs() < 1e-6);
    assert_eq!(v["days"][0]["last_wh"], 51_200);
}

/* ---- ticket 03 (b): duplicate push is a no-diff upsert ---- */

#[test]
fn duplicate_push_changes_nothing_on_the_remote() {
    let remote = FakeRemote::start();
    let mut pusher = RemotePusher::new(&remote.url, TOKEN);
    let mut table = RemoteTable::default();

    let st = day_with_data(50_000);
    let before = pusher.prepare(&st);
    let again = pusher.prepare(&st);

    // two cycles push (the spec allows a duplicate; it must be harmless)
    pusher.push(&before);
    pusher.push(&again);
    let bodies = remote.requests.lock().unwrap();
    assert_eq!(bodies.len(), 2, "both cycles posted");
    table.ingest(&serde_json::from_str(&bodies[0].body).unwrap());
    table.ingest(&serde_json::from_str(&bodies[1].body).unwrap());
    drop(bodies);

    // applying both pushes leaves exactly one row per touched bucket and
    // one day-meta entry, with identical values (no diff, no duplicates)
    assert_eq!(table.rows.len(), 2);
    assert_eq!(table.rows[&(DATE.to_string(), 36)], (Some(0.0), Some(50_000.0)));
    assert_eq!(table.rows[&(DATE.to_string(), 37)], (Some(0.5), Some(50_000.0)));
    assert_eq!(table.days.len(), 1);
    assert_eq!(table.days[DATE], (50_000, 50_500, 1060));
}

/* ---- ticket 03 (c): 500 → bounded inline retry, next cycle recovers ---- */

#[test]
fn remote_500_retries_bounded_then_recovers_next_cycle() {
    let remote = FakeRemote::start_with(Behavior::Err500);
    let mut pusher = RemotePusher::new(&remote.url, TOKEN);

    let st = day_with_data(50_000);
    let prep = pusher.prepare(&st);
    let t0 = Instant::now();
    let ok = pusher.push(&prep);
    let elapsed = t0.elapsed();
    assert!(!ok, "all attempts failed (remote keeps 500-ing)");
    assert_eq!(
        remote.count(),
        3,
        "exactly 3 bounded attempts, no runaway retry"
    );
    assert!(
        elapsed < Duration::from_secs(15),
        "giving up for the cycle is fast, took {elapsed:?}"
    );
    // the failed cycle must not advance the snapshot: the next cycle
    // pushes the same still-changed rows
    let (req0, _, _) = remote.request(0);
    assert_eq!(req0, "POST /ingest");

    // the same preparation succeeds on a later cycle once the remote heals
    *remote.behavior.lock().unwrap() = Behavior::Ok;
    let t0 = Instant::now();
    assert!(pusher.push(&prep), "next cycle (healed remote) pushes");
    assert_eq!(remote.count(), 4, "exactly one fresh attempt on the next cycle");
    assert!(t0.elapsed() < Duration::from_secs(2));
}

/* ---- ticket 03 (d): cycle-budget ceiling under a hung remote ---- */

#[test]
fn hung_remote_is_capped_at_the_retry_ceiling() {
    let remote = FakeRemote::start_with(Behavior::Hang);
    let mut pusher = RemotePusher::new(&remote.url, TOKEN);

    let st = day_with_data(50_000);
    let prep = pusher.prepare(&st);
    let t0 = Instant::now();
    let ok = pusher.push(&prep);
    let elapsed = t0.elapsed();

    assert!(!ok);
    // 3 attempts × ~2 s per-attempt timeout (+ small backoff) — far under
    // the 60 s cycle, and the loop simply moves on
    assert!(
        elapsed >= Duration::from_secs(4),
        "attempt timeouts actually waited (elapsed {elapsed:?})"
    );
    assert!(
        elapsed < Duration::from_secs(12),
        "hung remote bounded well under the 60 s cycle, took {elapsed:?}"
    );
    assert_eq!(
        remote.accepts.load(Ordering::SeqCst),
        3,
        "exactly 3 bounded attempts against the hung peer"
    );
}

/* ---- ticket 03 (e): the 1 s board feed ignores a slow remote ---- */

#[test]
fn board_feed_keeps_1s_cadence_while_the_remote_push_is_slow() {
    // a remote that accepts but never answers in time: every attempt
    // burns its full ~2 s timeout, so the whole pusher call blocks ~7 s
    let remote = FakeRemote::start_with(Behavior::Hang);
    let mut pusher = RemotePusher::new(&remote.url, TOKEN);
    let st = day_with_data(50_000);
    let prep = pusher.prepare(&st);

    // the REAL board feed, running in parallel (as main.rs does)
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let board_port = listener.local_addr().unwrap().port();
    let today =
        solar_push_server::clock::local_parts(solar_push_server::push::now_epoch()).date;
    let state = Arc::new(Mutex::new(DayState::new(&today)));
    std::thread::spawn(move || serve(listener, state).unwrap());

    // the push runs on its own thread (the poll thread), like main.rs —
    // it must never hold anything the board feed needs
    let push_done = std::thread::spawn(move || {
        pusher.push(&prep);
    });

    let board = TcpStream::connect(("127.0.0.1", board_port)).unwrap();
    board.set_read_timeout(Some(Duration::from_secs(10))).unwrap();
    let mut reader = BufReader::new(board);
    let mut buf = String::new();
    reader.read_line(&mut buf).unwrap();
    assert!(buf.contains("\"v\":1"));

    // while the pusher is stuck on a hung remote, the feed stays ~1 s
    for _ in 0..3 {
        let t = Instant::now();
        buf.clear();
        reader.read_line(&mut buf).unwrap();
        let dt = t.elapsed();
        assert!(
            dt <= Duration::from_millis(2500),
            "board feed stalled {dt:?} while the remote push was in flight"
        );
    }
    push_done.join().unwrap();
}

/* ---- the config-disabled posture ---- */

// The unset/posture logic (unset, partial, both-set) is pinned by the
// env-free `config_logic_covers_unset_partial_and_set` unit test in
// remote_push.rs. This one exercises the real env wiring (`from_env`) —
// removal only, never set_var, so it cannot poison sibling tests that
// might someday read the same vars.
#[test]
fn unset_config_disables_the_pusher() {
    std::env::remove_var("REMOTE_URL");
    std::env::remove_var("PUSH_TOKEN");
    assert!(RemotePusher::from_env().is_none());
}
