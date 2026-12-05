/*
 * push_contract.h — pure parse+validate for ONE pushed contract frame
 * (server/src/contract.rs, spec.md): either the complete v1 screen
 * state or a v1 frame carrying an "ota" member.
 *
 * This module is the OTA selfcheck's currency (spec-ota story 23):
 * a frame the board counts as a valid screen-state line only after
 * this module accepts it. Validity is STRICT:
 *   - the frame must parse as ONE v1 JSON object — trailing bytes
 *     after the top-level value are rejected (ArduinoJson alone is
 *     lenient here), as is any embedded NUL that could hide bytes
 *     from a C-string parse;
 *   - every required screen member must be present and correctly
 *     typed — `{"v":1}` is NOT valid screen state (fields are never
 *     defaulted into validity);
 *   - the three kWh arrays must be arrays of exactly the contracted
 *     lengths with numeric (possibly negative = unknown) entries.
 *
 * Pure on purpose (the receiver's purity pattern): ArduinoJson + C
 * only, no Arduino/ESP includes — the native Unity harness
 * (test_push_contract) pins the schema, and push_client.cpp wires the
 * framing events (push_framing.h) to it.
 */
#ifndef PUSH_CONTRACT_H
#define PUSH_CONTRACT_H

#include <stddef.h>
#include <stdint.h>

#include <ArduinoJson.hpp>

#include "push_framing.h"   /* frame length bound */

/* Contracted array lengths (server/src/contract.rs). */
#define PUSH_CONTRACT_BUCKETS 96    /* kwh_15m; index = hour*4 + min/15 */
#define PUSH_CONTRACT_HIST_DAYS 30  /* history_days_kwh; 29 = today */
#define PUSH_CONTRACT_HIST_WEEKS 26 /* history_weeks_kwh; 25 = this week */

typedef enum {
    PUSH_CONTRACT_EMPTY = 0,     /* zero-length frame (defensive; framing
                                  * delivers BLANK instead) */
    PUSH_CONTRACT_OK,            /* complete, valid v1 SCREEN-STATE frame */
    PUSH_CONTRACT_OTA_LINE,      /* valid v1 frame with an "ota" member —
                                  * no screen fields; caller routes it */
    PUSH_CONTRACT_NOT_JSON,      /* unparseable, not one object, or
                                  * trailing data after the top-level value */
    PUSH_CONTRACT_BAD_VERSION,   /* "v" missing or not 1 */
    PUSH_CONTRACT_MISSING_FIELD, /* a required screen member is absent */
    PUSH_CONTRACT_BAD_FIELD,     /* present but wrong type / negative uint */
    PUSH_CONTRACT_BAD_ARRAY,     /* wrong length, not an array, or a
                                  * non-numeric element */
    PUSH_CONTRACT_EMBEDDED_NUL,  /* a NUL inside the frame bytes */
} push_contract_status_t;

/* Screen state, filled only for PUSH_CONTRACT_OK. Arrays carry the
 * server's values verbatim (negative = future/unknown/no data). */
typedef struct {
    int64_t epoch;              /* unix seconds (contract: i64) */
    uint32_t watts_now;
    uint32_t wh_today;
    uint32_t watts_peak_today;
    uint32_t wh_7day;
    float kwh_15m[PUSH_CONTRACT_BUCKETS];
    float days_kwh[PUSH_CONTRACT_HIST_DAYS];
    float weeks_kwh[PUSH_CONTRACT_HIST_WEEKS];
} push_screen_state_t;

/**
 * Parse + validate one frame (exactly `len` bytes — no NUL, no newline)
 * and fill `out` (undefined unless the status is PUSH_CONTRACT_OK).
 * The caller supplies the reusable JsonDocument, so allocation policy
 * (internal heap vs PSRAM) stays with the caller. Distinct documents may
 * be used concurrently; a single document must not be shared across
 * concurrent calls.
 */
push_contract_status_t push_contract_screen(const char *line, size_t len,
                                            push_screen_state_t *out,
                                            ArduinoJson::JsonDocument& doc);

/* Human-readable status for logs and tests. */
const char *push_contract_status_text(push_contract_status_t status);

#endif /* PUSH_CONTRACT_H */
