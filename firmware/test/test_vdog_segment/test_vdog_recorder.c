#ifndef ESP_PLATFORM
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "fake_fs.h"
#include "fake_recorder.h"
#include "fake_supervisor_hooks.h"
#include "vdog_catalog.h"
#include "vdog_capture.h"
#include "vdog_recorder.h"
#include "vdog_salvage.h"
#include "vdog_sd.h"
#include "vdog_segment.h"
#include "vdog_supervisor.h"

static vdog_sd_t R_SD;
static vdog_sd_config_t R_CFG;
static vdog_segment_t R_W;
static vdog_segment_config_t R_SCFG;
static vdog_capture_t R_CAP;
static vdog_recorder_t R_REC;
static vdog_sensor_config_t R_SENSOR;
static vdog_rec_probes_t R_PROBES;
static uint64_t REC_MAX_UNPERSISTED_US;

static void rec_up(uint64_t duration_target)
{
    ffs_reset();
    fr_driver_reset();
    fr_state_reset();
    ffs_scenario_fat32(4u * 1024u * 1024u);
    (void)vdog_sd_shutdown(&R_SD);
    memset(&R_CFG, 0, sizeof(R_CFG));
    R_CFG.pins = vdog_sd_reviewed_map;
    R_CFG.spi_hz = 40000000u;
    R_CFG.spi_mode = 0u;
    R_CFG.cs_pull_up = 1u;
    R_CFG.chunk_max = 512u;
    R_CFG.stall_timeout_us = 1000000u;
    R_CFG.record_prefix = VDOG_SEG_CLIP_PREFIX;
    R_CFG.now_us = ffs_now_us;
    R_CFG.now_ctx = NULL;
    R_CFG.drv = fake_fs_driver();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&R_SD, &R_CFG));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&R_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&R_SD));
    vdog_segment_config_default(&R_SCFG);
    strcpy(R_SCFG.device_id, "0123456789abcdef0123456789abcdef");
    strcpy(R_SCFG.boot_id, "b8923b565f8f13e7a4938196677b17b0");
    R_SCFG.width = 640u;
    R_SCFG.height = 480u;
    R_SCFG.nominal_fps = 15u;
    R_SCFG.jpeg_quality = 80u;
    R_SCFG.firmware_version = "1.12.0";
    R_SCFG.hardware_revision = "xiao-esp32s3-sense-proto-a";
    R_SCFG.now_us = ffs_now_us;
    R_SCFG.now_ctx = NULL;
    if (duration_target != 0u) {
        R_SCFG.duration_target_us = duration_target;
    }
    R_SCFG.max_unpersisted_us = REC_MAX_UNPERSISTED_US;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&R_W, &R_SD, &R_SCFG));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&R_W));
    memset(&R_SENSOR, 0, sizeof(R_SENSOR));
    R_SENSOR.profile = VDOG_SENSOR_PROFILE_VGA;
    R_SENSOR.expected_kind = VDOG_SENSOR_KIND_OV5640;
    R_SENSOR.nominal_fps = 15u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_capture_init(&R_CAP, &FR_DRIVER, &FR_DRV,
                                            &R_SENSOR, 1u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_start(&R_CAP));
    {
        vdog_rec_cfg_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.queue_capacity = 1u;
        cfg.wait_ms = 100u;
        cfg.sync_period_us = 1000000u;
        fr_state_probes(&R_PROBES);
        FR_ST.drain_seg = &R_W;
        FR_ST.begin_seg = &R_W;
        FR_ST.rec = &R_REC;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_recorder_init(&R_REC, &cfg, &R_PROBES));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_rec_epoch_reset(&R_REC, &R_CAP, &R_W));
    }
}

static void rec_feed_pump(uint64_t t_us)
{
    fr_feed_valid(t_us);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, t_us, &did);
        TEST_ASSERT_EQUAL_UINT8(1u, did);
    }
}

static vdog_rec_telemetry_t rec_snap(void)
{
    vdog_rec_telemetry_t t;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_rec_snapshot(&R_REC, &t));
    return t;
}

/* A */
void test_rec_a1_sizes_pinned(void)
{
    TEST_ASSERT_TRUE(sizeof(vdog_recorder_t) <= 1024u);
    TEST_ASSERT_TRUE(sizeof(vdog_rec_telemetry_t) <= 1024u);
}

void test_rec_a2_init_refusals(void)
{
    vdog_rec_cfg_t cfg;
    vdog_rec_probes_t probes;
    vdog_recorder_t r;
    memset(&cfg, 0, sizeof(cfg));
    cfg.queue_capacity = 1u;
    cfg.sync_period_us = 1000000u;
    fr_state_reset();
    fr_state_probes(&probes);
    memset(&r, 0, sizeof(r));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_recorder_init(NULL, &cfg, &probes));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_recorder_init(&r, NULL, &probes));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_recorder_init(&r, &cfg, NULL));
    cfg.queue_capacity = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_recorder_init(&r, &cfg, &probes));
    cfg.queue_capacity = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_recorder_init(&r, &cfg, &probes));
    cfg.queue_capacity = 1u;
    cfg.sync_period_us = 1000001u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_recorder_init(&r, &cfg, &probes));
    TEST_ASSERT_EQUAL_UINT8(0u, r.inited);
}

/* B */
void test_rec_b1_drop_newest_preserves_queue(void)
{
    rec_up(0u);
    fr_feed_valid(1000u);
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_QUEUE_FULL,
                          vdog_capture_step(&R_CAP));
    TEST_ASSERT_EQUAL_UINT8(1u, R_CAP.queue_len);
    {
        vdog_capture_frame_t f;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&R_CAP, &f));
        TEST_ASSERT_EQUAL_UINT64(1000u, f.t_us);
    }
}

void test_rec_b2_tie_drop_keeps_anchor(void)
{
    rec_up(0u);
    fr_feed_valid(1000u);
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    {
        vdog_capture_metrics_t m;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(&R_CAP, &m));
        TEST_ASSERT_EQUAL_UINT64(1u, m.dropped_timestamp_tie);
    }
}

void test_rec_b3_invalid_released_in_step(void)
{
    uint8_t bad[4] = {0x00, 0x00, 0x00, 0x00};
    rec_up(0u);
    fr_feed_bytes(bad, sizeof(bad), 1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_INVALID,
                          vdog_capture_step(&R_CAP));
    TEST_ASSERT_EQUAL_UINT32(1u, FR_DRV.release_calls);
    TEST_ASSERT_EQUAL_UINT8(0u, R_CAP.queue_len);
    {
        vdog_capture_metrics_t m;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(&R_CAP, &m));
        TEST_ASSERT_EQUAL_UINT64(1u, m.frames_invalid);
        TEST_ASSERT_EQUAL_UINT64(1u, m.invalid_no_soi);
    }
}

/* C */
void test_rec_c1_normal_release_once(void)
{
    rec_up(0u);
    rec_feed_pump(1000u);
    TEST_ASSERT_EQUAL_UINT32(1u, FR_DRV.release_calls);
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_consumer_held(&R_CAP));
    {
        vdog_segment_metrics_t m;
        vdog_rec_telemetry_t t = rec_snap();
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &m));
        TEST_ASSERT_EQUAL_UINT64(1u, m.frames_retained);
        TEST_ASSERT_EQUAL_UINT64(1u, t.written);
        TEST_ASSERT_EQUAL_UINT64(0u, t.in_flight);
    }
}

void test_rec_c2_drop_on_flush_release_once(void)
{
    /* Real pump path (Round 4 H8 C2): the pump pops, appends and
     * releases. Prime the segment's timestamp anchor so the pumped
     * frame is a duplicate at segment level. */
    rec_up(0u);
    rec_feed_pump(1000u);
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    R_W.last_abs_t_us = 2000u;
    R_W.have_ts = 1u;
    {
        uint8_t did = 0u;
        unsigned rel_before = FR_DRV.release_calls;
        int rc = vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_EQUAL_INT(VDOG_SEG_DROPPED_TS, rc);
        TEST_ASSERT_EQUAL_UINT8(1u, did);
        TEST_ASSERT_EQUAL_UINT32(rel_before + 1u, FR_DRV.release_calls);
        TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_consumer_held(&R_CAP));
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().drop_on_flush);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().write_failed);
    }
}

void test_rec_c3_storage_error_release_once(void)
{
    rec_up(0u);
    ffs_rebase_scripts();
    FFS_fail_from[FFS_OP_WRITE] = 2;
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_NO_MEM;
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        int rc = vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_EQUAL_UINT8(1u, did);
        TEST_ASSERT_TRUE(rc < 0);
        TEST_ASSERT_EQUAL_UINT32(1u, FR_DRV.release_calls);
        TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_consumer_held(&R_CAP));
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().write_failed);
        TEST_ASSERT_EQUAL_INT(rc, FR_ST.last_append_rc);
    }
    FFS_fail_from[FFS_OP_WRITE] = 0;
}

