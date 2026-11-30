/*
 * test_ota_receiver.cpp — host unit tests for the pure OTA receiver state
 * machine (src/ota_receiver.cpp). Staging sink, SHA-256 and reboot are
 * in-memory fakes behind the module's injected seams; each case pins one
 * behavior the spec (specs/spec-ota.md) demands of the board half of the
 * protocol.
 *
 * Ticket 05 (PSRAM-staged install) reshaped the sink seam: the image is
 * STAGED in the sink during offer/chunk/complete and committed to flash
 * in ONE pass only after a hash-verified complete. The ordering pins
 * therefore target the commit boundary: nothing may reach the sink's
 * "flash" record before a verified complete, and commit() runs exactly
 * once on the success path.
 */
#include <unity.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#include "ota_receiver.h"

/* shared fakes + helpers (test/test_support_ota.h, `-I test` in env:native) */
#include "test_support_ota.h"

/* ---------------- log capture ---------------- */

static std::vector<std::string> g_log_lines;

static void test_log(const char* line)
{
    g_log_lines.push_back(line);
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

/* 3. offer starts a transfer: the sink is sized at begin (capacity
 *    validation + allocation), resume reports the identity at offset
 *    0, resume is absent (false) while idle. */
void test_offer_starts_transfer_resume_absent_when_idle(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    const char* fw = nullptr;
    uint32_t off = 0;

    ota_receiver_init(&s, &h, &r, test_log);

    TEST_ASSERT_FALSE(ota_receiver_resume(&fw, &off));   /* idle */

    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.2.3-gabcdef1", 6, sha_hex_of(payload_of("ABCDEF")).c_str()));
    TEST_ASSERT_EQUAL_INT(1, s.begin_calls);
    TEST_ASSERT_EQUAL_UINT(6, s.begun_size);

    TEST_ASSERT_TRUE(ota_receiver_resume(&fw, &off));
    TEST_ASSERT_EQUAL_STRING("v1.2.3-gabcdef1", fw);
    TEST_ASSERT_EQUAL_UINT(0, off);

    /* end idle: this test leaves the transfer open by design, and the
     * module state must not leak into the next test (each test binds
     * its own stack fakes — a leaked active transfer would make the
     * next init abort through a dangling seam pointer) */
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_TRUNCATED, ota_receiver_complete());
}

/* 4. In-order chunks are STAGED (store), never flashed: every decoded
 *    byte reaches the sink's staging buffer exactly once, in wire
 *    order; the commit record stays empty until a verified complete. */
void test_in_order_chunks_staged_not_flashed(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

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
    TEST_ASSERT_EQUAL_UINT8_ARRAY(image, s.staged.data(), 10);
    TEST_ASSERT_EQUAL_UINT(10, s.staged.size());
    /* the ticket's core pin: ZERO flash I/O during the transfer */
    TEST_ASSERT_EQUAL_INT(0, s.commit_calls);
    TEST_ASSERT_TRUE(s.committed.empty());
    TEST_ASSERT_EQUAL_INT(0, r.requests);

    /* end idle (see test 3): close the transfer AFTER the pins above */
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
}

/* 5. complete → verify → commit → reboot ONLY on success: a matching
 *    digest commits the staged image in exactly ONE flash pass and
 *    requests exactly one reboot. */
void test_complete_success_commits_once_and_reboots_once(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    const char* image = "a complete image";
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v9.9.9-g1234567", p.size(), sha_hex_of(p).c_str()));

    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of(image).c_str(), &ack));
    TEST_ASSERT_EQUAL_UINT(p.size(), ack);

    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, s.commit_calls);   /* the ONE flash pass */
    TEST_ASSERT_EQUAL_UINT8_ARRAY(p.data(), s.committed.data(), p.size());
    TEST_ASSERT_EQUAL_INT(0, s.abort_calls);
    TEST_ASSERT_EQUAL_INT(1, r.requests);   /* the ONE success → reboot path */

    /* terminal: no transfer survives acceptance */
    const char* fw = nullptr;
    uint32_t off = 0;
    TEST_ASSERT_FALSE(ota_receiver_resume(&fw, &off));
}

