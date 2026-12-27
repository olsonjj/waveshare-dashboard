# Solar dashboard tasks. The host service is Rust (server/), the board
# firmware is PlatformIO (firmware/). See README.md for the architecture.

# Load the gitignored root .env into every recipe's env (no-op if absent).
# This is how `just run` picks up REMOTE_URL/PUSH_TOKEN for the remote
# history pusher — set them once in .env, then plain `just run` is the
# complete launch posture.
set dotenv-load := true

repo_root := justfile_directory()
# Export so recipes can quote this as a shell value; paths may contain spaces,
# ampersands, or other shell/XML metacharacters.
export SOLAR_REPO_ROOT := repo_root
service_label := "com.johnolson.waveshare-solar"
service_plist := env_var("HOME") + "/Library/LaunchAgents/" + service_label + ".plist"
app_bundle := "/Applications/Solar Push Server.app"

# Run the push server in the foreground for development (Ctrl-C to stop).
# Stops the launchd service first so the two never share SQLite or the TCP
# listen port. Requires server/config.toml.
# With root .env present, the remote-history pusher is live; without it,
# the pusher logs "remote history push disabled" and everything else is
# unaffected (board serving, OTA, SQLite).
run: service-stop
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

# Install (or reinstall) the macOS LaunchAgent and start it. The release
# binary is rebuilt first so the service never runs stale code by accident.
service-install: build-release service-stop
    @mkdir -p server/data/logs "$HOME/Library/LaunchAgents"
    @chmod +x scripts/solar-service.sh scripts/build-macos-app.sh
    @scripts/build-macos-app.sh "{{app_bundle}}"
    @cp launchd/{{service_label}}.plist.in "{{service_plist}}"
    @plutil -remove ProgramArguments "{{service_plist}}"
    @plutil -insert ProgramArguments -array "{{service_plist}}"
    @plutil -insert ProgramArguments.0 -string "$SOLAR_REPO_ROOT/scripts/solar-service.sh" "{{service_plist}}"
    @plutil -replace WorkingDirectory -string "$SOLAR_REPO_ROOT/server" "{{service_plist}}"
    @plutil -replace StandardOutPath -string "$SOLAR_REPO_ROOT/server/data/logs/server.out.log" "{{service_plist}}"
    @plutil -replace StandardErrorPath -string "$SOLAR_REPO_ROOT/server/data/logs/server.err.log" "{{service_plist}}"
    @plutil -lint "{{service_plist}}"
    @launchctl bootstrap "gui/$(id -u)" "{{service_plist}}"
    @echo "[service] started — logs: just logs"

# Start the installed service (no-op if it is already running).
service-start:
    @test -f "{{service_plist}}" || { \
        echo "[service] not installed — run: just service-install" >&2; exit 1; }
    @test -x "{{app_bundle}}/Contents/MacOS/solar-push-server" || { \
        echo "[service] app bundle missing — run: just service-install" >&2; exit 1; }
    @if ! launchctl print "gui/$(id -u)/{{service_label}}" >/dev/null 2>&1; then \
        launchctl bootstrap "gui/$(id -u)" "{{service_plist}}"; \
    elif launchctl print "gui/$(id -u)/{{service_label}}" | grep -q "state = running"; then \
        echo "[service] already running"; \
    else \
        launchctl kickstart "gui/$(id -u)/{{service_label}}"; \
    fi

# Stop and unload the service for this login session. Idempotent; the plist
# remains installed and the service returns at the next login.
service-stop:
    @launchctl bootout "gui/$(id -u)/{{service_label}}" 2>/dev/null || true

# Restart the installed service (starts it if currently stopped).
service-restart: service-stop service-start

# Show launchd's state, pid, and exit information for the service.
service-status:
    @launchctl print "gui/$(id -u)/{{service_label}}"

# Open the app once so macOS can register Local Network access. Approve
# the prompt if it appears, then restart the background service.
service-authorize: service-stop
    @echo "[service] opening Solar Push Server — approve Local Network access if prompted"
    @open -g -j -a "{{app_bundle}}"
    @sleep 5
    -@pkill -f "{{app_bundle}}/Contents/MacOS/solar-push-server-bin"
    @sleep 1
    just service-start

# Stop the service and remove its installed plist and app bundle.
service-uninstall: service-stop
    @rm -f "{{service_plist}}"
    @rm -rf "{{app_bundle}}"
    @echo "[service] uninstalled"

# Watch the launchd service logs. Ctrl-C stops tail, not the service.
logs:
    @mkdir -p server/data/logs
    @touch server/data/logs/server.out.log server/data/logs/server.err.log
    @tail -n 200 -F server/data/logs/server.out.log server/data/logs/server.err.log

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