void test_rec_a01_first_frame_publish_failure_rebegins(void)
{
    /* A-01: one transient write failure makes the first-frame
     * active.json publish fail and the segment abandon to IDLE.
     * The pump must re-begin on a fresh ID (bounded, once) so the
     * next frame records, instead of stalling IDLE forever. */
    rec_up(0u);
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_WRITE] = 1u; /* first publish write only */
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_NO_MEM;
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        int rc = vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_EQUAL_UINT8(1u, did);
        TEST_ASSERT_TRUE(rc < 0);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_ACTIVE_PUBLISH, rc);
        TEST_ASSERT_EQUAL_UINT8(0u, FR_ST.on_fault_calls);
        TEST_ASSERT_TRUE(FR_ST.begin_calls >= 1);
        TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE,
                              vdog_segment_state(&R_W));
    }
    FFS_fail_at[FFS_OP_WRITE] = 0;
    /* The fresh segment records the next frame. */
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        vdog_segment_metrics_t m;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u,
                                            &did));
        TEST_ASSERT_EQUAL_UINT8(1u, did);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &m));
        TEST_ASSERT_EQUAL_UINT64(1u, m.frames_retained);
    }
}

void test_rec_a01_first_frame_publish_failure_faults_when_rebegin_refused(void)
{
    /* A-01 fallback: if the fresh-ID re-begin is itself refused,
     * the pump surfaces a truthful fault instead of stalling. */
    rec_up(0u);
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_WRITE] = 1u;
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_NO_MEM;
    FR_ST.begin_allowed = 0;
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        int rc = vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_EQUAL_UINT8(1u, did);
        TEST_ASSERT_TRUE(rc < 0);
        TEST_ASSERT_TRUE(FR_ST.begin_calls >= 1);
        TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_IDLE,
                              vdog_segment_state(&R_W));
        TEST_ASSERT_TRUE(FR_ST.on_fault_calls >= 1);
        TEST_ASSERT_EQUAL_INT(rc, FR_ST.last_fault);
    }
    FFS_fail_at[FFS_OP_WRITE] = 0;
}

void test_rec_c4_forged_release_refused(void)
{
    vdog_capture_frame_t f;
    vdog_capture_frame_t forged;
    rec_up(0u);
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&R_CAP, &f));
    forged = f;
    forged.token = (void *)0x1234u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_capture_release(&R_CAP, &forged));
    TEST_ASSERT_EQUAL_UINT32(0u, FR_DRV.release_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&R_CAP, &f));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_capture_release(&R_CAP, &f));
    TEST_ASSERT_EQUAL_UINT32(1u, FR_DRV.release_calls);
}

void test_rec_c5_empty_pop(void)
{
    vdog_capture_frame_t f;
    rec_up(0u);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_EMPTY,
                          vdog_capture_pop(&R_CAP, &f));
    {
        uint8_t did = 9u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u,
                                            &did));
        TEST_ASSERT_EQUAL_UINT8(0u, did);
    }
}

/* D */
void test_rec_d1_producer_invariant(void)
{
    rec_up(0u);
    fr_feed_valid(1000u);
    fr_feed_valid(1000u); /* tie */
    fr_feed_fail();
    fr_feed_valid(2000u);
    (void)vdog_capture_step(&R_CAP);
    (void)vdog_capture_step(&R_CAP);
    (void)vdog_capture_step(&R_CAP);
    (void)vdog_capture_step(&R_CAP);
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 3000u, &did);
        {
            vdog_rec_telemetry_t t = rec_snap();
            TEST_ASSERT_EQUAL_UINT64(t.enqueued + t.drop_on_enqueue +
                                         t.frames_invalid,
                                     t.produced);
            TEST_ASSERT_EQUAL_UINT64(1u, t.alloc_failed);
            /* Second valid frame is queue-full (capacity 1, first
             * frame still queued until the pump pops it): enqueued 1,
             * drops = tie + queue-full = 2. */
            TEST_ASSERT_EQUAL_UINT64(1u, t.enqueued);
            TEST_ASSERT_EQUAL_UINT64(2u, t.drop_on_enqueue);
        }
    }
}

void test_rec_d2_writer_invariant(void)
{
    rec_up(0u);
    rec_feed_pump(1000u);
    rec_feed_pump(2000u);
    rec_feed_pump(3000u);
    {
        vdog_rec_telemetry_t t = rec_snap();
        TEST_ASSERT_EQUAL_UINT64(0u, t.in_flight);
        TEST_ASSERT_EQUAL_UINT64(t.written + t.drop_on_flush +
                                     t.write_failed +
                                     t.dropped_on_shutdown + t.in_flight,
                                 t.enqueued);
    }
}

void test_rec_d3_invariant_across_faults(void)
{
    rec_up(0u);
    rec_feed_pump(1000u);
    ffs_rebase_scripts();
    FFS_fail_from[FFS_OP_WRITE] = 2;
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_IO;
    fr_feed_valid(2000u);
    (void)vdog_capture_step(&R_CAP);
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
    }
    FFS_fail_from[FFS_OP_WRITE] = 0;
    rec_feed_pump(3000u);
    {
        vdog_capture_metrics_t cm;
        vdog_segment_metrics_t sm;
        vdog_rec_telemetry_t t = rec_snap();
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(&R_CAP, &cm));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &sm));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_rec_check_invariants(&cm, &sm, &t));
    }
}

void test_rec_d4_mutant_skipped_release(void)
{
    rec_up(0u);
    rec_feed_pump(1000u);
    {
        vdog_capture_metrics_t cm;
        vdog_segment_metrics_t sm;
        vdog_rec_telemetry_t t = rec_snap();
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(&R_CAP, &cm));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &sm));
        t.in_flight = 1u; /* mutant: skipped release leaves a phantom */
        TEST_ASSERT_NOT_EQUAL(VDOG_OK,
                              vdog_rec_check_invariants(&cm, &sm, &t));
    }
}

void test_rec_d5_dropped_on_shutdown(void)
{
    rec_up(0u);
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_rec_note_shutdown(&R_REC, &R_CAP));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&R_CAP));
    {
        vdog_rec_telemetry_t t = rec_snap();
        TEST_ASSERT_EQUAL_UINT64(1u, t.dropped_on_shutdown);
        TEST_ASSERT_EQUAL_UINT64(0u, t.in_flight);
    }
}

/* E */
void test_rec_e1_cut_drains_final_q(void)
{
    rec_up(1000u);
    rec_feed_pump(0u);
    rec_feed_pump(2000u);
    TEST_ASSERT_EQUAL_INT(1, FR_ST.drain_calls);
    TEST_ASSERT_EQUAL_UINT32(1u, FR_ST.drain_max_records);
    TEST_ASSERT_EQUAL_UINT32(1u, FR_ST.drain_max_retries);
    TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().pump_drain_calls);
}

void test_rec_e2_drain_failure_retains(void)
{
    vdog_segment_final_t fin;
    rec_up(1000u);
    FR_ST.drain_rc = VDOG_ERR_INVALID_ARG;
    rec_feed_pump(0u);
    rec_feed_pump(2000u);
    TEST_ASSERT_EQUAL_INT(1, FR_ST.drain_calls);
    /* Fake drain consumed nothing: record still pending. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&R_W, &fin));
    FR_ST.drain_rc = VDOG_OK;
    rec_feed_pump(4000u);
    /* Pending retry drains the retained record, then the new cut
     * drains its own record: 1 failed + 2 successful attempts. */
    TEST_ASSERT_EQUAL_INT(3, FR_ST.drain_calls);
}

void test_rec_e3_final_q_drop_oldest_counted(void)
{
    rec_up(1000u);
    /* Draining disabled: final queue fills past depth 2 and the
     * oldest record is evicted and counted. */
    FR_ST.qualified = 0;
    rec_feed_pump(0u);
    rec_feed_pump(2000u);
    rec_feed_pump(4000u);
    rec_feed_pump(6000u);
    FR_ST.qualified = 1;
    {
        vdog_segment_metrics_t m;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &m));
        TEST_ASSERT_TRUE(m.final_evictions >= 1u);
        TEST_ASSERT_EQUAL_UINT64(m.final_evictions,
                                 rec_snap().final_evictions);
    }
}

/* F */
void test_rec_f1_slow_op_counted_ok(void)
{
    /* Real fake_sd raw-sector timeout through vdog_sd mount
     * (Round 4 H8 F1): no prebuilt telemetry structs. */
    rec_up(0u);
    /* Full shutdown releases the LED owner; a bare unmount does not. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&R_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&R_SD, &R_CFG));
    ffs_rebase_scripts();
    FFS_fail_from[FFS_OP_READBLK] = 1;
    FFS_fail_rc[FFS_OP_READBLK] = VDOG_SD_DRV_TIMEOUT;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_mount(&R_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_STALL, vdog_sd_state(&R_SD));
    FFS_fail_from[FFS_OP_READBLK] = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&R_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&R_SD, &R_CFG));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&R_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&R_SD));
    /* Slow sync op past stall_timeout_us: counted in the real SD
     * stats, op still OK and the frame still written via pump. */
    FFS_clock_bump_every_us = 1000001ull;
    rec_feed_pump(1000u);
    FFS_clock_bump_every_us = 0;
    {
        vdog_sd_stats_t st;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&R_SD, &st));
        TEST_ASSERT_TRUE(st.sync.stalls >= 1u);
        TEST_ASSERT_TRUE(st.sync.max_us > 1000000ull);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().written);
    }
}

void test_rec_f2_timeout_streak_fault_close(void)
{
    vdog_segment_metrics_t m;
    rec_up(0u);
    /* Bounded/retryable sync failures: sync_retry_limit=3. First sync
     * call after rebase stays honest (frame-0 publish), later syncs
     * fail; segment fault-closes with storage_fault. */
    ffs_rebase_scripts();
    FFS_fail_from[FFS_OP_SYNC] = 2;
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM;
    {
        unsigned i;
        for (i = 0u; i < 4u; ++i) {
            fr_feed_valid(1000000ull + i);
            (void)vdog_capture_step(&R_CAP);
            {
                uint8_t did;
                (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W,
                                    1000000ull + i, &did);
            }
        }
    }
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(&R_W));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &m));
    TEST_ASSERT_TRUE(m.sync_failures >= 3u);
    FFS_fail_from[FFS_OP_SYNC] = 0;
}