/* 6. Hash mismatch → explicit reject, staged image discarded, NO flash
 *    pass at all, NO reboot. */
void test_hash_mismatch_no_commit_no_reboot(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    const char* image = "corrupt me";
    std::string good = sha_hex_of(payload_of(image));
    good[3] = (good[3] == 'a') ? 'b' : 'a';   /* wrong digest */
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", strlen(image), good.c_str()));

    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of(image).c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_HASH_MISMATCH, ota_receiver_complete());

    TEST_ASSERT_EQUAL_INT(0, s.commit_calls);   /* nothing was flashed */
    TEST_ASSERT_TRUE(s.committed.empty());
    TEST_ASSERT_EQUAL_INT(0, r.requests);       /* never on a bad image */
    TEST_ASSERT_TRUE(s.abort_calls >= 1);       /* staging buffer freed */
    const char* fw = nullptr;
    uint32_t off = 0;
    TEST_ASSERT_FALSE(ota_receiver_resume(&fw, &off));   /* state cleared */
}

/* 7. Truncated transfer (complete before size bytes) → reject, no flash
 *    pass, no reboot. */
void test_truncated_complete_rejects_no_reboot(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    const char* image = "AB";   /* offer says 10, only 2 ever arrive */
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", 10,
                           sha_hex_of(payload_of("ABCDEFGHIJ")).c_str()));
    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of(image).c_str(), &ack));

    TEST_ASSERT_EQUAL_INT(OTA_REJECT_TRUNCATED, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(0, s.commit_calls);
    TEST_ASSERT_EQUAL_INT(0, r.requests);
    TEST_ASSERT_TRUE(s.abort_calls >= 1);
}

/* 8. In-session reconnect: RAM-only state survives (the staged buffer
 *    included — the server resumes right into it), resume reports the
 *    next expected offset, and the transfer still completes. */
void test_resume_offset_reported_after_in_session_reconnect(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    const char* image = "0123456789";   /* 10 bytes, two 5-byte chunks */
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v2.0.0-g2222222", p.size(), sha_hex_of(p).c_str()));

    uint32_t ack;
    std::string c1 = b64((const uint8_t*)image, 5);
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, c1.c_str(), &ack));
    TEST_ASSERT_EQUAL_UINT(5, ack);

    /* socket drops and reconnects: nothing resets, hello can say where
     * to pick up (this is the ota_resume field of the wire shape) — the
     * staged prefix survives in the sink exactly as it does on the
     * board's PSRAM buffer. */
    const char* fw = nullptr;
    uint32_t off = 0;
    TEST_ASSERT_TRUE(ota_receiver_resume(&fw, &off));
    TEST_ASSERT_EQUAL_STRING("v2.0.0-g2222222", fw);
    TEST_ASSERT_EQUAL_UINT(5, off);   /* server resumes from byte 5 */

    std::string c2 = b64((const uint8_t*)image + 5, 5);
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(5, c2.c_str(), &ack));
    TEST_ASSERT_EQUAL_UINT(10, ack);
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, s.commit_calls);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(p.data(), s.committed.data(), p.size());
    TEST_ASSERT_EQUAL_INT(1, r.requests);
}

/* progress probe: the update view's data source — false when idle
 * (also the null-pointer "is a transfer active" probe), received/size
 * while one is in flight, false again once it completes. */
void test_progress_tracks_transfer_lifecycle(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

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

/* 9. Bad chunk offset (desync/duplicate) → explicit reject, transfer
 *    intact so the server can continue from the right offset. */
void test_bad_offset_chunk_rejected_transfer_kept(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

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
    TEST_ASSERT_EQUAL_UINT(3, s.staged.size());   /* nothing extra staged */

    /* the transfer is still alive: the correct chunk completes it */
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(3, b64_of("DEF").c_str(), &ack));
    TEST_ASSERT_EQUAL_UINT(6, ack);
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, r.requests);
}

