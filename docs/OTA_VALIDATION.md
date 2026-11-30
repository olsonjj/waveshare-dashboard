# OTA validation runbook — end-to-end OTA updates

The on-hardware acceptance pass for [specs/spec-ota.md](../specs/spec-ota.md).
Steps 0–5 (ticket 03) validate the chain with a locally seeded cache;
steps 6–8 (ticket 04) cover the CI release path, the pacing experiment
that gates auto mode, and the hands-off full chain. Every step below
lists its **prerequisites** and the **expected
observations** that make it a pass. Server-side decisions, the receiver
state machine, the wire shapes, pacing, resume, and backoff are already
covered by the host test suites (`just test`, `just test-fw`); this
document covers what only the hardware can prove: real flash writes,
the real app-level rollback (ticket 08: the board drives the pending-
verify → self-check → mark-valid/invalid lifecycle itself — the
prebuilt stack's installs land VALID so its own rollback never ran),
the real radio under pacing, and the real panel under a live transfer.

## Ground rules

- The board **never polls and never fetches**: every byte arrives on
  the push socket it already holds. If any step seems to need a board-
  side URL pull or a second connection, something is wrong — stop.
- The board's OTA **transfer** state is **RAM-only**. Power-cycling
  mid-transfer discards the transfer (the next session starts from byte
  zero); in-session socket drops resume from the reported offset. The
  one deliberate exception (ticket 08): a single **boot-attempt counter
  byte inside the otadata partition's unused label region** — raw
  flash content that must survive every reset kind for the boot-count
  rollback to work. It is not NVS (no `nvs` partition, no NVS API, no
  namespace — the no-NVS invariant is about the NVS library and its
  code paths, which stay absent); it is a byte in a partition the
  update lifecycle must read and write anyway. Everything else OTA
  remains RAM-only.
- The **rollback is app-driven, label-marker design** (ticket 09,
  superseding ticket 08's PENDING-arming — the loader empirically
  rejects PENDING_VERIFY entries, see the boot evidence table in the
  spec): the entry stays loader-bootable (VALID, the core's own
  install semantics — proved live by the step-3 drill), the pending
  marker + boot counter live in the label bytes, a pending image
  commits itself by clearing the marker after linking plus a
  sustained clean stream, and a hung/failed image is made unbootable
  by corrupting its entry CRC at the attempt threshold (2 boots) or
  the 10-minute give-up — the previous slot boots, and ESP-IDF's
  adopt-write rebuilds the otadata automatically (self-healing
  rollbacks). The commit-tail marker write has **two power-loss
  windows, both fail-safe**:
  (a) power dies between `Update.end(true)` and the otadata patch — the
  entry stays VALID and that one install silently reverts to pre-fix
  semantics (it boots fine, just with no rollback safety; the
  `[ota] install armed as pending-verify (label marker)` line is what
  distinguishes the armed case); (b) power dies mid-rewrite of the otadata entry —
  the partial/erased entry fails its CRC and the previous slot boots.
  The invariant in every case: the board lands on either the new
  image with pre-fix semantics or the previous image — never a brick.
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
   per-chunk progress; the transfer phase is radio-receive-only), then
   on `complete` — after the hash verifies — `[ota] install:
   committing … B to flash (panel dark; ~1 min)` for the single commit
   pass, then `[ota] image verified — requesting reboot`, then `[ota]
   verified — reboot pending (status first, then restart)`, and ~3 s
   later `[ota] rebooting into the new image`.
4. **Server console:** `[ota] offering v1.2.3-g<sha7> to board on
   dev-<sha>…` at the offer, then the transfer is quiet until the
   board's `accepted` status (the pacing itself is ack-driven, not
   logged per chunk), then `[ota] board accepted the update offer`,
   then after the last ack — `[ota] install phase: pausing 1 s screen
   pushes until done/rejected (bounded at 300s)` (the board is about
   to block its data task for the commit; the pushes would otherwise
   kill the connection mid-install), and after the commit `[ota] board
   reports the update done — expecting it to reboot into the new
   build`.
5. **On screen:** the dashboard yields to the full-screen **update view**
   — "Updating Firmware: v1.2.3-g<sha7>" with a rising percent — for the
   whole transfer (see step 5), then "Installing..." for ~2 s, then the
   panel goes **dark for the commit's ~1 min (expected, not an
   artifact)**, then "Rebooting" for ~3 s and the board restarts. The
   live dashboard returns on the new boot.
