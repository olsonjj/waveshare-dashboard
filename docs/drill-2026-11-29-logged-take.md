# Drill re-runs, 2026-11-29 (takes #1/2 ~17:55, take #3 ~20:11) — verdict + NEW fix

Re-run of OTA_VALIDATION.md step 3 to capture the formal proof lines that
the take-three drill missed (its monitor wasn't logging). Scratch commit
`16dfa19` ("scratch: broken-image drill (logged take-three re-run)") hung
`setup()` after `push_client_init()`; release seeded as `brokenx-g16dfa19`
from the clean committed tree; server auto-offered it.

## Outcome 1 — the recovery machinery itself: works, now with captured proof

The owner captured this serial sequence during the re-run (board side;
monitor screen, pasted into the session — the log2file pipeline froze at
17:59 and missed these lines):

```
[ota] rebooting into the new image
... garbage bytes (panel-dark flash commit window) ...
solar dashboard start
[fw] brokenx-g16dfa19
[s1] board created
...
[s4] adapter started
[ota] 2 pending boots without validation — corrupting the entry CRC, rebooting to the previous slot
... garbage bytes ...
solar dashboard start
[fw] dev-d93e73f
...
solar dashboard ready
[push] linked — reading 1 s push stream
[ota] offer accepted
```

The corrupt-on-exhaustion path fires and the board returns to its own slot
by itself, no USB — the ticket-09 rollback mechanics, witnessed.

Server side (captured live to /tmp/server-drill-console.log):
`[ota] board accepted the update offer` → `[ota] install phase: pausing…`
→ `[ota] board reports the update done — expecting it to reboot into the
new build` → then the loud warning on every cycle:
`[ota] IDENTITY MISMATCH: the board reported done for brokenx-g16dfa19 but
its hello now says dev-d93e73f — the update did not take (rollback? bad
identity?). Watch for an offer/flash/reject loop.`

## Outcome 2 — NEW ticket-09 bug (P0): exhausted label markers are sticky

The proof line above fired on the poison's FIRST boot — no
"booted in pending-verify (label marker)", no "pending-verify boot 1 of 2",
no hang. attempts was already 2 at boot 1. Mechanism (flash physics):

1. Take-three's poison left label bytes (0xA5 marker, attempts = 2,
   i.e. `0xff-2 = 0xFD`) in slot B's otadata entry.
2. Flash bytes can only lose 1-bits on write; setting 1-bits back requires
   a sector erase. The IDF install's entry write does NOT erase that
   sector (and could not restore the bytes anyway), and its adopt-write
   rebuild preserves the label bytes.
3. This install's `arm_pending_verify` then read the entry, found the
   stale marker, and hit the "impossible ordering" refuse branch
   (`FAILED to arm pending-verify (entry already marked)…`) — which never
   reaches the erase in `otadata_write_entry`.
4. Poison boot 1: `ota_board_init` reads marker + stale attempts = 2 ≥
   `OTA_BOOT_ATTEMPTS_MAX` → immediate corrupt CRC + reboot → previous
   slot → hello mismatch → server re-offers → infinite
   install/instant-rollback loop (observed ≥ 5 cycles before the server
   was stopped).

**Consequence:** after ANY drill or rollback that exhausts its counter,
every subsequent install to that slot insta-rolls-back on boot 1 — the
board would silently reject all future updates (also plausibly explains
part of the earlier `-dirty`-board perpetual loop on 2026-11-29 morning).

**Proposed fix (surgical):** in `ota_board.cpp`'s
`ota_otadata_arm_pending_verify`, replace the "entry already marked"
refuse branch with erase-and-rewrite: patch the entry to a FRESH marker
(attempts 0), recomputed CRC, then `otadata_write_entry` (which erases
the entry's own 4 KB sector first). The stale debris is by definition
from a previous install lifetime; the freshly committed image deserves a
fresh pending window. Pin with a native test (stale marker + attempts ≥
MAX → arm succeeds with attempts 0).

**Fix applied (this commit):** the refuse branch is gone — a
pre-marked entry logs a one-line notice and is re-armed fresh (attempts
0); `test_arm_over_stale_exhausted_marker_rearms_fresh` pins the RAM
seam. spec-ota.md carries the same lesson in its ticket-09 section.

## Take #3 (~20:11) — FORMAL VERDICT, whole chain captured to file

With a FIXED running image (`dev-f9b9387`) and poison release
`brokenx-g0ecbb36`: the complete expected chain, file-captured in
`docs/drill-2026-11-29-serial-capture.log` (raw copy of
`firmware/logs/device-monitor-261129-200947.log`; server console live-
logged to /tmp/server-drill-console-run3.log):

- install: `[ota] install: committing 1750448 B…` →
  `[ota] install armed as pending-verify (label marker) — the next
  boot must self-validate or it rolls back` → reboot
- poison **boot 1**: `[fw] brokenx-g0ecbb36` →
  `[ota] pending-verify boot 1 of 2 — validates after link + sustained
  stream, or rolls back` → `[ota] booted in pending-verify (label
  marker) — will mark valid after link + sustained clean stream` →
  `[scratch] broken-image drill: hanging setup()` → dark+silent (**no
  instant rollback — boot 1 counts**; note the push task still links,
  so the server sees this boot connect)
- poison **boot 2** (after the owner's power-cycle):
  `[ota] 2 pending boots without validation — corrupting the entry
  CRC, rebooting to the previous slot`
- **recovery boot**: `[fw] dev-f9b9387` → dashboard renders → linked.
  Server then re-offered brokenx (runbook step 5's known loop) — loop
  stopped by deleting the cache + restarting log-only.

The owed step-3 drill verdict is CLOSED — the rollback machinery is
formally proven, no USB involved in the recovery chain.

Nuances worth keeping:

- The take-#3 install printed the STANDARD arm line, NOT the re-arm
  notice: the stale marker from take #1/#2 was gone by then (a sector
  erase hit entry B in the interim — the final corrupt-cycle's
  `write_entry` erase, and/or the IDF adopt-write rebuild). The re-arm
  branch stays as defense-in-depth for the take-#1/#2 scenario
  (RAM-level seam pinned natively; its flash half depends on
  `otadata_write_entry`'s per-entry erase).
- The log2file pipeline can FREEZE mid-run (earlier captures stopped
  growing while the monitor kept scrolling on screen — e.g.
  `device-monitor-261129-175656.log` froze at 8041 bytes). The take #3
  monitor (attached fresh after the second USB flash) captured cleanly
  end to end. Known TUI/log2file quirk worth an upstream check.
- Order-of-print nitpick: `boot 1 of 2` prints BEFORE `booted in
  pending-verify (label marker)` in the captured log.
- Bootstrap lesson (take #2, ~19:5X): an OTA-image fix CANNOT repair
  the install-time arming of the RUNNING pre-fix image — the drill
  loop keeps looping until one `just fw-flash` puts the fix in the
  running slot. Also: never fw-flash with the scratch hang still in
  the tree — the flashed dev image hung on its own scratch and could
  never self-validate (blue screen, no link, boot-1-counted). Revert
  scratch commits BEFORE USB flashing dev builds. The mid-loop server
  kill froze the update view mid-transfer — no transfer-abort timeout
  until ticket 06; a power-cycle recovered it (entry B's CRC was
  already corrupt, so the loader went straight to slot A).

- server: `brokenx.*` deleted from `server/data/ota/`, config restored to
  `mode = "log-only"`, `tag = "v1.2.8"`; server restarted, board stable on
  `dev-d93e73f`, nothing offered.
- scratch `main.cpp` hang still COMMITTED (16dfa19) — revert as part of
  the fix commit.