/* 10. Oversized / malformed chunk payloads: more than OTA_CHUNK_BINARY_MAX
 *     decoded bytes, invalid base64, zero-length chunks, and bytes past
 *     the offered size are all rejected without touching the staging
 *     buffer or the offset. */
void test_oversized_and_malformed_chunks_rejected(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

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
     * would store nothing yet ack "progress" */
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_CHUNK,
        ota_receiver_chunk(0, "", &ack));
    /* ack untouched by a rejected chunk */
    TEST_ASSERT_EQUAL_UINT(77, ack);
    TEST_ASSERT_TRUE(s.staged.empty());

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
    /* the new transfer staged nothing (begin cleared the buffer, the
     * rejected chunk stored nothing) and nothing was ever flashed */
    TEST_ASSERT_TRUE(s.staged.empty());
    TEST_ASSERT_TRUE(s.committed.empty());

    /* end idle (see test 3): the 8-byte transfer is still open */
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_TRUNCATED, ota_receiver_complete());
}

/* 11. chunk/complete without a live offer → explicit reject; an offer
 *     before the seams are bound is a wiring-order error with its own
 *     outcome (never misreported as "no transfer in progress"). */
void test_ops_without_transfer_rejected(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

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
    ota_receiver_init(&s, &h, &r, test_log);
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_NO_TRANSFER, ota_receiver_complete());
    TEST_ASSERT_TRUE(s.staged.empty());
    TEST_ASSERT_EQUAL_INT(0, r.requests);
}

/* 12. Duplicate offer mid-transfer → reject; the original survives. */
void test_duplicate_offer_rejected_original_kept(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", 3, sha_hex_of(payload_of("ABC")).c_str()));
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_IN_PROGRESS,
        ota_receiver_offer("v2.0.0-g1111111", 3, sha_hex_of(payload_of("ABC")).c_str()));

    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of("ABC").c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, s.begin_calls);   /* the second offer staged nothing */
}

/* 13. Malformed offers (bad hash hex, empty fw) reject without starting;
 *     a valid offer afterwards still works. */
void test_malformed_offer_rejected_then_valid_offer_works(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_OFFER,
        ota_receiver_offer("v1.0.0-g0000000", 3, "not-hex"));
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_OFFER,
        ota_receiver_offer("v1.0.0-g0000000", 3, "abc"));   /* too short */
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_OFFER,
        ota_receiver_offer("", 3, sha_hex_of(payload_of("ABC")).c_str()));
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_OFFER,
        ota_receiver_offer("v1.0.0-g0000000", 0,
                           sha_hex_of(payload_of("ABC")).c_str()));   /* empty image */
    TEST_ASSERT_EQUAL_INT(0, s.begin_calls);

    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", 3, sha_hex_of(payload_of("ABC")).c_str()));

    /* end idle (see test 3): the valid offer is still open */
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_TRUNCATED, ota_receiver_complete());
}

/* 14. Capacity guard: an offer larger than the sink can hold is
 *     rejected UP FRONT (its own outcome, sink never begun — never
 *     after a full transfer), and a subsequent smaller offer works. */
void test_offer_larger_than_sink_capacity_rejected_up_front(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    s.capacity_ = 16;
    ota_receiver_init(&s, &h, &r, test_log);

    TEST_ASSERT_EQUAL_INT(OTA_REJECT_TOO_LARGE,
        ota_receiver_offer("v1.0.0-g0000000", 17,
                           sha_hex_of(payload_of("0123456789ABCDEF!")).c_str()));
    TEST_ASSERT_EQUAL_INT(0, s.begin_calls);   /* rejected before begin */
    const char* fw = nullptr;
    uint32_t off = 0;
    TEST_ASSERT_FALSE(ota_receiver_resume(&fw, &off));   /* nothing started */

    /* a fitting offer is accepted and completes normally */
    const char* image = "0123456789ABCDEF";   /* exactly 16 bytes */
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", p.size(), sha_hex_of(p).c_str()));
    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of(image).c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, s.commit_calls);
    TEST_ASSERT_EQUAL_INT(1, r.requests);
}

