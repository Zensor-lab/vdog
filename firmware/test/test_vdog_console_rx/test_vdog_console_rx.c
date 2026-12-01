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

/* ---- round 4/5: queued RX backlog across reconnect (sink-flush step) ----
 * These drive the PRODUCTION step/transition logic — vdog_console_rx_step(),
 * vdog_console_rx_mark_stale(), vdog_console_rx_need_flush(),
 * vdog_console_rx_flush_done(), vdog_console_rx_drain() and
 * vdog_console_rx_yield_after() — through a per-iteration driver that
 * mirrors the main.c service loop exactly over ONE persistent fake RX ring:
 * bytes exist in the ring only once "typed" (the test grows ring.len),
 * DISCARD iterations sink-drain the ring without ever touching the parser
 * or replaying, and a reconnect must finish the bounded flush BEFORE the
 * new session's PARSE iterations touch the ring. Caps mirror main.c:
 * VDOG_CONSOLE_DRAIN_MAX 32 per chunk, VDOG_CONSOLE_FLUSH_CAP 256 per flush
 * (driver default RX ring). The ESP-IDF SOF monitor does not drain the
 * driver RX ring across transitions, so pre-disconnect bytes (a stale CR
 * included) can still be queued when the host returns — the round-4/5 P2
 * was that parsing such bytes replayed a stale Enter and swallowed the new
 * session's first lone LF.
 */
typedef struct {
    uint8_t *data;
    size_t len; /* bytes present in the ring (grows as the host "types") */
    size_t cap; /* buffer capacity */
    size_t pos; /* read cursor: what the driver RX ring still holds */
} fake_ring_t;

/* The host "types" bytes: they join the ring from now on, never earlier. */
static void type_bytes(fake_ring_t *ring, const char *bytes)
{
    while (*bytes != '\0' && ring->len < ring->cap) {
        ring->data[ring->len++] = (uint8_t)*bytes++;
    }
}

typedef struct {
    unsigned replays;        /* parse-path vdog_boot_report_print() calls */
    unsigned attach_replays; /* once per attach edge */
    unsigned yields;         /* vTaskDelay(1) calls */
    unsigned idle_polls;     /* 500 ms idle sleeps (only with closed budget) */
    unsigned flush_chunks;   /* chunks consumed by reconnect flushes */
    size_t discarded;        /* bytes sink-drained while disconnected */
    size_t flushed;          /* bytes sink-drained by reconnect flushes */
} loop_stats_t;

static size_t sink_chunk(fake_ring_t *ring, size_t max_bytes)
{
    size_t got = 0u;
    while (got < max_bytes && ring->pos < ring->len) {
        ++ring->pos; /* sink: consumed, never parsed */
        ++got;
    }
    return got;
}

static void disc_iter(fake_ring_t *ring, vdog_console_rx_t *st,
                      loop_stats_t *stats, bool edge)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_CONSOLE_STEP_DISCARD,
                                  (int)vdog_console_rx_step(false),
                                  "step says DISCARD when disconnected");
    /* Round 8: ONLY the connected->!connected edge samples the driver's
     * queued count (the fake ring's unread bytes are that truth); later
     * !connected polls carry the exact remaining budget and must NOT
     * resample (bytes typed while still !connected are LIVE input). */
    if (edge) {
        vdog_console_rx_on_disconnect(st, ring->len - ring->pos);
    }
    if (vdog_console_rx_flush_pending(st)) {
        const size_t to_read = vdog_console_rx_flush_request(st);
        const size_t got = sink_chunk(ring, to_read);
        vdog_console_rx_flush_account(st, to_read, got);
        stats->discarded += got;
        if (vdog_console_rx_yield_after(got) == VDOG_CONSOLE_YIELD_TICK) {
            ++stats->yields;
            return; /* budget may remain: keep discarding, no idle sleep */
        }
    } else {
        vdog_console_rx_session_reset(st); /* proven-empty idle path */
    }
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(st));
    ++stats->idle_polls; /* closed budget: 500 ms idle poll */
}

