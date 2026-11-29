# OTA validation runbook — first end-to-end update (ticket 03)

The on-hardware acceptance pass for [specs/spec-ota.md](../specs/spec-ota.md).
Every step below lists its **prerequisites** and the **expected
observations** that make it a pass. Server-side decisions, the receiver
state machine, the wire shapes, pacing, resume, and backoff are already
covered by the host test suites (`just test`, `just test-fw`); this
document covers what only the hardware can prove: real flash writes,
the real bootloader rollback, the real radio under pacing, and the real
panel under a live transfer.

## Ground rules

- The board **never polls and never fetches**: every byte arrives on
  the push socket it already holds. If any step seems to need a board-
  side URL pull or a second connection, something is wrong — stop.
- The board's OTA state is **RAM-only**. Power-cycling mid-transfer
  discards the transfer (the next session starts from byte zero);
  in-session socket drops resume from the reported offset.
- The server **never commands a reboot**. The board reboots itself,
  only after a complete, hash-verified image.
- Watch two logs throughout: the server console (`just run` output) and
  the board serial console (`just fw-monitor`, 921600 baud). Every
  server OTA decision logs an `[ota] …` line; the board logs
  `[fw] <identity>` at boot and `[ota] …` lines during a transfer.

## The exact `[ota]` config for these tests

Add to `server/config.toml` (see `server/config.example.toml`):

```toml
[ota]
enabled = true
mode = "auto"                            # "log-only" to disable offering
repo = "olsonjj/waveshare-dashboard"     # unused when the cache is seeded by hand
tag = "v1.2.3"                          # MUST equal the seeded cache's tag
asset = "firmware.bin"
chunk_size = 2048                        # max: the board's OTA_CHUNK_BINARY_MAX
ack_window = 4                           # chunks in flight — the pacing knob
backoff_s = 3600
```

For the local seeding path below the release never comes from GitHub:
the cache beside the SQLite db is the same format the fetcher writes,
and the server re-verifies the cached bytes' SHA-256 against the
sidecar on every load (`server/src/releases.rs`). A corrupt or
mismatched cache is refused, not served.

## Cache format (for reference / manual seeding)

Directory: `server/data/ota/` (beside `data/solar.db`), two files:

- `<tag>.bin` — the firmware image bytes
- `<tag>.json` — the sidecar: `{"fw":"<tag>-g<sha7>","sha256":"<hex-of-bin>"}`

`fw` must be **exactly** what the image reports in its hello: the
`pre_build_version.py` identity `<FW_VERSION>-g<short-sha>` composed at
build time. `just ota-seed <tag>` writes both files from a locally
built image and refuses a dirty tree (a dirty build's identity carries
`-dirty` and would never exact-match — the server would re-offer
forever).

## Step 0 — prerequisites

- Server host and board on the same LAN; `server/config.toml` present
  and correct (Envoy section can even point at a dead host for these
  tests — the push stream serves cached state).
- Board flashes over USB-C at least once (`just fw-flash`); after that
  this validation should need no cable.
- Serial console attached for board-side observations.

## Step 1 — seed the server release cache for a local test

1. Pick the release commit and check it out with a **clean tree**
   (commit or stash anything first).

2. Seed the cache — the recipe builds the image itself, with the tag
   baked in, so the sidecar's identity can never drift from the bytes
   in the `.bin`:

   ```sh
   just ota-seed v1.2.3
   ```

   Expected output: `building firmware with FW_VERSION=v1.2.3 (pio
   run)...` then `seeded server/data/ota/v1.2.3.bin + sidecar
   (identity v1.2.3-g<sha7>) …`. (Optionally confirm the identity in
   the generated `firmware/include/fw_version.h`.) A dirty tree is
   refused: a dirty build's identity carries `-dirty` and would never
   exact-match the release — the server would re-offer it forever.

3. Set `tag = "v1.2.3"` in the `[ota]` section and start the server.

**Expected observations:** `[ota] verified release v1.2.3-g<sha7> ready
(sha256 …, … bytes, cache, mode auto)` on the server console. If the
tag is wrong or the sidecar hash does not match the bytes, the server
refuses the cache and (with `repo`/`tag` pointing at a real release)
re-fetches — or logs the fetch failure and serves **no** OTA.

## Step 2 — flash an old-build board and update it over the air

1. Build an image that is *updateable*: any local build **without**
   `FW_VERSION` gets a `dev-<sha>` identity, which never matches the
   release — flash it with `just fw-flash`.
2. Board boots, links, sends its hello.
3. **Expected observations, board console:** `[fw] dev-<sha>…`, then
   during the transfer: `[ota] offer accepted`, then QUIET while the
   chunks flow (the receiver logs accepts, verifies and rejects — never
   per-chunk progress), then `[ota] image verified — requesting
   reboot`, then `[ota] verified — reboot pending (status first, then
   restart)`, and ~3 s later `[ota] rebooting into the new image`.
4. **Server console:** `[ota] offering v1.2.3-g<sha7> to board on
   dev-<sha>…` at the offer, then the transfer is quiet until the
   board's `accepted` status (the pacing itself is ack-driven, not
   logged per chunk), then `[ota] board accepted the update offer`, and
   after the verify `[ota] board reports the update done — expecting
   it to reboot into the new build`.
