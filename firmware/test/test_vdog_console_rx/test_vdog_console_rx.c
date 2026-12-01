/*
 * Host (native environment) tests for the console Enter-delimiter state
 * machine (src/vdog_console_rx.h) — PR #14 round-2 P1/P2. Run with:
 * pio test -d firmware -e native (HOST evidence only).
 *
 * The target consumes RAW ring bytes (the driver RX path, no line-endings
 * translation) and must replay the cached boot summary exactly once per
 * physical Enter. These cases drive the SAME static-inline lines app_main()'s
 * service loop runs and pin what per-byte tests cannot: CR, LF and CRLF each
 * mean one Enter; a CRLF split across two drains still means ONE; the drain
 * cap bounds consumed bytes per poll without double-counting or losing a
 * CRLF half that straddles the cap.
 */
#include <stddef.h>
#include <string.h>

#include "unity.h"

#include "../../src/vdog_console_rx.h"

static vdog_console_rx_t rx;

void setUp(void)
{
    memset(&rx, 0, sizeof(rx));
}

void tearDown(void)
{
}

/* Feed one drain batch; return Enter events it produced. */
static size_t feed(const char *bytes)
{
    size_t events = 0u;
    const size_t len = strlen(bytes);
    const size_t consumed =
        vdog_console_rx_drain(&rx, (const uint8_t *)bytes, len, len, &events);
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)len, (unsigned)consumed,
                                   "full batch consumed");
    return events;
}

void test_zeroed_state_is_ready(void)
{
    TEST_ASSERT_FALSE(rx.pending_cr);
    TEST_ASSERT_EQUAL_UINT(0u, rx.pending_cr ? 1u : 0u);
}

void test_lone_cr_is_exactly_one_enter(void)
{
    TEST_ASSERT_EQUAL_UINT(1u, feed("\r"));
}

void test_lone_lf_is_exactly_one_enter(void)
{
    TEST_ASSERT_EQUAL_UINT(1u, feed("\n"));
}

void test_crlf_in_one_batch_is_exactly_one_enter(void)
{
    /* miniterm's default Enter: CR then LF together in one drain. */
    TEST_ASSERT_EQUAL_UINT(1u, feed("\r\n"));
}

void test_split_crlf_across_drains_is_exactly_one_enter(void)
{
    /* The reviewer-critical case: CR arrives as the last byte of one poll
     * and the LF opens the next — the LF must NOT trigger a second replay. */
    TEST_ASSERT_EQUAL_UINT(1u, feed("\r"));
    TEST_ASSERT_TRUE(rx.pending_cr);
    TEST_ASSERT_EQUAL_UINT(0u, feed("\n"));
    TEST_ASSERT_FALSE(rx.pending_cr);
}

void test_two_enters_crlf_are_two_events(void)
{
    TEST_ASSERT_EQUAL_UINT(2u, feed("\r\n\r\n"));
}

void test_two_lone_cr_are_two_enters(void)
{
    /* A CR terminal's double Enter stays two events even though the first
     * CR sets the pending flag. */
    TEST_ASSERT_EQUAL_UINT(2u, feed("\r\r"));
}

void test_cr_then_lf_then_lf_is_two_enters(void)
{
    /* CRLF (one Enter), then an independent LF Enter. */
    TEST_ASSERT_EQUAL_UINT(1u, feed("\r\n"));
    TEST_ASSERT_EQUAL_UINT(1u, feed("\n"));
}

void test_plain_text_produces_no_events(void)
{
    TEST_ASSERT_EQUAL_UINT(0u, feed("abc def 012"));
    TEST_ASSERT_EQUAL_UINT(1u, feed("\r"));
    /* the LF completing that CR adds no second Enter: */
    TEST_ASSERT_EQUAL_UINT(0u, feed("\n"));
}

void test_non_lf_byte_after_cr_closes_the_hold_back(void)
{
    /* CR = Enter; a following 'x' is noise and must clear pending state so
     * a later lone LF counts as its own Enter. */
    TEST_ASSERT_EQUAL_UINT(1u, feed("\r"));
    TEST_ASSERT_EQUAL_UINT(0u, feed("x"));
    TEST_ASSERT_FALSE(rx.pending_cr);
    TEST_ASSERT_EQUAL_UINT(1u, feed("\n"));
}

