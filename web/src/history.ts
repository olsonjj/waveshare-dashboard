// history.ts — GET /history?from=YYYY-MM-DD&to=YYYY-MM-DD (ticket 02).
//
// Unauthenticated, inclusive date-range read of the same rows POST /ingest
// stores. Dates are VERBATIM "YYYY-MM-DD" text end to end (the text range
// filter compares lexicographically = chronologically; nothing is parsed or
// re-derived). ONE statement — the LEFT JOIN recorded in the migration
// header, plus a UNION arm for day-only dates (history_day rows with zero
// bucket rows survive the read) — returns bucket rows with the day
// sidecar in a single round-trip; the JSON envelope echoes the ingest
// contract (v: 1; the same rows[]/days[] field shapes).
import { getSql } from './db.ts'
import { isVerbatimDate } from './ingest.ts'

// Sane span cap for the unauthenticated read: at most 366 distinct dates
// (one full leap-year) in one request. Ranges wider than this are rejected
// with a 400 so a naive client can't pull the whole table in one shot.
export const HISTORY_MAX_SPAN_DAYS = 366

export interface HistoryBucketRow {
  date: string
  bucket_idx: number
  kwh: number | null
  wh_start: number | null
}

export interface HistoryDay {
  date: string
  peak_w: number | null
  last_wh: number | null
  last_ts: number | null
}

export interface HistoryResponse {
  v: 1
  from: string
  to: string
  rows: HistoryBucketRow[]
  days: HistoryDay[]
}

type Validated<T> = { ok: true; value: T } | { ok: false; error: string }

// Inclusive range: from <= to (verbatim text compare), at most
// HISTORY_MAX_SPAN_DAYS distinct dates between the two boundaries.
export function parseHistoryRange(from: string | null, to: string | null): Validated<{ from: string; to: string }> {
  if (!from || !to) return { ok: false, error: 'from and to are required ("YYYY-MM-DD")' }
  if (!isVerbatimDate(from) || !isVerbatimDate(to))
    return { ok: false, error: 'from and to must be "YYYY-MM-DD" strings' }
  if (from > to) return { ok: false, error: 'from must be <= to' }
  // Date arithmetic is RANGE VALIDATION ONLY — the boundary strings are
  // mirrored verbatim everywhere else (query filter and response).
  const spanDays = Math.round(
    (Date.UTC(Number(to.slice(0, 4)), Number(to.slice(5, 7)) - 1, Number(to.slice(8, 10))) -
      Date.UTC(Number(from.slice(0, 4)), Number(from.slice(5, 7)) - 1, Number(from.slice(8, 10)))) /
      86_400_000,
  )
  if (spanDays + 1 > HISTORY_MAX_SPAN_DAYS)
    return { ok: false, error: `range must cover at most ${HISTORY_MAX_SPAN_DAYS} days` }
  return { ok: true, value: { from, to } }
}

export async function historyReport(from: string, to: string): Promise<{ status: number; body: HistoryResponse | { error: string } }> {
  const sql = getSql()
  if (!sql) return { status: 503, body: { error: 'database unconfigured' } }
  try {
    // The single documented query, extended with a second arm: bucket rows
    // with day-metadata in one LEFT JOIN (see the migration header), PLUS
    // day-only dates — a date known to history_day with zero bucket rows
    // (the pusher emits metadata-only batches for fully-empty days, and
    // resync backfills them; the read must not lose that metadata).
    const joined = await sql`
      SELECT date, bucket_idx, kwh, wh_start, peak_w, last_wh, last_ts, day_only
        FROM (SELECT b.date, b.bucket_idx, b.kwh, b.wh_start, d.peak_w, d.last_wh, d.last_ts, false AS day_only
               FROM history_bucket b
               LEFT JOIN history_day d USING (date)
              WHERE b.date >= ${from} AND b.date <= ${to}
              UNION ALL
              SELECT d.date, NULL::smallint, NULL, NULL, d.peak_w, d.last_wh, d.last_ts, true
                FROM history_day d
               WHERE d.date >= ${from} AND d.date <= ${to}
                 AND NOT EXISTS (SELECT 1 FROM history_bucket b WHERE b.date = d.date)) t
       ORDER BY date, bucket_idx`
    // last_ts is BIGINT: postgres.js types it as string — widen to number
    // (epoch seconds ≪ 2^53, lossless) to mirror the ingest contract shape.
    const rowOf = (r: (typeof joined)[number]): HistoryDay => ({
      date: r.date,
      peak_w: r.peak_w,
      last_wh: r.last_wh,
      last_ts: r.last_ts === null ? null : Number(r.last_ts),
    })
    const rows: HistoryBucketRow[] = []
    const days: HistoryDay[] = []
    const seenDates = new Set<string>()
    for (const r of joined) {
      if (!seenDates.has(r.date)) {
        seenDates.add(r.date)
        days.push(rowOf(r))
      }
      // day-only rows carry no bucket data (day_only from the UNION arm):
      // they contribute to days[] but never to rows[].
      if (!r.day_only) {
        rows.push({ date: r.date, bucket_idx: r.bucket_idx, kwh: r.kwh, wh_start: r.wh_start })
      }
    }
    return { status: 200, body: { v: 1, from, to, rows, days } }
  } catch (cause) {
    return { status: 500, body: { error: (cause as Error).message } }
  }
}

export async function historyResponse(request: Request): Promise<Response> {
  const url = new URL(request.url)
  const range = parseHistoryRange(url.searchParams.get('from'), url.searchParams.get('to'))
  if (!range.ok) return jsonError(400, range.error)
  const result = await historyReport(range.value.from, range.value.to)
  if (result.status !== 200) return jsonError(result.status, (result.body as { error: string }).error)
  return new Response(JSON.stringify(result.body, null, 2), {
    status: 200,
    headers: { 'content-type': 'application/json' },
  })
}

const jsonError = (status: number, error: string): Response =>
  new Response(JSON.stringify({ error }, null, 2), {
    status,
    headers: { 'content-type': 'application/json' },
  })