void test_rec_f3_unpersisted_breach(void)
{
    REC_MAX_UNPERSISTED_US = 600000ull;
    rec_up(0u);
    REC_MAX_UNPERSISTED_US = 0u;
    FFS_clock = 1000000ull;
    rec_feed_pump(1000000u);
    FFS_clock = 1100000ull;
    rec_feed_pump(1100000u);
    FFS_clock = 1900000ull;
    fr_feed_valid(1900000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did;
        int rc = vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1900000u, &did);
        TEST_ASSERT_TRUE(rc != VDOG_OK ||
                         vdog_segment_state(&R_W) == VDOG_SEGMENT_FAULT);
    }
}

void test_rec_f4_stall_producer_drops_bounded(void)
{
    rec_up(0u);
    fr_feed_valid(1000u);
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_QUEUE_FULL,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().dropped_queue_full);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().written);
    }
}

/* G */
void test_rec_g1_acquire_failure_no_release(void)
{
    rec_up(0u);
    fr_feed_fail();
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ACQUIRE_FAILED,
                          vdog_capture_step(&R_CAP));
    TEST_ASSERT_EQUAL_UINT32(0u, FR_DRV.release_calls);
    {
        vdog_capture_metrics_t m;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(&R_CAP, &m));
        TEST_ASSERT_EQUAL_UINT64(1u, m.acquire_failures);
    }
}

void test_rec_g2_sd_no_mem_released(void)
{
    rec_up(0u);
    ffs_rebase_scripts();
    FFS_fail_from[FFS_OP_WRITE] = 2;
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_NO_MEM;
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_EQUAL_UINT32(1u, FR_DRV.release_calls);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().write_failed);
    }
    FFS_fail_from[FFS_OP_WRITE] = 0;
}

/* H/I/K supervisor helpers */
static void rec_make_sup(fake_sup_t *f, vdog_supervisor_t *s,
                         vdog_sup_hooks_t *hooks, vdog_sup_cfg_t *cfg)
{
    fake_sup_init(f);
    fake_sup_bind(f, hooks);
    fake_sup_set_cfg(cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_supervisor_init(s, hooks, cfg));
}

static vdog_supervisor_t *h1_sup;
static int h1_card_removed(void *ctx)
{
    (void)ctx;
    return vdog_sup_on_card_removed(h1_sup);
}

void test_rec_h1_removal_aborts_clean(void)
{
    /* One unified fixture: the pump's card-removed probe IS the
     * real supervisor transition on a supervisor booted in the
     * same test, so the command -> pump -> probe -> supervisor
     * chain is causal, not two independent sections. */
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    rec_up(0u);
    rec_make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    h1_sup = &s;
    R_REC.probes.card_removed = h1_card_removed;
    R_REC.probes.card_removed_ctx = NULL;
    rec_feed_pump(1000u);
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    FR_ST.sd_view.card_removals = 1u;
    fr_push_command(VDOG_REC_CMD_CARD_REMOVED);
    {
        uint8_t did;
        unsigned rel_before = FR_DRV.release_calls;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        /* The pump dispatched the command to the supervisor. */
        TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
        TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NO_CARD, s.fault_code);
        TEST_ASSERT_EQUAL_UINT32(4u, s.next_step);
        TEST_ASSERT_EQUAL_UINT8(0u, s.writer_active);
        TEST_ASSERT_TRUE(f.abort_calls >= 1);
        TEST_ASSERT_TRUE(f.card_removed_calls >= 1);
        TEST_ASSERT_EQUAL_UINT32(1u, rec_snap().sd_card_removals);
        /* The queued frame was popped by the pump and released. */
        TEST_ASSERT_EQUAL_UINT32(rel_before + 1u, FR_DRV.release_calls);
        TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_consumer_held(&R_CAP));
    }
}

void test_rec_h2_reinsertion_distinct_clip(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    char first[33];
    char second[33];
    rec_make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    strcpy(first, s.boot_id);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_removed(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_inserted(&s));
    strcpy(second, s.boot_id);
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_TRUE(strcmp(first, second) != 0);
    TEST_ASSERT_TRUE(s.metrics.card_removals >= 1u);
}

static vdog_catalog_t h3_cat;
static vdog_salvage_t h3_sal;
static vdog_salvage_report_t h3_rep;
static uint8_t h3_sal_inited;
static int h3_sd_mount(void *ctx)
{
    (void)ctx;
    (void)vdog_sd_shutdown(&R_SD);
    if (vdog_sd_init(&R_SD, &R_CFG) != VDOG_OK) {
        return VDOG_ERR_INVALID_ARG;
    }
    return vdog_sd_mount(&R_SD);
}
static int h3_catalog_init(void *ctx)
{
    (void)ctx;
    return vdog_catalog_init(&h3_cat, &R_SD, "/vdog/v1/");
}
static int h3_salvage_boot(void *ctx)
{
    vdog_salvage_cfg_t cfg;
    int rc;
    (void)ctx;
    vdog_salvage_cfg_default(&cfg);
    cfg.storage_prefix = "/vdog/v1/";
    cfg.verify_hash = 1u;
    if (!h3_sal_inited) {
        vdog_salvage_init(&h3_sal);
        h3_sal_inited = 1u;
    }
    rc = vdog_salvage_boot(&h3_sal, &R_SD, &h3_cat, &cfg, &h3_rep);
    if (rc == VDOG_ERR_SALVAGE_BUDGET) {
        return rc;
    }
    if (rc == VDOG_OK && h3_rep.mount_allowed == 1u) {
        return VDOG_OK;
    }
    if (h3_rep.mount_allowed == 0u) {
        return (h3_rep.first_error < 0) ? h3_rep.first_error
                                        : VDOG_ERR_SALVAGE_NOT_READY;
    }
    return rc;
}

void test_rec_h3_unsupported_no_format(void)
{
    /* One unified fixture: the supervisor's Step 4/5/8 hooks ARE
     * the real vdog_sd_mount / vdog_catalog_init / vdog_salvage_boot
     * on the recorder's SD. Corrupt media refuses with zero writes;
     * reinsertion re-runs the same real hooks to SUP_RECORDING. */
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    unsigned attempt;
    rec_up(0u);
    h3_sal_inited = 0u;
    /* Storage-root prefix so the catalog journal (beside clips/)
     * is openable by the SD core; segment_init accepts both. */
    R_CFG.record_prefix = "/vdog/v1/";
    ffs_scenario_corrupt(4u * 1024u * 1024u);
    /* The mount hook itself refuses corrupt media, untouched. */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, h3_sd_mount(NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CORRUPT_FS, vdog_sd_state(&R_SD));
    TEST_ASSERT_EQUAL_INT(-1, ffs_log_find(FFS_OP_WRITE, NULL, 0));
    rec_make_sup(&f, &s, &hooks, &cfg);
    /* rec_make_sup already copied the hooks into the supervisor. */
    s.hooks.sd_mount = h3_sd_mount;
    s.hooks.sd_ctx = NULL;
    s.hooks.catalog_init = h3_catalog_init;
    s.hooks.catalog_ctx = NULL;
    s.hooks.salvage_boot = h3_salvage_boot;
    s.hooks.salvage_ctx = NULL;
    /* Boot retries Step 4 (real corrupt mount) to a storage fault. */
    for (attempt = 0u; attempt < 3u && s.state != SUP_STORAGE_FAULT; ++attempt) {
        f.now_us += 1000000ull;
        (void)vdog_sup_boot(&s);
    }
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT32(4u, s.next_step);
    /* Reinsertion: same real hooks, now on healthy FAT32 media. */
    ffs_scenario_fat32(4u * 1024u * 1024u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT8(1u, h3_rep.mount_allowed);
}

void test_rec_i1_ten_cycles_clean(void)
{
    uint32_t i;
    for (i = 0u; i < 10u; ++i) {
        fake_sup_t f;
        vdog_supervisor_t s;
        vdog_sup_hooks_t hooks;
        vdog_sup_cfg_t cfg;
        rec_make_sup(&f, &s, &hooks, &cfg);
        f.entropy_bytes[i] = (uint8_t)(0x20u + i);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
        TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_sup_request_shutdown(&s, 0));
        TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
    }
}

void test_rec_i2_cam_recovery_bounded(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    rec_make_sup(&f, &s, &hooks, &cfg);
    f.cam_rc[0] = (-50);
    f.cam_rc[1] = (-50);
    f.cam_rc[2] = VDOG_OK;
    f.now_us = 1000000ull;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_TRUE(f.cam_calls <= 3u);
    f.now_us = 4000000ull;
    (void)vdog_sup_tick(&s);
    TEST_ASSERT_TRUE(f.cam_calls <= 3u);
}

void test_rec_i3_storage_fault_sticky(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    rec_make_sup(&f, &s, &hooks, &cfg);
    f.sd_rc[0] = VDOG_ERR_SD_NO_CARD;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sup_boot(&s));
    {
        vdog_sup_snapshot_t snap;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
        TEST_ASSERT_NOT_EQUAL(SUP_RECORDING, snap.state);
        TEST_ASSERT_TRUE(snap.fault_code != VDOG_SUP_FAULT_NONE ||
                         snap.state != SUP_RECORDING);
    }
}

