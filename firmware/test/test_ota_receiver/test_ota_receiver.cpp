/*
 * test_ota_receiver.cpp — host unit tests for the pure OTA receiver state
 * machine (src/ota_receiver.cpp). Flash, SHA-256 and reboot are in-memory
 * fakes behind the module's injected seams; each case pins one behavior
 * the spec (specs/spec-ota.md) demands of the board half of the protocol.
 */
#include <unity.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#include "ota_receiver.h"

/* ---------------- fakes for the injected seams ---------------- */

/* In-memory flash: records begun size, the exact byte stream (order is
 * the assertion target), and finish/abort counts. */
class FakeWriter : public OtaFlashWriter {
public:
    std::vector<uint8_t> bytes;
    size_t begun_size = 0;
    int begin_calls = 0, finish_calls = 0, abort_calls = 0;
    bool begin_ok = true;
    bool fail_write = false;

    bool begin(size_t image_size) override
    {
        begin_calls++;
        begun_size = image_size;
        return begin_ok;
    }
    bool write(const uint8_t* data, size_t len) override
    {
        if (fail_write) return false;
        bytes.insert(bytes.end(), data, data + len);
        return true;
    }
    bool finish() override { finish_calls++; return true; }
    void abort() override { abort_calls++; }
};

/* Deterministic stand-in digest: a mixing sum of the bytes, expanded to
 * 32 bytes so a mismatch is easy to craft and a match easy to compute. */
class FakeSha256 : public OtaSha256 {
public:
    uint32_t h = 0;
    void reset() override { h = 0x9E3779B9u; }
    void update(const uint8_t* data, size_t len) override
    {
        for (size_t i = 0; i < len; i++)
            h = h * 31u + data[i] + 1u;
    }
    void final(uint8_t out[32]) override
    {
        uint32_t x = h;
        for (int i = 0; i < 32; i++) {
            out[i] = (uint8_t)(x >> ((i % 4) * 8));
            x = x * 1664525u + 1013904223u;
        }
    }
};

class FakeReboot : public OtaReboot {
public:
    int requests = 0;
    void request() override { requests++; }
};

/* ---------------- log capture ---------------- */

static std::vector<std::string> g_log_lines;

static void test_log(const char* line)
{
    g_log_lines.push_back(line);
}

/* ---------------- helpers ---------------- */

/* Standard padded base64 encoder (test-side; the module owns decoding). */
static std::string b64(const uint8_t* data, size_t len)
{
    static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                           "abcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    uint32_t acc = 0;
    int nbits = 0;
    for (size_t i = 0; i < len; i++) {
        acc = (acc << 8) | data[i];
        nbits += 8;
        while (nbits >= 6) {
            nbits -= 6;
            out += T[(acc >> nbits) & 0x3F];
        }
    }
    if (nbits > 0) out += T[(acc << (6 - nbits)) & 0x3F];
    while (out.size() % 4 != 0) out += '=';
    return out;
}

static std::string b64_of(const char* s)
{
    return b64((const uint8_t*)s, strlen(s));
}

/* The expected sha256 hex for a payload, using the SAME fake digest the
 * module's hasher seam computes in these tests. */
static std::string sha_hex_of(const std::vector<uint8_t>& payload)
{
    FakeSha256 h;
    h.reset();
    h.update(payload.data(), payload.size());
    uint8_t d[32];
    h.final(d);
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]);
    return std::string(hex);
}

static std::vector<uint8_t> payload_of(const char* s)
{
    return std::vector<uint8_t>(s, s + strlen(s));
}

/* ---------------- Unity plumbing ---------------- */

void setUp(void) { g_log_lines.clear(); }
void tearDown(void) {}

