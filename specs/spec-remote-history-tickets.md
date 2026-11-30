# Tickets: Remote history — Vercel ingest + read API

**Source spec:** [spec-remote-history.md](spec-remote-history.md)
**Date:** 2026-11-30
**Branch:** `feat/remote-history`
**Seams:** two, one per stack, both HTTP-boundary: Rust tests drive the
real pusher/resync against an in-process fake remote (the
`push_integration.rs` fake-socket pattern); the web ticket tests the
built app's public API end-to-end against a test database. Because of
the fake-remote seam, tickets 1–2 (web) and 3–4 (Rust) proceed in
**parallel tracks** and only meet at ticket 5.

```text
1. web/ scaffold + Neon + schema → live health route   (no blockers)
2. web API: POST /ingest + GET /history + tests        (blocked by 1)
3. Rust remote-pusher: 60 s-loop piggyback + retry     (no blockers — parallel)
      └ 4. resync CLI (same upsert path)               (blocked by 3)
5. Cutover: backfill, point server at production, diff (blocked by 2+4)
```

---

## 01: Vercel app skeleton with Neon and history schema

**What to build:** A deployed web application (`web/` in this repo,
TanStack Start with server routes only) serving a trivial server route
over HTTPS, connected to a provisioned Neon database with the expanded
history schema applied. Verifiable by browsing the deployed URL and
seeing the route respond, with the database reachable behind it.

**Blocked by:** None (can start immediately)

**Status:** done — merged as PR #23, review fixes in d9927b0; deployed
and verified live 2026-11-30 (`/api/health` → 200 round-trip; see
`docs/NOTES.md`).

- [x] `web/` exists in the repo as a TanStack Start app with server
  routes only (no page routes) and deploys to Vercel via
  `rootDirectory` configuration. *(Root Directory = `web/` is a Vercel
  project setting, not a `vercel.json` field — recorded in
  `docs/NOTES.md`.)*
- [x] Neon is provisioned via the Vercel Postgres integration; the
  app reads its database URL from the Vercel integration, not committed
  secrets. *(Store `neon-fuchsia-flower`;
  `DATABASE_URL`/`POSTGRES_URL`; local-only creds in gitignored
  `web/.env.local`.)*
- [x] The history schema exists: one bucket-row table keyed on
  `(date, bucket_idx)` with nullable kWh and `wh_start` values
  (NULL = no data, never fake zero), plus a no-duplicate sidecar for
  the day-level metadata (`peak_w`, `last_wh`, `last_ts`) — chosen
  so that the history read is a single query. *(Single-query LEFT JOIN
  documented in the migration header, test-covered, schema verified
  live in Neon.)*
- [x] A trivial server route (health/ping style) is live on the
  deployed URL and confirms the database connection round-trips.
- [x] Deployment does not require uncommitted environment files
  (everything the build needs is in repo + Vercel config).

## 02: Remote API surface — authenticated ingest + history read

**What to build:** The two production endpoints on the deployed app:
a bearer-token-guarded `POST /ingest` performing transactional upserts
keyed on `(date, bucket_idx)`, and an unauthenticated
`GET /history?from=...&to=...` returning the same rows as JSON. The
user can curl a real day's data into the deployed remote and read it
back. This ticket fixes the JSON shapes for push, resync, and read as
one payload design (the Rust pusher of ticket 03 independently builds
against the same shape).

**Blocked by:** 01 (Vercel app skeleton with Neon and history schema)

**Status:** done — merged as PR #26, review fix in 79996c7 (day-only
dates surfaced in `GET /history`). Contract verified field-for-field
against the Rust pin; `INGEST_TOKEN` env name fixed; live-on-deployed
activation is the operator's `INGEST_TOKEN` env + redeploy (PR body's
curl recipe).

- [x] `POST /ingest` accepts a batch of expanded bucket rows plus
  day-level metadata; the whole batch upserts in a transaction keyed on
  `(date, bucket_idx)`; a repeated identical ingest changes nothing.
- [x] `POST /ingest` without a valid bearer token is rejected with a
  400/401-class response; the token comes from an env var.
  *(Timing-safe compare; token unset → 503 so ingest is never open.)*
- [x] `GET /history?from&to` returns expanded bucket rows and day
  metadata as JSON for the inclusive range, bounded by a sane max span;
  dates are mirrored verbatim, never re-derived. *(Cap = 366 distinct
  dates; single statement incl. day-only dates.)*
- [x] The HTTP-boundary integration test boots the built app against a
  test database (Neon branch or a local disposable Postgres) and
  covers: roundtrip (ingest → history returns what was pushed),
  duplicate upsert, auth rejection, range filtering and cap.
  *(Disposable Docker Postgres; production Neon never test-targeted.)*
- [x] Endpoints are live on the deployed instance (not only passing
  locally). *(Verified live on `web-sepia-ten-22.vercel.app` 2026-11-30:
  401 without/wrong token → 200 ingest → exact roundtrip read (sentinels
  + NULLs verbatim) → duplicate ingest no-doubling → test rows deleted
  from production Neon.)*

