/*
 * Real-adapter lifecycle suite (package 1.3 Part A, reviewer round 4).
 *
 * Compiles the TARGET adapter source (components/vdog_camera/
 * vdog_camera_idf.c) into the native binary against the host frame-source
 * stub (test/esp_host_stub/) and drives the FOUR behaviors the reviewer
 * asked to see "through the adapter", on the actual production code path:
 * init failure rollback, first-use (caller-allocated) handle state, the
 * deferred esp_camera_deinit window through the core all_returned hook,
 * and the documented post-teardown step status. Bodies compile out for
 * the embedded compile-only battery (ESP_PLATFORM); the functions stay
 * defined so the shared runner links on both sides.
 */
#include <unity.h>

#include "../../components/vdog_camera/vdog_camera_idf.h"

#ifndef ESP_PLATFORM

#include <string.h>

#include "esp_camera_stub.h"
#include "fake_capture.h"

/* THE REAL adapter translation unit, host-compiled against the frame-source
 * stub above: the four lifecycle behaviors below run production code, not a
 * model. Embedded builds exclude this (the component builds separately on
 * target; a double copy would collide). */
#include "../../components/vdog_camera/vdog_camera_idf.c"

#define ADAPTER_POOL_BYTES 8192u   /* PSRAM the stub pool takes at init    */

static void adapter_stub_up(void)
{
    esp_stub_reset();
    esp_stub.init_result = ESP_OK;
    esp_stub.pool_bytes = ADAPTER_POOL_BYTES;
    esp_stub.sensor_pid = VDOG_SENSOR_PID_OV5640;
}

static void adapter_cfg_ok(vdog_sensor_config_t *c)
{
    c->profile = VDOG_SENSOR_PROFILE_VGA;
    c->expected_kind = VDOG_SENSOR_KIND_OV5640;
    c->nominal_fps = 30u;
}

/* Bring the adapter to STARTED with an OV5640 identity on record. */
static void adapter_start_ok(vdog_camera_handle_t *h,
                             const vdog_sensor_config_t *cfg)
{
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_camera_init(h, cfg, &vdog_capture_reviewed_map, 4u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_probe_identity(h, NULL, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_start(h));
}

void test_adapter_init_rollback(void)
{
    vdog_camera_handle_t h;
    vdog_sensor_config_t cfg;
    vdog_capture_pin_map_t bad;

    /* Reviewer P1 (round 4): a rejected config or pin map released NO
     * ticket before the fold — every later init returned CAMERA_OWNED.
     * Through the REAL adapter: corrected retries must succeed on the
     * same handle after each rejection. */
    adapter_stub_up();
    adapter_cfg_ok(&cfg);

    cfg.nominal_fps = 0u;                       /* below the accepted floor */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_camera_init(&h, &cfg, &vdog_capture_reviewed_map, 4u));
    cfg.nominal_fps = 30u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,                          /* retry works  */
        vdog_camera_init(&h, &cfg, &vdog_capture_reviewed_map, 4u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_shutdown(&h));

    bad = vdog_capture_reviewed_map;
    bad.y2 = 0;                                 /* not the reviewed map     */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_PINMAP,
        vdog_camera_init(&h, &cfg, &bad, 4u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,                          /* retry works  */
        vdog_camera_init(&h, &cfg, &vdog_capture_reviewed_map, 4u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_shutdown(&h));

    /* Frame source never came up: clean failure, ticket released. */
    esp_stub.init_result = ESP_FAIL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAMERA_INIT,
        vdog_camera_init(&h, &cfg, &vdog_capture_reviewed_map, 4u));
    TEST_ASSERT_EQUAL_UINT8(VDOG_CAMERA_INIT_RETRY_MAX, h.init_attempts);
    esp_stub.init_result = ESP_OK;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_camera_init(&h, &cfg, &vdog_capture_reviewed_map, 4u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_shutdown(&h));
}

