#!/usr/bin/env bash
# run.sh — test entry. First the pure seams that need no services
# (calendar helpers, test/dates.test.ts), then boots a disposable
# Postgres (Docker), runs the history schema migration seam and the
# deep health-handler seam against it, then confirms the BUILT app
# (`npm run build` output) serves GET /api/health as a DB-free liveness
# probe (200 even with DB env unset) while GET /api/health/db keeps the
# real DB round-trip plus its 503 branches (reachable / unreachable /
# unconfigured), all over real HTTP, and runs the ticket-02
# HTTP-boundary tests (POST /ingest + GET /history) against the same
# built app + disposable DB.
#
# Skipped cleanly (exit 0) when Docker is unavailable — the PR records it.
set -euo pipefail
cd "$(dirname "$0")/.."

echo "== calendar seam tests (pure, no services needed)"
node --test test/dates.test.ts

PG_CONTAINER=waveshare-history-ticket01-pg
PG_PORT="${PG_PORT:-15433}"
HTTP_PORT="${HTTP_PORT:-3999}"
BASE="http://localhost:$HTTP_PORT"

if ! docker info >/dev/null 2>&1; then
  echo "SKIP: docker daemon unavailable — disposable-Postgres tests (migration + health seams) not run"
  exit 0
fi

docker rm -f "$PG_CONTAINER" >/dev/null 2>&1 || true

# The pooled postgres client keeps the nitro node server's event loop
# alive past its graceful close ("Server closed successfully" yet the
# process lingers), so a bare kill+wait can block forever: TERM, give it
# a short grace, then KILL.
stop_server() {
  kill "$1" >/dev/null 2>&1 || true
  for _ in $(seq 1 20); do
    kill -0 "$1" 2>/dev/null || return 0
    sleep 0.1
  done
  kill -9 "$1" >/dev/null 2>&1 || true
  wait "$1" 2>/dev/null || true
}

cleanup() {
  [ -n "${SERVER_PID:-}" ] && stop_server "$SERVER_PID"
  docker rm -f "$PG_CONTAINER" >/dev/null 2>&1 || true
}
trap cleanup EXIT

docker run -d --name "$PG_CONTAINER" \
  -e POSTGRES_PASSWORD=test -e POSTGRES_DB=history \
  -p "$PG_PORT:5432" postgres:17-alpine >/dev/null

for _ in $(seq 1 60); do
  docker exec "$PG_CONTAINER" pg_isready -q -U postgres 2>/dev/null && break
  sleep 1
done
# pg_isready can pass between server restarts; wait for an actual query
# round-trip on the target database before continuing.
for _ in $(seq 1 30); do
  docker exec "$PG_CONTAINER" psql -q -U postgres -d history -c 'select 1' >/dev/null 2>&1 && break
  sleep 1
done
docker exec "$PG_CONTAINER" psql -q -U postgres -d history -c 'select 1'

export DATABASE_URL="postgresql://postgres:test@localhost:$PG_PORT/history"

echo "== build (npm run build)"
if lsof -i :"$HTTP_PORT" -sTCP:LISTEN >/dev/null 2>&1; then
  echo "FAIL: port $HTTP_PORT is already in use — free it or set HTTP_PORT"
  exit 1
fi
npm run build

echo "== seam tests (migration application + deep health handler vs disposable DB)"
node --test test/db.test.ts

echo "== migrate CLI: second run is a no-op (up to date)"
node db/migrate.ts | grep -q 'up to date'

echo "== built app: GET /api/health liveness (DB-free) + GET /api/health/db deep round-trip over HTTP"
PORT="$HTTP_PORT" DATABASE_URL="$DATABASE_URL" INGEST_TOKEN=testtoken node .output/server/index.mjs >/tmp/wh-health-server.log 2>&1 &
SERVER_PID=$!
for _ in $(seq 1 30); do
  curl -s "$BASE/api/health" >/tmp/wh-health.json 2>/dev/null && grep -q '"ok"' /tmp/wh-health.json && break
  sleep 1
done
cat /tmp/wh-health.json
# shallow: constant 200 liveness, and NO DB fields in the body
grep -q '"ok": true' /tmp/wh-health.json
grep -q '"service": "solar-history"' /tmp/wh-health.json
! grep -q '"db"' /tmp/wh-health.json
STATUS_SHALLOW=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/api/health")
[ "$STATUS_SHALLOW" = "200" ]
# deep: the real DB round-trip lives at /api/health/db
curl -s "$BASE/api/health/db" >/tmp/wh-health-db.json
cat /tmp/wh-health-db.json
grep -q '"ok": true' /tmp/wh-health-db.json
grep -q '"db": "reachable"' /tmp/wh-health-db.json
STATUS_DEEP=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/api/health/db")
[ "$STATUS_DEEP" = "200" ]
echo "built app two-tier health routes OK"

