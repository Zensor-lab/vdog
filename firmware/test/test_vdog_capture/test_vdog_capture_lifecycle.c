/*
 * Host (native environment) lifecycle + pin-map tests for the vdog
 * portable capture core (package 1.3, plan A4 items 7/8/10). Shared fake
 * driver from fake_capture.c; runner lives in test_vdog_capture.c.
 */
#include <string.h>

#include "unity.h"

#include "fake_capture.h"
#include "vdog_capture.h"
#include "vdog_sensor.h"
#include "vdog_straps.h"

/* ---- A4 item 7: init/start failures, clean rollback ------------------- */

void test_init_validation(void)
{
    vdog_capture_driver_t partial = g_driver;

    fake_reset();
    cfg_vga(30u);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_capture_init(NULL, &g_driver, &g_fake, &g_cfg, 2u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_capture_init(&g_cap, NULL, &g_fake, &g_cfg, 2u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_capture_init(&g_cap, &g_driver, &g_fake, NULL, 2u));
    partial.release = NULL;   /* every vtable entry must be present        */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_capture_init(&g_cap, &partial, &g_fake, &g_cfg, 2u));
    /* queue capacity bounds: default 2 (pool size); 1..8 configurable */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_capture_init(&g_cap, &g_driver, &g_fake, &g_cfg, 0u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_capture_init(&g_cap, &g_driver, &g_fake, &g_cfg, 9u));
    g_cfg.nominal_fps = 0u;   /* bad CONFIGURED profile rejected           */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_capture_init(&g_cap, &g_driver, &g_fake, &g_cfg, 2u));
    cfg_vga(30u);
    g_cfg.expected_kind = VDOG_SENSOR_KIND_OV2640; /* specific verdict kept */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_UNQUALIFIED,
        vdog_capture_init(&g_cap, &g_driver, &g_fake, &g_cfg, 2u));
    cfg_vga(30u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_capture_init(&g_cap, &g_driver, &g_fake, &g_cfg, 1u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_capture_init(&g_cap, &g_driver, &g_fake, &g_cfg, 8u));
    /* step before start: refused WITHOUT touching the driver */
    fake_reset();
    cfg_vga(30u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_capture_init(&g_cap, &g_driver, &g_fake, &g_cfg, 2u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_STATE, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_UINT(0u, g_fake.acquire_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_start(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap));
    assert_zero_leak();
}

void test_start_failure_retry_and_double_start(void)
{
    fake_reset();
    cfg_vga(30u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_capture_init(&g_cap, &g_driver, &g_fake, &g_cfg, 2u));
    g_fake.start_rc = -7;     /* attempts 1..3 fail: state stays NEW       */
    TEST_ASSERT_EQUAL_INT(-7, vdog_capture_start(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_STATE, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(-7, vdog_capture_start(&g_cap));
    TEST_ASSERT_EQUAL_INT(-7, vdog_capture_start(&g_cap));
    TEST_ASSERT_EQUAL_UINT(3u, g_fake.start_calls);
    TEST_ASSERT_EQUAL_UINT(0u, g_fake.acquire_calls);
    g_fake.start_rc = 0;      /* the retry succeeds; context still pristine */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_start(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_STATE, vdog_capture_start(&g_cap));
    assert_zero_leak();
}

/* ---- A4 item 8: shutdown drains, seals, idempotent -------------------- */

void test_shutdown_drains_and_seals(void)
{
    jpeg_opts_t o;
    vdog_capture_frame_t got;
    vdog_capture_metrics_t m;
    size_t len;
    unsigned acquire_calls_after_2;

    init_default(2u);
    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    fake_feed(g_buf, len, 1ull);
    fake_feed(g_buf, len, 2ull);
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    m = snap();
    TEST_ASSERT_EQUAL_UINT32(2u, m.buffers_live);
    acquire_calls_after_2 = g_fake.acquire_calls;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap));
    m = snap();
    TEST_ASSERT_EQUAL_UINT32(0u, m.buffers_live);   /* drained exactly once */
    TEST_ASSERT_EQUAL_UINT(1u, g_fake.stop_calls);
    /* sealed: step/pop rejected with the specific status, driver untouched */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_SHUTDOWN,
                          vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_UINT(acquire_calls_after_2, g_fake.acquire_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_SHUTDOWN,
                          vdog_capture_pop(&g_cap, &got));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap)); /* idemp */
    TEST_ASSERT_EQUAL_UINT(1u, g_fake.stop_calls);
    /* shutdown-before-start on a fresh context: no stop call, then sealed  */
    fake_reset();
    cfg_vga(30u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_capture_init(&g_cap, &g_driver, &g_fake, &g_cfg, 2u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap));
    TEST_ASSERT_EQUAL_UINT(0u, g_fake.stop_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_SHUTDOWN, vdog_capture_start(&g_cap));
    assert_zero_leak();
}

