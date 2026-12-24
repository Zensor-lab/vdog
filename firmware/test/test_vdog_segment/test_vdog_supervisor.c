#ifndef ESP_PLATFORM

#include <string.h>

#include "unity.h"

#include "fake_supervisor_hooks.h"
#include "vdog_diag.h"
#include "vdog_indication.h"
#include "vdog_salvage.h"
#include "vdog_settings.h"
#include "vdog_supervisor.h"

static void make_sup(fake_sup_t *f, vdog_supervisor_t *s,
                     vdog_sup_hooks_t *hooks, vdog_sup_cfg_t *cfg)
{
    fake_sup_init(f);
    fake_sup_bind(f, hooks);
    fake_sup_set_cfg(cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_supervisor_init(s, hooks, cfg));
}

void test_sup_a1_init_zeroes_the_instance_except_its_stamp(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_metrics_t m;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(SUP_BOOTING, s.state);
    TEST_ASSERT_EQUAL_UINT8(0, s.boot_id[0]);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_metrics(&s, &m));
    TEST_ASSERT_EQUAL_UINT64(0, m.boot_attempts);
}

void test_sup_a2_init_twice_leaves_the_second_inits_policy(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    cfg.max_step_retries = 2u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_supervisor_init(&s, &hooks, &cfg));
    TEST_ASSERT_EQUAL_UINT32(2, s.cfg.max_step_retries);
    TEST_ASSERT_EQUAL_INT(SUP_BOOTING, s.state);
}

void test_sup_a3_the_instance_fits_the_frozen_budget(void)
{
    TEST_ASSERT_TRUE(sizeof(vdog_supervisor_t) <= 1024u);
    TEST_ASSERT_TRUE(sizeof(vdog_power_t) <= 128u);
    TEST_ASSERT_TRUE(sizeof(vdog_indication_t) <= 256u);
    TEST_ASSERT_TRUE(sizeof(vdog_diag_t) <= 256u);
    TEST_ASSERT_EQUAL_UINT(80u, (unsigned)sizeof(vdog_sup_metrics_t));
    TEST_ASSERT_EQUAL_UINT(80u, (unsigned)sizeof(vdog_diag_metrics_t));
}

void test_sup_a4_null_hook_in_any_slot_refuses_config(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    fake_sup_init(&f);
    fake_sup_bind(&f, &hooks);
    fake_sup_set_cfg(&cfg);
    hooks.cam_init = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_CONFIG,
                          vdog_supervisor_init(&s, &hooks, &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_supervisor_init(NULL, &hooks, &cfg));
}

void test_sup_a5_bad_retry_bounds_refuse_config(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    fake_sup_init(&f);
    fake_sup_bind(&f, &hooks);
    fake_sup_set_cfg(&cfg);
    cfg.max_step_retries = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_CONFIG,
                          vdog_supervisor_init(&s, &hooks, &cfg));
    fake_sup_set_cfg(&cfg);
    cfg.retry_backoff_us = 1000001ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_CONFIG,
                          vdog_supervisor_init(&s, &hooks, &cfg));
}

void test_sup_b1_happy_path_boot_order_is_pinned(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    static const int want[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    uint32_t i;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT32(11, f.log_len);
    for (i = 0u; i < 11u; ++i) {
        TEST_ASSERT_EQUAL_INT(want[i], f.log[i]);
    }
    TEST_ASSERT_EQUAL_STRING("112131415161718191a1b1c1d1e1f101",
                             f.seg_init_boot_id);
}

void test_sup_b2_settle_precedes_salvage(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_TRUE(f.log[6] == 7 && f.log[7] == 8);
}

void test_sup_b3_settings_failure_stops_boot(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    int code = 0;

    make_sup(&f, &s, &hooks, &cfg);
    f.settings_rc[0] = VDOG_ERR_SETTINGS_DAMAGE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_DAMAGE, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(0, f.sd_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_error(&s, &code));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_DAMAGE, code);
    {
        vdog_sup_snapshot_t snap;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
        TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_BOOT_INIT, snap.fault_code);
    }
}

