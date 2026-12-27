#ifndef ESP_PLATFORM
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "../../components/vdog_sd/vdog_recorder_idf.h"
#include "../../components/vdog_sd/vdog_supervisor_idf.h"
#include "../../components/vdog_sd/vdog_recorder_idf.c"
#include "esp_sd_stub.h"
#include "fake_recorder_idf.h"
#include "fake_sd.h"
#include "nvs_stub.h"
#include "fake_supervisor_idf.h"

static void idf_down(void)
{
    if (vdog_recorder_idf_host_ctx()->started) {
        (void)vdog_sd_idf_shutdown(&vdog_recorder_idf_host_ctx()->sd_idf);
    }
    vdog_recorder_idf_host_reset();
    vdog_supervisor_idf_host_reset();
    vdog_settings_idf_host_reset();
    fake_sd_reset();
    esp_sd_stub_reset();
}

static void idf_up(void)
{
    idf_down();
    fr_idf_reset();
    vdog_supervisor_idf_host_reset();
    vdog_settings_idf_host_reset();
    fake_sd_reset();
    esp_sd_stub_reset();
    /* Real sd adapter setup needs a released owner. */
    {
        vdog_sd_idf_t probe;
        memset(&probe, 0, sizeof(probe));
        (void)vdog_sd_idf_shutdown(&probe);
    }
}

static vdog_recorder_idf_ctx_t *ctx(void)
{
    return vdog_recorder_idf_host_ctx();
}

/* Minimal capture driver for adapter capture fixtures: one valid
 * JPEG, counting releases. */
static uint8_t v_jpeg[] = {
    0xFF, 0xD8, 0xFF, 0xC0, 0x00, 0x11, 0x08, 0x01, 0xE0, 0x02,
    0x80, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11,
    0x01, 0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x11,
    0x03, 0x11, 0x00, 0x3F, 0x00, 0xAB, 0xFF, 0xD9
};
static unsigned v_release_calls;
static int v_drv_start(void *c) { (void)c; return VDOG_OK; }
static int v_drv_stop(void *c) { (void)c; return VDOG_OK; }
static int v_drv_acquire(void *c, vdog_capture_frame_t *out)
{
    (void)c;
    out->data = v_jpeg;
    out->len = sizeof(v_jpeg);
    out->t_us = 1000u;
    out->token = (void *)(uintptr_t)0x51u;
    out->serial = 0u;
    return VDOG_OK;
}
static void v_drv_release(void *c, const vdog_capture_frame_t *f)
{
    (void)c; (void)f;
    v_release_calls++;
}
static const vdog_capture_driver_t v_driver = {
    v_drv_start, v_drv_stop, v_drv_acquire, v_drv_release, NULL, NULL
};
static void v_init_capture(vdog_recorder_idf_ctx_t *c)
{
    vdog_sensor_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.profile = VDOG_SENSOR_PROFILE_VGA;
    cfg.expected_kind = VDOG_SENSOR_KIND_OV5640;
    cfg.nominal_fps = 15u;
    v_release_calls = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_init(&c->cam.cap, &v_driver,
                                                     NULL, &cfg, 1u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_start(&c->cam.cap));
}

void test_rec_idf_m1_hook_binding(void)
{
    vdog_sup_hooks_t hooks;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(ctx(), &hooks));
    TEST_ASSERT_NOT_NULL(hooks.now_us);
    TEST_ASSERT_NOT_NULL(hooks.entropy);
    TEST_ASSERT_NOT_NULL(hooks.settings_load);
    TEST_ASSERT_NOT_NULL(hooks.clock_init);
    TEST_ASSERT_NOT_NULL(hooks.sd_mount);
    TEST_ASSERT_NOT_NULL(hooks.catalog_init);
    TEST_ASSERT_NOT_NULL(hooks.pruner_init);
    TEST_ASSERT_NOT_NULL(hooks.compact_settle);
    TEST_ASSERT_NOT_NULL(hooks.salvage_boot);
    TEST_ASSERT_NOT_NULL(hooks.cam_init);
    TEST_ASSERT_NOT_NULL(hooks.segment_init);
    TEST_ASSERT_NOT_NULL(hooks.segment_begin);
    TEST_ASSERT_NOT_NULL(hooks.segment_close);
    TEST_ASSERT_NOT_NULL(hooks.segment_abort);
    TEST_ASSERT_NOT_NULL(hooks.pruner_card_removed);
    TEST_ASSERT_NOT_NULL(hooks.publish_drain);
    TEST_ASSERT_NOT_NULL(hooks.query_storage);
    TEST_ASSERT_NOT_NULL(hooks.query_recording);
    TEST_ASSERT_NOT_NULL(hooks.query_clock_known);
    TEST_ASSERT_NOT_NULL(hooks.power_sample);
    TEST_ASSERT_NOT_NULL(hooks.radio_set_enabled);
    TEST_ASSERT_NOT_NULL(hooks.ind_update);
    {
        uint64_t now = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.now_us(hooks.now_ctx, &now));
        (void)now;
    }
}

void test_rec_idf_m2_pinned_priorities(void)
{
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(2, FR_IDF.task_create_calls);
    TEST_ASSERT_EQUAL_UINT32(VDOG_REC_IDF_WRITER_PRIO, FR_IDF.last_prio[0]);
    TEST_ASSERT_EQUAL_UINT32(VDOG_REC_IDF_WRITER_STACK,
                             FR_IDF.last_stack[0]);
    TEST_ASSERT_EQUAL_UINT32(VDOG_REC_IDF_PRODUCER_PRIO,
                             FR_IDF.last_prio[1]);
    TEST_ASSERT_EQUAL_UINT32(VDOG_REC_IDF_PRODUCER_STACK,
                             FR_IDF.last_stack[1]);
    TEST_ASSERT_TRUE(FR_IDF.last_prio[0] > FR_IDF.last_prio[1]);
    TEST_ASSERT_EQUAL_STRING("writer", FR_IDF.last_name[0]);
    TEST_ASSERT_EQUAL_STRING("producer", FR_IDF.last_name[1]);
    TEST_ASSERT_EQUAL_UINT32(1u, ctx()->nvs_ok);
    TEST_ASSERT_EQUAL_INT(1, FR_IDF.nvs_init_calls);
    idf_down();
}