void test_consumer_holds_during_shutdown(void)
{
    jpeg_opts_t o;
    vdog_capture_frame_t got;
    size_t len;

    init_default(2u);
    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    fake_feed(g_buf, len, 1ull);
    fake_feed(g_buf, len, 2ull);
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got)); /* held */
    /* shutdown drains the QUEUED buffer; the consumer-held one is still
     * released exactly once afterwards by its owner */
    TEST_ASSERT_EQUAL_UINT8(1u, vdog_capture_consumer_held(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap));
    /* Reviewer (round 5): during the deferral window the pool is STILL
     * COMMITTED (the adapter's esp_camera_deinit has not run) — bytes_live
     * reads the live pool and buffers_live the outstanding checkout,
     * exactly as the target reports while driver_ready is still set. */
    ASSERT_U64((uint64_t)g_fake.pool_n * FAKE_SLOT_BYTES,
               snap().bytes_live);                  /* pool NOT freed yet   */
    TEST_ASSERT_EQUAL_UINT32(1u, snap().buffers_live);
    TEST_ASSERT_EQUAL_UINT8(1u, g_fake.live_now);   /* STILL CHECKED OUT    */
    TEST_ASSERT_EQUAL_UINT8(1u, g_fake.pool_held[0]);
    TEST_ASSERT_EQUAL_UINT8(1u, vdog_capture_consumer_held(&g_cap));
    /* promised shutdown status (P1): success covers the core's scope
     * while the consumer still owns a frame; the driver defers teardown */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap)); /* idemp */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got));
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_consumer_held(&g_cap));
    /* Completion (fake_all_returned) tore the session down and the core
     * re-refreshed after the hook: nothing live remains. Removing that
     * post-hook refresh fails THIS assertion (mutation-proven). */
    ASSERT_U64(0u, snap().bytes_live);
    TEST_ASSERT_EQUAL_UINT32(0u, snap().buffers_live);
    TEST_ASSERT_EQUAL_UINT(1u, g_fake.all_returned_events);
    assert_zero_leak();
}

void test_release_double_refused_pop_empty(void)
{
    jpeg_opts_t o;
    vdog_capture_frame_t got;
    size_t len;

    init_default(2u);
    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    fake_feed(g_buf, len, 1ull);
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_EMPTY,
                          vdog_capture_pop(&g_cap, &got));  /* second pop   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_capture_release(&g_cap, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,       /* double release     */
                          vdog_capture_release(&g_cap, &got));
    /* Reviewer P2 (round 8): an ORDINARY release empties the held list,
     * so the core fires all_returned — but NO shutdown was pending, so
     * the adapter would not deinit and neither may the fake: the pool
     * stays committed while the session runs. */
    ASSERT_U64((uint64_t)g_fake.pool_n * FAKE_SLOT_BYTES,
               snap().bytes_live);
    TEST_ASSERT_EQUAL_UINT32(0u, snap().buffers_live);
    TEST_ASSERT_EQUAL_UINT(0u, g_fake.all_returned_events); /* no teardown */
    assert_zero_leak();
}

/* ---- A4 item 10: pin-map claim gate (lead finding 2) ------------------ */

