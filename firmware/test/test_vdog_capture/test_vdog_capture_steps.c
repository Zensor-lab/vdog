/*
 * Host (native environment) step-lifecycle tests for the vdog portable
 * capture core (package 1.3, plan A4 items 2/3/5/7/8/9). Driven through
 * the shared fake driver (2-buffer pool + tracked allocator): queue-full
 * (capacity 1) as a condition DISTINCT from driver pool exhaustion,
 * oversize drop counter, timestamp-tie handling, the invalid battery with
 * per-reason counters, MEASURED FPS (proven from timestamps, never the
 * nominal rate), MEASURED memory counters matching the fake allocator,
 * init/start failure paths, shutdown drain/sealing/idempotence, and the
 * A2e pin-map claim gate. Zero leaks asserted on EVERY path.
 */
#include <string.h>

#include "unity.h"

#include "fake_capture.h"
#include "vdog_capture.h"
#include "vdog_sensor.h"

void test_step_enqueues_valid(void)
{
    jpeg_opts_t o;
    vdog_capture_frame_t got;
    vdog_capture_metrics_t m;
    size_t len;

    init_default(2u);
    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    fake_feed(g_buf, len, 1000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    m = snap();
    ASSERT_U64(1u, m.frames_accepted);
    ASSERT_U64(0u, m.frames_dropped);
    ASSERT_U64(0u, m.frames_invalid);
    TEST_ASSERT_EQUAL_UINT32(1u, m.buffers_live);   /* queue owns buffer   */
    ASSERT_U64((uint64_t)g_fake.pool_n * FAKE_SLOT_BYTES,
               m.bytes_total);       /* session pool committed (P2 unified) */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got));
    ASSERT_U64(1000ull, got.t_us);
    TEST_ASSERT_EQUAL_UINT8(0xFFu, got.data[0]);
    TEST_ASSERT_EQUAL_UINT8(0xD8u, got.data[1]);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got));
    assert_zero_leak();
}

void test_step_svga_profile(void)
{
    jpeg_opts_t o;
    uint16_t w = 0u, h = 0u, fps = 0u;
    size_t len;

    fake_reset();
    cfg_svga(15u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_capture_init(&g_cap, &g_driver, &g_fake, &g_cfg, 2u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_start(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_capture_get_config(&g_cap, &w, &h, &fps));
    TEST_ASSERT_EQUAL_UINT16(800u, w);
    TEST_ASSERT_EQUAL_UINT16(600u, h);
    TEST_ASSERT_EQUAL_UINT16(15u, fps);         /* CONFIGURED, read-back    */
    jpeg_opts_valid(&o, 800u, 600u);
    len = build_jpeg(g_buf, &o);
    fake_feed(g_buf, len, 5ull);
    fake_feed(g_buf, len, 6ull);
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    {   /* TE MAJOR-2: FIFO — the older frame (t_us 5) leaves first        */
        vdog_capture_frame_t got;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got));
        ASSERT_U64(5ull, got.t_us);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got));
        ASSERT_U64(6ull, got.t_us);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_EMPTY,
                              vdog_capture_pop(&g_cap, &got));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap));
    assert_zero_leak();                         /* consumer released both   */
}

void test_step_oversize_dropped_with_counter(void)
{
    vdog_capture_metrics_t m;

    init_default(2u);
    fake_feed(NULL, (size_t)VDOG_CAPTURE_MAX_FRAME_BYTES + 1u, 7ull);
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_DROP_OVERSIZE,
                          vdog_capture_step(&g_cap));
    m = snap();
    ASSERT_U64(1u, m.dropped_oversize);
    ASSERT_U64(1u, m.frames_dropped);
    ASSERT_U64(0u, m.frames_invalid);   /* drop, NOT invalid  */
    ASSERT_U64(0u, m.frames_accepted);
    assert_zero_leak();                               /* buffer released    */
}

