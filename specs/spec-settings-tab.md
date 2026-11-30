# Spec: Settings tab — on-screen endpoint configuration for the push server

**Status:** Draft — not started
**Date:** 2026-11-21
**Replaces:** tab 2 outright — the on-device GitHub idea is **retired**
(never built beyond a design placeholder; no data path since the poll→push
rearchitecture; the WAN TLS filtering blocker is unresolved and
deprioritized, `docs/NOTES.md` §real-data). The GitHub panel, header button
mark, `2 REPOS` pill, and the octocat canvas (`make_gh_icon`) are removed.
**Supersedes-note:** `spec.md` §"board is a pure renderer" unchanged; this
only adds a UI + config surface on top of `push_client` and retires the
GitHub placeholder.

---

## Problem Statement

Tab 2 of the dashboard ("GitHub") is a design-only placeholder: an empty body
behind a header button with a GitHub mark and a `2 REPOS` pill. That feature
is now **retired** (see Status). Meanwhile the
push-server endpoint (`PUSH_SERVER_HOST` / `PUSH_SERVER_PORT`,
`firmware/include/secrets.h`) is **compile-time only**: changing which host
pushes to the board means editing `secrets.h`, rebuilding, and reflashing
(~40 s flash, board downtime). There is also no way for a non-developer user
in front of the panel to see or change where the board listens for its data.

The user wants tab 2 to become a **Settings** screen that shows the current
socket-server host/port and allows editing it on-device with an on-screen
keyboard, saving it so it persists across reboots.

## Solution

A new Settings tab in `dashboard_ui.cpp` backed by two LVGL primitives already
enabled in both `lv_conf.h` copies: `lv_textarea` (`LV_USE_TEXTAREA 1`) and
`lv_keyboard` (`LV_USE_KEYBOARD 1`). The endpoint moves to **NVS persistence**
(Arduino `Preferences`, namespace `"pushcfg"`) with the `secrets.h` values as
factory defaults, and `push_client.cpp` gains a runtime reconfigure entry
point that disconnects and reconnects using the saved endpoint.

Opening the Settings tab enters a **settings session**: the Solar tab's live
widgets (chart, data cards) are removed from the screen and push-data UI
updates are temporarily suspended, so the panel runs at its background floor
while the user edits (see "Settings session" below and the load note in
Implementation Decisions).

## Settings session (user's stated assumption, made explicit)

While the Settings tab is open:

1. **The Solar tab's content is removed (`lv_obj_del`) on entry** — chart
   card, cards, pills; rebuilt on exit. Nothing renders that isn't needed.
2. **Push-data application is paused:** `dashboard_ui_set_*` setters become
   buffered-no-ops (one-line early return, same pattern as the coalesce
   buffer, commit 18e8e5f) while the session is active. The TCP push stream
   itself **stays connected** — only UI application stops. (The board remains
   a pure renderer; no new WiFi behavior, no new latency on the link.)
3. On exit (successful save, cancel, or leaving the tab): setters re-arm,
   the Solar tab widgets rebuild, and the next push restores the screen. If
   the save succeeded, the renderer may briefly show LOST pill via the normal
   `report_link` path while the socket reconnects to the new endpoint — that
   is correct behavior, not an artifact.

## User Stories

1. As a homeowner, I want to see the push server's IP address and port on the panel, so that I can confirm where the board gets its data.
2. As a homeowner, I want to edit the IP and port with an on-screen keyboard, so that I can point the board at a new server without a computer.
3. As a homeowner, I want to save that endpoint and have it survive reboots, so that the setting is permanent, not a gesture away from being lost.
4. As a homeowner, I want a Cancel affordance that discards my edits, so that a half-typed IP can never clobber a working endpoint.
5. As a homeowner, I want immediate feedback after saving (connecting → LINKED), so that I know the board reconnected to the new server.
6. As a homeowner, I want validation before save (dotted-quad IP, port 1–65535), so that I cannot strand the board on a malformed endpoint.
7. As an operator, I want the settings session to remove the Solar widgets and pause data application, so that the CPU/LVGL load while editing is minimized and incoming pushes never stomp the fields I'm typing in.
8. As an operator, I want the push link to survive a settings session when I cancel, so that editing is risk-free.
9. As a developer, I want the endpoint stored as `(host, port)` strings in NVS with `secrets.h` as factory default, so that first-boot behavior is unchanged and the diff is additive.
10. As a developer, I want `push_client` to expose one reconfigure function, so that the UI layer never touches socket internals.

## Implementation Decisions

