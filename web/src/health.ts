// health.ts — the two-tier GET /api/health posture.
//
// SHALLOW liveness (GET /api/health): a cheap, constant 200 that never
// resolves a DB URL, opens a connection, or queries Postgres — deployed
// monitors and uptime checks can poll it freely without waking the
// (Neon-hosted) database, and it stays healthy even with DB env unset.
//
// DEEP diagnostic (GET /api/health/db, same module): the original
// reachability + counts round-trip, opt-in for humans/monitoring that
// truly need DB status — 503 when the DB env is unset ("unconfigured")
// or unreachable, 200 with row counts when reachable. (.ts extension is
// the Node ESM convention here: this module is imported directly by
// test/db.test.ts, not only through the Vite build.)
import { getSql } from './db.ts'

export interface LiveHealth {
  ok: true
  service: string
  uptimeSeconds: number
  note: string
}

export interface HealthReport {
  ok: boolean
  db: 'reachable' | 'unreachable' | 'unconfigured'
  bucketRows?: number
  dayRows?: number
  error?: string
}

/// The shallow liveness body: no DB env resolution, no connection, no
/// query — safe to poll at any frequency. `uptimeSeconds` is the only
/// non-constant field (process uptime, not DB state).
export function liveHealth(): LiveHealth {
  return {
    ok: true,
    service: 'solar-history',
    uptimeSeconds: Math.round(process.uptime()),
    note: 'liveness only — DB status is at GET /api/health/db',
  }
}

export async function liveHealthResponse(): Promise<Response> {
  return new Response(JSON.stringify(liveHealth(), null, 2), {
    status: 200,
    headers: { 'content-type': 'application/json' },
  })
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