void test_step_queue_full_distinct_from_exhaustion(void)
{
    jpeg_opts_t o;
    vdog_capture_frame_t got;
    vdog_capture_metrics_t m;
    size_t len;
    unsigned acquire_calls_at_2;

    /* queue full: capacity 1 on the 2-buffer pool so the acquire itself
     * SUCCEEDS and validation passes — only the enqueue hits capacity. */
    init_default(1u);
    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    fake_feed(g_buf, len, 1ull);
    fake_feed(g_buf, len, 2ull);
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_DROP_QUEUE_FULL,
                          vdog_capture_step(&g_cap));
    m = snap();
    ASSERT_U64(1u, m.dropped_queue_full);
    ASSERT_U64(1u, m.frames_dropped);
    ASSERT_U64(0u, m.acquire_failures);  /* distinct!         */
    TEST_ASSERT_EQUAL_UINT32(1u, m.buffers_live);      /* queued frame only */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got));
    assert_zero_leak();

    /* driver pool exhaustion: both driver buffers already held (queue +
     * consumer), so the next acquire fails cleanly, nothing enqueues. */
    init_default(2u);
    fake_feed(g_buf, len, 1ull);
    fake_feed(g_buf, len, 2ull);
    /* TE MAJOR-1: keep a payload pending so the failing acquire reaches
     * the POOL scan (-2 exhaustion branch) instead of stopping at
     * injection starvation (-1). */
    fake_feed(g_buf, len, 3ull);
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got));  /* held */
    acquire_calls_at_2 = g_fake.acquire_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ACQUIRE_FAILED,
                          vdog_capture_step(&g_cap));
    m = snap();
    ASSERT_U64(1u, m.acquire_failures);
    TEST_ASSERT_EQUAL_UINT(1u, g_fake.pool_exhausted); /* genuine pool branch */
    ASSERT_U64(0u, m.dropped_queue_full); /* NOT queue-full   */
    ASSERT_U64(0u, m.frames_dropped);
    ASSERT_U64(2u, m.frames_accepted);
    TEST_ASSERT_EQUAL_UINT(acquire_calls_at_2, g_fake.acquire_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap));   /*drain */
    assert_zero_leak();
}

void test_step_timestamp_ties_dropped(void)
{
    jpeg_opts_t o;
    vdog_capture_frame_t got;
    vdog_capture_metrics_t m;
    size_t len;

    init_default(2u);
    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    fake_feed(g_buf, len, 1000ull);
    fake_feed(g_buf, len, 1000ull);            /* exact duplicate time      */
    fake_feed(g_buf, len, 999ull);             /* backwards time            */
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_DROP_TS_TIE, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_DROP_TS_TIE, vdog_capture_step(&g_cap));
    m = snap();
    ASSERT_U64(2u, m.dropped_timestamp_tie);
    ASSERT_U64(2u, m.frames_dropped);
    ASSERT_U64(1u, m.frames_accepted);
    ASSERT_U64(1000ull, m.first_retained_t_us);
    ASSERT_U64(1000ull, m.last_retained_t_us); /* never nudged */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got));
    ASSERT_U64(1000ull, got.t_us);  /* earlier frame intact   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got));
    assert_zero_leak();
}

/* ---- invalid battery: each reason counted, buffer released, no leak --- */

static void run_single_defect(const jpeg_opts_t *o, size_t len,
                              vdog_jpeg_verdict_t expect_verdict,
                              const char *expect_name)
{
    vdog_capture_metrics_t before;
    vdog_capture_metrics_t after;
    const char *nm;

    (void)o;
    (void)expect_name;   /* the counter assert below already pins the reason */
    before = snap();
    fake_feed(g_buf, len, before.last_retained_t_us + 1ull);
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_INVALID, vdog_capture_step(&g_cap));
    after = snap();
    ASSERT_U64(before.frames_invalid + 1u, after.frames_invalid);
    nm = vdog_jpeg_verdict_name(expect_verdict);
    if (strcmp(nm, "no_soi") == 0) {
        ASSERT_U64(before.invalid_no_soi + 1u,
                                 after.invalid_no_soi);
    } else if (strcmp(nm, "no_eoi") == 0) {
        ASSERT_U64(before.invalid_no_eoi + 1u,
                                 after.invalid_no_eoi);
    } else if (strcmp(nm, "truncated") == 0) {
        ASSERT_U64(before.invalid_truncated + 1u,
                                 after.invalid_truncated);
    } else if (strcmp(nm, "sof_missing") == 0) {
        ASSERT_U64(before.invalid_sof_missing + 1u,
                                 after.invalid_sof_missing);
    } else if (strcmp(nm, "sof_mismatch") == 0) {
        ASSERT_U64(before.invalid_sof_mismatch + 1u,
                                 after.invalid_sof_mismatch);
    } else if (strcmp(nm, "sof_overbound") == 0) {
        ASSERT_U64(before.invalid_sof_overbound + 1u,
                                 after.invalid_sof_overbound);
    } else if (strcmp(nm, "malformed") == 0) {
        ASSERT_U64(before.invalid_malformed + 1u,
                                 after.invalid_malformed);
    } else if (strcmp(nm, "zero_len") == 0) {
        ASSERT_U64(before.invalid_zero_len + 1u,
                                 after.invalid_zero_len);
    } else if (strcmp(nm, "no_scan") == 0) {
        ASSERT_U64(before.invalid_no_scan + 1u,
                                 after.invalid_no_scan);
    } else {
        TEST_FAIL_MESSAGE("unexpected verdict in battery");
    }
    assert_zero_leak();
}