/* 1. Base64 decode: every padding variant decodes to the exact bytes. */
void test_base64_decode_padding_variants(void)
{
    uint8_t out[64];
    size_t n = 99;

    /* empty payload → zero bytes */
    TEST_ASSERT_TRUE(ota_base64_decode("", 0, out, sizeof(out), &n));
    TEST_ASSERT_EQUAL_UINT(0, n);

    /* 1 byte → "QQ==" */
    memset(out, 0xAA, sizeof(out));
    TEST_ASSERT_TRUE(ota_base64_decode("QQ==", 4, out, sizeof(out), &n));
    TEST_ASSERT_EQUAL_UINT(1, n);
    TEST_ASSERT_EQUAL_UINT8('A', out[0]);

    /* 2 bytes → "QUI=" */
    TEST_ASSERT_TRUE(ota_base64_decode("QUI=", 4, out, sizeof(out), &n));
    TEST_ASSERT_EQUAL_UINT(2, n);
    TEST_ASSERT_EQUAL_UINT8('A', out[0]);
    TEST_ASSERT_EQUAL_UINT8('B', out[1]);

    /* 3 bytes → "QUJD" (no padding) */
    TEST_ASSERT_TRUE(ota_base64_decode("QUJD", 4, out, sizeof(out), &n));
    TEST_ASSERT_EQUAL_UINT(3, n);
    TEST_ASSERT_EQUAL_UINT8('A', out[0]);
    TEST_ASSERT_EQUAL_UINT8('B', out[1]);
    TEST_ASSERT_EQUAL_UINT8('C', out[2]);

    /* longer mixed payload round-trips through the test encoder */
    const char* s = "firmware bytes, man";
    TEST_ASSERT_TRUE(ota_base64_decode(b64_of(s).c_str(), b64_of(s).size(),
                                      out, sizeof(out), &n));
    TEST_ASSERT_EQUAL_UINT(strlen(s), n);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(s, out, strlen(s));
}

/* 2. Base64 decode rejects everything a fixed-contract peer must never
 * send: wrong length, padding in data positions, non-alphabet chars. */
void test_base64_decode_invalid_input(void)
{
    uint8_t out[64];
    size_t n = 99;
    const char* bad[] = {
        "A",          /* length not a multiple of 4 */
        "QUJ",        /* ditto */
        "QUJDQQ",     /* ditto */
        "A===",       /* '=' in a data position */
        "=AAA",       /* leading pad */
        "QQ=Q",       /* single pad must be the LAST char */
        "QU!D",       /* non-alphabet char */
        "QQ==QQ==",   /* pad in a non-final group */
        "QR==",       /* NON-CANONICAL: same byte as "QQ==", but the
                         discarded low bits of 'R' are nonzero */
        "QUJ=",       /* non-canonical single-pad (low bits of 'J') */
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        n = 99;
        bool ok = ota_base64_decode(bad[i], strlen(bad[i]),
                                    out, sizeof(out), &n);
        TEST_ASSERT_FALSE_MESSAGE(ok, bad[i]);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0, n, bad[i]);
    }
    /* decode must also refuse to overflow the caller's buffer */
    std::string big = b64_of("0123456789ABCDEF");
    n = 99;
    TEST_ASSERT_FALSE(ota_base64_decode(big.c_str(), big.size(), out, 8, &n));
    TEST_ASSERT_EQUAL_UINT(0, n);
}

/* 3. offer starts a transfer: resume reports the identity at offset 0;
 *    resume is absent (false) while idle. */
void test_offer_starts_transfer_resume_absent_when_idle(void)
{
    FakeWriter w;
    FakeSha256 h;
    FakeReboot r;
    const char* fw = nullptr;
    uint32_t off = 0;

    ota_receiver_init(&w, &h, &r, test_log);

    TEST_ASSERT_FALSE(ota_receiver_resume(&fw, &off));   /* idle */

    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.2.3-gabcdef1", 6, sha_hex_of(payload_of("ABCDEF")).c_str()));
    TEST_ASSERT_EQUAL_INT(1, w.begin_calls);
    TEST_ASSERT_EQUAL_UINT(6, w.begun_size);

    TEST_ASSERT_TRUE(ota_receiver_resume(&fw, &off));
    TEST_ASSERT_EQUAL_STRING("v1.2.3-gabcdef1", fw);
    TEST_ASSERT_EQUAL_UINT(0, off);
}

