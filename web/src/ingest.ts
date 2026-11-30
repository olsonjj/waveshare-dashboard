// ingest.ts — POST /ingest (spec-remote-history, ticket 02).
//
// Bearer-token-guarded batch upsert. The JSON shape is OWNED BY THE RUST
// PUSHER (server/src/remote_push.rs — IngestBatch/Prepared, path /ingest):
//   { "v": 1, "rows": [{date, bucket_idx, kwh, wh_start}], "days": [{date, peak_w, last_wh, last_ts}] }
// NULL = no data (never a fake zero); dates are verbatim "YYYY-MM-DD"
// text sent by the pusher, never re-derived. This module validates,
// then upserts the whole batch transactionally keyed on the
// history_bucket (date, bucket_idx) PK and the history_day (date) PK —
// so a repeated identical ingest changes nothing.
import { timingSafeEqual } from 'node:crypto'
import { getSql } from './db.ts'

export const INGEST_TOKEN_ENV_VAR = 'INGEST_TOKEN'

export interface IngestBucketRow {
  date: string
  bucket_idx: number
  kwh: number | null
  wh_start: number | null
}

export interface IngestDay {
  date: string
  peak_w: number | null
  last_wh: number | null
  last_ts: number | null
}

export interface IngestPayload {
  v: 1
  rows: IngestBucketRow[]
  days: IngestDay[]
}

const DATE_RE = /^[0-9]{4}-[0-9]{2}-[0-9]{2}$/

// Shape-level validity only (no Date parsing — the remote never re-derives
// dates; the pusher's host-local day math is authoritative).
export function isVerbatimDate(value: unknown): value is string {
  if (typeof value !== 'string' || !DATE_RE.test(value)) return false
  const month = Number(value.slice(5, 7))
  const day = Number(value.slice(8, 10))
  return month >= 1 && month <= 12 && day >= 1 && day <= 31
}

type Validated<T> = { ok: true; value: T } | { ok: false; error: string }

const err = (message: string) => ({ ok: false as const, error: message })

function parseRows(raw: unknown): Validated<IngestBucketRow[]> {
  if (!Array.isArray(raw)) return err('rows must be an array')
  const rows: IngestBucketRow[] = []
  for (const item of raw) {
    if (typeof item !== 'object' || item === null) return err('each row must be an object')
    const r = item as Record<string, unknown>
    if (!isVerbatimDate(r.date)) return err('row date must be a "YYYY-MM-DD" string')
    if (typeof r.bucket_idx !== 'number' || !Number.isInteger(r.bucket_idx) || r.bucket_idx < 0 || r.bucket_idx > 95)
      return err('row bucket_idx must be an integer 0..=95')
    if (r.kwh !== null && (typeof r.kwh !== 'number' || !Number.isFinite(r.kwh)))
      return err('row kwh must be a number or null')
    if (r.wh_start !== null && (typeof r.wh_start !== 'number' || !Number.isFinite(r.wh_start)))
      return err('row wh_start must be a number or null')
    rows.push({ date: r.date, bucket_idx: r.bucket_idx, kwh: r.kwh, wh_start: r.wh_start })
  }
  return { ok: true, value: rows }
}

function parseDays(raw: unknown): Validated<IngestDay[]> {
  if (!Array.isArray(raw)) return err('days must be an array')
  const days: IngestDay[] = []
  for (const item of raw) {
    if (typeof item !== 'object' || item === null) return err('each day must be an object')
    const d = item as Record<string, unknown>
    if (!isVerbatimDate(d.date)) return err('day date must be a "YYYY-MM-DD" string')
    if (d.peak_w !== null && (typeof d.peak_w !== 'number' || !Number.isInteger(d.peak_w)))
      return err('day peak_w must be an integer or null')
    if (d.last_wh !== null && (typeof d.last_wh !== 'number' || !Number.isInteger(d.last_wh)))
      return err('day last_wh must be an integer or null (sentinels sent verbatim)')
    if (d.last_ts !== null && (typeof d.last_ts !== 'number' || !Number.isInteger(d.last_ts)))
      return err('day last_ts must be an integer or null (sentinels sent verbatim)')
    days.push({ date: d.date, peak_w: d.peak_w, last_wh: d.last_wh, last_ts: d.last_ts })
  }
  return { ok: true, value: days }
}

