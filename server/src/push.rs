//! push.rs — the socket pusher: the board-facing half of the transport.
//!
//! The board connects to this TCP listener (it never polls); the server
//! writes one complete `ScreenState` JSON line per second to the current
//! client. When the board drops or reconnects, the next connection
//! simply replaces the current one (multiple consumers are out of scope
//! this version) — the following 1 s tick resumes the stream. No
//! auth/encryption: trusted LAN (spec "Out of Scope").
//!
//! The socket is bidirectional since spec-ota: each accepted connection
//! also gets a reader thread that feeds board→server lines (hello /
//! ota_ack / ota_status, parsed by `ota::parse_board_line`) into a
//! per-connection `OtaEngine`, whose `Send` events are written to the
//! same socket — interleaved with the unchanged 1 s screen-state
//! pushes. A connection that never transmits (a legacy pre-OTA board)
//! sees exactly zero OTA lines and the same 1 s stream as before.

use std::io::{BufRead, BufReader, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use crate::buckets::{self, DayState};
use crate::clock::local_parts;
use crate::contract::ScreenState;
use crate::ota::{identity_mismatch_log, BoardLine, CachedRelease, OtaEngine, OtaParams};

pub fn now_epoch() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("system clock is after the unix epoch")
        .as_secs() as i64
}

/// One accepted board connection: the stream is shared between the 1 s
/// pusher (screen-state writes) and the connection's reader thread
/// (OTA `Send` writes), so writes serialize on the stream mutex and the
/// two flows interleave on the wire in arrival order.
type SharedConn = Arc<Mutex<TcpStream>>;

/// OTA state for `serve_with_ota`: the pacing params plus the verified
/// release to offer. `None` (section disabled / no verified release
/// cached) still reads and parses board lines but never answers with
/// an OTA line — legacy tolerance.
pub struct OtaServeState {
    pub params: OtaParams,
    pub release: Option<CachedRelease>,
}

/// Serve forever without OTA: identical to the pre-OTA behavior.
pub fn serve(listener: TcpListener, state: Arc<Mutex<DayState>>) -> std::io::Result<()> {
    serve_with_ota(listener, state, None)
}

/// Serve with OTA enabled (spec-ota): the 1 s push loop is unchanged;
/// each accepted connection additionally gets a per-connection
/// `OtaEngine` driven by the board's lines.
pub fn serve_with_ota(
    listener: TcpListener,
    state: Arc<Mutex<DayState>>,
    ota: Option<OtaServeState>,
) -> std::io::Result<()> {
    listener.set_nonblocking(false)?;
    let current: Arc<Mutex<Option<SharedConn>>> = Arc::new(Mutex::new(None));
    // The last release a board reported `done` for, kept across
    // connections for the server's whole session: the expectation the
    // next hello must meet (identity_mismatch_log above).
    let done_fw: Arc<Mutex<Option<String>>> = Arc::new(Mutex::new(None));

    // pusher: drift-corrected 1 s tick
    {
        let state = state.clone();
        let current = current.clone();
        thread::spawn(move || {
            let mut next = Instant::now() + Duration::from_secs(1);
            loop {
                let now = Instant::now();
                if next > now {
                    thread::sleep(next - now);
                }
                next += Duration::from_secs(1);

                let epoch = now_epoch();
                let line = {
                    let mut st = state.lock().unwrap_or_else(|e| e.into_inner());
                    // local-midnight rollover on the push tick, so the board
                    // starts a fresh, empty day even before the first Envoy
                    // poll of the morning
                    let lp = local_parts(epoch);
                    buckets::rollover_if_new_date(&mut st, &lp.date);
                    ScreenState::from_day(&st, epoch).to_json_line()
                };
                // take the connection by Arc so the `current` lock is not
                // held across the (bounded) write — the accept loop can
                // replace the connection while a slow write is in flight
                let conn_now = {
                    let cur = current.lock().unwrap_or_else(|e| e.into_inner());
                    cur.clone()
                };
                if let Some(conn) = conn_now {
                    let ok = {
                        let mut stream = conn.lock().unwrap_or_else(|e| e.into_inner());
                        let ok = stream.write_all(line.as_bytes()).is_ok();
                        if !ok {
                            // also EOF the connection's reader thread (it
                            // holds another clone of this Arc)
                            let _ = stream.shutdown(std::net::Shutdown::Both);
                        }
                        ok
                    };
                    if !ok {
                        // board dropped; stop feeding it. Clear `current` only
                        // if it is still THIS connection (the accept loop may
                        // have replaced it in the meantime).
                        let mut cur = current.lock().unwrap_or_else(|e| e.into_inner());
                        if cur.as_ref().is_some_and(|c| Arc::ptr_eq(c, &conn)) {
                            *cur = None;
                        }
                    }
                }
            }
        });
    }

    loop {
        let (stream, peer) = listener.accept()?;
        // A half-open client (board stops reading while TCP stays open)
        // would otherwise fill the send buffer and block write_all forever
        // while holding the `current` lock — deadlocking this accept loop.
        // Bound the write so a stuck client errors out and is dropped.
        stream.set_write_timeout(Some(Duration::from_secs(2)))?;
        stream.set_nodelay(true)?; // 1 s cadence makes Nagle moot; keep latency tight
        println!("[push] board connected from {peer}");

        let conn: SharedConn = Arc::new(Mutex::new(stream));

        // OTA: one engine per connection — state must never leak across
        // connections (what survives a reconnect arrives in the next
        // hello's ota_resume, from the board's RAM).
        if let Some(ota_state) = &ota {
            // the reader half is a cloned handle, so reading (reader
            // thread) and writing (pusher + reader thread, via the
            // SharedConn mutex) never contend on the same fd lock.
            // Clone failure (e.g. fd exhaustion, EMFILE) must degrade,
            // never kill: `?` here would unwind the accept loop — and
            // with it the 1 s push stream — on one transient fd spike.
            // Drop only this connection; the board retries by
            // reconnecting, and OTA is simply absent for this accept.
            let read_half = match conn.lock().unwrap_or_else(|e| e.into_inner())
                .try_clone()
            {
                Ok(h) => h,
                Err(e) => {
                    eprintln!(
                        "[push] board {peer}: socket clone failed ({e}) — connection dropped"
                    );
                    continue;
                }
            };
            let params = ota_state.params.clone();
            let release = ota_state.release.clone();
            let done_fw = done_fw.clone();
            let conn = conn.clone();
            thread::spawn(move || {
                let mut engine = OtaEngine::new(params, release);
                engine.on_connect();
                board_reader(read_half, conn, &mut engine, &done_fw, &peer.to_string());
            });
        }

        // replace any previous connection (dropping the old SharedConn
        // would NOT close it — the reader thread holds a clone — so shut
        // the socket down explicitly, which also EOFs the old reader)
        let old = {
            let mut cur = current.lock().unwrap_or_else(|e| e.into_inner());
            cur.replace(conn)
        };
        if let Some(old) = old {
            let s = old.lock().unwrap_or_else(|e| e.into_inner());
            let _ = s.shutdown(std::net::Shutdown::Both);
        }
    }
}

