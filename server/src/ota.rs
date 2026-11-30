//! ota.rs — pure OTA decision module: the server half of the update
//! protocol (specs/spec-ota.md).
//!
//! Everything that decides *whether* and *what* to send a board lives
//! here with all I/O injected (prior art: the pure bucket accumulator in
//! `buckets.rs`). The module never touches a socket, the GitHub API, or
//! a clock: ticket 03's connection loop parses board lines as they
//! arrive, calls `on_hello` / `on_ack` / `on_status` with an epoch, and
//! writes the `OtaEvent::Send` payloads it gets back — interleaved with
//! the unchanged 1 s screen-state pushes.
//!
//! Decisions owned here:
//! - exact-match version compare (no semver, no ordering: any identity
//!   different from the cached release's is updateable),
//! - offer/decline per board connection (auto offers, log-only declines,
//!   hello-less legacy connections are simply never driven and thus
//!   never offered anything),
//! - chunk scheduling under a configurable ack window (more chunks only
//!   as ota_acks arrive; `complete` only once every byte is acked),
//! - resume-from-offset after in-session reconnects,
//! - reject backoff so a poison image can't create an offer/flash/reject
//!   loop.
//!
//! Wire shapes (spec-ota "Implementation Decisions"), additive to the
//! `"v": 1` line contract in `contract.rs`:
//!
//! ```json
//! board → server:  {"v":1,"hello":{"fw":"<tag-gsha>","ota_resume":{"fw":"<tag-gsha>","offset":N}}}
//! server → board: {"v":1,"ota":{"op":"offer","fw":"<tag-gsha>","size":N,"sha256":"<hex>"}}
//! server → board: {"v":1,"ota":{"op":"chunk","offset":N,"b64":"..."}}
//! server → board: {"v":1,"ota":{"op":"complete"}}
//! board → server: {"v":1,"ota_ack":{"offset":N}}
//! board → server: {"v":1,"ota_status":{"result":"accepted|rejected|done","detail":"..."}}
//! ```

use std::collections::HashMap;

use base64::Engine as _;
use serde::{Deserialize, Serialize};

use crate::contract::CONTRACT_VERSION;

/// Binary bytes per chunk line, mirrored from the board-side authority
/// `firmware/src/ota_receiver.h` (`OTA_CHUNK_BINARY_MAX`): base64 (4/3 x)
/// plus JSON framing must fit the board's 4096-byte line buffer with
/// headroom. The config loader rejects any larger `chunk_size`.
pub const OTA_CHUNK_BINARY_MAX: u32 = 2048;

/// The board's push-client line buffer, from the same header: the
/// largest chunk line this module can emit must fit inside it.
pub const OTA_LINE_BUFFER: usize = 4096;

/// Update gating mode (`[ota] mode` in the server config).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "kebab-case")]
pub enum OtaMode {
    /// Offer the update to an eligible board (the spec's default:
    /// hands-off updates are the point).
    Auto,
    /// Log the available update and decline — the board keeps its
    /// firmware; the operator flashes by hand.
    LogOnly,
}

/// The verified release image the decision module offers. Built by
/// `releases.rs` (fetch + SHA-256 verify) or loaded from its cache; the
/// engine never offers bytes that did not come from here.
#[derive(Debug, Clone)]
pub struct CachedRelease {
    /// Build identity the flashed binary will report in its next hello
    /// (`"<tag>-g<sha>"` — must match exactly, or the server would
    /// re-offer the release forever).
    pub fw: String,
    pub sha256_hex: String,
    pub bytes: Vec<u8>,
}

/// Decision-module parameters (the pacing-relevant `[ota]` config keys).
/// Time is injected per call, so every path is deterministic under test.
#[derive(Debug, Clone)]
pub struct OtaParams {
    pub mode: OtaMode,
    /// Binary bytes per chunk line; 1..=`OTA_CHUNK_BINARY_MAX`.
    pub chunk_size: u32,
    /// Chunks in flight before the server waits for ota_acks.
    pub ack_window: u32,
    /// Seconds a board-rejected release is not re-offered.
    pub backoff_s: i64,
}

impl OtaParams {
    /// From the config section (already validated by `config::load`).
    pub fn from_config(ota: &crate::config::OtaConfig) -> Self {
        OtaParams {
            mode: ota.mode,
            chunk_size: ota.chunk_size,
            ack_window: ota.ack_window,
            backoff_s: ota.backoff_s,
        }
    }
}

/// Exact-match version compare (spec-ota: "no ordering logic, no
/// semver"). The board is current only if its reported identity is
/// byte-identical to the cached release's; ANY difference — older, newer,
/// or a local `dev-…-dirty` build — is updateable, because the configured
/// release is the single source of truth.
pub fn fw_is_current(board_fw: &str, release_fw: &str) -> bool {
    board_fw == release_fw
}

// ---------------------------------------------------------------------------
// board → server: line parsing
// ---------------------------------------------------------------------------

/// hello line fields (`{"v":1,"hello":{...}}`).
pub struct Hello {
    /// The board's embedded build identity (`"<tag>-g<sha>"`).
    pub fw: String,
    /// In-session resume state, present only when the board reconnects
    /// with a transfer in progress (RAM-only on the board).
    pub resume: Option<Resume>,
}

/// `ota_resume` fields from the hello line.
pub struct Resume {
    pub fw: String,
    pub offset: u32,
}

/// `ota_status` result values (the board's explicit peer-visible outcomes).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StatusResult {
    Accepted,
    Rejected,
    Done,
}

/// One parsed board→server line. The socket loop feeds these to the
/// engine; anything the parser rejects is logged and ignored — a bad line
/// must never break the 1 s screen-state stream on the same socket.
pub enum BoardLine {
    Hello(Hello),
    Ack { offset: u32 },
    Status { result: StatusResult, detail: Option<String> },
}

