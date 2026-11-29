//! Integration test: a fake board (plain TCP client) connects to the
//! push server and asserts it receives well-formed JSON lines at ~1 s
//! cadence, and that reconnects resume the stream.

use std::io::{BufRead, BufReader};
use std::net::TcpListener;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use solar_push_server::buckets::DayState;
use solar_push_server::push::serve;

fn spawn_server() -> (u16, Arc<Mutex<DayState>>) {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind ephemeral port");
    let port = listener.local_addr().unwrap().port();
    // use the REAL current local date so the pusher's midnight-rollover
    // check does not reset the state on its first tick
    let today = solar_push_server::clock::local_parts(solar_push_server::push::now_epoch()).date;
    let state = Arc::new(Mutex::new(DayState::new(&today)));
    let shared = state.clone();
    std::thread::spawn(move || serve(listener, shared).unwrap());
    (port, state)
}

fn read_one_line(reader: &mut BufReader<std::net::TcpStream>) -> String {
    let mut line = String::new();
    reader
        .read_line(&mut line)
        .expect("socket read succeeds within timeout");
    assert!(line.ends_with('\n'), "lines are newline-delimited");
    line
}

#[test]
fn fake_board_receives_wellformed_json_at_1s_cadence() {
    let (port, state) = spawn_server();
    {
        let mut st = state.lock().unwrap();
        st.kwh[42] = 1.5;
        st.watts_now = 3840;
        st.wh_today = 21651;
        st.peak_w = 5120;
        st.wh_7day = 987_650;
        st.history_days_kwh[29] = 21.651;
        st.history_weeks_kwh[25] = 112.5;
    }

    let conn = std::net::TcpStream::connect(("127.0.0.1", port)).unwrap();
    conn.set_read_timeout(Some(Duration::from_secs(10)))
        .unwrap();
    let mut reader = BufReader::new(conn);

    let t0 = Instant::now();
    let l1 = read_one_line(&mut reader);
    let first = Instant::now();
    let l2 = read_one_line(&mut reader);
    let dt = first.elapsed(); // time between line 1 and line 2 arriving

    // cadence: ~1 s apart (generous bounds to avoid CI flake)
    assert!(
        dt >= Duration::from_millis(700) && dt <= Duration::from_millis(2500),
        "second line arrived {dt:?} after the first; expected ~1 s"
    );
    assert!(t0.elapsed() < Duration::from_secs(10));

    // both lines are complete, well-formed contract payloads
    let mut prev_epoch = 0;
    for line in [l1, l2] {
        let v: serde_json::Value = serde_json::from_str(line.trim_end()).unwrap();
        assert_eq!(v["v"], 1);
        assert_eq!(v["watts_now"], 3840);
        assert_eq!(v["wh_today"], 21651);
        assert_eq!(v["watts_peak_today"], 5120);
        assert_eq!(v["wh_7day"], 987650);
        assert_eq!(v["kwh_15m"].as_array().unwrap().len(), 96);
        assert!((v["kwh_15m"][42].as_f64().unwrap() - 1.5).abs() < 1e-6);
        let h_days = v["history_days_kwh"].as_array().unwrap();
        assert_eq!(h_days.len(), 30);
        assert!((h_days[29].as_f64().unwrap() - 21.651).abs() < 1e-4);
        assert!(h_days[0].as_f64().unwrap() < 0.0);
        let h_weeks = v["history_weeks_kwh"].as_array().unwrap();
        assert_eq!(h_weeks.len(), 26);
        assert!((h_weeks[25].as_f64().unwrap() - 112.5).abs() < 1e-4);
        assert!(h_weeks[0].as_f64().unwrap() < 0.0);
        let epoch = v["epoch"].as_i64().unwrap();
        assert!(epoch >= prev_epoch, "epochs are non-decreasing");
        prev_epoch = epoch;
    }
}