void test_rec_idf_m3_cmd_queue_bounded(void)
{
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    FR_IDF.queue_send_rc = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_SHUTDOWN));
    FR_IDF.queue_send_rc = 0; /* full */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_SHUTDOWN));
    idf_down();
}

void test_rec_idf_m4_heartbeat_feed(void)
{
    /* Task bodies never run on host; heartbeat probe is the feed face. */
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_NOT_NULL(c->rec_probes.heartbeat);
    /* Exercise heartbeat through the real Writer step (H8 M4). */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_TRUE(FR_IDF.wdt_reset_calls >= 1);
    idf_down();
}

void test_rec_idf_m6_query_storage_polarity(void)
{
    vdog_sup_hooks_t hooks;
    vdog_sd_capacity_t cap;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(ctx(), &hooks));
    /* Unset up: capacity invalid (0) -> capacity error. */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CAPACITY,
                          hooks.query_storage(hooks.storage_ctx, &cap));
}

void test_rec_idf_m7_sd_mount_unmount_first(void)
{
    /* Real mounted -> non-READY fault -> hk_sd_mount must unmount
     * before mounting and remount successfully (Round 4 H8 M7). */
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    int free_before, init_before;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.sd_mount(hooks.sd_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&c->sd_idf.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_idf_notify_card_removed(&c->sd_idf));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, vdog_sd_state(&c->sd_idf.core));
    (void)free_before;
    init_before = FAKE_SD.sdk_spi_bus_init_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.sd_mount(hooks.sd_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&c->sd_idf.core));
    /* hk_sd_mount took the unmount-first branch (state != READY):
     * a fresh raw bring-up ran for the remount. */
    TEST_ASSERT_TRUE(FAKE_SD.sdk_spi_bus_init_calls > init_before);
    idf_down();
}

void test_rec_idf_m8_pruner_set_active_run(void)
{
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.sd_mount(hooks.sd_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.catalog_init(hooks.catalog_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.pruner_init(hooks.pruner_ctx));
    c->have_view = 1u;
    memset(&c->view, 0, sizeof(c->view));
    c->view.profile.width = 640u;
    c->view.profile.height = 480u;
    c->view.profile.fps = 15u;
    c->view.profile.jpeg_quality = 42u;
    c->view.provisioned = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_init(hooks.segment_ctx, "0123456789abcdef0123456789abcdef"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_begin(hooks.begin_ctx));
    {
        char expect_id[VDOG_SEG_ID_CHARS + 1u];
        char dir[VDOG_SD_PATH_MAX + 1u];
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_current_id(&c->seg, expect_id, dir));
        TEST_ASSERT_EQUAL_STRING(expect_id, c->pruner.active_clip_id);
        TEST_ASSERT_EQUAL_UINT64(c->pruner_generation,
                                 c->pruner.active_generation);
        TEST_ASSERT_EQUAL_UINT8(1u, c->pruner.have_active);
        int rc = ctx()->rec_probes.pruner_run(ctx()->rec_probes.pruner_ctx);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    }
    /* Re-begin after prune: close clears active, begin re-sets it. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_close(hooks.close_ctx, VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_UINT8(0u, c->pruner.have_active);
    TEST_ASSERT_EQUAL_UINT8(0u, c->pruner.active_clip_id[0]);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_begin(hooks.begin_ctx));
    {
        char expect_id[VDOG_SEG_ID_CHARS + 1u];
        char dir[VDOG_SD_PATH_MAX + 1u];
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_current_id(&c->seg, expect_id, dir));
        TEST_ASSERT_EQUAL_STRING(expect_id, c->pruner.active_clip_id);
        TEST_ASSERT_EQUAL_UINT64(c->pruner_generation,
                                 c->pruner.active_generation);
        TEST_ASSERT_EQUAL_UINT8(1u, c->pruner.have_active);
    }
    FAKE_SD.fs_free = 0;
    {
        int rc = ctx()->rec_probes.pruner_run(ctx()->rec_probes.pruner_ctx);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_NO_EVICTABLE, rc);
        /* The -144 routes through the on_fault door to the
         * supervisor NO_EVICTABLE latch (SUP_STORAGE_FULL). */
        c->sup.state = SUP_RECORDING;
        c->sup.mounted = 1u;
        c->sup.segment_ready = 1u;
        c->sup.writer_active = 1u;
        c->sup.next_step = 12u;
        c->sup.recording = 1u;
        (void)ctx()->rec_probes.on_fault(ctx()->rec_probes.on_fault_ctx,
                                         VDOG_ERR_PRUNER_NO_EVICTABLE);
        TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FULL, c->sup.state);
        TEST_ASSERT_EQUAL_UINT8(VDOG_SUP_FAULT_NO_EVICTABLE,
                                c->sup.fault_code);
    }
    FAKE_SD.fs_free = FAKE_SD.fs_total - 4096u;
    idf_down();
}

void test_rec_idf_m9_pool_saturation_no_deadlock(void)
{
    /* Real producer step at queue+held>=2: no camera step, pool
     * wait counted, blocks on notification instead of spinning. */
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    ctx()->sup.state = SUP_RECORDING;
    ctx()->recording = 1u;
    ctx()->recording_allowed = 1u;
    ctx()->camera_started = 1u;
    ctx()->cam.cap.queue_len = 1u;
    ctx()->cam.cap.held_len = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_producer_step(ctx()));
    TEST_ASSERT_EQUAL_INT(0, FR_IDF.camera_step_calls);
    TEST_ASSERT_EQUAL_UINT64(1u, ctx()->shared_pool_waits);
    TEST_ASSERT_TRUE(FR_IDF.notify_take_calls >= 1);
    idf_down();
}

void test_rec_idf_m10_prefix_and_init_once(void)
{
    vdog_sup_hooks_t hooks;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    /* setup_prefix was called by start: core prefix is storage root. */
    TEST_ASSERT_EQUAL_STRING(VDOG_REC_IDF_STORAGE_PREFIX,
                             ctx()->sd_idf.core.cfg.record_prefix);
    /* cam_init hook: no view yet -> refused, no init_once call. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(ctx(), &hooks));
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, hooks.cam_init(hooks.cam_ctx));
    TEST_ASSERT_EQUAL_INT(0, FR_IDF.camera_init_once_calls);
    /* With a virgin view (provisioned==0, quality 80), init_once is
     * used once with the effective default quality 12 (M2). */
    memset(&ctx()->view, 0, sizeof(ctx()->view));
    ctx()->view.profile.width = 640u;
    ctx()->view.profile.height = 480u;
    ctx()->view.profile.fps = 15u;
    ctx()->view.profile.jpeg_quality = 80u;
    ctx()->have_view = 1u;
    FR_IDF.camera_init_once_rc = 0;
    FR_IDF.camera_probe_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.cam_init(hooks.cam_ctx));
    TEST_ASSERT_EQUAL_INT(1, FR_IDF.camera_init_once_calls);
    TEST_ASSERT_EQUAL_UINT32(12u, FR_IDF.camera_last_quality);
    TEST_ASSERT_EQUAL_UINT8(1u, FR_IDF.camera_last_queue);
}

