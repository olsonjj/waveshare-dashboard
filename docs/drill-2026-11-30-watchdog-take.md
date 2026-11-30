# Drill 2026-11-30: the ticket-07 boot watchdog, hands-free (2 poison cycles + one healthy e2e install)

Branch `feat/boot-watchdog` @ PR #17 (tip `17fcd98`). Board baseline:
`dev-g17fcd98` flashed first, boot log opens with
`[wdt] armed — task WDT 120 s, panic on, loopTask + idle-CPU0 subscribed`.
Server: cached releases seeded by hand (`just ota-seed`), mode `auto`;
poison and escape images built before the drill started, so mid-drill
only a config swap was needed:

- poison  `brokenx2-wdt-gca84ecf` (scratch commit `ca84ecf`, hung in a
  `while(true)` AFTER `push_client_init()` — the 2026-11-29 drill shape)
- escape  `v1.2.9-g17fcd98` (the PR build itself, doubles as the e2e test)

## Gate 1 — automated recovery: PASSED, twice, identical

Board console (timestamped; raw capture in
`drill-2026-11-30-watchdog-take1.board.log`):

```
08:01:35 [ota] install: committing 1752144 B to flash (panel dark; ~1 min)
08:01:42 [ota] install armed as pending-verify (label marker) — the next boot must self-validate or it rolls back
08:01:45 [ota] rebooting into the new image
08:01:45 …[wdt] armed — task WDT 120 s, panic on, loopTask + idle-CPU0 subscribed
08:01:45 [fw] brokenx2-wdt-gca84ecf
08:01:46 [ota] pending-verify boot 1 of 2 — validates after link + sustained stream, or rolls back
08:01:46 [scratch] entering drill hang (while true) — watchdog should trip
        (…no heartbeats, 119 s of silence…)
08:03:45 E (133066) task_wdt: Task watchdog got triggered. The following tasks/users did not reset the watchdog in time:
08:03:45 E (133066) task_wdt:  - loopTask (CPU 1)
08:03:45 E (133066) task_wdt: Aborting.
08:03:45 Backtrace: … ELF file SHA256: c37068537 … Rebooting...
08:03:46 …[wdt] armed — …
08:03:46 [ota] 2 pending boots without validation — corrupting the entry CRC, rebooting to the previous slot
08:03:47 …[fw] dev-17fcd98        ← fallback slot, healthy, hands-free
```

Cycle 2 (unintended but welcome — see the hazard note) repeated the
sequence exactly: hang 08:05:32 → trip 08:07:32 (119 s again) →
CRC-corrupt rollback → fallback boot 08:07:33+.
**119 s of wall time from hang to trip, both cycles — the 120 s budget
and `trigger_panic` behave as built. The manual power-cycle of step 3's
item 4 is retired.**

## Gate 2 — no false trip across a full OTA: PASSED

Server offered `v1.2.9-g17fcd98` (1,954,016 B) on the healthy fallback
hello; board accepted at 08:07:36:

```
08:07:36 [ota] offer accepted
08:09:20 [ota] install: committing 1954016 B to flash (panel dark; ~1 min)
        ← ~104 s of paced transfer BEFORE this, heartbeats continuous, no WDT trip
08:09:27 [ota] stale pending marker (prior install's label debris) — re-arming a fresh window
08:09:27 [ota] install armed as pending-verify (label marker)
08:09:30 [ota] rebooting into the new image
08:09:32 [ota] pending-verify boot 1 of 2 — validates after link + sustained stream, or rolls back
08:10:34 [ota] image self-validated — pending marker cleared (committing the update)
server:  [ota] board is current on v1.2.9-g17fcd98
```

- **No watchdog trip at any stage** — transfer, commit, reboot,
  validation. (In passing: the dark commit measured ~7 s, far under the
  ticket-05 ~60 s prose bound and the 120 s WDT budget.)
- The `stale pending marker … re-arming a fresh window` line is ticket
  09's sticky-marker fix doing its job on the drill's second install.
- Validation clocked exactly the designed 60 s self-check after link,
  then `pending marker cleared`. Board's final posture: running the PR
  build, VALID, server current.

## Hazard note (worth keeping): the same-tag re-offer loop

With the server still offering the poison tag, the rollback's healthy
hello simply got offered the poison again (offer accepted 08:03:50,
second cycle). Expected — the server's source of truth is "any hello
differs from the configured tag". The drill therefore needs the tag
swapped to a healthy cached release between (or during) cycles, exactly
as ticket 07's residual-risk record implies: the WDT automates rollback,
but the server decides what comes back. Fine for a drill; the same
dynamics apply to a production tag flip.