static void attach_edge(fake_ring_t *ring, vdog_console_rx_t *st, loop_stats_t *stats)
{
    (void)ring;
    vdog_console_rx_session_reset(st); /* NO arming: fresh bytes survive */
    ++stats->attach_replays;
}

/* typing: bytes the host sends DURING a flush tick yield (NULL/0 for none).
 * They join the ring only after a chunk completed, so a properly closed
 * budget must leave them for the parser. */
static void conn_iter(fake_ring_t *ring, vdog_console_rx_t *st, loop_stats_t *stats,
                      const uint8_t *typing, size_t typing_len)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_CONSOLE_STEP_PARSE,
                                  (int)vdog_console_rx_step(true),
                                  "step says PARSE when connected");
    size_t typed = 0u;
    if (vdog_console_rx_flush_pending(st)) {
        while (vdog_console_rx_flush_pending(st)) {
            const size_t to_read = vdog_console_rx_flush_request(st);
            const size_t got = sink_chunk(ring, to_read);
            vdog_console_rx_flush_account(st, to_read, got);
            stats->flushed += got;
            ++stats->flush_chunks;
            if (got == 0u) {
                break; /* ring empty; account closed the budget */
            }
            ++stats->yields; /* one tick per bounded chunk */
            while (typed < typing_len && ring->len < ring->cap) {
                ring->data[ring->len++] = typing[typed++]; /* arrive during yield */
            }
        }
        vdog_console_rx_session_reset(st); /* session starts clean */
    }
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
    /* Reviewer scenario on ONE persistent ring: 32 ordinary bytes + a CR
     * queued -> one disconnected poll SAMPLES avail=33, discards 32
     * (budget exactly 1) -> reconnect between discard batches -> attach
     * replay once, leftover CR sink-flushed before any parse (zero extra
     * replay, pending_cr clean) -> a later independent LF still fires. */
    static uint8_t buf[34];
    size_t i;
    for (i = 0u; i < 32u; ++i) {
        buf[i] = 'o';
    }
    buf[32] = '\r';
    buf[33] = '\n';
    fake_ring_t ring = {buf, 33u, 34u, 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    disc_iter(&ring, &rx, &stats, true); /* edge arms; 32-byte chunk */
    TEST_ASSERT_EQUAL_UINT(32u, (unsigned)stats.discarded);
    TEST_ASSERT_EQUAL_UINT(1u, stats.yields);     /* tick, keep discarding */
    TEST_ASSERT_EQUAL_UINT(0u, stats.idle_polls); /* NOT the 500 ms sleep */
    TEST_ASSERT_TRUE(vdog_console_rx_flush_pending(&rx)); /* CR queued */

    attach_edge(&ring, &rx, &stats);
    TEST_ASSERT_TRUE(vdog_console_rx_flush_pending(&rx)); /* still owed */
    conn_iter(&ring, &rx, &stats, NULL, 0u); /* flush-before-parse */
    TEST_ASSERT_EQUAL_UINT(1u, stats.attach_replays); /* once, not more */
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)stats.flushed); /* the stale CR */
    TEST_ASSERT_EQUAL_UINT(0u, stats.replays); /* stale CR never replayed */
    TEST_ASSERT_FALSE(rx.pending_cr);
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(&rx));

    type_bytes(&ring, "\n"); /* new host presses Enter (independent LF) */
    conn_iter(&ring, &rx, &stats, NULL, 0u);
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays); /* fires cleanly */
}