void test_sup_b4_clock_failure_stops_boot(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.clock_rc[0] = VDOG_ERR_INVALID_ARG;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(0, f.cam_calls);
    {
        vdog_sup_snapshot_t snap;
        int code = 0;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
        TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_BOOT_INIT, snap.fault_code);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_error(&s, &code));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, code);
    }
}

void test_sup_b5_entropy_exhaustion_latches_boot_id(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;
    int code_dummy = 0;

    make_sup(&f, &s, &hooks, &cfg);
    f.entropy_rc[0] = -1;
    f.entropy_rc[1] = -1;
    f.entropy_rc[2] = -1;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_BOOTING, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NONE, snap.fault_code);
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_tick(&s));
    f.now_us = 3000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_BOOT_ID, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_FAULT, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_BOOT_INIT, snap.fault_code);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_error(&s, &code_dummy));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_BOOT_ID, code_dummy);
    TEST_ASSERT_EQUAL_UINT32(0, f.seg_init_calls);
}

void test_sup_b6_entropy_error_or_all_zero_refuses(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    uint32_t i;

    make_sup(&f, &s, &hooks, &cfg);
    for (i = 0u; i < 16u; ++i) {
        f.entropy_bytes[i] = 0u;
    }
    f.entropy_rc[0] = VDOG_OK;
    f.entropy_rc[1] = VDOG_OK;
    f.entropy_rc[2] = VDOG_OK;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_boot(&s));
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_tick(&s));
    f.now_us = 3000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_BOOT_ID, vdog_sup_tick(&s));
}

void test_sup_b7_salvage_budget_resumes(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.salvage_rc[0] = VDOG_ERR_SALVAGE_BUDGET;
    f.salvage_rc[1] = VDOG_ERR_SALVAGE_BUDGET;
    f.salvage_rc[2] = VDOG_OK;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(3, f.salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
}

void test_sup_b8_salvage_refusal_is_recovery_required(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    f.salvage_rc[0] = VDOG_ERR_SALVAGE_NO_PREFIX;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_NO_PREFIX, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_RECOVERY_REQUIRED,
                          snap.fault_code);
}

void test_sup_b9_salvage_pass_exhaustion_latches(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    cfg.salvage_max_passes = 2u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_supervisor_init(&s, &hooks, &cfg));
    f.salvage_rc[0] = VDOG_ERR_SALVAGE_BUDGET;
    f.salvage_rc[1] = VDOG_ERR_SALVAGE_BUDGET;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BUDGET, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(2, f.salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
}

void test_sup_b10_cam_exhaustion_and_tick_recovery(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    f.cam_rc[0] = -1;
    f.cam_rc[1] = -1;
    f.cam_rc[2] = -1;
    f.cam_rc[3] = VDOG_OK;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_boot(&s));
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_tick(&s));
    f.now_us = 3000000ull;
    TEST_ASSERT_EQUAL_INT(-1, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_CAM_FAULT, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_CAM_INIT, snap.fault_code);
    f.now_us = 4000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
}

void test_sup_b11_no_headroom_maps_to_storage_full(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    f.seg_begin_rc[0] = VDOG_ERR_SEG_NO_HEADROOM;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_NO_HEADROOM, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FULL, snap.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NO_EVICTABLE, snap.fault_code);
}

void test_sup_b12_tick_before_deadline_does_no_work(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.sd_rc[0] = VDOG_ERR_SD_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.sd_calls);
    f.now_us = 1100000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.sd_calls);
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
}

void test_sup_b13_sd_mount_truthful_split(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    f.sd_rc[0] = VDOG_ERR_SD_UNSUPPORTED;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_UNSUPPORTED, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.sd_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_UNSUPPORTED_FS, snap.fault_code);

    make_sup(&f, &s, &hooks, &cfg);
    f.sd_rc[0] = VDOG_ERR_SD_NO_CARD;
    f.sd_rc[1] = VDOG_ERR_SD_NO_CARD;
    f.sd_rc[2] = VDOG_ERR_SD_NO_CARD;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_boot(&s));
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_tick(&s));
    f.now_us = 3000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_CARD, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NO_CARD, snap.fault_code);
}