// Serde shapes: every message field is optional at the top level so
// unknown fields are tolerated (additive contract), but the shapes of
// KNOWN fields are strict — mirroring how the board tolerates the
// server's lines. `v` is not a field here: the version gate above has
// already demanded `"v": 1` before these shapes are trusted.
#[derive(Deserialize)]
struct WireIn {
    #[serde(default)]
    hello: Option<HelloIn>,
    #[serde(default)]
    ota_ack: Option<AckIn>,
    #[serde(default)]
    ota_status: Option<StatusIn>,
}

#[derive(Deserialize)]
struct HelloIn {
    fw: String,
    #[serde(default)]
    ota_resume: Option<ResumeIn>,
}

#[derive(Deserialize)]
struct ResumeIn {
    fw: String,
    offset: u32,
}

#[derive(Deserialize)]
struct AckIn {
    offset: u32,
}

#[derive(Deserialize)]
struct StatusIn {
    result: String,
    #[serde(default)]
    detail: Option<String>,
}

/// Parse one board→server line. Tolerant of unknown fields (additive
/// contract), strict about the `"v": 1` gate and the shapes of known
/// fields. `Ok(None)` = a valid `v:1` line carrying no message we know
/// (log and ignore). A board never sends more than one message per line,
/// so multiple is an error, not a guess.
pub fn parse_board_line(line: &str) -> Result<Option<BoardLine>, String> {
    let trimmed = line.trim_end();
    let val: serde_json::Value =
        serde_json::from_str(trimmed).map_err(|e| format!("not JSON: {e}"))?;
    if !val.is_object() {
        return Err("line is not a JSON object".to_string());
    }
    // the version gate: the whole point is that a future `"v": 2` peer
    // gets a loud, logged refusal — never a best-effort misparse
    match val.get("v").and_then(|v| v.as_u64()) {
        Some(v) if v == CONTRACT_VERSION as u64 => {}
        other => return Err(format!("\"v\" gate: expected 1, got {other:?}")),
    }
    let w: WireIn = serde_json::from_value(val).map_err(|e| format!("malformed line: {e}"))?;

    let present = w.hello.is_some() as u8 + w.ota_ack.is_some() as u8 + w.ota_status.is_some() as u8;
    match present {
        0 => Ok(None),
        1 => {
            if let Some(h) = w.hello {
                Ok(Some(BoardLine::Hello(Hello {
                    fw: h.fw,
                    resume: h.ota_resume.map(|r| Resume { fw: r.fw, offset: r.offset }),
                })))
            } else if let Some(a) = w.ota_ack {
                Ok(Some(BoardLine::Ack { offset: a.offset }))
            } else {
                let s = w.ota_status.expect("counted exactly one");
                let result = match s.result.as_str() {
                    "accepted" => StatusResult::Accepted,
                    "rejected" => StatusResult::Rejected,
                    "done" => StatusResult::Done,
                    other => {
                        return Err(format!(
                            "unknown ota_status result {other:?} (expected accepted|rejected|done)"
                        ))
                    }
                };
                Ok(Some(BoardLine::Status { result, detail: s.detail }))
            }
        }
        _ => Err("multiple messages in one line".to_string()),
    }
}

// ---------------------------------------------------------------------------
// server → board: line serialization
// ---------------------------------------------------------------------------

#[derive(Serialize)]
struct OutLine<'a> {
    v: u32,
    ota: OutOp<'a>,
}

#[derive(Serialize)]
#[serde(tag = "op", rename_all = "kebab-case")]
enum OutOp<'a> {
    Offer { fw: &'a str, size: u32, sha256: &'a str },
    Chunk { offset: u32, b64: &'a str },
    Complete,
}

/// One newline-terminated JSON line — the exact bytes the board reads.
fn out_line(op: OutOp) -> String {
    let mut s = serde_json::to_string(&OutLine { v: CONTRACT_VERSION, ota: op })
        .expect("ota line serializes");
    s.push('\n');
    s
}

fn b64_encode(data: &[u8]) -> String {
    // STANDARD: padded, canonical alphabet — the one encoding the board's
    // strict decoder accepts (ota_receiver.h: "exactly one encoding of
    // every payload")
    base64::engine::general_purpose::STANDARD.encode(data)
}

// ---------------------------------------------------------------------------
// session-level expectation: the identity-mismatch early warning
// ---------------------------------------------------------------------------

/// The operator-facing early warning of an identity-mismatch loop
/// (spec-ota: exact-match versioning means a board that reported `done`
/// MUST come back reporting exactly the release it accepted). The
/// connection loop keeps the last `done` release identity alive across
/// connections (same server session) and calls this on every hello:
/// `None` while the board reports the expected build (or nothing is
/// expected yet), a loud one-line operator log when it does not —
/// e.g. the new image failed to boot, was rolled back, or the release
/// identity composition is wrong (the server would re-offer forever
/// and never converge; that loop is exactly what this surfaces).
pub fn identity_mismatch_log(expected: &str, hello_fw: &str) -> Option<String> {
    if expected == hello_fw {
        return None;
    }
    Some(format!(
        "[ota] IDENTITY MISMATCH: the board reported done for {expected} but its hello now says {hello_fw} — the update did not take (rollback? bad identity?). Watch for an offer/flash/reject loop."
    ))
}

// ---------------------------------------------------------------------------
// decision engine
// ---------------------------------------------------------------------------

/// What a handler tells the connection loop to do.
pub enum OtaEvent {
    /// A complete wire line to write to the board's socket.
    Send(String),
    /// An operator-facing log line (already tagged `[ota]`), like the
    /// `[push]` / `[poll]` lines elsewhere in the server.
    Log(String),
}