/// The per-connection board→server line loop. Parse errors are logged
/// and ignored — never fatal: a malformed line must not break the 1 s
/// screen-state stream on the same socket (additive-contract
/// tolerance).
fn board_reader(
    read_half: TcpStream,
    conn: SharedConn,
    engine: &mut OtaEngine,
    done_fw: &Mutex<Option<String>>,
    peer: &str,
) {
    let mut reader = BufReader::new(read_half);
    let mut line = String::new();
    loop {
        line.clear();
        match reader.read_line(&mut line) {
            Ok(0) | Err(_) => return, // board closed / dropped: this thread winds down
            Ok(_) => {}
        }

        let parsed = match crate::ota::parse_board_line(&line) {
            Ok(p) => p,
            Err(e) => {
                println!("[ota] ignoring malformed board line from {peer}: {e}");
                continue;
            }
        };
        let events = match parsed {
            None => continue, // a valid v:1 line with no message we know: tolerated
            Some(BoardLine::Hello(h)) => {
                // the identity-mismatch early warning: a board that
                // reported `done` must come back on that exact build
                let mut expected = done_fw.lock().unwrap_or_else(|e| e.into_inner());
                if let Some(exp) = expected.as_deref() {
                    match identity_mismatch_log(exp, &h.fw) {
                        Some(log) => println!("{log}"),
                        None => *expected = None, // expectation met: clear it
                    }
                }
                engine.on_hello(&h, now_epoch())
            }
            Some(BoardLine::Ack { offset }) => engine.on_ack(offset),
            Some(BoardLine::Status { result, detail }) => {
                if result == crate::ota::StatusResult::Done {
                    // remember WHICH release the board says it finished,
                    // so the next hello can be checked against it
                    let release_fw = engine.release().map(|r| r.fw.clone());
                    *done_fw.lock().unwrap_or_else(|e| e.into_inner()) = release_fw;
                }
                engine.on_status(result, detail.as_deref(), now_epoch())
            }
        };

        for ev in events {
            match ev {
                crate::ota::OtaEvent::Send(s) => {
                    // writes share the stream mutex with the 1 s pusher:
                    // the two flows interleave in write order on the wire
                    let mut stream = conn.lock().unwrap_or_else(|e| e.into_inner());
                    if stream.write_all(s.as_bytes()).is_err() {
                        let _ = stream.shutdown(std::net::Shutdown::Both);
                        return; // the board is gone; stop driving it
                    }
                }
                crate::ota::OtaEvent::Log(s) => println!("{s}"),
            }
        }
    }
}

// The decision logic driven here (engine, parser, mismatch wording) is
// fully unit-tested in ota.rs; the socket-level behavior is covered by
// the integration suite (tests/push_integration.rs).
