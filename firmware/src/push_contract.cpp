#include "push_contract.h"

#include <ArduinoJson.h>
#include <string.h>

/*
 * The frame is parsed WRAPPED: '[' + frame + ']'. ArduinoJson checks
 * trailing input only for scalar roots (see JsonDeserializer.hpp: the
 * InvalidInput-on-trailing path requires root isFloat()), so a bare
 * object frame silently ignores bytes after its '}'. Inside an array,
 * any content after the element — garbage, a balanced suffix like
 * `{}{}`, a second object — is a parse error (pinned by
 * test_push_contract). One copy, static: single-threaded push tick,
 * and it keeps ~4 kB off the loop-task stack.
 */
static char s_wrapped[PUSH_FRAMING_MAX_LINE + 4];

static ArduinoJson::JsonDocument s_doc;

push_contract_status_t push_contract_screen(const char *line, size_t len,
                                            push_screen_state_t *out)
{
    if (line == nullptr || out == nullptr) return PUSH_CONTRACT_NOT_JSON;
    if (len == 0) return PUSH_CONTRACT_EMPTY;
    /* a C-string view of `line` would stop early here, hiding frame
     * bytes from the parser — reject frames whose bytes contain one */
    if (memchr(line, '\0', len) != nullptr) return PUSH_CONTRACT_EMBEDDED_NUL;

    s_wrapped[0] = '[';
    memcpy(s_wrapped + 1, line, len);
    s_wrapped[len + 1] = ']';
    s_doc.clear();

    DeserializationError err = deserializeJson(s_doc, s_wrapped, len + 2);
    if (err) return PUSH_CONTRACT_NOT_JSON;   /* includes trailing input */
    if (s_doc.size() != 1) return PUSH_CONTRACT_NOT_JSON;
    JsonVariantConst frame = s_doc[0];
    if (!frame.is<JsonObjectConst>()) return PUSH_CONTRACT_NOT_JSON;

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

    static const struct {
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
    static const struct {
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
