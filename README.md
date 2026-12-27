# Solar Ops Dashboard

A wall-mounted solar-telemetry HMI for the **Waveshare ESP32-S3-Touch-LCD-7**
(800×480, 7", RGB + touch), built with PlatformIO / arduino-esp32 / LVGL 8.
The board is a **pure renderer**: an always-on host (the Mac) polls the
Enphase IQ Gateway, accumulates today's production, and pushes
ready-to-render screen state to the board once per second over a LAN TCP
socket. The board never performs a long radio pull — that was the root
cause of the panel's ghosting/tearing (see
[docs/GHOSTING_INVESTIGATION.md](docs/GHOSTING_INVESTIGATION.md) §8).

## Architecture

```
 Enphase IQ Gateway ──60 s HTTPS poll──>  Rust push server (Mac, server/)
                                             │ 15-min buckets + SQLite
                                             │ (today's state survives
                                             │  service restarts)
                                             └──1 s TCP push──────────>  ESP32-S3 + LVGL
                                                 newline-delimited JSON    (thin socket client
                                                 (complete screen state)     + renderer)
```

The push payload is a documented, versioned contract
(`"v":1` — `server/src/contract.rs`): current watts, today's yield,
today's peak, 7-day energy, the 96 15-minute generation buckets, and the
host's `epoch` (the board's **only** clock source: header clock and chart
now-line both derive from it). The board merges nothing — every line is
the complete screen state.

WiFi airtime on the board is a ~1 s connect plus millisecond receives,
which the one-variable ghosting experiments proved clean; the Envoy's
20–55 s TLS fetches were the trigger, and they now happen on the Mac.

Today's buckets are computed from deltas of the Envoy's cumulative
`whToday` counter (bucket-start baseline, live partial, straddle carry
across boundaries gated on sample freshness, gap gate leaves missed
buckets empty), ported from the retired board-side `solar_hist` module
and now living in `server/src/buckets.rs` with a Rust test suite that
mirrors the old Unity case list.

![Dashboard screenshot](docs/screenshot.png)

*Rendered by the host simulator (`firmware/hostsim/`) — the same
`dashboard_ui.cpp` the board runs, with canned sample data: the Solar
tab (top) and the History tab's Daily 30-day and Weekly 26-week views
(below). On hardware the same frames come off the 1 s push stream.*

## Layout

```
server/             Rust push service (`just run`)
├── src/            main.rs (wiring), config.rs, envoy.rs, buckets.rs,
│                   contract.rs, store.rs (SQLite), push.rs, clock.rs
├── tests/          socket-pusher integration test (fake board client)
├── config.example.toml   template for the gitignored config.toml
└── data/           solar.db — today's buckets (gitignored runtime state)

scripts/            launchd launcher + macOS app-bundle builder
launchd/            LaunchAgent plist template (macOS background service)
macos/              Info.plist for the signed Solar Push Server app bundle

firmware/            PlatformIO project for the board
├── platformio.ini   board config: 16 MB flash, OPI PSRAM, 921600-baud console
├── src/             application: main.cpp, dashboard_ui.cpp (renderer),
│                   push_client.cpp (socket client — the entire data layer)
├── include/         lv_conf.h + secrets.h (gitignored) + secrets_example.h
├── lib/             vendored: LVGL 8.4, ESP32_Display_Panel, IO expander, CH343
└── hostsim/         macOS SDL2 simulator of dashboard_ui.cpp + snapshot tooling

docs/                NOTES.md — bring-up record, experiments, decisions
demos/               Waveshare official examples clone (reference only, untracked)
```

## Quick start

Host service (macOS):

    brew install just        # task runner
    cargo --version || rustup default stable
    cd server
    cp config.example.toml config.toml    # fill in envoy_host + envoy_token
    cd .. && just run                     # foreground development; Ctrl-C to stop

`server/config.toml` carries the Envoy host + bearer token — it is
gitignored and never committed. The service creates and maintains
`server/data/solar.db` (today's buckets).

For a long-running background service on macOS, the login keychain needs a
**Developer ID Application** signing identity so the app bundle has a stable
identity macOS can grant Local Network access. Check with:

    security find-identity -v -p codesigning

Create one from Xcode > Settings > Accounts > Manage Certificates (or the
Apple Developer portal) if it is absent; `just service-install` stops with a
clear error rather than installing an app macOS cannot identify.

Then:

    just service-install   # build release, install LaunchAgent, start now
    just logs              # follow stdout/stderr; Ctrl-C stops tail only
    just service-status    # launchd state + pid

The agent lives at `~/Library/LaunchAgents/` and starts the server at login,
restarting it if it exits. `just service-install` also builds the signed app
`/Applications/Solar Push Server.app`; macOS Local Network privacy only
reliably permits an identified app bundle to reach the Envoy. If the logs
show `No route to host`, run `just service-authorize` and approve **Solar
Push Server** in System Settings > Privacy & Security > Local Network, then
rerun `just service-restart`. Rerun `just service-install` after code changes
to rebuild and reinstall the app. Logs are `server/data/logs/server.out.log` and
`server.err.log`. Use `just service-stop` / `just service-start` to pause and
resume it, or `just service-uninstall` to remove it. `just run` stops the
background service first, so the two never compete for SQLite or the listen
port; run `just service-start` when you return to background operation.

On macOS, the Envoy poller retries through Apple's `/usr/bin/curl` if the
system's Local Network filter blocks the server process (the token is
passed to curl on stdin). reqwest remains the primary HTTP path. The
background service's app-bundle identity needs Local Network permission;
without it, both reqwest and the curl child can fail with `No route to host`.