- **UI (all in `dashboard_ui.cpp`, tokens in `ui_tokens.h`):**
  - Header tab 2 becomes ⚙ `SETTINGS`, reusing the existing tab machinery
    (`select_tab` hide/show panel switch). GitHub assets deleted:
    `panel_github` body, the octocat canvas (`make_gh_icon` — confirm no
    other users first), the GitHub mark + `2 REPOS` pill, and the GITHUB OPS
    tab copy. New icon: `LV_SYMBOL_SETTINGS` from the built-in font (ships
    free, no custom canvas) — decided; the icon open question is closed.
    No live/lozenge pill needed on this tab; the header's existing
    signal-bars + sync chip remain global.
  - Body (replaces the empty placeholder):
    - Status row: `SERVER` label + value label showing `host:port` (read-only
      truth = what `push_client` is configured with), plus the session link
      state (LINKED / LOST) — reuse the NETWORK LOST pill styling.
    - Two one-line `lv_textarea` fields (Host, Port) with click-to-edit.
    - `SAVE` and `CANCEL` buttons (hand-rolled style consistent with header
      buttons; zeroed paddings — v2 gotcha 1).
    - `lv_keyboard`: shown overlaying the lower ~55% of the screen only while
      a textarea is focused; `LV_KEYBOARD_MODE_TEXT` for host (needs `.`),
      a custom number-only user map for port; hidden on save/cancel/blur.
      ASCII only in all labels (v2 gotcha 4 — no `—`).
  - While the keyboard overlay is up, Solar-tab content is not on screen at
    all — no z-order fights with the header (header rows are 52 px; place the
    keyboard below/over body only, never hide the tab buttons so the user can
    always tap back to Solar).
- **Persistence (`Preferences`, namespace `"pushcfg"`):**
  - Keys: `host` (string, max 63 chars incl. NUL), `port` (u16).
  - Read once at `push_client` init; empty/absent → `secrets.h` factory
    values. Save writes both keys atomically (write port only after host
    validates; both-or-nothing via validate-before-write).
  - No migration needed (namespace is new).
- **Runtime reconfigure (`push_client.cpp`):**
  - New public API: `bool push_client_reconfigure(const char *host,
    uint16_t port)` — stores the new pair in module config, closes the
    current socket, lets the existing retry ladder reconnect to the new
    endpoint; returns `false` (and changes nothing) if `host` is
    null/empty/oversized or `port` == 0.
  - The staleness watchdog, boot-grace, and backoff logic are untouched.
- **Validation (before NVS write / reconfigure):**
  - Host: `inet_aton`-style dotted quad (4 quads 0–255, exactly 3 dots). Keep
    it IP-only for v1; hostnames are a documented non-goal (avoids DNS on the
    board and regex-style parsing).
  - Port: 1–65535, digits only.
  - Identical endpoint → still allowed to save, but `reconfigure` skips the
    disconnect/reconnect when the pair is unchanged (no gratuitous LOST
    blip).
- **Load note (honest):** the settings session removes the concurrent 1 Hz
  data invalidation and all chart/card rendering while editing, which is the
  correct correctness fix (nothing stomps the textareas). It does **not**
  reduce the per-keystroke render cost: in full-refresh mode any invalidation
  is a ~410 ms whole-screen render, so typing will be ~2 keys/sec. That is
  acceptable for a rarely-used settings screen and is exactly the
  interaction-latency trigger documented in `PERFORMANCE.md` Step 1 — if
  typing feels bad, the fix is PERFORMANCE Step 2 (partial refresh), whose
  showcase user would be this screen. Do not solve it here.
- **Serial fallback (still built, tiny):** a `PUSH host:port` console command
  (mirrors the existing `TIME` command) that applies the same
  validate→persist→reconfigure path. Cheap; useful when the panel is
  otherwise unattended.

## Out of Scope

- WiFi SSID/password editing (radio profile, backoff ladder, and secrets stay
  `secrets.h`-owned; a bad SSID on-device is a much worse failure mode than a
  bad endpoint, which the Cancel + validation guard).
- Hostnames/DNS for the push endpoint (IP literal only in v1).
- Any change to the push JSON contract, server, or WiFi policies.
- Partial refresh / render transport changes (PERFORMANCE.md Step 2 owns that
  decision, separate trigger).

## Testing

- Native/hostsim: validation function unit-tested (quads, bounds, edge cases);
  settings-session enter/exit arms/disarms setters (hostsim snapshot before/
  during/after).
- HITL: edit → save → reboot → endpoint survives; cancel mid-edit → link
  never drops; save → LOST pill → LINKED to the new endpoint; typing
  responsiveness eyeballed on the panel (record the feel in NOTES.md as
  evidence for/against the PERFORMANCE Step 2 trigger).

## Risks

- **Keypress latency feels worse than acceptable** → do not hack around it
  here; it is the documented Step 2 trigger (or fall back to serial `PUSH`
  only, spec unchanged otherwise).
- **Mid-save reboot** → validate-before-write ordering means worst case is
  the endpoint is half-written? No — write host, then port, then reconfigure;
  on boot, if either key is absent, fall back to `secrets.h` (defaults are
  always sane).
- **Keyboard theme clash** → the default `lv_theme` keyboard styling on the
  dark theme needs a pass; verify in hostsim snapshot before HITL.

## Open Questions

- [ ] Does the settings session pause the 1 s link-state reporting too, or
      only data setters? (Recommendation: pause data setters only; link state
      in the Settings body itself is *useful* feedback.)
- [ ] Should `PUSH host:port` live even if the keyboard ships? (Recommendation: yes, ~15 lines; same code path.)