/* 4. In-order chunks: every decoded byte reaches the writer, exactly
 *    once, in wire order; each ack carries the running total. */
void test_in_order_chunks_written_through_writer(void)
{
    FakeWriter w;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&w, &h, &r, test_log);

    const char* image = "ABCDEFGHIJ";   /* 10 bytes: 3+3+3+1 */
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g1111111", 10, sha_hex_of(payload_of(image)).c_str()));

    uint32_t ack = 0;
    uint32_t offs[] = {0, 3, 6, 9};
    for (int i = 0; i < 4; i++) {
        std::string enc = b64((const uint8_t*)image + offs[i], 3);
        if (offs[i] == 9) enc = b64_of("J");   /* last chunk: 1 byte */
        TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(offs[i], enc.c_str(), &ack));
        TEST_ASSERT_EQUAL_UINT(offs[i] + (i == 3 ? 1 : 3), ack);
    }
    TEST_ASSERT_EQUAL_UINT8_ARRAY(image, w.bytes.data(), 10);
    TEST_ASSERT_EQUAL_UINT(10, w.bytes.size());
    TEST_ASSERT_EQUAL_INT(0, r.requests);
}

/* 5. complete → verify → reboot ONLY on success: a matching digest
 *    commits the image and requests exactly one reboot. */
void test_complete_success_commits_and_reboots_once(void)
{
    FakeWriter w;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&w, &h, &r, test_log);

    const char* image = "a complete image";
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v9.9.9-g1234567", p.size(), sha_hex_of(p).c_str()));

    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of(image).c_str(), &ack));
    TEST_ASSERT_EQUAL_UINT(p.size(), ack);

    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, w.finish_calls);
    TEST_ASSERT_EQUAL_INT(0, w.abort_calls);
    TEST_ASSERT_EQUAL_INT(1, r.requests);   /* the ONE success → reboot path */

    /* terminal: no transfer survives acceptance */
    const char* fw = nullptr;
    uint32_t off = 0;
    TEST_ASSERT_FALSE(ota_receiver_resume(&fw, &off));
}

/* 6. Hash mismatch → explicit reject, image discarded, NO reboot. */
void test_hash_mismatch_rejects_no_reboot(void)
{
    FakeWriter w;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&w, &h, &r, test_log);

    const char* image = "corrupt me";
    std::string good = sha_hex_of(payload_of(image));
    good[3] = (good[3] == 'a') ? 'b' : 'a';   /* wrong digest */
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", strlen(image), good.c_str()));

    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of(image).c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_HASH_MISMATCH, ota_receiver_complete());

    TEST_ASSERT_EQUAL_INT(0, r.requests);      /* never on a bad image */
    TEST_ASSERT_TRUE(w.abort_calls >= 1);      /* partial write discarded */
    TEST_ASSERT_EQUAL_INT(0, w.finish_calls);
    const char* fw = nullptr;
    uint32_t off = 0;
    TEST_ASSERT_FALSE(ota_receiver_resume(&fw, &off));   /* state cleared */
}

/* 7. Truncated transfer (complete before size bytes) → reject, no reboot. */
void test_truncated_complete_rejects_no_reboot(void)
{
    FakeWriter w;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&w, &h, &r, test_log);

    const char* image = "AB";   /* offer says 10, only 2 ever arrive */
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", 10,
                           sha_hex_of(payload_of("ABCDEFGHIJ")).c_str()));
    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of(image).c_str(), &ack));

    TEST_ASSERT_EQUAL_INT(OTA_REJECT_TRUNCATED, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(0, r.requests);
    TEST_ASSERT_TRUE(w.abort_calls >= 1);
}

/* 8. In-session reconnect: RAM-only state survives, resume reports the
 *    next expected offset, and the transfer still completes. */