/* 15. A staging (store) failure mid-transfer aborts it: no commit, no
 *     reboot, no resume — the running firmware stays untouched. */
void test_store_error_aborts_transfer(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    s.fail_store = true;
    ota_receiver_init(&s, &h, &r, test_log);

    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", 3, sha_hex_of(payload_of("ABC")).c_str()));

    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_WRITE_ERROR,
        ota_receiver_chunk(0, b64_of("ABC").c_str(), &ack));
    TEST_ASSERT_TRUE(s.abort_calls >= 1);
    TEST_ASSERT_EQUAL_INT(0, s.commit_calls);
    TEST_ASSERT_EQUAL_INT(0, r.requests);
    const char* fw = nullptr;
    uint32_t off = 0;
    TEST_ASSERT_FALSE(ota_receiver_resume(&fw, &off));
}

/* 16. Commit failure (the single flash pass fails) → reject + NO
 *     reboot: the running firmware is untouched and the transfer is
 *     cleared (the staging buffer freed, nothing resumable). */
void test_commit_failure_rejects_no_reboot(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    s.fail_commit = true;
    ota_receiver_init(&s, &h, &r, test_log);

    const char* image = "verified but uncommittable";
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", p.size(), sha_hex_of(p).c_str()));
    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of(image).c_str(), &ack));

    /* the hash matched, so commit was attempted — and only it failed */
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_WRITE_ERROR, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, s.commit_calls);
    TEST_ASSERT_TRUE(s.abort_calls >= 1);       /* staging buffer freed */
    TEST_ASSERT_EQUAL_INT(0, r.requests);       /* NO reboot on a failed install */
    const char* fw = nullptr;
    uint32_t off = 0;
    TEST_ASSERT_FALSE(ota_receiver_resume(&fw, &off));   /* state cleared */
}

/* 17. Re-init mid-transfer (the board's once-at-boot init makes this
 *     board-unreachable, but the harness binds fresh stack fakes per
 *     test, so the module must survive it deterministically): the
 *     active transfer's staging buffer is freed (abort, not stranded),
 *     the receiver resets to idle, and the same sink accepts a fresh
 *     transfer afterwards. */
void test_reinit_mid_transfer_frees_staged_buffer(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    const char* image = "0123456789";
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", p.size(), sha_hex_of(p).c_str()));
    uint32_t ack;
    std::string c1 = b64((const uint8_t*)image, 5);
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, c1.c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(0, s.abort_calls);

    ota_receiver_init(&s, &h, &r, test_log);   /* rebind the same seams */
    TEST_ASSERT_TRUE(s.abort_calls >= 1);   /* staged buffer freed, not stranded */
    TEST_ASSERT_FALSE(ota_receiver_resume(nullptr, nullptr));   /* idle again */

    /* the sink is usable again: a fresh transfer completes normally */
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v2.0.0-g2222222", p.size(), sha_hex_of(p).c_str()));
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of(image).c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, s.commit_calls);
    TEST_ASSERT_EQUAL_INT(1, r.requests);
}

/* 18. Transfer-inactivity pump (ticket 06): idle board — a no-op that
 *     never reports an abort, whatever the stamps. */
void test_stall_pump_idle_is_noop(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    TEST_ASSERT_FALSE(ota_receiver_transfer_tick(0));
    TEST_ASSERT_FALSE(ota_receiver_transfer_tick(1000));
    TEST_ASSERT_FALSE(ota_receiver_transfer_tick(0xFFFFFFFF));   /* wrap-domain */
    TEST_ASSERT_EQUAL_INT(0, s.abort_calls);   /* nothing was ever freed */
}

