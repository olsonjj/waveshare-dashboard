/*
 * push_framing.h — pure newline framing for the 1 s push stream
 * (src/contract.rs: one JSON line per second).
 *
 * Dropped-line policy (explicit, unlike the previous in-tick buffer):
 * a line over PUSH_FRAMING_MAX_LINE bytes is DISCARDED in full — the
 * caller gets one OVERSIZED event at the line's '\n' and must not
 * parse the truncated partial content. Before this module the overflow
 * path silently handed the caller a clamped, truncated line, which
 * then went through deserialization like any other frame.
 *
 * Pure on purpose (the receiver's purity pattern): no Arduino / ESP-IDF
 * includes — the board glue (push_client.cpp) wires socket bytes in,
 * and the native Unity harness (test_push_framing) pins the seam.
 */
#ifndef PUSH_FRAMING_H
#define PUSH_FRAMING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Oversized-line bound. hist-array lines run ~1.1-1.4 KB; the contract
 * has no line near this size, so anything longer is not a contract
 * frame and is dropped whole. */
#define PUSH_FRAMING_MAX_LINE 4096

typedef enum {
    PUSH_FRAMING_IDLE = 0,   /* byte consumed; no complete line yet */
    PUSH_FRAMING_LINE,       /* complete line assembled in .line — process it */
    PUSH_FRAMING_OVERSIZED,  /* line exceeded the bound — DROP it whole */
    PUSH_FRAMING_BLANK,      /* bare newline — proves nothing, no frame */
} push_framing_event_t;

typedef struct {
    /* Assembled line, NUL-terminated; only meaningful after a LINE
     * event. NOT re-terminated on overflow/blank paths. NOTE: socket
     * bytes may contain an embedded NUL — .line/.delivered carry the
     * frame verbatim, and it is the CONTRACT validator's job
     * (push_contract_screen) to reject it. */
    char line[PUSH_FRAMING_MAX_LINE];
    size_t delivered;   /* byte length of the last LINE payload (valid
                         * after a LINE event, until the next event) */
    size_t len;         /* bytes of the current partial line */
    bool overflow;      /* current line has exceeded the bound */
} push_line_frame_t;

/* Start a fresh line (also discards any partial line in flight). */
void push_framing_reset(push_line_frame_t *f);

/* Feed one byte; returns the event that byte completes (at most one
 * non-IDLE event per line, delivered at its '\n'). After a LINE event,
 * .line holds the NUL-terminated payload with .delivered its exact
 * byte length (strlen may undercount if the stream contained a NUL),
 * and the frame is ready for the next line. */
push_framing_event_t push_framing_feed(push_line_frame_t *f, uint8_t c);

#endif /* PUSH_FRAMING_H */
