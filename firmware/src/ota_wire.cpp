/*
 * ota_wire.cpp — pure ota-line dispatcher (host-testable).
 * See ota_wire.h; no Arduino/ESP-IDF/socket includes belong here.
 */
#include "ota_wire.h"

#include <stdio.h>
#include <string.h>

#include "ota_receiver.h"

/* Reply skeletons, newline-terminated; detail words come from the
 * receiver's outcome wording (one spelling per outcome, no JSON
 * metacharacters). */
static size_t reply_status(char* out, size_t cap, const char* result,
                            const char* detail)
{
    /* a reject always carries its detail word */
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
        /* unknown future op: tolerated, ignored (additive contract) */
        return false;
    }

    switch (oc) {
    case OTA_OK:
        if (strcmp(msg->op, "chunk") == 0)
            *reply_len = reply_ack(reply, reply_cap, ack);
        else if (strcmp(msg->op, "offer") == 0)
            *reply_len = reply_status(reply, reply_cap, "accepted", nullptr);
        else
            *reply_len = reply_status(reply, reply_cap, "done", nullptr);
        break;
    default:
        *reply_len = reply_status(reply, reply_cap, "rejected",
                                  ota_outcome_detail(oc));
        break;
    }
    return true;
}