void test_rec_idf_m11_query_recording_salvage(void)
{
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    char clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint32_t frames = 0u, persisted = 0u;
    uint64_t dropped = 0u;
    static const uint8_t jpeg[] = {0xFF, 0xD8, 0xFF, 0xC0, 0x00, 0x11, 0x08,
        0x01, 0xE0, 0x02, 0x80, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01,
        0x03, 0x11, 0x01, 0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02,
        0x11, 0x03, 0x11, 0x00, 0x3F, 0x00, 0xAB, 0xFF, 0xD9};
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    /* Salvage glue with no mounted card refuses bounded. */
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, hooks.salvage_boot(hooks.salvage_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.sd_mount(hooks.sd_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.catalog_init(hooks.catalog_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.pruner_init(hooks.pruner_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.salvage_boot(hooks.salvage_ctx));
    TEST_ASSERT_EQUAL_UINT8(1u, c->salvage_initialized);
    TEST_ASSERT_EQUAL_UINT8(1u, c->salvage_report.mount_allowed);
    /* Real active segment with appended and persisted frames. */
    c->have_view = 1u;
    memset(&c->view, 0, sizeof(c->view));
    c->view.profile.width = 640u;
    c->view.profile.height = 480u;
    c->view.profile.fps = 15u;
    c->view.profile.jpeg_quality = 42u;
    c->view.provisioned = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_init(hooks.segment_ctx, "0123456789abcdef0123456789abcdef"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_begin(hooks.begin_ctx));
    {
        uint8_t cut = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(&c->seg, jpeg, sizeof(jpeg), 1000u, &cut));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(&c->seg, jpeg, sizeof(jpeg), 2000u, &cut));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_sync(&c->seg));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.query_recording(hooks.rec_ctx, clip_id, &frames, &dropped, &persisted));
    TEST_ASSERT_TRUE(frames > 0u);
    TEST_ASSERT_TRUE(persisted > 0u);
    TEST_ASSERT_TRUE(clip_id[0] != '\0');
    idf_down();
}

void test_rec_idf_m12_device_id_profile_quality(void)
{
    char id[33];
    vdog_sensor_profile_t profile;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_device_id(id));
    TEST_ASSERT_EQUAL_STRING("0123456789abcdef0123456789abcdef", id);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_profile_for(640u, 480u,
                                                        &profile));
    TEST_ASSERT_EQUAL_INT(VDOG_SENSOR_PROFILE_VGA, (int)profile);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_profile_for(800u, 600u,
                                                        &profile));
    TEST_ASSERT_EQUAL_INT(VDOG_SENSOR_PROFILE_SVGA, (int)profile);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_recorder_idf_profile_for(320u, 240u,
                                                        &profile));
    /* Provisioned quality flows through cam_init (42, not default).
     * Start first: cam_init now takes the capture mutex (B3). */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    {
        vdog_sup_hooks_t hooks;
        memset(&ctx()->view, 0, sizeof(ctx()->view));
        ctx()->view.profile.width = 800u;
        ctx()->view.profile.height = 600u;
        ctx()->view.profile.fps = 15u;
        ctx()->view.profile.jpeg_quality = 42u;
        ctx()->have_view = 1u;
        FR_IDF.camera_init_once_rc = 0;
        FR_IDF.camera_probe_rc = 0;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_recorder_idf_build_hooks(ctx(), &hooks));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.cam_init(hooks.cam_ctx));
        TEST_ASSERT_EQUAL_UINT32(42u, FR_IDF.camera_last_quality);
    }
    idf_down();
}

void test_rec_idf_r1_jpeg_resolution(void)
{
    vdog_settings_view_t v;
    uint32_t q = 0u;
    memset(&v, 0, sizeof(v));
    v.provisioned = 0;
    v.profile.jpeg_quality = 80u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_effective_jpeg_quality(&v, &q));
    TEST_ASSERT_EQUAL_UINT32(12u, q);
    v.provisioned = 1;
    v.profile.jpeg_quality = 42u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_effective_jpeg_quality(&v, &q));
    TEST_ASSERT_EQUAL_UINT32(42u, q);
    v.profile.jpeg_quality = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_recorder_idf_effective_jpeg_quality(&v, &q));
    v.profile.jpeg_quality = 64u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_recorder_idf_effective_jpeg_quality(&v, &q));
    v.profile.jpeg_quality = 80u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_recorder_idf_effective_jpeg_quality(&v, &q));
    v.profile.jpeg_quality = 256u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_recorder_idf_effective_jpeg_quality(&v, &q));
    /* Provisioned 80 rejected through cam_init hook, no init_once. */
    {
        vdog_sup_hooks_t hooks;
        idf_up();
        memset(&ctx()->view, 0, sizeof(ctx()->view));
        ctx()->view.provisioned = 1;
        ctx()->view.profile.width = 640u;
        ctx()->view.profile.height = 480u;
        ctx()->view.profile.fps = 15u;
        ctx()->view.profile.jpeg_quality = 80u;
        ctx()->have_view = 1u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_recorder_idf_build_hooks(ctx(), &hooks));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                              hooks.cam_init(hooks.cam_ctx));
        TEST_ASSERT_EQUAL_INT(0, FR_IDF.camera_init_once_calls);
    }
}

void test_rec_idf_r2_producer_saturation(void)
{
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    ctx()->sup.state = SUP_RECORDING;
    ctx()->recording = 1u;
    ctx()->recording_allowed = 1u;
    ctx()->camera_started = 1u;
    ctx()->cam.cap.queue_len = 1u;
    ctx()->cam.cap.held_len = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_producer_step(ctx()));
    TEST_ASSERT_EQUAL_INT(0, FR_IDF.camera_step_calls);
    TEST_ASSERT_EQUAL_UINT64(1u, ctx()->shared_pool_waits);
    idf_down();
}

