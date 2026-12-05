#include "push_framing.h"

void push_framing_reset(push_line_frame_t *f)
{
    f->len = 0;
    f->overflow = false;
    f->delivered = 0;
}

push_framing_event_t push_framing_feed(push_line_frame_t *f, uint8_t c)
{
    if (c == '\n') {
        if (f->overflow) {
            f->overflow = false;
            f->len = 0;
            return PUSH_FRAMING_OVERSIZED;
        }
        if (f->len > 0 && f->line[f->len - 1] == '\r') f->len--;   /* CRLF */
        f->delivered = f->len;
        f->line[f->len] = '\0';
        push_framing_event_t ev = f->len > 0 ? PUSH_FRAMING_LINE : PUSH_FRAMING_BLANK;
        f->len = 0;
        return ev;
    }

    /* mid-drop after an overflow: keep eating until the terminating
     * newline releases the backpressure with one OVERSIZED event */
    if (f->overflow) return PUSH_FRAMING_IDLE;

    /* first byte that does not fit flips the whole line to drop-on-'\n';
     * the partial content is never handed to the caller */
    if (f->len >= PUSH_FRAMING_MAX_LINE - 1) {
        f->overflow = true;
        return PUSH_FRAMING_IDLE;
    }

    f->line[f->len++] = (char)c;
    return PUSH_FRAMING_IDLE;
}