/* 19. The stall boundary: the pump stamps the clock on its first tick
 *     after the offer, and a quiet transfer under the window is alive.
 *     This is also the stalled-but-reconnecting case — the transfer
 *     must NOT be aborted while the timeout is not exhausted, and it
 *     completes normally afterwards. */
void test_stall_under_timeout_transfer_alive_and_completes(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    const char* image = "0123456789";
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", p.size(), sha_hex_of(p).c_str()));

    /* first tick stamps the clock at t = 1000 */
    TEST_ASSERT_FALSE(ota_receiver_transfer_tick(1000));
    /* still under the window, however many ticks later: not aborted */
    TEST_ASSERT_FALSE(ota_receiver_transfer_tick(999 + OTA_TRANSFER_STALL_MS - 1));
    TEST_ASSERT_TRUE(ota_receiver_resume(nullptr, nullptr));   /* still staged */
    TEST_ASSERT_TRUE(ota_receiver_progress(nullptr, nullptr)); /* view still up */
    TEST_ASSERT_EQUAL_INT(0, s.abort_calls);

    /* and the transfer still completes normally: chunks flowed again */
    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_chunk(0, b64((const uint8_t*)image, 5).c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_chunk(5, b64((const uint8_t*)image + 5, 5).c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, s.commit_calls);
    TEST_ASSERT_EQUAL_INT(0, s.abort_calls);   /* the good end, never aborted */
}

/* 20. The stall boundary, other side: quiet >= the window aborts —
 *     exactly AT the boundary (that is the decision “age >= timeout”),
 *     and it is terminal: sink freed, resume + progress + view dropped,
 *     late chunks rejected with no transfer. */
void test_stall_at_timeout_aborts_terminal(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    const char* image = "0123456789";
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", p.size(), sha_hex_of(p).c_str()));
    ota_receiver_transfer_tick(5000);   /* stamp t = 5000 */

    TEST_ASSERT_TRUE(ota_receiver_transfer_tick(5000 + OTA_TRANSFER_STALL_MS));
    TEST_ASSERT_TRUE(s.abort_calls >= 1);          /* the PSRAM staging freed */
    const char* fw = nullptr;
    uint32_t off = 0;
    TEST_ASSERT_FALSE(ota_receiver_resume(&fw, &off));   /* hello: no ota_resume */
    TEST_ASSERT_FALSE(ota_receiver_progress(nullptr, nullptr)); /* view drops */

    /* terminal: the same tick of silence changed nothing else, late
     * chunks are plain no-transfer rejects, and the pump stays idle */
    TEST_ASSERT_FALSE(ota_receiver_transfer_tick(5000 + OTA_TRANSFER_STALL_MS + 1));
    uint32_t ack = 0;
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_NO_TRANSFER,
        ota_receiver_chunk(5, b64((const uint8_t*)image + 5, 5).c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_NO_TRANSFER, ota_receiver_complete());
}

/* 21. A quiet gap UNDER the window followed by a resumed chunk is the
 *     stalled-but-reconnecting case: the chunk re-arms the clock no
 *     matter how long the silence that preceded it was, because the
 *     clock is stamped at pump granularity from the chunk onward. */
void test_chunk_resumes_after_quiet_gap_not_aborted(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    const char* image = "0123456789";
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", p.size(), sha_hex_of(p).c_str()));
    ota_receiver_transfer_tick(1000);   /* stamp t = 1000 */

    /* one chunk inside the window, a long reconnect ladder later */
    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_chunk(0, b64((const uint8_t*)image, 5).c_str(), &ack));
    /* the pump re-stamps on its next run — at 1000 + STALL - 1, an age
     * that would have aborted WITHOUT the chunk landing in between */
    uint32_t t_next = 1000 + OTA_TRANSFER_STALL_MS - 1;
    TEST_ASSERT_FALSE(ota_receiver_transfer_tick(t_next));   /* re-stamped */

    /* quiet AGAIN from the new stamp: still alive at the last ms, dead at the boundary */
    TEST_ASSERT_FALSE(ota_receiver_transfer_tick(t_next + OTA_TRANSFER_STALL_MS - 1));
    TEST_ASSERT_TRUE(ota_receiver_progress(nullptr, nullptr));
    ota_receiver_transfer_tick(t_next + OTA_TRANSFER_STALL_MS - 1);   /* re-stamp */

    /* the resumed transfer finishes through the reconnect */
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_chunk(5, b64((const uint8_t*)image + 5, 5).c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(0, s.abort_calls);   /* the reconnect ladder never aborted it */
    TEST_ASSERT_EQUAL_INT(1, s.commit_calls);
    TEST_ASSERT_EQUAL_INT(1, r.requests);
}

/* 22. A chunk REJECT is not progress: a malformed (or mis-offset) chunk
 *     must not re-arm the stall clock — a peer stuck sending garbage
 *     while the transfer never advances is still a stalled transfer.
 *     The pump keeps the old stamp and the boundary still fires. */
void test_rejected_chunk_does_not_rearm_stall_clock(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    const char* image = "ABCDEF";
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", p.size(), sha_hex_of(p).c_str()));
    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of("ABC").c_str(), &ack));
    ota_receiver_transfer_tick(1000);   /* stamp t = 1000 */

    /* quiet from there — a malformed chunk arrives at the boundary and
     * is rejected (transfer intact, as always), but it must NOT buy the
     * transfer a fresh window */
    TEST_ASSERT_FALSE(ota_receiver_transfer_tick(1000 + OTA_TRANSFER_STALL_MS - 1));
    TEST_ASSERT_EQUAL_INT(OTA_REJECT_MALFORMED_CHUNK,
        ota_receiver_chunk(3, "not!base64", &ack));
    TEST_ASSERT_TRUE(ota_receiver_transfer_tick(1000 + OTA_TRANSFER_STALL_MS));
    TEST_ASSERT_TRUE(s.abort_calls >= 1);   /* the stalled transfer still ends */
    TEST_ASSERT_FALSE(ota_receiver_progress(nullptr, nullptr));
}