void test_rec_idf_r3_producer_step_ok(void)
{
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    ctx()->sup.state = SUP_RECORDING;
    ctx()->recording = 1u;
    ctx()->recording_allowed = 1u;
    ctx()->camera_started = 1u;
    ctx()->cam.cap.queue_len = 0u;
    ctx()->cam.cap.held_len = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_producer_step(ctx()));
    TEST_ASSERT_EQUAL_INT(1, FR_IDF.camera_step_calls);
    idf_down();
}

void test_rec_idf_r4_writer_start_gated(void)
{
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(ctx()));
    TEST_ASSERT_EQUAL_UINT8(0u, ctx()->recording);
    TEST_ASSERT_EQUAL_INT(0, FR_IDF.camera_start_calls);
    idf_down();
}

void test_rec_idf_r5_nvs_failure_snapshot(void)
{
    vdog_rec_telemetry_t tel;
    idf_up();
    FR_IDF.nvs_init_rc = -1;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(1, FR_IDF.nvs_init_calls);
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(1, FR_IDF.nvs_init_calls); /* once-only guard */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_snapshot(&tel));
    TEST_ASSERT_EQUAL_UINT64(1u, tel.fault_latches);
    idf_down();
}

void test_rec_idf_r6_salvage_preserve(void)
{
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.sd_mount(hooks.sd_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.catalog_init(hooks.catalog_ctx));
    /* Multi-pass through the REAL hk_salvage_boot(): a tiny budget
     * forces a BUDGET park on pass 1; pass 2 continues the SAME
     * session (salvage_initialized is never reset between calls)
     * and completes with the report preserved. */
    c->salvage_budget_override = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BUDGET,
                          hooks.salvage_boot(hooks.salvage_ctx));
    TEST_ASSERT_EQUAL_UINT8(1u, c->salvage_initialized);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BUDGET,
                          c->salvage_report.first_error);
    TEST_ASSERT_EQUAL_UINT8(0u, c->salvage_report.mount_allowed);
    c->salvage_budget_override = 0u; /* default budget on resume */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.salvage_boot(hooks.salvage_ctx));
    TEST_ASSERT_EQUAL_UINT8(1u, c->salvage_initialized);
    TEST_ASSERT_EQUAL_UINT8(1u, c->salvage_report.mount_allowed);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.salvage_boot(hooks.salvage_ctx));
    TEST_ASSERT_EQUAL_UINT8(1u, c->salvage_initialized);
    idf_down();
}

void test_rec_idf_r7_publish_drain_empty_state(void)
{
    vdog_sup_hooks_t hooks;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(ctx(), &hooks));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE,
                          hooks.publish_drain(hooks.drain_ctx));
}

void test_rec_idf_r8_writer_pruner_pending(void)
{
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    ctx()->pruner_pending = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(ctx()));
    idf_down();
}

/* Round 2 Q-family */
void test_rec_idf_q1_writer_lost_recording_stops_not_shutdown(void)
{
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    ctx()->sup.state = SUP_CAM_FAULT;
    ctx()->recording = 1u;
    FR_IDF.camera_start_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(ctx()));
    TEST_ASSERT_EQUAL_UINT8(0u, ctx()->recording);
    /* Never converted to terminal shutdown. */
    TEST_ASSERT_NOT_EQUAL(SUP_SHUTTING_DOWN, ctx()->sup.state);
    /* Producer was woken to stop; capture shutdown was attempted. */
    TEST_ASSERT_TRUE(FR_IDF.notify_calls >= 1);
    idf_down();
}

void test_rec_idf_q2_writer_camera_start_failure_faults(void)
{
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    ctx()->sup.state = SUP_RECORDING;
    ctx()->sup.mounted = 1u;
    ctx()->sup.segment_ready = 1u;
    ctx()->sup.writer_active = 1u;
    ctx()->sup.next_step = 12u;
    ctx()->sup.recording = 1u;
    FR_IDF.camera_start_rc = -51;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(ctx()));
    TEST_ASSERT_EQUAL_UINT8(0u, ctx()->recording);
    /* CAM_INIT fault latched by the supervisor (writer closed). */
    TEST_ASSERT_NOT_EQUAL(SUP_RECORDING, ctx()->sup.state);
    idf_down();
}

void test_rec_idf_q3_producer_blocks_on_notify(void)
{
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    ctx()->recording = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_producer_step(ctx()));
    TEST_ASSERT_TRUE(FR_IDF.notify_take_calls >= 1);
    TEST_ASSERT_TRUE(FR_IDF.last_notify_wait >= 1u);
    TEST_ASSERT_EQUAL_INT(0, FR_IDF.camera_step_calls);
    idf_down();
}

void test_rec_idf_q4_start_producer_failure_rolls_back(void)
{
    vdog_rec_telemetry_t tel;
    idf_up();
    FR_IDF.task_fail_at = 2;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_UINT8(0u, ctx()->tasks_ready);
    TEST_ASSERT_EQUAL_UINT8(0u, ctx()->started);
    TEST_ASSERT_EQUAL_UINT8(0u, ctx()->sd_idf.setup_done);
    TEST_ASSERT_EQUAL_UINT8(1u, ctx()->startup_failed);
    TEST_ASSERT_EQUAL_UINT8(0u, ctx()->capture_mutex == NULL ? 0u : 1u);
    TEST_ASSERT_EQUAL_INT(1, FR_IDF.nvs_init_calls);
    /* Retry must not call nvs_flash_init again (once-only). */
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(1, FR_IDF.nvs_init_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_snapshot(&tel));
    TEST_ASSERT_EQUAL_UINT64(1u, tel.fault_latches);
    idf_down();
}

void test_rec_idf_q5_on_fault_no_card_sequence(void)
{
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    ctx()->sup.state = SUP_RECORDING;
    ctx()->sup.mounted = 1u;
    ctx()->sup.segment_ready = 1u;
    ctx()->sup.writer_active = 1u;
    ctx()->sup.next_step = 12u;
    ctx()->sup.recording = 1u;
    ctx()->recording = 1u;
    ctx()->sd_idf.core.state = VDOG_SD_NO_CARD;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, ctx()->rec_probes.on_fault(
        ctx()->rec_probes.on_fault_ctx, VDOG_ERR_SEG_FAULTED));
    /* NO_CARD sequence: recording cleared, supervisor left RECORDING
     * via on_card_removed (SUP_STORAGE_FAULT), capture drained. */
    TEST_ASSERT_EQUAL_UINT8(0u, ctx()->recording);
    TEST_ASSERT_NOT_EQUAL(SUP_RECORDING, ctx()->sup.state);
    idf_down();
}

