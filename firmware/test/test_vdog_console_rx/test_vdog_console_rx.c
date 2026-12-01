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

/* ---- round 4: queued RX while disconnected (sink-drain step) ------------
 * These drive the PRODUCTION loop-step decisions — vdog_console_rx_step(),
 * vdog_console_rx_session_reset(), vdog_console_rx_drain() and
 * vdog_console_rx_yield_after() — through a per-iteration driver that
 * mirrors the main.c service loop exactly: DISCARD iterations sink-drain
 * the ring without ever touching the parser or replaying; PARSE iterations
 * feed the parser and replay once per burst containing an Enter. The cap
 * mirrors main.c's VDOG_CONSOLE_DRAIN_MAX (32). The ESP-IDF SOF monitor
 * does not drain the driver RX ring on disconnect, so a stale CR can be
 * queued there at the moment of disconnect — the P2 was that feeding such
 * bytes re-armed pending_cr and swallowed the next session's first lone LF.
 */
typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos; /* read cursor: what the driver RX ring still holds */
} fake_ring_t;

typedef struct {
    unsigned replays;   /* vdog_boot_report_print() calls */
    unsigned yields;    /* vTaskDelay(1) calls */
    size_t discarded;   /* bytes sink-drained while disconnected */
    unsigned discains;  /* DISCARD iterations run */
} loop_stats_t;

static void disc_iter(fake_ring_t *ring, vdog_console_rx_t *st, loop_stats_t *stats)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_CONSOLE_STEP_DISCARD,
                                  (int)vdog_console_rx_step(false),
                                  "step says DISCARD when disconnected");
    vdog_console_rx_session_reset(st);
    size_t got = 0u;
    while (got < 32u && ring->pos < ring->len) {
        ++ring->pos; /* sink: consumed, never parsed */
        ++got;
    }
    stats->discarded += got;
    ++stats->discains;
    if (vdog_console_rx_yield_after(got) == VDOG_CONSOLE_YIELD_TICK) {
        ++stats->yields;
    }
}

static void conn_iter(fake_ring_t *ring, vdog_console_rx_t *st, loop_stats_t *stats)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_CONSOLE_STEP_PARSE,
                                  (int)vdog_console_rx_step(true),
                                  "step says PARSE when connected");
    uint8_t batch[32];
    const size_t avail = ring->len - ring->pos;
    const size_t got = (avail < 32u) ? avail : 32u;
    for (size_t i = 0u; i < got; ++i) {
        batch[i] = ring->data[ring->pos + i];
    }
    ring->pos += got;
    size_t enters = 0u;
    (void)vdog_console_rx_drain(st, batch, got, 32u, &enters);
    if (enters > 0u) {
        ++stats->replays;
    }
    if (vdog_console_rx_yield_after(got) == VDOG_CONSOLE_YIELD_TICK) {
        ++stats->yields;
    }
}

void test_stale_cr_queued_at_disconnect_new_session_lf_fires(void)
{
    /* Reviewer case 1: a lone CR sits queued in the RX ring at disconnect.
     * The DISCARD iteration must sink it WITHOUT arming pending_cr, so the
     * new session's first lone LF is an Enter that fires a replay. */
    fake_ring_t ring = {(const uint8_t *)"\r", 1u, 0u};
    loop_stats_t stats = {0u, 0u, 0u, 0u};

    disc_iter(&ring, &rx, &stats);
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)stats.discarded);
    TEST_ASSERT_FALSE(rx.pending_cr);        /* never fed to the parser */
    TEST_ASSERT_EQUAL_UINT(0u, stats.replays); /* stale Enter never replays */

    /* reconnect: the new session's lone LF is a fresh Enter */
    fake_ring_t lf = {(const uint8_t *)"\n", 1u, 0u};
    conn_iter(&lf, &rx, &stats);
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays);
}

void test_reconnect_split_crlf_still_one_replay(void)
{
    /* Reviewer case 2: after disconnect discards a stale CR and the host
     * reconnects, a CRLF split across two polls still collapses to exactly
     * ONE replay (session reset did not break the hold-back within the new
     * connected session). */
    fake_ring_t stale = {(const uint8_t *)"\r", 1u, 0u};
    loop_stats_t stats = {0u, 0u, 0u, 0u};
    disc_iter(&stale, &rx, &stats);

    fake_ring_t poll1 = {(const uint8_t *)"\r", 1u, 0u};
    conn_iter(&poll1, &rx, &stats);  /* CR closes an Enter, arms pending   */
    fake_ring_t poll2 = {(const uint8_t *)"\n", 1u, 0u};
    conn_iter(&poll2, &rx, &stats);  /* its CRLF tail: no second replay    */
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays);
}

void test_stale_discard_bounded_parser_free_yielding(void)
{
    /* Reviewer case 3: 100 stale bytes (CRLF soup) queued at disconnect.
     * Discard must be bounded at the cap per iteration (32,32,32,4), yield
     * on every consuming iteration, never parse (no replays, clean state),
     * and the next session's Enter still fires. */
    static uint8_t soup[100];
    size_t i;
    for (i = 0u; i < sizeof(soup); ++i) {
        soup[i] = (uint8_t)((i % 3u == 0u) ? '\r' : (i % 3u == 1u ? '\n' : 'x'));
    }
    fake_ring_t ring = {soup, sizeof(soup), 0u};
    loop_stats_t stats = {0u, 0u, 0u, 0u};

    while (ring.pos < ring.len) {
        disc_iter(&ring, &rx, &stats);
    }
    TEST_ASSERT_EQUAL_UINT(100u, (unsigned)stats.discarded);
    TEST_ASSERT_EQUAL_UINT(4u, stats.discains); /* 32+32+32+4, capped */
    TEST_ASSERT_EQUAL_UINT(4u, stats.yields);   /* every consuming iter */
    TEST_ASSERT_EQUAL_UINT(0u, stats.replays);  /* parser never touched */
    TEST_ASSERT_FALSE(rx.pending_cr);

    fake_ring_t enter = {(const uint8_t *)"\r\n", 2u, 0u};
    conn_iter(&enter, &rx, &stats); /* untouched parser: Enter fires now */
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays);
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
    RUN_TEST(test_session_reset_keeps_within_session_crlf_safe);              \
    RUN_TEST(test_stale_cr_queued_at_disconnect_new_session_lf_fires);        \
    RUN_TEST(test_reconnect_split_crlf_still_one_replay);                     \
    RUN_TEST(test_stale_discard_bounded_parser_free_yielding);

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