/// Per-connection transfer state. One board is served at a time (the
/// push loop replaces its single current connection), so this lives in
/// the engine and is reset by `on_connect`; what must survive reconnects
/// arrives in the next hello's `ota_resume` (the board's RAM state).
struct Transfer {
    /// Next byte offset to send.
    next_offset: u32,
    /// Chunks sent but not yet acked.
    in_flight: u32,
    /// Highest ack offset seen (duplicates and stale acks are ignored).
    last_acked: u32,
    /// `complete` has been sent; waiting for the board's final status.
    complete_sent: bool,
}

/// The server-side update decision engine. Constructed per accepted
/// connection (push.rs) with the verified cached release; the
/// connection loop calls `on_connect` per accepted board, then the
/// `on_*` handlers with the parsed board lines and a wall-clock epoch.
/// The reject backoff is NOT per-connection state: it is shared,
/// session-scoped (like push.rs's done_fw) — a rollback reboot or
/// socket blip must not reset the offer/flash/reject defense (spec
/// story 13; the 2026-11-29 drill loops are the incident it prevents).
pub type SharedBackoff = std::sync::Arc<std::sync::Mutex<HashMap<String, i64>>>;

pub struct OtaEngine {
    params: OtaParams,
    release: Option<CachedRelease>,
    /// release fw → epoch until which it is not re-offered. The spec's
    /// (board, release) pair degenerates to the release identity here:
    /// exactly one board is served (push.rs replaces the connection).
    /// SHARED across every connection of the server session.
    backoff: SharedBackoff,
    transfer: Option<Transfer>,
}

impl OtaEngine {
    pub fn new(params: OtaParams, release: Option<CachedRelease>) -> Self {
        OtaEngine::with_backoff(params, release, std::sync::Arc::new(std::sync::Mutex::new(HashMap::new())))
    }

    /// push.rs's constructor: hand the engine the session-scoped backoff
    /// map so a rejection survives the connection that armed it.
    pub fn with_backoff(params: OtaParams, release: Option<CachedRelease>, backoff: SharedBackoff) -> Self {
        OtaEngine { params, release, backoff, transfer: None }
    }

    pub fn release(&self) -> Option<&CachedRelease> {
        self.release.as_ref()
    }

    /// A board connected: drop any transfer state from the previous
    /// connection. The backoff map is SHARED and session-scoped — it
    /// survives this reset (it is about the release, not the
    /// connection: a rollback reboot reconnects, and the release the
    /// board just rejected must stay on the backoff list). A
    /// mid-transfer reconnect resumes via the hello's `ota_resume`,
    /// never via leftover server state.
    pub fn on_connect(&mut self) {
        self.transfer = None;
    }

    /// hello: decide offer / decline / resume for this connection.
    pub fn on_hello(&mut self, hello: &Hello, now: i64) -> Vec<OtaEvent> {
        let mut out = Vec::new();
        let Some(rel) = self.release.as_ref() else {
            out.push(OtaEvent::Log(format!(
                "[ota] board hello (fw {}): no verified release cached — nothing to offer",
                hello.fw
            )));
            return out;
        };
        if rel.bytes.is_empty() {
            out.push(OtaEvent::Log(format!(
                "[ota] cached release {} is empty — refusing to offer",
                rel.fw
            )));
            return out;
        }
        if fw_is_current(&hello.fw, &rel.fw) {
            out.push(OtaEvent::Log(format!(
                "[ota] board is current on {}",
                rel.fw
            )));
            return out;
        }
        // update candidate: board identity differs from the release
        if let Some(until) = self
            .backoff
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .get(&rel.fw)
            .copied()
        {
            if now < until {
                out.push(OtaEvent::Log(format!(
                    "[ota] declining {} to board on {}: rejected earlier, backing off until epoch {until}",
                    rel.fw, hello.fw
                )));
                return out;
            }
        }
        if self.params.mode == OtaMode::LogOnly {
            out.push(OtaEvent::Log(format!(
                "[ota] update available: board {} -> release {} (log-only mode: not offered)",
                hello.fw, rel.fw
            )));
            return out;
        }

        // auto mode: start or resume the transfer
        let size = rel.bytes.len() as u32;
        let (start, resuming) = match &hello.resume {
            Some(r) if r.fw == rel.fw => {
                if r.offset > size {
                    out.push(OtaEvent::Log(format!(
                        "[ota] board reports resume offset {} beyond release size {} — declining (image mismatch)",
                        r.offset, size
                    )));
                    return out;
                }
                out.push(OtaEvent::Log(format!(
                    "[ota] resuming {} from byte {}",
                    rel.fw, r.offset
                )));
                (r.offset, true)
            }
            // The board is mid-transfer on a DIFFERENT release and has no
            // wire message to abort it (ota_receiver.h rejects any offer
            // while a transfer is active — OTA_REJECT_IN_PROGRESS, and
            // chunks at offset 0 then fail its strict offset check). A
            // mid-session target switch can never succeed; an offer
            // would be guaranteed-rejected and arm backoff on OUR
            // release. Decline and tell the operator: the board must
            // finish its current update (or reboot) first.
            Some(r) => {
                out.push(OtaEvent::Log(format!(
                    "[ota] board is mid-transfer on {} but the release is {} — declining: the board must finish its current update before a different release can be offered",
                    r.fw, rel.fw
                )));
                return out;
            }
            None => (0, false),
        };
        self.transfer = Some(Transfer {
            next_offset: start,
            in_flight: 0,
            last_acked: start,
            complete_sent: false,
        });
        // the offer is skipped when resuming: the board's receiver still
        // holds the transfer and would reject a duplicate offer
        // (ota_receiver.h OTA_REJECT_IN_PROGRESS)
        if !resuming {
            // spec user story 12: update progress visible in the server
            // log — the transfer itself is otherwise silent until the
            // board's `accepted` reply, so the offer is announced here.
            // The resume path logs its own "resuming …" line above.
            out.push(OtaEvent::Log(format!(
                "[ota] offering {} to board on {}",
                rel.fw, hello.fw
            )));
            out.push(OtaEvent::Send(out_line(OutOp::Offer {
                fw: &rel.fw,
                size,
                sha256: &rel.sha256_hex,
            })));
        }
        self.fill(&mut out);
        out
    }