void test_rec_idf_q6_on_fault_pruner_no_evictable_only(void)
{
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    ctx()->sup.state = SUP_RECORDING;
    ctx()->sup.mounted = 1u;
    ctx()->sup.segment_ready = 1u;
    ctx()->sup.writer_active = 1u;
    ctx()->sup.next_step = 12u;
    /* -144 must latch NO_EVICTABLE via SUP_STORAGE_FULL, not SD_IO. */
    (void)ctx()->rec_probes.on_fault(ctx()->rec_probes.on_fault_ctx,
                                     VDOG_ERR_PRUNER_NO_EVICTABLE);
    TEST_ASSERT_NOT_EQUAL(SUP_RECORDING, ctx()->sup.state);
    idf_down();
}
/* Round 3 Z-family (adapter) */
void test_rec_idf_z1_camera_recoverable_stop_restarts(void)
{
    vdog_sup_hooks_t hooks;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(ctx(), &hooks));
    /* Need a view for cam_init: reuse M10's successful path shape. */
    ctx()->have_view = 1u;
    ctx()->view.profile.width = 640u;
    ctx()->view.profile.height = 480u;
    ctx()->view.profile.fps = 15u;
    ctx()->view.profile.jpeg_quality = 42u;
    ctx()->view.provisioned = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.cam_init(hooks.cam_ctx));
    ctx()->camera_started = 1u;
    FR_IDF.camera_state = 2; /* started */
    ctx()->recording = 1u;
    ctx()->sup.state = SUP_CAM_FAULT; /* recoverable stop */
    ctx()->sup.mounted = 1u;
    ctx()->sup.segment_ready = 1u;
    ctx()->sup.writer_active = 1u;
    ctx()->sup.next_step = 12u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(ctx()));
    TEST_ASSERT_EQUAL_UINT8(0u, ctx()->recording);
    TEST_ASSERT_TRUE(FR_IDF.camera_shutdown_calls >= 1);
    TEST_ASSERT_EQUAL_UINT8(0u, ctx()->camera_started);
    TEST_ASSERT_EQUAL_UINT8(0u, ctx()->camera_inited);
    /* Full shutdown cleared ownership: re-init + re-start recover. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.cam_init(hooks.cam_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_camera_start(&ctx()->cam));
    TEST_ASSERT_EQUAL_INT(2, FR_IDF.camera_state);
    idf_down();
}

void test_rec_idf_z2_telemetry_fail_closed(void)
{
    vdog_rec_telemetry_t tel;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(ctx()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_snapshot(&tel));
    /* Force telemetry mutex timeouts: snapshot must fail closed. */
    fr_sem_fail_next(1);
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_recorder_idf_snapshot(&tel));
    /* Pool-wait accounting on timeout must not mutate shared state. */
    ctx()->recording = 1u;
    ctx()->recording_allowed = 1u;
    ctx()->camera_started = 1u;
    ctx()->cam.cap.queue_len = 1u;
    ctx()->cam.cap.held_len = 1u;
    fr_sem_fail_next(64);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_producer_step(ctx()));
    TEST_ASSERT_EQUAL_UINT64(0u, ctx()->shared_pool_waits);
    fr_sem_fail_next(0); /* restore: idf_down shutdown needs the pad lock */
    idf_down();
}

void test_rec_idf_z3_startup_snapshot_boot_init_fields(void)
{
    vdog_rec_telemetry_t tel;
    idf_up();
    FR_IDF.nvs_init_rc = -1;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_snapshot(&tel));
    TEST_ASSERT_EQUAL_UINT8(SUP_FAULT, tel.sup_state);
    TEST_ASSERT_EQUAL_UINT8(VDOG_SUP_FAULT_BOOT_INIT, tel.sup_fault);
    TEST_ASSERT_EQUAL_INT32(VDOG_ERR_SETTINGS_BACKEND, tel.last_boot_err);
    TEST_ASSERT_TRUE(tel.fault_latches >= 1u);
    idf_down();
}

void test_rec_idf_z4_writer_publishes_sup_state(void)
{
    vdog_rec_telemetry_t tel;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    ctx()->sup.state = SUP_FAULT;
    ctx()->sup.fault_code = VDOG_SUP_FAULT_BOOT_INIT;
    ctx()->sup.metrics.faults_latched = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(ctx()));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_snapshot(&tel));
    TEST_ASSERT_EQUAL_UINT8(SUP_FAULT, tel.sup_state);
    TEST_ASSERT_EQUAL_UINT8(VDOG_SUP_FAULT_BOOT_INIT, tel.sup_fault);
    TEST_ASSERT_TRUE(tel.fault_latches >= 1u);
    idf_down();
}


/* Round 4 W-family (adapter) */
static void w_prime_segment(vdog_recorder_idf_ctx_t *c, const char *clip_id)
{
    memset(&c->seg, 0, sizeof(c->seg));
    c->seg.inited = 1u;
    c->seg.state = VDOG_SEGMENT_ACTIVE;
    c->seg.seq = 1u;
    c->seg.last_abs_t_us = 1000u;
    c->seg.have_ts = 1u;
    c->seg.cfg.width = 640u;
    c->seg.cfg.height = 480u;
    c->seg.cfg.nominal_fps = 15u;
    c->seg.cfg.now_us = vdog_supervisor_idf_now_us;
    c->seg.cfg.now_ctx = NULL;
    strcpy(c->seg.clip_id, clip_id);
    snprintf(c->seg.clip_dir, sizeof(c->seg.clip_dir), "/vdog/v1/clips/%s",
             clip_id);
}

