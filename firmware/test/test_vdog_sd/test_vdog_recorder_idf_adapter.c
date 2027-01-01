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
    /* Mounted: vdog_sd_capacity()==1 -> VDOG_OK, both polarities. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(ctx(), &hooks));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.sd_mount(hooks.sd_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          hooks.query_storage(hooks.storage_ctx, &cap));
    idf_down();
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
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.sd_mount(hooks.sd_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.catalog_init(hooks.catalog_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.pruner_init(hooks.pruner_ctx));
    /* A-11: drive the real recorder flag (not the removed
     * ctx-only field) and prove a pruner pass actually ran:
     * the report sentinel must be replaced by the pass's own
     * status and the pending flag cleared. */
    c->sup.state = SUP_STORAGE_FAULT; /* no sup_boot / camera start */
    memset(&c->pruner_report, 0xA5, sizeof(c->pruner_report));
    c->rec.pruner_pending = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT8(0u, c->rec.pruner_pending);
    TEST_ASSERT_NOT_EQUAL(0xA5A5A5A5, (unsigned)c->pruner_report.state);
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
    /* B-01: schedule the Writer up to the startup barrier so it
     * subscribes to the TWDT before Producer creation fails. */
    FR_IDF.run_task_on_create = 1;
    ctx()->host_task_stop_after_one = 1u;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_TRUE(FR_IDF.wdt_add_calls >= 1);
    TEST_ASSERT_EQUAL_INT(1, FR_IDF.wdt_delete_calls);
    TEST_ASSERT_EQUAL_INT(1, FR_IDF.task_delete_calls);
    TEST_ASSERT_TRUE(FR_IDF.wdt_delete_seq < FR_IDF.task_delete_seq);
    TEST_ASSERT_EQUAL_PTR(FR_IDF.created_handle[0],
                          FR_IDF.last_wdt_deleted);
    TEST_ASSERT_EQUAL_PTR(FR_IDF.created_handle[0],
                          FR_IDF.last_deleted_task);
    TEST_ASSERT_NULL(ctx()->writer_task);
    TEST_ASSERT_NULL(ctx()->producer_task);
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
     * the pending entry is retained), then hk_cam_init folds the
     * pre-init snapshot after init_once succeeds. */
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

/* Round 6: verify a published manifest on the fake filesystem
 * carries the exact clip_id and dropped_frames total. */
static void check_published_manifest(const char *clip_id,
                                     uint64_t expected_drops)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    char id_needle[128];
    static const char drop_key[] = "\"dropped_frames\":";
    const fsd_file_t *f;
    size_t i, j, id_len, key_len;
    snprintf(path, sizeof(path), "/vdog/v1/clips/%s/manifest.json", clip_id);
    f = fake_sd_find_file(path);
    TEST_ASSERT_NOT_NULL(f);
    snprintf(id_needle, sizeof(id_needle), "\"clip_id\":\"%s\"", clip_id);
    id_len = strlen(id_needle);
    key_len = sizeof(drop_key) - 1u;
    {
        int found_id = 0, found_drop = 0;
        for (i = 0u; i + id_len <= (size_t)f->size && !found_id; ++i) {
            if (memcmp(f->data + i, id_needle, id_len) == 0) { found_id = 1; }
        }
        /* Parse the exact integer after "dropped_frames": — a prefix
         * substring would accept 20/30 when asserting 2/3. The parsed
         * value must equal expected_drops and the character after the
         * digits must be a delimiter, never another digit. */
        for (j = 0u; j + key_len <= (size_t)f->size && !found_drop; ++j) {
            size_t p;
            uint64_t val = 0u;
            int any_digit = 0;
            if (memcmp(f->data + j, drop_key, key_len) != 0) {
                continue;
            }
            p = j + key_len;
            while (p < (size_t)f->size && f->data[p] >= '0' &&
                   f->data[p] <= '9') {
                val = val * 10u + (uint64_t)(f->data[p] - '0');
                any_digit = 1;
                p++;
            }
            if (any_digit && val == expected_drops && p < (size_t)f->size &&
                (f->data[p] == ',' || f->data[p] == '}' ||
                 f->data[p] == ' ' || f->data[p] == '\t' ||
                 f->data[p] == '\n' || f->data[p] == '\r')) {
                found_drop = 1;
            }
        }
        TEST_ASSERT_TRUE(found_id);
        TEST_ASSERT_TRUE(found_drop);
    }
}

void test_rec_idf_v3_shutdown_pending_drain_retry(void)
{
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    char clip_a[VDOG_SEG_ID_CHARS + 1u];
    char clip_b[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    /* Real segments, writer_active so the real shutdown-close
     * hook closes clip B during shutdown. Keep the supervisor
     * in SUP_RECORDING so writer_step does not boot. */
    c->sup.state = SUP_RECORDING;
    c->sup.mounted = 1u;
    c->sup.segment_ready = 1u;
    c->sup.writer_active = 1u;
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
    /* Clip A: closed, pending (2 drops). */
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
    strcpy(clip_a, c->seg.final_q[c->seg.final_q_head].clip_id);
    /* Clip B: actively open (3 more drops) at shutdown, NOT
     * pre-closed and NOT created after shutdown. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_begin(hooks.begin_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_current_id(&c->seg, clip_b, dir));
    {
        uint8_t cut = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(&c->seg, jpeg,
                             sizeof(jpeg), 2000u, &cut));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_sync(&c->seg));
    }
    FR_IDF.camera_frames_dropped = 5u;
    /* Production shutdown command via the real queue, with file
     * writes failing transiently on the first shutdown
     * publication attempt. The shutdown-close hook closes B
     * (delta 3); the first drain attempt (A) is denied. */
    esp_sd_stub_f_write_rc = FR_DENIED;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(VDOG_REC_IDF_CMD_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT8(2u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT8(2u, c->seg.final_q_len);
    TEST_ASSERT_EQUAL_UINT64(2u, c->rec.pending[c->rec.pending_head].drops);
    TEST_ASSERT_EQUAL_STRING(clip_a,
        c->rec.pending[c->rec.pending_head].clip_id);
    TEST_ASSERT_EQUAL_UINT64(3u,
        c->rec.pending[(c->rec.pending_head + 1u) %
                       VDOG_SEG_FINAL_Q_DEPTH].drops);
    TEST_ASSERT_EQUAL_STRING(clip_b,
        c->rec.pending[(c->rec.pending_head + 1u) %
                       VDOG_SEG_FINAL_Q_DEPTH].clip_id);
    /* Transient failure cleared: subsequent Writer steps retry
     * and publish BOTH clips. */
    esp_sd_stub_f_write_rc = 0;
    /* The 12-entry fake file table is full with both clips
     * unpublished; publish tolerates absent active.json, so
     * drop both before the retry frees slots for manifests. */
    {
        char act[VDOG_SD_PATH_MAX + 1u];
        snprintf(act, sizeof(act), "/vdog/v1/clips/%s/active.json", clip_a);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(&c->sd_idf.core, act));
        snprintf(act, sizeof(act), "/vdog/v1/clips/%s/active.json", clip_b);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(&c->sd_idf.core, act));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    /* First retry publishes A; B is retained because the fake
     * table has no free slot for its manifest rename. Free A's
     * published media files (manifest + journal remain) and
     * the next Writer step publishes B. */
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT8(1u, c->seg.final_q_len);
    {
        char act[VDOG_SD_PATH_MAX + 1u];
        snprintf(act, sizeof(act), "/vdog/v1/clips/%s/video.mjpg", clip_a);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(&c->sd_idf.core, act));
        snprintf(act, sizeof(act), "/vdog/v1/clips/%s/frames.jsonl", clip_a);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(&c->sd_idf.core, act));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT8(0u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT8(0u, c->seg.final_q_len);
    check_published_manifest(clip_a, 2u);
    check_published_manifest(clip_b, 3u);
    idf_down();
}

/* Round 6 X-family (adapter) */
void test_rec_idf_x1_stop_folds_retained_pending_release(void)
{
    /* Real Writer-step repro: a RETAINED append stranded with
     * pending_release_valid (written withheld, in_flight==1).
     * The pump release retry times out on the capture mutex;
     * the post-pump recoverable stop succeeds and commits
     * through vdog_rec_commit_pending_release(), folding the
     * withheld write so the FIRST post-stop published snapshot
     * already reads enqueued==1, written==1, in_flight==0. */
    vdog_recorder_idf_ctx_t *c = ctx();
    vdog_capture_frame_t frame;
    vdog_rec_telemetry_t tel;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    v_init_capture(c);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&c->cam.cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&c->cam.cap, &frame));
    TEST_ASSERT_EQUAL_UINT8(1u, c->cam.cap.held_len);
    c->rec.pending_release = frame;
    c->rec.pending_release_valid = 1u;
    c->rec.pending_release_outcome = VDOG_REC_OUTCOME_RETAINED;
    c->rec.tel.enqueued = 1u;
    c->rec.tel.written = 0u;
    c->rec.tel.in_flight = 1u;
    c->recording = 1u;
    c->camera_started = 1u;
    c->sup.state = SUP_CAM_FAULT; /* post-pump recoverable stop */
    fr_cap_mutex_set(c->capture_mutex);
    fr_cap_fail_next(3); /* one pump release-retry take times out */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT8(0u, c->rec.pending_release_valid);
    TEST_ASSERT_EQUAL_UINT8(0u, c->rec.pending_release_outcome);
    TEST_ASSERT_EQUAL_UINT32(1u, v_release_calls);
    TEST_ASSERT_EQUAL_UINT8(0u, c->cam.cap.held_len);
    TEST_ASSERT_EQUAL_UINT8(0u, c->cam.cap.queue_len);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_snapshot(&tel));
    TEST_ASSERT_EQUAL_UINT64(1u, tel.enqueued);
    TEST_ASSERT_EQUAL_UINT64(1u, tel.written);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.in_flight);
    TEST_ASSERT_EQUAL_UINT64(1u, tel.sync_durability_errors);
    TEST_ASSERT_EQUAL_UINT64(tel.enqueued,
        tel.written + tel.drop_on_flush + tel.write_failed +
            tel.dropped_no_headroom + tel.dropped_on_shutdown +
            tel.in_flight);
    idf_down();
}