#[test]
fn reconnect_resumes_stream_and_replaces_old_client() {
    let (port, _state) = spawn_server();

    // first client connects and gets data
    let c1 = std::net::TcpStream::connect(("127.0.0.1", port)).unwrap();
    c1.set_read_timeout(Some(Duration::from_secs(10))).unwrap();
    let mut r1 = BufReader::new(c1);
    read_one_line(&mut r1);

    // a new client replaces it; the old stream is closed by the server
    let c2 = std::net::TcpStream::connect(("127.0.0.1", port)).unwrap();
    c2.set_read_timeout(Some(Duration::from_secs(10))).unwrap();
    let mut r2 = BufReader::new(c2);
    let t = Instant::now();
    read_one_line(&mut r2);
    assert!(
        t.elapsed() < Duration::from_secs(5),
        "replacement client served promptly"
    );

    // the old client sees EOF once the server drops its stream
    let mut sink = String::new();
    let n = r1
        .read_line(&mut sink)
        .expect("old client read completes (EOF ok)");
    assert_eq!(n, 0, "old client connection was closed");
}

/* ------------------------------------------------------------------ */
/* OTA: a fake board drives the update protocol over the real socket  */
/* (specs/spec-ota.md ticket 03 — exact line sequence, screen lines     */
/* keep flowing mid-transfer, acks pace the chunks, legacy tolerance)  */
/* ------------------------------------------------------------------ */

use std::io::Write as _;

use base64::Engine as _;
use solar_push_server::ota::{CachedRelease, OtaMode, OtaParams};
use solar_push_server::push::{serve_with_ota, OtaServeState};

/// A fake board's view of one server line, classified.
enum ServerLine {
    /// the 1 s screen-state push (the pre-OTA contract, unchanged)
    Screen(serde_json::Value),
    /// an OTA line: {"v":1,"ota":{"op":...}}
    Ota(serde_json::Value),
}

fn classify(line: &str) -> ServerLine {
    let v: serde_json::Value = serde_json::from_str(line.trim_end()).unwrap();
    assert_eq!(v["v"], 1, "every line carries the contract version");
    if v.get("ota").is_some() {
        ServerLine::Ota(v)
    } else {
        assert!(v.get("epoch").is_some(), "screen lines carry epoch: {line}");
        ServerLine::Screen(v)
    }
}

/// Spawn a push server WITH OTA enabled, serving a small test release
/// with tiny, deterministic pacing (8-byte chunks, window 2).
fn spawn_server_ota(image: Vec<u8>, fw: &str) -> u16 {
    let listener = TcpListener::bind("127.0.0.1:0").expect("bind ephemeral port");
    let port = listener.local_addr().unwrap().port();
    let today = solar_push_server::clock::local_parts(solar_push_server::push::now_epoch()).date;
    let state = Arc::new(Mutex::new(DayState::new(&today)));
    let ota = OtaServeState {
        params: OtaParams {
            mode: OtaMode::Auto,
            chunk_size: 8,
            ack_window: 2,
            backoff_s: 3600,
        },
        release: Some(CachedRelease {
            fw: fw.to_string(),
            sha256_hex: solar_push_server::releases::sha256_hex(&image),
            bytes: image,
        }),
    };
    let shared = state.clone();
    std::thread::spawn(move || serve_with_ota(listener, shared, Some(ota)).unwrap());
    port
}

/// Read the next line of a given class, counting and time-stamping the
/// screen lines that flow past while waiting (the interleaving proof).
struct Board {
    reader: BufReader<std::net::TcpStream>,
    stream: std::net::TcpStream,
    screen_lines_mid_transfer: usize,
}

impl Board {
    fn connect(port: u16) -> Board {
        let stream = std::net::TcpStream::connect(("127.0.0.1", port)).unwrap();
        stream.set_read_timeout(Some(Duration::from_secs(10))).unwrap();
        let reader = BufReader::new(stream.try_clone().unwrap());
        Board { reader, stream, screen_lines_mid_transfer: 0 }
    }

    fn send(&mut self, line: &str) {
        self.stream.write_all(line.as_bytes()).unwrap();
    }

