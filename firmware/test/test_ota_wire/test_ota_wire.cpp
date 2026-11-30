/*
 * test_ota_wire.cpp — host unit tests for the pure ota-line dispatcher
 * (src/ota_wire.cpp), driven through the real receiver with seam fakes:
 * exact reply bytes for accepted/ack/done/rejected, and tolerance of
 * unknown future ops.
 */
#include <unity.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#include "ota_receiver.h"
#include "ota_wire.h"

#include "test_support_ota.h"


static std::string route(const OtaWireMsg& msg)
{
    char reply[OTA_WIRE_REPLY_MAX];
    size_t len = 0;
    memset(reply, 0, sizeof(reply));
    if (!ota_wire_route(&msg, reply, sizeof(reply), &len))
        return std::string();
    TEST_ASSERT_TRUE_MESSAGE(len > 0 && len < sizeof(reply), reply);
    TEST_ASSERT_EQUAL_CHAR('\n', reply[len - 1]);
    return std::string(reply, len);
}

static OtaWireMsg offer_msg(const char* fw, uint32_t size, const char* sha)
{
    OtaWireMsg m = {};
    m.op = "offer";
    m.fw = fw;
    m.size = size;
    m.sha256 = sha;
    return m;
}

static OtaWireMsg chunk_msg(uint32_t offset, const char* b64)
{
    OtaWireMsg m = {};
    m.op = "chunk";
    m.offset = offset;
    m.b64 = b64;
    return m;
}

static OtaWireMsg complete_msg(void)
{
    OtaWireMsg m = {};
    m.op = "complete";
    return m;
}

/* ---------------- Unity plumbing ---------------- */

static FakeSink g_writer;
static FakeSha256 g_sha;
static FakeReboot g_reboot;

void setUp(void)
{
    g_writer.staged.clear();
    g_reboot.requests = 0;
    ota_receiver_init(&g_writer, &g_sha, &g_reboot, nullptr);
}
void tearDown(void) {}

/* 1. The full happy path: offer → accepted, chunks → acks, complete → done. */
void test_happy_path_reply_lines(void)
{
    const char* image = "ABCDEFGHIJ";
    std::string sha = sha_hex_of(payload_of(image));

    OtaWireMsg offer = offer_msg("v1.2.3-gabcdef1", 10, sha.c_str());
    TEST_ASSERT_EQUAL_STRING(
        "{\"v\":1,\"ota_status\":{\"result\":\"accepted\"}}\n",
        route(offer).c_str());

    std::string e1 = b64_of("ABC");
    OtaWireMsg c1 = chunk_msg(0, e1.c_str());
    TEST_ASSERT_EQUAL_STRING("{\"v\":1,\"ota_ack\":{\"offset\":3}}\n",
                             route(c1).c_str());

    std::string e2 = b64_of("DEFGHIJ");
    OtaWireMsg c2 = chunk_msg(3, e2.c_str());
    TEST_ASSERT_EQUAL_STRING("{\"v\":1,\"ota_ack\":{\"offset\":10}}\n",
                             route(c2).c_str());

    TEST_ASSERT_EQUAL_STRING(
        "{\"v\":1,\"ota_status\":{\"result\":\"done\"}}\n",
        route(complete_msg()).c_str());
    TEST_ASSERT_EQUAL_INT(1, g_reboot.requests);
}

/* 2. Every reject replies rejected with a detail word. */
void test_rejects_reply_status_with_detail_word(void)
{
    /* malformed offer: bad digest hex */
    OtaWireMsg bad_offer = offer_msg("v1.0.0-g0000000", 10, "nothex");
    TEST_ASSERT_EQUAL_STRING(
        "{\"v\":1,\"ota_status\":{\"result\":\"rejected\",\"detail\":\"malformed offer\"}}\n",
        route(bad_offer).c_str());

    /* chunk with no transfer in progress */
    std::string stray_b64 = b64_of("ABC");
    OtaWireMsg stray = chunk_msg(0, stray_b64.c_str());
    TEST_ASSERT_EQUAL_STRING(
        "{\"v\":1,\"ota_status\":{\"result\":\"rejected\",\"detail\":\"no transfer in progress\"}}\n",
        route(stray).c_str());

    /* a live transfer, then a hash-mismatch complete */
    const char* image = "corrupt me";
    std::string good = sha_hex_of(payload_of(image));
    good[3] = (good[3] == 'a') ? 'b' : 'a';
    OtaWireMsg offer = offer_msg("v1.0.0-g0000000", strlen(image), good.c_str());
    route(offer);
    std::string image_b64 = b64_of(image);
    OtaWireMsg c = chunk_msg(0, image_b64.c_str());
    route(c);
    TEST_ASSERT_EQUAL_STRING(
        "{\"v\":1,\"ota_status\":{\"result\":\"rejected\",\"detail\":\"hash mismatch\"}}\n",
        route(complete_msg()).c_str());
    TEST_ASSERT_EQUAL_INT(0, g_reboot.requests);
}