void test_pin_map_reviewed_passes(void)
{
    const char *why = NULL;

    /* the reviewed map: every GPIO PROVISIONAL with its EXACT camera role */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_capture_check_pin_map(&vdog_capture_reviewed_map, &why));
    /* and the reviewed map itself carries the pin-map.csv values */
    TEST_ASSERT_EQUAL_INT8(15, vdog_capture_reviewed_map.y2);
    TEST_ASSERT_EQUAL_INT8(17, vdog_capture_reviewed_map.y3);
    TEST_ASSERT_EQUAL_INT8(18, vdog_capture_reviewed_map.y4);
    TEST_ASSERT_EQUAL_INT8(16, vdog_capture_reviewed_map.y5);
    TEST_ASSERT_EQUAL_INT8(14, vdog_capture_reviewed_map.y6);
    TEST_ASSERT_EQUAL_INT8(12, vdog_capture_reviewed_map.y7);
    TEST_ASSERT_EQUAL_INT8(11, vdog_capture_reviewed_map.y8);
    TEST_ASSERT_EQUAL_INT8(48, vdog_capture_reviewed_map.y9);
    TEST_ASSERT_EQUAL_INT8(10, vdog_capture_reviewed_map.xclk);
    TEST_ASSERT_EQUAL_INT8(13, vdog_capture_reviewed_map.pclk);
    TEST_ASSERT_EQUAL_INT8(38, vdog_capture_reviewed_map.vsync);
    TEST_ASSERT_EQUAL_INT8(47, vdog_capture_reviewed_map.href);
    TEST_ASSERT_EQUAL_INT8(40, vdog_capture_reviewed_map.sccb_sda);
    TEST_ASSERT_EQUAL_INT8(39, vdog_capture_reviewed_map.sccb_scl);
    TEST_ASSERT_EQUAL_INT8(-1, vdog_capture_reviewed_map.pwdn);
    TEST_ASSERT_EQUAL_INT8(-1, vdog_capture_reviewed_map.reset);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_capture_check_pin_map(NULL, &why));
}

static void expect_map_reject_w(vdog_capture_pin_map_t map, const char *label,
                                const char *want)
{
    const char *why = NULL;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_CAPTURE_PINMAP,
        vdog_capture_check_pin_map(&map, &why), label);
    TEST_ASSERT_NOT_NULL_MESSAGE(why, label);    /* TE MAJOR-5: reason set  */
    if (want != NULL) {
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(why, want), label);
    }
}

static void expect_map_reject(vdog_capture_pin_map_t map, const char *label)
{
    expect_map_reject_w(map, label, NULL);
}