void test_sup_b14_settings_codes_never_minus_162(void)
{
    static const int codes[] = {
        VDOG_ERR_SETTINGS_DAMAGE, VDOG_ERR_SETTINGS_BACKEND,
        VDOG_ERR_SETTINGS_UNSUPPORTED, VDOG_ERR_SETTINGS_MIGRATION,
        VDOG_ERR_SETTINGS_FULL, VDOG_ERR_INVALID_ARG
    };
    uint32_t i;

    for (i = 0u; i < 6u; ++i) {
        fake_sup_t f;
        vdog_supervisor_t s;
        vdog_sup_hooks_t hooks;
        vdog_sup_cfg_t cfg;

        make_sup(&f, &s, &hooks, &cfg);
        f.settings_rc[0] = codes[i];
        TEST_ASSERT_EQUAL_INT(codes[i], vdog_sup_boot(&s));
        TEST_ASSERT_EQUAL_INT(SUP_FAULT, s.state);
        {
            vdog_sup_snapshot_t snap;
            int code = 0;
            TEST_ASSERT_EQUAL_INT(VDOG_OK,
                                  vdog_sup_snapshot(&s, &snap));
            TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_BOOT_INIT,
                                  snap.fault_code);
            TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_error(&s, &code));
            TEST_ASSERT_EQUAL_INT(codes[i], code);
        }
    }
}

void test_sup_b15_ten_cold_boots_distinct_ids(void)
{
    uint32_t boot;
    char seen[10][33];

    for (boot = 0u; boot < 10u; ++boot) {
        fake_sup_t f;
        vdog_supervisor_t s;
        vdog_sup_hooks_t hooks;
        vdog_sup_cfg_t cfg;
        uint32_t i;

        make_sup(&f, &s, &hooks, &cfg);
        for (i = 0u; i < 16u; ++i) {
            f.entropy_bytes[i] = (uint8_t)(boot + 1u + i * 7u);
        }
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
        TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
        memcpy(seen[boot], s.boot_id, 33);
    }
    {
        uint32_t a, b;
        for (a = 0u; a < 10u; ++a) {
            for (b = a + 1u; b < 10u; ++b) {
                TEST_ASSERT_TRUE(strcmp(seen[a], seen[b]) != 0);
            }
        }
    }
}

void test_sup_c1_snapshot_before_settings_load(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;
    vdog_supervisor_t uninit;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT8(0, snap.has_settings_revision);
    memset(&uninit, 0, sizeof(uninit));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE,
                          vdog_sup_snapshot(&uninit, &snap));
}

void test_sup_c2_persisted_flag_is_truthful(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.rec_persisted = 0u;
    f.rec_frames = 2u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT32(0, snap.persisted);
    TEST_ASSERT_TRUE(snap.has_clip_id);
    f.rec_persisted = 2u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT32(2, snap.persisted);
}

void test_sup_c3_unmounted_storage_is_null(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT8(0, snap.has_storage);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT8(1, snap.has_storage);
    TEST_ASSERT_EQUAL_UINT64(32000000000ull, snap.storage.total_bytes);
}

void test_sup_c4_measured_zero_free_is_zero(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    f.capacity.free_bytes = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT8(1, snap.has_storage);
    TEST_ASSERT_EQUAL_UINT64(0, snap.storage.free_bytes);
}

void test_sup_c5_unknown_utc_keeps_clock_known_zero(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT8(0, snap.clock_known);
    TEST_ASSERT_EQUAL_UINT64(7, snap.settings_revision);
    TEST_ASSERT_EQUAL_UINT8(1, snap.has_settings_revision);
}

void test_sup_c6_clip_id_only_when_recording(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT8(0, snap.has_clip_id);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT8(1, snap.has_clip_id);
}

void test_sup_c7_fault_code_none_when_healthy(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NONE, snap.fault_code);
}

void test_sup_d1_shutdown_close_and_bounded_drain(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.drain_rc[0] = VDOG_OK;
    f.drain_rc[1] = VDOG_ERR_SEG_STATE;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT32(2, f.drain_calls);
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
}

void test_sup_d2_drain_failure_latches_fault(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.drain_rc[0] = VDOG_ERR_SEG_WRITE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_WRITE,
                          vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
}