/* J */
static int j1_shutdown_door(void *ctx)
{
    (void)ctx;
    /* The production shutdown door: count queued/held frames,
     * then drain the capture. */
    (void)vdog_rec_note_shutdown(&R_REC, &R_CAP);
    return vdog_capture_shutdown(&R_CAP);
}

void test_rec_j1_shutdown_producer_active(void)
{
    /* Shutdown through the real command queue into the pump, with
     * the production shutdown door (note + capture_shutdown) as
     * the shutdown probe and one queued frame in the fixture. */
    rec_up(0u);
    R_REC.probes.shutdown_request = j1_shutdown_door;
    R_REC.probes.shutdown_ctx = NULL;
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    fr_push_command(VDOG_REC_CMD_SHUTDOWN);
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_EQUAL_UINT8(1u, R_REC.shutdown_requested);
        /* The door drained the queued frame, counted, and shut
         * the capture: nothing was popped by the pump. */
        TEST_ASSERT_EQUAL_UINT8(0u, R_CAP.queue_len);
        TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_consumer_held(&R_CAP));
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().dropped_on_shutdown);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().in_flight);
        {
            vdog_capture_metrics_t cm;
            vdog_segment_metrics_t sm;
            vdog_rec_telemetry_t t = rec_snap();
            TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(&R_CAP, &cm));
            TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &sm));
            TEST_ASSERT_EQUAL_INT(VDOG_OK,
                                  vdog_rec_check_invariants(&cm, &sm, &t));
            TEST_ASSERT_EQUAL_UINT64(t.enqueued,
                t.written + t.drop_on_flush + t.write_failed +
                    t.dropped_no_headroom + t.dropped_on_shutdown +
                    t.in_flight);
        }
    }
}

void test_rec_j2_shutdown_writer_stalled(void)
{
    rec_up(0u);
    ffs_rebase_scripts();
    FFS_fail_from[FFS_OP_WRITE] = 2;
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_NO_MEM;
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    {
        uint8_t did;
        int rc = vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_TRUE(rc < 0);
        TEST_ASSERT_EQUAL_UINT32(1u, FR_DRV.release_calls);
    }
    FFS_fail_from[FFS_OP_WRITE] = 0;
    fr_push_command(VDOG_REC_CMD_SHUTDOWN);
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_EQUAL_UINT32(1u, FR_DRV.release_calls);
    }
}

void test_rec_j3_low_power_close(void)
{
    /* Calibrated power sample through vdog_sup_tick's power
     * cadence (Round 4 H8 J3), not a direct shutdown request. */
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    rec_make_sup(&f, &s, &hooks, &cfg);
    cfg.low_power_mv = 3000u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_supervisor_init(&s, &hooks, &cfg));
    f.power_sample.has_mv = 1u;
    f.power_sample.calibrated = 1u;
    f.power_sample.mv = 2900u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    f.now_us = 2000000ull; /* past the recovery-period cadence gate */
    (void)vdog_sup_tick(&s);
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
    {
        vdog_sup_metrics_t m;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_metrics(&s, &m));
        TEST_ASSERT_TRUE(m.low_power_events >= 1u);
        TEST_ASSERT_TRUE(m.shutdown_requests >= 1u);
    }
    {
        vdog_sup_snapshot_t snap;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
        TEST_ASSERT_EQUAL_UINT8(VDOG_SUP_FAULT_LOW_POWER, snap.fault_code);
    }
}

void test_rec_j4_uncalibrated_no_low_power(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    rec_make_sup(&f, &s, &hooks, &cfg);
    f.power_sample.has_mv = 0u;
    f.power_sample.calibrated = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    {
        vdog_sup_metrics_t m;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_metrics(&s, &m));
        TEST_ASSERT_EQUAL_UINT64(0u, m.low_power_events);
    }
}

/* K */
void test_rec_k1_boot_step_order(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    uint32_t i;
    static const int want[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    rec_make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(11u, f.log_len);
    for (i = 0u; i < 11u; ++i) {
        TEST_ASSERT_EQUAL_INT(want[i], f.log[i]);
    }
}

void test_rec_k2_boot_failure_snapshot_readable(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;
    rec_make_sup(&f, &s, &hooks, &cfg);
    f.settings_rc[0] = (-161);
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT8(0u, snap.has_settings_revision);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_BOOT_INIT, snap.fault_code);
}

void test_rec_k3_headroom_full_retry(void)
{
    rec_up(0u);
    FR_ST.pruner_rc = VDOG_ERR_PRUNER_NO_EVICTABLE;
    fr_push_command(VDOG_REC_CMD_PRUNER_RUN);
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_EQUAL_INT(1, FR_ST.pruner_calls);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_NO_EVICTABLE,
                              FR_ST.last_fault);
    }
    FR_ST.pruner_rc = (-143);
    fr_push_command(VDOG_REC_CMD_PRUNER_RUN);
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_EQUAL_INT(2, FR_ST.pruner_calls);
        TEST_ASSERT_EQUAL_INT(1, FR_ST.on_fault_calls);
    }
}

void test_rec_k4_cam_start_after_recording(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    rec_make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(SUP_BOOTING, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT32(1u, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(1u, f.cam_calls);
    /* seg_begin (step 11) is the last step; RECORDING is reached
     * only after it, so a start gate on RECORDING is sound. */
    TEST_ASSERT_EQUAL_INT(11, f.log[f.log_len - 1u]);
}

/* L */
void test_rec_l1_probe_sample_honest(void)
{
    rec_up(0u);
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        {
            vdog_rec_telemetry_t t = rec_snap();
            TEST_ASSERT_EQUAL_UINT8(1u, t.has_mem_sample);
            TEST_ASSERT_EQUAL_UINT32(111u, t.mem.heap_free);
            TEST_ASSERT_EQUAL_UINT32(222u, t.mem.psram_free);
            TEST_ASSERT_EQUAL_UINT32(333u, t.mem.heap_largest_free);
            TEST_ASSERT_EQUAL_UINT32(444u, t.mem.psram_largest_free);
        }
    }
    FR_ST.heap_fail = 1;
    FR_ST.heap.heap_free = 999u;
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_EQUAL_UINT32(111u, rec_snap().mem.heap_free);
    }
}

void test_rec_l2_stall_fields_mirror_sd(void)
{
    rec_up(0u);
    FR_ST.sd_view.stalls[0] = 1u;
    FR_ST.sd_view.stalls[3] = 2u;
    FR_ST.sd_view.stalls[4] = 3u;
    FR_ST.sd_view.max_us[0] = 100u;
    FR_ST.sd_view.max_us[3] = 300u;
    FR_ST.sd_view.max_us[4] = 200u;
    FR_ST.sd_view.last_us[4] = 210u;
    FR_ST.sd_view.last_class = 4u;
    FR_ST.sd_view.card_removals = 2u;
    FR_ST.sd_view.out_of_space = 1u;
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        {
            vdog_rec_telemetry_t t = rec_snap();
            TEST_ASSERT_EQUAL_UINT64(6u, t.sd_stall_count);
            TEST_ASSERT_EQUAL_UINT64(300u, t.sd_stall_max_us);
            TEST_ASSERT_EQUAL_UINT64(210u, t.sd_stall_last_us);
            TEST_ASSERT_EQUAL_UINT32(2u, t.sd_card_removals);
            TEST_ASSERT_EQUAL_UINT32(1u, t.sd_out_of_space);
        }
    }
}

void test_rec_l3_stack_hwm_from_probe(void)
{
    rec_up(0u);
    FR_ST.writer_hwm = 1234u;
    FR_ST.producer_hwm = 567u;
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_EQUAL_UINT32(1234u, rec_snap().stack_writer_hwm);
        TEST_ASSERT_EQUAL_UINT32(567u, rec_snap().stack_producer_hwm);
    }
}

void test_rec_l5_snapshot_refusals(void)
{
    vdog_recorder_t r;
    vdog_rec_telemetry_t t;
    memset(&r, 0, sizeof(r));
    memset(&t, 0xA5, sizeof(t));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_rec_snapshot(NULL, &t));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_rec_snapshot(&r, &t));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_rec_snapshot(&r, NULL));
    TEST_ASSERT_EQUAL_UINT8(0xA5u, ((uint8_t *)&t)[0]);
}


/* Round 1 remediation */
static int rec_headroom_deny(void *ctx)
{
    (void)ctx;
    return -1;
}

void test_rec_r1_no_headroom_cut1_invariant(void)
{
    rec_up(1000u);
    R_SCFG.headroom_ok = rec_headroom_deny;
    R_W.cfg.headroom_ok = rec_headroom_deny;
    R_W.cfg.headroom_ctx = NULL;
    FR_ST.pruner_rc = -143; /* BUDGET: resume next pump */
    rec_feed_pump(0u);
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        int rc = vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_NO_HEADROOM, rc);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().dropped_no_headroom);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().write_failed);
        TEST_ASSERT_TRUE(FR_ST.pruner_calls >= 1);
        TEST_ASSERT_TRUE(FR_ST.drain_calls >= 1); /* cut==1 drained */
    }
    {
        /* BUDGET pruner pass resumes on next (empty) pump. */
        int before = FR_ST.pruner_calls;
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 3000u, &did);
        TEST_ASSERT_TRUE(FR_ST.pruner_calls > before);
        vdog_capture_metrics_t cm;
        vdog_segment_metrics_t sm;
        vdog_rec_telemetry_t t = rec_snap();
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(&R_CAP, &cm));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &sm));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_rec_check_invariants(&cm, &sm, &t));
    }
}

