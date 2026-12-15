// db.test.ts — against a disposable Postgres (see test/run.sh):
//   1. schema migration application (idempotent, exact shape)
//   2. the DEEP DB-diagnostic health handler round-trip against that
//      same database (GET /api/health/db backing)
// (No POST /ingest or GET /history here — that is ticket 02's HTTP boundary.)
import { strict as assert } from 'node:assert'
import { test } from 'node:test'
import postgres from 'postgres'
import { runMigrations } from '../db/migrate.ts'
import { closeSql } from '../src/db.ts'
import { healthReport, healthResponse, liveHealth, liveHealthResponse } from '../src/health.ts'

const url = process.env.DATABASE_URL
if (!url) {
  throw new Error(
    'DATABASE_URL is not set — run tests through test/run.sh, which boots a disposable Postgres',
  )
}

const sql = postgres(url, { max: 1, connect_timeout: 10 })

test.after(async () => {
  await Promise.all([sql.end({ timeout: 5 }), closeSql()])
})

test('migrations apply cleanly and are idempotent', async () => {
  const first = await runMigrations(sql)
  assert.ok(first.includes('0001_history.sql'))
  const second = await runMigrations(sql)
  assert.deepEqual(second, [])
})

test('history_bucket has the (date, bucket_idx) primary key and nullable values', async () => {
  const cols = await sql`
    SELECT column_name, data_type, is_nullable
      FROM information_schema.columns
     WHERE table_name = 'history_bucket'
     ORDER BY ordinal_position`
  assert.deepEqual(
    cols.map((c) => ({ name: c.column_name, type: c.data_type, nullable: c.is_nullable })),
    [
      { name: 'date', type: 'text', nullable: 'NO' },
      { name: 'bucket_idx', type: 'smallint', nullable: 'NO' },
      { name: 'kwh', type: 'double precision', nullable: 'YES' },
      { name: 'wh_start', type: 'double precision', nullable: 'YES' },
    ],
  )

  const pk = await sql`
    SELECT column_name
      FROM information_schema.key_column_usage
     WHERE table_name = 'history_bucket' AND constraint_name LIKE '%pkey'
     ORDER BY ordinal_position`
  assert.deepEqual(pk.map((r) => r.column_name), ['date', 'bucket_idx'])
})

test('history_day holds day metadata keyed by one row per date', async () => {
  const cols = await sql`
    SELECT column_name, data_type, is_nullable
      FROM information_schema.columns
     WHERE table_name = 'history_day'
     ORDER BY ordinal_position`
  assert.deepEqual(
    cols.map((c) => ({ name: c.column_name, type: c.data_type, nullable: c.is_nullable })),
    [
      { name: 'date', type: 'text', nullable: 'NO' },
      { name: 'peak_w', type: 'integer', nullable: 'YES' },
      { name: 'last_wh', type: 'integer', nullable: 'YES' },
      { name: 'last_ts', type: 'bigint', nullable: 'YES' },
    ],
  )
})

test('bucket rows key exactly on (date, bucket_idx) — duplicates rejected', async () => {
  await sql`
    INSERT INTO history_bucket (date, bucket_idx, kwh, wh_start)
    VALUES ('2026-11-30', 1, 0.125, 1500.5)`

  await assert.rejects(
    () =>
      sql`INSERT INTO history_bucket (date, bucket_idx, kwh, wh_start)
          VALUES ('2026-11-30', 1, 0.999, 9999.5)`,
    (err: { code?: string }) => err.code === '23505', // unique_violation — the upsert idempotence guarantee
  )

  const rows = await sql`SELECT * FROM history_bucket WHERE date = '2026-11-30'`
  assert.equal(rows.length, 1)
  assert.equal(rows[0].kwh, 0.125)
})