/* Round 9/10 BLOCKER (adapter, T-R-R94): a REAL initialized
 * segment rejects a timestamp-tie frame through the production
 * pump, stranding WRITER_DROP. Both the initial release take and
 * the end-of-pump capture-metrics refresh time out, so the
 * published enqueued stays stale; the pump-retry release and its
 * metrics refresh time out again; only then does the recoverable
 * stop door commit (folding drop_on_flush) and fold the final
 * capture metrics under the held capture_mutex, so the FIRST
 * post-stop published snapshot already reads enqueued==2,
 * written==1, drop_on_flush==1, in_flight==0, held==0 with the
 * production invariant checker at 0, and a subsequent Writer-step
 * refresh recomputes the same absolute segment metrics with no
 * double-count. */
static void r94_idf_check(vdog_recorder_idf_ctx_t *c)
{
    vdog_rec_telemetry_t tel;
    vdog_capture_metrics_t cm;
    vdog_segment_metrics_t sm;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_snapshot(&tel));
    TEST_ASSERT_EQUAL_UINT64(2u, tel.enqueued);
    TEST_ASSERT_EQUAL_UINT64(2u, tel.produced);
    TEST_ASSERT_EQUAL_UINT64(1u, tel.written);
    TEST_ASSERT_EQUAL_UINT64(1u, tel.drop_on_flush);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.in_flight);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.drop_on_enqueue);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.alloc_failed);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.frames_invalid);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.sync_durability_errors);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.write_failed);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.dropped_no_headroom);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.dropped_on_shutdown);
    TEST_ASSERT_EQUAL_UINT64(tel.enqueued,
        tel.written + tel.drop_on_flush + tel.write_failed +
            tel.dropped_no_headroom + tel.dropped_on_shutdown +
            tel.in_flight);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(&c->cam.cap, &cm));
    TEST_ASSERT_EQUAL_UINT64(2u, cm.frames_accepted);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&c->seg, &sm));
    TEST_ASSERT_EQUAL_UINT64(1u, sm.frames_retained);
    TEST_ASSERT_EQUAL_UINT64(1u, sm.frames_dropped_ts);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_rec_check_invariants(&cm, &sm, &tel));
    TEST_ASSERT_EQUAL_UINT8(0u, c->cam.cap.held_len);
    TEST_ASSERT_EQUAL_UINT8(0u, c->cam.cap.queue_len);
}

