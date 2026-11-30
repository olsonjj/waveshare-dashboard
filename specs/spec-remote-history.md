# Spec: Remote history — Vercel ingest of off-box production history + read API

**Status:** Draft — not started
**Date:** 2026-11-30
**Branch:** `feat/remote-history`
**Extends:** [spec.md](spec.md) (Envoy poll → SQLite pipeline; the `day`
table's 15-minute bucket series is the canonical history)
**Coordinate with:** [spec-history-tab.md](spec-history-tab.md)
(timezone assumptions carry over: day boundaries are host-local
"YYYY-MM-DD" strings and are mirrored verbatim, never re-derived)
**Grilled:** 2026-11-30 — repo placement, stack, schema, push semantics,
auth, read API settled with the user; three defaults recorded in
Further Notes.

---

## Problem Statement

The authoritative solar history — one `day` row per date, holding the
96-entry 15-minute kWh series — lives only in SQLite on the user's Mac.
If that machine dies, or the SQLite file is lost or corrupted, years of
production history are gone. There is also no way to see or build on
that history from anywhere other than the Mac itself: the user wants a
web interface for reporting eventually, and it needs a durable,
queryable store of the same data.

The board cannot be this store: it is a pure renderer by design
(radio-quiet profile, no TLS/DNS/database paths — see
[spec.md](spec.md) and the ghosting investigation), so all
internet-facing work must happen on the wired side, in the Rust server.

## Solution

A small web application deployed on Vercel becomes the off-box home for
history. It exposes exactly two HTTP endpoints:

- `POST /ingest` — authenticated bearer-token upsert of day rows,
  expanded to one Postgres row per `(date, bucket_idx)`.
- `GET /history` — an unauthenticated date-range read of the same rows,
  both for early verification and as the eventual UI's first data
  source.

The Rust push server gains a remote-pusher module that runs as part of
the existing 60 s Envoy poll cycle: after the SQLite write, it upserts
today's changed rows to the remote. Retries are inline and bounded;
a local CLI resync command re-walks history through the same idempotent
upsert path — that command is both the discrepancy-repair tool and the
initial backfill after first deployment.

Nothing on the board changes. The 1 s board feed, the push contract
(`"v": 1`), the OTA machinery, and the local SQLite schema are all
untouched.

## User Stories

1. As the user, I want my production history stored off my Mac, so that
   a dead disk or lost SQLite file does not erase years of solar data.
2. As the user, I want the remote store filled automatically by the
   server I already run, so that there is no new process to babysit.
3. As the user, I want history pushed within a minute of it landing in
   SQLite, so that the remote is never meaningfully stale.
4. As the user, I want the board's rendering never delayed by the
   internet, so that the remote being slow or down cannot reintroduce
   the ghosting-class instability.
5. As the user, I want pushes retried automatically, so that a
   transient Vercel/Neon blip heals itself without my attention.
6. As the user, I want retried or repeated pushes to never duplicate
   data, so that the remote can be trusted without manual auditing.
7. As the user, I want a resync command I can run locally, so that I
   can repair any discrepancy I discover between local and remote.
8. As the user, I want the resync command to also serve as the initial
   backfill, so that existing history flows into the remote on day one.
9. As the user, I want the ingest endpoint protected by a token, so
   that random internet scanners cannot write into my database.
10. As the user, I want a read endpoint for a date range, so that I can
    verify the remote's contents with curl before building any UI.
11. As the user, I want the read endpoint unauthenticated, so that
    checking data from anywhere stays frictionless (no PII beyond
    kWh curves).
12. As a future UI developer (the user), I want the history served as
    plain JSON over HTTP, so that any frontend stack can consume it.
13. As a future UI developer (the user), I want buckets stored as
    individual queryable rows, so that SQL can find peaks, averages,
    and patterns without decoding blobs in application code.
14. As the server operator (the user), I want the pusher configured
    only by env vars, so that deployment differs from local running by
    nothing but configuration.
15. As the server operator (the user), I want each push attempt
    timeout-bounded, so that the 60 s poll cycle stays on schedule even
    when the remote hangs.
16. As the server operator (the user), I want log lines for push
    failures, so that I can see when the remote needs a resync.
17. As the user, I want the day-history semantics mirrored exactly (day
    boundaries, missing buckets as no-data), so that a future UI's
    charts agree with the board's history tab pixel for pixel.
18. As the user, I want this stack (TanStack Start + Neon) to be able
    to grow a UI later, so that the API phase is not a dead end.

## Implementation Decisions

**Stack (settled in grilling):**

- Same repository, new `web/` directory; Vercel deploys it via
  `rootDirectory`. Moving to a separate repo later is a directory move.
- TanStack Start, stable, deployed via Nitro on Vercel. API-only for
  the MVP: TanStack Start **server routes** without page routes. The
  UI is a stated near-term follow-up, and it will be TanStack
  Router + Query in the same app — no re-platform.
- Neon Postgres via the Vercel Postgres integration. Volume is trivial
  (96 buckets × 365 days ≈ 35k rows/year), well within the free tier.
- Retention: forever (no pruning in the MVP).

**Remote schema:**

- Expanded rows, not blobs: one row per `(date, bucket_idx)` with a
  primary key on that pair — this key is what makes every push an
  idempotent upsert and makes the resync trivially safe.
- Columns mirror the `day` table's per-bucket state: the 15-minute kWh
  value (nullable; NULL = no data — never a fake zero) and the opening
  `wh_start` (nullable). Day-level metadata (`peak_w`, `last_wh`,
  `last_ts`) is stored one row per date, joined by `date` — either as
  a second table or a duplicate-free sidecar table; choose in
  implementation by which keeps `/history` to a single query.
- Day strings are the host-local "YYYY-MM-DD" produced by the existing
  day-boundary math, stored verbatim. Timezone semantics are inherited
  from the existing pipeline (see spec-history-tab assumptions); the
  remote never re-derives dates.

**Rust pusher (server side):**

- A new pusher module runs inside the existing 60 s Envoy poll loop:
  after the successful SQLite write, upsert today's changed rows.
  No new task, timer, or scheduler.
- After the dashboard's own work for the cycle is served — the pusher
  must never delay the 1 s board feed.
- Inline retry: bounded attempts (3) with a per-attempt
  connect+total timeout (~2 s, tunable) so a hung remote costs the
  cycle at most ~6 s.
- Idempotent upsert keyed on `(date, bucket_idx)`; only changed rows
  are sent in steady state (today's mutating buckets).
- Config by env vars: remote base URL and push token. Absent config =
  pusher disabled (logged once), so running locally without a remote
  stays zero-setup.
- Push failures: log a warning; the next cycle retries. No persisted
  watermark, no background queue (user chose inline retry).

**Resync (also the initial backfill):**

- A new CLI subcommand on the existing server binary:
  `resync --from YYYY-MM-DD` (inclusive range) and `resync --full`.
- It re-walks the local `day` rows through the identical upsert path
  used by the steady-state pusher. Because upserts are idempotent,
  resync can be run repeatedly, partially, or concurrently with the
  pusher without corrupting anything.

**Web app (remote side):**

- `POST /ingest`: bearer-token-guarded; accepts a batch of expanded
  bucket rows for one or more dates plus the day-level metadata;
  performs a transactional upsert keyed on `(date, bucket_idx)`.
  Payload shape mirrors the `day` table expanded — designed during
  implementation with the schema, keeping one JSON shape for push,
  resync, and read.
- `GET /history?from=YYYY-MM-DD&to=YYYY-MM-DD` (bounded range, sane
  cap on span): unauthenticated, returns the expanded rows as JSON.
  This doubles as the local↔remote discrepancy checker via curl.
- Auth: static bearer token from an env var, checked by middleware on
  the ingest route only. No HMAC, no platform protection rules for
  the MVP.

**Seams (proposed — for confirmation):**

Two seams, one per stack, both at the HTTP boundary — the highest
point each side has:

1. **Rust seam — the local↔remote HTTP boundary.** Tests drive the
   real pusher (and the resync walker) against an in-process fake HTTP
   server — the same fake-listener pattern as `push_integration.rs`,
   which runs the real server against a real socket. One seam covers
   payload shape, auth header, dedupe behavior, retry-on-failure, and
   resync ranges.
2. **Web seam — the public HTTP boundary.** One integration test boots
   the built app against a test database (a Neon branch or a local
   disposable Postgres) and does the full `POST /ingest` →
   `GET /history` roundtrip, including duplicate pushes and range
   filtering.

## Testing Decisions

- Tests assert external, observable behavior: bytes on the wire
  (Rust tests) and rows/JSON through the public HTTP API (web tests).
  No test reaches into the pusher's internals, timers, or the SQL
  text.
- Rust prior art: `push_integration.rs` (real server, real socket,
  fake HTTP peer asserting on exchanged JSON) — the remote-pusher
  tests follow this pattern exactly, with the fake peer playing the
  remote instead of the board.
- Web prior art: none yet in this repo — first TS integration test
  sets the convention. Keep it a single file at the HTTP boundary, not
  per-route unit tests.
- Priority test matrix (Rust): (a) a steady-state cycle pushes only
  changed today-rows with correct auth; (b) a repeated identical push
  does not duplicate; (c) a 500/timeout response delays the payload to
  the next cycle without killing the poll loop; (d) a hung remote
  can't blow the cycle budget beyond the bounded-retry ceiling;
  (e) `resync --from` walks and pushes the inclusive range; missing
  local days produce no writes.
- Priority test matrix (web): (a) ingest → history roundtrip returns
  what was pushed; (b) duplicate ingest upserts without doubling;
  (c) ingest without the token is rejected; (d) history range filters
  and caps apply.
- MVP cross-stack check is manual: run the resync CLI against a local
  instance of the web app, then diff `GET /history` against local
  history — scripted as a checklist in the PR, not automation.

## Out of Scope

- The web UI (any pages beyond the two endpoint routes).
- Richer raw sampling (60 s metric families, grid/battery/voltage
  history) — a later v2 ingest alongside v1 on the same remote.
- Auto-detected discrepancy checking (checksums/counts) — the CLI
  resync plus `GET /history` is the MVP's repair path; build detection
  only if manual audits ever find it insufficient.
- Persisted watermark / offline queue mode for the pusher.
- Authentication on the read endpoint (a `READ_TOKEN` is a five-minute
  addition if needed later).
- Retention policy, pruning, backups of the remote.
- Any board firmware change; any change to the 1 s push contract or
  the OTA machinery.

## Further Notes

- **Defaults chosen in grilling (user-approved unless revisited):**
  retention = forever; resync lives in the existing server binary;
  deployment region = Vercel default nearest the user.
- The pusher shipping disabled-by-default (env unset) means merging
  this safely costs nothing locally until the user points the server
  at a deployed remote.
- The `GET /history` unauthenticated decision reflects the data
  (kWh curve, no PII); revisit if the data model ever broadens in
  v2.