void test_rec_idf_w1_shutdown_close_enqueues_pending(void)
{
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    /* Prior cut baseline: 2 drops already accounted. */
    c->rec.last_cut_capture_drops = 2u;
    FR_IDF.camera_frames_dropped = 5u; /* shutdown clip adds 3 */
    w_prime_segment(c, "0123456789abcdef0123456789abcdef-00000001");
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          hooks.segment_close(hooks.close_ctx,
                                              VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_UINT8(1u, c->seg.final_q_len);
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT64(3u, c->rec.pending[c->rec.pending_head].drops);
    TEST_ASSERT_EQUAL_STRING("0123456789abcdef0123456789abcdef-00000001",
                             c->rec.pending[c->rec.pending_head].clip_id);
    TEST_ASSERT_EQUAL_UINT64(5u, c->rec.last_cut_capture_drops);
    /* First publish_drain attempt fails (catalog uninitialized);
     * the entry is retained, not duplicated, on retry. */
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, hooks.publish_drain(hooks.drain_ctx));
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.pending_len);
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, hooks.publish_drain(hooks.drain_ctx));
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.pending_len);
    idf_down();
}

void test_rec_idf_w2_storage_full_recovery_reinits_camera(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    /* Supervisor recovered SUP_STORAGE_FULL -> SUP_RECORDING via
     * segment_begin, but the recoverable stop shut the camera
     * fully down: init must run before start. */
    c->sup.state = SUP_RECORDING;
    c->sup.mounted = 1u;
    c->sup.segment_ready = 1u;
    c->sup.writer_active = 1u;
    c->sup.next_step = 12u;
    c->sup.recording = 1u;
    c->recording = 0u;
    c->camera_inited = 0u;
    c->camera_started = 0u;
    FR_IDF.camera_state = 0;
    c->have_view = 1u;
    memset(&c->view, 0, sizeof(c->view));
    c->view.profile.width = 640u;
    c->view.profile.height = 480u;
    c->view.profile.fps = 15u;
    c->view.profile.jpeg_quality = 42u;
    c->view.provisioned = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(1, FR_IDF.camera_init_once_calls);
    TEST_ASSERT_EQUAL_INT(1, FR_IDF.camera_start_calls);
    TEST_ASSERT_EQUAL_UINT8(1u, c->recording);
    TEST_ASSERT_EQUAL_UINT8(1u, c->camera_started);
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, c->sup.state);
    idf_down();
}

void test_rec_idf_w3_capture_stop_pending_retry(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    c->sup.state = SUP_RECORDING;
    c->sup.mounted = 1u;
    c->sup.segment_ready = 1u;
    c->sup.writer_active = 1u;
    c->sup.next_step = 12u;
    c->recording = 1u;
    c->camera_started = 1u;
    c->camera_inited = 1u;
    FR_IDF.camera_state = 2;
    fr_cap_mutex_set(c->capture_mutex);
    fr_cap_fail_next(3);
    /* Stop step 1: capture mutex times out, stop stays pending. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, ctx()->rec_probes.card_removed(
        ctx()->rec_probes.card_removed_ctx));
    TEST_ASSERT_EQUAL_UINT8(1u, c->camera_stop_pending);
    TEST_ASSERT_EQUAL_UINT8(1u, c->recording);
    TEST_ASSERT_EQUAL_UINT8(0u, c->recording_allowed);
    TEST_ASSERT_EQUAL_INT(0, FR_IDF.camera_shutdown_calls);
    fr_cap_fail_next(0);
    /* Step 2 (Writer top retry): shutdown lands cleanly. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT8(0u, c->camera_stop_pending);
    TEST_ASSERT_EQUAL_UINT8(0u, c->recording);
    TEST_ASSERT_TRUE(FR_IDF.camera_shutdown_calls >= 1);
    idf_down();
}

void test_rec_idf_w4_producer_only_allowed_flag(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    c->sup.state = SUP_RECORDING;
    c->recording = 1u;
    c->recording_allowed = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_producer_step(c));
    TEST_ASSERT_EQUAL_INT(0, FR_IDF.camera_step_calls);
    /* Plain recording byte now says 0, but the mutex-published
     * flag allows production: Producer must follow the flag. */
    c->recording = 0u;
    c->recording_allowed = 1u;
    c->cam.cap.queue_len = 0u;
    c->cam.cap.held_len = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_producer_step(c));
    TEST_ASSERT_EQUAL_INT(1, FR_IDF.camera_step_calls);
    idf_down();
}

void test_rec_idf_w5_snapshot_published_only(void)
{
    vdog_rec_telemetry_t tel;
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_UINT8(1u, c->published_valid);
    /* Live recorder state must not leak into a snapshot. */
    c->rec.tel.pool_waits = 99u;
    c->shared_pool_waits = 7u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_snapshot(&tel));
    TEST_ASSERT_EQUAL_UINT64(7u, tel.pool_waits);
    idf_down();
}

void test_rec_idf_w6_boot_err_retained(void)
{
    vdog_rec_telemetry_t tel;
    idf_up();
    sup_idf_reset();
    nvs_stub_reset();
    nvs_stub_put("act", "garbage-not-a-settings-record");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(ctx()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_snapshot(&tel));
    TEST_ASSERT_EQUAL_UINT8(SUP_FAULT, tel.sup_state);
    TEST_ASSERT_EQUAL_UINT8(VDOG_SUP_FAULT_BOOT_INIT, tel.sup_fault);
    TEST_ASSERT_EQUAL_INT32(-161, tel.last_boot_err);
    /* A later publish never clobbers the retained error with 0. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(ctx()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_snapshot(&tel));
    TEST_ASSERT_EQUAL_INT32(-161, tel.last_boot_err);
    nvs_stub_reset();
    idf_down();
}

void test_rec_idf_w7_fault_cumulative_monotonic(void)
{
    vdog_rec_telemetry_t tel;
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    c->sup.state = SUP_FAULT;
    c->sup.fault_code = VDOG_SUP_FAULT_BOOT_INIT;
    c->sup.metrics.faults_latched = 1u;
    fr_sem_fail_next(64); /* skip this publication entirely */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    fr_sem_fail_next(0);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_snapshot(&tel));
    TEST_ASSERT_TRUE(tel.fault_latches >= 1u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_snapshot(&tel));
    TEST_ASSERT_TRUE(tel.fault_latches >= 1u);
    idf_down();
}