void test_drain_cap_bounds_consumed_bytes_and_resumes(void)
{
    /* 16 CRLF Enters (32 bytes); cap 32 bytes => all consumed, exactly one
     * event per pair (the completing LF adds nothing); repeatable. */
    uint8_t storm[32];
    size_t i;
    for (i = 0u; i < sizeof(storm); ++i) {
        storm[i] = (i % 2u == 0u) ? (uint8_t)'\r' : (uint8_t)'\n';
    }

    size_t events = 99u;
    size_t consumed = vdog_console_rx_drain(&rx, storm, sizeof(storm), 32u,
                                            &events);
    TEST_ASSERT_EQUAL_UINT(32u, (unsigned)consumed);
    TEST_ASSERT_EQUAL_UINT(16u, (unsigned)events);

    events = 99u;
    consumed = vdog_console_rx_drain(&rx, storm, sizeof(storm), 32u, &events);
    TEST_ASSERT_EQUAL_UINT(32u, (unsigned)consumed);
    TEST_ASSERT_EQUAL_UINT(16u, (unsigned)events);
}

void test_drain_cap_splitting_crlf_neither_doubles_nor_loses(void)
{
    /* "\r\n\r" with cap 3: consumes all three bytes — the CRLF pair is ONE
     * Enter, and the trailing CR is already counted as the start of the
     * next; the next drain's "\n" completes that CRLF and adds NO second
     * Enter. Two physical Enters, two events, nothing lost or doubled at
     * the cap boundary. */
    const uint8_t part1[] = {'\r', '\n', '\r'};
    const uint8_t part2[] = {'\n', 'a'};
    size_t events = 99u;

    size_t consumed = vdog_console_rx_drain(&rx, part1, 3u, 3u, &events);
    TEST_ASSERT_EQUAL_UINT(3u, (unsigned)consumed);
    TEST_ASSERT_EQUAL_UINT(2u, (unsigned)events);
    TEST_ASSERT_TRUE(rx.pending_cr);

    consumed = vdog_console_rx_drain(&rx, part2, 2u, 3u, &events);
    TEST_ASSERT_EQUAL_UINT(2u, (unsigned)consumed);
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)events);
    TEST_ASSERT_FALSE(rx.pending_cr);
}

void test_empty_batch_consumes_nothing(void)
{
    size_t events = 99u;
    const size_t consumed = vdog_console_rx_drain(&rx, NULL, 0u, 32u, &events);
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)consumed);
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)events);
}

void test_null_delims_is_accepted(void)
{
    /* The service loop always asks for the count, but the seam must not
     * require it. */
    const size_t consumed =
        vdog_console_rx_drain(&rx, (const uint8_t *)"\r\n", 2u, 32u, NULL);
    TEST_ASSERT_EQUAL_UINT(2u, (unsigned)consumed);
}

/* ---- round 3: unconditional yield decision + disconnect reset ---------- */

void test_zero_byte_iteration_needs_no_extra_yield(void)
{
    /* The next timed read blocks on the ring — that IS the yield. */
    TEST_ASSERT_EQUAL_INT(VDOG_CONSOLE_YIELD_NONE,
                          (int)vdog_console_rx_yield_after(0u));
}

void test_any_consumed_bytes_force_a_tick_yield(void)
{
    /* Every 1..32-byte batch, including every SHORT batch below the cap,
     * must yield: the P2 was that only a full 32-byte batch did. */
    size_t got;
    for (got = 1u; got <= 32u; ++got) {
        TEST_ASSERT_EQUAL_INT_MESSAGE(
            VDOG_CONSOLE_YIELD_TICK, (int)vdog_console_rx_yield_after(got),
            "consumed batch must yield one tick");
    }
}

