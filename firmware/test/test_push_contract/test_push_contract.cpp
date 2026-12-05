/*
 * test_push_contract.cpp — host unit tests for the pushed-contract
 * schema validation (src/push_contract.cpp). Pins what counts as a
 * valid v1 SCREEN-STATE frame — the currency of the OTA pending-verify
 * selfcheck (spec-ota story 23):
 *   - a frame with every required member present and typed is OK and
 *     fully extracted;
 *   - {"v":1} (or any missing/mistyped field) is NOT valid — fields
 *     are never defaulted into validity;
 *   - trailing data after the top-level value is rejected (ArduinoJson
 *     alone is lenient for object roots — hence the wrapped parse);
 *   - an embedded NUL is rejected (a C-string parse would hide frame
 *     bytes from the parser);
 *   - ota frames route as OTA_LINE, unchanged.
 */
#include <unity.h>

#include "push_contract.h"

#include <string>

void setUp(void) {}
void tearDown(void) {}

static std::string kwh_array(void)
{
    std::string s;
    for (int i = 0; i < PUSH_CONTRACT_BUCKETS; i++) {
        s += (i % 3 == 0) ? "0.25" : "-1.0";
        if (i + 1 < PUSH_CONTRACT_BUCKETS) s += ",";
    }
    return s;
}

static std::string days_array(void)
{
    std::string s;
    for (int i = 0; i < PUSH_CONTRACT_HIST_DAYS; i++) {
        s += "18.4";
        if (i + 1 < PUSH_CONTRACT_HIST_DAYS) s += ",";
    }
    return s;
}

static std::string weeks_array(void)
{
    std::string s;
    for (int i = 0; i < PUSH_CONTRACT_HIST_WEEKS; i++) {
        s += "112.5";
        if (i + 1 < PUSH_CONTRACT_HIST_WEEKS) s += ",";
    }
    return s;
}

static std::string screen_line(void)
{
    return "{\"v\":1,\"epoch\":1763562000,\"watts_now\":3840,"
           "\"wh_today\":21651,\"watts_peak_today\":5120,\"wh_7day\":987650,"
           "\"kwh_15m\":[" + kwh_array() +
           "],\"history_days_kwh\":[" + days_array() +
           "],\"history_weeks_kwh\":[" + weeks_array() + "]}";
}

static push_contract_status_t check(const std::string &line,
                                    push_screen_state_t *out)
{
    memset(out, 0, sizeof(*out));
    ArduinoJson::JsonDocument doc;
    return push_contract_screen(line.data(), line.size(), out, doc);
}

static void replace_first(std::string &line, const std::string &from,
                          const std::string &to)
{
    size_t pos = line.find(from);
    TEST_ASSERT_NOT_EQUAL(std::string::npos, pos);
    line.replace(pos, from.size(), to);
}

/* Erase the whole member ",\"<key>\":<value>", tracking [ { depth so
 * array values are erased to their closing bracket. */
static void erase_member(std::string &line, const char *key)
{
    const std::string pat = std::string(",\"") + key + "\":";
    size_t pos = line.find(pat);
    TEST_ASSERT_NOT_EQUAL(std::string::npos, pos);
    size_t i = pos + pat.size();
    int depth = 0;
    for (;;) {
        char c = line[i];
        if (c == '[' || c == '{') depth++;
        else if (c == ']' || c == '}') {
            if (depth == 0) break;              // last member: value done
            depth--;
        } else if (c == ',' && depth == 0) break;
        i++;
    }
    line.erase(pos, i - pos);
}

static void test_full_screen_line_is_valid_and_extracted(void)
{
    push_screen_state_t st;
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_OK, check(screen_line(), &st));
    TEST_ASSERT_EQUAL_INT64(1763562000, st.epoch);
    TEST_ASSERT_EQUAL_UINT32(3840, st.watts_now);
    TEST_ASSERT_EQUAL_UINT32(21651, st.wh_today);
    TEST_ASSERT_EQUAL_UINT32(5120, st.watts_peak_today);
    TEST_ASSERT_EQUAL_UINT32(987650, st.wh_7day);
    TEST_ASSERT_EQUAL_FLOAT(0.25, st.kwh_15m[0]);   /* i % 3 == 0 */
    TEST_ASSERT_EQUAL_FLOAT(-1.0, st.kwh_15m[1]);
    TEST_ASSERT_EQUAL_FLOAT(0.25, st.kwh_15m[3]);
    TEST_ASSERT_EQUAL_FLOAT(18.4, st.days_kwh[29]);
    TEST_ASSERT_EQUAL_FLOAT(112.5, st.weeks_kwh[25]);
}

static void test_extraction_is_per_call(void)
{
    push_screen_state_t first, second;
    memset(&first, 0, sizeof(first));
    memset(&second, 0, sizeof(second));

    std::string second_line = screen_line();
    replace_first(second_line, "\"watts_now\":3840", "\"watts_now\":1234");

    TEST_ASSERT_EQUAL(PUSH_CONTRACT_OK, check(screen_line(), &first));
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_OK, check(second_line, &second));

    /* the second call must fill ITS caller's buffer, not the first's */
    TEST_ASSERT_EQUAL_UINT32(3840, first.watts_now);
    TEST_ASSERT_EQUAL_UINT32(1234, second.watts_now);
    TEST_ASSERT_EQUAL_FLOAT(0.25, second.kwh_15m[0]);
    TEST_ASSERT_EQUAL_FLOAT(18.4, second.days_kwh[29]);
    TEST_ASSERT_EQUAL_FLOAT(112.5, second.weeks_kwh[25]);
}