6. The board comes back up on `v1.2.3-g<sha7>`: its new hello reports
   it, and the server logs `[ota] board is current on v1.2.3-g<sha7>` —
   **no second offer**. The commit log shows `[ota] install armed as
   pending-verify (label marker) — the next boot must self-validate or
   it rolls back` (ticket 09 — the line that makes this check real; before it, the
   prebuilt stack's install wrote state VALID at install time, and
   `[ota] booted in pending-verify` never once printed on hardware).
   The boot log then shows `[ota] booted in pending-verify (label marker) — …`,
   `[ota] pending-verify boot 1 of 2 — validates after link +
   sustained stream, or rolls back`, and about a minute later
   `[ota] image self-validated — pending marker cleared (committing
   the update)`.
   (The reboot runs on the next ~100 ms tick after the `done` status
   line has gone out — plus the 3 s `REBOOTING` notice — so the server
   learns the update finished and can arm the identity-mismatch
   expectation before the restart.)

A full 2 MB-ish image at 2048-byte chunks × window 4 takes a few
minutes; the duration itself is the conservative pacing, not a defect.

## The stranded-transfer drill (server killed mid-transfer, ticket 06)

Purpose: prove a transfer whose server VANISHES cannot hold the screen
forever. The owner hit this twice on 2026-11-29: a server restart
(tag swap) and a plain server kill, both mid-transfer — the board sat
on a frozen "Updating Firmware: …" view at 2% indefinitely and only a
manual power-cycle recovered it (the 1 s screen stream kept the
staleness watchdog fed — link liveness is not transfer progress; before
this drill's fix NOTHING watched the transfer itself).

1. Run step 2 up to the point where the update view is up and the
   percent is a few points in (a real seeded tag, `mode` as in step 2).
2. **Kill the server mid-transfer** (Ctrl-C in the server's pane — the
   owner's exact incident; do NOT let it exit cleanly at a chunk
   boundary for this drill, a kill is the point).
3. **Expected, pre-fix behavior (for contrast — this is the bug):** the
   view freezes at the last percent forever. The board's console goes
   quiet; the staleness watchdog stays fed or reconnects into the void,
   but nothing ever ends the transfer. Recovery took a power-cycle.
4. **Expected with the fix, within `OTA_TRANSFER_STALL_MS` (3 min) of
   the last stored chunk** the board logs

   `[ota] transfer stalled — aborted, dashboard restored`

   and the update view is GONE the same pump tick — back to the live
   dashboard (the stalled incident's exact symptom was that the view
   lingered). The board now behaves like any idle board: the transfer's
   RAM state is gone (PSRAM staging freed), the next hello carries no
   `ota_resume`. With the server still down the dashboard just sits on
   its last data, rendering normally.
5. Restart the server. When the reconnect ladder lands (~seconds per
   the 10 s socket retries), the server re-offers the same release and
   the transfer runs AGAIN from byte 0 (the RAM-only resume design's
   honest cost — an aborted partial is re-sent, not resumed) and
   completes normally per step 2. (The restart matters twice over: it
   brings the server back AND clears its session backoff — the board's
   `no transfer in progress` rejects to the dead transfer put the
   release on the server's 1-hour session backoff otherwise.)

**Variant worth one run (the reconnect case, which must NOT trigger the
abort):** instead of killing the server, RESTART it mid-transfer (same
release in the cache; a restart takes seconds, far inside the 3 min
window). Expected: the board's staleness watchdog reconnects within its
own 15 s, the hello still carries `ota_resume` at the received offset,
the server continues from that offset, ONE transfer completes — no
"transfer stalled" line, no restart-from-zero. The 3 min window exists
precisely so this ladder never fires it.

## Step 3 — the broken-image rollback drill

Purpose: prove a bad image cannot brick the board (the app-level
rollback, spec user story 4 — amended for ticket 08 after the live
2026-11-29 run showed the prebuilt stack's own rollback inert: installs
land state VALID, so the old drill's "power-cycle and the bootloader
rolls back" never actually worked; the board re-booted the poison
image on every reset).

1. Build a deliberately broken image: temporarily make `setup()` in
   `firmware/src/main.cpp` end in `while (true) { delay(1000); }`
   **immediately after the `push_client_init();` line inside the
   `#ifndef DBG1_NO_WIFI` block** — i.e. AFTER `ota_board_init()` has
   run (so the boot-attempt counter gets a chance to count this boot —
   an image that hangs earlier than that call cannot be counted by
   it; see the scope note below) and before Wi-Fi, so it never links,
   never renders, and never marks itself valid. Commit the scratch
   patch (the seeding recipe refuses a dirty tree and builds from the
   committed tree), then seed with a distinct tag:

   ```sh
   git commit -am "scratch: broken-image drill"
   just ota-seed brokenx
   ```

   (or seed by hand per the cache format above).

   **Scope note:** recovery is boot-count based, and the counter is
   incremented inside `ota_board_init()` — an image that crashes or
   hangs BEFORE that call (early boot, board init, LVGL init) is
   beyond what the app can count; such an image stays on the board
   until the next good update is installed over it by hand
   (`just fw-flash`). The drill deliberately hangs AFTER the OTA init
   because the ticket's target is the hung-after-boot case. (Ticket
   07's watchdog does not change this boundary — it only automates
   the resets an owner would otherwise power-cycle by hand.)

2. Set `tag = "brokenx"`, restart the server, power-cycle the board
   (its running image is still valid, so it just links and reports its
   current build) — the server offers `brokenx` and the board takes it
   and reboots, exactly as in step 2. The board's commit log ends with
   `[ota] install armed as pending-verify (label marker) — the next
   boot must self-validate or it rolls back`.

3. **First boot of the poison image — expected observations:** the
   serial console shows the boot log through `[ota] booted in
   pending-verify (label marker) — …` and `[ota] pending-verify boot 1
   of 2 — validates after link + sustained stream, or rolls back`,
   then the scratch hang loop starts and NOTHING follows — no Wi-Fi,
   no hello, no self-validation. The screen stays dark. The server
   sees silence. (These two `[ota]` lines are the drill's proof that
   the fix armed: the first-boot code paths before ticket 08 printed
   neither — the entry arrived VALID with no label marker.)

4. Power-cycle the board once (or wait for ticket 07's watchdog,
   which reaches the same place). **Second boot of the poison image —
   expected observations:** the console shows `[ota] booted in
   pending-verify (label marker) — …` and then immediately

   `[ota] 2 pending boots without validation — corrupting the entry
   CRC, rebooting to the previous slot`

   and the board restarts. **The acceptance proof:** the NEXT boot is
   the PREVIOUS build — its `[fw]` identity is the old one, the
   dashboard comes up rendering, and its hello reports the old build.
   The server logs the early warning: `[ota] IDENTITY MISMATCH: the
   board reported done for brokenx-g… but its hello now says …`.
   No USB-C was involved at any point.

5. **Stop the loop before power-cycling again:** while the board is
   up, either delete `server/data/ota/brokenx.*` and restart the
   server, or set `mode = "log-only"`. Otherwise the server — release
   still cached, no rejection was ever received — will offer `brokenx`
   again (this exact identity-mismatch loop is what the loud log is
   for).
6. Restore `main.cpp` and re-run step 2 to leave the board healthy.

**Automated recovery variant (ticket 07 — task-WDT self-reset,
PASSED ON HARDWARE 2026-11-30, twice consecutively):**
the same drill, but nobody touches the board's power: ticket 07 arms
the task watchdog as the FIRST thing in `setup()` (`[wdt] armed — task
WDT 120 s, panic on, loopTask + idle-CPU0 subscribed` right at the top
of the boot log), so a hung image resets itself — which, for a
pending-verify image, is exactly the restart that makes the loader roll
back. Expected timeline on the poison image (all hands-free):

1. Step 3 items 1–3 run as written: the board installs `brokenx`,
   reboots into pending-verify, prints the two `[ota]` lines, and then
   hangs in the scratch `while(true)`. NO serial heartbeat follows
   (`[hb]` lines stop), the screen stays dark, the feed
   (`esp_task_wdt_reset()` at the top of `loop()`) stops.
2. After `BOOT_WDT_TIMEOUT_MS` = 120 s (the hang-out of the WDT, not a
   magic number: >120 s of silence, comfortably over ticket 05's 60 s
   commit dark-minute), the TWDT times out and, with
   `trigger_panic`, panics — the serial log shows the WDT timeout
   ("Task watchdog got triggered" naming the blocked loopTask) plus
   the panic backtrace, then the reset.
   This replaces step 3's item 4 manual power-cycle.
3. The reset is the rollback trigger: the boot that follows is the
   SECOND pending boot — item 4's observations carry over unchanged
   (`[ota] 2 pending boots without validation — corrupting the entry
   CRC, rebooting to the previous slot`), so from here the recovery is
   purely ticket-08's app-level machinery and the acceptance proof is
   the next boot running the PREVIOUS `[fw]` build.
4. On that healthy next boot the console shows the new top-of-boot
   `[wdt] armed ...` line again — the marker that the watchdog armed on
   every image, not just the drill build.

**Observed 2026-11-30** (board + server consoles captured; full
sequence in `docs/drill-2026-11-30-watchdog-take.md`, poison identity
`brokenx2-wdt-gca84ecf`): the hands-free timeline ran as predicted, twice
in a row — install from the healthy `dev-17fcd98` baseline →
pending-verify boot 1 → hang (`[scratch] entering drill hang`) →
**119 s after the hang**: `E ... task_wdt: Task watchdog got triggered.
The following tasks/users did not reset the watchdog in time:` naming
`loopTask (CPU 1)`, `Aborting.`, backtrace, `Rebooting...` → pending
boot 2 → `[ota] 2 pending boots without validation — corrupting the
entry CRC, rebooting to the previous slot` → healthy
`[fw] dev-17fcd98` boot within ~2 s. Zero manual intervention; the
manual power-cycle of step 3 item 4 is retired. The second cycle also
exercised the re-arm path on a re-offer (`stale pending marker (prior
install's label debris) — re-arming a fresh window`).

Note the coverage boundary (docs/NOTES.md 2026-11-30): the WDT watches
process liveness, not rendering — this drill covers the hang case
(loop task blocked); a frozen render path with the loop still ticking
is NOT covered and stays out of scope for ticket 07.

**Variants worth one extra run each (optional):**

- **Linked-but-never-validating (the give-up window):** this is NOT
  the drill's plain hang — that loop never calls `push_client_tick()`,
  so the self-check pump never runs, the link never comes up, and
  recovery is the boot-count path (a power-cycle is still needed).
  The give-up window can only be driven by an image whose main loop
  keeps ticking `push_client_tick()` — the socket links and the
  stream flows — while validation is somehow made impossible. The
  cheapest scratch patch: make `ota_selfcheck_valid_due()` in
  `firmware/src/ota_selfcheck.cpp` `return false;` (image links,
  dashboard runs, nothing ever validates). Expected: ~10 min after
  boot (`OTA_SELFCHECK_GIVEUP_MS`) the board logs `[ota] image never
  validated in the window — corrupting the entry CRC, rebooting to the
  previous slot` and reboots to the previous slot BY ITSELF — no
  power-cycle, no watchdog, no USB.
- **Owner power-cycle inside a healthy window (the safe-bias
  trade-off, spec):** during step 2's ~60 s validation window of a GOOD
  image, power-cycle the board. Expected: the second boot reaches the
  counter check, prints `[ota] 2 pending boots without validation —
  corrupting the entry CRC, rebooting to the previous slot`, and
  rolls the possibly-good image back — one reset before validation is
  already enough. This is deliberate (the ticket's safe bias): it is
  better to re-run a possibly-good update than to keep booting a
  possibly-bad one; the server simply re-offers, the update runs again,
  and the board converges on the newer build anyway.

## Step 4 — the live-stream check

Purpose: prove the 1 s contract holds during a transfer (no ghosting —
the radio-budget constraint this repo was rearchitected around). Since
ticket 05 the update has TWO phases with different expectations:

- **Transfer phase (radio-receive-only):** the view must render CLEANLY —
  no flash is touched during the transfer anymore (the image stages in
  PSRAM), so any artifact here is radio/pacing and the levers below
  apply.
- **Install phase (deliberately dark):** on `complete` the view shows
  "Installing...", then the panel goes DARK for the commit's ~1 min
  (backlight off — the flash-erase bus contention is never rendered,
  by design), then the board reboots and the new image restores the
  screen. The dark minute is expected behavior, not an artifact window.

1. Re-seed a release one identity newer than the board's running build
   (any new tag + rebuild works), restart the server, and power-cycle
   the board.
2. **Watch the update view for the whole multi-minute transfer.** A pass is:
   - the transfer phase renders cleanly: title ("Updating Firmware:
     <release>"), percent rising, no torn rows / ghost bands / flicker
     on the view itself,
   - a link drop mid-transfer shows "Reconnecting..." and the percent
     resumes when the socket relinks (the transfer survives in RAM),
   - the live dashboard never appears mid-transfer (it returns on the
     new boot — the view owns the screen while chunks flow),
   - the install phase reads as intended: "Installing..." → ~1 dark
     minute → reboot.
3. Optionally run the panel-glitch watcher tooling from
   `docs/GHOSTING_INVESTIGATION.md` alongside the transfer, as in the
   original experiments.
4. **If anything ghosts during the TRANSFER phase:** lower the pacing
   (`ack_window = 2`, then 1, and/or `chunk_size = 1024` in
   `server/config.toml`), restart the server, and repeat. Pacing is
   server-side precisely so this needs no reflash — the full tuning
   procedure is step 7's pacing experiment, which is also the gate for
   enabling auto mode. (The per-chunk flash-write bursts that once made
   this check flaky are gone by construction — ticket 05 moved them
   into the dark install phase.)

## Step 5 — how to read the update view

While a transfer is in progress the dashboard yields to a full-screen
update view (spec-ota "Board UI", amended 2026-11-28 after the live run
showed render artifacts when the per-second dashboard competed with the
transfer):

- **"Updating Firmware: <release>"** with a rising percent: shown from
  the accepted offer until the transfer ends. The title carries the
  incoming release identity, so the operator can read what is arriving.
  Applied by the same 1 Hz coalesce timer as every other change — the
  percent label is the only thing refreshing, at most once per second.
- **"Installing..."**: the same view, retasked for the single commit
  pass at the end (ticket 05). Rendered FIRST — for ~2 s, long enough
  for the 1 Hz coalesce timer to apply + flush one frame — and then
  the panel goes dark (backlight off) for the pass's ~1 min, so the
  flash-erase bus contention is never visible. A commit failure skips
  the reboot entirely: the backlight comes back and the dashboard
  returns on the still-running firmware.
- **"Rebooting"**: the same view, retasked for ~3 s just before the
  verified-image restart (the panel is lit again — the dark minute
  ended with the commit), so the reboot is never a surprise.
- **"Reconnecting..."**: shown while the link is down mid-transfer. The
  transfer itself survives in RAM and resumes from the reported offset
  when the socket relinks.
- A **reject** ends the view and restores the live dashboard
  immediately (the board keeps running its current firmware).
- During the install's dark minute the server **pauses its 1 s screen
  pushes** (ticket 05: the board's blocked data task cannot read them;
  they resume on the board's `done`/`rejected` or a bounded 5-minute
  timeout — nothing is lost, and the lines are useless behind the view
  anyway).
- The 1 s screen-state lines keep being parsed behind the view (they
  feed the staleness watchdog) but are never applied to it; the live
  dashboard returns on the new image's boot.
- The tiny firmware-identity label in the dashboard's bottom-right
  corner always shows the running build (`<tag>-g<sha7>` or
  `dev-<sha>`), so the current version is readable without the serial
  console.

## Step 6 — the CI release path (what a tag push produces)

`.github/workflows/release.yml` runs on every tag push. **Prerequisites:**
the repository secrets below; nothing else. **Expected:** the run goes
green and the GitHub Release named `<tag>` carries a verified
`firmware.bin`. Each run:

1. Checks out the tagged commit and asserts the release identity
   composes unambiguously: the tag matches `pre_build_version.py`'s
   charset rule (`[A-Za-z0-9._+-]+`), `git rev-parse --short=7 HEAD`
   is exactly the 7-char prefix of the full sha, and the tree is
   clean (a `-dirty` identity would never exact-match and the server
   would re-offer forever). The composed identity — `<tag>-g<sha7>` —
   is byte-for-byte the convention `just ota-seed` follows locally, so
   a CI release and a locally seeded cache are interchangeable.
2. Generates `firmware/include/secrets.h` from repository secrets (the
   header is gitignored and chmod 600; values are never echoed).
3. Builds with `FW_VERSION=<tag> pio run` and asserts the generated
   `firmware/include/fw_version.h` embeds exactly `<tag>-g<sha7>`
   before anything is published.
4. Creates the GitHub Release (name = tag) and attaches the binary as
   `firmware.bin` — the `[ota]` config's `asset` name. A re-run of the
   workflow replaces the asset instead of failing.
5. Verifies the release is exactly what `server/src/releases.rs`
   requires before finishing: the asset's GitHub-published `digest`
   is `sha256:<hex>` matching the built bytes, and the release's
   `target_commitish` is the tagged commit (the release is created
   with `--target` pinned to that sha, because GitHub's default
   `target_commitish` — the default branch — would make the fetcher
   reject the release). The server refuses an asset without a digest
   — a red run means the server would refuse the release, not that a
   subtle mismatch slipped through.

**Repository secrets** (Settings → Secrets and variables → Actions,
matching the local `secrets.h` template):

| secret | value |
|---|---|
| `FW_WIFI_SSID` | the board's Wi-Fi network name |
| `FW_WIFI_PASS` | the board's Wi-Fi password |
| `FW_PUSH_SERVER_HOST` | the push server's LAN address |
| `FW_PUSH_SERVER_PORT` | optional — the server's `listen_port`; defaults to 8421 |

Remember the spec's caveat: the released binary carries these
credentials and lives on GitHub — it is only as private as the repo.

For the server to serve a CI release, `[ota]` points at the real thing:
`repo = "olsonjj/waveshare-dashboard"`, `tag = "<the pushed tag>"`,
`asset = "firmware.bin"`. On startup the server fetches the release
metadata + asset, verifies the digest, composes `<tag>-g<sha7>` from
the release's `target_commitish`, and caches both under
`server/data/ota/` — the same pair of files step 1 seeds by hand. (The
asset `digest` field is GitHub's own sha256 of the uploaded file,
published by the API shortly after upload; the workflow polls for it
so a green run guarantees the fetcher can read it.)

## Step 7 — the pacing experiment (owner-run, on hardware: the auto-mode gate)

The spec's explicit device-verification gate: **auto mode is enabled by
config only after a full TRANSFER phase with zero ghosting artifacts at
the chosen pacing**, observed with the panel-glitch watcher tooling,
with the 1 s push stream live and clean throughout. Until that evidence
exists, the config stays `mode = "log-only"`. (Ticket 05's staging moved
the per-chunk flash-erase stalls — the owner's validation showed
identical tear bands at window 4, 2, AND 1 — out of the transfer
entirely; the transfer is now radio-receive-only, and the install's
erases happen behind the deliberate dark minute, which is excluded
from the artifact window by design.)

**Prerequisites:** a board on an older build (any `dev-…` identity), a
verified release cached (step 1's seed or step 6's real fetch), and the
server's pacing at the current defaults: `chunk_size = 2048`,
`ack_window = 4`.

1. (Amended 2026-11-30, camera removed) Start the watcher on the Mac
   (from the repo root):

   ```sh
   nohup python3 firmware/tools/glitch_watch.py /dev/cu.usbmodem5B901265491 3600 > /tmp/glitch_watch.log 2>&1 &
   ```

   The **camera is gone** (physically removed; cam_watch.py retired
   with it — its last stand-down was 2026-11-18, and the 2026-11-30
   session confirmed the unit is no longer deployed). The instrument
   stack is now:

   - **Owner real-time eyeball during the transfer** — the primary
     check the camera had automated; the owner stays at the panel for
     the transfer window and the eye report is part of the run record.
   - **`glitch_watch.py` as the timestamped serial logger** — the dump
     commands are stripped from the build (workload-minimal strip;
     restoring diagnostic code paths into the very firmware whose
     radio-quietness is being certified would defeat the strip's
     rationale), so the board ignores `SNAPSHOT`/`LVSNAP`; the
     **3600 s** interval keeps any future dump outside the transfer
     window by construction and the freeze caveat below is therefore
     moot on this build.
   - **Context corroboration, recorded honestly:** the artifact class
     the camera existed to catch was identified as the esp_lcd 19070
     bounce-buffer driver bug and is FIXED in the prebuilt stack
     (`patches/esp_lcd_19070.patch`, commit c5e7382, ghost saga closed
     NOTES 2026-11-21) — the residual risk the eyeball carries is
     genuinely small, and the auto-mode sign-off remains the owner's.

2. Power-cycle the board; note the wall-clock time. The transfer starts
   on its hello.

3. **Record during the transfer:**
   - the owner's eyeball report (band/rows/torn content during the
     transfer window — there should be none; also that the update view
     renders cleanly: title/percent rising);
   - glitch_watch's serial.log: the board's `[ota] offer accepted` →
     `[ota] image verified — requesting reboot` sequence;
   - the server console: `offering …` → `board accepted the update
     offer` → `board reports the update done`, with timestamps — they
     give the transfer duration at this pacing;
   - the step-4 eyeball pass: the update view renders cleanly
     (title/percent visible, rising), no torn rows/ghost bands.

4. Keep the watchers running through the reboot and ~5 min into the new
   build — the pending-verify → `image self-validated` window is part
   of the run's evidence too (the booting image's radio pattern belongs
   to it).

5. Judge the run against the decision table, adjust
   `server/config.toml` (restart the server, power-cycle the board,
   repeat the full transfer):

   | observation | move | radio-budget rationale |
   |---|---|---|
   | zero artifacts at 2048/4 (transfer phase; install dark minute excluded) | accept as the production pacing, or optionally try `ack_window = 8` for a shorter transfer | the window is the chunks in flight before the server waits for acks — the in-flight burst is the radio duty cycle; only accept 8 if a full run stays artifact-free |
   | any artifact during the TRANSFER phase | `ack_window = 2` | halves the contiguous in-flight radio burst |
   | still any | `ack_window = 1` | stop-and-wait: the radio goes idle between single chunks — maximally conservative |
   | still any at 1 | also `chunk_size = 1024` | halves the bytes per burst (any value ≤ `OTA_CHUNK_BINARY_MAX`, 2048, works) |
   | still any at 1/1024 | stop — do not enable auto mode; correlate the eyeball observation's wall-clock with the serial log's OTA phase | radio-only artifacts at maximally conservative pacing — a finding (the erase stalls are already excluded by staging), not a tuning failure |

   Events during the dark install minute itself (e.g. a perceived
   flicker while the backlight is off) are not evidence of anything —
   the panel is deliberately unlit; the eyeball window excludes it.

6. **Sign-off:** the accepted pacing is what the `[ota]` config records
   (`chunk_size`/`ack_window`), and auto mode is switched on only on
   the run that produced a full transfer with zero ghosting artifacts
   and a clean live stream. Keep the watcher logs and event files from
   that run as the evidence record.

**Evidence — run 2026-11-30, GATE MET, production pacing accepted
(`chunk_size = 2048`, `ack_window = 2`):** the real CI-built release
`v1.3.0-g5c0d5a3` was transferred at that pacing on the live board.
Owner's eyeball during the transfer window (09:45:24–09:46:46, wall
clock): zero visual artifacts — no ghost bands, no torn rows, no wrong
rendering; the update view rendered cleanly. Serial record
(`~/.glitchwatch/serial.log`, 3,073 heartbeats logged): `[hb]` line
gaps up to ~38 s during the transfer are the documented loop-task
stretch under chunk load (NOTES 2026-11-21) — the link never dropped
(no `stream lost` between offer and commit), the WDT stayed fed (no
panic; ticket-07's watchdog was live for the whole run), and the
transfer completed at 82 s. Server console: `offering …` → `board
accepted the update offer` → `install phase: pausing 1 s screen pushes`
→ `board reports the update done`. Decision table row 1 applies:
zero artifacts at the accepted pacing — no downward move needed.

## Step 8 — the full-chain hands-off demo (tag → release → cache → board)

The spec's endgame: after the tag push, no operator action anywhere.
Run the log-only dress rehearsal first.

**Prerequisites:** step 6's repository secrets set; the board linked
once over USB (`just fw-flash` — the bootstrap path) and running an
older build; the server running at the address the CI secrets name,
with `[ota]` `repo`/`tag`/`asset` pointing at the real release and the
pacing values from step 7 (or the defaults — in which case keep
`mode = "log-only"` until step 7's evidence is in).

**Dress rehearsal (log-only):**

1. `server/config.toml`: `[ota] enabled = true`, `mode = "log-only"`,
   `repo = "olsonjj/waveshare-dashboard"`, `tag = "v1.2.3"` (the tag you
   are about to push), `asset = "firmware.bin"`.
2. Push the tag: `git tag v1.2.3 && git push origin v1.2.3`. Watch the
   Actions run: its last line should read `release v1.2.3: asset
   firmware.bin (sha256:…) at commit … — the fetcher's digest and
   identity preconditions hold`.
3. Restart the server. **Expected:** `[ota] verified release
   v1.2.3-g<sha7> ready (sha256 …, … bytes, fetched + cached, mode
   log-only)` — the image came from GitHub, not the local seed; the
   cache is `server/data/ota/v1.2.3.{bin,json}`. If step 1 seeded this
   tag, delete `server/data/ota/v1.2.3.*` first — otherwise the
   startup fetch is a cache hit and the rehearsal silently proves
   nothing about the GitHub path (the expected origin in the log line
   is `fetched + cached`; `cache` means the rehearsal did not fetch).
4. Power-cycle the board. **Expected:** the server logs `[ota] update
   available: board dev-… -> release v1.2.3-g<sha7> (log-only mode:
   not offered)` and the board never sees a single OTA line — it
   stays on its old build, dashboard live.

**The real run (auto):**

1. Set `mode = "auto"` — only once step 7's gate is met — restart the
   server, and power-cycle the board (or just let it reconnect).
2. **Expected, server console:** `[ota] offering v1.2.3-g<sha7> to
   board on dev-…` → `[ota] board accepted the update offer` →
   `[ota] board reports the update done — expecting it to reboot into
   the new build`. **Board console:** the step-2 sequence (`offer
   accepted` → `image verified — requesting reboot` → `rebooting into
   the new image`). **Screen:** the update view ("Updating Firmware:
   <release>" + percent, then "Rebooting"), then the new build boots.
3. **Expected, after the reboot:** the board's hello reports
   `v1.2.3-g<sha7>` and the server logs `[ota] board is current on
   v1.2.3-g<sha7>` (no second offer); the board console shows
   `[fw] v1.2.3-g<sha7>`, `[ota] booted in pending-verify (label marker)`,
   `[ota] pending-verify boot 1 of 2 — validates after link +
   sustained stream, or rolls back`, and about a
   minute later `[ota] image self-validated — pending marker cleared
   (committing the update)`.
4. The pass is the whole chain with hands off: after the
   `git push origin <tag>`, the only physical events are the board
   updating, rebooting, and carrying on.

Notes:

- The server fetches at startup, cache-first: a newly pushed tag is
  picked up by a server restart. Each connected board is checked
  against the release on its next hello.

**Evidence — real run 2026-11-30, PASSED end-to-end:** tag `v1.3.0`
pushed (CI green, run 46465881291, 2m49s; release asset digest
cross-checked against a downloaded re-hash before the server ever saw
it). Dress rehearsal (`log-only`): server startup showed
`fetched + cached` (proving the GitHub path — no hand-seed), then
`update available … (log-only mode: not offered)` on the board's
relink; board serial stayed OTA-silent. Real run (`mode = "auto"` after
step 7's gate): offer → **82 s transfer** → dark commit (5 s) →
reboot → CI image boots with the `[wdt] armed` banner
(`[fw] v1.3.0-g5c0d5a3`) → pending-verify boot 1 → `image
self-validated — pending marker cleared` exactly **60 s** after link →
server: `board is current on v1.3.0-g5c0d5a3`, no re-offer. The only
operator actions were the config edits and server restarts; the board
did the rest itself.
- The cache accumulates one `<tag>.bin` + `<tag>.json` pair per tag;
  old tags can be deleted by hand from `server/data/ota/`.
- A red Actions run is not a safe-by-construction state: a failed
  final verification can leave a release on GitHub whose asset or
  target is wrong. Inspect and fix (or delete the release) before
  pointing the server at it. In depth: the server independently
  re-verifies the asset digest on fetch, and its identity-mismatch
  warning (the `[ota] IDENTITY MISMATCH: …` line) surfaces a wrong
  composition if a mismatched image ever got through anyway.

## What is NOT covered here (and where it is)

- Signed images, Secure Boot v2, flash encryption, the anti-rollback
  eFuse counter: out of scope by the spec (a future hardening spec).
- Anything only a real tag push can prove — the live GitHub Release,
  GitHub's digest publication on the real asset, the actual runner
  build: step 6's assertions cover them statically; the first real
  tag run is the owner's confirmation.
- `log-only` mode by itself: set `mode = "log-only"` and re-run step 2's
  start; the pass is the server logging `update available … (log-only
  mode: not offered)` and the board never seeing a single OTA line —
  and it is run as part of step 8's dress rehearsal.