void test_reconnect_split_crlf_still_one_replay(void)
{
    /* Stale CR flushed at disconnect; a CRLF typed across two polls after
     * reconnect still collapses to exactly ONE parse replay. */
    static uint8_t buf[3] = {'\r', '\r', '\n'};
    fake_ring_t ring = {buf, 1u, 3u, 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    disc_iter(&ring, &rx, &stats, true); /* edge sample 1: read exactly, closed */
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)stats.discarded);
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(&rx));
    attach_edge(&ring, &rx, &stats);

    ring.len = 2u; /* poll 1 of the new session: CR arrives */
    conn_iter(&ring, &rx, &stats, NULL, 0u);
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays);
    TEST_ASSERT_TRUE(rx.pending_cr);
    ring.len = 3u; /* poll 2: its CRLF tail must NOT double the replay */
    conn_iter(&ring, &rx, &stats, NULL, 0u);
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays);
    TEST_ASSERT_FALSE(rx.pending_cr);
}

void test_stale_discard_bounded_parser_free_yielding(void)
{
    /* 100 stale bytes queued at the disconnect edge: discarded in bounded
     * 32/32/32/4 chunks with a tick yield per chunk, idle poll only once a
     * zero-byte read proves the ring empty; parser never touched. */
    static uint8_t soup[102];
    size_t i;
    for (i = 0u; i < 100u; ++i) {
        soup[i] = (uint8_t)((i % 3u == 0u) ? '\r' : (i % 3u == 1u ? '\n' : 'x'));
    }
    soup[100] = '\r';
    soup[101] = '\n';
    fake_ring_t ring = {soup, 100u, 102u, 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    while (ring.pos < ring.len) {
        disc_iter(&ring, &rx, &stats, ring.pos == 0u); /* edge samples once */
    }
    disc_iter(&ring, &rx, &stats, false); /* no resample: carried 0 -> idle */
    TEST_ASSERT_EQUAL_UINT(100u, (unsigned)stats.discarded);
    TEST_ASSERT_EQUAL_UINT(4u, stats.yields);    /* one tick per chunk */
    TEST_ASSERT_EQUAL_UINT(1u, stats.idle_polls);/* only after empty proof */
    TEST_ASSERT_EQUAL_UINT(0u, stats.replays);   /* parser never touched */
    TEST_ASSERT_FALSE(rx.pending_cr);
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(&rx));

    attach_edge(&ring, &rx, &stats);
    conn_iter(&ring, &rx, &stats, NULL, 0u); /* nothing owed, nothing typed */
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)stats.flushed);

    ring.len = 102u; /* new host types Enter */
    conn_iter(&ring, &rx, &stats, NULL, 0u);
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays);
}

void test_flush_ceiling_terminates_streaming_flush(void)
{
    /* Livelock guard, now EXACT (round 6 P3): a 300-byte backlog at
     * reconnect. Total discarded = disconnected chunk (32) + reconnect
     * flush (7 x 32 = 224 while the budget lasted) = EXACTLY 256, never
     * more, even though chunks are 32B and the ring kept 44 live bytes. */
    static uint8_t stream[300];
    size_t i;
    for (i = 0u; i < sizeof(stream); ++i) {
        stream[i] = 'o';
    }
    fake_ring_t ring = {stream, sizeof(stream), sizeof(stream), 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    disc_iter(&ring, &rx, &stats, true); /* 32 discarded, budget 224 */
    attach_edge(&ring, &rx, &stats);
    conn_iter(&ring, &rx, &stats, NULL, 0u); /* flush to 0, then parse */

    TEST_ASSERT_EQUAL_UINT(224u, (unsigned)stats.flushed);
    TEST_ASSERT_EQUAL_UINT(256u, (unsigned)(stats.discarded + stats.flushed));
    TEST_ASSERT_EQUAL_UINT(7u, stats.flush_chunks); /* 7 x 32 = 224 */
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(&rx));
    TEST_ASSERT_FALSE(rx.pending_cr);
    TEST_ASSERT_EQUAL_UINT(0u, stats.replays); /* parsed bytes were not Enters */
    TEST_ASSERT_TRUE(ring.pos > 256u); /* the 44 live bytes were parsed, not sunk */
}