void test_rec_idf_w8_task_entry_points_wdt(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    int resets_before;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_TRUE(FR_IDF.last_fn[0] != NULL);
    TEST_ASSERT_TRUE(FR_IDF.last_fn[1] != NULL);
    c->host_task_stop_after_one = 1u;
    resets_before = FR_IDF.wdt_reset_calls;
    ((void (*)(void *))FR_IDF.last_fn[0])(c);
    ((void (*)(void *))FR_IDF.last_fn[1])(c);
    c->host_task_stop_after_one = 0u;
    TEST_ASSERT_TRUE(FR_IDF.wdt_add_calls >= 2);
    TEST_ASSERT_TRUE(FR_IDF.wdt_reset_calls > resets_before);
    idf_down();
}

void test_rec_idf_w9_shutdown_via_command_queue(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    /* Boot first so the epoch baseline is set before any frame. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    /* Non-empty capture fixture: one queued frame. */
    v_init_capture(c);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&c->cam.cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(VDOG_REC_IDF_CMD_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, c->sup.state);
    TEST_ASSERT_EQUAL_UINT8(0u, c->recording);
    TEST_ASSERT_TRUE(FR_IDF.camera_shutdown_calls >= 1);
    /* The shutdown door drained the queued frame into
     * dropped_on_shutdown; Invariant 2 holds at quiescence. */
    TEST_ASSERT_EQUAL_UINT8(0u, c->cam.cap.queue_len);
    TEST_ASSERT_EQUAL_UINT64(1u, c->rec.tel.dropped_on_shutdown);
    TEST_ASSERT_EQUAL_UINT64(0u, c->rec.tel.in_flight);
    TEST_ASSERT_EQUAL_UINT64(c->rec.tel.enqueued,
        c->rec.tel.written + c->rec.tel.drop_on_flush +
            c->rec.tel.write_failed + c->rec.tel.dropped_no_headroom +
            c->rec.tel.dropped_on_shutdown + c->rec.tel.in_flight);
    idf_down();
}

/* Round 5 V-family (adapter) */
void test_rec_idf_v1_stop_commits_pending_release(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    vdog_capture_frame_t frame;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    v_init_capture(c);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&c->cam.cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&c->cam.cap, &frame));
    /* Release lock timed out in the pump: frame stranded with a
     * deferred NO_HEADROOM outcome; stop before any pump retry. */
    c->rec.pending_release = frame;
    c->rec.pending_release_valid = 1u;
    c->rec.pending_release_outcome = VDOG_REC_OUTCOME_NO_HEADROOM;
    c->rec.tel.enqueued = 1u;
    c->rec.tel.in_flight = 1u;
    /* rec_shutdown_capture returns 1 on success, 0 on mutex timeout. */
    TEST_ASSERT_EQUAL_INT(1, rec_shutdown_capture(c));
    TEST_ASSERT_EQUAL_UINT32(1u, v_release_calls);
    TEST_ASSERT_EQUAL_UINT8(0u, c->rec.pending_release_valid);
    TEST_ASSERT_EQUAL_UINT8(0u, c->rec.pending_release_outcome);
    TEST_ASSERT_EQUAL_UINT64(1u, c->rec.tel.dropped_no_headroom);
    TEST_ASSERT_EQUAL_UINT64(0u, c->rec.tel.in_flight);
    TEST_ASSERT_EQUAL_UINT64(0u, c->rec.tel.dropped_on_shutdown);
    TEST_ASSERT_EQUAL_UINT64(c->rec.tel.enqueued,
        c->rec.tel.written + c->rec.tel.drop_on_flush +
            c->rec.tel.write_failed + c->rec.tel.dropped_no_headroom +
            c->rec.tel.dropped_on_shutdown + c->rec.tel.in_flight);
    /* A second stop must not commit the outcome twice. */
    TEST_ASSERT_EQUAL_INT(1, rec_shutdown_capture(c));
    TEST_ASSERT_EQUAL_UINT64(1u, c->rec.tel.dropped_no_headroom);
    idf_down();
}