void test_rec_idf_r9_writer_drop_stop_folds(void)
{
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    c->sup.state = SUP_RECORDING;
    c->sup.mounted = 1u;
    c->sup.segment_ready = 1u;
    c->sup.writer_active = 1u;
    c->sup.next_step = 12u;
    c->sup.recording = 1u;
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
    v_init_capture(c);
    /* Real segment init (epoch_reset inside) + begin. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_init(hooks.segment_ctx,
                        "0123456789abcdef0123456789abcdef"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_begin(hooks.begin_ctx));
    c->recording = 1u;
    c->camera_started = 1u;
    /* Frame 1 (t_us=1000): retained through the pump, anchoring
     * the segment timestamp. */
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&c->cam.cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    {
        vdog_rec_telemetry_t tel;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_recorder_idf_snapshot(&tel));
        TEST_ASSERT_EQUAL_UINT64(1u, tel.enqueued);
        TEST_ASSERT_EQUAL_UINT64(1u, tel.written);
        TEST_ASSERT_EQUAL_UINT64(0u, tel.in_flight);
    }
    /* Frame 2 (t_us=2000): prime the capture queue white-box,
     * bypassing capture's own tie gate (as the core R91 fixture
     * primes its segment anchor), and advance the real segment's
     * anchor to 2000 so the production pump's append is rejected
     * by the segment as a timestamp tie. Let the pop take
     * succeed, then fail the release take AND the end-of-pump
     * metrics refresh take (3 attempts each). The drop is
     * stranded; enqueued stays stale at 1 because no metrics
     * read landed. */
    c->cam.cap.slots[0].data = v_jpeg;
    c->cam.cap.slots[0].len = sizeof(v_jpeg);
    c->cam.cap.slots[0].t_us = 2000u;
    c->cam.cap.slots[0].token = (void *)(uintptr_t)0x51u;
    c->cam.cap.slots[0].serial = 0u;
    c->cam.cap.queue_len = 1u;
    c->cam.cap.m.frames_accepted = 2u;
    c->cam.cap.m.retained_frames = 2u;
    c->cam.cap.m.last_retained_t_us = 2000u;
    c->seg.last_abs_t_us = 2000u;
    c->seg.have_ts = 1u;
    fr_cap_mutex_set(c->capture_mutex);
    fr_cap_fail_delay(1);
    fr_cap_fail_next(6);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.pending_release_valid);
    TEST_ASSERT_EQUAL_UINT8(VDOG_REC_OUTCOME_WRITER_DROP,
                            c->rec.pending_release_outcome);
    TEST_ASSERT_EQUAL_UINT8(1u, c->cam.cap.held_len);
    {
        vdog_rec_telemetry_t tel;
        vdog_segment_metrics_t sm;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_recorder_idf_snapshot(&tel));
        TEST_ASSERT_EQUAL_UINT64(1u, tel.enqueued); /* stale, pre-fold */
        TEST_ASSERT_EQUAL_UINT64(1u, tel.written);
        TEST_ASSERT_EQUAL_UINT64(0u, tel.drop_on_flush);
        TEST_ASSERT_EQUAL_UINT64(1u, tel.in_flight);
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_metrics(&c->seg, &sm));
        TEST_ASSERT_EQUAL_UINT64(1u, sm.frames_dropped_ts);
    }
    /* Recoverable stop: the pump-retry release take and its
     * metrics refresh time out again (3+3), then the stop door
     * takes the mutex, commits, and folds final capture metrics
     * before publishing. */
    c->sup.state = SUP_CAM_FAULT;
    c->sup.mounted = 0u; /* no camera-recovery hook during the stop */
    fr_cap_fail_next(6);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT8(0u, c->rec.pending_release_valid);
    TEST_ASSERT_EQUAL_UINT8(0u, c->rec.pending_release_outcome);
    TEST_ASSERT_EQUAL_UINT8(0u, c->recording);
    r94_idf_check(c); /* first post-stop publication */
    /* Subsequent Writer-step refresh: the real absolute
     * segment-metrics recompute keeps drop_on_flush at 1. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    r94_idf_check(c);
    idf_down();
}

/* Round 11 R111: pre-reset VDOG_ERR_CAMERA_OWNED refusal. */
static void r11_owned_check(vdog_recorder_idf_ctx_t *c,
                            uint64_t exp_enqueued, uint64_t exp_written,
                            uint64_t exp_accepted)
{
    vdog_rec_telemetry_t tel;
    vdog_capture_metrics_t cm;
    vdog_segment_metrics_t sm;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_snapshot(&tel));
    TEST_ASSERT_EQUAL_UINT64(exp_enqueued, tel.enqueued);
    TEST_ASSERT_EQUAL_UINT64(exp_enqueued, tel.produced);
    TEST_ASSERT_EQUAL_UINT64(exp_written, tel.written);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.drop_on_flush);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.in_flight);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.drop_on_enqueue);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.alloc_failed);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.frames_invalid);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.write_failed);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.dropped_no_headroom);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.dropped_on_shutdown);
    TEST_ASSERT_EQUAL_UINT64(0u, tel.queue_depth);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(&c->cam.cap, &cm));
    TEST_ASSERT_EQUAL_UINT64(exp_accepted, cm.frames_accepted);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&c->seg, &sm));
    TEST_ASSERT_EQUAL_UINT64(exp_written, sm.frames_retained);
    TEST_ASSERT_EQUAL_UINT64(0u, sm.frames_dropped_ts);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_rec_check_invariants(&cm, &sm, &tel));
    TEST_ASSERT_EQUAL_UINT8(0u, c->cam.cap.held_len);
    TEST_ASSERT_EQUAL_UINT8(0u, c->cam.cap.queue_len);
}

void test_rec_idf_r11_camera_owned_refusal_no_rebase(void)
{
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    c->sup.state = SUP_RECORDING;
    c->sup.mounted = 1u;
    c->sup.segment_ready = 1u;
    c->sup.writer_active = 1u;
    c->sup.next_step = 12u;
    c->sup.recording = 1u;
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
    v_init_capture(c);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_init(hooks.segment_ctx,
                        "0123456789abcdef0123456789abcdef"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_begin(hooks.begin_ctx));
    c->recording = 0u;
    c->camera_started = 0u;
    c->camera_inited = 0u;
    FR_IDF.camera_state = 2; /* started: init_once refuses OWNED */
    /* One accepted frame in the live epoch, written by the pump
     * in the same Writer step that then refuses the re-init. */
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&c->cam.cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(1, FR_IDF.camera_init_once_calls);
    TEST_ASSERT_EQUAL_INT(0, FR_IDF.camera_start_calls);
    TEST_ASSERT_EQUAL_UINT8(0u, c->camera_inited);
    TEST_ASSERT_EQUAL_UINT64(0u, c->rec.cum_enqueued);
    TEST_ASSERT_EQUAL_UINT64(0u, c->rec.cap_base_enqueued);
    TEST_ASSERT_EQUAL_UINT8(0u, c->rec.cap_rebased);
    r11_owned_check(c, 1u, 1u, 1u); /* first post-refusal publication */
    /* A further refresh must still count the surviving frame once:
     * the old unconditional rebase gave enqueued==2 here. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    r11_owned_check(c, 1u, 1u, 1u);
    /* Normal recovery: ownership released, init succeeds and the
     * pre-init snapshot folds exactly once into cum_enqueued. */
    c->sup.state = SUP_RECORDING;
    c->sup.mounted = 1u;
    c->sup.segment_ready = 1u;
    c->sup.writer_active = 1u;
    c->sup.next_step = 12u;
    c->sup.recording = 1u;
    c->recording = 0u;
    c->camera_started = 0u;
    c->camera_inited = 0u;
    FR_IDF.camera_state = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT8(1u, c->recording);
    TEST_ASSERT_EQUAL_UINT8(1u, c->camera_inited);
    TEST_ASSERT_EQUAL_UINT64(1u, c->rec.cum_enqueued);
    TEST_ASSERT_EQUAL_UINT64(0u, c->rec.cap_base_enqueued);
    TEST_ASSERT_EQUAL_UINT8(0u, c->rec.cap_rebased);
    /* Simulate the real init_once capture restart (the fake does
     * not reset c->cam.cap), then prime one new-epoch frame. */
    {
        vdog_sensor_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.profile = VDOG_SENSOR_PROFILE_VGA;
        cfg.expected_kind = VDOG_SENSOR_KIND_OV5640;
        cfg.nominal_fps = 15u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_init(&c->cam.cap,
                                                         &v_driver, NULL,
                                                         &cfg, 1u));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_start(&c->cam.cap));
    }
    c->cam.cap.slots[0].data = v_jpeg;
    c->cam.cap.slots[0].len = sizeof(v_jpeg);
    c->cam.cap.slots[0].t_us = 2000u;
    c->cam.cap.slots[0].token = (void *)(uintptr_t)0x51u;
    c->cam.cap.slots[0].serial = 0u;
    c->cam.cap.queue_len = 1u;
    c->cam.cap.m.frames_accepted = 1u;
    c->cam.cap.m.retained_frames = 1u;
    c->cam.cap.m.last_retained_t_us = 2000u;
    /* The first clip may have finalized on an intermediate refresh;
     * re-begin (production's re-begin door) if it is not ACTIVE. */
    if (vdog_segment_state(&c->seg) != VDOG_SEGMENT_ACTIVE) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_begin(hooks.begin_ctx));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    r11_owned_check(c, 2u, 2u, 1u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    r11_owned_check(c, 2u, 2u, 1u);
    idf_down();
}

