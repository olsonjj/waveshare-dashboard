// routes/__root.tsx — required TanStack Start root route.
// API-only app: there are intentionally no page routes, so this root never
// renders a page. It only satisfies the required router-entry scaffolding.
import { createRootRoute } from '@tanstack/react-router'

export const Route = createRootRoute({})
