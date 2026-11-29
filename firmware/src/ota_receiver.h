/*
 * ota_receiver.h — pure OTA receiver state machine (no Arduino/ESP-IDF).
 *
 * Owns the board half of the socket-served update protocol (specs/
 * spec-ota.md wire shapes): accept an offer, decode base64 chunks, track
 * the received offset, verify the image hash, and request a reboot ONLY
 * after a complete hash-verified image. Everything board-specific — flash
 * writes, SHA-256, reboot — arrives through the injected seams below so
 * the whole machine runs in the native Unity harness (the retired
 * bucket-logic harness pattern, revived).
 *
 * In-session resume state lives in RAM only (spec-ota: no NVS by design):
 * a socket reconnect within a board session keeps the transfer alive and
 * the hello line reports the offset; a reboot mid-transfer restarts from
 * byte zero in the next session.
 *
 * NOT wired to the socket here: the wiring layer parses the ota lines
 * (ArduinoJson on the board), calls these handlers with the fields, and
 * formats the ota_ack/ota_status replies — keeping this module free of
 * both JSON parsing and line I/O.
 */
#ifndef OTA_RECEIVER_H
#define OTA_RECEIVER_H

#include <stddef.h>
#include <stdint.h>

/* Binary bytes per ota "chunk" line (spec-ota: ~2 KB). The SERVER must
 * not exceed this: base64 (4/3 x) plus the JSON framing has to fit
 * push_client's 4096-byte line buffer with headroom. Defined here so
 * the server ticket has one authority to match. */
#define OTA_CHUNK_BINARY_MAX 2048

/* Flash-writer seam: sequential writes into the inactive OTA slot. The
 * board adapter (Update.h, wired in a later ticket) maps begin/finish to
 * Update.begin/end; tests use an in-memory fake. finish() commits only
 * after the hash has already been verified by this module. */
class OtaFlashWriter {
public:
    virtual ~OtaFlashWriter() = default;
    virtual bool begin(size_t image_size) = 0;
    virtual bool write(const uint8_t* data, size_t len) = 0;
    virtual bool finish() = 0;
    virtual void abort() = 0;   /* discard the partial write */
};

/* SHA-256 seam. Board adapter: the ESP32 SHA peripheral / mbedtls;
 * tests: a deterministic fake so "hash mismatch" is computable. */
class OtaSha256 {
public:
    virtual ~OtaSha256() = default;
    virtual void reset() = 0;
    virtual void update(const uint8_t* data, size_t len) = 0;
    virtual void final(uint8_t out[32]) = 0;
};

/* Reboot seam. Board adapter: ESP.restart(); tests count requests. */
class OtaReboot {
public:
    virtual ~OtaReboot() = default;
    virtual void request() = 0;
};

typedef void (*OtaLog)(const char* line);

/* Explicit result of every ota op (spec-ota: reject with an explicit
 * result, never a silent drop). OTA_OK from ota_receiver_complete() is
 * the ONLY path that has requested a reboot. */
enum OtaOutcome {
    OTA_OK = 0,
    OTA_REJECT_HASH_MISMATCH,    /* complete: size ok, digest != offered */
    OTA_REJECT_TRUNCATED,        /* complete before size bytes received */
    OTA_REJECT_WRITE_ERROR,      /* flash begin/write/finish failed */
    OTA_REJECT_BAD_OFFSET,       /* chunk offset != bytes received so far */
    OTA_REJECT_MALFORMED_CHUNK,  /* bad/empty base64, oversized, past end */
    OTA_REJECT_MALFORMED_OFFER,  /* bad fw/hash/size fields */
    OTA_REJECT_NO_TRANSFER,     /* chunk/complete with no offer in progress */
    OTA_REJECT_NOT_READY,       /* offer before ota_receiver_init: a wiring-
                                   order guard, not an expected wire condition
                                   (the board binds seams at boot, before any
                                   socket exists) */
    OTA_REJECT_IN_PROGRESS,     /* duplicate offer mid-transfer */
};

/* Peer-visible wording for an ota_status "detail" field (one spelling per
 * outcome; the wiring layer formats the JSON). */
const char* ota_outcome_detail(OtaOutcome outcome);

/* Bind the seams and reset to idle. Seams must outlive the module's use;
 * pass a null log to silence. */
void ota_receiver_init(OtaFlashWriter* writer, OtaSha256* sha,
                       OtaReboot* reboot, OtaLog log);

/* In-session resume info for the hello line (spec-ota wire shape):
 * returns true and yields the in-progress transfer's fw identity and
 * next expected offset; false (outputs untouched) when no transfer is
 * in progress — hello then omits ota_resume entirely. Safe before
 * ota_receiver_init(): a receiver that never accepted an offer has
 * nothing to resume. */
bool ota_receiver_resume(const char** fw, uint32_t* offset);

/* Transfer progress for the update view (spec-ota "Board UI"): true
 * and yields bytes received so far + the offered image size while a
 * transfer is active; false when idle (outputs untouched, null
 * pointers allowed — used as an "is a transfer in progress" probe).
 * A polling interface: the wiring layer samples it on its tick to pace
 * the full-screen update view's percent, never per-chunk. */
bool ota_receiver_progress(uint32_t* received, uint32_t* size);

/* ota "offer": {"op":"offer","fw":"<tag-gsha>","size":N,"sha256":"<hex>"}.
 * Accepts and starts writing (writer.begin). */
OtaOutcome ota_receiver_offer(const char* fw, uint32_t size,
                              const char* sha256_hex);

/* ota "chunk": {"op":"chunk","offset":N,"b64":"..."}. On OTA_OK sets
 * *ack_offset = bytes received so far (the ota_ack value; the server
 * resumes from there). A rejected chunk (any OTA_REJECT_*) never
 * touches flash or the received offset, so the transfer stays intact
 * EXCEPT on OTA_REJECT_WRITE_ERROR, which aborts it. */
OtaOutcome ota_receiver_chunk(uint32_t wire_offset, const char* b64,
                              uint32_t* ack_offset);

/* ota "complete": verifies size then hash. OTA_OK only after a verified
 * image is committed to flash — and it has requested the reboot. Any
 * reject aborts the transfer (writer.abort) and clears state, leaving
 * the running firmware untouched. */
OtaOutcome ota_receiver_complete(void);

/* Strict standard-base64 decode (padded alphabet A-Za-z0-9+/, '=' only
 * as final-group padding, and CANONICAL final groups — non-canonical
 * encodings like "QR==" whose discarded trailing bits are nonzero are
 * rejected): the wire format is a fixed contract with the Rust server
 * (whose base64 engine rejects the same inputs), so there is exactly
 * one encoding of every payload, not a best-effort many. */
bool ota_base64_decode(const char* in, size_t in_len,
                       uint8_t* out, size_t out_cap, size_t* out_len);

#endif /* OTA_RECEIVER_H */
