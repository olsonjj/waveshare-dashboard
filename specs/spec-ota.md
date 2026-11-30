# Spec: OTA firmware updates — GitHub-built, socket-served

**Status:** Draft — not started
**Date:** 2026-11-28
**Branch:** `feat/ota`
**Extends:** [spec.md](spec.md) (push architecture; the single newline-JSON
contract; user stories 20–22: versioned contract, thin socket client,
**no TLS/bucketing/NVS code paths on the board**)
**Coordinate with:** [spec-settings-tab.md](spec-settings-tab.md)
(header budget — the OTA transfer indicator lives in the header),
[spec-history-tab.md](spec-history-tab.md) (contract stays additive `"v": 1`)

---

## Problem Statement

Every firmware change today means walking a laptop to the board, plugging in
USB-C, and flashing with the toolchain. The user cannot update the device
without physical access and a dev machine.

The user wants the device to download and install its own firmware. The hard
constraints come from how this repo was born: the board is a pure renderer
whose radio-quiet profile (a ~1 s Wi-Fi connect plus millisecond LAN socket
receives) is what keeps the 7" RGB panel rendering cleanly — the ghosting
investigation established that uncontrollable radio bursts corrupt the panel,
and the rearchitecture removed the board's TLS/DNS/polling paths to fix it.
An OTA mechanism must deliver megabytes over that same radio **without
reintroducing the ghosting** and without regressing the pure-renderer
architecture.

## Solution

Firmware is built by CI and hosted on GitHub; the board's own push server
delivers it over the socket it already has.

On a tagged release, CI builds the PlatformIO firmware and attaches the binary
to a GitHub Release. The Rust push server — which can do TLS freely, on the
wired side of the radio — fetches the release, verifies its SHA-256, and caches
it locally. When a board connects and reports (in a new hello line) a build
older than the cached release, the server streams the image to the board as
paced base64 chunks riding the existing newline-delimited JSON line protocol,
interleaved with the normal 1 s screen-state pushes — the dashboard stays
live throughout.

The board writes chunks to the inactive OTA slot (the existing 16 MB flash
layout already provides dual 6.25 MB app slots), verifies the image hash, and
reboots itself into the new build. The new image boots in pending-verify
state; once it has linked to the server and received a sustained clean push
stream, it marks itself valid. A new image that cannot do that is rolled back
to the previous slot by the app itself (ticket 08) — a bad or
interrupted update can never brick the board. The board gains no TLS, no DNS,
no GitHub access, and no NVS; its only new network behavior is transmitting a
hello line on the socket it already holds.

## User Stories