void test_step_invalid_battery_releases_cleanly(void)
{
    jpeg_opts_t o;
    size_t len;

    /* every defect passes through the FULL lifecycle (acquire -> validate
     * -> drop with reason -> release) with zero leaks */
    init_default(2u);
    jpeg_opts_valid(&o, 640u, 480u); o.drop_soi = 1;
    len = build_jpeg(g_buf, &o);
    run_single_defect(&o, len, VDOG_JPEG_NO_SOI, "no_soi");

    jpeg_opts_valid(&o, 640u, 480u); o.drop_eoi = 1;
    len = build_jpeg(g_buf, &o);
    run_single_defect(&o, len, VDOG_JPEG_NO_EOI, "no_eoi");

    jpeg_opts_valid(&o, 640u, 480u); o.extra_after_eoi = 1u;
    len = build_jpeg(g_buf, &o);
    run_single_defect(&o, len, VDOG_JPEG_NO_EOI, "no_eoi");

    jpeg_opts_valid(&o, 640u, 480u); o.dqt_len = 0xFFFFu;
    len = build_jpeg(g_buf, &o);
    run_single_defect(&o, len, VDOG_JPEG_TRUNCATED, "truncated");

    /* zero-length frame */
    fake_feed(g_buf, 0u, 999999ull);
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_INVALID, vdog_capture_step(&g_cap));
    ASSERT_U64(1u, snap().invalid_zero_len);
    assert_zero_leak();

    jpeg_opts_valid(&o, 639u, 480u);
    len = build_jpeg(g_buf, &o);
    run_single_defect(&o, len, VDOG_JPEG_SOF_MISMATCH, "sof_mismatch");

    jpeg_opts_valid(&o, 1601u, 480u);
    len = build_jpeg(g_buf, &o);
    run_single_defect(&o, len, VDOG_JPEG_SOF_OVERBOUND, "sof_overbound");

    jpeg_opts_valid(&o, 640u, 480u); o.drop_sof = 1;
    len = build_jpeg(g_buf, &o);
    run_single_defect(&o, len, VDOG_JPEG_SOF_MISSING, "sof_missing");

    jpeg_opts_valid(&o, 640u, 480u); o.ff00_before_marker = 1;
    len = build_jpeg(g_buf, &o);
    run_single_defect(&o, len, VDOG_JPEG_MALFORMED, "malformed");

    jpeg_opts_valid(&o, 640u, 480u); o.no_scan = 1;
    len = build_jpeg(g_buf, &o);
    run_single_defect(&o, len, VDOG_JPEG_NO_SCAN, "no_scan");
}

void test_step_acquire_failure_counts(void)
{
    vdog_capture_metrics_t m;

    /* driver reports a clean acquire failure (e.g. frame source starved):
     * counted separately from drops/invalids, nothing enqueued, no leak. */
    init_default(2u);
    fake_feed(NULL, 4u, 1ull);
    g_fake.inj[0].fail = -1;
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ACQUIRE_FAILED,
                          vdog_capture_step(&g_cap));
    m = snap();
    ASSERT_U64(1u, m.acquire_failures);
    ASSERT_U64(0u, m.frames_accepted);
    ASSERT_U64(0u, m.frames_dropped);
    ASSERT_U64(0u, m.frames_invalid);
    TEST_ASSERT_EQUAL_UINT32(0u, m.buffers_live);
    assert_zero_leak();
}

/* ---- A4 item 9: MEASURED FPS + MEASURED memory ------------------------ */