5. **On screen:** the `UPDATE` pill appears right of the HISTORY tab
   while chunks flow (see step 5), the screen keeps rendering, then
   the pill reads `REBOOTING` for ~3 s and the board restarts.
6. The board comes back up on `v1.2.3-g<sha7>`: its new hello reports
   it, and the server logs `[ota] board is current on v1.2.3-g<sha7>` —
   **no second offer**. The boot log shows
   `[ota] booted in PENDING_VERIFY — …` and about a minute later
   `[ota] image self-validated — marked valid (rollback cancelled)`.
   (The reboot runs on the next ~100 ms tick after the `done` status
   line has gone out — plus the 3 s `REBOOTING` notice — so the server
   learns the update finished and can arm the identity-mismatch
   expectation before the restart.)

A full 2 MB-ish image at 2048-byte chunks × window 4 takes a few
minutes; the duration itself is the conservative pacing, not a defect.

## Step 3 — the broken-image rollback drill

Purpose: prove a bad image cannot brick the board (the bootloader's
pending-verify rollback, spec user story 4).

1. Build a deliberately non-booting image: temporarily make `setup()`
   in `firmware/src/main.cpp` end in `while (true) { delay(1000); }`
   right after `Serial.begin(...)` — before Wi-Fi, before LVGL — so it
   never links, never renders, and never marks itself valid. Commit
   the scratch patch (the seeding recipe refuses a dirty tree and
   builds from the committed tree), then seed with a distinct tag:

   ```sh
   git commit -am "scratch: broken-image drill"
   just ota-seed brokenx
   ```

   (or seed by hand per the cache format above).

2. Set `tag = "brokenx"`, restart the server, power-cycle the board
   (its running image is still valid, so it just links and reports its
   current build) — the server offers `brokenx` and the board takes it
   and reboots, exactly as in step 2.
3. **Expected observations:** the board reboots into the broken image:
   the screen stays dark, the serial console shows the boot log and
   nothing after it — no Wi-Fi, no hello, `[ota] booted in
   PENDING_VERIFY` is the last OTA line. The server sees silence.
4. Power-cycle the board once more. **Expected observation:** the
   bootloader rolls back — the serial log shows the *previous* build's
   `[fw]` identity, the dashboard comes up rendering, and its hello
   reports the old build. The server logs the early warning:
   `[ota] IDENTITY MISMATCH: the board reported done for brokenx-g…
   but its hello now says …`.
5. **Stop the loop before power-cycling again:** while the board is
   up, either delete `server/data/ota/brokenx.*` and restart the
   server, or set `mode = "log-only"`. Otherwise the server — release
   still cached, no rejection was ever received — will offer `brokenx`
   again (this exact identity-mismatch loop is what the loud log is
   for).
6. Restore `main.cpp` and re-run step 2 to leave the board healthy.

## Step 4 — the live-stream check

Purpose: prove the 1 s contract holds during a transfer (no ghosting —
the radio-budget constraint this repo was rearchitected around).

1. Re-seed a release one identity newer than the board's running build
   (any new tag + rebuild works), restart the server, and power-cycle
   the board.
2. **Watch the panel for the whole multi-minute transfer.** A pass is:
   - the clock (top-right) keeps ticking every second,
   - the chart now-line keeps moving, "Last updated" keeps refreshing,
   - no torn rows, no ghost bands, no flicker beyond the pill
     appearing,
   - the `UPDATE` pill is up for the whole transfer.
3. Optionally run the panel-glitch watcher tooling from
   `docs/GHOSTING_INVESTIGATION.md` alongside the transfer, as in the
   original experiments.
4. **If anything ghosts:** lower the pacing (`ack_window = 2`, then 1,
   and/or `chunk_size = 1024` in `server/config.toml`), restart the
   server, and repeat. Pacing is server-side precisely so this needs
   no reflash — tuning it against the ghosting threshold is ticket 04's
   pacing work.

## Step 5 — how to read the transfer indicator

- `UPDATE` (amber, right of the HISTORY tab): shown while a transfer
  is active — from the accepted offer until it ends (reject or
  complete). It is edge-driven and applied by the same 1 Hz coalesce
  timer as every other header change, so it costs no extra frames.
- `REBOOTING`: the same pill, retasked for ~3 s just before the
  verified-image restart, so the reboot is never a surprise.
- If the link is lost mid-transfer, `NETWORK LOST` wins: the OTA pill
  is suppressed while the link pill is visible (the two would overlap
  in the header's right cluster, and the outage is the more urgent
  signal). The transfer itself survives in RAM and resumes from the
  reported offset when the socket relinks — at which point the
  `UPDATE` pill reappears with it.

## What is NOT covered here (and where it is)

- CI-built releases from GitHub and the secrets workflow: ticket 04.
- Pacing auto-mode evidence (glitch watcher measurements, tuned
  window/chunk numbers): ticket 04.
- `log-only` mode: set `mode = "log-only"` and re-run step 2's start;
  the pass is the server logging `update available … (log-only mode:
  not offered)` and the board never seeing a single OTA line.
