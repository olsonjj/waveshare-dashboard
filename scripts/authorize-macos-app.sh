#!/bin/sh
# One-time Local Network authorization for the background app.
#
# The app must actually attempt an Envoy poll before macOS can grant Local
# Network access. Wait for that attempt (OTA startup can take a while), then
# wait for the user to approve the prompt instead of guessing with a fixed
# sleep. The caller starts the LaunchAgent afterward.
set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
APP="${1:-/Applications/Solar Push Server.app}"
LOG_DIR="$ROOT/server/data/logs"
OUT="$LOG_DIR/authorize.out.log"
ERR="$LOG_DIR/authorize.err.log"

mkdir -p "$LOG_DIR"
: > "$OUT"
: > "$ERR"

stop_app() {
    pkill -f "$APP/Contents/MacOS/solar-push-server-bin" 2>/dev/null || true
}
trap stop_app EXIT HUP INT TERM
stop_app

open -g -j --stdout "$OUT" --stderr "$ERR" -a "$APP"

echo "[authorize] waiting for the app to attempt an Envoy poll..."
attempted=
i=0
while [ "$i" -lt 180 ]; do
    if grep -q '\[poll\]' "$OUT" "$ERR" 2>/dev/null; then
        attempted=1
        break
    fi
    sleep 1
    i=$((i + 1))
done
if [ -z "$attempted" ]; then
    echo "[authorize] no Envoy poll attempt within 180s — see $OUT and $ERR" >&2
    exit 1
fi

cat <<'MSG'
[authorize] approve Solar Push Server in:
            System Settings > Privacy & Security > Local Network
MSG
printf '[authorize] press Enter after approving (or if access is already granted)... '
read -r _