void test_rec_idf_r11_duplicate_card_inserted_preserves_recording(void)
{
    int init_calls;
    int start_calls;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    ctx()->sup.state = SUP_RECORDING;
    ctx()->sup.mounted = 1u;
    ctx()->sup.segment_ready = 1u;
    ctx()->sup.writer_active = 1u;
    ctx()->sup.next_step = 12u;
    ctx()->sup.recording = 1u;
    ctx()->recording = 1u;
    ctx()->recording_allowed = 1u;
    ctx()->camera_started = 1u;
    ctx()->camera_inited = 1u;
    ctx()->salvage_initialized = 1u;
    FR_IDF.camera_state = 2; /* already running */
    init_calls = FR_IDF.camera_init_once_calls;
    start_calls = FR_IDF.camera_start_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_command(
        VDOG_REC_IDF_CMD_CARD_INSERTED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(ctx()));
    /* Supervisor refused (RECORDING, not STORAGE_FAULT/FULL):
     * recording and salvage state survive, and the Writer never
     * attempts to re-init or re-start the running camera. */
    TEST_ASSERT_EQUAL_UINT8(1u, ctx()->recording);
    TEST_ASSERT_EQUAL_UINT8(1u, ctx()->salvage_initialized);
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, ctx()->sup.state);
    TEST_ASSERT_EQUAL_INT(init_calls, FR_IDF.camera_init_once_calls);
    TEST_ASSERT_EQUAL_INT(start_calls, FR_IDF.camera_start_calls);
    TEST_ASSERT_EQUAL_INT(0, FR_IDF.camera_shutdown_calls);
    idf_down();
}

void test_rec_idf_x3_carry_consumed_on_close_and_unresolved(void)
{
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    /* (a) Explicit close with 2 carried + 3 new -> records 5. */
    c->rec.last_cut_capture_drops = 0u;
    c->rec.carried_capture_drops = 2u;
    FR_IDF.camera_frames_dropped = 3u;
    w_prime_segment(c, "0123456789abcdef0123456789abcdef-00000001");
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          hooks.segment_close(hooks.close_ctx,
                                              VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT64(5u, c->rec.pending[c->rec.pending_head].drops);
    TEST_ASSERT_EQUAL_UINT64(3u, c->rec.last_cut_capture_drops);
    TEST_ASSERT_EQUAL_UINT64(0u, c->rec.carried_capture_drops);
    /* (b) Unresolved-drain resolution consumes the carry once
     * through the same helper: 2 carried + 3 new -> 5, even
     * though the drain itself then fails (catalog uninit). */
    c->rec.pending[c->rec.pending_head].drops = 0u;
    c->rec.pending[c->rec.pending_head].drop_delta_resolved = 0u;
    c->rec.last_cut_capture_drops = 0u;
    c->rec.carried_capture_drops = 2u;
    FR_IDF.camera_frames_dropped = 3u;
    c->rec.pub_attempts_this_iter = 0u;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, hooks.publish_drain(hooks.drain_ctx));
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT64(5u, c->rec.pending[c->rec.pending_head].drops);
    TEST_ASSERT_EQUAL_UINT8(1u,
        c->rec.pending[c->rec.pending_head].drop_delta_resolved);
    TEST_ASSERT_EQUAL_UINT64(3u, c->rec.last_cut_capture_drops);
    TEST_ASSERT_EQUAL_UINT64(0u, c->rec.carried_capture_drops);
    idf_down();
}

void test_rec_idf_x4_pump_drains_two_within_single_charge(void)
{
    /* Round 7 Item 5 (Round 6 B4): BOTH eligible records publish
     * in ONE Writer step, with exactly 2 real drain calls
     * (tel.pump_drain_calls == 2) and the shared counter reading
     * exactly 2 (one charge per real drain attempt), never 3+.
     * Restoring the old double-charge defers B and fails this
     * test on queues-empty / counter assertions. */
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    char clip_a[VDOG_SEG_ID_CHARS + 1u];
    char clip_b[VDOG_SEG_ID_CHARS + 1u];
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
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
    FR_IDF.camera_frames_dropped = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          hooks.segment_close(hooks.close_ctx,
                                              VDOG_SEG_CLOSE_STORAGE_FAULT));
    strcpy(clip_a, c->seg.final_q[c->seg.final_q_head].clip_id);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.segment_begin(hooks.begin_ctx));
    {
        uint8_t cut = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(&c->seg, jpeg,
                             sizeof(jpeg), 2000u, &cut));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_sync(&c->seg));
    }
    FR_IDF.camera_frames_dropped = 3u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          hooks.segment_close(hooks.close_ctx,
                                              VDOG_SEG_CLOSE_SHUTDOWN));
    strcpy(clip_b, c->seg.final_q[(c->seg.final_q_head + 1u) %
                                   VDOG_SEG_FINAL_Q_DEPTH].clip_id);
    TEST_ASSERT_EQUAL_UINT8(2u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT8(2u, c->seg.final_q_len);
    /* Free fake-table slots before the single Writer step: both
     * active.json files (publish tolerates their absence), plus the
     * parent "/vdog" directory entry. Publish stats only clip
     * directories and renames inside them; it never consults parent
     * directory entries, so reclaiming that one host-fake slot is
     * inert for the production behavior under test and leaves room
     * for both manifest renames inside the 12-entry table. */
    {
        char act[VDOG_SD_PATH_MAX + 1u];
        snprintf(act, sizeof(act), "/vdog/v1/clips/%s/active.json", clip_a);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(&c->sd_idf.core, act));
        snprintf(act, sizeof(act), "/vdog/v1/clips/%s/active.json", clip_b);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(&c->sd_idf.core, act));
        /* Reclaim the "/vdog" parent-directory slot directly in the
         * host fake table (fsd_remove_entry refuses non-empty dirs,
         * and publish never consults parent entries). */
        {
            int di, found = 0;
            for (di = 0; di < (int)FAKE_SD_MAX_FILES; ++di) {
                if (FAKE_SD.files[di].exists && FAKE_SD.files[di].is_dir &&
                    strcmp(FAKE_SD.files[di].name, "/vdog") == 0) {
                    memset(&FAKE_SD.files[di], 0,
                           sizeof(FAKE_SD.files[di]));
                    found = 1;
                }
            }
            TEST_ASSERT_TRUE(found);
        }
    }
    c->rec.pub_attempts_this_iter = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT8(0u, c->rec.pending_len);
    TEST_ASSERT_EQUAL_UINT8(0u, c->seg.final_q_len);
    TEST_ASSERT_EQUAL_UINT8(2u, c->rec.pub_attempts_this_iter);
    TEST_ASSERT_EQUAL_UINT64(2u, c->rec.tel.pump_drain_calls);
    check_published_manifest(clip_a, 1u);
    check_published_manifest(clip_b, 2u);
    idf_down();
}

