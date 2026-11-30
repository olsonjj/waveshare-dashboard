// routes/ingest.ts — POST /ingest (the Rust pusher's INGEST_PATH; see
// server/src/remote_push.rs). Root path is pinned by the ingest contract.
import { createFileRoute } from '@tanstack/react-router'
import { ingestResponse } from '~/ingest'

export const Route = createFileRoute('/ingest')({
  server: {
    handlers: {
      POST: ({ request }) => ingestResponse(request),
    },
  },
})