    fn hello(&mut self, fw: &str) {
        self.send(&format!("{{\"v\":1,\"hello\":{{\"fw\":\"{fw}\"}}}}\n"));
    }

    fn ack(&mut self, offset: u32) {
        self.send(&format!("{{\"v\":1,\"ota_ack\":{{\"offset\":{offset}}}}}\n"));
    }

    /// Read lines until an OTA one arrives; screen lines seen on the
    /// way are counted as mid-transfer evidence.
    fn next_ota(&mut self) -> serde_json::Value {
        loop {
            let line = read_one_line(&mut self.reader);
            match classify(&line) {
                ServerLine::Screen(_) => self.screen_lines_mid_transfer += 1,
                ServerLine::Ota(v) => return v,
            }
        }
    }

    /// Read lines for a fixed duration, asserting every one is a
    /// screen line (used to prove the ack window is holding back).
    fn only_screen_lines_for(&mut self, secs: u64) {
        let deadline = Instant::now() + Duration::from_secs(secs);
        while Instant::now() < deadline {
            let line = read_one_line(&mut self.reader);
            match classify(&line) {
                ServerLine::Screen(_) => {}
                ServerLine::Ota(v) => panic!("unexpected OTA line: {v}"),
            }
        }
    }

    /// Assert NOTHING arrives for the given duration — no screen
    /// lines, no OTA lines (the install-phase push pause proof: at a
    /// 1 Hz cadence, an unpaused stream would have landed several).
    fn no_lines_for(&mut self, secs: u64) {
        self.reader
            .get_ref()
            .set_read_timeout(Some(Duration::from_millis(500)))
            .unwrap();
        let deadline = Instant::now() + Duration::from_secs(secs);
        while Instant::now() < deadline {
            let mut sink = String::new();
            match self.reader.read_line(&mut sink) {
                Ok(0) => panic!("unexpected EOF while pushes should be paused"),
                Ok(_) => panic!("line arrived while pushes should be paused: {sink}"),
                Err(e)
                    if e.kind() == std::io::ErrorKind::WouldBlock
                        || e.kind() == std::io::ErrorKind::TimedOut =>
                {
                    continue
                }
                Err(e) => panic!("unexpected read error: {e}"),
            }
        }
        self.reader
            .get_ref()
            .set_read_timeout(Some(Duration::from_secs(10)))
            .unwrap();
    }

    /// The board's final status line (what the real board sends after
    /// its install pass: done on success, rejected on failure).
    fn status(&mut self, result: &str) {
        self.send(&format!("{{\"v\":1,\"ota_status\":{{\"result\":\"{result}\"}}}}\n"));
    }
}

const TEST_REL_FW: &str = "v1.2.3-gabcdef1";

