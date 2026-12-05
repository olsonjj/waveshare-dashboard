/*
 * test_push_framing.cpp — host unit tests for the push-stream newline
 * framing (src/push_framing.cpp): contract frames assemble, CRLF is
 * stripped, blank lines are inert, and a line over the bound is dropped
 * WHOLE — its truncated contents are never handed to the caller.
 * Pins the drop policy that OTA self-validation relies on: a dropped
 * frame is link liveness only, never a validated screen-state line.
 */
#include <unity.h>

#include "push_framing.h"

#include <string.h>

void setUp(void) {}
void tearDown(void) {}

static push_line_frame_t f;

static push_framing_event_t feed_str(const char *s)
{
    push_framing_event_t ev = PUSH_FRAMING_IDLE;
    while (*s) ev = push_framing_feed(&f, (uint8_t)*s++);
    return ev;
}

static void feed_payload(size_t n, char c)
{
    for (size_t i = 0; i < n; i++) push_framing_feed(&f, (uint8_t)c);
}

static push_framing_event_t end_line(void)
{
    return push_framing_feed(&f, (uint8_t)'\n');
}

static void test_empty_stream_never_emits_a_frame(void)
{
    push_framing_reset(&f);
    TEST_ASSERT_EQUAL(PUSH_FRAMING_IDLE, feed_str("{\"v\":1"));
    TEST_ASSERT_EQUAL(PUSH_FRAMING_IDLE, feed_str(",\"epoch\":17"));
    /* the newline is what completes the frame */
    TEST_ASSERT_EQUAL(PUSH_FRAMING_LINE, push_framing_feed(&f, (uint8_t)'\n'));
    TEST_ASSERT_EQUAL_STRING("{\"v\":1,\"epoch\":17", f.line);
    TEST_ASSERT_EQUAL_size_t(0, f.len);       /* ready for the next line */
    TEST_ASSERT_FALSE(f.overflow);
}

static void test_lines_reuse_the_frame_and_carry_the_payload_length(void)
{
    push_framing_reset(&f);
    TEST_ASSERT_EQUAL(PUSH_FRAMING_LINE, feed_str("one\n"));
    TEST_ASSERT_EQUAL_STRING("one", f.line);
    TEST_ASSERT_EQUAL_size_t(3, f.delivered);
    TEST_ASSERT_EQUAL(PUSH_FRAMING_LINE, feed_str("two\n"));
    TEST_ASSERT_EQUAL_STRING("two", f.line);
    TEST_ASSERT_EQUAL_size_t(3, f.delivered);
}

/* a socket NUL must reach the contract validator verbatim: framing
 * carries the frame and its exact byte length, hiding nothing */
static void test_embedded_nul_is_carried_verbatim(void)
{
    push_framing_reset(&f);
    feed_str("ab");
    TEST_ASSERT_EQUAL(PUSH_FRAMING_IDLE, push_framing_feed(&f, (uint8_t)'\0'));
    TEST_ASSERT_EQUAL(PUSH_FRAMING_LINE, feed_str("c\n"));
    TEST_ASSERT_EQUAL_size_t(4, f.delivered);   /* a,b,NUL,c — strlen would say 2 */
    TEST_ASSERT_EQUAL_UINT8('\0', (uint8_t)f.line[2]);
}

static void test_crlf_is_stripped(void)
{
    push_framing_reset(&f);
    TEST_ASSERT_EQUAL(PUSH_FRAMING_LINE, feed_str("hi\r\n"));
    TEST_ASSERT_EQUAL_STRING("hi", f.line);
}

static void test_blank_lines_are_inert(void)
{
    push_framing_reset(&f);
    TEST_ASSERT_EQUAL(PUSH_FRAMING_BLANK, feed_str("\n"));
    TEST_ASSERT_EQUAL(PUSH_FRAMING_BLANK, feed_str("\r\n"));   /* \r stripped, empty */
}

static void test_a_line_exactly_at_the_bound_is_accepted(void)
{
    push_framing_reset(&f);
    feed_payload(PUSH_FRAMING_MAX_LINE - 1, 'x');
    TEST_ASSERT_EQUAL(PUSH_FRAMING_LINE, end_line());
    TEST_ASSERT_EQUAL_size_t(PUSH_FRAMING_MAX_LINE - 1, strlen(f.line));
    TEST_ASSERT_EQUAL_size_t(0, f.len);
    TEST_ASSERT_FALSE(f.overflow);
}

static void test_one_byte_over_the_bound_is_dropped_whole(void)
{
    push_framing_reset(&f);
    feed_payload(PUSH_FRAMING_MAX_LINE, 'y');   /* first byte past the bound flips the drop */
    TEST_ASSERT_EQUAL(PUSH_FRAMING_OVERSIZED, end_line());
    TEST_ASSERT_EQUAL_size_t(0, f.len);         /* backpressure released */
    TEST_ASSERT_FALSE(f.overflow);
}

static void test_after_a_drop_the_next_line_is_clean(void)
{
    push_framing_reset(&f);
    feed_payload(PUSH_FRAMING_MAX_LINE, 'y');
    TEST_ASSERT_EQUAL(PUSH_FRAMING_OVERSIZED, end_line());
    TEST_ASSERT_EQUAL(PUSH_FRAMING_LINE, feed_str("ok\n"));
    TEST_ASSERT_EQUAL_STRING("ok", f.line);
}

static void test_oversized_tail_keeps_eating_without_events(void)
{
    push_framing_reset(&f);
    /* far past the bound: the whole tail is eaten in IDLE, no event
     * until the terminating newline releases exactly one OVERSIZED */
    feed_payload(PUSH_FRAMING_MAX_LINE + 500, 'z');
    TEST_ASSERT_EQUAL(PUSH_FRAMING_OVERSIZED, end_line());
    TEST_ASSERT_EQUAL_size_t(0, f.len);
}

static void test_reset_discards_a_partial_line(void)
{
    push_framing_reset(&f);
    feed_str("stale partial");
    push_framing_reset(&f);
    TEST_ASSERT_EQUAL(PUSH_FRAMING_LINE, feed_str("fresh\n"));
    TEST_ASSERT_EQUAL_STRING("fresh", f.line);
}

static void test_the_bound_matches_the_contract_posture(void)
{
    TEST_ASSERT_EQUAL(4096, PUSH_FRAMING_MAX_LINE);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_empty_stream_never_emits_a_frame);
    RUN_TEST(test_lines_reuse_the_frame_and_carry_the_payload_length);
    RUN_TEST(test_embedded_nul_is_carried_verbatim);
    RUN_TEST(test_crlf_is_stripped);
    RUN_TEST(test_blank_lines_are_inert);
    RUN_TEST(test_a_line_exactly_at_the_bound_is_accepted);
    RUN_TEST(test_one_byte_over_the_bound_is_dropped_whole);
    RUN_TEST(test_after_a_drop_the_next_line_is_clean);
    RUN_TEST(test_oversized_tail_keeps_eating_without_events);
    RUN_TEST(test_reset_discards_a_partial_line);
    RUN_TEST(test_the_bound_matches_the_contract_posture);
    return UNITY_END();
}
