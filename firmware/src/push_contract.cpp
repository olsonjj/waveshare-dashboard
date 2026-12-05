#include "push_contract.h"

#include <ArduinoJson.h>
#include <string.h>

/* Byte-counting reader: ArduinoJson's object-root parse stops at the
 * closing '}' without checking what follows. Tracking the reader's
 * position lets the caller prove the whole frame was consumed (apart
 * from trailing JSON whitespace) instead of relying on the parser's
 * root-type-dependent trailing check. */
class FrameReader {
    const char *data_;
    size_t len_;

public:
    size_t pos;   /* bytes consumed by the parser */

    FrameReader(const char *data, size_t len) : data_(data), len_(len), pos(0) {}

    int read()
    {
        if (pos >= len_) return 0;
        return (unsigned char)data_[pos++];
    }

    size_t readBytes(char *out, size_t n)
    {
        size_t i = 0;
        while (i < n && pos < len_) out[i++] = data_[pos++];
        return i;
    }
};

static bool is_json_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

push_contract_status_t push_contract_screen(const char *line, size_t len,
                                            push_screen_state_t *out,
                                            ArduinoJson::JsonDocument& doc)
{
    if (line == nullptr || out == nullptr) return PUSH_CONTRACT_NOT_JSON;
    if (len == 0) return PUSH_CONTRACT_EMPTY;
    /* framing delivers at most PUSH_FRAMING_MAX_LINE - 1 payload bytes;
     * reject a direct caller that would exceed the contract bound */
    if (len >= PUSH_FRAMING_MAX_LINE) return PUSH_CONTRACT_NOT_JSON;
    /* a C-string view of `line` would stop early here, hiding frame
     * bytes from the parser — reject frames whose bytes contain one */
    if (memchr(line, '\0', len) != nullptr) return PUSH_CONTRACT_EMBEDDED_NUL;

    FrameReader reader(line, len);
    DeserializationError err = deserializeJson(doc, reader);
    if (err) return PUSH_CONTRACT_NOT_JSON;
    /* The parser stops at the root's closing brace/bracket; require the
     * rest of the frame to be JSON whitespace only. This is what makes
     * "one v1 object" a full-frame property (a wrapper array alone does
     * NOT: ArduinoJson skips its trailing-input check for array roots,
     * so a stray ']' could close the wrapper early). */
    size_t consumed = reader.pos;
    while (consumed < len && is_json_space(line[consumed])) consumed++;
    if (consumed != len) return PUSH_CONTRACT_NOT_JSON;
    if (!doc.is<JsonObjectConst>()) return PUSH_CONTRACT_NOT_JSON;
    JsonObjectConst frame = doc.as<JsonObjectConst>();

    JsonVariantConst v = frame["v"];
    if (!(v.is<uint32_t>() && v.as<uint32_t>() == 1))
        return PUSH_CONTRACT_BAD_VERSION;

    /* ota frames carry no screen fields; the caller re-parses and
     * routes them (handle_ota_line) — receiver-side malformed-op
     * handling is unchanged */
    if (!frame["ota"].isNull()) return PUSH_CONTRACT_OTA_LINE;

    /* required scalars: present, correctly typed, no defaults */
    JsonVariantConst epoch_v = frame["epoch"];
    if (epoch_v.isUnbound()) return PUSH_CONTRACT_MISSING_FIELD;
    if (!epoch_v.is<long long>()) return PUSH_CONTRACT_BAD_FIELD;
    int64_t epoch = epoch_v.as<long long>();
    if (epoch < 0) return PUSH_CONTRACT_BAD_FIELD;

    const struct {
        const char *name;
        uint32_t *dst;
    } u32s[] = {
        {"watts_now", &out->watts_now},
        {"wh_today", &out->wh_today},
        {"watts_peak_today", &out->watts_peak_today},
        {"wh_7day", &out->wh_7day},
    };
    for (size_t i = 0; i < sizeof(u32s) / sizeof(u32s[0]); i++) {
        JsonVariantConst f = frame[u32s[i].name];
        if (f.isUnbound()) return PUSH_CONTRACT_MISSING_FIELD;
        if (!f.is<uint32_t>()) return PUSH_CONTRACT_BAD_FIELD;
        *u32s[i].dst = f.as<uint32_t>();
    }

    /* required arrays: exact contract length, every entry numeric
     * (negative entries mean future/unknown on the wire) */
    const struct {
        const char *name;
        float *dst;
        size_t n;
    } arrays[] = {
        {"kwh_15m", out->kwh_15m, PUSH_CONTRACT_BUCKETS},
        {"history_days_kwh", out->days_kwh, PUSH_CONTRACT_HIST_DAYS},
        {"history_weeks_kwh", out->weeks_kwh, PUSH_CONTRACT_HIST_WEEKS},
    };
    for (size_t i = 0; i < sizeof(arrays) / sizeof(arrays[0]); i++) {
        JsonVariantConst a = frame[arrays[i].name];
        if (a.isUnbound()) return PUSH_CONTRACT_MISSING_FIELD;
        JsonArrayConst arr = a.as<JsonArrayConst>();
        if (arr.isNull() || arr.size() != arrays[i].n)
            return PUSH_CONTRACT_BAD_ARRAY;
        for (size_t j = 0; j < arrays[i].n; j++) {
            if (!arr[j].is<float>()) return PUSH_CONTRACT_BAD_ARRAY;
            arrays[i].dst[j] = arr[j].as<float>();
        }
    }

    out->epoch = epoch;
    return PUSH_CONTRACT_OK;
}

const char *push_contract_status_text(push_contract_status_t status)
{
    switch (status) {
    case PUSH_CONTRACT_EMPTY: return "empty frame";
    case PUSH_CONTRACT_OK: return "ok";
    case PUSH_CONTRACT_OTA_LINE: return "ota frame";
    case PUSH_CONTRACT_NOT_JSON: return "not one v1 JSON object";
    case PUSH_CONTRACT_BAD_VERSION: return "unknown contract version";
    case PUSH_CONTRACT_MISSING_FIELD: return "missing required field";
    case PUSH_CONTRACT_BAD_FIELD: return "field of wrong type";
    case PUSH_CONTRACT_BAD_ARRAY: return "kWh array wrong length/type";
    case PUSH_CONTRACT_EMBEDDED_NUL: return "embedded NUL";
    default: return "unknown status";
    }
}
