//! push.rs — the socket pusher: the board-facing half of the transport.
//!
//! Writes one complete `ScreenState` JSON line per second to the current
//! client; a reconnecting board replaces it (single consumer). Trusted
//! LAN, no auth. Each connection also gets a reader thread feeding
//! board→server lines (parsed by `ota::parse_board_line`) into a
//! per-connection `OtaEngine`, whose `Send` events are written to the
//! same socket — interleave paused only during the install phase
//! (see `PushPause`). No protocol/wire change here.

use std::io::{BufReader, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use crate::buckets::{self, DayState};
use crate::clock::local_parts;
use crate::contract::ScreenState;
use crate::{elogln, logln};
use crate::ota::{
    identity_mismatch_log, BoardLine, CachedRelease, OtaEngine, OtaParams, SharedBackoff,
};

pub fn now_epoch() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("system clock is after the unix epoch")
        .as_secs() as i64
}

/// The stream shared between the 1 s pusher and the reader thread;
/// all writers serialize on this mutex in arrival order.
type SharedConn = Arc<Mutex<TcpStream>>;

/// The install-phase push pause (ticket 05): armed by the connection
/// that sent `complete`, disarmed by its final status, its reader's
/// exit, or the accept loop for every fresh connection. `conn_id`
/// tokenizes it so a stale reader thread can never clear a pause a new
/// connection armed.
type PushPause = Arc<Mutex<Option<(Instant, u64)>>>;

/// How long the pusher stays muted after `complete` without a
/// done/rejected: 5x the worst-case install pass (~40-60 s), bounded so
/// a board that died mid-install recovers within minutes.
const OTA_PUSH_PAUSE_TIMEOUT: Duration = Duration::from_secs(5 * 60);

/// OTA state for `serve_with_ota`. `None` still reads and parses board
/// lines but never answers with an OTA line — legacy tolerance.
pub struct OtaServeState {
    pub params: OtaParams,
    pub release: Option<CachedRelease>,
}

pub fn serve(listener: TcpListener, state: Arc<Mutex<DayState>>) -> std::io::Result<()> {
    serve_with_ota(listener, state, None)
}