void test_sup_d3_shutdown_empty_queue_is_clean(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.drain_rc[0] = VDOG_ERR_SEG_STATE;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_UINT32(1, f.drain_calls);
}

void test_sup_d4_double_shutdown_idempotent(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.drain_rc[0] = VDOG_ERR_SEG_STATE;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_close_calls);
}

void test_sup_d5_low_power_close_sets_fault_code(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.drain_rc[0] = VDOG_ERR_SEG_STATE;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_LOW_POWER, snap.fault_code);
}

void test_sup_d6_shutdown_non_recording_skips_close(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_UINT32(0, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT32(0, f.drain_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NONE, snap.fault_code);
}

void test_sup_d7_request_fault_latches_and_readable(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sup_request_fault(&s, VDOG_SUP_FAULT_SD_IO));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, snap.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_SD_IO, snap.fault_code);
}

void test_sup_d8_card_pull_and_reinsertion(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_removed(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.abort_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.card_removed_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NO_CARD, snap.fault_code);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
}

void test_sup_d9_storage_full_auto_resume(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.seg_begin_rc[0] = VDOG_ERR_SEG_NO_HEADROOM;
    f.seg_begin_rc[1] = VDOG_OK;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_NO_HEADROOM, vdog_sup_boot(&s));
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
}

void test_sup_e1_radio_enable_keeps_recording(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t before, after;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &before));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_radio_set_enabled(&s, 1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &after));
    TEST_ASSERT_EQUAL_INT(before.state, after.state);
    TEST_ASSERT_TRUE(strcmp(before.clip_id, after.clip_id) == 0);
}

void test_sup_e2_radio_events_call_no_segment_hooks(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    uint32_t begins;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    begins = f.seg_begin_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_radio_activity(&s, 42ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_radio_idle_expired(&s));
    TEST_ASSERT_EQUAL_UINT32(begins, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.radio_activity_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.radio_idle_calls);
}

void test_sup_e3_radio_refusal_maps_minus_177(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.radio_enabled_rc = -1;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_RADIO,
                          vdog_sup_radio_set_enabled(&s, 1));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
}

void test_sup_e4_radio_off_by_default(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(0, f.radio_calls);
}

void test_sup_f8_power_sample_only_on_cadence(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    /* Boot never samples power; tick samples at most once
     * per cam_recovery_period_us (1 s). */
    TEST_ASSERT_EQUAL_UINT32(0, f.power_calls);
    f.now_us = 1100000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.power_calls);
    f.now_us = 1500000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.power_calls);
    f.now_us = 2200000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(2, f.power_calls);
}

void test_sup_g1_absent_power_yields_null_status(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.power_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT32(1, f.power_calls);
    TEST_ASSERT_EQUAL_UINT8(0, snap.power.has_mv);
    TEST_ASSERT_EQUAL_UINT8(0, snap.power.has_external);
}

void test_sup_g2_power_refusal_does_not_fake(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.power_rc[0] = VDOG_ERR_SUP_POWER;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.power_calls);
    f.now_us = 1500000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.power_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT32(1, f.power_calls);
    TEST_ASSERT_EQUAL_UINT8(0, snap.power.has_mv);
}

void test_sup_r1_no_evictable_fault_closes_writer(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_fault(
                               &s, VDOG_SUP_FAULT_NO_EVICTABLE));
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT8(0, f.writer_open);
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FULL, s.state);
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT32(2, f.seg_begin_calls);
}

void test_sup_r1_sd_io_fault_aborts_writer(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sup_request_fault(&s, VDOG_SUP_FAULT_SD_IO));
    TEST_ASSERT_EQUAL_UINT32(1, f.abort_calls);
    TEST_ASSERT_EQUAL_UINT32(0, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT8(0, f.writer_open);
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_UINT32(0, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT32(2, f.drain_calls);
}

void test_sup_r1_cam_fault_closes_writer(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_fault(
                               &s, VDOG_SUP_FAULT_CAM_INIT));
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT8(0, f.writer_open);
    TEST_ASSERT_EQUAL_INT(SUP_CAM_FAULT, s.state);
}

