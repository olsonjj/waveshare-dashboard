// routes/api/health.ts — GET /api/health: SHALLOW liveness only.
//
// Deliberately never resolves a DB URL, opens a connection, or queries
// Postgres: deployed monitors can poll it freely without waking the
// (Neon-hosted) database, and it returns 200 even with DB env unset.
// The deep DB diagnostic (reachability + counts, 503 semantics) lives at
// GET /api/health/db — see routes/api/health/db.ts.
import { createFileRoute } from '@tanstack/react-router'
import { liveHealthResponse } from '~/health'

export const Route = createFileRoute('/api/health')({
  server: {
    handlers: {
      GET: () => liveHealthResponse(),
    },
  },
})
