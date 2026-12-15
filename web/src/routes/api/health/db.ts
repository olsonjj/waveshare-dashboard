// routes/api/health/db.ts — GET /api/health/db: the DEEP DB diagnostic,
// opt-in for humans/monitoring that truly need database status (the
// shallow GET /api/health liveness probe must never wake the DB).
// Retains the original semantics: 200 with row counts when reachable,
// 503 "unconfigured" when DB env is unset, 503 "unreachable" on failure.
import { createFileRoute } from '@tanstack/react-router'
import { healthResponse } from '~/health'

export const Route = createFileRoute('/api/health/db')({
  server: {
    handlers: {
      GET: () => healthResponse(),
    },
  },
})