void test_rec_r2_sync_error_cut1_retained(void)
{
    REC_MAX_UNPERSISTED_US = 600000ull;
    rec_up(0u);
    REC_MAX_UNPERSISTED_US = 0u;
    FFS_clock = 1000000ull;
    rec_feed_pump(1000000u);
    FFS_clock = 1900000ull;
    rec_feed_pump(1900000u); /* dirty window starts here */
    FFS_clock = 2500000ull;
    fr_feed_valid(2500000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        int rc = vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2500000u, &did);
        vdog_capture_metrics_t cm;
        vdog_segment_metrics_t sm;
        vdog_rec_telemetry_t t = rec_snap();
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(&R_CAP, &cm));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &sm));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_rec_check_invariants(&cm, &sm, &t));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, rc);
        TEST_ASSERT_EQUAL_UINT64(1u, t.sync_durability_errors);
        TEST_ASSERT_EQUAL_UINT64(0u, t.write_failed);
        TEST_ASSERT_EQUAL_UINT64(3u, t.written);
    }
}

void test_rec_r3_pending_drain_retry_no_cut(void)
{
    rec_up(1000u);
    FR_ST.drain_rc = VDOG_ERR_INVALID_ARG;
    rec_feed_pump(0u);
    rec_feed_pump(2000u);
    TEST_ASSERT_EQUAL_INT(1, FR_ST.drain_calls);
    FR_ST.drain_rc = VDOG_OK;
    {
        uint8_t did = 0u;
        /* Empty pump: pending retry without a second cut. */
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 3000u, &did);
        TEST_ASSERT_EQUAL_INT(2, FR_ST.drain_calls);
        TEST_ASSERT_EQUAL_UINT32(1u, FR_ST.drain_max_records);
        TEST_ASSERT_EQUAL_UINT32(1u, FR_ST.drain_max_retries);
    }
}

void test_rec_r4_idle_sync_deadline(void)
{
    rec_up(0u);
    FFS_clock = 1000000ull;
    rec_feed_pump(1000000u);
    FFS_clock = 1900000ull;
    fr_feed_valid(1900000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1900000u, &did);
    }
    {
        uint8_t did = 9u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2899999u, &did);
        TEST_ASSERT_EQUAL_UINT8(0u, did); /* not yet due */
    }
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2900000u, &did);
        TEST_ASSERT_EQUAL_UINT8(1u, did); /* <=1s of oldest dirty */
    }
}

void test_rec_r5_multi_epoch_invariant(void)
{
    rec_up(0u);
    rec_feed_pump(1000u);
    ffs_rebase_scripts();
    FFS_fail_from[FFS_OP_WRITE] = 2;
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_IO;
    fr_feed_valid(2000u);
    (void)vdog_capture_step(&R_CAP);
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
    }
    FFS_fail_from[FFS_OP_WRITE] = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_rec_epoch_reset(&R_REC, &R_CAP, &R_W));
    TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().write_failed);
    rec_feed_pump(3000u);
    {
        vdog_capture_metrics_t cm;
        vdog_segment_metrics_t sm;
        vdog_rec_telemetry_t t = rec_snap();
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(&R_CAP, &cm));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &sm));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_rec_check_invariants(&cm, &sm, &t));
        TEST_ASSERT_EQUAL_UINT64(1u, t.written);
    }
}

void test_rec_r6_lock_balance(void)
{
    rec_up(0u);
    FR_ST.pool_waits = 5u;
    FR_ST.recovery_attempts = 3u;
    rec_feed_pump(1000u);
    TEST_ASSERT_TRUE(FR_ST.lock_takes > 0);
    TEST_ASSERT_EQUAL_INT(FR_ST.lock_takes, FR_ST.lock_gives);
    TEST_ASSERT_EQUAL_UINT64(5u, rec_snap().pool_waits);
    TEST_ASSERT_EQUAL_UINT64(3u, rec_snap().recovery_attempts);
}

void test_rec_r7_card_removed_probe_order(void)
{
    rec_up(0u);
    fr_push_command(VDOG_REC_CMD_CARD_REMOVED);
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_EQUAL_INT(1, FR_ST.card_removed_calls);
    }
    fr_push_command(VDOG_REC_CMD_CARD_INSERTED);
    {
        uint8_t did;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_EQUAL_INT(1, FR_ST.card_inserted_calls);
    }
}

/* Round 2 Q-family (core) */
static int headroom_deny_flag;
static int rec_headroom_conditional(void *ctx)
{
    (void)ctx;
    return headroom_deny_flag ? -1 : VDOG_OK;
}

void test_rec_q1_pending_deltas_frozen_at_cutover(void)
{
    rec_up(1000u);
    FR_ST.drain_rc = VDOG_ERR_INVALID_ARG; /* drains stay pending */
    rec_feed_pump(0u);
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    /* Two tie drops at the capture level before the first cut. */
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        /* First cut froze delta 2 and its drain failed. */
        TEST_ASSERT_TRUE(FR_ST.drain_hist_n >= 1u);
        TEST_ASSERT_EQUAL_UINT64(2u, FR_ST.drain_drops_hist[0]);
        TEST_ASSERT_TRUE(R_REC.pending_len >= 1u);
    }
    /* Three more tie drops before the second cut. */
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    FR_ST.drain_rc = VDOG_OK;
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        /* Pending retry reuses the frozen delta 2; the second cut
         * froze the incremental delta 3, not 5. */
        TEST_ASSERT_TRUE(FR_ST.drain_hist_n >= 3u);
        TEST_ASSERT_EQUAL_UINT64(2u, FR_ST.drain_drops_hist[1]);
        TEST_ASSERT_EQUAL_UINT64(3u, FR_ST.drain_drops_hist[2]);
    }
}

void test_rec_q2_non_active_segment_does_not_pop(void)
{
    rec_up(0u);
    R_W.state = VDOG_SEGMENT_IDLE; /* simulate FINALIZED post -85 */
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 9u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did));
        TEST_ASSERT_EQUAL_UINT8(1u, R_CAP.queue_len);
        TEST_ASSERT_EQUAL_UINT32(0u, FR_DRV.release_calls);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().in_flight);
    }
}

void test_rec_q3_rebegin_after_pruner_ok(void)
{
    rec_up(1000u);
    headroom_deny_flag = 1;
    R_SCFG.headroom_ok = rec_headroom_conditional;
    R_W.cfg.headroom_ok = rec_headroom_conditional;
    R_W.cfg.headroom_ctx = NULL;
    FR_ST.pruner_rc = VDOG_ERR_PRUNER_BUDGET;
    rec_feed_pump(0u);
    fr_feed_valid(2000u);
    (void)vdog_capture_step(&R_CAP);
    {
        uint8_t did = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_NO_HEADROOM,
                              vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did));
        TEST_ASSERT_NOT_EQUAL(VDOG_SEGMENT_ACTIVE, vdog_segment_state(&R_W));
    }
    /* Restore headroom; pruner now succeeds, pump re-begins. */
    headroom_deny_flag = 0;
    FR_ST.pruner_rc = VDOG_OK;
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 3000u, &did);
        TEST_ASSERT_TRUE(FR_ST.begin_calls >= 1);
        TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(&R_W));
    }
}

void test_rec_q4_append_state_error_accounted(void)
{
    /* -84/-85 style non-retaining errors account the popped frame:
     * drive a -85 append through the pump (headroom denied on
     * re-begin) and assert dropped_no_headroom, not write_failed. */
    rec_up(1000u);
    headroom_deny_flag = 1;
    R_SCFG.headroom_ok = rec_headroom_conditional;
    R_W.cfg.headroom_ok = rec_headroom_conditional;
    R_W.cfg.headroom_ctx = NULL;
    FR_ST.pruner_rc = VDOG_OK;
    rec_feed_pump(0u);
    fr_feed_valid(2000u);
    (void)vdog_capture_step(&R_CAP);
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().dropped_no_headroom);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().write_failed);
        TEST_ASSERT_EQUAL_UINT32(2u, FR_DRV.release_calls);
        TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_consumer_held(&R_CAP));
    }
    headroom_deny_flag = 0;
}

/* Round 3 Z-family */
void test_rec_z1_pending_release_timeout_then_retry(void)
{
    rec_up(0u);
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    /* Fail only the release take (pop take +1, release take +2). */
    FR_ST.lock_fail_on = FR_ST.lock_takes + 2;
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_EQUAL_UINT32(0u, FR_DRV.release_calls);
        TEST_ASSERT_EQUAL_UINT8(1u, R_REC.pending_release_valid);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().in_flight);
        /* Invariant 2 via snapshot accounting fields. */
        {
            vdog_rec_telemetry_t t = rec_snap();
            TEST_ASSERT_EQUAL_UINT64(t.enqueued,
                t.written + t.drop_on_flush + t.write_failed +
                t.dropped_no_headroom + t.dropped_on_shutdown +
                t.in_flight);
        }
    }
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_EQUAL_UINT32(1u, FR_DRV.release_calls);
        TEST_ASSERT_EQUAL_UINT8(0u, R_REC.pending_release_valid);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().in_flight);
        TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_consumer_held(&R_CAP));
    }
}