// Validates the ingest envelope without ever widening the contract: v must
// be 1, rows/days arrays with the documented field types. Extra keys are
// ignored; anything absent or mistyped is rejected (400-class upstream).
export function parseIngestPayload(raw: unknown): Validated<IngestPayload> {
  if (typeof raw !== 'object' || raw === null || Array.isArray(raw)) return err('payload must be a JSON object')
  const body = raw as Record<string, unknown>
  if (body.v !== 1) return err('payload v must be 1 (the ingest contract version)')
  const rows = parseRows(body.rows)
  if (!rows.ok) return rows
  const days = parseDays(body.days)
  if (!days.ok) return days
  return { ok: true, value: { v: 1, rows: rows.value, days: days.value } }
}

// Timing-sensitive string comparison that leaks nothing about the expected
// token (the dummy compare keeps rejected-length requests on the same path).
function tokenMatches(expected: string, provided: string): boolean {
  const a = Buffer.from(expected, 'utf8')
  const b = Buffer.from(provided, 'utf8')
  if (a.length !== b.length) {
    timingSafeEqual(a, a)
    return false
  }
  return timingSafeEqual(a, b)
}

export interface IngestResult {
  ok: boolean
  status: number
  bucketRows?: number
  dayRows?: number
  error?: string
}

// One statement can't affect the same (date, bucket_idx) twice (Postgres
// rejects a second ON CONFLICT hit on the same row), so collapse any
// within-batch duplicate keys to their last occurrence — last-wins matches
// upsert semantics and keeps overlapping pushes harmless.
function dedupeRows(rows: IngestBucketRow[]): IngestBucketRow[] {
  const byKey = new Map<string, IngestBucketRow>()
  for (const row of rows) byKey.set(`${row.date}#${row.bucket_idx}`, row)
  return [...byKey.values()]
}

// The day sidecar is keyed on date alone — same within-batch reasoning.
function dedupeDays(days: IngestDay[]): IngestDay[] {
  const byDate = new Map<string, IngestDay>()
  for (const day of days) byDate.set(day.date, day)
  return [...byDate.values()]
}

// One transaction for the whole batch: rows keyed (date, bucket_idx), the
// day sidecar keyed (date) — a mid-batch failure rolls back everything, the
// one thing the ingest contract forbids is partial application.
export async function ingestReport(payload: IngestPayload): Promise<IngestResult> {
  const sql = getSql()
  if (!sql) return { ok: false, status: 503, error: 'database unconfigured' }
  try {
    const rows = dedupeRows(payload.rows)
    const days = dedupeDays(payload.days)
    await sql.begin(async (tx) => {
      if (rows.length > 0) {
        // postgres.js values helper generates the column list + tuples, so
        // the ON CONFLICT append is all this template adds.
        await tx`INSERT INTO history_bucket
            ${sql(rows, 'date', 'bucket_idx', 'kwh', 'wh_start')}
            ON CONFLICT (date, bucket_idx) DO UPDATE
              SET kwh = EXCLUDED.kwh, wh_start = EXCLUDED.wh_start`
      }
      if (days.length > 0) {
        await tx`INSERT INTO history_day
            ${sql(days, 'date', 'peak_w', 'last_wh', 'last_ts')}
            ON CONFLICT (date) DO UPDATE
              SET peak_w = EXCLUDED.peak_w, last_wh = EXCLUDED.last_wh, last_ts = EXCLUDED.last_ts`
      }
    })
    return { ok: true, status: 200, bucketRows: rows.length, dayRows: days.length }
  } catch (cause) {
    return { ok: false, status: 500, error: (cause as Error).message }
  }
}

const reject = (status: number, error: string): Response =>
  new Response(JSON.stringify({ error }, null, 2), {
    status,
    headers: { 'content-type': 'application/json' },
  })

export async function ingestResponse(request: Request): Promise<Response> {
  const token = process.env[INGEST_TOKEN_ENV_VAR]
  if (!token) return reject(503, `${INGEST_TOKEN_ENV_VAR} is not set — ingest is disabled`)
  const header = request.headers.get('authorization') ?? ''
  const provided = header.startsWith('Bearer ') ? header.slice('Bearer '.length) : ''
  if (!tokenMatches(token, provided)) return reject(401, 'invalid or missing bearer token')

  let raw: unknown
  try {
    raw = await request.json()
  } catch {
    return reject(400, 'request body must be valid JSON')
  }
  const payload = parseIngestPayload(raw)
  if (!payload.ok) return reject(400, payload.error)
  const result = await ingestReport(payload.value)
  if (!result.ok) return reject(result.status, result.error ?? 'ingest failed')
  return new Response(
    JSON.stringify(
      { ok: true, bucketRows: result.bucketRows, dayRows: result.dayRows },
      null,
      2,
    ),
    { status: 200, headers: { 'content-type': 'application/json' } },
  )
}