## 03: Rust remote-pusher on the 60 s poll loop

**What to build:** A pusher in the Rust server that, after each
successful Envoy poll + SQLite write, upserts today's changed rows to
the configured remote. Steady state pushes only changed buckets;
failures retry inline and bounded; the dashboard and 1 s board feed are
never delayed by the remote; running without config disables the
pusher entirely. Verifiable without any deployed remote, via an
in-process fake remote asserting on the posted JSON (the
`push_integration.rs` fake-socket pattern — fake peer plays the remote
instead of the board).

**Blocked by:** None (can start immediately — parallel track with 01–02;
defines and fixes the ingest payload shape that ticket 02 implements)

**Status:** done — merged as PR #22, review fixes in 5c4a82a
(save-error gate, seam-only unit tests, injectable config logic).
Ingest JSON shape fixed and pinned by test; contract documented in
the PR body.

- [x] After a successful poll write, today's changed `(date,
  bucket_idx)` rows plus day metadata are pushed as a single batch in
  the agreed JSON shape, with the bearer token header.
- [x] An unchanged table produces a no-visible-diff push (duplicate
  upsert is harmless by construction). *(Metadata-only POST still
  fires every cycle — spec-compliant; noted for ticket-02/05
  ingest cost.)*
- [x] A failing (500) or timing-out remote causes limited inline retry
  (3 attempts × ~2 s per-attempt timeout) and leaves pushing to the
  next cycle; the poll loop and board feed continue on schedule.
- [x] With remote URL/token unset, the pusher is disabled with a
  one-time log; poll behavior is otherwise identical.
- [x] Fake-remote tests cover: steady-state changed-row push with
  correct auth header, duplicate push no-diff, 500/timeout retry path,
  and the cycle-budget ceiling under a hung remote.
- [x] The push runs only after the cycle's board-serving work is done
  (test asserts the board feed timing is not affected by a slow
  remote).

## 04: Local resync command (discrepancy repair + initial backfill)

**What to build:** A CLI path on the existing server binary —
`resync --from YYYY-MM-DD` (inclusive) and `resync --full` — that
re-walks local `day` rows through the identical idempotent upsert path
as the pusher. Doubles as the initial backfill and as the repair tool
whenever local and remote disagree. Verifiable against the fake
remote.

**Blocked by:** 03 (Rust remote-pusher on the 60 s poll loop)

**Status:** done — merged as PR #25, review fix in 365e7cb (consistent
loud parse-error posture). Byte-identical wire pin vs the pusher;
`SELECT`-only store additions; runbook note for ticket 05: a
persistently hung remote costs `--full` ~6 s/day serially
(spec-inherent).

- [x] `resync --from YYYY-MM-DD` pushes every locally present day in
  the inclusive range; days with no local row produce no writes.
- [x] `resync --full` walks the entire local history.
- [x] Resync uses the same JSON shape and upsert path as the pusher
  (no parallel serialization logic). *(Shared
  `prepare_full_day`/`push`; wire-equality test vs the pusher's first
  push.)*
- [x] Resync is safe to run while the steady-state pusher is active
  (concurrent same-key upserts cannot corrupt or duplicate).
- [x] Fake-remote tests cover: range walking, missing days produce no
  writes, and resync output reports what was pushed/skipped.
- [x] The resync summary makes it usable as a discrepancy checker from
  the other direction (counts pushed per day, so a local-vs-`GET
  /history` diff is easy to interpret).

## 05: Cutover — backfill production and verify against the remote

**What to build:** The moment of truth: the running server is pointed
at the deployed remote, `resync --full` backfills real history into
production Neon, and the user manually verifies local vs
`GET /history` agreement with a scripted checklist. After this ticket,
history is durable off-box and the MVP is demoable end to end.

**Blocked by:** 02 (Remote API surface) + 04 (Local resync command)

**Status:** done — merged via PR #27; cutover executed 2026-11-30 (see
NOTES.md "ticket 05 CLOSED")

- [x] Server env (real remote URL + token) is configured on the host;
  the steady-state pusher is observed pushing to the deployed remote.
  *(Detached relaunch with REMOTE_URL/PUSH_TOKEN; every 60 s poll pushes
  the 1 new bucket row, 1 attempt each.)*
- [x] `resync --full` has run against production; total remote row
  count matches the sum over local `day` rows. *(3 days, 239 rows,
  0 failed.)*
- [x] The manual checklist (PR comment) walks: pick N sample dates, diff
  each `GET /history` range against local values, confirm identical.
  *(N = all 3 local days — full population: row counts, every bucket
  value, day meta ALL IDENTICAL.)*
- [x] The board is unaffected during normal operation with the pusher
  live (1 s feed cadence unchanged on-device or in serial log).
  *(No relay-feed gaps > 5 s across the cutover; board reconnected and
  OTA-current.)*
- [x] Deployment state is recorded: Vercel project name, env var names,
  where the token lives (host env), and the resync invocation used —
  enough for a future runbook entry in the spec or NOTES. *(NOTES.md
  "ticket 05 CLOSED" entry.)*
