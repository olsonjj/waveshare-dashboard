// db.migrate — applies SQL migrations from db/migrations/ in filename order,
// once each (tracked in _migrations). Run: `node db/migrate.ts` with
// DATABASE_URL (or POSTGRES_URL) in the environment.
//
// Each unapplied file runs wrapped in its own transaction, so a failing
// migration never leaves a half-applied schema.
import { readdirSync, readFileSync } from 'node:fs'
import { fileURLToPath } from 'node:url'
import { dirname, join } from 'node:path'
import postgres from 'postgres'

const DATABASE_ENV_VARS = ['DATABASE_URL', 'POSTGRES_URL'] as const

export function databaseUrl(): string | undefined {
  for (const name of DATABASE_ENV_VARS) {
    const value = process.env[name]
    if (value) return value
  }
  return undefined
}

const here = dirname(fileURLToPath(import.meta.url))
const migrationsDir = join(here, 'migrations')

export async function runMigrations(sql: postgres.Sql): Promise<string[]> {
  await sql.unsafe(
    'CREATE TABLE IF NOT EXISTS _migrations (filename TEXT PRIMARY KEY, applied_at TIMESTAMPTZ NOT NULL DEFAULT now())',
  )
  const applied = await sql.unsafe('SELECT filename FROM _migrations')
  const appliedNames = new Set(applied.map((r) => r.filename))

  const files = readdirSync(migrationsDir)
    .filter((f) => f.endsWith('.sql'))
    .sort()

  const ran: string[] = []
  for (const file of files) {
    if (appliedNames.has(file)) continue
    const contents = readFileSync(join(migrationsDir, file), 'utf8')
    try {
      await sql.begin(async (tx) => {
        await tx.unsafe(contents)
        await tx.unsafe('INSERT INTO _migrations (filename) VALUES ($1)', [file])
      })
      ran.push(file)
    } catch (err) {
      throw new Error(`migration ${file} failed: ${(err as Error).message}`)
    }
  }
  return ran
}

export async function applyPendingMigrations(): Promise<string[]> {
  const url = databaseUrl()
  if (!url) {
    throw new Error(
      `${DATABASE_ENV_VARS.join(' or ')} not set — configure it in the environment`,
    )
  }
  const sql = postgres(url, { max: 1, connect_timeout: 10 })
  try {
    return await runMigrations(sql)
  } finally {
    await sql.end()
  }
}

// CLI entry: `node db/migrate.ts`
if (
  process.argv[1] !== undefined &&
  fileURLToPath(import.meta.url) === process.argv[1]
) {
  applyPendingMigrations()
    .then((ran) => {
      for (const f of ran) console.log(`applied ${f}`)
      if (ran.length === 0) console.log('up to date')
    })
    .then(
      () => process.exit(0),
      (err) => {
        console.error(err.message)
        process.exit(1)
      },
    )
}