void test_rec_idf_y1_sd_last_us_from_core_class(void)
{
    /* Round 7 Item 1: a 4,096-byte write in two 2,048-byte chunks
     * measures 3,000 us per chunk in the vdog_sd core (core t0,
     * driver sub-call, core t1 on the shared esp_timer), while the
     * driver sub-call alone is 1,000 us. The recorder view must
     * report the CORE write last_us (3,000), not the sub-call. */
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    static uint8_t payload[4096];
    uint32_t written = 0u;
    uint32_t i;
    vdog_sd_stats_t st;
    vdog_rec_sd_stats_view_t view;
    vdog_sd_handle_t *h;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.sd_mount(hooks.sd_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&c->sd_idf.core));
    FAKE_STEP_US = 1000u;
    for (i = 0u; i < sizeof(payload); ++i) {
        payload[i] = (uint8_t)i;
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&c->sd_idf.core,
        "/vdog/v1/y1.bin", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&c->sd_idf.core, h, payload,
                      (uint32_t)sizeof(payload), &written));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(payload), written);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&c->sd_idf.core, &st));
    TEST_ASSERT_EQUAL_UINT64(3000ull, st.write.last_us);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rec_sd_stats(c, &view));
    TEST_ASSERT_EQUAL_UINT32(2u, view.last_class);
    TEST_ASSERT_EQUAL_UINT64(3000ull, view.last_us[2]);
    TEST_ASSERT_EQUAL_UINT64(3000ull, view.last_us[view.last_class]);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&c->sd_idf.core, h));
    idf_down();
}

void test_rec_idf_y2_seek_failing_write_stamps_class(void)
{
    /* Round 7 Item 2: a successful sync followed by a seek-failing
     * write must stamp the WRITE class, so telemetry reports the
     * core write last_us (3,000) instead of the earlier sync
     * (300). The failing write never reaches f_write, so the
     * driver stamp is the only completion-order signal. */
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    static uint8_t payload[64];
    uint32_t written = 0u;
    uint32_t i;
    vdog_sd_stats_t st;
    vdog_rec_sd_stats_view_t view;
    vdog_sd_handle_t *h;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.sd_mount(hooks.sd_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&c->sd_idf.core));
    for (i = 0u; i < sizeof(payload); ++i) {
        payload[i] = (uint8_t)(i + 1u);
    }
    FAKE_STEP_US = 1000u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&c->sd_idf.core,
        "/vdog/v1/y2.bin", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&c->sd_idf.core, h, payload,
                      (uint32_t)sizeof(payload), &written));
    FAKE_STEP_US = 100u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_flush(&c->sd_idf.core, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&c->sd_idf.core, &st));
    TEST_ASSERT_EQUAL_UINT64(3000ull, st.write.last_us);
    TEST_ASSERT_EQUAL_UINT64(300ull, st.sync.last_us);
    esp_sd_stub_f_lseek_rc = FR_DENIED;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK,
        vdog_sd_write(&c->sd_idf.core, h, payload,
                      (uint32_t)sizeof(payload), &written));
    esp_sd_stub_f_lseek_rc = 0;
    FAKE_STEP_US = 1000u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rec_sd_stats(c, &view));
    TEST_ASSERT_EQUAL_UINT32(2u, view.last_class);
    TEST_ASSERT_EQUAL_UINT64(3000ull, view.last_us[2]);
    TEST_ASSERT_EQUAL_UINT64(300ull, view.last_us[3]);
    TEST_ASSERT_EQUAL_UINT64(3000ull, view.last_us[view.last_class]);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&c->sd_idf.core, h));
    idf_down();
}

void test_rec_idf_r8_mount_classification_stamps_mount(void)
{
    /* Round 8 MEDIUM: a completed sync (300 us) followed by a
     * corrupt remount rejected at raw classification must stamp
     * the mount class, so the view reports the core mount
     * last_us (1,000), not the earlier sync. */
    vdog_sup_hooks_t hooks;
    vdog_recorder_idf_ctx_t *c = ctx();
    vdog_sd_stats_t st;
    vdog_rec_sd_stats_view_t view;
    vdog_sd_handle_t *h;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.sd_mount(hooks.sd_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&c->sd_idf.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&c->sd_idf.core,
        "/vdog/v1/r8.bin", 1, 1, (h = fake_sd_hcell())));
    FAKE_STEP_US = 100u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_flush(&c->sd_idf.core, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&c->sd_idf.core, &st));
    TEST_ASSERT_EQUAL_UINT64(300ull, st.sync.last_us);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&c->sd_idf.core, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&c->sd_idf));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READY, vdog_sd_state(&c->sd_idf.core));
    FAKE_SD.lba0[510] = 0u;
    FAKE_SD.lba0[511] = 0u; /* no boot signature: corrupt at LBA 0 */
    FAKE_STEP_US = 500u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT,
                          vdog_sd_idf_mount(&c->sd_idf));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CORRUPT_FS,
                          vdog_sd_state(&c->sd_idf.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&c->sd_idf.core, &st));
    TEST_ASSERT_EQUAL_UINT64(1000ull, st.mount.last_us);
    TEST_ASSERT_EQUAL_UINT64(300ull, st.sync.last_us);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rec_sd_stats(c, &view));
    TEST_ASSERT_EQUAL_UINT32(0u, view.last_class);
    TEST_ASSERT_EQUAL_UINT64(1000ull, view.last_us[0]);
    TEST_ASSERT_EQUAL_UINT64(300ull, view.last_us[3]);
    TEST_ASSERT_EQUAL_UINT64(1000ull, view.last_us[view.last_class]);
    idf_down();
}

/* R1-01 (B-02 Writer-iteration double-grant): fake-clock salvage
 * through the real Writer step and recorder pump. Each scripted
 * pass consumes 4 s of fake time and returns BUDGET, so a second
 * grant in the same Writer iteration would leave an 8 s TWDT gap. */
static uint32_t r1_salvage_calls;
static uint64_t r1_salvage_entry_us[8];
static int r1_salvage_wdt_at_entry[8];
static int r1_salvage_script[8];

static int64_t r1_timer_us(void)
{
    return (int64_t)FR_IDF.wdt_clock_us;
}

static int r1_fake_salvage(void *ctx)
{
    uint32_t idx;
    (void)ctx;
    idx = r1_salvage_calls;
    if (idx < 8u) {
        r1_salvage_entry_us[idx] = FR_IDF.wdt_clock_us;
        r1_salvage_wdt_at_entry[idx] = FR_IDF.wdt_reset_calls;
    }
    r1_salvage_calls += 1u;
    FR_IDF.wdt_clock_us += 4000000ull; /* one progressing 4 s pass */
    return (idx < 8u) ? r1_salvage_script[idx]
                      : VDOG_ERR_SALVAGE_BUDGET;
}

static void r1_prime_step8(vdog_recorder_idf_ctx_t *c,
                           uint32_t salvage_max_passes)
{
    vdog_sup_hooks_t hooks;
    uint32_t i;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(c, &hooks));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.sd_mount(hooks.sd_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.catalog_init(hooks.catalog_ctx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.pruner_init(hooks.pruner_ctx));
    r1_salvage_calls = 0u;
    for (i = 0u; i < 8u; ++i) {
        r1_salvage_script[i] = VDOG_ERR_SALVAGE_BUDGET;
        r1_salvage_entry_us[i] = 0u;
        r1_salvage_wdt_at_entry[i] = 0;
    }
    FR_IDF.wdt_clock_us = 1000000ull;
    FR_IDF.wdt_reset_calls = 0;
    esp_sd_stub_set_timer_override(r1_timer_us);
    /* Park the supervisor at Step 8 on a mounted card; the fake
     * salvage hook owns the pass cost from here. */
    c->sup.next_step = 8u;
    c->sup.state = SUP_BOOTING;
    c->sup.mounted = 1u;
    c->sup.have_deadline = 0u;
    c->sup.step_attempts = 0;
    c->sup.salvage_passes = 0;
    c->sup.salvage_ran = 0u;
    c->sup.settle_needs_salvage = 0u;
    c->sup.settle_resalvage_done = 0u;
    c->sup.cfg.salvage_max_passes = salvage_max_passes;
    c->sup.hooks.salvage_boot = r1_fake_salvage;
    c->sup.hooks.salvage_ctx = NULL;
}

