// api.test.ts — ticket-02 HTTP-boundary integration test (spec-remote-history
// web seam): runs against the BUILT app (started by test/run.sh) over real
// HTTP, with the app pointed at the same disposable Postgres. Covers the
// ticket-02 priority matrix: (a) ingest → history roundtrip, (b) duplicate
// ingest upserts without doubling, (c) ingest without/with-wrong token
// rejected, (d) history range filtering + span cap, (e) valid-token ingest
// succeeds. Never touches production Neon — see test/run.sh.
import { strict as assert } from 'node:assert'
import { test } from 'node:test'

const BASE = process.env.TEST_BASE_URL
if (!BASE) throw new Error('TEST_BASE_URL is not set — run tests through test/run.sh')
const TOKEN = process.env.TEST_INGEST_TOKEN
if (!TOKEN) throw new Error('TEST_INGEST_TOKEN is not set — run tests through test/run.sh')

const ingest = async (payload: unknown, token: string | null = `Bearer ${TOKEN}`) =>
  fetch(`${BASE}/ingest`, {
    method: 'POST',
    headers: {
      'content-type': 'application/json',
      ...(token === null ? {} : { authorization: token }),
    },
    body: JSON.stringify(payload),
  })

const history = async (query: string) => fetch(`${BASE}/history${query}`)

interface BucketRow {
  date: string
  bucket_idx: number
  kwh: number | null
  wh_start: number | null
}
interface DayRow {
  date: string
  peak_w: number | null
  last_wh: number | null
  last_ts: number | null
}
interface HistoryBody {
  v: number
  from: string
  to: string
  rows: BucketRow[]
  days: DayRow[]
}

// The exact ingest-contract batch, including the no-data nulls and the
// last_wh: -1 / last_ts: 0 sentinels — the shape remote_push.rs posts.
const BATCH = {
  v: 1,
  rows: [
    { date: '2026-10-01', bucket_idx: 40, kwh: 0.25, wh_start: 51230 },
    { date: '2026-10-01', bucket_idx: 41, kwh: null, wh_start: null },
    { date: '2026-10-01', bucket_idx: 41, kwh: null, wh_start: null }, // duplicate key inside one batch
    { date: '2026-10-02', bucket_idx: 0, kwh: 0.0, wh_start: 52000 },
    { date: '2026-10-03', bucket_idx: 95, kwh: 0.5, wh_start: 53100 },
  ],
  days: [
    { date: '2026-10-01', peak_w: 3840, last_wh: -1, last_ts: 0 }, // sentinels verbatim
    { date: '2026-10-02', peak_w: null, last_wh: 21651, last_ts: 1795129820 },
  ],
}

test('ingest with a valid token succeeds (e)', async () => {
  const res = await ingest(BATCH)
  assert.equal(res.status, 200)
  const body = (await res.json()) as { ok: boolean; bucketRows: number }
  assert.equal(body.ok, true)
  assert.equal(body.bucketRows, 4) // dedupes to the (date, bucket_idx) unique keys
})

test('ingest → history roundtrip returns exactly what was pushed (a)', async () => {
  const res = await history('?from=2026-10-01&to=2026-10-03')
  assert.equal(res.status, 200)
  const body = (await res.json()) as HistoryBody
  assert.equal(body.v, 1)
  assert.equal(body.from, '2026-10-01')
  assert.equal(body.to, '2026-10-03')
  assert.deepEqual(
    body.rows,
    [
      { date: '2026-10-01', bucket_idx: 40, kwh: 0.25, wh_start: 51230 },
      { date: '2026-10-01', bucket_idx: 41, kwh: null, wh_start: null },
      { date: '2026-10-02', bucket_idx: 0, kwh: 0.0, wh_start: 52000 },
      { date: '2026-10-03', bucket_idx: 95, kwh: 0.5, wh_start: 53100 },
    ] satisfies BucketRow[],
  )
  assert.deepEqual(
    body.days,
    [
      { date: '2026-10-01', peak_w: 3840, last_wh: -1, last_ts: 0 },
      { date: '2026-10-02', peak_w: null, last_wh: 21651, last_ts: 1795129820 },
      { date: '2026-10-03', peak_w: null, last_wh: null, last_ts: null },
    ] satisfies DayRow[],
  )
})

test('a repeated identical ingest is a no-op — no doubling (b)', async () => {
  const first = await history('?from=2026-10-01&to=2026-10-03')
  const firstBody = (await first.json()) as HistoryBody
  const res = await ingest(BATCH)
  assert.equal(res.status, 200)
  const second = await history('?from=2026-10-01&to=2026-10-03')
  const secondBody = (await second.json()) as HistoryBody
  assert.deepEqual(secondBody, firstBody)
  assert.equal(secondBody.rows.length, 4)
})

test('ingest without the token is rejected (c)', async () => {
  const res = await ingest(BATCH, null)
  assert.equal(res.status, 401)
})

test('ingest with a wrong token is rejected (c)', async () => {
  const res = await ingest(BATCH, 'Bearer not-the-token')
  assert.equal(res.status, 401)
})

