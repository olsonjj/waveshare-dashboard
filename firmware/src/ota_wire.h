/*
 * ota_wire.h — pure ota-line dispatcher: parsed line in, reply line
 * out. The wiring layer (push_client.cpp) extracts the ota object's
 * JSON fields and hands them here; this routes to the receiver state
 * machine and formats the ota_ack / ota_status reply line. Pure on
 * purpose (the receiver's purity pattern), pinned by the native Unity
 * harness.
 *
 * Reply contract (spec-ota wire shapes):
 *   offer    OK   → ota_status accepted
 *   chunk    OK   → ota_ack {offset: bytes received so far}
 *   complete OK   → ota_status done (reboot requested)
 *   any reject    → ota_status rejected + detail word
 */
#ifndef OTA_WIRE_H
#define OTA_WIRE_H

#include <stddef.h>
#include <stdint.h>

/* Largest reply line, with headroom; a native test fails the build if
 * a longer wording is added later. */
#define OTA_WIRE_REPLY_MAX 128

/* One parsed "ota" object. The wiring layer fills the fields the op
 * names; op == nullptr means the line carried no (or an empty) ota
 * object at all — never routed here. */
typedef struct {
    const char* op;       /* "offer" | "chunk" | "complete" */
    const char* fw;       /* offer */
    uint32_t size;        /* offer */
    const char* sha256;   /* offer */
    uint32_t offset;      /* chunk */
    const char* b64;      /* chunk */
} OtaWireMsg;

/**
 * Route one parsed ota line to the receiver and format its reply.
 *
 * Returns false when op is unknown (a future peer's new op): nothing
 * is written, nothing is touched — the caller logs and drops the line
 * (additive-contract tolerance). On true, exactly one newline-
 * terminated reply line of *reply_len bytes was written to reply.
 *
 * reply must be at least OTA_WIRE_REPLY_MAX bytes.
 */
bool ota_wire_route(const OtaWireMsg* msg, char* reply, size_t reply_cap,
                    size_t* reply_len);

#endif /* OTA_WIRE_H */
