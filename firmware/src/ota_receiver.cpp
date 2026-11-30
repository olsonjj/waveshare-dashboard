/*
 * ota_receiver.cpp — pure OTA receiver state machine (host-testable).
 *
 * Owns the board half of the socket-served update protocol (specs/
 * spec-ota.md): offer → chunk* → complete, with base64 chunks decoded
 * here (self-contained so the decode rules are pinned by host tests),
 * the received offset tracked for in-session resume, the image hash
 * verified before anything is committed, and a reboot requested only
 * through the injected seam after a complete verified image. The
 * image is STAGED in the injected sink during the transfer (ticket 05:
 * per-chunk flash erases starve the panel scanout on the shared
 * Octal-SPI bus) and committed in ONE pass on complete. All board
 * specifics (PSRAM staging, flash commit, SHA-256, restart) arrive via
 * the seams in ota_receiver.h — no Arduino/ESP-IDF includes in here.
 */
#include "ota_receiver.h"

#include <stdio.h>
#include <string.h>

/* ---------- module state (RAM only, by design: no NVS on the board) ---------- */

static OtaStagingSink* g_sink = nullptr;
static OtaSha256*      g_sha = nullptr;
static OtaReboot*     g_reboot = nullptr;
static OtaLog         g_log = nullptr;

/* The in-progress transfer. Lives only until accept/reject — a rejected
 * or completed image leaves no residue for a stray chunk to corrupt.
 * The staged bytes live in the sink (PSRAM on the board), not here. */
static bool     g_active = false;
static char     g_fw[64];           /* identity of the offered image      */
static uint32_t g_size = 0;         /* offered image size                 */
static uint8_t  g_sha_expect[32];   /* offered digest                     */
static uint32_t g_received = 0;     /* bytes staged so far = next offset  */

/* Decode scratch. Static, not stack: on the board this runs from the
 * loop() task where a 2 KB stack buffer would eat a third of the stack;
 * a full-size chunk is the normal case, not a corner. */
static uint8_t g_chunk[OTA_CHUNK_BINARY_MAX];

static void ota_log(const char* line)
{
    if (g_log != nullptr) g_log(line);
}

/* ---------- transfer-inactivity clock (ticket 06) ----------
 *
 * The last-chunk stamp is NOT moved by the chunk handler: chunks arrive
 * off the socket with no clock of their own, and the decision's
 * granularity is the wiring layer's pump tick (~100 ms on the board),
 * entirely plenty for a decision measured in minutes. One pump tick of
 * lag after a stored chunk is the whole error. */

/* A successfully stored chunk (or an accepted offer) arrived since the
 * last pump tick — progress by definition, whatever its age. */
static bool g_progress_since_tick = false;

/* The last stamp, in the CALLER'S millis() domain (the pump's input;
 * this module reads no clock of its own). 0 = awaiting the first stamp:
 * the pump stamps on its first tick after accept — millis() == 0 cannot
 * occur at a real tick on the board (setup is long over). Every age
 * comparison is the wrap-safe unsigned subtraction the module's callers
 * already use. */
static uint32_t g_last_progress_ms = 0;

/* ---------- base64 ---------- */

static int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool ota_base64_decode(const char* in, size_t in_len,
                       uint8_t* out, size_t out_cap, size_t* out_len)
{
    *out_len = 0;
    if (in == nullptr || in_len % 4 != 0) return false;
    if (in_len == 0) return true;   /* empty payload, zero bytes */

    /* Total emitted bytes are known up front: 3 per group minus padding,
     * so the caller's buffer is checked before any byte is written. */
    size_t pad = 0;
    if (in[in_len - 1] == '=') pad++;
    if (in[in_len - 2] == '=') pad++;
    size_t total = in_len / 4 * 3 - pad;
    if (total > out_cap) return false;

    size_t o = 0;
    for (size_t i = 0; i < in_len; i += 4) {
        int v[4];
        for (int k = 0; k < 4; k++) {
            char c = in[i + k];
            if (c == '=') {
                /* '=' is padding, never data: legal only in the final
                 * group, at positions 2 (then 3 too) or 3 alone. */
                if (i + 4 != in_len || k < 2 || (k == 2 && in[i + 3] != '='))
                    return false;
                v[k] = 0;
                continue;
            }
            v[k] = b64_val(c);
            if (v[k] < 0) return false;
        }
        uint32_t x = ((uint32_t)v[0] << 18) | ((uint32_t)v[1] << 12) |
                     ((uint32_t)v[2] << 6) | (uint32_t)v[3];
        /* Canonical final group: the bits the padding discards must be
         * zero. "QR==" decodes to the same byte as "QQ==" but is a
         * different (non-canonical) spelling — the Rust server's base64
         * engine rejects those too, so both ends enforce one encoding
         * per payload. */
        if (i + 4 == in_len) {
            if (in[i + 3] == '=' && (v[2] & 0x03) != 0) return false;
            if (in[i + 2] == '=' && (v[1] & 0x0F) != 0) return false;
        }
        out[o++] = (uint8_t)(x >> 16);
        if (in[i + 2] != '=') out[o++] = (uint8_t)(x >> 8);
        if (in[i + 3] != '=') out[o++] = (uint8_t)x;
    }
    *out_len = o;
    return true;
}

