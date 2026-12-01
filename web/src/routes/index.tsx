// routes/index.tsx — the live dashboard page (ticket: web dashboard, live
// data). The app was API-only; this is its first page route. All rendering
// logic lives in ~/dashboard.tsx; the CSS palette mirrors ui_tokens.h.
import { createFileRoute } from '@tanstack/react-router'
import Dashboard from '~/dashboard.tsx'

export const Route = createFileRoute('/')({
  component: Dashboard,
  head: () => ({
    meta: [{ title: 'Waveshare Solar Dashboard' }],
  }),
})