void test_pin_map_negative_battery(void)
{
    vdog_capture_pin_map_t map;

#define MUT(field, value)                                                    \
    do {                                                                      \
        map = vdog_capture_reviewed_map;                                      \
        map.field = (int8_t)(value);                                          \
        expect_map_reject(map, #field);                                       \
    } while (0)

    /* UNCLAIMED GPIO21 (claimant-blind PROVISIONAL must be rejected) */
    MUT(y2, 21);
    MUT(xclk, 21);
    /* SD SPI candidates 7/8/9: PROVISIONAL but WRONG role -> rejected */
    MUT(y3, 7);
    MUT(y4, 8);
    MUT(y5, 9);
    /* unassigned expansion pin: OK (no row) -> rejected */
    MUT(y6, 1);
    /* straps */
    MUT(y7, 0);
    MUT(y8, 3);
    MUT(sccb_scl, 45);
    MUT(sccb_sda, 46);
    /* native USB */
    MUT(vsync, 19);
    MUT(href, 20);
    /* absent / flash bus / psram bus */
    MUT(y9, 22);
    MUT(pclk, 26);
    MUT(pclk, 33);   /* reuse: separate assignment */
    /* microphone: DISABLED -> never enter the map */
    MUT(y2, 41);
    MUT(sccb_sda, 42);
    /* out of range */
    MUT(xclk, 49);
    /* duplicate camera GPIO across two functions */
    map = vdog_capture_reviewed_map;
    map.y3 = map.y2;
    expect_map_reject_w(map, "duplicate", "duplicate");
    /* pwdn/reset must be exactly -1 */
    map = vdog_capture_reviewed_map;
    map.pwdn = 5;
    expect_map_reject_w(map, "pwdn", "pwdn");
    map = vdog_capture_reviewed_map;
    map.reset = 1;
    expect_map_reject_w(map, "reset", "pwdn");
#undef MUT
}

void test_pin_map_role_mismatch(void)
{
    vdog_capture_pin_map_t map;

    /* PROVISIONAL camera pins with the WRONG camera role are rejected:
     * claimant-blind PROVISIONAL alone is NOT sufficient (finding 2).
     * Each case injects a PROVISIONAL-but-wrong-role GPIO (SD candidates
     * 7/8/9, unclaimed 21) into ONE slot so the walk must reach that
     * slot's ROLE gate and name it. */
    map = vdog_capture_reviewed_map;
    map.xclk = 7;          /* PROVISIONAL, wrong role, where CAM_XCLK needed*/
    expect_map_reject_w(map, "xclk-data", "XCLK");
    map = vdog_capture_reviewed_map;
    map.href = 8;          /* PROVISIONAL, wrong role, where CAM_SYNC needed*/
    expect_map_reject_w(map, "href-data", "HREF");
    map = vdog_capture_reviewed_map;
    map.pclk = 9;          /* PROVISIONAL, wrong role, where CAM_SYNC needed*/
    expect_map_reject_w(map, "pclk-xclk", "PCLK");
    map = vdog_capture_reviewed_map;
    map.sccb_scl = 21;     /* unclaimed PROVISIONAL where CAM_SCCB needed   */
    expect_map_reject_w(map, "scl-sync", "SCCB_SCL");
    map = vdog_capture_reviewed_map;
    map.y2 = 21;           /* unclaimed PROVISIONAL where CAM_DATA needed   */
    expect_map_reject_w(map, "y2-sccb", "Y2");
}

/* ---- reviewer round 1, finding 2: release identity + held bound ---------- */

void test_release_identity_and_held_overflow(void)
{
    jpeg_opts_t o;
    vdog_capture_frame_t got_a, got_b, forged;
    vdog_capture_frame_t heldf[VDOG_CAPTURE_QUEUE_CAP_MAX];
    size_t len;
    unsigned rc;
    uint8_t k;

    /* (a) a double release while ANOTHER buffer is live is refused: the
     * refused calls never reach the driver and never move buffers_live. */
    init_default(2u);
    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    fake_feed(g_buf, len, 1ull);
    fake_feed(g_buf, len, 2ull);
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got_a));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got_b));
    TEST_ASSERT_EQUAL_UINT32(2u, snap().buffers_live);
    rc = g_fake.release_calls;
    forged = got_b;                           /* same struct, forged content */
    forged.data = (const uint8_t *)g_buf;
    forged.len = 3u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_capture_release(&g_cap, &forged));
    TEST_ASSERT_EQUAL_UINT(rc, g_fake.release_calls);     /* driver untouched */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got_a));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,           /* double release   */
                          vdog_capture_release(&g_cap, &got_a));
    TEST_ASSERT_EQUAL_UINT(rc + 1u, g_fake.release_calls);
    TEST_ASSERT_EQUAL_UINT32(1u, snap().buffers_live);    /* only one moved   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got_b));
    assert_zero_leak();

    /* (b) consumer-outstanding bound: with the queue drained into 8 held
     * frames, the next pop is refused STATE with the frame still queued;
     * one release frees a slot and the pop succeeds. */
    fake_reset();
    fake_pool(9u);
    cfg_vga(30u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_capture_init(&g_cap, &g_driver, &g_fake, &g_cfg,
                          VDOG_CAPTURE_QUEUE_CAP_MAX));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_start(&g_cap));
    for (k = 0u; k < 9u; ++k) {
        fake_feed(g_buf, len, (uint64_t)k + 1ull);
    }
    for (k = 0u; k < VDOG_CAPTURE_QUEUE_CAP_MAX; ++k) {
        TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED,
                              vdog_capture_step(&g_cap));
    }
    for (k = 0u; k < VDOG_CAPTURE_QUEUE_CAP_MAX; ++k) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &heldf[k]));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_STATE,
                          vdog_capture_pop(&g_cap, &got_a));  /* held full   */
    TEST_ASSERT_EQUAL_UINT32(9u, snap().buffers_live);        /* frame kept  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &heldf[0]));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &heldf[0]));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_EMPTY,
                          vdog_capture_pop(&g_cap, &got_a));
    for (k = 1u; k < VDOG_CAPTURE_QUEUE_CAP_MAX; ++k) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &heldf[k]));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &heldf[0]));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap)); /*drains*/
    assert_zero_leak();
}

/* ---- reviewer round 2, P1: per-delivery identity + deferred teardown --- */