void test_zero_byte_discard_iteration_takes_idle_poll(void)
{
    /* Empty ring at the disconnect edge: the 0-byte read closes the budget
     * on the spot and only then is the 500 ms idle poll taken. */
    static uint8_t buf[1] = {'o'};
    fake_ring_t ring = {buf, 0u, 1u, 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    disc_iter(&ring, &rx, &stats, true);
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)stats.discarded);
    TEST_ASSERT_EQUAL_UINT(0u, stats.yields);
    TEST_ASSERT_EQUAL_UINT(1u, stats.idle_polls);
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(&rx));
}

/* ---- round 6: the exact budget preserves fresh LIVE input -------------- */

void test_proven_empty_attach_preserves_fresh_lf(void)
{
    /* Round 6 P2: disconnect with an EMPTY ring -> budget closes on the
     * spot -> idle sleep -> reconnect -> the host sends Enter BEFORE the
     * first connected poll. Attach must NOT arm the budget: the attach
     * replay fires once and the fresh LF still triggers a replay — zero
     * bytes discarded. */
    static uint8_t buf[8];
    fake_ring_t ring = {buf, 0u, 8u, 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    disc_iter(&ring, &rx, &stats, true); /* empty ring: budget closed */
    TEST_ASSERT_EQUAL_UINT(1u, stats.idle_polls);
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(&rx));

    type_bytes(&ring, "\n"); /* Enter arrives before the first poll */
    attach_edge(&ring, &rx, &stats);
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(&rx)); /* no arming! */
    conn_iter(&ring, &rx, &stats, NULL, 0u);
    TEST_ASSERT_EQUAL_UINT(1u, stats.attach_replays); /* the edge replay */
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays);        /* the fresh Enter */
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)(stats.discarded + stats.flushed));
}

void test_proven_empty_attach_preserves_fresh_crlf(void)
{
    /* Same guarantee for CRLF typed before the first connected poll. */
    static uint8_t buf[8];
    fake_ring_t ring = {buf, 0u, 8u, 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    disc_iter(&ring, &rx, &stats, true);
    type_bytes(&ring, "\r\n");
    attach_edge(&ring, &rx, &stats);
    conn_iter(&ring, &rx, &stats, NULL, 0u);
    TEST_ASSERT_EQUAL_UINT(1u, stats.attach_replays);
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays); /* CRLF collapses to one */
    TEST_ASSERT_FALSE(rx.pending_cr);
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)(stats.discarded + stats.flushed));
}

void test_fresh_input_during_outstanding_flush_not_discarded(void)
{
    /* Round 6 P2 + round 7 exactness: 32 ordinary bytes + stale CR
     * queued. One disconnected poll SAMPLES avail=33 and drains 32
     * (budget exactly 1). Reconnect: the flush chunk requests
     * min(32, 1) = exactly 1 byte — the stale CR — and the budget closes
     * to 0. The Enter the host sends during the chunk's tick yield is
     * therefore live input, not sunk: it replays. */
    static uint8_t buf[64];
    size_t i;
    for (i = 0u; i < 32u; ++i) {
        buf[i] = 'o';
    }
    buf[32] = '\r';
    fake_ring_t ring = {buf, 33u, 64u, 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    disc_iter(&ring, &rx, &stats, true); /* sample 33: 32 discarded, budget 1 */
    TEST_ASSERT_TRUE(vdog_console_rx_flush_pending(&rx));
    attach_edge(&ring, &rx, &stats);
    conn_iter(&ring, &rx, &stats, (const uint8_t *)"\n", 1u); /* arrives mid-yield */

    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)stats.flushed); /* ONLY the stale CR */
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(&rx)); /* closed exactly */
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays); /* fresh Enter survived the yield */
    TEST_ASSERT_FALSE(rx.pending_cr);
}