static void test_whitespace_around_the_frame_is_fine(void)
{
    push_screen_state_t st;
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_OK, check("  " + screen_line() + "  ", &st));
}

/* schema-gap regression: fields are never defaulted into validity */
static void test_v1_only_line_is_not_valid_screen_state(void)
{
    push_screen_state_t st;
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_MISSING_FIELD, check("{\"v\":1}", &st));
}

static void test_missing_or_wrong_version_is_rejected(void)
{
    push_screen_state_t st;
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_BAD_VERSION, check("{}", &st));

    std::string v2 = screen_line();
    replace_first(v2, "\"v\":1", "\"v\":2");
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_BAD_VERSION, check(v2, &st));
}

static void test_missing_required_field_is_rejected(void)
{
    push_screen_state_t st;
    std::string no_epoch = screen_line();
    erase_member(no_epoch, "epoch");
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_MISSING_FIELD, check(no_epoch, &st));

    std::string no_hist = screen_line();
    erase_member(no_hist, "history_days_kwh");
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_MISSING_FIELD, check(no_hist, &st));
}

static void test_wrongly_typed_fields_are_rejected(void)
{
    push_screen_state_t st;
    std::string str_watts = screen_line();
    replace_first(str_watts, "\"watts_now\":3840", "\"watts_now\":\"3840\"");
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_BAD_FIELD, check(str_watts, &st));

    std::string neg_epoch = screen_line();
    replace_first(neg_epoch, "\"epoch\":1763562000", "\"epoch\":-5");
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_BAD_FIELD, check(neg_epoch, &st));
}

static void test_arrays_are_exactly_the_contract_shape(void)
{
    push_screen_state_t st;

    std::string short_arr = screen_line();          // 95 entries
    replace_first(short_arr, "-1.0,", "");
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_BAD_ARRAY, check(short_arr, &st));

    std::string null_arr = screen_line();           // null element
    replace_first(null_arr, "-1.0,", "null,");
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_BAD_ARRAY, check(null_arr, &st));

    std::string str_arr = screen_line();            // string element
    replace_first(str_arr, "-1.0,", "\"x\",");
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_BAD_ARRAY, check(str_arr, &st));
}

/* framing strictness */
static void test_embedded_nul_is_rejected(void)
{
    push_screen_state_t st;
    std::string line = screen_line();
    size_t cut = line.find("\"watts_now\"");
    line[cut] = '\0';                       // NUL inside the frame bytes
    ArduinoJson::JsonDocument doc;
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_EMBEDDED_NUL,
                      push_contract_screen(line.data(), line.size(), &st, doc));
}

static void test_trailing_data_is_rejected(void)
{
    push_screen_state_t st;
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_NOT_JSON, check(screen_line() + "garbage", &st));
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_NOT_JSON, check(screen_line() + " {\"v\":1}", &st));
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_NOT_JSON, check(screen_line() + "5", &st));
    /* an array-wrapper parser stops at the first ']' and ignores the
     * rest — the exact full-consumption regression */
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_NOT_JSON, check(screen_line() + "]", &st));
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_NOT_JSON, check(screen_line() + "]garbage", &st));
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_NOT_JSON, check(screen_line() + "{}", &st));
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_NOT_JSON, check("{", &st));
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_NOT_JSON, check("[1,2]", &st));   // not an object
}

static void test_direct_frame_over_the_bound_is_rejected(void)
{
    push_screen_state_t st;
    std::string line = screen_line();
    line.append(PUSH_FRAMING_MAX_LINE - line.size(), ' ');
    ArduinoJson::JsonDocument doc;
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_NOT_JSON,
                      push_contract_screen(line.data(), line.size(), &st, doc));
}

static void test_empty_frame_is_rejected(void)
{
    push_screen_state_t st;
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_EMPTY, check("", &st));
}

static void test_ota_frame_routes_as_ota_line(void)
{
    push_screen_state_t st;
    ArduinoJson::JsonDocument doc;
    const std::string line = "{\"v\":1,\"ota\":{\"op\":\"ping\"}}";
    TEST_ASSERT_EQUAL(PUSH_CONTRACT_OTA_LINE,
                      push_contract_screen(line.data(), line.size(), &st, doc));
}

static void test_status_text_is_total(void)
{
    for (int s = 0; s <= (int)PUSH_CONTRACT_EMBEDDED_NUL; s++)
        TEST_ASSERT_NOT_NULL(push_contract_status_text((push_contract_status_t)s));
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_full_screen_line_is_valid_and_extracted);
    RUN_TEST(test_extraction_is_per_call);
    RUN_TEST(test_whitespace_around_the_frame_is_fine);
    RUN_TEST(test_v1_only_line_is_not_valid_screen_state);
    RUN_TEST(test_missing_or_wrong_version_is_rejected);
    RUN_TEST(test_missing_required_field_is_rejected);
    RUN_TEST(test_wrongly_typed_fields_are_rejected);
    RUN_TEST(test_arrays_are_exactly_the_contract_shape);
    RUN_TEST(test_embedded_nul_is_rejected);
    RUN_TEST(test_trailing_data_is_rejected);
    RUN_TEST(test_direct_frame_over_the_bound_is_rejected);
    RUN_TEST(test_empty_frame_is_rejected);
    RUN_TEST(test_ota_frame_routes_as_ota_line);
    RUN_TEST(test_status_text_is_total);
    return UNITY_END();
}
