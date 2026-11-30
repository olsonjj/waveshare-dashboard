// router.tsx — required TanStack Start router entry.
// This is an API-only app (server routes, no page routes), so the router has
// no extra configuration; it exists because the Start build requires the
// router entry.
import { createRouter } from '@tanstack/react-router'
import { routeTree } from './routeTree.gen'

export function getRouter() {
  return createRouter({ routeTree })
}