void test_partial_chunk_capped_by_remaining_budget(void)
{
    /* Round 6 P3: an interrupted flush leaves budget 10 with 12 bytes in
     * the ring. The flush chunk must request at MOST the remaining budget
     * (min(32, 10) = 10), so it can never overshoot; the live Enter behind
     * it is parsed, not sunk. */
    static uint8_t buf[16];
    size_t i;
    for (i = 0u; i < 10u; ++i) {
        buf[i] = 'o';
    }
    buf[10] = '\r';
    buf[11] = '\n';
    fake_ring_t ring = {buf, 12u, 16u, 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    rx.stale_budget = 10u; /* simulate a flush interrupted at budget 10 */

    conn_iter(&ring, &rx, &stats, NULL, 0u);
    TEST_ASSERT_EQUAL_UINT(10u, (unsigned)stats.flushed); /* exact remainder */
    TEST_ASSERT_EQUAL_UINT(1u, stats.flush_chunks);
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(&rx));
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays); /* live CRLF parsed */
    TEST_ASSERT_FALSE(rx.pending_cr);
}

/* ---- round 7: budget sampled from the driver's queued-byte count -------
 * usb_serial_jtag_get_read_bytes_available() is the driver's own view of
 * the RX ring (vRingbufferGetInfo), so the disconnected loop arms the
 * EXACT stale count instead of a fixed 256. A fresh Enter queued behind
 * the stale tail before the first short read can therefore never be sunk:
 * the connected flush requests min(32, remaining-stale) only. */
void test_reviewer_stale_tail_fresh_lf_flushes_exactly_one(void)
{
    /* EXACT round 7 reviewer repro: 32 ordinary bytes + 1 stale CR ->
     * one disconnected poll samples avail=33, discards 32 (budget
     * exactly 1) -> reconnect + fresh LF queued BEHIND the CR (arrives
     * during the attach replay, before the first connected poll) -> the
     * connected flush requests min(32,1) = exactly 1 byte, sinks only the
     * stale CR, closes the budget, and PARSE consumes the fresh LF. */
    static uint8_t buf[64];
    size_t i;
    for (i = 0u; i < 32u; ++i) {
        buf[i] = 'o';
    }
    buf[32] = '\r';
    fake_ring_t ring = {buf, 33u, 64u, 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    disc_iter(&ring, &rx, &stats, true);
    TEST_ASSERT_EQUAL_UINT(32u, (unsigned)stats.discarded);
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)rx.stale_budget); /* exact tail */

    attach_edge(&ring, &rx, &stats);
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)rx.stale_budget); /* untouched */
    type_bytes(&ring, "\n"); /* fresh Enter behind the stale CR */
    conn_iter(&ring, &rx, &stats, NULL, 0u);

    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)stats.flushed); /* ONLY the CR */
    TEST_ASSERT_EQUAL_UINT(1u, stats.flush_chunks);      /* one byte read */
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(&rx));
    TEST_ASSERT_EQUAL_UINT(1u, stats.attach_replays);
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays); /* fresh LF survived */
    TEST_ASSERT_FALSE(rx.pending_cr);
}

void test_reviewer_stale_tail_fresh_crlf_flushes_exactly_one(void)
{
    /* Same as the LF variant with a fresh CRLF typed behind the stale CR:
     * flush sinks exactly 1 byte, PARSE collapses the fresh CRLF to one
     * replay with clean pending_cr. */
    static uint8_t buf[64];
    size_t i;
    for (i = 0u; i < 32u; ++i) {
        buf[i] = 'o';
    }
    buf[32] = '\r';
    fake_ring_t ring = {buf, 33u, 64u, 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    disc_iter(&ring, &rx, &stats, true);
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)rx.stale_budget);
    attach_edge(&ring, &rx, &stats);
    type_bytes(&ring, "\r\n");
    conn_iter(&ring, &rx, &stats, NULL, 0u);

    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)stats.flushed);
    TEST_ASSERT_EQUAL_UINT(1u, stats.flush_chunks);
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays); /* fresh CRLF collapses to 1 */
    TEST_ASSERT_FALSE(rx.pending_cr);
}