void test_resume_offset_reported_after_in_session_reconnect(void)
{
    FakeWriter w;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&w, &h, &r, test_log);

    const char* image = "0123456789";   /* 10 bytes, two 5-byte chunks */
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v2.0.0-g2222222", p.size(), sha_hex_of(p).c_str()));

    uint32_t ack;
    std::string c1 = b64((const uint8_t*)image, 5);
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, c1.c_str(), &ack));
    TEST_ASSERT_EQUAL_UINT(5, ack);

    /* socket drops and reconnects: nothing resets, hello can say where
     * to pick up (this is the ota_resume field of the wire shape). */
    const char* fw = nullptr;
    uint32_t off = 0;
    TEST_ASSERT_TRUE(ota_receiver_resume(&fw, &off));
    TEST_ASSERT_EQUAL_STRING("v2.0.0-g2222222", fw);
    TEST_ASSERT_EQUAL_UINT(5, off);   /* server resumes from byte 5 */

    std::string c2 = b64((const uint8_t*)image + 5, 5);
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(5, c2.c_str(), &ack));
    TEST_ASSERT_EQUAL_UINT(10, ack);
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, r.requests);
}

/* 9. Bad chunk offset (desync/duplicate) → explicit reject, transfer
 *    intact so the server can continue from the right offset. */
/* progress probe: the update view's data source — false when idle
 * (also the null-pointer "is a transfer active" probe), received/size
 * while one is in flight, false again once it completes. */
void test_progress_tracks_transfer_lifecycle(void)
{
    FakeWriter w;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&w, &h, &r, test_log);

    uint32_t received = 0, size = 0;
    TEST_ASSERT_FALSE(ota_receiver_progress(&received, &size));
    TEST_ASSERT_FALSE(ota_receiver_progress(nullptr, nullptr));

    const char* image = "0123456789";   /* 10 bytes, two 5-byte chunks */
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v3.0.0-g3333333", p.size(), sha_hex_of(p).c_str()));

    TEST_ASSERT_TRUE(ota_receiver_progress(&received, &size));
    TEST_ASSERT_EQUAL_UINT(0, received);
    TEST_ASSERT_EQUAL_UINT(p.size(), size);

    uint32_t ack;
    std::string c1 = b64((const uint8_t*)image, 5);
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, c1.c_str(), &ack));
    TEST_ASSERT_TRUE(ota_receiver_progress(&received, &size));
    TEST_ASSERT_EQUAL_UINT(5, received);

    /* complete commits + clears: back to idle, no stale numbers */
    std::string c2 = b64((const uint8_t*)image + 5, 5);
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(5, c2.c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, r.requests);
    TEST_ASSERT_FALSE(ota_receiver_progress(&received, &size));
}

void test_bad_offset_chunk_rejected_transfer_kept(void)
{
    FakeWriter w;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&w, &h, &r, test_log);

    const char* image = "ABCDEF";
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", p.size(), sha_hex_of(p).c_str()));

    uint32_t ack = 0;
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of("ABC").c_str(), &ack));

    /* out of order */
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_BAD_OFFSET,
        ota_receiver_chunk(6, b64_of("DEF").c_str(), &ack));
    /* duplicate */
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_BAD_OFFSET,
        ota_receiver_chunk(0, b64_of("ABC").c_str(), &ack));
    TEST_ASSERT_EQUAL_UINT(3, w.bytes.size());   /* nothing extra written */

    /* the transfer is still alive: the correct chunk completes it */
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(3, b64_of("DEF").c_str(), &ack));
    TEST_ASSERT_EQUAL_UINT(6, ack);
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, r.requests);
}

/* 10. Oversized / malformed chunk payloads: more than OTA_CHUNK_BINARY_MAX
 *     decoded bytes, invalid base64, zero-length chunks, and bytes past
 *     the offered size are all rejected without touching flash or the
 *     offset. */
