import { defineConfig } from 'vite'
import { tanstackStart } from '@tanstack/react-start/plugin/vite'
import { nitro } from 'nitro/vite'
import viteReact from '@vitejs/plugin-react'

// API-only TanStack Start app (server routes, no page routes).
// Deployment: Nitro preset defaults to the local `node` server; on Vercel the
// `vercel` preset is auto-detected (zero-config, see
// https://nitro.build/deploy/providers/vercel). Deploy the repo with the
// Vercel project's Root Directory set to `web/`.
export default defineConfig({
  plugins: [tanstackStart(), nitro(), viteReact()],
})
