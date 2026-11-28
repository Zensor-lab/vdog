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
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&g_cap));
    TEST_ASSERT_EQUAL_UINT32(1u, snap().buffers_live);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&g_cap, &got));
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

static void expect_map_reject(vdog_capture_pin_map_t map, const char *label)
{
    const char *why = NULL;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_CAPTURE_PINMAP,
        vdog_capture_check_pin_map(&map, &why), label);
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
    expect_map_reject(map, "duplicate");
    /* pwdn/reset must be exactly -1 */
    map = vdog_capture_reviewed_map;
    map.pwdn = 5;
    expect_map_reject(map, "pwdn");
    map = vdog_capture_reviewed_map;
    map.reset = 1;
    expect_map_reject(map, "reset");
#undef MUT
}

void test_pin_map_role_mismatch(void)
{
    vdog_capture_pin_map_t map;

    /* PROVISIONAL camera pins with the WRONG camera role are rejected:
     * claimant-blind PROVISIONAL alone is NOT sufficient (finding 2). */
    map = vdog_capture_reviewed_map;
    map.xclk = 15;         /* CAM_DATA pin where CAM_XCLK expected         */
    expect_map_reject(map, "xclk-data");
    map = vdog_capture_reviewed_map;
    map.href = 48;         /* CAM_DATA pin where CAM_SYNC expected         */
    expect_map_reject(map, "href-data");
    map = vdog_capture_reviewed_map;
    map.pclk = 10;         /* CAM_XCLK pin where CAM_SYNC expected         */
    expect_map_reject(map, "pclk-xclk");
    map = vdog_capture_reviewed_map;
    map.sccb_scl = 13;     /* CAM_SYNC pin where CAM_SCCB expected         */
    expect_map_reject(map, "scl-sync");
    map = vdog_capture_reviewed_map;
    map.y2 = 40;           /* CAM_SCCB pin where CAM_DATA expected         */
    expect_map_reject(map, "y2-sccb");
}
