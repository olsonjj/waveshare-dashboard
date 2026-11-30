//! tests/common — the fake-remote seam harness shared by the
//! remote-pusher (ticket 03) and resync (ticket 04) integration tests:
//! a plain HTTP peer playing the Vercel ingest endpoint
//! (specs/spec-remote-history.md) that asserts on the JSON the real
//! pusher/resync posts, plus the ticket-02-style idempotent upsert
//! table so duplicate pushes can be observed as no-diff.

use std::collections::HashMap;
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

pub const TOKEN: &str = "secret-push-token";
pub const DATE: &str = "2026-11-30";

/* ---- the fake remote: one HTTP peer, canned behavior per request ---- */

/// What the fake remote saw of one request.
pub struct FakeReq {
    pub method: String,
    pub path: String,
    pub auth: Option<String>,
    pub body: String,
}

#[derive(Clone, Copy, PartialEq)]
pub enum Behavior {
    Ok,
    Err500,
    /// Accept the connection, read the request, and NEVER respond —
    /// exercises the per-attempt timeouts of a hung remote.
    Hang,
}

pub struct FakeRemote {
    /// Base URL for a RemotePusher (no trailing slash).
    pub url: String,
    pub behavior: Arc<Mutex<Behavior>>,
    pub requests: Arc<Mutex<Vec<FakeReq>>>,
    /// Incremented when a connection is accepted (the hung peer's only
    /// observable request counter).
    pub accepts: Arc<AtomicUsize>,
}

impl FakeRemote {
    pub fn start() -> FakeRemote {
        Self::start_with(Behavior::Ok)
    }

    pub fn start_with(behavior: Behavior) -> FakeRemote {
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

    pub fn count(&self) -> usize {
        self.requests.lock().unwrap().len()
    }

    /// The raw request body the client posted (for byte-level shape
    /// comparisons, e.g. the resync/pusher same-shape guarantee). Only
    /// the resync test binary uses it.
    #[allow(dead_code)]
    pub fn body(&self, i: usize) -> String {
        self.requests.lock().unwrap()[i].body.clone()
    }

    pub fn request(&self, i: usize) -> (String, Option<String>, serde_json::Value) {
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
pub struct RemoteTable {
    rows: HashMap<(String, u8), (Option<f64>, Option<f64>)>,
    days: HashMap<String, (u32, i64, i64)>,
}

impl RemoteTable {
    /// Apply one ingest batch like `POST /ingest`'s transactional upsert.
    pub fn ingest(&mut self, v: &serde_json::Value) {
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

    pub fn rows(&self) -> &HashMap<(String, u8), (Option<f64>, Option<f64>)> {
        &self.rows
    }

    pub fn days(&self) -> &HashMap<String, (u32, i64, i64)> {
        &self.days
    }
}

/* ---- helpers ---- */

/// A day state with deterministic content on a fixed date (the pusher
/// consumes the date verbatim; it never re-derives one): buckets 36 and
/// 37 hold data, the sample fold is deterministic (fixed epochs).
pub fn day_with_data(wh: u32) -> solar_push_server::buckets::DayState {
    use solar_push_server::buckets::{apply_sample, DayState, Sample};
    let mut st = DayState::new(DATE);
    apply_sample(&mut st, &Sample { wh_today: wh, watts_now: wh, now: 1000 }, DATE, 36);
    apply_sample(&mut st, &Sample { wh_today: wh + 500, watts_now: wh, now: 1060 }, DATE, 37);
    st
}
