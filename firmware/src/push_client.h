/**
 * push_client.h — the board's entire data layer: a thin socket client.
 * The board is a pure renderer (spec.md): it connects to the push
 * server, reads newline-delimited JSON lines, and hands complete screen
 * state to the renderer; the pushed `epoch` is the sole clock source.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

/** Wire up Wi-Fi listeners (radio-quiet connect profile). Non-blocking. */
void push_client_init(void);

/**
 * Pump the connect/read state machine; call from loop(), always
 * non-blocking (millisecond-scale socket reads only).
 */
void push_client_tick(void);

/* ---------- read-only link diagnostics (SYSTEM tab) ---------- */

/** True while the push socket is linked (reading the 1 s stream). */
bool push_client_linked(void);

/** Seconds since the last complete push line; 0xFFFF when no line has
 *  arrived yet this boot. */
uint32_t push_client_last_line_age_s(void);

/** "<remote-ip>:<port>" of the actually-connected push socket into
 *  out (NUL-terminated; "" when not linked). out_len-truncated. */
void push_client_endpoint(char *out, size_t out_len);
