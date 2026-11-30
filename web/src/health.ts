// health.ts — DB-connection health check backing GET /api/health.
//
// Confirms the database is reachable and round-trips by counting the
// history tables (0 rows on a fresh schema, real counts after ingest).
// (.ts extension is the Node ESM convention here: this module is imported
// directly by test/db.test.ts, not only through the Vite build.)
import { getSql } from './db.ts'

export interface HealthReport {
  ok: boolean
  db: 'reachable' | 'unreachable' | 'unconfigured'
  bucketRows?: number
  dayRows?: number
  error?: string
}

export async function healthReport(): Promise<HealthReport> {
  const sql = getSql()
  if (!sql) {
    return { ok: false, db: 'unconfigured' }
  }
  try {
    const [row] = await sql`
      SELECT
        (SELECT COUNT(*) FROM history_bucket) AS bucket_rows,
        (SELECT COUNT(*) FROM history_day)    AS day_rows
    `
    return {
      ok: true,
      db: 'reachable',
      bucketRows: Number(row.bucket_rows),
      dayRows: Number(row.day_rows),
    }
  } catch (err) {
    return {
      ok: false,
      db: 'unreachable',
      error: (err as Error).message,
    }
  }
}

export async function healthResponse(): Promise<Response> {
  const body = await healthReport()
  return new Response(JSON.stringify(body, null, 2), {
    status: body.ok ? 200 : 503,
    headers: { 'content-type': 'application/json' },
  })
}
