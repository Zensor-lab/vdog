#ifndef ESP_PLATFORM
#include <string.h>

#include "unity.h"

#include "../../components/vdog_sd/vdog_recorder_idf.h"
#include "../../components/vdog_sd/vdog_recorder_idf.c"
#include "esp_sd_stub.h"
#include "fake_recorder_idf.h"
#include "fake_sd.h"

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
    /* Glue: state != READY unmounts before mount. With the real
     * adapter on a zeroed handle, mount itself will refuse, but
     * the unmount-first ordering is exercised by a READY setup. */
    vdog_sup_hooks_t hooks;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(ctx(), &hooks));
    /* Zeroed sd_idf: state UNINIT != READY, so hook takes the
     * unmount path and then attempts mount (bounded refusal). */
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, hooks.sd_mount(hooks.sd_ctx));
}

void test_rec_idf_m8_pruner_set_active_run(void)
{
    /* Pruner run probe is bound in the recorder probes. */
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_idf_start());
    TEST_ASSERT_NOT_NULL(ctx()->rec_probes.pruner_run);
    TEST_ASSERT_NOT_NULL(ctx()->rec_probes.on_fault);
    /* pruner_run on an uninitialised pruner refuses bounded. */
    TEST_ASSERT_NOT_EQUAL(VDOG_OK,
                          ctx()->rec_probes.pruner_run(
                              ctx()->rec_probes.pruner_ctx));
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
    char clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint32_t frames = 99u;
    uint32_t persisted = 99u;
    uint64_t dropped = 99u;
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(ctx(), &hooks));
    /* Uninitialised segment: current_frames semantics are 0. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, hooks.query_recording(
        hooks.rec_ctx, clip_id, &frames, &dropped, &persisted));
    TEST_ASSERT_EQUAL_UINT32(0u, frames);
    TEST_ASSERT_EQUAL_UINT32(0u, persisted);
    TEST_ASSERT_EQUAL_UINT32(0u,
                             vdog_segment_current_frames(&ctx()->seg));
    /* Salvage glue on unmounted card refuses bounded, never OK. */
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, hooks.salvage_boot(hooks.salvage_ctx));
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
    idf_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_recorder_idf_build_hooks(ctx(), &hooks));
    (void)hooks.salvage_boot(hooks.salvage_ctx);
    TEST_ASSERT_EQUAL_UINT8(1u, ctx()->salvage_initialized);
    (void)hooks.salvage_boot(hooks.salvage_ctx);
    TEST_ASSERT_EQUAL_UINT8(1u, ctx()->salvage_initialized);
    (void)hooks.salvage_boot(hooks.salvage_ctx);
    TEST_ASSERT_EQUAL_UINT8(1u, ctx()->salvage_initialized);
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
#endif