/* 23. A fresh offer AFTER a stall abort starts clean — the re-offer
 *     path the incident recovery relies on: full transfer from byte 0,
 *     new clock, normal completion. (The RAM-only design's honest cost:
 *     the aborted partial is re-sent, not resumed.) */
void test_offer_after_stall_abort_starts_fresh(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", 6, sha_hex_of(payload_of("ABCDEF")).c_str()));
    uint32_t ack;
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of("ABC").c_str(), &ack));
    ota_receiver_transfer_tick(2000);   /* stamp */
    TEST_ASSERT_TRUE(ota_receiver_transfer_tick(2000 + OTA_TRANSFER_STALL_MS));
    TEST_ASSERT_TRUE(s.abort_calls >= 1);

    /* the re-offer: accepted, a fresh transfer from byte 0 that completes */
    const char* image = "ABCDEF";
    std::vector<uint8_t> p = payload_of(image);
    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", p.size(), sha_hex_of(p).c_str()));
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_chunk(0, b64_of(image).c_str(), &ack));
    TEST_ASSERT_EQUAL_INT(6, ack);   /* from byte 0, not the aborted offset */
    TEST_ASSERT_EQUAL_INT(OTA_OK, ota_receiver_complete());
    TEST_ASSERT_EQUAL_INT(1, s.commit_calls);
    TEST_ASSERT_EQUAL_INT(1, r.requests);
}

/* 24. The stall clock is wrap-safe (the module's one shared unsigned-
 *     subtraction idiom): a stamp near the millis() rollover with the
 *     next ticks across it must neither abort early nor live forever. */