void test_oversized_and_malformed_chunks_rejected(void)
{
    FakeWriter w;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&w, &h, &r, test_log);

    std::vector<uint8_t> big(OTA_CHUNK_BINARY_MAX + 1, 0x5A);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", big.size(),
                           sha_hex_of(big).c_str()));

    uint32_t ack = 77;
    /* oversized: one byte past the per-line chunk constant */
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_CHUNK,
        ota_receiver_chunk(0, b64(big.data(), big.size()).c_str(), &ack));
    /* invalid base64 */
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_CHUNK,
        ota_receiver_chunk(0, "not!base64", &ack));
    /* zero-length chunk: never a legitimate wire message — accepting it
     * would write nothing yet ack "progress" */
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_CHUNK,
        ota_receiver_chunk(0, "", &ack));
    /* ack untouched by a rejected chunk */
    TEST_ASSERT_EQUAL_UINT(77, ack);
    TEST_ASSERT_TRUE(w.bytes.empty());

    /* the maximum legal chunk size is accepted */
    std::vector<uint8_t> max_chunk(OTA_CHUNK_BINARY_MAX, 0x5A);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_chunk(0, b64(max_chunk.data(), max_chunk.size()).c_str(), &ack));
    TEST_ASSERT_EQUAL_UINT(OTA_CHUNK_BINARY_MAX, ack);

    /* a chunk whose bytes would run past the offered size is malformed:
     * end this transfer (truncated complete rejects and clears), then
     * offer an 8-byte image and send 13 bytes at offset 0. */
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_TRUNCATED, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", 8,
                           sha_hex_of(payload_of("12345678")).c_str()));
    /* ack_offset is a per-call out-param written only on OTA_OK: the
     * caller baselines it per transfer, and no cross-transfer "stale
     * ack" semantics are defined (ticket 03's wiring sets it fresh
     * for each chunk it sends). So start this transfer at its own
     * baseline and pin that a reject never writes it. */
    ack = 0;
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_CHUNK,
        ota_receiver_chunk(0, b64_of("past the end").c_str(), &ack));
    TEST_ASSERT_EQUAL_UINT(0, ack);   /* out-param untouched by the reject */
    /* the new transfer wrote nothing: the fake's record is cumulative
     * across transfers, so it still holds only the accepted max chunk */
    TEST_ASSERT_EQUAL_UINT(OTA_CHUNK_BINARY_MAX, w.bytes.size());
}

/* 11. chunk/complete without a live offer → explicit reject; an offer
 *     before the seams are bound is a wiring-order error with its own
 *     outcome (never misreported as "no transfer in progress"). */
void test_ops_without_transfer_rejected(void)
{
    FakeWriter w;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&w, &h, &r, test_log);

    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_NO_TRANSFER,
        ota_receiver_chunk(0, b64_of("ABC").c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_NO_TRANSFER, ota_receiver_complete());

    /* seams un-bound (init never called / nulls): offer reports the
     * actual condition, and nothing else is reachable while idle */
    ota_receiver_init(nullptr, nullptr, nullptr, nullptr);
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_NOT_READY,
        ota_receiver_offer("v1.0.0-g0000000", 3,
                           sha_hex_of(payload_of("ABC")).c_str()));
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_NO_TRANSFER, ota_receiver_complete());

    /* re-binding the seams restores normal (still idle) behavior */
    ota_receiver_init(&w, &h, &r, test_log);
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_NO_TRANSFER, ota_receiver_complete());
    TEST_ASSERT_TRUE(w.bytes.empty());
    TEST_ASSERT_EQUAL_INT(0, r.requests);
}

/* 12. Duplicate offer mid-transfer → reject; the original survives. */
void test_duplicate_offer_rejected_original_kept(void)
{
    FakeWriter w;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&w, &h, &r, test_log);

    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", 3, sha_hex_of(payload_of("ABC")).c_str()));
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_IN_PROGRESS,
        ota_receiver_offer("v2.0.0-g1111111", 3, sha_hex_of(payload_of("ABC")).c_str()));

    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of("ABC").c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, w.begin_calls);   /* the second offer wrote nothing */
}

/* 13. Malformed offers (bad hash hex, empty fw) reject without starting;
 *     a valid offer afterwards still works. */