Board firmware:

    cp firmware/include/secrets_example.h firmware/include/secrets.h   # Wi-Fi + server IP
    just fw-flash          # USB-C port (see NOTES.md); monitor: just fw-monitor

`secrets.h` needs only the Wi-Fi credentials and the push server's LAN
address — Envoy credentials no longer live on the board at all.

The board's wall clock comes entirely from the pushed `epoch` (nudged
when drift > 5 s). The 921600-baud serial console keeps the `SNAPSHOT` /
`LVSNAP` frame-dump diagnostics from the ghosting investigation.

## ESP-IDF driver patch (ghosting fix)

The RGB panel driver (`esp_lcd`) ships precompiled with a bounce-buffer
desync bug ([espressif/esp-idf#19070](https://github.com/espressif/esp-idf/issues/19070))
that causes the persistent screen ghost. This repo carries the one-line
fix as a patch and documents how to rebuild + install the patched
`libesp_lcd.a`: see [patches/README.md](patches/README.md).

Remove this workaround once a tagged ESP-IDF release and an
arduino-esp32 core (3.3.13+) ship the fix upstream (it's already on
`release/v5.5`, not yet tagged).

## OTA updates

Push a tag and a linked board updates itself. CI
([`.github/workflows/release.yml`](.github/workflows/release.yml))
builds the firmware at the tagged commit — identity `<tag>-g<sha7>`,
with `firmware/include/secrets.h` generated from repository secrets —
and attaches `firmware.bin` to the GitHub Release. The push server
(`[ota]` in `server/config.toml`) fetches and SHA-256-verifies the asset
once, caches it under `server/data/ota/`, and streams it as paced
base64 chunks on the same 1 s push socket to any board whose hello
reports a different identity. The board writes the inactive OTA slot,
verifies the hash, reboots itself, and marks the image valid after a
sustained clean stream — a bad image rolls back via the bootloader. The
board still has no TLS/DNS/GitHub path: every byte arrives on the socket
it already holds.

Knobs (see `server/config.example.toml`): `enabled` (default off),
`mode` (`"auto"` offers, `"log-only"` only logs), `repo`/`tag`/`asset`,
and `chunk_size`/`ack_window` — the radio-pacing pair, tuned against
the panel-ghosting threshold. Auto mode is switched on only with the
pacing evidence from the runbook.

CI needs the repository secrets `FW_WIFI_SSID`, `FW_WIFI_PASS`, and
`FW_PUSH_SERVER_HOST` (plus optional `FW_PUSH_SERVER_PORT`, default
8421) to generate the gitignored `firmware/include/secrets.h` at
build time.

Manual USB flashing (`just fw-flash`) remains the bootstrap/recovery
path. Full detail: [docs/OTA_VALIDATION.md](docs/OTA_VALIDATION.md)
(the runbook: local-seed chain, CI releases, the pacing experiment, the
hands-off demo) and [specs/spec-ota.md](specs/spec-ota.md).

## Status

- [x] Bring-up (screen, touch, flashing) — 2024-11
- [x] LVGL dashboard UI (Solar tab live; tab 2 reserved for the upcoming
      Settings tab — the on-device GitHub idea is retired,
      `specs/spec-settings-tab.md`)
- [x] History tab: server retains past days in SQLite, pushes trailing
      30-day daily + 26-week Mon-Sun totals on the same `"v": 1` line
      (additive `history_days_kwh` / `history_weeks_kwh`); board renders
      Daily/Weekly bar charts + summary cards (`specs/spec-history-tab.md`)
- [x] Push rearchitecture: board = pure renderer, host = Rust push
      service; radio airtime = ~1 s connect + ms receives
- [x] 96-bucket (15-minute) generation bar chart, from the push stream
- [x] Wall clock from the pushed epoch (no build-stamp seed, no SNTP,
      no serial TIME — all retired with the poll paths)
- [x] Rust test suite (`just test`, 29 cases): bucket accumulator
      (straddle/gap/rollover/peak — the ported Unity case list), payload
      contract, Envoy parser, SQLite round-trip, socket pusher cadence
- [x] Offline indicator: header "NETWORK LOST" pill driven by the board's
      push-link state machine (shown when the link is refused/dropped/stale
      or a mid-run Wi-Fi handshake follows a drop; the boot handshake is
      tolerated so restarts don't flash; hidden once the 1 s stream resumes —
      the display keeps its last frame until then)

See [docs/NOTES.md](docs/NOTES.md) for the full record: board gotchas
(CAN-muxed USB, UART slide switch, 16 MB flash override), the noise
experiments (E1-E6), TLS characterization, and the poll→push design
decisions.
