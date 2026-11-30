/* test_support_ota.h — shared fakes + helpers for the pure-OTA native
 * tests (review P2: duplicated code). Each test dir still builds its
 * own binary, but the definitions are identical — one header, one
 * `-I test` include path in the [env:native] build.
 *
 * Everything here is header-only and test-side only: the seams
 * (OtaStagingSink / OtaSha256 / OtaReboot) belong to the pure modules
 *; production code never includes this file. */

#ifndef TEST_SUPPORT_OTA_H
#define TEST_SUPPORT_OTA_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#include "ota_receiver.h"

/* In-memory staging sink: the staged byte stream is what store()
 * appends to (the RAM buffer on the board); `committed` is the record
 * of the single flash pass — the assertion target for "no flash I/O
 * before a verified complete". Failure-injection flags let tests walk
 * the begin/store/commit error paths. */
class FakeSink : public OtaStagingSink {
public:
    size_t capacity_ = 1024 * 1024;   /* generous default; tests shrink it */
    std::vector<uint8_t> staged;      /* store() appends here              */
    std::vector<uint8_t> committed;   /* what commit() flashed             */
    size_t begun_size = 0;
    int begin_calls = 0, commit_calls = 0, abort_calls = 0;
    bool begin_ok = true;
    bool fail_store = false;
    bool fail_commit = false;

    size_t capacity() const override { return capacity_; }
    bool begin(size_t image_size) override
    {
        begin_calls++;
        begun_size = image_size;
        if (!begin_ok || image_size > capacity_) return false;
        staged.clear();
        return true;
    }
    bool store(const uint8_t* data, size_t len) override
    {
        if (fail_store) return false;
        staged.insert(staged.end(), data, data + len);
        return true;
    }
    bool commit() override
    {
        commit_calls++;
        if (fail_commit) return false;
        committed = staged;
        return true;
    }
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

/* ---------------- helpers ---------------- */

static std::vector<uint8_t> payload_of(const char* s)
{
    return std::vector<uint8_t>(s, s + strlen(s));
}

/* Standard padded base64 encoder (test-side; the module owns decoding). */
static inline std::string b64(const uint8_t* data, size_t len)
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

static inline std::string b64_of(const char* s)
{
    return b64((const uint8_t*)s, strlen(s));
}

/* The expected sha256 hex for a payload, using the SAME fake digest the
 * module's hasher seam computes in these tests. */
static inline std::string sha_hex_of(const std::vector<uint8_t>& payload)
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

#endif /* TEST_SUPPORT_OTA_H */