/* ---------- outcome details ---------- */

const char* ota_outcome_detail(OtaOutcome outcome)
{
    switch (outcome) {
    case OTA_OK:                    return "";
    case OTA_REJECT_HASH_MISMATCH:  return "hash mismatch";
    case OTA_REJECT_TRUNCATED:      return "truncated image";
    /* covers both raise sites honestly: a staging begin/store failure
     * never touched flash, a commit failure is the flash pass itself —
     * the owner reads this in the server log, so it must not point at
     * flash when the staging buffer failed (the enum and wire shape
     * are unchanged; one wording per outcome) */
    case OTA_REJECT_WRITE_ERROR:    return "staging or flash write failed";
    case OTA_REJECT_BAD_OFFSET:    return "unexpected chunk offset";
    case OTA_REJECT_MALFORMED_CHUNK:return "malformed chunk";
    case OTA_REJECT_MALFORMED_OFFER:return "malformed offer";
    case OTA_REJECT_TOO_LARGE:     return "image too large";
    case OTA_REJECT_NO_TRANSFER:   return "no transfer in progress";
    case OTA_REJECT_NOT_READY:     return "receiver not initialized";
    case OTA_REJECT_IN_PROGRESS:   return "transfer already in progress";
    }
    return "unknown";
}

/* ---------- helpers ---------- */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_sha_hex(const char* hex, uint8_t out[32])
{
    if (hex == nullptr || strlen(hex) != 64) return false;
    for (int i = 0; i < 32; i++) {
        int hi = hex_val(hex[2 * i]);
        int lo = hex_val(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

/* Terminal reject: free the staging buffer, drop the in-RAM transfer,
 * and leave the running firmware untouched. */
static void reject_and_abort(void)
{
    g_sink->abort();
    g_active = false;
    g_received = 0;
    g_progress_since_tick = false;
}

/* ---------- public API ---------- */

void ota_receiver_init(OtaStagingSink* sink, OtaSha256* sha,
                       OtaReboot* reboot, OtaLog log)
{
    /* A re-init must not strand a half-written state — including the
     * sink's staging buffer (a multi-MB PSRAM allocation on the board):
     * a transfer left active by the previous binding is freed before
     * rebinding. Board-unreachable today (init runs once at boot,
     * before any socket exists), but the fix is one line and the
     * stranding it prevents would hold the receiver's single largest
     * allocation until the next begin/abort. */
    if (g_active && g_sink != nullptr) g_sink->abort();
    g_sink = sink;
    g_sha = sha;
    g_reboot = reboot;
    g_log = log;
    g_active = false;   /* a re-init must not strand a half-written state */
    g_received = 0;
    g_progress_since_tick = false;
    g_last_progress_ms = 0;
}

bool ota_receiver_resume(const char** fw, uint32_t* offset)
{
    /* Also the pre-init path on the board (push_client's hello): a
     * receiver that never accepted an offer has nothing to resume, and
     * the seams are only touched once one is. */
    if (!g_active) return false;
    if (fw != nullptr) *fw = g_fw;
    if (offset != nullptr) *offset = g_received;
    return true;
}

bool ota_receiver_progress(uint32_t* received, uint32_t* size)
{
    if (!g_active) return false;
    if (received != nullptr) *received = g_received;
    if (size != nullptr) *size = g_size;
    return true;
}

OtaOutcome ota_receiver_offer(const char* fw, uint32_t size,
                              const char* sha256_hex)
{
    if (g_sink == nullptr || g_sha == nullptr || g_reboot == nullptr) {
        /* seams not bound (offer before init): a wiring-order error, not
         * a wire condition — say so rather than misreporting "no
         * transfer" on the ota_status line */
        return OTA_REJECT_NOT_READY;
    }

    if (g_active) {
        ota_log("[ota] duplicate offer mid-transfer — ignored");
        return OTA_REJECT_IN_PROGRESS;
    }
    if (fw == nullptr || fw[0] == '\0' || strlen(fw) >= sizeof(g_fw) ||
        size == 0 || !parse_sha_hex(sha256_hex, g_sha_expect)) {
        ota_log("[ota] malformed offer — rejected");
        return OTA_REJECT_MALFORMED_OFFER;
    }

    /* Capacity guard UP FRONT (ticket 05): an offer the sink can never
     * hold must reject before a transfer starts — discovering it after
     * a full multi-minute transfer wastes the whole radio window. The
     * board sink's capacity already folds in the OTA slot size (and its
     * own PSRAM headroom margin), so one compare covers both bounds. */
    if (size > g_sink->capacity()) {
        ota_log("[ota] image too large for the staging sink — rejected");
        return OTA_REJECT_TOO_LARGE;
    }

    if (!g_sink->begin(size)) {
        ota_log("[ota] staging begin failed — rejected");
        return OTA_REJECT_WRITE_ERROR;
    }

    snprintf(g_fw, sizeof(g_fw), "%s", fw);
    g_size = size;
    g_received = 0;
    g_active = true;
    g_sha->reset();
    g_progress_since_tick = true;   /* accept IS progress: the stall clock runs from here */
    ota_log("[ota] offer accepted");
    return OTA_OK;
}

OtaOutcome ota_receiver_chunk(uint32_t wire_offset, const char* b64,
                              uint32_t* ack_offset)
{
    if (!g_active) {
        ota_log("[ota] chunk with no transfer — rejected");
        return OTA_REJECT_NO_TRANSFER;
    }

    /* Decode into module scratch; any bad length/char/oversized payload
     * rejects the chunk WITHOUT touching the transfer (the server can
     * still continue from the last acked offset). A zero-length chunk
     * is malformed the same way: it is never a legitimate wire message,
     * and accepting it would write nothing yet ack "progress", stalling
     * the server's ack window for zero bytes. */
    size_t decoded = 0;
    if (!ota_base64_decode(b64, b64 == nullptr ? 0 : strlen(b64),
                           g_chunk, sizeof(g_chunk), &decoded) ||
        decoded == 0 ||
        decoded > g_size - g_received) {
        ota_log("[ota] malformed chunk — rejected");
        return OTA_REJECT_MALFORMED_CHUNK;
    }

    if (wire_offset != g_received) {
        ota_log("[ota] unexpected chunk offset — rejected");
        return OTA_REJECT_BAD_OFFSET;
    }

    /* A staging failure is terminal: the staged stream no longer
     * matches the digest stream, so abort and drop the in-RAM state
     * entirely. (Cannot happen from overflow — capacity was validated
     * at begin and the per-chunk size check above — but an allocation
     * gone bad underneath us must still end the transfer, not corrupt
     * it.) */
    if (!g_sink->store(g_chunk, decoded)) {
        ota_log("[ota] staging store failed — transfer aborted");
        reject_and_abort();
        return OTA_REJECT_WRITE_ERROR;
    }

    g_sha->update(g_chunk, decoded);
    g_received += (uint32_t)decoded;
    g_progress_since_tick = true;   /* real progress: the stall clock re-arms */
    if (ack_offset != nullptr) *ack_offset = g_received;
    return OTA_OK;
}

bool ota_receiver_transfer_tick(uint32_t now_ms)
{
    /* A stored chunk (or accepted offer) since the last tick: that is
     * the progress proof, whatever its absolute age — re-stamp and hold.
     * Covers the stalled-but-reconnecting case: chunks that flow again
     * after any reconnect ladder, however long THAT was, keep the
     * transfer alive; only chunk-silence across the whole window does. */
    if (g_progress_since_tick) {
        g_progress_since_tick = false;
        g_last_progress_ms = now_ms;
        return false;
    }
    if (!g_active) return false;
    if (now_ms - g_last_progress_ms < OTA_TRANSFER_STALL_MS) return false;

    /* Boundary: a transfer silent >= OTA_TRANSFER_STALL_MS is dead — a
     * gone server (or a server that will never resume it). No log here:
     * the wiring layer owns the user-facing line (log + the dashboard
     * restore its view sampling performs the same tick); this side's job
     * is only the terminal cleanup the sink's PSRAM needs. */
    reject_and_abort();
    return true;
}

OtaOutcome ota_receiver_complete(void)
{
    if (!g_active) {
        ota_log("[ota] complete with no transfer — rejected");
        return OTA_REJECT_NO_TRANSFER;
    }

    if (g_received != g_size) {
        char line[64];
        snprintf(line, sizeof(line),
                 "[ota] truncated image (%lu of %lu B) — rejected",
                 (unsigned long)g_received, (unsigned long)g_size);
        ota_log(line);
        reject_and_abort();
        return OTA_REJECT_TRUNCATED;
    }

    uint8_t digest[32];
    g_sha->final(digest);
    if (memcmp(digest, g_sha_expect, sizeof(digest)) != 0) {
        ota_log("[ota] image hash mismatch — rejected");
        reject_and_abort();
        return OTA_REJECT_HASH_MISMATCH;
    }

    /* Verified: the ONE deliberate flash pass of the whole transfer
     * (ticket 05). This blocks the board's data task for the install
     * (~950 sector erases, 40-60 s on this hardware) — by design, and
     * made invisible by the board sink's dark-panel install phase. A
     * failure here rejects with NO reboot: nothing was committed, so
     * the running firmware stays the bootable one. */
    if (!g_sink->commit()) {
        ota_log("[ota] flash commit failed — rejected");
        reject_and_abort();
        return OTA_REJECT_WRITE_ERROR;
    }

    /* Success: state cleared before the reboot request so nothing can
     * resume a transfer whose image is already committed. */
    g_active = false;
    g_received = 0;
    g_progress_since_tick = false;
    ota_log("[ota] image verified — requesting reboot");
    g_reboot->request();
    return OTA_OK;
}