void test_delivery_aliasing_regression(void)
{
    jpeg_opts_t o;
    vdog_capture_frame_t old_copy, got_a, forged;
    size_t len;
    unsigned rc;

    /* The driver reuses ONE buffer: same token, same address, same
     * length across deliveries (preallocated pool + no_copy payloads).
     * token+data+len alone would alias; the core-assigned serial must
     * refuse the stale release WITHOUT touching the driver, and only
     * the live delivery may return the buffer. */
    init_default(4u);
    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    fake_feed(g_buf, len, 1ull);
    g_fake.inj[0].no_copy = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got_a));
    old_copy = got_a;                          /* consumer kept a copy     */
    TEST_ASSERT_TRUE_MESSAGE(old_copy.serial > 0ull,
                             "pop must assign a nonzero delivery id");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got_a));

    fake_feed(g_buf, len, 2ull);               /* SAME driver buffer again */
    g_fake.inj[1].no_copy = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got_a));
    ASSERT_U64(old_copy.serial + 1ull, got_a.serial); /* strictly next id  */
    TEST_ASSERT_EQUAL_PTR(old_copy.data, got_a.data); /* identical identity */
    TEST_ASSERT_EQUAL_PTR(old_copy.token, got_a.token);
    ASSERT_U64((uint64_t)old_copy.len, (uint64_t)got_a.len);

    rc = g_fake.release_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,       /* stale copy refused */
                          vdog_capture_release(&g_cap, &old_copy));
    TEST_ASSERT_EQUAL_UINT(rc, g_fake.release_calls); /* driver untouched   */
    forged = got_a;                                   /* serial tampered    */
    forged.serial = 999ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_capture_release(&g_cap, &forged));
    TEST_ASSERT_EQUAL_UINT(rc, g_fake.release_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got_a));
    TEST_ASSERT_EQUAL_UINT(rc + 1u, g_fake.release_calls);
    ASSERT_U64(got_a.serial, vdog_capture_delivery_serial(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap));
    assert_zero_leak();
}

void test_deferred_teardown_contract(void)
{
    jpeg_opts_t o;
    vdog_capture_frame_t held1, held2, late;
    size_t len;

    /* The core half of the adapter's deferred-deinit contract: shutdown
     * is VDOG_OK while frames are outstanding, the driver sees no stop
     * beyond the core's own, consumer-held buffers are NOT force-released
     * (the adapter must therefore hold esp_camera_deinit back), and the
     * late releases return them exactly once. */
    init_default(2u);
    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    fake_feed(g_buf, len, 1ull);
    fake_feed(g_buf, len, 2ull);
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &held1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &held2));
    TEST_ASSERT_EQUAL_UINT8(2u, vdog_capture_consumer_held(&g_cap));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap));
    TEST_ASSERT_EQUAL_UINT(1u, g_fake.stop_calls);
    TEST_ASSERT_EQUAL_UINT8(2u, vdog_capture_consumer_held(&g_cap));
    /* Reviewer (round 5): through the whole deferral window the driver
     * session — and therefore the committed pool — is STILL LIVE: stop
     * freed nothing, deinit runs only at completion. LIVE before the last
     * release, ZERO after it: the pair makes the core's post-hook
     * refresh_alloc load-bearing (mutation-proven, unlike round 3's
     * pre-drop fake which passed with the refresh removed). */
    ASSERT_U64((uint64_t)g_fake.pool_n * FAKE_SLOT_BYTES,
               snap().bytes_live);                  /* pool STILL allocated */
    TEST_ASSERT_EQUAL_UINT32(2u, snap().buffers_live); /* both checked out  */
    TEST_ASSERT_EQUAL_UINT8(1u, g_fake.pool_held[0]); /* consumer still owns */
    TEST_ASSERT_EQUAL_UINT8(1u, g_fake.pool_held[1]);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_SHUTDOWN, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_SHUTDOWN,
                          vdog_capture_pop(&g_cap, &late));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &held1));
    TEST_ASSERT_EQUAL_UINT8(1u, vdog_capture_consumer_held(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &held2));
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_consumer_held(&g_cap));
    /* Reviewer P1 (round 3): the driver's all_returned hook fired EXACTLY
     * once, when the last consumer frame returned — the deferred-
     * completion contract the target adapter's teardown depends on. */
    TEST_ASSERT_EQUAL_UINT(1u, g_fake.all_returned_events);
    /* Reviewer P2 (round 3): once the deferred completion freed the pool,
     * the counters report NOTHING live (re-refreshed after the hook). */
    ASSERT_U64(0u, snap().bytes_live);
    TEST_ASSERT_EQUAL_UINT32(0u, snap().buffers_live);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap)); /* idemp */
    assert_zero_leak();
}