test('a day-only push (rows: [], fresh date) keeps its metadata readable (a)', async () => {
  // 2026-10-04 has NO bucket rows anywhere: the pusher can emit an entirely
  // empty day as a metadata-only batch (remote_push.rs bucket_row returns
  // None for all-null slots), and resync backfills such days — the read
  // must surface that day metadata even with zero bucket rows.
  const res = await ingest({
    v: 1,
    rows: [],
    days: [{ date: '2026-10-04', peak_w: 4100, last_wh: 52000, last_ts: 1795216000 }],
  })
  assert.equal(res.status, 200)
  const read = await history('?from=2026-10-04&to=2026-10-04')
  assert.equal(read.status, 200)
  const body = (await read.json()) as HistoryBody
  assert.deepEqual(body.rows, [], 'no bucket rows exist for a day-only date')
  assert.deepEqual(body.days, [
    { date: '2026-10-04', peak_w: 4100, last_wh: 52000, last_ts: 1795216000 },
  ])
  // a range spanning both kinds of dates keeps days[] complete and ordered
  const both = await history('?from=2026-10-01&to=2026-10-04')
  const bothBody = (await both.json()) as HistoryBody
  assert.equal(bothBody.days.length, 4)
  assert.deepEqual(bothBody.days.at(-1), {
    date: '2026-10-04',
    peak_w: 4100,
    last_wh: 52000,
    last_ts: 1795216000,
  })
  assert.ok(!bothBody.rows.some((r) => r.date === '2026-10-04'))
  // a subsequent bucket row for the now-known date still reads normally
  const res2 = await ingest({
    v: 1,
    rows: [{ date: '2026-10-04', bucket_idx: 0, kwh: 0.1, wh_start: 52000 }],
    days: [{ date: '2026-10-04', peak_w: 4100, last_wh: 52000, last_ts: 1795216000 }],
  })
  assert.equal(res2.status, 200)
  const read2 = await history('?from=2026-10-04&to=2026-10-04')
  const body2 = (await read2.json()) as HistoryBody
  assert.deepEqual(body2.rows, [
    { date: '2026-10-04', bucket_idx: 0, kwh: 0.1, wh_start: 52000 },
  ])
  assert.deepEqual(body2.days, [body2.days[0]])
  assert.equal(body2.days.length, 1, 'the day appears exactly once, not doubled')
})

test('history range filtering is inclusive and only returns the requested dates (d)', async () => {
  const res = await history('?from=2026-10-02&to=2026-10-02')
  assert.equal(res.status, 200)
  const body = (await res.json()) as HistoryBody
  assert.deepEqual(body.from, '2026-10-02')
  assert.deepEqual(body.to, '2026-10-02')
  assert.deepEqual(
    body.rows,
    [{ date: '2026-10-02', bucket_idx: 0, kwh: 0.0, wh_start: 52000 }] satisfies BucketRow[],
  )
  assert.deepEqual(body.days, [{ date: '2026-10-02', peak_w: null, last_wh: 21651, last_ts: 1795129820 }])
})

test('history rejects an empty range (from > to)', async () => {
  const res = await history('?from=2026-10-03&to=2026-10-01')
  assert.equal(res.status, 400)
})

test('history rejects missing and malformed parameters', async () => {
  for (const query of ['', '?from=2026-10-01', '?to=2026-10-01', '?from=not-a-date&to=2026-10-01', '?from=2026-10-01&to=2026-10-32']) {
    const res = await history(query)
    assert.equal(res.status, 400, `query ${JSON.stringify(query)} must be rejected`)
  }
})

test('history enforces the span cap (366) at both boundaries (d)', async () => {
  // 367 distinct dates → 400
  const tooWide = await history('?from=2020-01-01&to=2021-01-01')
  assert.equal(tooWide.status, 400)
  // exactly 366 distinct dates → accepted
  const atCap = await history('?from=2021-01-01&to=2022-01-01')
  assert.equal(atCap.status, 200)
  const capRes = await history('?from=2020-01-01&to=2020-12-31')
  assert.equal(capRes.status, 200)
})

test('ingest rejects payloads that violate the contract', async () => {
  for (const payload of [
    { v: 2, rows: [], days: [] },
    { v: 1, rows: 'nope', days: [] },
    { v: 1, rows: [], days: {} },
    { v: 1, rows: [{ date: '2026-10-01', bucket_idx: 96, kwh: null, wh_start: null }], days: [] },
    { v: 1, rows: [{ date: '2026-10-1', bucket_idx: 0, kwh: null, wh_start: null }], days: [] },
    { v: 1, rows: [{ date: '2026-10-01', bucket_idx: 0 }], days: [] },
    { v: 1, rows: [], days: [{ date: '2026-10-01', peak_w: '3840', last_wh: -1, last_ts: 0 }] },
  ]) {
    const res = await ingest(payload)
    assert.equal(res.status, 400, `payload ${JSON.stringify(payload)} must be rejected`)
  }
})