static void r1_teardown(void)
{
    esp_sd_stub_set_timer_override(NULL);
    idf_down();
}

static void r1_assert_max_feed_gap_below_twdt(void)
{
    uint64_t max_gap = 0u;
    int i;
    TEST_ASSERT_TRUE(FR_IDF.wdt_reset_calls >= 2);
    for (i = 1; i < FR_IDF.wdt_reset_calls; ++i) {
        if (FR_IDF.wdt_reset_times[i] > FR_IDF.wdt_reset_times[i - 1]) {
            uint64_t gap = FR_IDF.wdt_reset_times[i] -
                           FR_IDF.wdt_reset_times[i - 1];
            if (gap > max_gap) {
                max_gap = gap;
            }
        }
    }
    TEST_ASSERT_TRUE(max_gap < 5000000ull);
}

void test_rec_idf_r1_writer_one_salvage_pass_per_iteration(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    r1_prime_step8(c, 64u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    /* Exactly one grant: the pump's sup_tick must not grant a
     * second pass in this same Writer iteration. */
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_UINT8(1u, c->sup.have_deadline);
    TEST_ASSERT_EQUAL_INT(SUP_RECOVERING, c->sup.state);
    /* Post-pass deadline: entry 1,000,000 + 4 s pass + 250 ms. */
    TEST_ASSERT_EQUAL_UINT64(1000000ull + 4000000ull + 250000ull,
                             c->sup.next_retry_us);
    /* Genuine stall: a step before the deadline grants nothing. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    FR_IDF.wdt_clock_us += 300000ull; /* past the post-pass deadline */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(2u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_UINT8(1u, c->sup.have_deadline);
    /* A TWDT feed landed between the two pass entries, and the
     * entries are 4.3 s apart, below the 5 s timeout. */
    TEST_ASSERT_TRUE(r1_salvage_wdt_at_entry[1] >
                     r1_salvage_wdt_at_entry[0]);
    TEST_ASSERT_EQUAL_UINT64(4300000ull,
                             r1_salvage_entry_us[1] -
                                 r1_salvage_entry_us[0]);
    r1_assert_max_feed_gap_below_twdt();
    r1_teardown();
}

void test_rec_idf_r1_writer_salvage_exhaustion_latches(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    vdog_sup_metrics_t m;
    r1_prime_step8(c, 2u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_RECOVERING, c->sup.state);
    FR_IDF.wdt_clock_us += 300000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    /* Second BUDGET pass exhausts the grant budget: latch, and
     * no further pass is granted in the same iteration. */
    TEST_ASSERT_EQUAL_UINT32(2u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, c->sup.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_RECOVERY_REQUIRED,
                          c->sup.fault_code);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_metrics(&c->sup, &m));
    TEST_ASSERT_TRUE(m.faults_latched >= 1u);
    r1_assert_max_feed_gap_below_twdt();
    r1_teardown();
}

/* R2-01: a queued shutdown during parked boot must be serviced on
 * the next Writer iteration (pre-deadline), and no recovery grant
 * may run after it. */
void test_rec_idf_r2_writer_shutdown_parked_boot(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    r1_prime_step8(c, 64u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_RECOVERING, c->sup.state);
    TEST_ASSERT_EQUAL_UINT8(1u, c->sup.have_deadline);
    /* Clock is still at the 5.0 s post-pass instant, below the
     * 5.25 s deadline: this iteration grants nothing by itself,
     * so the shutdown must come from the parked drain. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, c->sup.state);
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.shutdown_requested);
    TEST_ASSERT_TRUE(c->rec.tel.start_stop_cycles >= 1u);
    TEST_ASSERT_TRUE(FR_IDF.camera_shutdown_calls >= 1);
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    /* Zero further grants, however far past the deadline. */
    FR_IDF.wdt_clock_us += 12600000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, c->sup.state);
    r1_teardown();
}

/* R2-01: a queued card removal during parked boot, accepted
 * pre-deadline, must unmount the card and stop recovery at once. */
void test_rec_idf_r2_writer_card_removed_parked_boot_pre_deadline(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    r1_prime_step8(c, 64u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_RECOVERING, c->sup.state);
    TEST_ASSERT_EQUAL_UINT8(1u, c->sup.have_deadline);
    TEST_ASSERT_EQUAL_UINT8(1u, c->sup.mounted);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&c->sd_idf.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_CARD_REMOVED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, c->sup.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NO_CARD, c->sup.fault_code);
    TEST_ASSERT_EQUAL_UINT8(0u, c->sup.mounted);
    TEST_ASSERT_EQUAL_UINT8(0u, c->sup.segment_ready);
    TEST_ASSERT_EQUAL_UINT8(0u, c->sup.have_deadline);
    TEST_ASSERT_EQUAL_UINT32(4u, c->sup.next_step);
    TEST_ASSERT_TRUE(c->sup.metrics.card_removals >= 1u);
    TEST_ASSERT_TRUE(c->rec.tel.sd_card_removals >= 1u);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, vdog_sd_state(&c->sd_idf.core));
    /* Recovery stays stopped past the old deadline. */
    FR_IDF.wdt_clock_us += 12600000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, c->sup.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, vdog_sd_state(&c->sd_idf.core));
    r1_teardown();
}

/* R2-01/R1-01: three progressing 4 s passes, exactly one grant
 * per Writer iteration, a feed between passes, and a strict
 * <5 s inter-feed gap throughout. */
void test_rec_idf_r2_writer_multi_pass_feed_gaps(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    uint32_t pass;
    r1_prime_step8(c, 64u);
    for (pass = 1u; pass <= 3u; ++pass) {
        if (pass > 1u) {
            FR_IDF.wdt_clock_us += 300000ull; /* past the deadline */
        }
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
        TEST_ASSERT_EQUAL_UINT32(pass, r1_salvage_calls);
        TEST_ASSERT_EQUAL_UINT8(1u, c->sup.have_deadline);
        TEST_ASSERT_EQUAL_INT(SUP_RECOVERING, c->sup.state);
        if (pass < 3u) {
            /* Pre-deadline iteration: genuine stall, no grant. */
            TEST_ASSERT_EQUAL_INT(VDOG_OK,
                                  vdog_recorder_idf_writer_step(c));
            TEST_ASSERT_EQUAL_UINT32(pass, r1_salvage_calls);
        }
    }
    TEST_ASSERT_TRUE(r1_salvage_wdt_at_entry[1] >
                     r1_salvage_wdt_at_entry[0]);
    TEST_ASSERT_TRUE(r1_salvage_wdt_at_entry[2] >
                     r1_salvage_wdt_at_entry[1]);
    TEST_ASSERT_EQUAL_UINT64(4300000ull,
                             r1_salvage_entry_us[1] - r1_salvage_entry_us[0]);
    TEST_ASSERT_EQUAL_UINT64(4300000ull,
                             r1_salvage_entry_us[2] - r1_salvage_entry_us[1]);
    r1_assert_max_feed_gap_below_twdt();
    r1_teardown();
}