    /// True between sending `complete` and the board's final status
    /// (done/rejected): the connection loop pauses that connection's 1 s
    /// screen pushes for exactly this window (ticket 05, push.rs). The
    /// board's commit pass blocks its single data task for the whole
    /// install (~40-60 s of flash erases), so it stops reading — pushes
    /// into the filling TCP window would hit the server's 2 s write
    /// timeout and kill the connection mid-install on EVERY update. The
    /// pause is bounded by the push loop's own timeout, not by anything
    /// here; `on_connect` and both final-status outcomes end it.
    pub fn awaiting_final_status(&self) -> bool {
        self.transfer.as_ref().is_some_and(|t| t.complete_sent)
    }

    /// ota_ack: the board received `offset` bytes so far. Acks are
    /// strictly sequential (one per chunk, in order), so each new ack
    /// frees exactly one window slot.
    pub fn on_ack(&mut self, offset: u32) -> Vec<OtaEvent> {
        let mut out = Vec::new();
        let Some(t) = self.transfer.as_mut() else {
            return out; // ack with no transfer in progress: ignore
        };
        if t.complete_sent {
            return out; // transfer is over; a trailing ack is harmless
        }
        if offset <= t.last_acked {
            return out; // duplicate or stale ack: window unchanged
        }
        if offset > t.next_offset {
            out.push(OtaEvent::Log(format!(
                "[ota] ack offset {} beyond bytes sent ({}) — ignoring",
                offset, t.next_offset
            )));
            return out;
        }
        t.last_acked = offset;
        t.in_flight = t.in_flight.saturating_sub(1);
        self.fill(&mut out);
        out
    }

    /// ota_status: the board's explicit outcome. A rejection puts the
    /// release on the backoff list; `done` ends the transfer.
    pub fn on_status(&mut self, result: StatusResult, detail: Option<&str>, now: i64) -> Vec<OtaEvent> {
        let mut out = Vec::new();
        let detail = detail.unwrap_or("");
        let detail_s = if detail.is_empty() {
            String::new()
        } else {
            format!(" ({detail})")
        };
        match result {
            StatusResult::Accepted => {
                out.push(OtaEvent::Log(format!(
                    "[ota] board accepted the update offer{detail_s}"
                )));
            }
            StatusResult::Rejected => {
                // Only a rejection of an in-progress transfer arms backoff:
                // a stray or duplicate rejected with nothing offered this
                // connection must not poison the release for the next
                // hello. (A reject after `complete` is still in-transfer:
                // the board verifies the hash on complete, and that
                // poison-image case is exactly what backoff exists for.)
                if self.transfer.is_some() {
                    if let Some(rel) = self.release.as_ref() {
                        let until = now + self.params.backoff_s;
                        self.backoff
                            .lock()
                            .unwrap_or_else(|e| e.into_inner())
                            .insert(rel.fw.clone(), until);
                        self.transfer = None;
                        out.push(OtaEvent::Log(format!(
                            "[ota] board rejected {}{detail_s} — backing off until epoch {until}",
                            rel.fw
                        )));
                    }
                } else {
                    out.push(OtaEvent::Log(format!(
                        "[ota] board rejected{detail_s} with no transfer in progress — ignored"
                    )));
                }
            }
            StatusResult::Done => {
                self.transfer = None;
                if let Some(rel) = self.release.as_ref() {
                    self.backoff.lock().unwrap_or_else(|e| e.into_inner()).remove(&rel.fw);
                }
                out.push(OtaEvent::Log(
                    "[ota] board reports the update done — expecting it to reboot into the new build".to_string(),
                ));
            }
        }
        out
    }