void test_full_ring_256_stale_leaves_fresh_lf_intact(void)
{
    /* Full 256-byte stale ring + fresh LF behind it: one disconnected
     * poll samples avail=256, discards 32 (budget 224); reconnect appends
     * the Enter BEHIND the remaining 224 stale bytes; the flush sinks
     * EXACTLY those 224 in 7 x 32 chunks (tick yield each) and leaves
     * the fresh LF untouched for PARSE. */
    static uint8_t ring_buf[288];
    size_t i;
    for (i = 0u; i < 256u; ++i) {
        ring_buf[i] = (i == 255u) ? '\r' : 'o';
    }
    fake_ring_t ring = {ring_buf, 256u, sizeof(ring_buf), 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    disc_iter(&ring, &rx, &stats, true);
    TEST_ASSERT_EQUAL_UINT(32u, (unsigned)stats.discarded);
    TEST_ASSERT_EQUAL_UINT(224u, (unsigned)rx.stale_budget);

    attach_edge(&ring, &rx, &stats);
    type_bytes(&ring, "\n");
    conn_iter(&ring, &rx, &stats, NULL, 0u);

    TEST_ASSERT_EQUAL_UINT(224u, (unsigned)stats.flushed); /* exact 7 x 32 */
    TEST_ASSERT_EQUAL_UINT(7u, stats.flush_chunks);
    TEST_ASSERT_EQUAL_UINT(256u, (unsigned)(stats.discarded + stats.flushed));
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(&rx));
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays); /* fresh LF parsed, not sunk */
    TEST_ASSERT_FALSE(rx.pending_cr);
}

/* ---- round 8: no resampling while !connected (SOF flag lags the ISR) ---
 * The USB RX ISR appends a reconnecting host's bytes BEFORE the FreeRTOS
 * SOF tick hook flips usb_serial_jtag_is_connected(), so a later sample
 * would expand the budget with LIVE bytes. Sampling belongs to the
 * connected->!connected edge only. */
void test_rx_before_sof_flag_lf_survives_no_resample(void)
{
    /* 32 ordinary bytes + 1 stale CR -> the edge poll samples avail=33
     * and discards 32 (budget exactly 1), yields -> a fresh LF arrives
     * while is_connected() is STILL false -> the next !connected poll
     * must NOT resample (resampling would see avail=2 and sink the LF
     * too): it discards EXACTLY 1 byte (the stale CR) and closes the
     * budget -> when connected later flips true, the attach replay runs
     * AND PARSE reads the fresh LF for one Enter replay. */
    static uint8_t buf[64];
    size_t i;
    for (i = 0u; i < 32u; ++i) {
        buf[i] = 'o';
    }
    buf[32] = '\r';
    fake_ring_t ring = {buf, 33u, 64u, 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    disc_iter(&ring, &rx, &stats, true); /* edge: sample 33, sink 32 */
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)rx.stale_budget);

    type_bytes(&ring, "\n"); /* host already typing; SOF flag still false */
    disc_iter(&ring, &rx, &stats, false); /* no resample: sinks ONLY the CR */
    TEST_ASSERT_EQUAL_UINT(33u, (unsigned)stats.discarded); /* 32 + the CR */
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)stats.flushed); /* no flush ran */
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(&rx));
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)rx.stale_budget); /* closed exactly */
    disc_iter(&ring, &rx, &stats, false); /* budget closed: idle poll */
    TEST_ASSERT_EQUAL_UINT(1u, stats.idle_polls);

    attach_edge(&ring, &rx, &stats);
    conn_iter(&ring, &rx, &stats, NULL, 0u);
    TEST_ASSERT_EQUAL_UINT(1u, stats.attach_replays);
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays); /* fresh LF survived */
    TEST_ASSERT_FALSE(rx.pending_cr);
}