1. As a homeowner, I want the dashboard to update its own firmware, so that no laptop or USB cable is ever needed at the device.
2. As a homeowner, I want an update to take over the screen with a clear "Updating Firmware" view (with progress) instead of a live dashboard fighting the transfer, so that the panel never shows corruption mid-update and the update reads as intentional. *(Amended 2026-11-28 after device validation: keeping the live dashboard rendering through the transfer produced visible artifacts — the owner replaced "keep rendering normally" with "yield the screen"; the no-corruption constraint is unchanged and now applies to the update view itself.)*
3. As a homeowner, I want a failed or interrupted update to leave the board running its previous firmware, so that a flaky network or bad image never takes the dashboard down.
4. As a homeowner, I want a bad new firmware to be automatically rolled back to the previous working version, so that the board heals itself without my intervention.
5. As a homeowner, I want the update view to show progress while downloading and a "Rebooting" state just before the verified restart, so that the reboot isn't a surprise. (Amended with story 2 — the full-screen update view supersedes the original header-pill concept.)
6. As a homeowner, I want a power blip during or right after an update to leave me with a working dashboard, so that updates are safe against outages.
7. As an operator, I want firmware built reproducibly by CI on every tagged release, so that I never need a local toolchain to produce a flashable image.
8. As an operator, I want releases hosted on GitHub as the single source of truth for firmware versions, so that version history is public and durable.
9. As an operator, I want the server to download and verify (SHA-256) the release binary once and cache it locally, so that reconnecting boards don't re-fetch from GitHub and boards are only ever offered verified images.
10. As an operator, I want to configure whether updates are offered automatically or logged only, so that I control when the device changes its own firmware.
11. As an operator, I want the board's Wi-Fi and server credentials injected into CI as repository secrets, so that the released binary carries working credentials without secrets ever being committed.
12. As an operator, I want update progress, completion, and failures visible in the server log, so that I can see what the device did without standing next to it.
13. As an operator, I want the server to stop re-offering a version the board has rejected (with backoff), so that a poison image can't create an offer/flash/reject loop.
14. As an operator, I want a mid-transfer disconnect to resume from the received offset within the same board session, so that flaky LAN links don't restart multi-minute transfers from byte zero.
15. As a developer, I want every build to embed a release identity (tag + git SHA) that the board reports on connect, so that version comparison is exact — no semver parsing anywhere.
16. As a developer, I want OTA messages to be additive, versioned extensions of the existing `"v": 1` line contract, so that older boards (which never transmit a hello) are simply never offered an update and existing screen-state behavior is untouched.
17. As a developer, I want the board to gain no TLS, DNS, GitHub, or NVS code paths for updates, so that the radio-quiet pure-renderer guarantees (spec.md story 22) cannot regress.
18. As a developer, I want firmware bytes carried as base64 chunks inside the existing JSON line format, so that the board's byte-wise line parser stays untouched and the protocol has exactly one wire format.
19. As a developer, I want the server's update decisions (version compare, offer gating, chunk scheduling, resume, reject backoff) in a pure, transport-injected server module, so that they are unit-tested without hardware, the GitHub API, or a socket.
20. As a developer, I want the board's OTA receiver to be a pure state machine with the flash-writer and reboot behind an injected interface, so that it is host-tested in a native Unity harness (reviving the retired bucket-logic harness pattern).
21. As a developer, I want transfer pacing (chunk size and ack window) tunable from the server config, so that the radio duty cycle can be tuned against the ghosting threshold without reflashing the board.
22. As a developer, I want the board to reboot only after a complete, hash-verified image, so that a truncated or corrupted transfer never causes a reboot.
23. As a developer, I want the new image to mark itself valid only after linking to the server and receiving a sustained clean push stream, so that rollback semantics have a real self-test behind them.
24. As a developer, I want the 1 s screen-state pushes to continue interleaved with OTA chunks on the same socket, so that the dashboard contract holds during an update and no second connection exists.
25. As a developer, I want update state kept in RAM only on the board, so that the no-NVS invariant stays intact (a reboot mid-transfer restarts from byte zero next session).

## Implementation Decisions

- **Partition table: unchanged.** The board's existing 16 MB layout already
  provides `otadata` plus two 6.25 MB OTA app slots — no partition change, no
  erase-flash, and boards running the current push firmware can receive their
  first OTA update immediately.