void test_consecutive_short_batches_always_yield(void)
{
    /* The starvation shape the reviewer named: an always-ready ring keeps
     * handing out short (3-byte) batches. Every single iteration must yield
     * — never two fed iterations without a yield between them. */
    unsigned yields = 0u;
    unsigned iterations;
    for (iterations = 0u; iterations < 1000u; ++iterations) {
        const size_t got = 3u; /* a short batch, below the 32-byte cap */
        if (vdog_console_rx_yield_after(got) == VDOG_CONSOLE_YIELD_TICK) {
            ++yields;
        }
    }
    TEST_ASSERT_EQUAL_UINT(1000u, yields);
}

void test_disconnect_resets_pending_cr_next_lf_enters(void)
{
    /* lone CR (Enter #1) -> disconnect observed -> reconnect -> a lone LF
     * in the NEW session is Enter #2, not the swallowed tail of a CRLF
     * that ended days ago. */
    TEST_ASSERT_EQUAL_UINT(1u, feed("\r"));
    TEST_ASSERT_TRUE(rx.pending_cr);

    /* the service loop calls this on every !connected observation */
    vdog_console_rx_session_reset(&rx);
    TEST_ASSERT_FALSE(rx.pending_cr);

    TEST_ASSERT_EQUAL_UINT(1u, feed("\n")); /* replays in the new session */
}

void test_session_reset_keeps_within_session_crlf_safe(void)
{
    /* Within one connected session (no reset call) the split CRLF is still
     * exactly one Enter; the reset is only the disconnect boundary. */
    TEST_ASSERT_EQUAL_UINT(1u, feed("\r"));
    TEST_ASSERT_EQUAL_UINT(0u, feed("\n"));
    TEST_ASSERT_FALSE(rx.pending_cr);
    /* and after that clean pair, a fresh Enter still fires: */
    TEST_ASSERT_EQUAL_UINT(1u, feed("\r\n"));
}

#define ALL_CONSOLE_RX_TESTS()                                                \
    RUN_TEST(test_zeroed_state_is_ready);                                     \
    RUN_TEST(test_lone_cr_is_exactly_one_enter);                              \
    RUN_TEST(test_lone_lf_is_exactly_one_enter);                              \
    RUN_TEST(test_crlf_in_one_batch_is_exactly_one_enter);                    \
    RUN_TEST(test_split_crlf_across_drains_is_exactly_one_enter);             \
    RUN_TEST(test_two_enters_crlf_are_two_events);                            \
    RUN_TEST(test_two_lone_cr_are_two_enters);                                \
    RUN_TEST(test_cr_then_lf_then_lf_is_two_enters);                          \
    RUN_TEST(test_plain_text_produces_no_events);                             \
    RUN_TEST(test_non_lf_byte_after_cr_closes_the_hold_back);                 \
    RUN_TEST(test_drain_cap_bounds_consumed_bytes_and_resumes);               \
    RUN_TEST(test_drain_cap_splitting_crlf_neither_doubles_nor_loses);        \
    RUN_TEST(test_empty_batch_consumes_nothing);                              \
    RUN_TEST(test_null_delims_is_accepted);                                   \
    RUN_TEST(test_zero_byte_iteration_needs_no_extra_yield);                  \
    RUN_TEST(test_any_consumed_bytes_force_a_tick_yield);                     \
    RUN_TEST(test_consecutive_short_batches_always_yield);                    \
    RUN_TEST(test_disconnect_resets_pending_cr_next_lf_enters);               \
    RUN_TEST(test_session_reset_keeps_within_session_crlf_safe);

#ifdef CONFIG_IDF_TARGET_ESP32S3
/* Embedded build-only contract: this runner exists so the embedded
 * pio test build compiles AND links ([SKIPPED] qualification only — it
 * never executes; same lead-ratified pattern as test_vdog_ota_confirm). */
void app_main(void)
{
    UNITY_BEGIN();
    ALL_CONSOLE_RX_TESTS()
    UNITY_END();
}
#else
int main(void)
{
    UNITY_BEGIN();
    ALL_CONSOLE_RX_TESTS()
    return UNITY_END();
}
#endif
