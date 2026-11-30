/*
 * ota_wire.cpp — pure ota-line dispatcher (host-testable).
 * See ota_wire.h; no Arduino/ESP-IDF/socket includes belong here.
 */
#include "ota_wire.h"

#include <stdio.h>
#include <string.h>

#include "ota_receiver.h"

/* The three reply skeletons, all newline-terminated; each returns
 * its length. Detail words come from the receiver's own outcome
 * wording, so there is exactly one spelling per outcome, and they are
 * already free of JSON metacharacters (words with spaces only —
 * pinned by the receiver's detail test). */
static size_t reply_status(char* out, size_t cap, const char* result,
                            const char* detail)
{
    /* a reject always carries its detail word (the receiver's
     * contract: the peer must be told WHY, never a bare enum) */
    return (size_t)snprintf(out, cap,
        "{\"v\":1,\"ota_status\":{\"result\":\"%s\"%s%s%s}}\n",
        result,
        detail != nullptr && detail[0] != '\0' ? ",\"detail\":\"" : "",
        detail != nullptr && detail[0] != '\0' ? detail : "",
        detail != nullptr && detail[0] != '\0' ? "\"" : "");
}

static size_t reply_ack(char* out, size_t cap, uint32_t offset)
{
    return (size_t)snprintf(out, cap,
        "{\"v\":1,\"ota_ack\":{\"offset\":%lu}}\n",
        (unsigned long)offset);
}

bool ota_wire_route(const OtaWireMsg* msg, char* reply, size_t reply_cap,
                    size_t* reply_len)
{
    if (msg == nullptr || msg->op == nullptr) return false;

    uint32_t ack = 0;
    OtaOutcome oc;

    if (strcmp(msg->op, "offer") == 0) {
        oc = ota_receiver_offer(msg->fw, msg->size, msg->sha256);
    } else if (strcmp(msg->op, "chunk") == 0) {
        oc = ota_receiver_chunk(msg->offset, msg->b64, &ack);
    } else if (strcmp(msg->op, "complete") == 0) {
        oc = ota_receiver_complete();
    } else {
        /* a future op the board does not know: tolerated, ignored —
         * the additive `"v": 1` contract's unknown-field rule,
         * applied at message granularity */
        return false;
    }

    switch (oc) {
    case OTA_OK:
        /* the receiver's OK paths are its only success outcomes:
         * chunk success answers with the running offset (the server
         * resumes from there), offer and complete with the explicit
         * status word. */
        if (strcmp(msg->op, "chunk") == 0)
            *reply_len = reply_ack(reply, reply_cap, ack);
        else if (strcmp(msg->op, "offer") == 0)
            *reply_len = reply_status(reply, reply_cap, "accepted", nullptr);
        else
            *reply_len = reply_status(reply, reply_cap, "done", nullptr);
        break;
    default:
        /* every reject is explicit: the status line with the
         * receiver's own detail word (a status line is sent for every
         * reject — the receiver header's contract) */
        *reply_len = reply_status(reply, reply_cap, "rejected",
                                  ota_outcome_detail(oc));
        break;
    }
    return true;
}