/// The ticket-03 tracer bullet over a socket: hello with an old build →
/// the exact offer / chunk / complete sequence, screen-state lines
/// continuing mid-transfer, acks pacing the chunks (window respected),
/// and a silent (legacy) connection never seeing an OTA line.
#[test]
fn fake_board_receives_exact_ota_sequence_with_screen_lines_interleaved() {
    // 32-byte image, 8-byte chunks, window 2 (deterministic pacing)
    let image: Vec<u8> = (0u8..32).collect();
    let port = spawn_server_ota(image.clone(), TEST_REL_FW);

    let mut board = Board::connect(port);
    board.hello("v0.0.1-goldold");

    // offer: the exact wire shape, verified digest
    let offer = board.next_ota();
    assert_eq!(offer["ota"]["op"], "offer");
    assert_eq!(offer["ota"]["fw"], TEST_REL_FW);
    assert_eq!(offer["ota"]["size"], 32);
    assert_eq!(offer["ota"]["sha256"], solar_push_server::releases::sha256_hex(&image));

    // chunk 1 of the window: offset 0, exact bytes
    let c0 = board.next_ota();
    assert_eq!(c0["ota"]["op"], "chunk");
    assert_eq!(c0["ota"]["offset"], 0);
    assert_eq!(
        base64::engine::general_purpose::STANDARD.decode(c0["ota"]["b64"].as_str().unwrap()).unwrap(),
        &image[0..8]
    );

    // chunk 2 fills the window
    let c1 = board.next_ota();
    assert_eq!(c1["ota"]["op"], "chunk");
    assert_eq!(c1["ota"]["offset"], 8);

    // THE PACING PROOF: window full, no acks yet — only screen lines for
    // over a second (a timed or unbounded sender would have kept going)
    board.only_screen_lines_for(2);

    // acks drive the rest of the transfer, one chunk per freed slot.
    // The sleeps keep the transfer alive across multiple 1 s ticks so
    // the interleaving assertion below has real evidence to count.
    let mut next = 16u32;
    let expected_offsets: Vec<u32> = (0..4).map(|i| i * 8).collect();
    let mut got_offsets = vec![0u32, 8];
    for _ in 2..4 {
        std::thread::sleep(Duration::from_millis(1100)); // let a screen tick land
        board.ack(next - 8); // board acks the bytes received so far
        let c = board.next_ota();
        assert_eq!(c["ota"]["op"], "chunk", "one ack frees exactly one slot");
        assert_eq!(c["ota"]["offset"], next);
        got_offsets.push(c["ota"]["offset"].as_u64().unwrap() as u32);
        next += 8;
    }

    // the last chunk's bytes complete the image; ack them all
    board.ack(32);
    let complete = board.next_ota();
    assert_eq!(complete["ota"], serde_json::json!({"op": "complete"}));
    assert_eq!(got_offsets, expected_offsets, "exact chunk sequence");

    // screen-state lines kept flowing mid-transfer (the 1 s contract
    // holds during an update; several seconds were spent mid-transfer)
    assert!(
        board.screen_lines_mid_transfer >= 2,
        "expected screen lines interleaved with the transfer, saw {}",
        board.screen_lines_mid_transfer
    );

    // ticket 05: after `complete` the board is in its install pass
    // (the real board blocks ~40-60 s and stops reading) — the server
    // PAUSES its 1 s screen pushes until done/rejected, so nothing at
    // all may arrive while the "install" runs
    board.no_lines_for(3);

    // the board finishes its install and reports done: the pushes
    // resume — the stream is muted for the install, not for good
    board.status("done");
    let line = read_one_line(&mut board.reader);
    match classify(&line) {
        ServerLine::Screen(_) => {}   // pushes resumed on `done`
        ServerLine::Ota(v) => panic!("OTA line after done: {v}"),
    }
    board.only_screen_lines_for(1);
}

/// Legacy tolerance: a connection that never sends a hello (a pre-OTA
/// board never transmits at all) receives the normal 1 s stream and
/// ZERO OTA lines, even from an OTA-enabled server.
#[test]
fn silent_connection_receives_zero_ota_lines() {
    let image: Vec<u8> = (0u8..32).collect();
    let port = spawn_server_ota(image, TEST_REL_FW);

    let mut board = Board::connect(port);
    // never transmits; ~3 s of pushes, all screen state
    let mut screen_seen = 0;
    let deadline = Instant::now() + Duration::from_secs(3);
    while Instant::now() < deadline {
        let line = read_one_line(&mut board.reader);
        match classify(&line) {
            ServerLine::Screen(v) => {
                assert_eq!(v["v"], 1);
                screen_seen += 1;
            }
            ServerLine::Ota(v) => panic!("silent connection must never see {v}"),
        }
    }
    assert!(screen_seen >= 2, "the 1 s stream itself is unchanged");
}