/* R3-01(a): a queued pruner command consuming 300 ms in a due-
 * deadline Writer iteration must not re-arm a second salvage
 * grant in that same iteration. The drain runs first, so the
 * resume grants exactly once, after the pruner, with a TWDT
 * feed between passes. */
static uint32_t r3_pruner_calls;
static int r3_fake_slow_pruner(void *ctx)
{
    (void)ctx;
    r3_pruner_calls += 1u;
    FR_IDF.wdt_clock_us += 300000ull; /* 300 ms command */
    return VDOG_OK;
}

void test_rec_idf_r3_writer_slow_pruner_one_grant_per_iteration(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    r1_prime_step8(c, 64u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_UINT64(5250000ull, c->sup.next_retry_us);
    /* The pump uses the probes copied into c->rec at init. */
    c->rec.probes.pruner_run = r3_fake_slow_pruner;
    c->rec.probes.pruner_ctx = NULL;
    c->rec_probes.pruner_run = r3_fake_slow_pruner;
    c->rec_probes.pruner_ctx = NULL;
    r3_pruner_calls = 0u;
    FR_IDF.wdt_clock_us += 300000ull; /* past the 5.25 s deadline */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_PRUNER_RUN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r3_pruner_calls);
    /* Exactly one grant in this iteration: the resume after the
     * slow pruner, not a second sup_tick grant past the fresh
     * deadline. Entry at 5.3 s + 300 ms pruner, pass to 9.6 s. */
    TEST_ASSERT_EQUAL_UINT32(2u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_UINT64(5600000ull, r1_salvage_entry_us[1]);
    TEST_ASSERT_EQUAL_UINT64(4600000ull,
                             r1_salvage_entry_us[1] - r1_salvage_entry_us[0]);
    TEST_ASSERT_EQUAL_UINT64(9850000ull, c->sup.next_retry_us);
    TEST_ASSERT_EQUAL_UINT8(1u, c->sup.have_deadline);
    TEST_ASSERT_EQUAL_INT(SUP_RECOVERING, c->sup.state);
    TEST_ASSERT_TRUE(r1_salvage_wdt_at_entry[1] >
                     r1_salvage_wdt_at_entry[0]);
    r1_assert_max_feed_gap_below_twdt();
    r1_teardown();
}

/* R3-01(b): a queued removal followed by reinsertion in a due-
 * deadline Writer iteration must grant at most once. The drain
 * services both commands before any boot resume, so the
 * reinsertion's re-entry is the iteration's single grant. */
void test_rec_idf_r3_writer_removal_reinsertion_one_grant(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    r1_prime_step8(c, 64u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    /* Prime parks directly at Step 8, so Steps 1-3 never ran;
     * a reinsertion legally requires their products. */
    c->sup.has_settings_revision = 1;
    c->sup.settings_revision = 1u;
    strcpy(c->sup.boot_id, "0123456789abcdef0123456789abcdef");
    FR_IDF.wdt_clock_us += 300000ull; /* past the 5.25 s deadline */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_CARD_REMOVED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_CARD_INSERTED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    /* Exactly one grant: the reinsertion's Step 8 pass, not a
     * boot resume plus a reinsertion pass in the same iteration. */
    TEST_ASSERT_EQUAL_UINT32(2u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_UINT64(5300000ull, r1_salvage_entry_us[1]);
    TEST_ASSERT_EQUAL_UINT64(4300000ull,
                             r1_salvage_entry_us[1] - r1_salvage_entry_us[0]);
    TEST_ASSERT_EQUAL_UINT8(1u, c->sup.have_deadline);
    TEST_ASSERT_EQUAL_INT(SUP_RECOVERING, c->sup.state);
    TEST_ASSERT_EQUAL_UINT32(8u, c->sup.next_step);
    TEST_ASSERT_EQUAL_UINT8(1u, c->sup.mounted);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&c->sd_idf.core));
    TEST_ASSERT_TRUE(c->sup.metrics.card_removals >= 1u);
    TEST_ASSERT_TRUE(r1_salvage_wdt_at_entry[1] >
                     r1_salvage_wdt_at_entry[0]);
    r1_assert_max_feed_gap_below_twdt();
    r1_teardown();
}

/* R3-02: a shutdown queued at a due retry deadline is serviced
 * before any recovery resume, so zero further grants execute. */
void test_rec_idf_r3_writer_due_shutdown_zero_grants(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    r1_prime_step8(c, 64u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    FR_IDF.wdt_clock_us += 300000ull; /* past the 5.25 s deadline */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, c->sup.state);
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.shutdown_requested);
    TEST_ASSERT_TRUE(c->rec.tel.start_stop_cycles >= 1u);
    TEST_ASSERT_TRUE(FR_IDF.camera_shutdown_calls >= 1);
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    FR_IDF.wdt_clock_us += 12600000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, c->sup.state);
    r1_teardown();
}

/* R3-02: a card removal queued at a due retry deadline is
 * serviced before any recovery resume, unmounting immediately
 * with zero further grants. */
void test_rec_idf_r3_writer_due_card_removed_zero_grants(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    r1_prime_step8(c, 64u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    FR_IDF.wdt_clock_us += 300000ull; /* past the 5.25 s deadline */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_CARD_REMOVED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, c->sup.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NO_CARD, c->sup.fault_code);
    TEST_ASSERT_EQUAL_UINT8(0u, c->sup.mounted);
    TEST_ASSERT_EQUAL_UINT8(0u, c->sup.segment_ready);
    TEST_ASSERT_EQUAL_UINT8(0u, c->sup.have_deadline);
    TEST_ASSERT_EQUAL_UINT32(4u, c->sup.next_step);
    TEST_ASSERT_TRUE(c->sup.metrics.card_removals >= 1u);
    TEST_ASSERT_TRUE(c->rec.tel.sd_card_removals >= 1u);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, vdog_sd_state(&c->sd_idf.core));
    FR_IDF.wdt_clock_us += 12600000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, c->sup.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, vdog_sd_state(&c->sd_idf.core));
    r1_teardown();
}

/* R4-01: REMOVE, INSERT, INSERT in one due Writer iteration after a
 * parked Step 8. The first insertion's salvage returns SD_IO after
 * 4 s (non-OK): it must still consume the iteration's grant, so the
 * second insertion is deferred, not granted, in that iteration.
 * The deferred insertion then runs next iteration (BUDGET, 4 s)
 * after an intervening TWDT feed. */
static void r4_prime_deferred(vdog_recorder_idf_ctx_t *c, int first_script)
{
    r1_prime_step8(c, 64u);
    r1_salvage_script[1] = first_script;
    r1_salvage_script[2] = VDOG_ERR_SALVAGE_BUDGET;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_RECOVERING, c->sup.state);
    c->sup.has_settings_revision = 1;
    c->sup.settings_revision = 1u;
    strcpy(c->sup.boot_id, "0123456789abcdef0123456789abcdef");
    FR_IDF.wdt_clock_us += 300000ull; /* past the 5.25 s deadline */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_CARD_REMOVED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_CARD_INSERTED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_CARD_INSERTED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    /* Strictly one grant in this iteration: the first insertion. */
    TEST_ASSERT_EQUAL_UINT32(2u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_UINT8(1u, c->writer_card_inserted_pending);
}