- **Rollback: app-driven on the prebuilt stack, LABEL-MARKER design
  (ticket 09, superseding ticket 08's PENDING-arming).** History, in
  three dated acts: the 2026-11-28 spec assumed the prebuilt
  bootloader's rollback worked; the 2026-11-29 drill proved it never
  ran (installs write state VALID; an un-bootable image re-booted on
  every reset); ticket 08's fix armed the fresh otadata entry as
  PENDING_VERIFY — and the drill re-run proved THAT design wrong too:
  the same-day controlled loader experiments (esptool-written otadata,
  boot log as oracle) settled the bootloader's actual gate. The
  empirical fact table (E1/E2a/E2b/E2c):

  | otadata entry | boots? | evidence |
  |---|---|---|
  | seq/VALID | yes | E1 (seq1), E2a (seq2 — mapped slot booted) |
  | seq/PENDING_VERIFY | **NO** | E2b — well-formed entry rejected, fallback |
  | seq/VALID + corrupted CRC | **NO** | E2c — the CRC gate is real and enforced |
  | seq/INVALID or ABORTED | no | drill debris + the disassembly agreement |
  | seq/UNDEFINED (0xffffffff) | yes | first drill's debris booted stably |

  Ticket 09 therefore keeps the entry in the ONE state the loader
  provably boots (VALID — the core's own install semantics), and moves
  the entire validation lifecycle into the label region the loader
  never reads: label[0] = a **pending marker** (0xA5)
  "installed but not yet self-validated", label[1] = the boot-attempt
  count (0xff − n encoding). The self-check policy is unchanged (link
  + sustained clean stream → clear the marker = committed); a failed
  or hung image is made unbootable by **deliberately corrupting the
  entry's stored CRC at the attempt threshold (2 boots) or the 10-min
  give-up** — the empirically-confirmed rejection gate — and rebooting;
  the previous slot boots. **Self-healing otadata:** a fallback boot
  with an unusable otadata triggers ESP-IDF's adopt-write — a fresh
  seq1/VALID entry for the partition that just booted (observed end
  to end: pristine otadata → boot → seq1/VALID). After every rollback
  the otadata is rebuilt automatically; no cleanup logic exists or is
  needed. **Sticky-debris lesson (added 2026-11-29, drill re-run in
  docs/drill-2026-11-29-logged-take.md):** the adopt-write rebuild
  PRESERVES the label bytes of the rebuilt entry — flash cannot
  restore 1-bits short of a sector erase — so an exhausted marker
  (attempts = max) from a previous install lifetime survives rollback,
  self-heal, and even a later install's own entry write, making every
  subsequent install to that slot insta-rollback on boot 1. The
  installer therefore RE-ARMS over pre-marked entries (fresh marker,
  attempts 0) instead of refusing — `arm_pending` + `write_entry`'s
  own per-entry sector erase is the physical reset; pinned by
  `test_arm_over_stale_exhausted_marker_rearms_fresh`. Power-loss
  windows of the label write are fail-safe by the
  same arithmetic: the entry either carries the marker (rollback
  machinery armed), or doesn't (that install has pre-fix semantics —
  it boots, just without rollback safety — loud in the log). The
  entry layout (seq, label region, state, seq-CRC) and the CRC formula
  stay as pinned by the native tests against the live otadata capture;
  the version pin (core + package path) is unchanged. No bootloader
  rebuild; no ESP-IDF migration.
- **Who fetches what:** CI (GitHub Actions) builds on tag and attaches the
  binary to the GitHub Release. The server fetches/verifies/caches it. The
  board only ever sees its own push socket. The board pulling from GitHub
  directly was considered and **rejected** — it would require TLS + CA bundle
  + DNS + redirect handling on the radio side, precisely the code class the
  rearchitecture removed.
- **Wire format: base64 chunks in JSON lines.** ~2 KB binary chunks so a
  chunk line (base64 + framing) fits the board's existing 4096-byte line
  buffer. No binary mode switch exists; the +33% bytes are irrelevant on a
  deliberately paced LAN transfer where airtime is dominated by pacing, not
  payload.
- **The socket becomes bidirectional** — the board's first-ever transmit is
  a hello line sent immediately after connect. The server treats a
  connection that sends no hello within a grace window as a legacy board and
  never offers it an update.

  Wire shapes (decision sketch of the contract extension):

  ```
  board → server:  {"v":1,"hello":{"fw":"<tag-gsha>","ota_resume":{"fw":"<tag-gsha>","offset":N}}}
  server → board: {"v":1,"ota":{"op":"offer","fw":"<tag-gsha>","size":N,"sha256":"<hex>"}}
  server → board: {"v":1,"ota":{"op":"chunk","offset":N,"b64":"..."}}
  server → board: {"v":1,"ota":{"op":"complete"}}
  board → server: {"v":1,"ota_ack":{"offset":N}}
  board → server: {"v":1,"ota_status":{"result":"accepted|rejected|done","detail":"..."}}
  ```

- **Flow control / pacing:** the server keeps a small window of chunks in
  flight and sends more only as acks arrive; window size and chunk size come
  from server config. This puts radio duty under server control — the same
  machine that owns the ghosting budget.
- **Self-validation policy:** the new image marks itself valid only after the
  push socket is linked **and** a sustained clean stream has been received
  (on the order of a minute). Failure paths, both app-driven (ticket 08
  policy, ticket-09 invalidation mechanics):
  - **Never validating (linked-but-broken, or can't link):** after a bounded
    give-up window (~10 minutes, `OTA_SELFCHECK_GIVEUP_MS` — generous over
    the healthy path's boot + Wi-Fi + 60 s window, absorbing reconnect
    cycles), the board deliberately CORRUPTS the active entry's stored CRC
    (the empirically-confirmed rejection gate — no state byte is touched)
    and reboots to the previous slot.
  - **Hung image (never reaches the self-check):** every pending-marker boot
    increments a boot-attempt counter — a byte in the otadata entry's
    otherwise-unused label region, raw flash (NOT NVS; it survives every
    reset kind, which is the point) — and the second still-pending boot
    corrupts the entry CRC and reboots to the previous slot. A manual
    power-cycle and the WDT reset (ticket 07) both land here.
  - **Safe-bias trade-off, recorded honestly:** an owner power-cycle of a
    healthy-but-not-yet-validated image inside the window also trips the
    counter — the board rolls back a possibly-good image rather than keep
    booting a possibly-bad one. Deliberately safe: the server re-offers and
    the update simply runs again.
- **Reject handling:** a board's `rejected` status (e.g. hash mismatch, slot
  error) puts the version on a server-side backoff list so the same image
  isn't immediately re-offered.
- **Transfer-inactivity abort (added 2026-11-30, ticket 06):** a staged
  transfer that goes `OTA_TRANSFER_STALL_MS` (3 minutes) without a
  successfully stored chunk is aborted by the receiver — the PSRAM staging
  freed, the RAM resume state dropped, and the update view falls back to the
  live dashboard on the same pump tick (the incident it answers: a server
  kill mid-transfer left the view frozen at 2% indefinitely — the 1 s screen
  stream kept every other watchdog fed (they prove link liveness, not
  transfer progress), so only a power-cycle recovered it; the same-day
  server-restart incident behaved identically). The decision is pure — last-
  chunk age in, abort out — living where the transfer state lives, stamped at
  the push tick's granularity and pumped from `push_client_tick` exactly like
  the selfcheck pump; the wiring layer logs `transfer stalled — aborted,
  dashboard restored` off the pump's return value. Three minutes absorbs the
  full reconnect ladder (the 15 s staleness watchdog + 10 s socket retries +
  10 s connect timeout, plus the 15/45/120 s early Wi-Fi backoff steps — a
  mid-transfer Wi-Fi blip reconnected in any of those keeps its transfer) and
  any slow ack window; beyond it the peer is gone, not reconnecting, and a
  staged partial for a release no server will serve again only pins ~2 MB of
  PSRAM and the screen. A chunk REJECT is not progress: only a successfully
  stored chunk (or a fresh offer) re-arms the clock, so a peer stuck sending
  garbage still stalls out. After an abort the next hello carries no
  `ota_resume` (RAM-only resume, by design) — the server's re-offer starts
  fresh from byte 0; meanwhile the board rejects the dead transfer's
  remaining chunks with `no transfer in progress`, which ends that transfer
  server-side and arms the session backoff, so the re-offer arrives after
  backoff. No server-side companion is required (the server already declines
  a different-release resume correctly).
- **Reboot is device-initiated only**, after full verification; the server
  never issues a reboot command.
- **Gating config:** a new OTA section in the server config — enabled, auto
  (offer automatically when a board reports an older build; default, since
  hands-off updates are the point) or log-only.
- **Server module structure:** a new pure module owns update decision logic
  (version compare, gating, chunk scheduling, resume, backoff) with all I/O
  (GitHub fetch, socket writes) injected; the release cache lands next to the
  existing SQLite data directory.
- **CI secrets:** the firmware's `secrets.h` (Wi-Fi + server address) is
  generated in CI from repository secrets at build time; it is never committed.
- **Board UI (amended 2026-11-28 after device validation):** during a transfer the dashboard yields to a full-screen "Updating Firmware: <fw>" view — the title carries the incoming release identity, plus progress percent and a "Rebooting" state for the ~3 s before the verified restart. The 1 s screen-state lines keep arriving and parsing (they feed the staleness watchdog) but are not applied to the UI during a transfer; the live dashboard resumes on the new image's boot. A reject ends the view and restores the dashboard. Rationale: the owner's live-run showed render artifacts when per-second LVGL redraws competed with radio + flash-write bursts; a static update view removes the render pressure and reads as intentional. The header UPDATE pill and its NETWORK LOST dominance logic are retired with this change. Pacing (`ack_window`) remains the second lever: the update view must itself render cleanly — the step-7 zero-artifacts gate still applies. *(Superseded in part by the 2026-11-29 "PSRAM-staged install" decision below: device validation showed the flash-write bursts could not be paced away — only moved.)*
- **Firmware identity on screen (added 2026-11-28):** a tiny firmware-identity label (the embedded `<tag>-g<sha>` / `dev-<sha>` string) sits in the bottom-right corner of the dashboard, so an owner can read at a glance which build a board is running without the serial console.
- **PSRAM-staged install (added 2026-11-29 after owner device validation):** OTA transfers stop touching flash until the very end. The receiver's injected sink is a staging buffer (PSRAM on the board, ~5.8 MB free with the dashboard live per the §8 telemetry; a 1 MB headroom margin keeps LVGL rendering through the transfer) — chunks accumulate there, hashing as they go, and only after `complete` + SHA-256 verification does ONE commit pass write the whole buffer to the inactive slot (`Update.begin` + write-all + `end(true)`; the core's own magic/hash validation stays as defense in depth). A commit failure rejects with NO reboot — nothing was committed, so the running firmware stays the bootable one. Capacity is guarded at begin, never after a transfer: an offer larger than the sink can hold (the smaller of PSRAM-free-minus-margin and the OTA slot) is rejected up front with its own outcome. Why: the owner's validation produced IDENTICAL continuous tear bands at `ack_window` 4, 2, and 1 — every chunk's `Update.write()` triggers a ~45 ms sector erase on the shared Octal-SPI bus, starving the 60 Hz panel scanout; ~950 chunks ≈ 40+ s of erases smeared across the transfer. Pacing cannot change the erase count; only moving the writes can. The transfer phase is now radio-receive-only (low duty, already paced); the install phase is short, expected, and invisible: the view switches to a new "Installing..." state (rendered first — the 1 Hz coalesce needs a beat), then the panel goes dark (backlight off via the board lib's CH422G-backed driver; a full-screen black overlay is the fallback) for the commit's ~40-60 s, then the reboot restores the screen. Because that pass blocks the board's single data task, the server pauses that connection's 1 s screen pushes between its `complete` and the board's `done`/`rejected` (bounded at a 5-minute timeout — a safe multiple of the worst-case install; the screen lines are useless behind the update view anyway). Purely server push-loop behavior — the protocol and wire shapes are unchanged. OTA state stays RAM-only as before: the PSRAM buffer included, a reboot mid-install discards everything and the next session restarts from byte zero.
- **Exact-match versioning:** the board reports its embedded build identity;
  the server compares strings. No ordering logic, no semver.

## Testing Decisions

**What makes a good test**: external behavior only — feed inputs a peer
would send, assert the lines/state a peer would observe. No tests reach into
module internals, no test touches hardware.

**Seams** (confirmed with the user 2026-11-28):

1. **The push contract, extended** — the existing single seam. OTA lines are
   additive to `"v": 1`; both sides must tolerate unknown fields, and a
   hello-less connection must behave exactly like today.
2. **Server: pure OTA decision module** — prior art is the pure bucket
   accumulator (the repo's canonical "host-testable pure module"). All
   decision logic is transport-injected and tested with plain `cargo test`:
   version compare, offer/decline (including hello-less legacy boards),
   chunk scheduling under an ack window, resume-from-offset, reject backoff,
   complete/abort transitions, and gating (auto vs log-only).
3. **Board: pure OTA receiver state machine** — the staging sink, hash
   verify, mark-valid, and reboot live behind an injected interface; the
   state machine compiles for the host. Prior art is the retired native
   Unity harness that once tested the bucket logic (`pio test -e native`).
   Cases: in-order chunk staging (zero flash I/O before a verified
   complete), commit exactly once on success, hash mismatch → no
   commit + reject + no reboot, commit failure → reject + no reboot,
   capacity-oversize offers rejected up front, resume-from-offset
   against the staged buffer, offset reporting after in-session
   reconnect, pending-verify → mark-valid transition.
4. **Board: pure otadata module (ticket 08)** — the reverse-engineered
   otadata entry layout, its CRC formula, the active-entry selection,
   and the boot-attempt counter live in a pure module (`ota_otadata`)
   tested by the same native Unity harness **against the live-captured
   otadata fixture** (the 0x2000-byte flash dump from the 2026-11-29
   drill). Cases: the CRC formula reproduces both live entries' stored
   CRCs; the CRC covers the seq only, so a state/counter patch keeps
   the entry bootloader-valid; both live entries parse (seq=3/VALID,
   seq=2/VALID); an INVALID-marked entry loses the active scan to the
   previous one (the whole fallback in one decision); broken-CRC and
   erased entries are rejected; the seq wraparound selects the newer
   entry; counter set/decode round-trips. The give-up window is a
   pure decision in `ota_selfcheck`, and so is ticket 06's
   transfer-inactivity abort in `ota_receiver` (idle pump is a no-op;
   the boundary aborts exactly at `OTA_TRANSFER_STALL_MS`, terminal
   cleanup, a stored chunk re-arms the clock across any reconnect
   ladder, a rejected chunk does not, a post-abort re-offer starts
   fresh, and the clock survives millis() wraparound). The board glue around these
   (esp_partition read/erase/write, the IDF mark-valid/invalid calls)
   stays thin and is covered by docs/OTA_VALIDATION.md's runbook.
   The integration suite additionally pins the server's install-phase
   push pause: screen pushes stop between `complete` and `done`/
   `rejected` and resume after (bounded at the 5-minute timeout, which
   is code-reviewed rather than tested — 300 s is not worth a CI minute).

**Integration tests**: the existing socket integration test is extended with
a fake board: connect + hello, offer/chunk/ack exchange, assert the exact
line sequence, assert screen-state lines continue interleaved during the
transfer, and assert a legacy (silent) connection receives zero OTA lines.

**Device verification (manual, not unit tests)** — same discipline as the
history tab's device-verified flow:
- Pacing vs ghosting: run the panel-glitch watcher tools during a real
  transfer; tune chunk size/window until a full download is clean. This is
  the gate for enabling auto mode.
- Rollback drill: install a deliberately broken image via OTA and confirm the
  board rolls back to the previous slot.
- Update-over-live-stream: confirm the dashboard keeps rendering through a
  complete update.

## Out of Scope

- The board pulling from GitHub (or anywhere else) directly — rejected by
  design.
- TLS or authentication on the LAN push socket (trusted LAN, unchanged).
- Signed images, Secure Boot v2, flash encryption, and the anti-rollback
  eFuse security counter — a future hardening spec.
- Delta or compressed update images (full binary, base64).
- Multiple boards, staged rollouts, or update scheduling (e.g. only at
  night) — pacing is the safety mechanism, not the clock.
- NVS persistence of OTA state on the board (RAM-only, by design). The one
  raw-flash exception (ticket 08) is the boot-attempt counter byte inside
  the otadata entry's unused label region — flash content the update
  lifecycle must read/write anyway, deliberately NOT NVS (no library, no
  namespace, no `nvs` partition), chosen because it must survive every
  reset kind for the boot-count rollback to work.
- A settings-tab UI for OTA — the server config file is the control surface.
- Semver or ordered version comparison — exact string match only.
- Building anything other than the board firmware in CI.

## Further Notes

- **Radio budget** (spec.md Further Notes applies verbatim): the board's
  airtime stays "connect + receives on one LAN socket" — an OTA transfer is
  just a long, paced run of the same millisecond receives already proven
  clean. The pacing experiment, not the payload size, is the open risk.
- **Why the socket and not a URL pull**: user story 22 of spec.md bans TLS
  code paths on the board; a GitHub pull needs a TLS client + CA bundle +
  redirect handling on the radio side. Streaming through the server also
  keeps chunk cadence under the server's control — the same machine that
  owns the ghosting budget — and keeps all decision logic in testable Rust.
- **Bootloader rollback was assumed enabled on 2026-11-28 and DISPROVED
  live on 2026-11-29**: the installed core's prebuilt bootloader honors
  INVALID/ABORTED otadata states in its slot selection (verified by
  disassembling `bootloader_common_ota_select_valid` in the installed
  `bootloader_qio_80m.elf`), but the app-side install path writes state
  VALID at install time, so nothing ever reached the rollback. Ticket 08
  drives the lifecycle app-side; no bootloader rebuild is needed.
- **CI secrets caveat**: credentials baked into a release binary live in
  GitHub Actions; keep them out of build logs, and remember the release
  artifact is only as private as the repo.
- **First-session update**: the very first OTA offering will arrive over a
  manually-flashed build — the manual flash workflow (`just fw-flash`) is
  not retired, just demoted to the bootstrap/failure path.
- **Residual risks (recorded honestly, not fixed):**
  - **Validate-then-hang loop (ticket 07, out of scope per the ticket):**
    an image that passes self-validation (links, 60 s clean stream — the
    marker clears, the otadata entry lands VALID) and *then* hangs will
    be reset by the ticket-07 task WDT into **itself forever** (~2 min
    cadence): the bootloader only rolls back un-validated images, and
    ticket 08's boot-attempt counter only increments on pending-marker
    boots (the "Hung image" bullet in the rollback section) — a
    validated image owns no rollback mechanism. Breaking that loop needs
    boot-count logic for validated images or the anti-rollback hardware
    counters (Secure Boot territory, also out of scope, listed above).
    The self-validation gate (linked socket + sustained clean stream,
    ota_selfcheck.h) is the mitigation-of-record: a hung-at-boot image
    can never reach it, so the common bad-image shape stays covered by
    the ticket-08/09 rollback; only "validated in one boot, wedged in a
    later one" slips through, for now by design.
