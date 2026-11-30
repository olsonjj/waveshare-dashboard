/**
 * push_client.h — the board's entire data layer: a thin socket client.
 * The board is a pure renderer (spec.md): it connects to the push
 * server, reads newline-delimited JSON lines, and hands complete screen
 * state to the renderer; the pushed `epoch` is the sole clock source.
 */
#pragma once

/** Wire up Wi-Fi listeners (radio-quiet connect profile). Non-blocking. */
void push_client_init(void);

/**
 * Pump the connect/read state machine; call from loop(), always
 * non-blocking (millisecond-scale socket reads only).
 */
void push_client_tick(void);