void test_malformed_offer_rejected_then_valid_offer_works(void)
{
    FakeWriter w;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&w, &h, &r, test_log);

    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_OFFER,
        ota_receiver_offer("v1.0.0-g0000000", 3, "not-hex"));
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_OFFER,
        ota_receiver_offer("v1.0.0-g0000000", 3, "abc"));   /* too short */
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_OFFER,
        ota_receiver_offer("", 3, sha_hex_of(payload_of("ABC")).c_str()));
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_OFFER,
        ota_receiver_offer("v1.0.0-g0000000", 0,
                           sha_hex_of(payload_of("ABC")).c_str()));   /* empty image */
    TEST_ASSERT_EQUAL_INT(0, w.begin_calls);

    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", 3, sha_hex_of(payload_of("ABC")).c_str()));
}

/* 14. A flash write failure mid-transfer aborts it: no finish, no
 *     reboot, no resume — the running firmware stays untouched. */
void test_write_error_aborts_transfer(void)
{
    FakeWriter w;
    FakeSha256 h;
    FakeReboot r;
    w.fail_write = true;
    ota_receiver_init(&w, &h, &r, test_log);

    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", 3, sha_hex_of(payload_of("ABC")).c_str()));

    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_WRITE_ERROR,
        ota_receiver_chunk(0, b64_of("ABC").c_str(), &ack));
    TEST_ASSERT_TRUE(w.abort_calls >= 1);
    TEST_ASSERT_EQUAL_INT(0, w.finish_calls);
    TEST_ASSERT_EQUAL_INT(0, r.requests);
    const char* fw = nullptr;
    uint32_t off = 0;
    TEST_ASSERT_FALSE(ota_receiver_resume(&fw, &off));
}

/* 15. Outcome details: every reject has non-empty peer-visible wording
 *     (the ota_status "detail" field must never be a bare enum). */
void test_outcome_details_are_words(void)
{
    const OtaOutcome outcomes[] = {
        OTA_REJECT_HASH_MISMATCH, OTA_REJECT_TRUNCATED, OTA_REJECT_WRITE_ERROR,
        OTA_REJECT_BAD_OFFSET, OTA_REJECT_MALFORMED_CHUNK,
        OTA_REJECT_MALFORMED_OFFER, OTA_REJECT_NO_TRANSFER,
        OTA_REJECT_NOT_READY, OTA_REJECT_IN_PROGRESS,
    };
    for (size_t i = 0; i < sizeof(outcomes) / sizeof(outcomes[0]); i++) {
        const char* d = ota_outcome_detail(outcomes[i]);
        TEST_ASSERT_NOT_NULL(d);
        TEST_ASSERT_TRUE_MESSAGE(strlen(d) > 0, d);
    }
    TEST_ASSERT_EQUAL_STRING("", ota_outcome_detail(OTA_OK));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_base64_decode_padding_variants);
    RUN_TEST(test_base64_decode_invalid_input);
    RUN_TEST(test_offer_starts_transfer_resume_absent_when_idle);
    RUN_TEST(test_in_order_chunks_written_through_writer);
    RUN_TEST(test_complete_success_commits_and_reboots_once);
    RUN_TEST(test_hash_mismatch_rejects_no_reboot);
    RUN_TEST(test_truncated_complete_rejects_no_reboot);
    RUN_TEST(test_resume_offset_reported_after_in_session_reconnect);
    RUN_TEST(test_progress_tracks_transfer_lifecycle);
    RUN_TEST(test_bad_offset_chunk_rejected_transfer_kept);
    RUN_TEST(test_oversized_and_malformed_chunks_rejected);
    RUN_TEST(test_ops_without_transfer_rejected);
    RUN_TEST(test_duplicate_offer_rejected_original_kept);
    RUN_TEST(test_malformed_offer_rejected_then_valid_offer_works);
    RUN_TEST(test_write_error_aborts_transfer);
    RUN_TEST(test_outcome_details_are_words);
    return UNITY_END();
}
