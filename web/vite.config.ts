import { defineConfig } from 'vite'
import { tanstackStart } from '@tanstack/react-start/plugin/vite'
import { nitro } from 'nitro/vite'
import viteReact from '@vitejs/plugin-react'
import tailwindcss from '@tailwindcss/vite'

// TanStack Start app: API routes plus the live dashboard page (`/`).
// Deployment: Nitro preset defaults to the local `node` server; on Vercel the
// `vercel` preset is auto-detected (zero-config, see
// https://nitro.build/deploy/providers/vercel). Deploy the repo with the
// Vercel project's Root Directory set to `web/`.
export default defineConfig({
  // `~` aliases map to src/ (matches the tsconfig paths entry; Vite needs
  // its own copy — the TS config alone does not affect module resolution).
  resolve: {
    alias: {
      '~': new URL('./src', import.meta.url).pathname,
    },
  },
  plugins: [tanstackStart(), nitro(), viteReact(), tailwindcss()],
})