void test_rec_idf_v2_rebase_preserves_pending(void)
{
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    /* Dying epoch: 2 drops, cut clip A publishes delta 2. */
    c->rec.last_cut_capture_drops = 0u;
    FR_IDF.camera_frames_dropped = 2u;
    w_prime_segment(c, "0123456789abcdef0123456789abcdef-00000001");
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          hooks.segment_close(hooks.close_ctx,
                                              VDOG_SEG_CLOSE_STORAGE_FAULT));
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT64(2u, c->rec.pending[c->rec.pending_head].drops);
    TEST_ASSERT_EQUAL_UINT64(2u, c->rec.last_cut_capture_drops);
    /* Camera-only restart: writer_step pumps (SD unqualified, so
     * the pending entry is retained), then hk_cam_init rebases
     * before init_once. */
    c->sup.state = SUP_RECORDING;
    c->sup.mounted = 1u;
    c->sup.segment_ready = 1u;
    c->sup.writer_active = 1u;
    c->sup.next_step = 12u;
    c->sup.recording = 1u;
    c->recording = 0u;
    c->camera_inited = 0u;
    c->camera_started = 0u;
    FR_IDF.camera_state = 0;
    c->have_view = 1u;
    memset(&c->view, 0, sizeof(c->view));
    c->view.profile.width = 640u;
    c->view.profile.height = 480u;
    c->view.profile.fps = 15u;
    c->view.profile.jpeg_quality = 42u;
    c->view.provisioned = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT64(2u, c->rec.pending[c->rec.pending_head].drops);
    TEST_ASSERT_EQUAL_UINT64(0u, c->rec.last_cut_capture_drops);
    /* New epoch: 3 drops, clip B publishes 3, not 5 or 0. */
    FR_IDF.camera_frames_dropped = 3u;
    w_prime_segment(c, "0123456789abcdef0123456789abcdef-00000002");
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          hooks.segment_close(hooks.close_ctx,
                                              VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_UINT8(2u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT64(2u, c->rec.pending[c->rec.pending_head].drops);
    TEST_ASSERT_EQUAL_UINT64(3u,
        c->rec.pending[(c->rec.pending_head + 1u) %
                       VDOG_SEG_FINAL_Q_DEPTH].drops);
    TEST_ASSERT_EQUAL_UINT64(3u, c->rec.last_cut_capture_drops);
    idf_down();
}

void test_rec_idf_v3_shutdown_pending_drain_retry(void)
{
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    /* Real segments so the final records are publishable. Keep
     * the supervisor in SUP_RECORDING so writer_step does not
     * boot (which would re-init the pending ring). */
    c->sup.state = SUP_RECORDING;
    c->sup.mounted = 1u;
    c->sup.segment_ready = 1u;
    c->sup.writer_active = 0u;
    c->sup.next_step = 12u;
    c->sup.recording = 1u;
    static const uint8_t jpeg[] = {0xFF, 0xD8, 0xFF, 0xC0, 0x00, 0x11, 0x08,
        0x01, 0xE0, 0x02, 0x80, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01,
        0x03, 0x11, 0x01, 0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02,
        0x11, 0x03, 0x11, 0x00, 0x3F, 0x00, 0xAB, 0xFF, 0xD9};
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.sd_mount(hooks.sd_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.clock_init(hooks.clock_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.catalog_init(hooks.catalog_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.pruner_init(hooks.pruner_ctx));
    c->have_view = 1u;
    memset(&c->view, 0, sizeof(c->view));
    c->view.profile.width = 640u;
    c->view.profile.height = 480u;
    c->view.profile.fps = 15u;
    c->view.profile.jpeg_quality = 42u;
    c->view.provisioned = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_init(hooks.segment_ctx,
                        "0123456789abcdef0123456789abcdef"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_begin(hooks.begin_ctx));
    {
        uint8_t cut = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(&c->seg, jpeg,
                             sizeof(jpeg), 1000u, &cut));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_sync(&c->seg));
    }
    FR_IDF.camera_frames_dropped = 2u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          hooks.segment_close(hooks.close_ctx,
                                              VDOG_SEG_CLOSE_STORAGE_FAULT));
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT8(1u, c->seg.final_q_len);
    TEST_ASSERT_EQUAL_UINT64(2u, c->rec.pending[c->rec.pending_head].drops);
    /* Production shutdown door via the real command queue, with
     * file writes failing transiently on the first drain. */
    esp_sd_stub_f_write_rc = FR_DENIED;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(VDOG_REC_IDF_CMD_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT8(1u, c->seg.final_q_len);
    /* Transient failure cleared: the next Writer step retries
     * and publishes clip A (2 drops). */
    esp_sd_stub_f_write_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT8(0u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT8(0u, c->seg.final_q_len);
    /* Clip B (3 more drops) then publishes on a later step too. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_begin(hooks.begin_ctx));
    {
        uint8_t cut = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(&c->seg, jpeg,
                             sizeof(jpeg), 2000u, &cut));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_sync(&c->seg));
    }
    FR_IDF.camera_frames_dropped = 5u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          hooks.segment_close(hooks.close_ctx,
                                              VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT8(1u, c->seg.final_q_len);
    TEST_ASSERT_EQUAL_UINT64(3u, c->rec.pending[c->rec.pending_head].drops);
    /* The 12-entry fake file table is full after two clips; drop
     * B's active.json (publish tolerates its absence) to free a
     * slot for the rename. */
    {
        char act[VDOG_SD_PATH_MAX + 1u];
        strcpy(act, "/vdog/v1/clips/");
        strcat(act, c->seg.final_q[c->seg.final_q_head].clip_id);
        strcat(act, "/active.json");
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(&c->sd_idf.core, act));
        /* Free another slot for the journal append: drop A's
         * already-published payload file. */
        strcpy(act, "/vdog/v1/clips/0123456789abcdef0123456789abcdef-00000000/video.mjpg");
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(&c->sd_idf.core, act));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT8(0u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT8(0u, c->seg.final_q_len);
    idf_down();
}

#else
void test_rec_idf_m1_hook_binding(void) {}
void test_rec_idf_m2_pinned_priorities(void) {}
void test_rec_idf_m3_cmd_queue_bounded(void) {}
void test_rec_idf_m4_heartbeat_feed(void) {}
void test_rec_idf_m6_query_storage_polarity(void) {}
void test_rec_idf_m7_sd_mount_unmount_first(void) {}
void test_rec_idf_m8_pruner_set_active_run(void) {}
void test_rec_idf_m9_pool_saturation_no_deadlock(void) {}
void test_rec_idf_m10_prefix_and_init_once(void) {}
void test_rec_idf_m11_query_recording_salvage(void) {}
void test_rec_idf_m12_device_id_profile_quality(void) {}
void test_rec_idf_r1_jpeg_resolution(void) {}
void test_rec_idf_r2_producer_saturation(void) {}
void test_rec_idf_r3_producer_step_ok(void) {}
void test_rec_idf_r4_writer_start_gated(void) {}
void test_rec_idf_r5_nvs_failure_snapshot(void) {}
void test_rec_idf_r6_salvage_preserve(void) {}
void test_rec_idf_r7_publish_drain_empty_state(void) {}
void test_rec_idf_r8_writer_pruner_pending(void) {}
void test_rec_idf_q1_writer_lost_recording_stops_not_shutdown(void) {}
void test_rec_idf_q2_writer_camera_start_failure_faults(void) {}
void test_rec_idf_q3_producer_blocks_on_notify(void) {}
void test_rec_idf_q4_start_producer_failure_rolls_back(void) {}
void test_rec_idf_q5_on_fault_no_card_sequence(void) {}
void test_rec_idf_q6_on_fault_pruner_no_evictable_only(void) {}
void test_rec_idf_z1_camera_recoverable_stop_restarts(void) {}
void test_rec_idf_z2_telemetry_fail_closed(void) {}
void test_rec_idf_z3_startup_snapshot_boot_init_fields(void) {}
void test_rec_idf_z4_writer_publishes_sup_state(void) {}
void test_rec_idf_w1_shutdown_close_enqueues_pending(void) {}
void test_rec_idf_w2_storage_full_recovery_reinits_camera(void) {}
void test_rec_idf_w3_capture_stop_pending_retry(void) {}
void test_rec_idf_w4_producer_only_allowed_flag(void) {}
void test_rec_idf_w5_snapshot_published_only(void) {}
void test_rec_idf_w6_boot_err_retained(void) {}
void test_rec_idf_w7_fault_cumulative_monotonic(void) {}
void test_rec_idf_w8_task_entry_points_wdt(void) {}
void test_rec_idf_w9_shutdown_via_command_queue(void) {}
void test_rec_idf_v1_stop_commits_pending_release(void) {}
void test_rec_idf_v2_rebase_preserves_pending(void) {}
void test_rec_idf_v3_shutdown_pending_drain_retry(void) {}
#endif