/* 3. A rejected chunk leaves the transfer alive. */
void test_bad_offset_chunk_then_recovery(void)
{
    const char* image = "ABCDEF";
    std::string sha = sha_hex_of(payload_of(image));
    route(offer_msg("v1.0.0-g0000000", strlen(image), sha.c_str()));

    std::string wrong_b64 = b64_of("DEF");
    OtaWireMsg wrong = chunk_msg(3, wrong_b64.c_str());
    TEST_ASSERT_EQUAL_STRING(
        "{\"v\":1,\"ota_status\":{\"result\":\"rejected\",\"detail\":\"unexpected chunk offset\"}}\n",
        route(wrong).c_str());

    std::string right_b64 = b64_of("ABC");
    OtaWireMsg right = chunk_msg(0, right_b64.c_str());
    TEST_ASSERT_EQUAL_STRING("{\"v\":1,\"ota_ack\":{\"offset\":3}}\n",
                             route(right).c_str());
}

/* 4. Unknown future op: ignored, zero reply bytes, no state touched. */
void test_unknown_op_is_ignored_without_reply(void)
{
    const char* image = "ABC";
    std::string sha = sha_hex_of(payload_of(image));
    OtaWireMsg offer = offer_msg("v1.0.0-g0000000", strlen(image), sha.c_str());
    route(offer);

    OtaWireMsg future = {};
    future.op = "abort";   /* a hypothetical future op */
    char reply[OTA_WIRE_REPLY_MAX];
    size_t len = 99;
    TEST_ASSERT_FALSE(ota_wire_route(&future, reply, sizeof(reply), &len));


    OtaWireMsg none = {};
    TEST_ASSERT_FALSE(ota_wire_route(&none, reply, sizeof(reply), &len));


    std::string resume_b64 = b64_of("ABC");
    OtaWireMsg c = chunk_msg(0, resume_b64.c_str());
    TEST_ASSERT_EQUAL_STRING("{\"v\":1,\"ota_ack\":{\"offset\":3}}\n",
                             route(c).c_str());
    TEST_ASSERT_EQUAL_STRING(
        "{\"v\":1,\"ota_status\":{\"result\":\"done\"}}\n",
        route(complete_msg()).c_str());
}

/* 5. Every reply the dispatcher can emit fits OTA_WIRE_REPLY_MAX. */
void test_reply_lines_fit_the_reply_buffer(void)
{
    const OtaOutcome rejects[] = {
        OTA_REJECT_HASH_MISMATCH, OTA_REJECT_TRUNCATED, OTA_REJECT_WRITE_ERROR,
        OTA_REJECT_BAD_OFFSET, OTA_REJECT_MALFORMED_CHUNK,
        OTA_REJECT_MALFORMED_OFFER, OTA_REJECT_NO_TRANSFER,
        OTA_REJECT_NOT_READY, OTA_REJECT_IN_PROGRESS,
    };
    const char* image = "AB";
    std::string sha = sha_hex_of(payload_of(image));
    for (size_t i = 0; i < sizeof(rejects) / sizeof(rejects[0]); i++) {
        char reply[OTA_WIRE_REPLY_MAX];
        size_t len = 0;
        /* drive each outcome with its producing op */
        OtaWireMsg m = {};
        switch (rejects[i]) {
        case OTA_REJECT_HASH_MISMATCH:
        case OTA_REJECT_TRUNCATED:
            m.op = "complete";
            /* a 2-byte offer with no chunks: truncated; wrong digest:
             * hash mismatch */
            if (rejects[i] == OTA_REJECT_TRUNCATED) {
                OtaWireMsg off = offer_msg("v1.0.0-g0000000", 2, sha.c_str());
                route(off);
                TEST_ASSERT_TRUE(ota_wire_route(&m, reply, sizeof(reply), &len));
            } else {
                std::string bad = sha; bad[3] = (bad[3] == 'a') ? 'b' : 'a';
                OtaWireMsg off = offer_msg("v1.0.0-g0000000", 2, bad.c_str());
                route(off);
                std::string enc2 = b64_of("AB");
                OtaWireMsg c = chunk_msg(0, enc2.c_str());
                route(c);
                TEST_ASSERT_TRUE(ota_wire_route(&m, reply, sizeof(reply), &len));
            }
            break;
        case OTA_REJECT_MALFORMED_OFFER:
        case OTA_REJECT_NOT_READY:
        case OTA_REJECT_IN_PROGRESS:
            m.op = "offer";
            m.fw = "v1.0.0-g0000000";
            m.size = 2;
            m.sha256 = (rejects[i] == OTA_REJECT_MALFORMED_OFFER) ? "bad"
                                                                 : sha.c_str();
            TEST_ASSERT_TRUE(ota_wire_route(&m, reply, sizeof(reply), &len));
            break;
        default: {
            std::string enc = b64_of("AB");
            m.op = "chunk";
            m.offset = 0;
            m.b64 = enc.c_str();
            TEST_ASSERT_TRUE(ota_wire_route(&m, reply, sizeof(reply), &len));
            break;
        }
        }
        TEST_ASSERT_TRUE_MESSAGE(len > 0 && len < OTA_WIRE_REPLY_MAX, reply);
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_happy_path_reply_lines);
    RUN_TEST(test_rejects_reply_status_with_detail_word);
    RUN_TEST(test_bad_offset_chunk_then_recovery);
    RUN_TEST(test_unknown_op_is_ignored_without_reply);
    RUN_TEST(test_reply_lines_fit_the_reply_buffer);
    return UNITY_END();
}