void test_rec_z2_cut_metrics_timeout_boundary_frozen(void)
{
    /* Round 4 H6: the cut-boundary sample is taken inside the pop
     * and release lock holds, so a later metrics-lock failure
     * cannot re-sample post-cut drops into the old clip. */
    rec_up(1000u);
    rec_feed_pump(0u);
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    /* Fail the third take (post-cut metrics/refresh cycle): pop +1
     * and release +2 already froze the boundary of 2 drops. */
    FR_ST.lock_fail_on = FR_ST.lock_takes + 3;
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_TRUE(FR_ST.drain_hist_n >= 1u);
        TEST_ASSERT_EQUAL_UINT64(2u, FR_ST.drain_drops_hist[0]);
        TEST_ASSERT_EQUAL_UINT64(2u, R_REC.last_cut_capture_drops);
        TEST_ASSERT_EQUAL_UINT8(0u, R_REC.pending_len);
    }
    /* Three post-cut drops stay in the NEW clip, not the old one. */
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_TRUE(FR_ST.drain_hist_n >= 2u);
        TEST_ASSERT_EQUAL_UINT64(3u, FR_ST.drain_drops_hist[1]);
    }
}

void test_rec_z3_idle_sync_retryable_then_fault_closed(void)
{
    int faults_before;
    rec_up(0u);
    ffs_rebase_scripts();
    FFS_fail_from[FFS_OP_SYNC] = 2; /* frame-0 publish sync honest */
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM;
    rec_feed_pump(1000u); /* dirty, unpersisted */
    faults_before = FR_ST.on_fault_calls;
    /* First idle sync: -90 while segment stays ACTIVE -> no dispatch. */
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000000u, &did);
        TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE,
                              (int)vdog_segment_state(&R_W));
        TEST_ASSERT_EQUAL_INT(faults_before, FR_ST.on_fault_calls);
    }
    /* Streak drives segment to FAULT -> exactly the fault-closed path. */
    {
        unsigned i;
        for (i = 0u; i < 5u; ++i) {
            uint8_t did = 0u;
            (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W,
                                2000000ull + i * 1000000ull, &did);
        }
        TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT,
                              (int)vdog_segment_state(&R_W));
        TEST_ASSERT_TRUE(FR_ST.on_fault_calls > faults_before);
    }
    FFS_fail_from[FFS_OP_SYNC] = 0;
}

void test_rec_z4_pending_ring_two_cuts_distinct_budget(void)
{
    int drain_before;
    rec_up(1000u);
    FR_ST.drain_rc = VDOG_ERR_INVALID_ARG;
    rec_feed_pump(0u);
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
    }
    fr_feed_valid(2000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    drain_before = FR_ST.drain_calls;
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_TRUE(FR_ST.drain_calls - drain_before <= 2);
        TEST_ASSERT_EQUAL_UINT8(2u, R_REC.pending_len);
        TEST_ASSERT_TRUE(strcmp(R_REC.pending[R_REC.pending_head].clip_id,
                                R_REC.pending[(uint8_t)((R_REC.pending_head + 1u) %
                                                       VDOG_SEG_FINAL_Q_DEPTH)].clip_id) != 0);
        TEST_ASSERT_EQUAL_UINT64(2u, R_REC.pending[R_REC.pending_head].drops);
        TEST_ASSERT_EQUAL_UINT64(3u,
            R_REC.pending[(uint8_t)((R_REC.pending_head + 1u) %
                                    VDOG_SEG_FINAL_Q_DEPTH)].drops);
    }
    FR_ST.drain_rc = VDOG_OK;
}


/* Round 4 W-family (core) */
static void w_check_invariant(void)
{
    vdog_capture_metrics_t cm;
    vdog_segment_metrics_t sm;
    vdog_rec_telemetry_t t = rec_snap();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(&R_CAP, &cm));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &sm));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_rec_check_invariants(&cm, &sm, &t));
    TEST_ASSERT_EQUAL_UINT64(t.enqueued,
        t.written + t.drop_on_flush + t.write_failed +
        t.dropped_no_headroom + t.dropped_on_shutdown + t.in_flight);
}

void test_rec_w1_pending_release_outcome_deferred(void)
{
    rec_up(1000u);
    headroom_deny_flag = 1;
    R_SCFG.headroom_ok = rec_headroom_conditional;
    R_W.cfg.headroom_ok = rec_headroom_conditional;
    R_W.cfg.headroom_ctx = NULL;
    FR_ST.pruner_rc = VDOG_ERR_PRUNER_BUDGET;
    rec_feed_pump(0u);
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    FR_ST.lock_fail_on = FR_ST.lock_takes + 2;
    {
        uint8_t did = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_NO_HEADROOM,
                              vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did));
        TEST_ASSERT_EQUAL_UINT8(1u, R_REC.pending_release_valid);
        TEST_ASSERT_EQUAL_UINT8(VDOG_REC_OUTCOME_NO_HEADROOM,
                                R_REC.pending_release_outcome);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().dropped_no_headroom);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().in_flight);
        w_check_invariant();
    }
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 3000u, &did);
        TEST_ASSERT_EQUAL_UINT8(0u, R_REC.pending_release_valid);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().dropped_no_headroom);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().in_flight);
        w_check_invariant();
    }
    headroom_deny_flag = 0;
    rec_up(0u);
    ffs_rebase_scripts();
    FFS_fail_from[FFS_OP_WRITE] = 2;
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_NO_MEM;
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    FR_ST.lock_fail_on = FR_ST.lock_takes + 2;
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_EQUAL_UINT8(1u, R_REC.pending_release_valid);
        TEST_ASSERT_EQUAL_UINT8(VDOG_REC_OUTCOME_WRITE_FAILED,
                                R_REC.pending_release_outcome);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().write_failed);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().in_flight);
        w_check_invariant();
    }
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_EQUAL_UINT8(0u, R_REC.pending_release_valid);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().write_failed);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().in_flight);
        w_check_invariant();
    }
    FFS_fail_from[FFS_OP_WRITE] = 0;
    REC_MAX_UNPERSISTED_US = 600000ull;
    rec_up(0u);
    REC_MAX_UNPERSISTED_US = 0u;
    FFS_clock = 1000000ull;
    rec_feed_pump(1000000u);
    FFS_clock = 1900000ull;
    rec_feed_pump(1900000u);
    FFS_clock = 2500000ull;
    fr_feed_valid(2500000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    FR_ST.lock_fail_on = FR_ST.lock_takes + 2;
    {
        uint8_t did = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC,
                              vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2500000u,
                                            &did));
        TEST_ASSERT_EQUAL_UINT8(1u, R_REC.pending_release_valid);
        TEST_ASSERT_EQUAL_UINT8(VDOG_REC_OUTCOME_RETAINED,
                                R_REC.pending_release_outcome);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().sync_durability_errors);
        TEST_ASSERT_EQUAL_UINT64(2u, rec_snap().written);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().in_flight);
        w_check_invariant();
    }
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2600000u, &did);
        TEST_ASSERT_EQUAL_UINT8(0u, R_REC.pending_release_valid);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().sync_durability_errors);
        TEST_ASSERT_EQUAL_UINT64(3u, rec_snap().written);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().in_flight);
        w_check_invariant();
    }
}

void test_rec_w2_double_publication_both_enqueued(void)
{
    /* One append publishes TWO records: a duration cutover, then
     * the fresh clip fault-closes when its sync pass bumps the
     * clock past the unpersisted budget. Both must be enqueued
     * with distinct clip IDs; the second delta is 0. */
    REC_MAX_UNPERSISTED_US = 600000ull;
    rec_up(1000u);
    REC_MAX_UNPERSISTED_US = 0u;
    FFS_clock = 1000000ull;
    rec_feed_pump(1000000u);
    /* Bump the clock during the fresh clip's post-write sync:
     * +5 syncs: finalize flushes/closes, then do_sync_pass. */
    FFS_clock_bump_at_sync = (int)FFS_calls[FFS_OP_SYNC] + 5;
    FFS_clock_bump_us = 1000000ull;
    FR_ST.drain_rc = VDOG_ERR_INVALID_ARG;
    FFS_clock = 2000000ull;
    fr_feed_valid(2000000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(2000000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(2000000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        int rc = vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000000u, &did);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, rc);
    }
    TEST_ASSERT_EQUAL_UINT8(2u, R_REC.pending_len);
    TEST_ASSERT_EQUAL_UINT8(2u, R_W.final_q_len);
    TEST_ASSERT_TRUE(strcmp(R_REC.pending[R_REC.pending_head].clip_id,
                            R_REC.pending[(uint8_t)((R_REC.pending_head + 1u) %
                                                   VDOG_SEG_FINAL_Q_DEPTH)].clip_id) != 0);
    TEST_ASSERT_EQUAL_UINT64(2u, R_REC.pending[R_REC.pending_head].drops);
    TEST_ASSERT_EQUAL_UINT64(0u,
        R_REC.pending[(uint8_t)((R_REC.pending_head + 1u) %
                                VDOG_SEG_FINAL_Q_DEPTH)].drops);
    TEST_ASSERT_EQUAL_UINT32(4u, FR_DRV.release_calls); /* 2 pumps + 2 tie drops */
    FR_ST.drain_rc = VDOG_OK;
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 3000000u, &did);
        TEST_ASSERT_TRUE(R_REC.pending_len <= 1u);
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 4000000u, &did);
        TEST_ASSERT_EQUAL_UINT8(0u, R_REC.pending_len);
        TEST_ASSERT_EQUAL_UINT8(0u, R_W.final_q_len);
        TEST_ASSERT_TRUE(FR_ST.drain_hist_n >= 2u);
        TEST_ASSERT_EQUAL_UINT64(2u, FR_ST.drain_drops_hist[FR_ST.drain_hist_n - 2u]);
        TEST_ASSERT_EQUAL_UINT64(0u, FR_ST.drain_drops_hist[FR_ST.drain_hist_n - 1u]);
    }
}