void test_stall_clock_survives_millis_wrap(void)
{
    FakeSink s;
    FakeSha256 h;
    FakeReboot r;
    ota_receiver_init(&s, &h, &r, test_log);

    TEST_ASSERT_EQUAL_INT(OTA_OK,
        ota_receiver_offer("v1.0.0-g0000000", 6, sha_hex_of(payload_of("ABCDEF")).c_str()));
    TEST_ASSERT_FALSE(ota_receiver_transfer_tick(0xFFFFFF00u));   /* stamp near wrap */

    /* just across the rollover: tiny unsigned age — alive; the window's
     * boundary itself also wraps (0xFFFFFF00 + STALL == 179744) and
     * fires exactly there, not a tick earlier */
    TEST_ASSERT_FALSE(ota_receiver_transfer_tick(1500u));
    TEST_ASSERT_FALSE(ota_receiver_transfer_tick(0xFFFFFF00u + OTA_TRANSFER_STALL_MS - 1));
    TEST_ASSERT_TRUE(ota_receiver_transfer_tick(0xFFFFFF00u + OTA_TRANSFER_STALL_MS));
    TEST_ASSERT_TRUE(s.abort_calls >= 1);
    TEST_ASSERT_FALSE(ota_receiver_progress(nullptr, nullptr));
}

/* 25. Outcome details: every reject has non-empty peer-visible wording
 *     (the ota_status "detail" field must never be a bare enum). */
void test_outcome_details_are_words(void)
{
    const OtaOutcome outcomes[] = {
        OTA_REJECT_HASH_MISMATCH, OTA_REJECT_TRUNCATED, OTA_REJECT_WRITE_ERROR,
        OTA_REJECT_BAD_OFFSET, OTA_REJECT_MALFORMED_CHUNK,
        OTA_REJECT_MALFORMED_OFFER, OTA_REJECT_NO_TRANSFER,
        OTA_REJECT_NOT_READY, OTA_REJECT_IN_PROGRESS, OTA_REJECT_TOO_LARGE,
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
    RUN_TEST(test_in_order_chunks_staged_not_flashed);
    RUN_TEST(test_complete_success_commits_once_and_reboots_once);
    RUN_TEST(test_hash_mismatch_no_commit_no_reboot);
    RUN_TEST(test_truncated_complete_rejects_no_reboot);
    RUN_TEST(test_resume_offset_reported_after_in_session_reconnect);
    RUN_TEST(test_progress_tracks_transfer_lifecycle);
    RUN_TEST(test_bad_offset_chunk_rejected_transfer_kept);
    RUN_TEST(test_oversized_and_malformed_chunks_rejected);
    RUN_TEST(test_ops_without_transfer_rejected);
    RUN_TEST(test_duplicate_offer_rejected_original_kept);
    RUN_TEST(test_malformed_offer_rejected_then_valid_offer_works);
    RUN_TEST(test_offer_larger_than_sink_capacity_rejected_up_front);
    RUN_TEST(test_store_error_aborts_transfer);
    RUN_TEST(test_commit_failure_rejects_no_reboot);
    RUN_TEST(test_reinit_mid_transfer_frees_staged_buffer);
    RUN_TEST(test_stall_pump_idle_is_noop);
    RUN_TEST(test_stall_under_timeout_transfer_alive_and_completes);
    RUN_TEST(test_stall_at_timeout_aborts_terminal);
    RUN_TEST(test_chunk_resumes_after_quiet_gap_not_aborted);
    RUN_TEST(test_rejected_chunk_does_not_rearm_stall_clock);
    RUN_TEST(test_offer_after_stall_abort_starts_fresh);
    RUN_TEST(test_stall_clock_survives_millis_wrap);
    RUN_TEST(test_outcome_details_are_words);
    return UNITY_END();
}