void test_sup_r1_failed_close_keeps_ownership_for_shutdown(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.seg_close_rc[0] = VDOG_ERR_SEG_WRITE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_WRITE,
                          vdog_sup_request_fault(&s,
                                                 VDOG_SUP_FAULT_NO_EVICTABLE));
    TEST_ASSERT_EQUAL_UINT8(1, s.writer_active);
    TEST_ASSERT_EQUAL_UINT8(1, f.writer_open);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_UINT32(2, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT8(0, f.writer_open);
    TEST_ASSERT_EQUAL_UINT32(2, f.drain_calls);
}

void test_sup_r1_shutdown_drains_inactive_mounted_queue(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.seg_begin_rc[0] = VDOG_ERR_SEG_NO_HEADROOM;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_NO_HEADROOM, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT8(1, s.segment_initialized);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_UINT32(0, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT32(2, f.drain_calls);
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
}

void test_sup_r1_storage_full_defers_only_no_headroom(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    f.seg_begin_rc[0] = VDOG_ERR_SEG_NO_HEADROOM;
    f.seg_begin_rc[1] = VDOG_ERR_SEG_NO_HEADROOM;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_NO_HEADROOM, vdog_sup_boot(&s));
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FULL, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NO_EVICTABLE, snap.fault_code);
    f.now_us = 2100000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(2, f.seg_begin_calls);
}

void test_sup_r1_storage_full_propagates_other_failures(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;
    int code = 0;

    make_sup(&f, &s, &hooks, &cfg);
    f.seg_begin_rc[0] = VDOG_ERR_SEG_NO_HEADROOM;
    f.seg_begin_rc[1] = VDOG_ERR_SEG_WRITE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_NO_HEADROOM, vdog_sup_boot(&s));
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_WRITE, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_SD_IO, snap.fault_code);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_error(&s, &code));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_WRITE, code);
    f.now_us = 3000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(2, f.seg_begin_calls);
}

void test_sup_r1_segment_init_failure_is_boot_init(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;
    int code = 0;

    make_sup(&f, &s, &hooks, &cfg);
    f.seg_init_rc[0] = VDOG_ERR_INVALID_ARG;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_CONFIG, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_FAULT, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_BOOT_INIT, snap.fault_code);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_error(&s, &code));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_CONFIG, code);
}

void test_sup_r1_repeat_boot_respects_deadline(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.sd_rc[0] = VDOG_ERR_SD_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.sd_calls);
    f.now_us = 1100000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.sd_calls);
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(2, f.sd_calls);
}

void test_sup_r1_early_card_handlers_are_refused(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE,
                          vdog_sup_on_card_removed(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE,
                          vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_UINT32(0, f.abort_calls);
    TEST_ASSERT_EQUAL_UINT32(0, f.card_removed_calls);
    TEST_ASSERT_EQUAL_UINT32(0, f.sd_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE,
                          vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.sd_calls);
}

void test_sup_r1_power_cache_and_snapshot_never_samples(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    f.power_sample.has_mv = 1;
    f.power_sample.mv = 3300u;
    f.power_sample.calibrated = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT32(0, f.power_calls);
    TEST_ASSERT_EQUAL_UINT8(0, snap.power.has_mv);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(0, f.power_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.power_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_UINT32(1, f.power_calls);
    TEST_ASSERT_EQUAL_UINT8(1, snap.power.has_mv);
    TEST_ASSERT_EQUAL_UINT32(3300, snap.power.mv);
    f.now_us = 1500000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.power_calls);
}

void test_sup_r1_low_power_close_and_drain(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;

    make_sup(&f, &s, &hooks, &cfg);
    cfg.low_power_mv = 3400u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_supervisor_init(&s, &hooks, &cfg));
    f.power_sample.has_mv = 1;
    f.power_sample.mv = 3300u;
    f.power_sample.calibrated = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT32(2, f.drain_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_LOW_POWER, snap.fault_code);
}

void test_sup_r1_power_sampled_in_fault_state(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.settings_rc[0] = VDOG_ERR_SETTINGS_DAMAGE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_DAMAGE, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(0, f.power_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.power_calls);
    TEST_ASSERT_EQUAL_INT(SUP_FAULT, s.state);
}

#endif /* ESP_PLATFORM */