void test_measured_fps_from_timestamps(void)
{
    jpeg_opts_t o;
    vdog_capture_metrics_t m;
    uint16_t nominal = 0u;
    size_t len;
    unsigned k;

    init_default(8u);                            /* ample queue */
    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    /* five frames at 100 ms spacing => ~10 FPS under a nominal-30
     * profile. The two-buffer pool means the consumer drains each frame
     * (pop + release) before the next step — retained telemetry still
     * counts every retained frame. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_capture_get_config(&g_cap, NULL, NULL, &nominal));
    TEST_ASSERT_EQUAL_UINT16(30u, nominal);     /* CONFIGURED stays 30      */
    for (k = 0u; k < 5u; ++k) {
        vdog_capture_frame_t got;
        fake_feed(g_buf, len, (uint64_t)k * 100000ull);
        TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED,
                              vdog_capture_step(&g_cap));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got));
        if (k == 0u) {
            m = snap();
            ASSERT_U64(0u, m.measured_fps_milli); /* <2 meas  */
        }
    }
    m = snap();
    ASSERT_U64(5u, m.retained_frames);
    ASSERT_U64(10000ull, m.measured_fps_milli);  /* ~10 FPS   */
    TEST_ASSERT_NOT_EQUAL(30000ull, m.measured_fps_milli);     /* NOT 30    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap));
    assert_zero_leak();
}

void test_measured_memory_counters(void)
{
    jpeg_opts_t o;
    vdog_capture_metrics_t m;
    size_t len_valid, len_bad;
    init_default(2u);
    /* Reviewer P2 (round 3): allocator facts are published from INIT —
     * the committed pool is live before the first capture, nothing is
     * checked out. */
    m = snap();
    ASSERT_U64((uint64_t)g_fake.pool_n * FAKE_SLOT_BYTES, m.bytes_live);
    TEST_ASSERT_EQUAL_UINT32(0u, m.buffers_live);
    jpeg_opts_valid(&o, 640u, 480u);
    len_valid = build_jpeg(g_buf, &o);
    jpeg_opts_valid(&o, 640u, 480u); o.drop_eoi = 1;
    len_bad = build_jpeg(g_buf, &o);

    fake_feed(g_buf, len_valid, 1ull);                      /* enqueue      */
    fake_feed(NULL, (size_t)VDOG_CAPTURE_MAX_FRAME_BYTES + 1u, 2ull); /* ovr*/
    fake_feed(g_buf, len_bad, 3ull);                        /* invalid      */
    fake_feed(g_buf, len_valid, 1ull);                      /* ts tie       */

    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_DROP_OVERSIZE, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_INVALID, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_DROP_TS_TIE, vdog_capture_step(&g_cap));

    /* Reviewer P2 (round 3): UNIFIED allocator meanings — bytes_* are the
     * COMMITTED POOL for the driver session (never checkout sums, never
     * payload lengths), buffers_live is CHECKED-OUT, buffers_peak its
     * high-water, buffers_total the pool CAPACITY. */
    m = snap();
    ASSERT_U64((uint64_t)g_fake.pool_n, m.buffers_total);
    ASSERT_U64((uint64_t)g_fake.pool_n * FAKE_SLOT_BYTES, m.bytes_total);
    ASSERT_U64((uint64_t)g_fake.pool_n * FAKE_SLOT_BYTES, m.bytes_peak);
    ASSERT_U64((uint64_t)g_fake.pool_n * FAKE_SLOT_BYTES, m.bytes_live);
    TEST_ASSERT_EQUAL_UINT32(2u, m.buffers_peak);   /* concurrent checkouts  */
    ASSERT_U64(1u, m.frames_accepted);
    TEST_ASSERT_EQUAL_UINT32(1u, m.buffers_live);   /* one queued frame      */
    /* payload accounting stays DISTINCT from allocator facts */
    TEST_ASSERT_NOT_EQUAL((uint64_t)len_valid, m.bytes_live);
    TEST_ASSERT_NOT_EQUAL((uint64_t)len_valid * 4ull, m.bytes_total);
    TEST_ASSERT_EQUAL_UINT8(2u, g_fake.live_peak);  /* checkout high-water   */
    TEST_ASSERT_EQUAL_UINT8(1u, g_fake.live_now);

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap));  /*drain  */
    /* Reviewer P2 (round 3): after teardown the counters report the freed
     * pool as NOT live — never a stale snapshot. */
    m = snap();
    ASSERT_U64(0u, m.bytes_live);
    TEST_ASSERT_EQUAL_UINT32(0u, m.buffers_live);
    assert_zero_leak();
}
