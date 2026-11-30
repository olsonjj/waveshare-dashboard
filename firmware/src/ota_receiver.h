/*
 * ota_receiver.h — pure OTA receiver state machine (no Arduino/ESP-IDF;
 * board half of the spec-ota protocol). Accepts an offer, decodes base64
 * chunks, verifies the image hash, and requests a reboot only after a
 * hash-verified image staged in the injected sink (one flash pass at
 * complete — per-chunk flash erases starve the panel scanout, ticket 05).
 * Board specifics (PSRAM staging/commit, SHA-256, reboot) arrive through
 * the seams so the whole machine runs in the native Unity harness.
 *
 * Resume state lives in RAM only: a reconnect keeps the transfer; a
 * reboot restarts from byte zero.
 *
 * ticket 06: the wiring layer pumps ota_receiver_transfer_tick(); a
 * transfer quiet longer than OTA_TRANSFER_STALL_MS is aborted (the
 * incident: a dead server froze a staged partial + update view until a
 * power-cycle).
 *
 * JSON parsing and line I/O stay in the wiring layer (push_client).
 */
#ifndef OTA_RECEIVER_H
#define OTA_RECEIVER_H

#include <stddef.h>
#include <stdint.h>

/* Binary bytes per ota "chunk" line: base64 (4/3x) + JSON framing must
 * fit push_client's 4096-byte line buffer. The server mirrors this. */
#define OTA_CHUNK_BINARY_MAX 2048

/* Transfer-inactivity timeout (ticket 06): a staged transfer this quiet
 * without a stored chunk is aborted. 3 minutes covers the whole
 * reconnect ladder (staleness watchdog + retry cadence + early Wi-Fi
 * backoff steps) plus a slow ack window; beyond that the server is
 * gone, and a re-offer starts fresh from byte 0 (RAM-only state). */
#define OTA_TRANSFER_STALL_MS (3UL * 60UL * 1000UL)

/* Staging sink seam (ticket 05): the image is STAGED in memory during
 * offer/chunk/complete and committed to flash in ONE pass at the end —
 * per-chunk Update.write triggers a ~45 ms sector erase on the Octal-SPI
 * bus shared with the 60 Hz panel scanout, and measured tear bands were
 * identical at every ack_window: pacing cannot change the erase count,
 * only moving the writes can (docs/GHOSTING_INVESTIGATION.md §8). */
class OtaStagingSink {
public:
    virtual ~OtaStagingSink() = default;
    /* Max image bytes this sink can stage AND commit (PSRAM headroom
     * vs the inactive OTA slot size on the board), checked at offer time
     * so an oversized image rejects before any transfer starts. */
    virtual size_t capacity() const = 0;
    /* Validate the offered size against capacity and allocate the
     * staging buffer. */
    virtual bool begin(size_t image_size) = 0;
    /* Append decoded chunk bytes in wire order. */
    virtual bool store(const uint8_t* data, size_t len) = 0;
    /* The single flash pass: begin + write-all + end(validation),
     * reached only after this module verified the staged image's
     * SHA-256 against the offer. */
    virtual bool commit() = 0;
    /* Free the staging buffer; the running firmware is untouched. */
    virtual void abort() = 0;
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
 * result, never a silent drop). Only OTA_OK from complete requests the
 * reboot. */
enum OtaOutcome {
    OTA_OK = 0,
    OTA_REJECT_HASH_MISMATCH,    /* complete: size ok, digest != offered */
    OTA_REJECT_TRUNCATED,        /* complete before size bytes received */
    OTA_REJECT_WRITE_ERROR,      /* staging begin/store or the commit's
                                   flash pass failed */
    OTA_REJECT_BAD_OFFSET,       /* chunk offset != bytes received so far */
    OTA_REJECT_MALFORMED_CHUNK,  /* bad/empty base64, oversized, past end */
    OTA_REJECT_MALFORMED_OFFER,  /* bad fw/hash/size fields */
    OTA_REJECT_TOO_LARGE,        /* offer exceeds the sink's capacity: rejected
                                   up front, before any staging begins */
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
void ota_receiver_init(OtaStagingSink* sink, OtaSha256* sha,
                       OtaReboot* reboot, OtaLog log);

/* In-session resume info for the hello line: true + the transfer's
 * fw identity and next offset; false when idle (hello omits
 * ota_resume). Safe before ota_receiver_init(). */
bool ota_receiver_resume(const char** fw, uint32_t* offset);

/* Transfer progress for the update view (spec-ota "Board UI"): true +
 * bytes received / offered size while active; false when idle (null
 * pointers allowed — also the "is a transfer active" probe). The wiring
 * layer samples per tick, never per-chunk. */
bool ota_receiver_progress(uint32_t* received, uint32_t* size);

/* ota "offer": {"op":"offer","fw":"<tag-gsha>","size":N,"sha256":"<hex>"}.
 * Accepts and starts staging (capacity check, then sink.begin). */
OtaOutcome ota_receiver_offer(const char* fw, uint32_t size,
                              const char* sha256_hex);

/* ota "chunk": on OTA_OK sets *ack_offset = bytes received so far. A
 * rejected chunk leaves the transfer intact EXCEPT on
 * OTA_REJECT_WRITE_ERROR, which aborts it. */
OtaOutcome ota_receiver_chunk(uint32_t wire_offset, const char* b64,
                              uint32_t* ack_offset);

/* ota "complete": verifies size then hash, then runs the sink's ONE
 * commit pass. OTA_OK implies committed + reboot requested; any reject
 * aborts the transfer and leaves the running firmware untouched. */
OtaOutcome ota_receiver_complete(void);

/* Transfer-inactivity pump (ticket 06): call from the wiring layer's
 * periodic tick with the current millis(). Returns TRUE once for an
 * abort (the wiring layer logs it; the view sampling drops the update
 * view the same tick). A stored chunk or fresh offer since the last
 * tick re-stamps the clock no matter the gap. Safe when idle or
 * pre-init. */
bool ota_receiver_transfer_tick(uint32_t now_ms);

/* Strict canonical standard-base64 decode (padded alphabet, '=' only in
 * the final group, non-canonical trailing bits rejected) — the SAME
 * rules the Rust server's engine enforces, so exactly one encoding of
 * every payload. */
bool ota_base64_decode(const char* in, size_t in_len,
                       uint8_t* out, size_t out_cap, size_t* out_len);

#endif /* OTA_RECEIVER_H */
