/*
 * ota_receiver.h — pure OTA receiver state machine (no Arduino/ESP-IDF).
 *
 * Owns the board half of the socket-served update protocol (specs/
 * spec-ota.md wire shapes): accept an offer, decode base64 chunks, track
 * the received offset, verify the image hash, and request a reboot ONLY
 * after a complete hash-verified image. The image is STAGED in the
 * injected sink during the transfer and committed to flash in ONE pass
 * at the end (ticket 05: per-chunk flash erases starve the 60 Hz panel
 * scanout on the shared Octal-SPI bus — see the seam rationale below).
 * Everything board-specific — PSRAM staging + the flash commit,
 * SHA-256, reboot — arrives through the injected seams below so
 * the whole machine runs in the native Unity harness (the retired
 * bucket-logic harness pattern, revived).
 *
 * In-session resume state lives in RAM only (spec-ota: no NVS by design):
 * a socket reconnect within a board session keeps the transfer alive and
 * the hello line reports the offset; a reboot mid-transfer restarts from
 * byte zero in the next session.
 *
 * A transfer that stops making PROGRESS is also the receiver's business
 * (ticket 06): the wiring layer pumps ota_receiver_transfer_tick() from
 * the push tick and a quiet transfer older than OTA_TRANSFER_STALL_MS is
 * aborted there (sink freed, resume state dropped) — the incident this
 * kills is a server that died mid-transfer leaving the board holding a
 * staged partial and a frozen update view forever (only a power-cycle
 * recovered it; the 1 s screen stream kept every other watchdog fed).
 * The wiring layer samples the pump's return value and logs the abort
 * + dashboard restore; the decision itself is pure, so the boundary is
 * pinned by the native harness.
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

/* Transfer-inactivity timeout (ticket 06): a staged transfer that goes
 * this long without a successfully stored chunk is aborted (sink freed,
 * resume state dropped, the update view falls back to the dashboard).
 * THREE minutes, measured from the last stored chunk: long enough to
 * absorb the board's whole reconnect ladder — the 15 s stream-staleness
 * watchdog, the 10 s socket-retry cadence and its 10 s connect timeout,
 * and the early Wi-Fi backoff steps (15 s, 45 s, 120 s; a mid-transfer
 * Wi-Fi blip that reconnects within any of those keeps its transfer) —
 * plus a slow ack window many times over; yet minutes, not forever, is
 * exactly the point of the fix (the incident it answers froze the view
 * INDEFINITELY). Beyond the ladder a longer quiet gap is a gone server,
 * not a reconnecting one: keeping a staged partial for a release no
 * server will serve again only pins ~2 MB of PSRAM and the screen. A
 * server that DOES re-offer after an abort starts the transfer fresh
 * from byte 0 — a multi-MB re-transfer is the honest cost of a gone
 * transfer, and short of keeping flash state (retired by design, RAM
 * only) there is no cheaper place to pay it. */
#define OTA_TRANSFER_STALL_MS (3UL * 60UL * 1000UL)

/* Staging sink seam (ticket 05, amended 2026-11-29 after owner
 * device validation): the incoming image is STAGED in memory during
 * offer/chunk/complete — no flash I/O before a hash-verified
 * complete — and committed to flash in ONE deliberate install pass at
 * the end. The board adapter stages in PSRAM (~5.8 MB free with the
 * dashboard live — GHOSTING_INVESTIGATION §8 telemetry) and maps
 * commit() to Update.begin + write-all + end(true); tests use an
 * in-memory fake. Why staging at all: per-chunk Update.write triggers
 * a ~45 ms sector erase on the same shared Octal-SPI bus the 60 Hz
 * panel scanout lives on (~950 chunks for a 2 MB image ≈ 40+ s of
 * erases smeared across the transfer), and the owner's validation
 * measured IDENTICAL tear bands at ack_window 4, 2, and 1 — pacing
 * cannot change the erase count, only moving the writes can. */
class OtaStagingSink {
public:
    virtual ~OtaStagingSink() = default;
    /* Max image bytes this sink can stage AND commit (the board sink:
     * the smaller of PSRAM free minus a headroom margin and the
     * inactive OTA slot size). Queried at offer time so an oversized
     * image is rejected BEFORE a transfer starts — never after one. */
    virtual size_t capacity() const = 0;
    /* Validate the offered size against capacity and allocate the
     * staging buffer. */
    virtual bool begin(size_t image_size) = 0;
    /* Append decoded chunk bytes in wire order. */
    virtual bool store(const uint8_t* data, size_t len) = 0;
    /* The single flash pass: begin + write-all + end(validation).
     * Reached only after this module verified the staged image's
     * SHA-256 against the offer; the implementation's own image
     * validation (Update.end(true)) stays as defense in depth. */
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
 * result, never a silent drop). OTA_OK from ota_receiver_complete() is
 * the ONLY path that has requested a reboot. */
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
 * Accepts and starts staging (capacity check, then sink.begin). */
OtaOutcome ota_receiver_offer(const char* fw, uint32_t size,
                              const char* sha256_hex);

/* ota "chunk": {"op":"chunk","offset":N,"b64":"..."}. On OTA_OK sets
 * *ack_offset = bytes received so far (the ota_ack value; the server
 * resumes from there). A rejected chunk (any OTA_REJECT_*) never
 * touches the staging buffer or the received offset, so the transfer
 * stays intact EXCEPT on OTA_REJECT_WRITE_ERROR, which aborts it. */
OtaOutcome ota_receiver_chunk(uint32_t wire_offset, const char* b64,
                              uint32_t* ack_offset);

/* ota "complete": verifies size then hash, then — and only then — runs
 * the sink's ONE commit pass. OTA_OK only after a verified image is
 * committed to flash — and it has requested the reboot. Any reject
 * (including a commit failure) aborts the transfer (sink.abort, buffer
 * freed) and clears state, leaving the running firmware untouched. */
OtaOutcome ota_receiver_complete(void);

/* Transfer-inactivity pump (ticket 06): call from the wiring layer's
 * periodic tick with the current millis(). A transfer that has now gone
 * OTA_TRANSFER_STALL_MS or longer without a stored chunk is aborted
 * here (sink abort, resume state cleared) and the pump returns TRUE
 * once for that abort — the wiring layer samples the return to log the
 * event (“dashboard restored”: the update view's own sampling drops it
 * the same tick, since the receiver just went idle). Returns false when
 * idle or still within the window; a stored chunk (or a fresh offer)
 * since the last tick re-stamps the clock no matter the gap. Safe
 * before a transfer exists and before ota_receiver_init(). */
bool ota_receiver_transfer_tick(uint32_t now_ms);

/* Strict standard-base64 decode (padded alphabet A-Za-z0-9+/, '=' only
 * as final-group padding, and CANONICAL final groups — non-canonical
 * encodings like "QR==" whose discarded trailing bits are nonzero are
 * rejected): the wire format is a fixed contract with the Rust server
 * (whose base64 engine rejects the same inputs), so there is exactly
 * one encoding of every payload, not a best-effort many. */
bool ota_base64_decode(const char* in, size_t in_len,
                       uint8_t* out, size_t out_cap, size_t* out_len);

#endif /* OTA_RECEIVER_H */