void test_delivery_serial_across_restart(void)
{
    jpeg_opts_t o;
    vdog_capture_frame_t stale, got_a, got_b;
    size_t len;
    unsigned rc;

    /* Reviewer P1 (round 3): delivery serials persist across a CLEAN
     * shutdown/restart. The driver may hand back the very same descriptor
     * (same token, address and length) in the new session; a struct the
     * consumer retained from the PREVIOUS session must never be able to
     * return the current session's buffer. */
    init_default(2u);
    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    fake_feed(g_buf, len, 1ull);
    g_fake.inj[0].no_copy = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got_a));
    stale = got_a;                             /* retained across sessions  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got_a));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap));

    init_default(2u);                          /* clean restart of the same */
    fake_feed(g_buf, len, 2ull);               /* capture + driver reuse    */
    g_fake.inj[0].no_copy = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&g_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&g_cap, &got_b));
    TEST_ASSERT_EQUAL_PTR(stale.token, got_b.token);   /* reused descriptor */
    TEST_ASSERT_EQUAL_PTR(stale.data, got_b.data);
    ASSERT_U64((uint64_t)stale.len, (uint64_t)got_b.len);
    TEST_ASSERT_TRUE_MESSAGE(got_b.serial > stale.serial,
                             "serial restarted at/below the previous session");

    rc = g_fake.release_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,   /* stale struct stays dead */
                          vdog_capture_release(&g_cap, &stale));
    TEST_ASSERT_EQUAL_UINT(rc, g_fake.release_calls); /* driver untouched    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got_b));
    TEST_ASSERT_EQUAL_UINT(rc + 1u, g_fake.release_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap));
    assert_zero_leak();
}

void test_owner_ticket_matrix(void)
{
    static vdog_capture_owner_t o = VDOG_CAPTURE_OWNER_FREE;
    static char h1, h2;

    /* Reviewer P1 (round 3): the adapter's singleton ticket must stay
     * CLAIMED through the deferred-teardown window, so neither a re-init
     * of the owning handle nor a fresh handle can steal the frame source
     * while consumer frames are outstanding. Both init paths modelled. */
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_owner_holds(&o, &h1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_owner_claim(&o, &h1));
    TEST_ASSERT_EQUAL_UINT8(1u, vdog_capture_owner_holds(&o, &h1));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAMERA_OWNED,      /* path 1: re-init of  */
                          vdog_capture_owner_claim(&o, &h1));   /* owner     */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAMERA_OWNED,      /* path 2: fresh       */
                          vdog_capture_owner_claim(&o, &h2));   /* handle    */
    vdog_capture_owner_release(&o, &h2);              /* only owner releases */
    TEST_ASSERT_EQUAL_UINT8(1u, vdog_capture_owner_holds(&o, &h1));
    vdog_capture_owner_release(&o, &h1);              /* teardown completed  */
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_owner_holds(&o, &h1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_owner_claim(&o, &h2));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_capture_owner_claim(NULL, &h1));
    vdog_capture_owner_release(&o, &h2);
}

void test_identity_gate(void)
{
    vdog_sensor_id_t id;
    vdog_sensor_config_t cfg;

    /* Reviewer P2: delivery requires MEASURED + qualified + matching. */
    cfg.profile = VDOG_SENSOR_PROFILE_VGA;
    cfg.expected_kind = VDOG_SENSOR_KIND_OV5640;
    cfg.nominal_fps = 30u;

    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_capture_identity_gate(NULL, &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_capture_identity_gate(&id, NULL));

    /* never probed => reject, no frames may flow */
    vdog_sensor_id_from_probe(VDOG_SENSOR_PID_OV5640, &id);
    id.probed = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_REJECT,
                          vdog_capture_identity_gate(&id, &cfg));

    /* probed flag forged onto a CONFIGURED tag => SOURCE */
    vdog_sensor_id_from_config(VDOG_SENSOR_KIND_OV5640, &id);
    id.probed = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_SOURCE,
                          vdog_capture_identity_gate(&id, &cfg));

    /* stubbed OV2640 (the adapter repro): specific verdict, never OK */
    vdog_sensor_id_from_probe(VDOG_SENSOR_PID_OV2640, &id);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_UNQUALIFIED,
                          vdog_capture_identity_gate(&id, &cfg));

    /* unknown probed ID */
    vdog_sensor_id_from_probe(0x1234u, &id);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_UNKNOWN,
                          vdog_capture_identity_gate(&id, &cfg));

    /* qualified OV3660 contradicting the configured OV5640 => MISMATCH */
    cfg.expected_kind = VDOG_SENSOR_KIND_OV3660;
    vdog_sensor_id_from_probe(VDOG_SENSOR_PID_OV5640, &id);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_MISMATCH,
                          vdog_capture_identity_gate(&id, &cfg));

    /* measured + qualified + matching => delivery allowed */
    cfg.expected_kind = VDOG_SENSOR_KIND_OV5640;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_identity_gate(&id, &cfg));
}