void test_adapter_first_use_dirty_storage(void)
{
    vdog_camera_handle_t h;
    vdog_sensor_config_t cfg;
    vdog_capture_metrics_t m;

    /* Reviewer P2 (round 4): init invoked the allocator callback BEFORE
     * the adapter wrote driver_ready/fb_live_peak/defer_deinit, so
     * nonzero-filled caller storage could surface a bogus peak and start
     * could be refused as "owned". Deterministic zeros now, first. */
    adapter_stub_up();
    adapter_cfg_ok(&cfg);
    memset(&h, 0xAA, sizeof(h));                /* never-zeroed storage     */

    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_camera_init(&h, &cfg, &vdog_capture_reviewed_map, 4u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_metrics(&h, &m));
    ASSERT_U64((uint64_t)ADAPTER_POOL_BYTES, m.bytes_live); /* pool up now  */
    ASSERT_U64(0u, m.buffers_live);             /* nothing checked out yet  */
    ASSERT_U64(0u, m.buffers_peak);             /* no garbage high-water    */
    ASSERT_U64((uint64_t)VDOG_CAPTURE_POOL_SIZE, m.buffers_total);
    TEST_ASSERT_EQUAL_UINT8(1u, h.init_attempts);

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_probe_identity(&h, NULL, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_start(&h)); /* not "owned"   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_shutdown(&h));
}

void test_adapter_step_sealed_status(void)
{
    vdog_camera_handle_t h;
    vdog_sensor_config_t cfg;
    vdog_capture_frame_t f;

    /* Carried discrepancy: post-teardown step must report the documented
     * VDOG_ERR_CAPTURE_SHUTDOWN, not a flattened CAMERA_STATE. */
    adapter_stub_up();
    adapter_cfg_ok(&cfg);
    adapter_start_ok(&h, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_shutdown(&h));

    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_SHUTDOWN, vdog_camera_step(&h));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_SHUTDOWN, vdog_camera_pop(&h, &f));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_shutdown(&h)); /* idempotent */
}

void test_adapter_deferred_teardown(void)
{
    vdog_camera_handle_t h, fresh;
    vdog_sensor_config_t cfg;
    vdog_capture_frame_t f;
    vdog_capture_metrics_t m;
    jpeg_opts_t o;
    size_t n;

    /* Reviewer P1 (rounds 3/4) THROUGH THE REAL ADAPTER: shutdown with a
     * consumer-held frame must NOT deinit the frame source, the ticket
     * stays claimed (fresh init refused), and completion runs exactly at
     * the last release via the core's all_returned hook. */
    adapter_stub_up();
    adapter_cfg_ok(&cfg);
    adapter_start_ok(&h, &cfg);
    esp_stub.deinit_calls = 0u;
    esp_stub.fb_return_calls = 0u;

    jpeg_opts_valid(&o, 640u, 480u);
    n = build_jpeg(g_buf, &o);
    TEST_ASSERT_TRUE(n > 0u && n <= ESP_STUB_FB_MAX);
    memcpy(esp_stub_fb_store, g_buf, n);
    esp_stub.fb_len = n;
    esp_stub.fb_available = 1;

    TEST_ASSERT_EQUAL_INT(VDOG_CAPTURE_ENQUEUED, vdog_camera_step(&h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_pop(&h, &f)); /* consumer    */

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_shutdown(&h));
    TEST_ASSERT_EQUAL_UINT(0u, esp_stub.deinit_calls); /* HELD BACK (P1)    */

    /* Reviewer (round 5): through the window the REAL adapter still
     * reports the LIVE pool (driver_ready set until the completion
     * deinit) with the consumer's checkout outstanding — then ZERO
     * after it. This pair is what makes the core's post-hook refresh
     * observable on the production path. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_metrics(&h, &m));
    ASSERT_U64((uint64_t)ADAPTER_POOL_BYTES, m.bytes_live);
    ASSERT_U64(1u, m.buffers_live);

    /* A fresh handle cannot steal the singleton mid-window (the round-3
     * bypass): refused before any state mutation. */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAMERA_OWNED,
        vdog_camera_init(&fresh, &cfg, &vdog_capture_reviewed_map, 4u));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_release(&h, &f));
    TEST_ASSERT_EQUAL_UINT(1u, esp_stub.deinit_calls); /* completed by hook */
    TEST_ASSERT_EQUAL_UINT(1u, esp_stub.fb_return_calls);

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_metrics(&h, &m));
    ASSERT_U64(0u, m.bytes_live);               /* freed pool reads dead    */
    ASSERT_U64(0u, m.buffers_live);

    /* Ticket released: the fresh handle can own the frame source now. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_camera_init(&fresh, &cfg, &vdog_capture_reviewed_map, 4u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_shutdown(&fresh));
}

#else /* ESP_PLATFORM: compile-only qualification (never run on target). */

void test_adapter_init_rollback(void);
void test_adapter_first_use_dirty_storage(void);
void test_adapter_step_sealed_status(void);
void test_adapter_deferred_teardown(void);
void test_adapter_init_rollback(void) {}
void test_adapter_first_use_dirty_storage(void) {}
void test_adapter_step_sealed_status(void) {}
void test_adapter_deferred_teardown(void) {}

#endif /* ESP_PLATFORM */
