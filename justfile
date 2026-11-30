# Solar dashboard tasks. The host service is Rust (server/), the board
# firmware is PlatformIO (firmware/). See README.md for the architecture.

# Run the push server (Ctrl-C to stop). Requires server/config.toml.
run:
    cd server && cargo run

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

# Host-side unit tests for the board's pure modules (the native Unity
# harness, firmware/platformio.ini [env:native] — currently the OTA
# receiver). Bare `pio test` would target the board env: default_envs
# governs test too, so pin the native env here.
test-fw:
    cd firmware && pio test -e native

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
# docs/OTA_VALIDATION.md step 1 (no GitHub involved: the cache is the
# same format the fetcher writes). The recipe BUILDS the image itself
# with FW_VERSION=<tag> from the current commit — the sidecar's
# composed identity can then never drift from the bytes in the .bin
# (a stale artifact built with a dev- identity, or from older edits,
# would embed an identity that never exact-matches and the server would
# re-offer it forever). Requires a CLEAN tree: a dirty build's identity
# carries '-dirty' for the same reason.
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
