// routes/history.ts — GET /history?from=...&to=... (unauthenticated read).
import { createFileRoute } from '@tanstack/react-router'
import { historyResponse } from '~/history'

export const Route = createFileRoute('/history')({
  server: {
    handlers: {
      GET: ({ request }) => historyResponse(request),
    },
  },
})