test('NULL kwh/wh_start = no data (never a fake zero); no-data day has no fake metadata', async () => {
  await sql`
    INSERT INTO history_bucket (date, bucket_idx, kwh, wh_start)
    VALUES ('2026-11-30', 2, NULL, NULL)`
  const [row] = await sql`
    SELECT kwh, wh_start FROM history_bucket WHERE date = '2026-11-30' AND bucket_idx = 2`
  assert.equal(row.kwh, null)
  assert.equal(row.wh_start, null)

  await sql`
    INSERT INTO history_day (date, peak_w, last_wh, last_ts)
    VALUES ('2026-11-30', NULL, NULL, NULL)`
  const [day] = await sql`SELECT * FROM history_day WHERE date = '2026-11-30'`
  assert.equal(day.peak_w, null)
  assert.equal(day.last_wh, null)
  assert.equal(day.last_ts, null)
})

test('dates are stored verbatim as YYYY-MM-DD text, never re-derived', async () => {
  const col = await sql`
    SELECT data_type
      FROM information_schema.columns
     WHERE table_name = 'history_bucket' AND column_name = 'date'`
  assert.equal(col[0].data_type, 'text')

  await assert.rejects(
    () =>
      sql`INSERT INTO history_bucket (date, bucket_idx, kwh, wh_start)
          VALUES ('not-a-date', 0, NULL, NULL)`,
    (err: { code?: string; message?: string }) =>
      err.code === '23514' && (err.message ?? '').includes('date'),
  )
})

test('bucket_idx is constrained to 0..95 and day metadata is duplicate-free', async () => {
  await assert.rejects(
    () =>
      sql`INSERT INTO history_bucket (date, bucket_idx, kwh, wh_start)
          VALUES ('2026-11-30', 96, NULL, NULL)`,
    (err: { code?: string }) => err.code === '23514',
  )

  await assert.rejects(
    () =>
      sql`INSERT INTO history_day (date, peak_w, last_wh, last_ts)
          VALUES ('2026-11-30', 5000, 20000, 1764500000)`,
    (err: { code?: string }) => err.code === '23505',
  )
})

test('health handler confirms a live DB round-trip and counts rows (deep /api/health/db)', async () => {
  const report = await healthReport()
  if (!report.ok) throw new Error(`health report failed: ${report.error}`)
  assert.equal(report.db, 'reachable')
  assert.equal(typeof report.bucketRows, 'number')
  assert.equal(report.bucketRows! >= 2, true)
  assert.equal(report.dayRows! >= 1, true)
})

test('deep health handler returns JSON over the response contract', async () => {
  const res = await healthResponse()
  assert.equal(res.status, 200)
  assert.match(res.headers.get('content-type') ?? '', /application\/json/)
  const body = (await res.json()) as { ok: boolean; db: string }
  assert.equal(body.ok, true)
  assert.equal(body.db, 'reachable')
})

test('shallow liveness is a constant 200 with no DB fields, DB env or not', async () => {
  // pure shape: ok/service/uptimeSeconds/note, and NO db/row fields
  assert.deepEqual(Object.keys(liveHealth()).sort(), ['note', 'ok', 'service', 'uptimeSeconds'])
  const body = liveHealth()
  assert.equal(body.ok, true)
  assert.equal(body.service, 'solar-history')
  assert.equal(typeof body.uptimeSeconds, 'number')
  assert.match(body.note, /api\/health\/db/)

  // the response contract: 200 + JSON, no DB resolution involved
  const res = await liveHealthResponse()
  assert.equal(res.status, 200)
  assert.match(res.headers.get('content-type') ?? '', /application\/json/)
  const json = (await res.json()) as { ok: boolean; db?: string }
  assert.equal(json.ok, true)
  assert.equal(json.db, undefined, 'the shallow body must not carry DB state')
})

test('day metadata LEFT-JOIN query returns bucket rows with metadata (single query shape)', async () => {
  // The arrangement recorded in the PR: GET /history (ticket 02) is one query.
  const rows = await sql`
    SELECT b.date, b.bucket_idx, b.kwh, b.wh_start, d.peak_w, d.last_wh, d.last_ts
      FROM history_bucket b
      LEFT JOIN history_day d USING (date)
     WHERE b.date >= '2026-11-30' AND b.date <= '2026-11-30'
     ORDER BY b.bucket_idx`
  assert.equal(rows.length, 2) // the two inserted bucket rows
  assert.equal(rows[0].bucket_idx, 1)
  assert.equal(rows[1].bucket_idx, 2)
  assert.equal(rows[0].peak_w, null)
})