/// Serve with OTA enabled: each accepted connection additionally gets a
/// per-connection `OtaEngine` driven by the board's lines.
pub fn serve_with_ota(
    listener: TcpListener,
    state: Arc<Mutex<DayState>>,
    ota: Option<OtaServeState>,
) -> std::io::Result<()> {
    listener.set_nonblocking(false)?;
    let current: Arc<Mutex<Option<SharedConn>>> = Arc::new(Mutex::new(None));
    // last release a board reported `done` for, session-scoped: the
    // expectation each next hello's hello fw is checked against
    let done_fw: Arc<Mutex<Option<String>>> = Arc::new(Mutex::new(None));
    // reject backoff, session-scoped like done_fw: a rollback reboot
    // must never re-arm an offer/flash/reject loop (2026-11-29 drill)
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
                    // fresh day at local midnight, before the first poll
                    let lp = local_parts(epoch);
                    buckets::rollover_if_new_date(&mut st, &lp.date);
                    ScreenState::from_day(&st, epoch).to_json_line()
                };

                // pause check after the snapshot so state stays correct
                // even when an install straddles midnight; expire a stale
                // pause loudly instead of muting the stream forever
                let paused = {
                    let mut p = push_pause.lock().unwrap_or_else(|e| e.into_inner());
                    match *p {
                        Some((armed_at, _)) if armed_at.elapsed() < OTA_PUSH_PAUSE_TIMEOUT => true,
                        Some((armed_at, _)) => {
                            logln!(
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
                // by Arc: don't hold the `current` lock across the write
                let conn_now = {
                    let cur = current.lock().unwrap_or_else(|e| e.into_inner());
                    cur.clone()
                };
                if let Some(conn) = conn_now {
                    let ok = {
                        let mut stream = conn.lock().unwrap_or_else(|e| e.into_inner());
                        let ok = stream.write_all(line.as_bytes()).is_ok();
                        if !ok {
                            // also EOFs the connection's reader thread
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
        // a half-open client would otherwise block write_all forever
        stream.set_write_timeout(Some(Duration::from_secs(2)))?;
        stream.set_nodelay(true)?; // 1 s cadence makes Nagle moot; keep latency tight
        logln!("[push] board connected from {peer}");

        let conn: SharedConn = Arc::new(Mutex::new(stream));
        next_conn_id += 1;
        let conn_id = next_conn_id;
        // a fresh connection must never inherit a muted stream
        *push_pause.lock().unwrap_or_else(|e| e.into_inner()) = None;

        // OTA: one engine per connection — state must never leak across
        // connections (what survives a reconnect arrives in the next
        // hello's ota_resume, from the board's RAM).
        if let Some(ota_state) = &ota {
            // clone failure (fd exhaustion) must degrade, never kill the
            // accept loop: drop only this connection
            let read_half = match conn.lock().unwrap_or_else(|e| e.into_inner())
                .try_clone()
            {
                Ok(h) => h,
                Err(e) => {
                    elogln!(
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

        // replaced connection must be shut down explicitly (dropping the
        // Arc won't close it — the reader holds a clone)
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

/// Disarm the pause iff this connection armed it (token guard: a stale
/// reader thread must never clear a new connection's pause).
fn disarm_pause_if_ours(push_pause: &PushPause, conn_id: u64) {
    let mut p = push_pause.lock().unwrap_or_else(|e| e.into_inner());
    if matches!(*p, Some((_, id)) if id == conn_id) {
        *p = None;
    }
}

/// Board lines are tiny (≤ ~120 bytes); a peer emitting bytes without a
/// newline must not grow the buffer unboundedly. Overflow is discarded
/// to the next newline so the stream stays in sync.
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
            line.push(byte[0] as char); // ASCII wire text
        }
    }
}

/// The per-connection board→server line loop. Parse errors are logged
/// and ignored, never fatal to the 1 s stream.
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
                // board gone: disarm our own pause promptly
                disarm_pause_if_ours(push_pause, conn_id);
                return;
            }
            Ok(_) => {}
        }

        let parsed = match crate::ota::parse_board_line(&line) {
            Ok(p) => p,
            Err(e) => {
                logln!("[ota] ignoring malformed board line from {peer}: {e}");
                continue;
            }
        };
        let events = match parsed {
            None => continue,
            Some(BoardLine::Hello(h)) => {
                let mut expected = done_fw.lock().unwrap_or_else(|e| e.into_inner());
                if let Some(exp) = expected.as_deref() {
                    match identity_mismatch_log(exp, &h.fw) {
                        Some(log) => logln!("{log}"),
                        None => *expected = None, // expectation met: clear it
                    }
                }
                engine.on_hello(&h, now_epoch())
            }
            Some(BoardLine::Ack { offset }) => engine.on_ack(offset),
            Some(BoardLine::Status { result, detail }) => {
                if result == crate::ota::StatusResult::Done {
                    let release_fw = engine.release().map(|r| r.fw.clone());
                    *done_fw.lock().unwrap_or_else(|e| e.into_inner()) = release_fw;
                }
                engine.on_status(result, detail.as_deref(), now_epoch())
            }
        };

        // ARM before the events are written: arming after the write loop
        // leaves a window for the 1 Hz pusher to slip a screen line into
        // the install — pause arming must be race-free by construction.
        if engine.awaiting_final_status() {
            let mut p = push_pause.lock().unwrap_or_else(|e| e.into_inner());
            if p.is_none() {
                logln!(
                    "[ota] install phase: pausing 1 s screen pushes until done/rejected (bounded at {OTA_PUSH_PAUSE_TIMEOUT:?})"
                );
                *p = Some((Instant::now(), conn_id));
            }
        }

        for ev in events {
            match ev {
                crate::ota::OtaEvent::Send(s) => {
                    let mut stream = conn.lock().unwrap_or_else(|e| e.into_inner());
                    if stream.write_all(s.as_bytes()).is_err() {
                        let _ = stream.shutdown(std::net::Shutdown::Both);
                        disarm_pause_if_ours(push_pause, conn_id);
                        return; // the board is gone; stop driving it
                    }
                }
                crate::ota::OtaEvent::Log(s) => logln!("{s}"),
            }
        }

        // DISARM once no final status is awaited (no-op unless we armed it)
        if !engine.awaiting_final_status() {
            disarm_pause_if_ours(push_pause, conn_id);
        }
    }
}

// The decision logic driven here (engine, parser, mismatch wording) is
// fully unit-tested in ota.rs; the socket-level behavior is covered by
// the integration suite (tests/push_integration.rs).