    /// Fill the ack window with chunk lines, and send `complete` only
    /// once every byte of the image has been ACKED (the board verifies
    /// the hash on complete; announcing it early would fail a truncated
    /// image and trigger a pointless reject/backoff cycle).
    fn fill(&mut self, out: &mut Vec<OtaEvent>) {
        let Some(rel) = self.release.as_ref() else { return };
        let size = rel.bytes.len() as u32;
        let Some(t) = self.transfer.as_mut() else { return };
        // the cap normally lives in config validation, but OtaParams is
        // directly constructible — clamp here so the board's line-buffer
        // invariant holds regardless of how the params were built
        let chunk_size = self.params.chunk_size.min(OTA_CHUNK_BINARY_MAX);
        while t.in_flight < self.params.ack_window && t.next_offset < size {
            let start = t.next_offset as usize;
            let end = (t.next_offset + chunk_size).min(size) as usize;
            out.push(OtaEvent::Send(out_line(OutOp::Chunk {
                offset: t.next_offset,
                b64: &b64_encode(&rel.bytes[start..end]),
            })));
            t.next_offset = end as u32;
            t.in_flight += 1;
        }
        if !t.complete_sent && t.next_offset >= size && t.last_acked >= size {
            out.push(OtaEvent::Send(out_line(OutOp::Complete)));
            t.complete_sent = true;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const REL_FW: &str = "v1.2.3-g27fba66";

    fn test_release(bytes: &[u8]) -> CachedRelease {
        CachedRelease {
            fw: REL_FW.to_string(),
            sha256_hex: crate::releases::sha256_hex(bytes),
            bytes: bytes.to_vec(),
        }
    }

    fn params(chunk_size: u32, ack_window: u32) -> OtaParams {
        OtaParams { mode: OtaMode::Auto, chunk_size, ack_window, backoff_s: 3600 }
    }

    fn engine_auto(bytes: &[u8]) -> OtaEngine {
        OtaEngine::new(params(4, 2), Some(test_release(bytes)))
    }

    fn hello(fw: &str, resume: Option<Resume>) -> Hello {
        Hello { fw: fw.to_string(), resume }
    }

    fn sends(events: &[OtaEvent]) -> Vec<String> {
        events
            .iter()
            .filter_map(|e| match e {
                OtaEvent::Send(s) => Some(s.clone()),
                _ => None,
            })
            .collect()
    }

    fn logs(events: &[OtaEvent]) -> Vec<String> {
        events
            .iter()
            .filter_map(|e| match e {
                OtaEvent::Log(s) => Some(s.clone()),
                _ => None,
            })
            .collect()
    }

    // ---- exact-match version compare ----

    #[test]
    fn exact_match_version_compare() {
        assert!(fw_is_current("v1.2.3-g27fba66", "v1.2.3-g27fba66"));
        // any difference is updateable: no ordering, no semver
        assert!(!fw_is_current("v1.2.2-g27fba66", REL_FW));
        assert!(!fw_is_current("v1.2.3-gdeadbee", REL_FW));
        assert!(!fw_is_current("dev-27fba66-dirty", REL_FW));
        assert!(!fw_is_current("", REL_FW));
    }

    // ---- line parser ----

    #[test]
    fn parse_hello_with_and_without_resume() {
        let l = parse_board_line(
            "{\"v\":1,\"hello\":{\"fw\":\"v1.2.3-g27fba66\",\"ota_resume\":{\"fw\":\"v1.2.3-g27fba66\",\"offset\":8192}}}\n",
        )
        .unwrap()
        .expect("hello parses");
        match l {
            BoardLine::Hello(h) => {
                assert_eq!(h.fw, "v1.2.3-g27fba66");
                let r = h.resume.expect("resume present");
                assert_eq!(r.fw, "v1.2.3-g27fba66");
                assert_eq!(r.offset, 8192);
            }
            _ => panic!("expected hello"),
        }

        let l = parse_board_line("{\"v\":1,\"hello\":{\"fw\":\"dev-27fba66-dirty\"}}")
            .unwrap()
            .expect("hello parses");
        match l {
            BoardLine::Hello(h) => {
                assert_eq!(h.fw, "dev-27fba66-dirty");
                assert!(h.resume.is_none());
            }
            _ => panic!("expected hello"),
        }
    }

    #[test]
    fn parse_ack_and_status_lines() {
        match parse_board_line("{\"v\":1,\"ota_ack\":{\"offset\":4096}}").unwrap().unwrap() {
            BoardLine::Ack { offset } => assert_eq!(offset, 4096),
            _ => panic!("expected ack"),
        }
        match parse_board_line(
            "{\"v\":1,\"ota_status\":{\"result\":\"rejected\",\"detail\":\"hash mismatch\"}}",
        )
        .unwrap()
        .unwrap()
        {
            BoardLine::Status { result, detail } => {
                assert_eq!(result, StatusResult::Rejected);
                assert_eq!(detail.as_deref(), Some("hash mismatch"));
            }
            _ => panic!("expected status"),
        }
        match parse_board_line("{\"v\":1,\"ota_status\":{\"result\":\"done\"}}")
            .unwrap()
            .unwrap()
        {
            BoardLine::Status { result, detail } => {
                assert_eq!(result, StatusResult::Done);
                assert!(detail.is_none());
            }
            _ => panic!("expected status"),
        }
    }

    #[test]
    fn parse_tolerates_unknown_fields_additive_contract() {
        // unknown top-level fields AND unknown fields inside known
        // messages must not break parsing (the additive `"v": 1` contract)
        let l = parse_board_line(
            "{\"v\":1,\"some_future_field\":42,\"hello\":{\"fw\":\"v1.2.3-g27fba66\",\"hw\":\"rev-b\"}}",
        )
        .unwrap()
        .expect("hello parses");
        match l {
            BoardLine::Hello(h) => assert_eq!(h.fw, "v1.2.3-g27fba66"),
            _ => panic!("expected hello"),
        }
    }

    #[test]
    fn parse_is_strict_about_the_version_gate() {
        assert!(parse_board_line("not json").is_err());
        assert!(parse_board_line("[1,2,3]").is_err());
        assert!(parse_board_line("{}").is_err(), "missing v");
        assert!(parse_board_line("{\"v\":2,\"hello\":{\"fw\":\"x\"}}").is_err());
        assert!(parse_board_line("{\"v\":\"1\",\"hello\":{\"fw\":\"x\"}}").is_err());
    }

    #[test]
    fn parse_v1_line_with_no_known_message_is_ignored() {
        // a future board message the server doesn't know: tolerated,
        // surfaced as None so the caller logs and moves on
        assert!(parse_board_line("{\"v\":1,\"future_board_note\":{\"a\":1}}")
            .unwrap()
            .is_none());
    }

    #[test]
    fn parse_rejects_malformed_known_lines() {
        assert!(parse_board_line(
            "{\"v\":1,\"hello\":{\"fw\":\"a\"},\"ota_ack\":{\"offset\":1}}"
        )
        .is_err(), "two messages in one line");
        assert!(parse_board_line("{\"v\":1,\"hello\":{\"fw\":42}}").is_err(), "fw must be a string");
        assert!(parse_board_line("{\"v\":1,\"ota_ack\":{}}").is_err(), "offset required");
        assert!(parse_board_line(
            "{\"v\":1,\"ota_status\":{\"result\":\"rolled-back\"}}"
        )
        .is_err(), "unknown result value is surfaced, not guessed");
        assert!(parse_board_line("{\"v\":1,\"ota_status\":{}}").is_err());
    }

    // ---- offer / decline decisions ----

    #[test]
    fn auto_mode_offers_update_to_board_on_a_different_build() {
        let image = b"0123456789"; // 10 bytes
        let mut eng = engine_auto(image);
        let events = eng.on_hello(&hello("dev-27fba66-dirty", None), 1000);
        let lines = sends(&events);
        assert_eq!(
            lines[0],
            format!(
                "{{\"v\":1,\"ota\":{{\"op\":\"offer\",\"fw\":\"{REL_FW}\",\"size\":10,\"sha256\":\"{}\"}}}}\n",
                crate::releases::sha256_hex(image)
            )
        );
        // window of 2 fills immediately after the offer
        assert_eq!(lines.len(), 3);
        assert_eq!(lines[1], "{\"v\":1,\"ota\":{\"op\":\"chunk\",\"offset\":0,\"b64\":\"MDEyMw==\"}}\n");
        assert_eq!(lines[2], "{\"v\":1,\"ota\":{\"op\":\"chunk\",\"offset\":4,\"b64\":\"NDU2Nw==\"}}\n");
        // spec user story 12: the offer is announced in the operator log
        // before the board's `accepted` reply arrives
        assert_eq!(
            logs(&events),
            vec![format!("[ota] offering {REL_FW} to board on dev-27fba66-dirty")]
        );
    }

    #[test]
    fn board_on_the_release_build_gets_no_offer() {
        let mut eng = engine_auto(b"0123456789");
        let events = eng.on_hello(&hello(REL_FW, None), 1000);
        assert!(sends(&events).is_empty());
        assert_eq!(logs(&events), vec![format!("[ota] board is current on {REL_FW}")]);
    }

    #[test]
    fn log_only_mode_logs_the_update_and_declines() {
        let mut eng = OtaEngine::new(
            OtaParams { mode: OtaMode::LogOnly, chunk_size: 4, ack_window: 2, backoff_s: 3600 },
            Some(test_release(b"0123456789")),
        );
        let events = eng.on_hello(&hello("dev-27fba66-dirty", None), 1000);
        assert!(sends(&events).is_empty(), "log-only never sends OTA lines");
        assert_eq!(
            logs(&events),
            vec![format!(
                "[ota] update available: board dev-27fba66-dirty -> release {REL_FW} (log-only mode: not offered)"
            )]
        );
    }

    #[test]
    fn no_cached_release_is_logged_not_offered() {
        let mut eng = OtaEngine::new(params(4, 2), None);
        let events = eng.on_hello(&hello("dev-27fba66-dirty", None), 1000);
        assert!(sends(&events).is_empty());
        assert_eq!(logs(&events).len(), 1);
    }

    #[test]
    fn legacy_connection_without_hello_gets_zero_ota_lines() {
        // a legacy (pre-OTA) board never transmits; even a confused peer
        // that sends acks/status without a hello gets nothing back
        let mut eng = engine_auto(b"0123456789");
        assert!(eng.on_ack(4).is_empty());
        let events = eng.on_status(StatusResult::Rejected, None, 1000);
        assert!(sends(&events).is_empty());
        // and the stray rejection must NOT have armed backoff: nothing
        // was offered this connection, so the next eligible hello offers
        let events = eng.on_hello(&hello("old-build", None), 2000);
        assert_eq!(sends(&events)[0], format!(
            "{{\"v\":1,\"ota\":{{\"op\":\"offer\",\"fw\":\"{REL_FW}\",\"size\":10,\"sha256\":\"{}\"}}}}\n",
            crate::releases::sha256_hex(b"0123456789")
        ));
        // and after a genuine connect-only connection: still nothing
        eng.on_connect();
        assert!(eng.on_ack(8).is_empty());
    }

    // ---- chunk scheduling under the ack window ----

    #[test]
    fn chunks_flow_only_as_acks_arrive_within_the_window() {
        // 10-byte image, 4-byte chunks, window 2
        let mut eng = engine_auto(b"0123456789");
        let events = eng.on_hello(&hello("old", None), 1000);
        // offer + exactly 2 chunks (window full)
        assert_eq!(sends(&events).len(), 3);
        assert_eq!(sends(&events)[2], "{\"v\":1,\"ota\":{\"op\":\"chunk\",\"offset\":4,\"b64\":\"NDU2Nw==\"}}\n");

        // no ack: nothing more is due — pacing is ack-driven, not timed
        // one ack (offset = bytes received so far = 8) frees one slot
        let events = eng.on_ack(8);
        let lines = sends(&events);
        assert_eq!(lines.len(), 1);
        assert_eq!(lines[0], "{\"v\":1,\"ota\":{\"op\":\"chunk\",\"offset\":8,\"b64\":\"ODk=\"}}\n");

        // final byte-range acked -> complete, and ONLY now
        let events = eng.on_ack(10);
        assert_eq!(sends(&events), vec!["{\"v\":1,\"ota\":{\"op\":\"complete\"}}\n"]);
    }

    #[test]
    fn complete_waits_for_the_final_ack_not_the_final_send() {
        // window 2: chunks 0 and 4 go out; ack(4) sends chunk 8 (the
        // last bytes) — complete must NOT follow until ack(10)
        let mut eng = engine_auto(b"0123456789");
        eng.on_hello(&hello("old", None), 1000);
        let events = eng.on_ack(4);
        assert_eq!(sends(&events).len(), 1, "one freed slot, one chunk");
        assert!(!sends(&events)[0].contains("complete"));

        let events = eng.on_ack(8);
        assert!(sends(&events).is_empty(), "all bytes SENT, none left to ack — no complete yet");
        let events = eng.on_ack(10);
        assert_eq!(sends(&events), vec!["{\"v\":1,\"ota\":{\"op\":\"complete\"}}\n"]);
    }

    #[test]
    fn duplicate_and_out_of_range_acks_are_ignored() {
        let mut eng = engine_auto(b"0123456789");
        eng.on_hello(&hello("old", None), 1000); // chunks 0,4 in flight
        assert!(eng.on_ack(0).is_empty(), "offset 0 is a duplicate of last_acked");
        let events = eng.on_ack(4); // the real ack frees a slot
        assert_eq!(sends(&events).len(), 1);
        assert!(eng.on_ack(4).is_empty(), "duplicate of the ack just processed");
        // an ack for bytes never sent is surfaced, not trusted
        let events = eng.on_ack(999);
        assert!(sends(&events).is_empty());
        assert_eq!(logs(&events).len(), 1);
        // the transfer is still intact: the remaining acks still advance it
        assert!(eng.on_ack(8).is_empty(), "fills no slot (window full)");
        let events = eng.on_ack(10);
        assert_eq!(sends(&events), vec!["{\"v\":1,\"ota\":{\"op\":\"complete\"}}\n"]);
    }

    #[test]
    fn max_chunk_line_fits_the_board_line_buffer() {
        // the pacing contract: base64 + JSON framing of a max-size chunk
        // must fit push_client's 4096-byte line buffer (the reason
        // OTA_CHUNK_BINARY_MAX exists)
        let image = vec![0xABu8; OTA_CHUNK_BINARY_MAX as usize];
        let mut eng = OtaEngine::new(params(OTA_CHUNK_BINARY_MAX, 1), Some(test_release(&image)));
        let events = eng.on_hello(&hello("old", None), 1000);
        for line in sends(&events) {
            assert!(
                line.len() < OTA_LINE_BUFFER,
                "line of {} bytes exceeds the board's {OTA_LINE_BUFFER}-byte buffer",
                line.len()
            );
        }
    }

    // ---- resume from offset ----

    #[test]
    fn resume_same_release_continues_from_offset_without_a_new_offer() {
        let mut eng = engine_auto(b"0123456789");
        let resume = Some(Resume { fw: REL_FW.to_string(), offset: 8 });
        let events = eng.on_hello(&hello("old", resume), 1000);
        let lines = sends(&events);
        // no offer: the board's receiver still holds the transfer and
        // would reject a duplicate offer (OTA_REJECT_IN_PROGRESS)
        assert!(!lines.iter().any(|l| l.contains("\"offer\"")));
        assert_eq!(lines[0], "{\"v\":1,\"ota\":{\"op\":\"chunk\",\"offset\":8,\"b64\":\"ODk=\"}}\n");
        assert_eq!(logs(&events), vec![format!("[ota] resuming {REL_FW} from byte 8")]);
    }

    #[test]
    fn resume_for_a_different_release_is_declined() {
        // the board's receiver is mid-transfer on another release and has
        // no wire message to abort it (OTA_REJECT_IN_PROGRESS on any
        // offer): the only safe move is to decline — never an offer the
        // board is guaranteed to reject (which would also arm backoff on
        // OUR release for the next connection)
        let mut eng = engine_auto(b"0123456789");
        let resume = Some(Resume { fw: "v9.9.9-gdeadbee".to_string(), offset: 8 });
        let events = eng.on_hello(&hello("old", resume), 1000);
        assert!(sends(&events).is_empty(), "zero OTA lines — never an offer");
        assert_eq!(logs(&events).len(), 1);
        assert!(logs(&events)[0].contains("declining"));
    }

    #[test]
    fn resume_at_full_size_sends_complete_only() {
        // board received every byte, then the link dropped before the
        // server's complete arrived: resume at size -> just complete
        let mut eng = engine_auto(b"0123456789");
        let resume = Some(Resume { fw: REL_FW.to_string(), offset: 10 });
        let events = eng.on_hello(&hello("old", resume), 1000);
        assert_eq!(
            sends(&events),
            vec!["{\"v\":1,\"ota\":{\"op\":\"complete\"}}\n"]
        );
    }

    #[test]
    fn resume_offset_beyond_size_is_declined() {
        // the board claims more bytes than the cached image has: the
        // images disagree, so offer nothing (never a bogus resume)
        let mut eng = engine_auto(b"0123456789");
        let resume = Some(Resume { fw: REL_FW.to_string(), offset: 11 });
        let events = eng.on_hello(&hello("old", resume), 1000);
        assert!(sends(&events).is_empty());
        assert_eq!(logs(&events).len(), 1);
    }

    // ---- reject backoff ----

    #[test]
    fn rejected_release_is_backed_off_and_not_reoffered() {
        let mut eng = engine_auto(b"0123456789");
        eng.on_hello(&hello("old", None), 1000);
        let events = eng.on_status(StatusResult::Rejected, Some("hash mismatch"), 2000);
        assert_eq!(logs(&events).len(), 1);
        assert!(logs(&events)[0].contains("backing off until epoch 5600"));

        // next hello within the backoff window: logged decline, no lines
        let events = eng.on_hello(&hello("old", None), 3000);
        assert!(sends(&events).is_empty());
        assert!(logs(&events)[0].contains("backing off"));

        // after the window passes, the release is offered again
        let events = eng.on_hello(&hello("old", None), 5600);
        assert!(sends(&events)[0].contains("\"offer\""));
    }

    #[test]
    fn backoff_is_session_scoped_survives_the_connection_that_armed_it() {
        // The P1 the 2026-11-29 review found: a per-connection backoff
        // reset turns every rollback reboot or socket blip into an
        // immediate re-offer — the offer/flash/reject loop spec story
        // 13 forbids (observed live in the drill loops). The backoff
        // map must be shared: a rejection on THIS connection declines
        // the next connection's hello too.
        let backoff = std::sync::Arc::new(std::sync::Mutex::new(HashMap::new()));
        let release = Some(test_release(b"0123456789"));

        let mut conn1 = OtaEngine::with_backoff(params(4, 2), release.clone(), backoff.clone());
        conn1.on_hello(&hello("old", None), 1000);
        let events = conn1.on_status(StatusResult::Rejected, Some("hash mismatch"), 2000);
        assert!(logs(&events)[0].contains("backing off until epoch 5600"));

        // the board reboots (rollback) and reconnects: a FRESH engine,
        // same shared backoff map
        let mut conn2 = OtaEngine::with_backoff(params(4, 2), release.clone(), backoff.clone());
        conn2.on_connect();
        let events = conn2.on_hello(&hello("old", None), 3000);
        assert!(sends(&events).is_empty(), "no re-offer within backoff");
        assert!(logs(&events)[0].contains("backing off"));

        // after the window passes, the fresh connection offers again
        let events = conn2.on_hello(&hello("old", None), 5600);
        assert!(sends(&events)[0].contains("\"offer\""));

        // a `done` on a later connection clears the shared state too
        let mut conn3 = OtaEngine::with_backoff(params(4, 2), release.clone(), backoff.clone());
        conn3.on_hello(&hello("old", None), 6000);
        conn3.on_status(StatusResult::Done, None, 6100);
        let mut conn4 = OtaEngine::with_backoff(params(4, 2), release, backoff);
        let events = conn4.on_hello(&hello("older-than-before", None), 6200);
        // no backoff debris: offered (falling through the whole ladder)
        assert!(sends(&events).iter().any(|s| s.contains("\"offer\"")));
    }

    #[test]
    fn done_status_ends_the_transfer_and_clears_backoff() {
        let mut eng = engine_auto(b"0123456789");
        eng.on_hello(&hello("old", None), 1000);
        let events = eng.on_status(StatusResult::Done, None, 2000);
        assert_eq!(logs(&events).len(), 1);
        // acks after done are ignored (transfer over)
        assert!(eng.on_ack(4).is_empty());
        // the rebooted board comes back on the release build: current
        let events = eng.on_hello(&hello(REL_FW, None), 3000);
        assert!(sends(&events).is_empty());
        assert_eq!(logs(&events), vec![format!("[ota] board is current on {REL_FW}")]);
    }

    // ---- identity-mismatch early warning ----

    #[test]
    fn identity_mismatch_is_loud_only_when_the_done_release_is_not_reported() {
        // the expected next build: quiet
        assert!(identity_mismatch_log(REL_FW, REL_FW).is_none());
        // the old build again (rollback / did not stick): loud
        let log = identity_mismatch_log(REL_FW, "dev-27fba66-dirty").expect("loud on mismatch");
        assert!(log.contains("IDENTITY MISMATCH"));
        assert!(log.contains(REL_FW));
        assert!(log.contains("dev-27fba66-dirty"));
        // a different-than-expected new build is equally loud: only the
        // exact release it accepted clears the expectation
        let log = identity_mismatch_log(REL_FW, "v9.9.9-gdeadbee").expect("loud on mismatch");
        assert!(log.contains("v9.9.9-gdeadbee"));
    }

    // ---- connection lifecycle ----

    #[test]
    fn awaiting_final_status_brackets_the_install_phase() {
        // the push-pause window (ticket 05): armed exactly between the
        // server sending `complete` and the board's done/rejected
        let mut eng = engine_auto(b"0123456789");
        assert!(!eng.awaiting_final_status(), "idle");
        eng.on_hello(&hello("old", None), 1000); // offer + window fill
        assert!(!eng.awaiting_final_status(), "transfer running");
        eng.on_ack(4);
        eng.on_ack(8);
        assert!(!eng.awaiting_final_status(), "all bytes sent, not all acked");
        eng.on_ack(10); // -> `complete` goes out
        assert!(eng.awaiting_final_status(), "install phase: final status pending");
        eng.on_status(StatusResult::Done, None, 2000);
        assert!(!eng.awaiting_final_status(), "done ends the pause window");
    }

    #[test]
    fn rejected_final_status_also_ends_the_pause_window() {
        // the board's commit failed: it replies rejected instead of
        // done — the pushes must resume for both outcomes
        let mut eng = engine_auto(b"0123456789");
        eng.on_hello(&hello("old", None), 1000);
        eng.on_ack(4);
        eng.on_ack(8);
        eng.on_ack(10);
        assert!(eng.awaiting_final_status());
        eng.on_status(StatusResult::Rejected, Some("flash write failed"), 2000);
        assert!(!eng.awaiting_final_status());
        // and a reconnect resets the engine entirely
        eng.on_connect();
        assert!(!eng.awaiting_final_status());
    }

    #[test]
    fn on_connect_resets_transfer_state() {
        let mut eng = engine_auto(b"0123456789");
        eng.on_hello(&hello("old", None), 1000); // chunks 0,4 in flight
        eng.on_connect(); // board dropped and reconnected without resume info
        assert!(eng.on_ack(4).is_empty(), "stale ack from the old connection");
        // a fresh hello without resume restarts cleanly from byte 0
        let events = eng.on_hello(&hello("old", None), 2000);
        assert!(sends(&events)[0].contains("\"offer\""));
        assert!(sends(&events).iter().any(|l| l.contains("\"offset\":0")));
    }
}
