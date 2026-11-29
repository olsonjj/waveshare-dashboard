/*
 * ota_wire.h — pure ota-line dispatcher: parsed line in, reply line out.
 *
 * The socket wiring layer (push_client.cpp) extracts the ota object's
 * fields from the JSON document (ArduinoJson on the board) and hands
 * them here; this module routes them to the pure receiver state
 * machine (ota_receiver.h) and formats the ota_ack / ota_status reply
 * line — pure on purpose (the receiver's purity pattern), so the
 * routing and the exact reply bytes are pinned by the native Unity
 * harness (firmware/test/test_ota_wire/) without any socket or JSON.
 *
 * Reply contract (specs/spec-ota.md wire shapes, and the receiver
 * header's "explicit result of every ota op"):
 *   offer    OK   → {"v":1,"ota_status":{"result":"accepted"}}
 *   offer  reject → {"v":1,"ota_status":{"result":"rejected","detail":"…"}}
 *   chunk    OK   → {"v":1,"ota_ack":{"offset":<bytes received so far>}}
 *   chunk  reject → {"v":1,"ota_status":{"result":"rejected","detail":"…"}}
 *   complete OK   → {"v":1,"ota_status":{"result":"done"}}   (reboot requested)
 *   complete rej. → {"v":1,"ota_status":{"result":"rejected","detail":"…"}}
 *
 * 4096-byte line-buffer math: every reply is a fixed skeleton plus a
 * detail word, all far under OTA_WIRE_REPLY_MAX (128) — the chunk
 * lines themselves are the only large lines on this socket, and the
 * server caps those (OTA_CHUNK_BINARY_MAX).
 */
#ifndef OTA_WIRE_H
#define OTA_WIRE_H

#include <stddef.h>
#include <stdint.h>

/* Largest reply line this module can emit, with headroom over the
 * longest fixed skeleton + detail word ("transfer already in
 * progress"); asserted by a native test so a longer wording added
 * later fails the build's test step, not a board's socket. */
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