void test_rx_before_sof_flag_crlf_survives_no_resample(void)
{
    /* Same with a fresh CRLF typed while the SOF flag is still false:
     * resampling would arm budget 3 and sink all of it; the carry-forward
     * budget sinks exactly the 1 stale CR and the CRLF collapses to one
     * replay after attach. */
    static uint8_t buf[64];
    size_t i;
    for (i = 0u; i < 32u; ++i) {
        buf[i] = 'o';
    }
    buf[32] = '\r';
    fake_ring_t ring = {buf, 33u, 64u, 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    disc_iter(&ring, &rx, &stats, true); /* edge: sample 33, sink 32 */
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)rx.stale_budget);

    type_bytes(&ring, "\r\n"); /* SOF flag STILL false */
    disc_iter(&ring, &rx, &stats, false); /* exactly the stale CR */
    TEST_ASSERT_EQUAL_UINT(33u, (unsigned)stats.discarded); /* 32 + the CR */
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)stats.flushed); /* no flush ran */
    TEST_ASSERT_FALSE(vdog_console_rx_flush_pending(&rx));

    attach_edge(&ring, &rx, &stats);
    conn_iter(&ring, &rx, &stats, NULL, 0u);
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays); /* fresh CRLF collapses to 1 */
    TEST_ASSERT_FALSE(rx.pending_cr);
}

void test_edge_avail_zero_fresh_before_sof_preserved(void)
{
    /* Edge sample sees an empty ring (avail=0): the budget never opens,
     * so bytes the host queues before the SOF flag flips are all LIVE —
     * every later !connected poll discards zero bytes and PARSE replays
     * the fresh Enter after attach. Startup (was_connected false, budget
     * 0) is the same no-arming situation. */
    static uint8_t buf[8];
    fake_ring_t ring = {buf, 0u, 8u, 0u};
    loop_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    disc_iter(&ring, &rx, &stats, true); /* edge sample 0 */
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)rx.stale_budget);
    type_bytes(&ring, "\n");             /* arrives while still !connected */
    disc_iter(&ring, &rx, &stats, false); /* no resample, nothing sunk */
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)(stats.discarded + stats.flushed));

    attach_edge(&ring, &rx, &stats);
    conn_iter(&ring, &rx, &stats, NULL, 0u);
    TEST_ASSERT_EQUAL_UINT(1u, stats.attach_replays);
    TEST_ASSERT_EQUAL_UINT(1u, stats.replays); /* fresh LF parsed cleanly */
    TEST_ASSERT_FALSE(rx.pending_cr);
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
    RUN_TEST(test_stale_discard_bounded_parser_free_yielding);                \
    RUN_TEST(test_flush_ceiling_terminates_streaming_flush);                  \
    RUN_TEST(test_zero_byte_discard_iteration_takes_idle_poll);                \
    RUN_TEST(test_proven_empty_attach_preserves_fresh_lf);                     \
    RUN_TEST(test_proven_empty_attach_preserves_fresh_crlf);                   \
    RUN_TEST(test_fresh_input_during_outstanding_flush_not_discarded);         \
    RUN_TEST(test_partial_chunk_capped_by_remaining_budget);                  \
    RUN_TEST(test_reviewer_stale_tail_fresh_lf_flushes_exactly_one);          \
    RUN_TEST(test_reviewer_stale_tail_fresh_crlf_flushes_exactly_one);        \
    RUN_TEST(test_full_ring_256_stale_leaves_fresh_lf_intact);               \
    RUN_TEST(test_rx_before_sof_flag_lf_survives_no_resample);               \
    RUN_TEST(test_rx_before_sof_flag_crlf_survives_no_resample);             \
    RUN_TEST(test_edge_avail_zero_fresh_before_sof_preserved);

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
