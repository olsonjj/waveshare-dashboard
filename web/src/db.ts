// db.ts — Postgres connection for the remote history store.
//
// Env-URL resolution lives in db-url.ts (shared with db/migrate.ts); this
// module owns the app's pooled client.
import postgres from 'postgres'
import { databaseUrl } from './db-url.ts'

let cached: postgres.Sql | null = null

export function getSql(): postgres.Sql | null {
  if (cached) return cached
  const url = databaseUrl()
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