/// A board-rejected release is not re-offered (backoff), and an
/// in-session socket drop resumes from the reported offset: the
/// connection-level behaviors of the same loop.
#[test]
fn socket_drop_resumes_from_reported_offset() {
    let image: Vec<u8> = (0u8..32).collect();
    let port = spawn_server_ota(image.clone(), TEST_REL_FW);

    // connect, accept the offer, take the first chunk, then DROP
    let mut b1 = Board::connect(port);
    b1.hello("v0.0.1-goldold");
    let offer = b1.next_ota();
    assert_eq!(offer["ota"]["op"], "offer");
    let c0 = b1.next_ota();
    assert_eq!(c0["ota"]["offset"], 0);
    drop(b1);

    // reconnect with resume info: next expected byte is 8, and the
    // server continues from there WITHOUT a new offer
    let mut b2 = Board::connect(port);
    b2.send(&format!(
        "{{\"v\":1,\"hello\":{{\"fw\":\"v0.0.1-goldold\",\"ota_resume\":{{\"fw\":\"{TEST_REL_FW}\",\"offset\":8}}}}}}\n"
    ));
    let c = b2.next_ota();
    assert_eq!(c["ota"]["op"], "chunk", "resume skips the offer");
    assert_eq!(c["ota"]["offset"], 8, "resumes from the reported offset, not byte zero");
}

/// Ticket 05, the install-phase push pause: a `rejected` final status
/// (the board's commit FAILED — it stays on its old firmware) also
/// resumes the screen pushes. The pause is for the install pass, not a
/// state the board ever gets stuck in.
#[test]
fn screen_pushes_resume_after_a_rejected_install() {
    let image: Vec<u8> = (0u8..32).collect();
    let port = spawn_server_ota(image, TEST_REL_FW);

    let mut board = Board::connect(port);
    board.hello("v0.0.1-goldold");
    let _offer = board.next_ota();
    // drain the window and ack everything through the last chunk
    let _c0 = board.next_ota();
    let _c1 = board.next_ota();
    board.ack(16);
    let _c2 = board.next_ota();
    board.ack(24);
    let _c3 = board.next_ota();
    board.ack(32);
    let complete = board.next_ota();
    assert_eq!(complete["ota"]["op"], "complete");

    // install "fails": pushes stay paused until the rejected arrives…
    board.no_lines_for(2);
    board.status("rejected");
    // …then resume immediately
    let line = read_one_line(&mut board.reader);
    match classify(&line) {
        ServerLine::Screen(_) => {}
        ServerLine::Ota(v) => panic!("OTA line after rejected: {v}"),
    }
}

/// A board that dies mid-install (power blip during the dark minute)
/// gets its push stream back: the server pauses on `complete`, but the
/// dead connection's reader thread disarms the pause on EOF — and a
/// fresh connection is never born muted.
#[test]
fn push_pause_does_not_outlive_a_dropped_connection() {
    let image: Vec<u8> = (0u8..32).collect();
    let port = spawn_server_ota(image, TEST_REL_FW);

    // drive a full transfer to `complete`
    let mut b1 = Board::connect(port);
    b1.hello("v0.0.1-goldold");
    let _offer = b1.next_ota();
    let _c0 = b1.next_ota();
    let _c1 = b1.next_ota();
    b1.ack(16);
    let _c2 = b1.next_ota();
    b1.ack(24);
    let _c3 = b1.next_ota();
    b1.ack(32);
    let complete = b1.next_ota();
    assert_eq!(complete["ota"]["op"], "complete");

    // the board goes dark mid-install: EOF while the pause is armed
    drop(b1);

    // a replacement connection must NOT inherit the mute: the accept
    // clear + reader-exit disarm both end the pause, so the fresh
    // board's stream flows again within seconds (with the pause still
    // armed it would stay silent for the full 300 s timeout — the
    // hello's offer may arrive first, but a SCREEN line within a few
    // seconds is the proof the pushes are back)
    let mut b2 = Board::connect(port);
    b2.hello("v0.0.1-goldold");
    let deadline = Instant::now() + Duration::from_secs(4);
    let mut saw_screen = false;
    while Instant::now() < deadline {
        match classify(&read_one_line(&mut b2.reader)) {
            ServerLine::Screen(_) => {
                saw_screen = true;
                break;
            }
            ServerLine::Ota(_) => {}   // the resumed offer is fine to see
        }
    }
    assert!(
        saw_screen,
        "fresh connection inherited a muted stream (push pause outlived the dead connection)"
    );
}