void test_rec_idf_r4_writer_double_insert_deferred_after_sd_io(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    int wdt_before_deferred;
    r4_prime_deferred(c, VDOG_ERR_SD_IO);
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, c->sup.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_RECOVERY_REQUIRED,
                          c->sup.fault_code);
    TEST_ASSERT_EQUAL_UINT64(5300000ull, r1_salvage_entry_us[1]);
    wdt_before_deferred = FR_IDF.wdt_reset_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    /* Deferred insertion ran next iteration as its single grant. */
    TEST_ASSERT_EQUAL_UINT32(3u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_UINT8(0u, c->writer_card_inserted_pending);
    TEST_ASSERT_EQUAL_INT(SUP_RECOVERING, c->sup.state);
    TEST_ASSERT_EQUAL_UINT8(1u, c->sup.have_deadline);
    TEST_ASSERT_EQUAL_UINT64(4000000ull,
                             r1_salvage_entry_us[2] -
                                 r1_salvage_entry_us[1]);
    TEST_ASSERT_TRUE(r1_salvage_wdt_at_entry[2] > wdt_before_deferred);
    TEST_ASSERT_TRUE(r1_salvage_wdt_at_entry[2] >
                     r1_salvage_wdt_at_entry[1]);
    r1_assert_max_feed_gap_below_twdt();
    r1_teardown();
}

/* R4-01 probe 2: REMOVE, INSERT(BUDGET), 300 ms PRUNER_RUN. The
 * BUDGET return must mark the grant spent, so the post-drain boot
 * resume does not grant a second salvage pass in this iteration. */
void test_rec_idf_r4_writer_insert_budget_blocks_boot_same_iteration(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    r1_prime_step8(c, 64u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r1_salvage_calls);
    c->sup.has_settings_revision = 1;
    c->sup.settings_revision = 1u;
    strcpy(c->sup.boot_id, "0123456789abcdef0123456789abcdef");
    c->rec.probes.pruner_run = r3_fake_slow_pruner;
    c->rec.probes.pruner_ctx = NULL;
    c->rec_probes.pruner_run = r3_fake_slow_pruner;
    c->rec_probes.pruner_ctx = NULL;
    r3_pruner_calls = 0u;
    FR_IDF.wdt_clock_us += 300000ull; /* past the 5.25 s deadline */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_CARD_REMOVED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_CARD_INSERTED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_PRUNER_RUN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(1u, r3_pruner_calls);
    /* Exactly one grant this iteration: the insertion's BUDGET
     * pass (entry 5.3 s, park to 9.55 s). The slow pruner then
     * moves the clock to 9.6 s, past the deadline, but sup_boot
     * must not grant again here. */
    TEST_ASSERT_EQUAL_UINT32(2u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_UINT64(5300000ull, r1_salvage_entry_us[1]);
    TEST_ASSERT_EQUAL_UINT64(9550000ull, c->sup.next_retry_us);
    TEST_ASSERT_EQUAL_UINT8(1u, c->sup.have_deadline);
    TEST_ASSERT_EQUAL_INT(SUP_RECOVERING, c->sup.state);
    TEST_ASSERT_EQUAL_UINT8(0u, c->writer_card_inserted_pending);
    /* Progress is not lost: the next iteration grants the resume. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(3u, r1_salvage_calls);
    r1_assert_max_feed_gap_below_twdt();
    r1_teardown();
}

/* R4-01: a deferred INSERT cancelled by a subsequent CARD_REMOVED
 * is cleared, so the next iterations grant nothing. */
void test_rec_idf_r4_writer_deferred_insert_cancelled_by_removal(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    r4_prime_deferred(c, VDOG_ERR_SALVAGE_BUDGET);
    TEST_ASSERT_EQUAL_INT(SUP_RECOVERING, c->sup.state);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_CARD_REMOVED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(2u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_UINT8(0u, c->writer_card_inserted_pending);
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, c->sup.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NO_CARD, c->sup.fault_code);
    TEST_ASSERT_EQUAL_UINT8(0u, c->sup.mounted);
    FR_IDF.wdt_clock_us += 12600000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(2u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_UINT8(0u, c->writer_card_inserted_pending);
    r1_teardown();
}

/* R4-01: a deferred INSERT cancelled by SHUTDOWN is cleared, so
 * the next iterations grant nothing. */
void test_rec_idf_r4_writer_deferred_insert_cancelled_by_shutdown(void)
{
    vdog_recorder_idf_ctx_t *c = ctx();
    r4_prime_deferred(c, VDOG_ERR_SALVAGE_BUDGET);
    TEST_ASSERT_EQUAL_INT(SUP_RECOVERING, c->sup.state);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_command(
                              VDOG_REC_IDF_CMD_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(2u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_UINT8(0u, c->writer_card_inserted_pending);
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, c->sup.state);
    TEST_ASSERT_EQUAL_UINT8(1u, c->rec.shutdown_requested);
    FR_IDF.wdt_clock_us += 12600000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_writer_step(c));
    TEST_ASSERT_EQUAL_UINT32(2u, r1_salvage_calls);
    TEST_ASSERT_EQUAL_UINT8(0u, c->writer_card_inserted_pending);
    r1_teardown();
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
void test_rec_idf_x1_stop_folds_retained_pending_release(void) {}
void test_rec_idf_x3_carry_consumed_on_close_and_unresolved(void) {}
void test_rec_idf_x4_pump_drains_two_within_single_charge(void) {}
void test_rec_idf_y1_sd_last_us_from_core_class(void) {}
void test_rec_idf_y2_seek_failing_write_stamps_class(void) {}
void test_rec_idf_r8_mount_classification_stamps_mount(void) {}
void test_rec_idf_r9_writer_drop_stop_folds(void) {}
void test_rec_idf_r11_camera_owned_refusal_no_rebase(void) {}
void test_rec_idf_r11_duplicate_card_inserted_preserves_recording(void) {}
void test_rec_idf_r1_writer_one_salvage_pass_per_iteration(void) {}
void test_rec_idf_r1_writer_salvage_exhaustion_latches(void) {}
void test_rec_idf_r2_writer_shutdown_parked_boot(void) {}
void test_rec_idf_r2_writer_card_removed_parked_boot_pre_deadline(void) {}
void test_rec_idf_r2_writer_multi_pass_feed_gaps(void) {}
void test_rec_idf_r3_writer_slow_pruner_one_grant_per_iteration(void) {}
void test_rec_idf_r3_writer_removal_reinsertion_one_grant(void) {}
void test_rec_idf_r3_writer_due_shutdown_zero_grants(void) {}
void test_rec_idf_r3_writer_due_card_removed_zero_grants(void) {}
void test_rec_idf_r4_writer_double_insert_deferred_after_sd_io(void) {}
void test_rec_idf_r4_writer_insert_budget_blocks_boot_same_iteration(void) {}
void test_rec_idf_r4_writer_deferred_insert_cancelled_by_removal(void) {}
void test_rec_idf_r4_writer_deferred_insert_cancelled_by_shutdown(void) {}
#endif
