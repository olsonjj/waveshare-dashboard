// db-url.ts — the single place the database URL is resolved from env.
//
// The database URL never lives in the repo: it is injected by the Vercel
// Postgres (Neon-backed) integration as DATABASE_URL (plus POSTGRES_URL
// and friends). Locally, set DATABASE_URL to a disposable Postgres.
export const DATABASE_ENV_VARS = ['DATABASE_URL', 'POSTGRES_URL'] as const

export function databaseUrl(): string | undefined {
  for (const name of DATABASE_ENV_VARS) {
    const value = process.env[name]
    if (value) return value
  }
  return undefined
}