/* Round 5 V-family (core) */
void test_rec_v1_rebase_capture_epoch(void)
{
    /* Drop 2 -> cut clip A (drain held pending) -> rebase ->
     * capture re-init -> drop 3 -> cut clip B: A publishes 2,
     * B publishes 3, pending A survives the rebase frozen. */
    rec_up(1000u);
    FR_ST.drain_rc = VDOG_ERR_INVALID_ARG;
    rec_feed_pump(0u);
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_TRUE(FR_ST.drain_hist_n >= 1u);
        TEST_ASSERT_EQUAL_UINT64(2u, FR_ST.drain_drops_hist[0]);
        TEST_ASSERT_EQUAL_UINT8(1u, R_REC.pending_len);
        TEST_ASSERT_EQUAL_UINT64(2u, R_REC.last_cut_capture_drops);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_rec_rebase_capture_epoch(&R_REC, &R_CAP));
    TEST_ASSERT_EQUAL_UINT64(0u, R_REC.last_cut_capture_drops);
    TEST_ASSERT_EQUAL_UINT64(0u, R_REC.last_sync_cap_drops);
    TEST_ASSERT_EQUAL_UINT64(0u, R_REC.carried_capture_drops);
    /* Pending A preserved with its frozen delta across rebase. */
    TEST_ASSERT_EQUAL_UINT8(1u, R_REC.pending_len);
    TEST_ASSERT_EQUAL_UINT64(2u, R_REC.pending[R_REC.pending_head].drops);
    /* Capture re-init restarts the counters at 0 (init_once). */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_init(&R_CAP, &FR_DRIVER,
                                                     &FR_DRV, &R_SENSOR,
                                                     1u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_start(&R_CAP));
    R_REC.cap_rebased = 0u;
    FR_ST.drain_rc = VDOG_OK;
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(2000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(2000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(2000u);
    (void)vdog_capture_step(&R_CAP);
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        /* Pending retry republishes A (2), then B cuts with 3. */
        TEST_ASSERT_TRUE(FR_ST.drain_hist_n >= 3u);
        TEST_ASSERT_EQUAL_UINT64(2u, FR_ST.drain_drops_hist[1]);
        TEST_ASSERT_EQUAL_UINT64(3u,
                                 FR_ST.drain_drops_hist[FR_ST.drain_hist_n - 1u]);
        TEST_ASSERT_EQUAL_UINT8(0u, R_REC.pending_len);
        TEST_ASSERT_EQUAL_UINT8(0u, R_W.final_q_len);
        w_check_invariant();
    }
}

void test_rec_v2_idle_sync_fault_close_freezes_boundary(void)
{
    int faults_before;
    REC_MAX_UNPERSISTED_US = 600000ull;
    rec_up(0u);
    REC_MAX_UNPERSISTED_US = 0u;
    FFS_clock = 1000000ull;
    rec_feed_pump(1000000u);
    FFS_clock = 1400000ull;
    rec_feed_pump(1400000u); /* dirty, unpersisted */
    /* Two Producer drops before the idle-sync fault-close. */
    fr_feed_valid(1400000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(1400000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    faults_before = FR_ST.on_fault_calls;
    /* Advance past both the 1 s sync deadline and the unpersisted
     * budget: the idle sync completes but durability_check
     * fault-closes and publishes the clip. The next lock take
     * after the pop take (the would-be close metrics read in the
     * old code) fails; the frozen pop boundary must still
     * publish 2. */
    FFS_clock = 2400000ull;
    FR_ST.lock_fail_on = FR_ST.lock_takes + 2;
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2400000u, &did);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, (int)vdog_segment_state(&R_W));
    TEST_ASSERT_TRUE(FR_ST.on_fault_calls > faults_before);
    TEST_ASSERT_EQUAL_UINT64(2u, R_REC.last_cut_capture_drops);
    TEST_ASSERT_TRUE(FR_ST.drain_hist_n >= 1u);
    TEST_ASSERT_EQUAL_UINT64(2u, FR_ST.drain_drops_hist[0]);
    TEST_ASSERT_EQUAL_UINT8(0u, R_REC.pending_len);
    /* Three more Producer drops must not be charged to the
     * closed clip: no unresolved entry re-samples them. */
    fr_feed_valid(1000000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(1000000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(1000000u);
    (void)vdog_capture_step(&R_CAP);
    TEST_ASSERT_EQUAL_UINT64(2u, R_REC.last_cut_capture_drops);
    /* Next clip (fresh segment, recorder baselines kept) gets 3. */
    R_SCFG.duration_target_us = 1000u;
    R_SCFG.clip_seq_start = 1u; /* distinct clip ID from the faulted clip */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&R_W, &R_SD, &R_SCFG));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&R_W));
    rec_feed_pump(2400000u);
    rec_feed_pump(3400000u);
    TEST_ASSERT_TRUE(FR_ST.drain_hist_n >= 2u);
    TEST_ASSERT_EQUAL_UINT64(3u,
                             FR_ST.drain_drops_hist[FR_ST.drain_hist_n - 1u]);
}

void test_rec_v3_shared_publication_budget(void)
{
    int before;
    rec_up(1000u);
    FR_ST.drain_rc = VDOG_ERR_INVALID_ARG;
    rec_feed_pump(0u);
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    fr_feed_valid(1000u);
    (void)vdog_capture_step(&R_CAP);
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_EQUAL_UINT8(1u, R_REC.pending_len);
    }
    /* One failed supervisor drain in this iteration: the pump
     * may make at most one more attempt (total 2). */
    FR_ST.sup_pub_attempts = 1;
    before = FR_ST.drain_calls;
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_EQUAL_INT(2, FR_ST.drain_calls - before);
        TEST_ASSERT_EQUAL_UINT8(1u, R_REC.pending_len);
    }
    /* Remaining retry completes next iteration. */
    FR_ST.drain_rc = VDOG_OK;
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 3000u, &did);
        TEST_ASSERT_EQUAL_UINT8(0u, R_REC.pending_len);
        TEST_ASSERT_EQUAL_UINT8(0u, R_W.final_q_len);
    }
}

/* Round 6 X-family (core) */
void test_rec_x2_carry_accumulates_across_rebases(void)
{
    /* Two consecutive camera rebases: 2 unattributed drops in the
     * first epoch, then 3 in the second. The second rebase must
     * ACCUMULATE (carried 2 -> 5), never overwrite (3). The first
     * cut of the next epoch then publishes all 5 exactly once.
     * Every queued frame is pumped (written) before its rebase,
     * so capture re-init discards no unaccounted frame. */
    rec_up(100000u); /* no cut until the final pump */
    FR_ST.drain_rc = VDOG_OK;
    rec_feed_pump(0u);
    /* First epoch: queued frame + 2 tie drops, then pump it. */
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did);
        TEST_ASSERT_EQUAL_UINT8(1u, did);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_rec_rebase_capture_epoch(&R_REC, &R_CAP));
    TEST_ASSERT_EQUAL_UINT64(2u, R_REC.carried_capture_drops);
    /* Capture re-init (hk_cam_init clears cap_rebased on success). */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_init(&R_CAP, &FR_DRIVER,
                                                      &FR_DRV, &R_SENSOR,
                                                      1u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_start(&R_CAP));
    R_REC.cap_rebased = 0u;
    /* Second epoch: queued frame + 3 tie drops, then pump it. */
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    fr_feed_valid(2000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_DROP_TS_TIE,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did);
        TEST_ASSERT_EQUAL_UINT8(1u, did);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_rec_rebase_capture_epoch(&R_REC, &R_CAP));
    TEST_ASSERT_EQUAL_UINT64(5u, R_REC.carried_capture_drops);
    /* Next epoch: a duration cut publishes the accumulated 5. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_init(&R_CAP, &FR_DRIVER,
                                                      &FR_DRV, &R_SENSOR,
                                                      1u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_start(&R_CAP));
    R_REC.cap_rebased = 0u;
    R_W.cfg.duration_target_us = 1000u;
    fr_feed_valid(3000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 3000u, &did);
        TEST_ASSERT_TRUE(FR_ST.drain_hist_n >= 1u);
        TEST_ASSERT_EQUAL_UINT64(5u,
                                 FR_ST.drain_drops_hist[FR_ST.drain_hist_n - 1u]);
        TEST_ASSERT_EQUAL_UINT64(0u, R_REC.carried_capture_drops);
        w_check_invariant();
    }
}

void test_rec_y3_shared_consume_capture_drops(void)
{
    /* Round 7: ONE shared carry-consuming primitive. 2 carried + 3 new
     * -> 5 exactly once; a repeat at the same cur charges 0; a
     * regressed cur still consumes the carry. */
    rec_up(1000u);
    R_REC.carried_capture_drops = 2u;
    R_REC.last_cut_capture_drops = 0u;
    TEST_ASSERT_EQUAL_UINT64(5u,
                             vdog_rec_consume_capture_drops(&R_REC, 3u));
    TEST_ASSERT_EQUAL_UINT64(0u, R_REC.carried_capture_drops);
    TEST_ASSERT_EQUAL_UINT64(3u, R_REC.last_cut_capture_drops);
    TEST_ASSERT_EQUAL_UINT64(0u,
                             vdog_rec_consume_capture_drops(&R_REC, 3u));
    R_REC.carried_capture_drops = 4u;
    TEST_ASSERT_EQUAL_UINT64(4u,
                             vdog_rec_consume_capture_drops(&R_REC, 1u));
    TEST_ASSERT_EQUAL_UINT64(0u, R_REC.carried_capture_drops);
    TEST_ASSERT_EQUAL_UINT64(1u, R_REC.last_cut_capture_drops);
}

