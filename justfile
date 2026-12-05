# Solar dashboard tasks. The host service is Rust (server/), the board
# firmware is PlatformIO (firmware/). See README.md for the architecture.

# Load the gitignored root .env into every recipe's env (no-op if absent).
# This is how `just run` picks up REMOTE_URL/PUSH_TOKEN for the remote
# history pusher — set them once in .env, then plain `just run` is the
# complete launch posture.
set dotenv-load := true

# Run the push server (Ctrl-C to stop). Requires server/config.toml.
# With root .env present, the remote-history pusher is live; without it,
# the pusher logs "remote history push disabled" and everything else is
# unaffected (board serving, OTA, SQLite).
run:
    @sh -c '[ -f .env ] || echo "[just] no root .env — remote-history pusher will stay disabled (see justfile header)"'
    cd server && cargo run

# Manual remote-history (re)sync from the same gitignored .env.
#   just resync --full   → re-push every local day (idempotent upsert)
#   just resync --from 2026-11-28 → re-push from that date on
# Safe while `just run` is active: same-key upserts converge.
resync *args:
    @sh -c '[ -f .env ] || { echo "[just] no root .env — nothing to sync toward" >&2; exit 1; }'
    cd server && REMOTE_URL="$(sed -n 's/^REMOTE_URL=//p' ../.env)" \
        PUSH_TOKEN="$(sed -n 's/^PUSH_TOKEN=//p' ../.env)" \
        ./target/debug/solar-push-server resync {{args}}

# Compile-check + build the server (debug).
build:
    cd server && cargo build

# Release-build the server.
build-release:
    cd server && cargo build --release

# Rust unit + integration tests (bucket accumulator, contract, Envoy
# parser, SQLite store, socket pusher).
test:
    cd server && cargo test

# Host-side unit tests for the board's pure modules (native Unity harness).

test-fw:
    cd firmware && pio test -e native

# Web unit-test seam (pure calendar helpers) — no Docker or build needed;
# the full web suite (incl. these) runs via `cd web && npm test`.
test-web:
    cd web && node --test test/dates.test.ts

# Build the board firmware.
fw-build:
    cd firmware && pio run

# Build + flash the board firmware over the USB-C port.
fw-flash:
    cd firmware && pio run -t upload

# Serial console (921600 baud).
fw-monitor:
    cd firmware && pio device monitor

# Seed the server's OTA release cache — the local-test path for
# docs/OTA_VALIDATION.md step 1 (no GitHub involved). Builds the image
# with FW_VERSION=<tag> from the current commit so the sidecar identity
# can never drift from the .bin bytes. Requires a CLEAN tree: a dirty
# build's identity carries '-dirty' and will never exact-match.
ota-seed tag:
    #!/bin/sh
    set -e
    [ -z "$(git status --porcelain)" ] || { echo "working tree is dirty — commit (or stash) first: a dirty build's identity carries '-dirty' and will never exact-match the release" >&2; exit 1; }
    echo "building firmware with FW_VERSION={{tag}} (pio run)..."
    (cd firmware && FW_VERSION={{tag}} pio run >/dev/null)
    bin="firmware/.pio/build/waveshare-esp32-s3-lcd7/firmware.bin"
    [ -f "$bin" ] || { echo "no image at $bin — the build failed" >&2; exit 1; }
    sha=$(git rev-parse --short=7 HEAD)
    dir="server/data/ota"
    mkdir -p "$dir"
    cp "$bin" "$dir/{{tag}}.bin"
    shasum -a 256 "$bin" | cut -d' ' -f1 > /tmp/.ota-seed-sha
    printf '{"fw":"{{tag}}-g%s","sha256":"%s"}\n' "$sha" "$(cat /tmp/.ota-seed-sha)" > "$dir/{{tag}}.json"
    echo "seeded $dir/{{tag}}.bin + sidecar (identity {{tag}}-g$sha) — set [ota] tag = \"{{tag}}\" in server/config.toml and restart the server"
