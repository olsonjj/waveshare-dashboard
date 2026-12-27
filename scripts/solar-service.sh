#!/bin/sh
# launchd entry point for the solar push server.
#
# Keep this script's behavior aligned with `just run`: server/ is the working
# directory and the gitignored root .env supplies the remote-history pusher.
set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT/server"

if [ -f "$ROOT/.env" ]; then
    set -a
    . "$ROOT/.env"
    set +a
fi

# Run the identified app-bundle executable. macOS Local Network privacy
# associates the permission with the bundle, not the ad-hoc-signed Rust
# binary under target/release.
exec "/Applications/Solar Push Server.app/Contents/MacOS/solar-push-server"