void test_rec_r8_clean_retained_stop_folds(void)
{
    /* Round 8 BLOCKER: a clean VDOG_OK append stranded by a release
     * lock timeout must carry RETAINED (not NONE), so the stop-door
     * commit credits written exactly once. Pump retry also times
     * out; the commit then publishes enqueued==1, written==1,
     * in_flight==0, held==0, frames_retained==1, with no durability
     * error, and a subsequent refresh recomputes written absolutely
     * without double-counting. */
    rec_up(0u);
    fr_feed_valid(1000u);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&R_CAP));
    FR_ST.lock_fail_on = FR_ST.lock_takes + 2;
    {
        uint8_t did = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_rec_pump(&R_REC, &R_CAP, &R_W, 1000u, &did));
        TEST_ASSERT_EQUAL_UINT8(1u, did);
        TEST_ASSERT_EQUAL_UINT8(1u, R_REC.pending_release_valid);
        TEST_ASSERT_EQUAL_UINT8(VDOG_REC_OUTCOME_RETAINED,
                                R_REC.pending_release_outcome);
        TEST_ASSERT_EQUAL_UINT8(1u, R_REC.pending_release_retained_clean);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().written);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().in_flight);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().sync_durability_errors);
        {
            vdog_segment_metrics_t sm;
            TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &sm));
            TEST_ASSERT_EQUAL_UINT64(1u, sm.frames_retained);
        }
        w_check_invariant();
    }
    FR_ST.lock_fail_on = FR_ST.lock_takes + 1;
    {
        uint8_t did = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_STATE,
                              vdog_rec_pump(&R_REC, &R_CAP, &R_W, 2000u, &did));
        TEST_ASSERT_EQUAL_UINT8(1u, R_REC.pending_release_valid);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().written);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().in_flight);
        w_check_invariant();
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_rec_commit_pending_release(&R_REC, &R_CAP));
    TEST_ASSERT_EQUAL_UINT8(0u, R_REC.pending_release_valid);
    TEST_ASSERT_EQUAL_UINT8(0u, R_REC.pending_release_outcome);
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_consumer_held(&R_CAP));
    {
        vdog_segment_metrics_t sm;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &sm));
        TEST_ASSERT_EQUAL_UINT64(1u, sm.frames_retained);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().enqueued);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().written);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().in_flight);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().sync_durability_errors);
        w_check_invariant();
    }
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, 3000u, &did);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().enqueued);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().written);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().in_flight);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().sync_durability_errors);
        w_check_invariant();
    }
}

/* Round 9 BLOCKER: a writer-side drop stranded by a release lock
 * timeout must carry WRITER_DROP (not NONE), so the stop-door commit
 * credits drop_on_flush exactly once. Modes: 0 = timestamp,
 * 1 = size, 2 = malformed. Each runs two release timeouts (initial
 * append, then the pump retry), then a direct commit, then a
 * subsequent refresh that recomputes drop_on_flush absolutely. */
static void r9_writer_drop_check(int mode)
{
    uint64_t exp_enqueued = (mode == 0) ? 2u : 1u;
    uint64_t exp_written = (mode == 0) ? 1u : 0u;
    uint64_t pump_t = (mode == 0) ? 2000u : 1000u;
    int exp_rc = (mode == 0) ? VDOG_SEG_DROPPED_TS :
                 (mode == 1) ? VDOG_SEG_DROPPED_SIZE :
                               VDOG_SEG_DROPPED_MALFORMED;
    rec_up(0u);
    if (mode == 0) {
        rec_feed_pump(1000u);
        fr_feed_valid(2000u);
        TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                              vdog_capture_step(&R_CAP));
        R_W.last_abs_t_us = 2000u;
        R_W.have_ts = 1u;
    } else if (mode == 1) {
        R_W.cfg.payload_limit = 10u;
        fr_feed_valid(1000u);
        TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                              vdog_capture_step(&R_CAP));
    } else {
        /* Capture validation would reject a malformed frame before
         * enqueue, so inject it white-box (as C2 primes the segment
         * anchor) to reach the segment's defence-in-depth drop. */
        static const uint8_t bad[] = {0x00u, 0x00u, 0x00u, 0x00u};
        R_CAP.slots[0].data = bad;
        R_CAP.slots[0].len = sizeof(bad);
        R_CAP.slots[0].t_us = 1000u;
        R_CAP.slots[0].token = (void *)(uintptr_t)0x99u;
        R_CAP.slots[0].serial = 0u;
        R_CAP.queue_len = 1u;
        R_CAP.m.frames_accepted = 1u;
        R_CAP.m.retained_frames = 1u;
        R_CAP.m.first_retained_t_us = 1000u;
        R_CAP.m.last_retained_t_us = 1000u;
    }
    FR_ST.lock_fail_on = FR_ST.lock_takes + 2;
    {
        uint8_t did = 0u;
        TEST_ASSERT_EQUAL_INT(exp_rc,
                              vdog_rec_pump(&R_REC, &R_CAP, &R_W, pump_t,
                                            &did));
        TEST_ASSERT_EQUAL_UINT8(1u, did);
        TEST_ASSERT_EQUAL_UINT8(1u, R_REC.pending_release_valid);
        TEST_ASSERT_EQUAL_UINT8(VDOG_REC_OUTCOME_WRITER_DROP,
                                R_REC.pending_release_outcome);
        TEST_ASSERT_EQUAL_UINT8(0u, rec_snap().drop_on_flush);
        TEST_ASSERT_EQUAL_UINT64(exp_enqueued, rec_snap().enqueued);
        TEST_ASSERT_EQUAL_UINT64(exp_written, rec_snap().written);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().in_flight);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().sync_durability_errors);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().write_failed);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().dropped_no_headroom);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().dropped_on_shutdown);
        {
            vdog_segment_metrics_t sm;
            TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&R_W, &sm));
            TEST_ASSERT_EQUAL_UINT64(exp_written, sm.frames_retained);
            TEST_ASSERT_EQUAL_UINT64(
                1u, sm.frames_dropped_ts + sm.frames_dropped_size +
                        sm.frames_dropped_bad);
            if (mode == 0) {
                TEST_ASSERT_EQUAL_UINT64(1u, sm.frames_dropped_ts);
            } else if (mode == 1) {
                TEST_ASSERT_EQUAL_UINT64(1u, sm.frames_dropped_size);
            } else {
                TEST_ASSERT_EQUAL_UINT64(1u, sm.frames_dropped_bad);
            }
        }
        w_check_invariant();
    }
    FR_ST.lock_fail_on = FR_ST.lock_takes + 1;
    {
        uint8_t did = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAPTURE_STATE,
                              vdog_rec_pump(&R_REC, &R_CAP, &R_W,
                                            pump_t + 1000u, &did));
        TEST_ASSERT_EQUAL_UINT8(1u, R_REC.pending_release_valid);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().drop_on_flush);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().in_flight);
        w_check_invariant();
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_rec_commit_pending_release(&R_REC, &R_CAP));
    TEST_ASSERT_EQUAL_UINT8(0u, R_REC.pending_release_valid);
    TEST_ASSERT_EQUAL_UINT8(0u, R_REC.pending_release_outcome);
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_consumer_held(&R_CAP));
    {
        TEST_ASSERT_EQUAL_UINT64(exp_enqueued, rec_snap().enqueued);
        TEST_ASSERT_EQUAL_UINT64(exp_written, rec_snap().written);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().drop_on_flush);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().in_flight);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().sync_durability_errors);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().write_failed);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().dropped_no_headroom);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().dropped_on_shutdown);
        w_check_invariant();
    }
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&R_REC, &R_CAP, &R_W, pump_t + 2000u, &did);
        TEST_ASSERT_EQUAL_UINT64(exp_enqueued, rec_snap().enqueued);
        TEST_ASSERT_EQUAL_UINT64(exp_written, rec_snap().written);
        TEST_ASSERT_EQUAL_UINT64(1u, rec_snap().drop_on_flush);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().in_flight);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().sync_durability_errors);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().write_failed);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().dropped_no_headroom);
        TEST_ASSERT_EQUAL_UINT64(0u, rec_snap().dropped_on_shutdown);
        w_check_invariant();
    }
}

void test_rec_r9_writer_drop_ts_stop_folds(void)
{
    r9_writer_drop_check(0);
}

void test_rec_r9_writer_drop_size_stop_folds(void)
{
    r9_writer_drop_check(1);
}

void test_rec_r9_writer_drop_malformed_stop_folds(void)
{
    r9_writer_drop_check(2);
}

extern int vdog_recorder_cpp_smoke(void);
void test_rec_cpp_smoke(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_recorder_cpp_smoke());
}
#endif /* !ESP_PLATFORM */
