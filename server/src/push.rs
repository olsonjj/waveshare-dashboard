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
//! Ticket 05 adds ONE pause to that interleave: between the server's
//! `complete` and the board's `done`/`rejected`, the 1 s screen pushes
//! stop (the board's install pass blocks its single data task for
//! ~40-60 s; pushing into its full TCP window would trip the 2 s write
//! timeout and kill the connection mid-install on EVERY update — and
//! the screen lines are useless behind the board's update view anyway).
//! Purely server-side push-loop behavior: no protocol/wire change.

use std::io::{BufReader, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use crate::buckets::{self, DayState};
use crate::clock::local_parts;
use crate::contract::ScreenState;
use crate::ota::{
    identity_mismatch_log, BoardLine, CachedRelease, OtaEngine, OtaParams, SharedBackoff,
};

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

/// The install-phase push pause (ticket 05): `Some((armed_at,
/// conn_id))` while the board that received `complete` is in its commit
/// pass. The pusher skips screen writes while armed (and enforces the
/// bounded timeout itself, so a silent board can never mute the stream
/// forever); the arming connection's reader disarms it on
/// done/rejected or on its own exit, and the accept loop clears it for
/// every fresh connection. `conn_id` tokenizes the pause so a stale
/// reader thread (an already-replaced connection winding down) can
/// never clear a pause a NEW connection armed.
type PushPause = Arc<Mutex<Option<(Instant, u64)>>>;

/// How long the pusher stays muted after `complete` without a
/// done/rejected: a safe multiple of the worst-case install pass
/// (~950 sector erases ≈ 40-60 s on this hardware) — 5× headroom covers
/// a slow image plus retries, while staying bounded so a board that
/// died mid-install gets its stream (and its write-failure cleanup)
/// back within minutes.
const OTA_PUSH_PAUSE_TIMEOUT: Duration = Duration::from_secs(5 * 60);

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
    // Reject backoff, shared across connections for the server's whole
    // session (spec story 13): a rollback reboot or socket blip
    // reconnects, and the release the board just rejected must STAY on
    // the backoff list — a per-connection map resets it and re-arms the
    // exact offer/flash/reject loop the backoff exists to prevent
    // (2026-11-29 drill incident). Same lifecycle pattern as done_fw.
    let backoff: SharedBackoff = Arc::new(Mutex::new(std::collections::HashMap::new()));
    // The install-phase push pause (see PushPause above): armed by the
    // connection that sent `complete`, disarmed by its final status.
    let push_pause: PushPause = Arc::new(Mutex::new(None));

    // pusher: drift-corrected 1 s tick
    {
        let state = state.clone();
        let current = current.clone();
        let push_pause = push_pause.clone();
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

                // install pause (ticket 05): checked AFTER the rollover +
                // state snapshot above so the server's own state stays
                // correct even when an install straddles local midnight —
                // only the socket WRITE is skipped. Expire a stale pause
                // loudly instead of muting the stream forever.
                let paused = {
                    let mut p = push_pause.lock().unwrap_or_else(|e| e.into_inner());
                    match *p {
                        Some((armed_at, _)) if armed_at.elapsed() < OTA_PUSH_PAUSE_TIMEOUT => true,
                        Some((armed_at, _)) => {
                            println!(
                                "[ota] install pause expired after {:?} without done/rejected — resuming screen pushes",
                                armed_at.elapsed()
                            );
                            *p = None;
                            false
                        }
                        None => false,
                    }
                };
                if paused {
                    continue;
                }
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

    let mut next_conn_id: u64 = 0;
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
        next_conn_id += 1;
        let conn_id = next_conn_id;
        // a fresh connection is by definition not mid-install: whatever
        // pause a previous connection armed (that board rebooted, or
        // dropped and reconnected) must not mute the new stream
        *push_pause.lock().unwrap_or_else(|e| e.into_inner()) = None;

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
            let backoff = backoff.clone();
            let push_pause = push_pause.clone();
            let conn = conn.clone();
            thread::spawn(move || {
                let mut engine = OtaEngine::with_backoff(params, release, backoff);
                engine.on_connect();
                board_reader(read_half, conn, &mut engine, &done_fw, &peer.to_string(), &push_pause, conn_id);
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

/// Disarm the push pause iff this connection armed it (the token guard:
/// a stale reader thread winding down after a replacement connection
/// was accepted must never clear a pause the NEW connection armed).
fn disarm_pause_if_ours(push_pause: &PushPause, conn_id: u64) {
    let mut p = push_pause.lock().unwrap_or_else(|e| e.into_inner());
    if matches!(*p, Some((_, id)) if id == conn_id) {
        *p = None;
    }
}

/// Server-side guard for the board→server wire: board lines are tiny
/// (identity + ack + status, ≤ ~120 bytes — the wire contract's other
/// half caps chunk lines at OTA_CHUNK_BINARY_MAX). A peer emitting
/// bytes without a newline must not grow the buffer unboundedly: read
/// up to the cap, keep consuming to the newline so the stream stays in
/// sync, discard the overflow (parse then fails → logged + ignored,
/// like any malformed line). Trusted LAN, so the cap is generous.
const OTA_BOARD_LINE_MAX: usize = 512;

fn read_capped_line(
    reader: &mut BufReader<TcpStream>,
    line: &mut String,
    cap: usize,
) -> std::io::Result<usize> {
    line.clear();
    let mut total = 0usize;
    let mut byte = [0u8; 1];
    loop {
        let got = reader.read(&mut byte)?;
        if got == 0 {
            return Ok(if total == 0 { 0 } else { total });
        }
        total += 1;
        if byte[0] == b'\n' {
            return Ok(total);
        }
        if line.len() < cap {
            // the wire is ASCII text (board's sender clamps too)
            line.push(byte[0] as char);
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
    push_pause: &PushPause,
    conn_id: u64,
) {
    let mut reader = BufReader::new(read_half);
    let mut line = String::new();
    loop {
        match read_capped_line(&mut reader, &mut line, OTA_BOARD_LINE_MAX) {
            Ok(0) | Err(_) => {
                // board closed / dropped: this thread winds down. If
                // this connection armed the push pause (board died
                // mid-install), disarm it now — the accept loop and the
                // pause timeout would both recover eventually, but the
                // stream should resume as soon as the board is gone.
                disarm_pause_if_ours(push_pause, conn_id);
                return;
            }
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

        // Install-phase push pause (ticket 05), part 1 — ARM before the
        // events are written: the engine's awaiting_final_status() is
        // already true for the batch that carries `complete`, and
        // arming after the write loop leaves a (µs-wide but real) window
        // for the 1 Hz pusher to slip a screen line into the install —
        // the integration suite asserts hard silence there, so the
        // arming must be race-free by construction, not by timing.
        if engine.awaiting_final_status() {
            let mut p = push_pause.lock().unwrap_or_else(|e| e.into_inner());
            if p.is_none() {
                println!(
                    "[ota] install phase: pausing 1 s screen pushes until done/rejected (bounded at {OTA_PUSH_PAUSE_TIMEOUT:?})"
                );
                *p = Some((Instant::now(), conn_id));
            }
        }

        for ev in events {
            match ev {
                crate::ota::OtaEvent::Send(s) => {
                    // writes share the stream mutex with the 1 s pusher:
                    // the two flows interleave in write order on the wire
                    let mut stream = conn.lock().unwrap_or_else(|e| e.into_inner());
                    if stream.write_all(s.as_bytes()).is_err() {
                        let _ = stream.shutdown(std::net::Shutdown::Both);
                        disarm_pause_if_ours(push_pause, conn_id);
                        return; // the board is gone; stop driving it
                    }
                }
                crate::ota::OtaEvent::Log(s) => println!("{s}"),
            }
        }

        // Install-phase push pause, part 2 — DISARM once the engine is
        // no longer awaiting a final status (done/rejected arrived, or
        // the transfer ended any other way): the token guard inside
        // makes this a no-op unless this connection armed the pause.
        if !engine.awaiting_final_status() {
            disarm_pause_if_ours(push_pause, conn_id);
        }
    }
}

// The decision logic driven here (engine, parser, mismatch wording) is
// fully unit-tested in ota.rs; the socket-level behavior is covered by
// the integration suite (tests/push_integration.rs).
