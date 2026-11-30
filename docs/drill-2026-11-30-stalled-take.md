# Drill take #1 — ticket-06 stranded-transfer self-heal (server killed mid-transfer)

**Date:** 2026-11-30 (evening, owner-assisted)
**Board:** Waveshare ESP32-S3-Touch-LCD-7, running `dev-35081ea` (the
PR-16 tip flashed over USB just before the run).
**Server:** local `just run`, `mode = "auto"`, `tag = "v1.2.8"`,
release freshly reseeded: `v1.2.8-g35081ea` (1 952 720 B, reseeded with
the PR-16 tree so the cached image carries the same fixes).
**Evidence:** `docs/drill-2026-11-30-stalled-transfer-capture.log`
(serial, 921600, pyserial capture; the whole session is in the file).

## Sequence as run

1. `just fw-flash` → board on `dev-35081ea`, linked, dashboard live.
2. Server up (auto) → `[ota] offering v1.2.8-g35081ea to board on
   dev-35081ea` → `[ota] board accepted the update offer`. Capture
   lines 13–14: `linked` then `offer accepted` (update view up;
   chunks flowing).
3. **SigKILL the server mid-transfer** at 21:04:37 wall — exactly the
   owner's 2026-11-29 incident. Board immediately: `[push] stream
   lost — retrying` (capture line 15), then the 10 s socket-retry
   ladder into a void.
4. **The fix fires:** `[ota] transfer stalled — aborted, dashboard
   restored` (capture line 58, board uptime ≈ t+263 s, well within the
   21:07:5x tail read — i.e. ~3 min after the last stored chunk, the
   `OTA_TRANSFER_STALL_MS` boundary as designed). The update view
   dropped back to the live dashboard the same tick; the board kept
   breathing (`[hb] alive` continued; socket retries continued).
   PRE-FIX, this was the bug: the view sat frozen at 2% forever and
   only a power-cycle recovered the board.
5. Server restarted (~21:07:0x wall). Fresh session, empty backoff →
   `[ota] offering v1.2.8-g35081ea to board on dev-35081ea` again.
6. **Byte-0 restart confirmed:** the board's hello carried NO
   `ota_resume` (server log has no resume field; the RAM-only design's
   intended cost — the aborted partial was re-sent). `[ota] offer
   accepted` again (capture line 66), quiet transfer, then the full
   install chain: `[ota] install: committing 1952720 B to flash (panel
   dark; ~1 min)` → `install armed as pending-verify` → `image
   verified — requesting reboot` → `rebooting into the new image`.
7. New boot: `[fw] v1.2.8-g35081ea`, `[ota] pending-verify boot 1 of
   2`, and ~55 s later `[ota] image self-validated — pending marker
   cleared (committing the update)`. Server: `[ota] board is current
   on v1.2.8-g35081ea`.

## Verdict

**PASS.** The stranded-transfer incident now self-heals: a server kill
mid-transfer costs the board 3 minutes of retrying, then the view drops
to the dashboard by itself (no power-cycle anywhere in this drill), and
a re-offered server finishes the update from byte 0 through the full
pending-verify validation chain.

## Notes

- The server-RESTART variant (resume from offset inside the window,
  must NOT abort) was pinned by the native tests (test 21/18's
  chunk-re-arms case) and follows directly from the observed mechanics;
  not separately driven on hardware this take.
- Board left running `v1.2.8-g35081ea` (self-validated, current). The
  owner can `just fw-flash` back to a dev build whenever convenient —
  install-time code was untouched by ticket 06, so no bootstrap-trap
  re-flash is required.
- Server config restored to `mode = "log-only"` after the drill.
