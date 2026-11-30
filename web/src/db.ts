// db.ts — Postgres connection for the remote history store.
//
// The database URL never lives in the repo: it is injected by the Vercel
// Postgres (Neon-backed) integration as DATABASE_URL (plus POSTGRES_URL and
// friends). Locally, set DATABASE_URL to a disposable Postgres.
import postgres from 'postgres'

export const DATABASE_ENV_VARS = ['DATABASE_URL', 'POSTGRES_URL'] as const

export function databaseUrlEnvName(): string | null {
  for (const name of DATABASE_ENV_VARS) {
    if (process.env[name]) return name
  }
  return null
}

let cached: postgres.Sql | null = null

export function getSql(): postgres.Sql | null {
  if (cached) return cached
  let url: string | undefined
  for (const name of DATABASE_ENV_VARS) {
    url = process.env[name]
    if (url) break
  }
  if (!url) return null
  cached = postgres(url, { max: 5, connect_timeout: 10 })
  return cached
}

// Close the cached client (used by tests so node --test can exit cleanly).
export async function closeSql(): Promise<void> {
  const client = cached
  cached = null
  if (client) await client.end({ timeout: 5 })
}