echo "== built app: ticket-02 HTTP boundary (POST /ingest + GET /history) vs disposable DB"
TEST_BASE_URL="$BASE" TEST_INGEST_TOKEN=testtoken node --test test/api.test.ts

echo "== restart the app without INGEST_TOKEN: health stays up, ingest refuses (503)"
stop_server "$SERVER_PID"
SERVER_PID=""
PORT="$HTTP_PORT" DATABASE_URL="$DATABASE_URL" node .output/server/index.mjs >/tmp/wh-ingest-notoken.log 2>&1 &
SERVER_PID=$!
sleep 1
for _ in $(seq 1 30); do
  curl -s "$BASE/api/health" >/dev/null 2>&1 && break
  sleep 1
done
STATUS_NOTOKEN=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/api/health")
[ "$STATUS_NOTOKEN" = "200" ]
STATUS_NOTOKEN_INGEST=$(curl -s -o /dev/null -w '%{http_code}' \
  -X POST "$BASE/ingest" -H 'content-type: application/json' -d '{"v":1,"rows":[],"days":[]}')
[ "$STATUS_NOTOKEN_INGEST" = "503" ]
echo "ingest disabled without INGEST_TOKEN OK (503)"

stop_server "$SERVER_PID"
SERVER_PID=""

echo "== built app with an unreachable DB URL: /api/health/db degrades to 503 (unreachable), /api/health stays 200 (DB-free liveness)"
# port 9 (discard) with nothing listening → connect refused, deterministic
PORT="$HTTP_PORT" DATABASE_URL="postgresql://postgres:test@localhost:9/unreachable" \
  node .output/server/index.mjs >/tmp/wh-health-server-unreach.log 2>&1 &
SERVER_PID=$!
sleep 1
for _ in $(seq 1 30); do
  curl -s "$BASE/api/health" >/tmp/wh-health-unreach.json 2>/dev/null && grep -q '"ok"' /tmp/wh-health-unreach.json && break
  sleep 1
done
cat /tmp/wh-health-unreach.json
# shallow liveness stays DB-independent: 200, no DB fields
grep -q '"service": "solar-history"' /tmp/wh-health-unreach.json
! grep -q '"db"' /tmp/wh-health-unreach.json
STATUS_UNREACH_SHALLOW=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/api/health")
[ "$STATUS_UNREACH_SHALLOW" = "200" ]
# deep diagnostic hits the refused connection: 503 unreachable
curl -s --max-time 30 "$BASE/api/health/db" >/tmp/wh-health-db-unreach.json
cat /tmp/wh-health-db-unreach.json
grep -q '"db": "unreachable"' /tmp/wh-health-db-unreach.json
STATUS_UNREACH_DEEP=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/api/health/db")
[ "$STATUS_UNREACH_DEEP" = "503" ]
echo "503 unreachable on the deep endpoint + 200 DB-free liveness OK"

stop_server "$SERVER_PID"
SERVER_PID=""

echo "== built app without DB config: /api/health stays 200 (DB-free liveness), /api/health/db degrades to 503 (unconfigured, no fake data)"
env -u DATABASE_URL -u POSTGRES_URL PORT="$HTTP_PORT" node .output/server/index.mjs >/tmp/wh-health-server-nodb.log 2>&1 &
SERVER_PID=$!
sleep 1
for _ in $(seq 1 30); do
  curl -s "$BASE/api/health" >/tmp/wh-health-nodb.json 2>/dev/null && grep -q '"ok"' /tmp/wh-health-nodb.json && break
  sleep 1
done
cat /tmp/wh-health-nodb.json
# shallow liveness is fully DB-independent: still 200, no DB fields
STATUS_NO_DB_SHALLOW=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/api/health")
grep -q '"service": "solar-history"' /tmp/wh-health-nodb.json
! grep -q '"db"' /tmp/wh-health-nodb.json
[ "$STATUS_NO_DB_SHALLOW" = "200" ]
# deep diagnostic keeps the unconfigured 503 semantics
curl -s "$BASE/api/health/db" >/tmp/wh-health-db-nodb.json
grep -q '"db": "unconfigured"' /tmp/wh-health-db-nodb.json
STATUS_NO_DB_DEEP=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/api/health/db")
[ "$STATUS_NO_DB_DEEP" = "503" ]
echo "503 unconfigured on the deep endpoint + 200 DB-free liveness OK"
