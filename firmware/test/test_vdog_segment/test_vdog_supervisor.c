#ifndef ESP_PLATFORM

#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "fake_fs.h"
#include "fake_supervisor_hooks.h"
#include "vdog_diag.h"
#include "vdog_indication.h"
#include "vdog_pruner.h"
#include "vdog_salvage.h"
#include "vdog_sd.h"
#include "vdog_segment.h"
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
    /* B-02: one bounded pass per sup_run - a BUDGET park returns
     * (the Writer feeds the TWDT between passes) instead of
     * looping synchronously through every pass. */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.salvage_calls);
    /* Parked between salvage passes in SUP_RECOVERING; sup_boot
     * resumes it (B-02). */
    TEST_ASSERT_EQUAL_INT(SUP_RECOVERING, s.state);
    f.now_us = 1100000ull; /* before the 250 ms park deadline */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.salvage_calls);
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(2, f.salvage_calls);
    f.now_us = 3000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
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
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.salvage_calls);
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BUDGET, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(2, f.salvage_calls);
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
}

void test_sup_x1_salvage_pass_per_writer_feed(void)
{
    /* Fake-clock proof (B-02 / R1-01): each salvage pass simulates
     * 4 s of work, below the 5 s TWDT interval. The supervisor must
     * return after ONE pass so the Writer can feed between passes;
     * a synchronous loop would let one sup_boot call consume
     * 12 s of simulated work with no feed in between. The park
     * deadline is taken from post-pass time (R1-01), so the Writer
     * waits out the 250 ms backoff after each pass before ticking. */
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    uint64_t feeds[4];
    uint64_t max_gap = 0u;
    uint32_t i;

    make_sup(&f, &s, &hooks, &cfg);
    f.salvage_rc[0] = VDOG_ERR_SALVAGE_BUDGET;
    f.salvage_rc[1] = VDOG_ERR_SALVAGE_BUDGET;
    f.salvage_rc[2] = VDOG_OK;
    f.salvage_advance_us = 4000000ull;
    feeds[0] = f.now_us; /* Writer feeds before sup_boot */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.salvage_calls);
    f.now_us += 300000ull; /* past the post-pass 250 ms deadline */
    feeds[1] = f.now_us;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(2, f.salvage_calls);
    f.now_us += 300000ull;
    feeds[2] = f.now_us;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(3, f.salvage_calls);
    feeds[3] = f.now_us;
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    for (i = 1u; i < 4u; ++i) {
        TEST_ASSERT_TRUE(feeds[i] > feeds[i - 1u]); /* forward progress */
        if (feeds[i] - feeds[i - 1u] > max_gap) {
            max_gap = feeds[i] - feeds[i - 1u];
        }
    }
    TEST_ASSERT_TRUE(max_gap <= 4999999ull);
    TEST_ASSERT_EQUAL_UINT64(4300000ull, f.salvage_call_times[1] -
                                        f.salvage_call_times[0]);
}

void test_sup_x2_catalog_scan_incomplete_routes_to_salvage(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.catalog_rc[0] = VDOG_ERR_CAT_SCAN_INCOMPLETE;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT32(1, f.catalog_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.pruner_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.settle_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.salvage_calls);
    TEST_ASSERT_EQUAL_INT(5, f.log[4]);
    TEST_ASSERT_EQUAL_INT(6, f.log[5]);
    TEST_ASSERT_EQUAL_INT(7, f.log[6]);
    TEST_ASSERT_EQUAL_INT(8, f.log[7]);
}

void test_sup_x3_catalog_hard_error_still_latches(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.catalog_rc[0] = VDOG_ERR_SD_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT32(0, f.salvage_calls);
}

void test_sup_x4_settle_state_routes_to_salvage_once(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.settle_rc[0] = VDOG_ERR_PRUNER_STATE;
    f.settle_rc[1] = VDOG_OK;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT32(2, f.settle_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.salvage_calls);
}

void test_sup_x5_settle_state_after_salvage_latches(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.settle_rc[0] = VDOG_ERR_PRUNER_STATE;
    f.settle_rc[1] = VDOG_ERR_PRUNER_STATE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT32(2, f.settle_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.salvage_calls);
}

void test_sup_x6_settle_budget_parks_and_resumes(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.settle_rc[0] = VDOG_ERR_PRUNER_BUDGET;
    f.settle_rc[1] = VDOG_ERR_PRUNER_BUDGET;
    f.settle_rc[2] = VDOG_OK;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.settle_calls);
    TEST_ASSERT_EQUAL_INT(SUP_BOOTING, s.state);
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(2, f.settle_calls);
    f.now_us = 3000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(3, f.settle_calls);
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
}

void test_sup_x7_settle_budget_ceiling_latches(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    cfg.settle_max_grants = 2u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_supervisor_init(&s, &hooks, &cfg));
    f.settle_rc[0] = VDOG_ERR_PRUNER_BUDGET;
    f.settle_rc[1] = VDOG_ERR_PRUNER_BUDGET;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_boot(&s));
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_UINT32(2, f.settle_calls);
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
    /* Non-fatal: cached-absent, err_code untouched,
     * recording continues, cadence anchor advanced. */
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT8(0, s.have_power);
    {
        int code = -99;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_error(&s, &code));
        TEST_ASSERT_EQUAL_INT(0, code);
    }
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
    TEST_ASSERT_EQUAL_UINT8(1, s.segment_ready);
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

void test_sup_r2_cam_recovery_resumes_at_begin_when_initialized(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_fault(
                                &s, VDOG_SUP_FAULT_CAM_INIT));
    TEST_ASSERT_EQUAL_INT(SUP_CAM_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_init_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_init_calls);
    TEST_ASSERT_EQUAL_UINT32(2, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT8(1, s.segment_ready);
    TEST_ASSERT_EQUAL_UINT8(1, s.writer_active);
}

static vdog_sd_t rs_sd;
static vdog_segment_t rs_w;
static vdog_segment_config_t rs_cfg;
static uint32_t rs_init_calls;
static uint32_t rs_begin_calls;

typedef struct {
    vdog_sd_t *sd;
    vdog_segment_t *w;
    vdog_segment_config_t *cfg;
} rs_ctx_t;

static int rs_seg_init(void *ctx, const char boot_id[33])
{
    rs_ctx_t *c = (rs_ctx_t *)ctx;
    rs_init_calls += 1u;
    strcpy(c->cfg->boot_id, boot_id);
    return vdog_segment_init(c->w, c->sd, c->cfg);
}

static int rs_seg_begin(void *ctx)
{
    rs_ctx_t *c = (rs_ctx_t *)ctx;
    rs_begin_calls += 1u;
    return vdog_segment_begin(c->w);
}

static int rs_seg_close(void *ctx, vdog_seg_close_reason_t reason)
{
    rs_ctx_t *c = (rs_ctx_t *)ctx;
    return vdog_segment_close(c->w, reason);
}

static int rs_seg_abort(void *ctx)
{
    rs_ctx_t *c = (rs_ctx_t *)ctx;
    return vdog_segment_abort(c->w);
}

static int rs_sd_mount(void *ctx)
{
    rs_ctx_t *c = (rs_ctx_t *)ctx;
    return vdog_sd_mount(c->sd);
}

/* Card-local reservation cursor: lives outside the
 * writer, so segment_init cannot reset it. Each
 * begin takes the next strictly larger order. */
static uint64_t rs_card_order;

static int rs_reserve_order(void *ctx, uint64_t *out)
{
    (void)ctx;
    rs_card_order += 1u;
    *out = rs_card_order;
    return VDOG_OK;
}

static int rs_drain(void *ctx)
{
    rs_ctx_t *c = (rs_ctx_t *)ctx;
    vdog_segment_final_t fin;
    int rc = vdog_segment_finalized(c->w, &fin);
    if (rc == VDOG_OK) {
        vdog_segment_finalized_consume(c->w);
    }
    return rc;
}

static int rs_query_recording(void *ctx,
                              char clip_id[VDOG_SEG_ID_CHARS + 1u],
                              uint32_t *frames, uint64_t *dropped,
                              uint32_t *persisted)
{
    rs_ctx_t *c = (rs_ctx_t *)ctx;
    char dir[VDOG_SD_PATH_MAX + 1u];

    if (vdog_segment_current_id(c->w, clip_id, dir) != VDOG_OK) {
        return VDOG_ERR_SEG_STATE;
    }
    *frames = c->w->seq;
    *dropped = c->w->seg_dropped_ts + c->w->seg_dropped_size +
               c->w->seg_dropped_bad;
    *persisted = vdog_segment_persisted_frames(c->w);
    return VDOG_OK;
}

static void rs_mkframe(uint8_t *b, uint32_t len, uint32_t seed)
{
    uint32_t i;
    b[0] = 0xFFu;
    b[1] = 0xD8u;
    for (i = 2u; i + 2u < len; ++i) {
        b[i] = (uint8_t)(seed + i * 7u);
    }
    b[len - 2u] = 0xFFu;
    b[len - 1u] = 0xD9u;
}

void test_sup_r2_cam_recovery_real_segment_preserves_queue(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sd_config_t sd_cfg;
    rs_ctx_t rs;
    vdog_segment_final_t first;
    uint8_t frame[512];
    uint8_t cut = 0;
    char first_id[VDOG_SEG_ID_CHARS + 1u];

    ffs_scenario_fat32(4u * 1024u * 1024u);
    (void)vdog_sd_shutdown(&rs_sd);
    memset(&sd_cfg, 0, sizeof(sd_cfg));
    sd_cfg.pins = vdog_sd_reviewed_map;
    sd_cfg.spi_hz = 40000000u;
    sd_cfg.spi_mode = 0u;
    sd_cfg.cs_pull_up = 1u;
    sd_cfg.chunk_max = 512u;
    sd_cfg.stall_timeout_us = 1000000u;
    sd_cfg.record_prefix = VDOG_SEG_CLIP_PREFIX;
    sd_cfg.now_us = ffs_now_us;
    sd_cfg.now_ctx = NULL;
    sd_cfg.drv = fake_fs_driver();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&rs_sd, &sd_cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&rs_sd));
    vdog_segment_config_default(&rs_cfg);
    strcpy(rs_cfg.device_id, "0123456789abcdef0123456789abcdef");
    strcpy(rs_cfg.boot_id, "00000000000000000000000000000000");
    rs_cfg.width = 64u;
    rs_cfg.height = 64u;
    rs_cfg.nominal_fps = 15u;
    rs_cfg.jpeg_quality = 40u;
    rs_cfg.firmware_version = "0.1.0";
    rs_cfg.hardware_revision = "xiao-esp32s3-sense-proto-a";
    rs_cfg.now_us = ffs_now_us;
    rs_cfg.now_ctx = NULL;
    rs.sd = &rs_sd;
    rs.w = &rs_w;
    rs.cfg = &rs_cfg;
    rs_init_calls = 0;
    rs_begin_calls = 0;

    fake_sup_init(&f);
    fake_sup_bind(&f, &hooks);
    fake_sup_set_cfg(&cfg);
    hooks.segment_init = rs_seg_init;
    hooks.segment_ctx = &rs;
    hooks.segment_begin = rs_seg_begin;
    hooks.begin_ctx = &rs;
    hooks.segment_close = rs_seg_close;
    hooks.close_ctx = &rs;
    hooks.segment_abort = rs_seg_abort;
    hooks.abort_ctx = &rs;
    hooks.publish_drain = rs_drain;
    hooks.drain_ctx = &rs;
    hooks.query_recording = rs_query_recording;
    hooks.rec_ctx = &rs;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_supervisor_init(&s, &hooks, &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT32(1, rs_init_calls);
    TEST_ASSERT_EQUAL_UINT32(1, rs_begin_calls);
    rs_mkframe(frame, 256u, 3u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_append(&rs_w, frame, 256u,
                                              1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_fault(
                                &s, VDOG_SUP_FAULT_CAM_INIT));
    TEST_ASSERT_EQUAL_INT(SUP_CAM_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT32(1, rs_w.final_q_len);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&rs_w, &first));
    strcpy(first_id, first.clip_id);
    TEST_ASSERT_TRUE(strcmp(first_id + 33, "00000000") == 0);
    TEST_ASSERT_EQUAL_UINT32(1, first.frame_count);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT32(1, rs_init_calls);
    TEST_ASSERT_EQUAL_UINT32(2, rs_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(1, rs_w.final_q_len);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&rs_w, &first));
    TEST_ASSERT_EQUAL_STRING(first_id, first.clip_id);
    {
        char recovered_id[VDOG_SEG_ID_CHARS + 1u];
        char dir[VDOG_SD_PATH_MAX + 1u];

        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_current_id(
                                      &rs_w, recovered_id, dir));
        TEST_ASSERT_TRUE(strcmp(recovered_id + 33,
                                "00000001") == 0);
        TEST_ASSERT_TRUE(strcmp(recovered_id, first_id) != 0);
        TEST_ASSERT_TRUE(strcmp(recovered_id, first_id) > 0);
        strcpy(first_id, recovered_id);
    }
    rs_mkframe(frame, 256u, 9u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_append(&rs_w, frame, 256u,
                                              2000000ull, &cut));
    {
        vdog_segment_metrics_t m;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&rs_w, &m));
        TEST_ASSERT_EQUAL_UINT64(2, m.begins);
    }
    /* Finalize the recovered clip through the supervisor and
     * check its finalized record, not only its live ID. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_fault(
                                 &s, VDOG_SUP_FAULT_CAM_INIT));
    TEST_ASSERT_EQUAL_UINT32(2, rs_w.final_q_len);
    vdog_segment_finalized_consume(&rs_w);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&rs_w, &first));
    TEST_ASSERT_EQUAL_STRING(first_id, first.clip_id);
    TEST_ASSERT_TRUE(strcmp(first_id + 33, "00000001") == 0);
    TEST_ASSERT_EQUAL_UINT32(1, first.frame_count);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_UINT32(0, rs_w.final_q_len);
    TEST_ASSERT_EQUAL_UINT32(1, rs_init_calls);
}

void test_sup_r2_card_insert_after_failed_close_aborts_first(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.seg_close_rc[0] = VDOG_ERR_SEG_WRITE;
    f.seg_abort_rc[0] = VDOG_ERR_SEG_WRITE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_WRITE,
                          vdog_sup_request_fault(&s,
                                                 VDOG_SUP_FAULT_NO_EVICTABLE));
    TEST_ASSERT_EQUAL_UINT8(1, s.writer_active);
    TEST_ASSERT_EQUAL_UINT32(1, f.sd_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE,
                          vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.sd_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_init_calls);
    TEST_ASSERT_EQUAL_UINT8(1, s.writer_active);
    f.seg_abort_rc[1] = VDOG_OK;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT32(2, f.sd_calls);
    TEST_ASSERT_EQUAL_UINT32(2, f.seg_init_calls);
    TEST_ASSERT_EQUAL_UINT32(2, f.abort_calls);
    TEST_ASSERT_EQUAL_UINT8(1, f.writer_open);
}

void test_sup_r2_card_insert_after_failed_abort_refuses_until_released(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.seg_abort_rc[0] = VDOG_ERR_SEG_WRITE;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_removed(&s));
    TEST_ASSERT_EQUAL_UINT8(1, s.writer_active);
    TEST_ASSERT_EQUAL_UINT32(1, f.abort_calls);
    f.seg_abort_rc[1] = VDOG_ERR_SEG_WRITE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE,
                          vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.sd_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_init_calls);
    TEST_ASSERT_EQUAL_UINT8(1, s.writer_active);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT32(2, f.sd_calls);
    TEST_ASSERT_EQUAL_UINT32(3, f.abort_calls);
    TEST_ASSERT_EQUAL_UINT8(1, f.writer_open);
}

void test_sup_r2_shutdown_close_failure_clears_recording(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;
    int code = 0;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.seg_close_rc[0] = VDOG_ERR_SEG_WRITE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_WRITE,
                          vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_UINT8(0, s.recording);
    TEST_ASSERT_EQUAL_UINT8(1, s.writer_active);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, snap.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_SD_IO, snap.fault_code);
    TEST_ASSERT_EQUAL_UINT8(0, snap.has_clip_id);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_error(&s, &code));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_WRITE, code);
}

void test_sup_r2_shutdown_drain_failure_clears_recording(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;
    int code = 0;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.drain_rc[0] = VDOG_ERR_SEG_WRITE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_WRITE,
                          vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_UINT8(0, s.recording);
    TEST_ASSERT_EQUAL_UINT8(0, s.writer_active);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_close_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, snap.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_SD_IO, snap.fault_code);
    TEST_ASSERT_EQUAL_UINT8(0, snap.has_clip_id);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_error(&s, &code));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_WRITE, code);
}

void test_sup_r2_terminal_shutdown_absorbs_late_card_events(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    uint32_t sd_calls, init_calls, begin_calls, close_calls, drain_calls;
    uint32_t abort_calls, power_calls;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.drain_rc[0] = VDOG_ERR_SEG_STATE;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
    sd_calls = f.sd_calls;
    init_calls = f.seg_init_calls;
    begin_calls = f.seg_begin_calls;
    close_calls = f.seg_close_calls;
    drain_calls = f.drain_calls;
    abort_calls = (uint32_t)f.abort_calls;
    power_calls = f.power_calls;
    f.now_us = 9000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_removed(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE,
                          vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
    {
        vdog_sup_snapshot_t snap;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
        TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NONE, snap.fault_code);
    }
    TEST_ASSERT_EQUAL_UINT32(sd_calls, f.sd_calls);
    TEST_ASSERT_EQUAL_UINT32(init_calls, f.seg_init_calls);
    TEST_ASSERT_EQUAL_UINT32(begin_calls, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(close_calls, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT32(drain_calls, f.drain_calls);
    TEST_ASSERT_EQUAL_UINT32(abort_calls, (uint32_t)f.abort_calls);
    TEST_ASSERT_EQUAL_UINT32(power_calls, f.power_calls);
}

void test_sup_r2_terminal_low_power_shutdown_absorbs_events(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    cfg.low_power_mv = 3400u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_supervisor_init(&s, &hooks, &cfg));
    f.power_sample.has_mv = 1;
    f.power_sample.mv = 3300u;
    f.power_sample.calibrated = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.drain_rc[0] = VDOG_OK;
    f.drain_rc[1] = VDOG_ERR_SEG_STATE;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT32(2, f.drain_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_removed(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE,
                          vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
    {
        vdog_sup_snapshot_t snap;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
        TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_LOW_POWER, snap.fault_code);
    }
    TEST_ASSERT_EQUAL_UINT32(1, f.sd_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_init_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_close_calls);
}

void test_sup_r3_late_cam_fault_after_normal_shutdown_absorbed(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    uint32_t cam_calls;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
    cam_calls = f.cam_calls;
    {
        uint32_t radio_calls = f.radio_calls;

        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE,
                              vdog_sup_request_fault(&s,
                                                     VDOG_SUP_FAULT_CAM_INIT));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE,
                              vdog_sup_radio_set_enabled(&s, 1));
        TEST_ASSERT_EQUAL_UINT32(radio_calls, f.radio_calls);
    }
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
    {
        vdog_sup_snapshot_t snap;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
        TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NONE, snap.fault_code);
    }
    f.now_us = 9000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT32(cam_calls, f.cam_calls);
}

void test_sup_r3_late_cam_fault_after_low_power_shutdown_absorbed(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    cfg.low_power_mv = 3400u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_supervisor_init(&s, &hooks, &cfg));
    f.power_sample.has_mv = 1;
    f.power_sample.mv = 3300u;
    f.power_sample.calibrated = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.drain_rc[0] = VDOG_OK;
    f.drain_rc[1] = VDOG_ERR_SEG_STATE;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE,
                          vdog_sup_request_fault(&s,
                                                 VDOG_SUP_FAULT_CAM_INIT));
    f.now_us = 9000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
    {
        vdog_sup_snapshot_t snap;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
        TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_LOW_POWER, snap.fault_code);
    }
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.cam_calls);
}

void test_sup_r3_cam_fault_while_no_card_stays_unmounted(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_removed(&s));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT8(0, s.mounted);
    TEST_ASSERT_EQUAL_UINT8(0, s.segment_ready);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE,
                          vdog_sup_request_fault(&s,
                                                 VDOG_SUP_FAULT_CAM_INIT));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
    {
        vdog_sup_snapshot_t snap;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
        TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NO_CARD, snap.fault_code);
    }
    f.now_us = 9000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT8(0, s.mounted);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.cam_calls);
}

/* First-clip preservation, checked on the fake
 * filesystem: payload and index are the .part files
 * the writer leaves after close (the finalizer, which
 * renames them and publishes manifest.json, is not
 * wired into this supervisor harness), and the
 * active.json record must still name the first clip.
 * A manifest.json, if one ever appears, must be
 * non-empty too. */
static void r3_assert_first_clip_preserved(const char *dir,
                                           const char *clip_id)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    char buf[1024];
    int n;
    ffs_node_t *node;

    snprintf(path, sizeof(path), "%s/video.mjpg.part", dir);
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_FALSE(node->is_dir);
    TEST_ASSERT_TRUE(node->size > 0u);
    TEST_ASSERT_TRUE(node->synced > 0u);
    TEST_ASSERT_EQUAL_UINT8(0xFFu, node->data[0]);
    TEST_ASSERT_EQUAL_UINT8(0xD8u, node->data[1]);

    snprintf(path, sizeof(path), "%s/frames.jsonl.part", dir);
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_FALSE(node->is_dir);
    TEST_ASSERT_TRUE(node->size > 0u);
    TEST_ASSERT_TRUE(node->synced > 0u);
    TEST_ASSERT_EQUAL_UINT8('{', node->data[0]);

    snprintf(path, sizeof(path), "%s/active.json", dir);
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_FALSE(node->is_dir);
    TEST_ASSERT_TRUE(node->size > 0u);
    TEST_ASSERT_TRUE(node->synced > 0u);
    n = ffs_read_back(path, (uint8_t *)buf, sizeof(buf) - 1u);
    TEST_ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"clip_id\":"));
    TEST_ASSERT_NOT_NULL(strstr(buf, clip_id));

    snprintf(path, sizeof(path), "%s/manifest.json", dir);
    node = ffs_find(path);
    if (node != NULL) {
        TEST_ASSERT_FALSE(node->is_dir);
        TEST_ASSERT_TRUE(node->size > 0u);
    }
}

void test_sup_r3_same_card_reinsert_real_segment_distinct_clip(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sd_config_t sd_cfg;
    rs_ctx_t rs;
    vdog_segment_final_t fin;
    uint8_t frame[256];
    uint8_t cut = 0;
    char pre_id[VDOG_SEG_ID_CHARS + 1u];
    char post_id[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    char pre_dir[VDOG_SD_PATH_MAX + 1u];
    uint64_t pre_order = 0;
    uint64_t post_order = 0;

    ffs_scenario_fat32(4u * 1024u * 1024u);
    (void)vdog_sd_shutdown(&rs_sd);
    memset(&sd_cfg, 0, sizeof(sd_cfg));
    sd_cfg.pins = vdog_sd_reviewed_map;
    sd_cfg.spi_hz = 40000000u;
    sd_cfg.spi_mode = 0u;
    sd_cfg.cs_pull_up = 1u;
    sd_cfg.chunk_max = 512u;
    sd_cfg.stall_timeout_us = 1000000u;
    sd_cfg.record_prefix = VDOG_SEG_CLIP_PREFIX;
    sd_cfg.now_us = ffs_now_us;
    sd_cfg.now_ctx = NULL;
    sd_cfg.drv = fake_fs_driver();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&rs_sd, &sd_cfg));
    /* No manual mount: the supervisor Step 4 hook
     * mounts the fake-driver card. */
    vdog_segment_config_default(&rs_cfg);
    rs_cfg.reserve_order = rs_reserve_order;
    rs_cfg.reserve_ctx = &rs;
    rs_card_order = 40u;
    strcpy(rs_cfg.device_id, "0123456789abcdef0123456789abcdef");
    strcpy(rs_cfg.boot_id, "00000000000000000000000000000000");
    rs_cfg.width = 64u;
    rs_cfg.height = 64u;
    rs_cfg.nominal_fps = 15u;
    rs_cfg.jpeg_quality = 40u;
    rs_cfg.firmware_version = "0.1.0";
    rs_cfg.hardware_revision = "xiao-esp32s3-sense-proto-a";
    rs_cfg.now_us = ffs_now_us;
    rs_cfg.now_ctx = NULL;
    rs.sd = &rs_sd;
    rs.w = &rs_w;
    rs.cfg = &rs_cfg;
    rs_init_calls = 0;
    rs_begin_calls = 0;
    fake_sup_init(&f);
    fake_sup_bind(&f, &hooks);
    fake_sup_set_cfg(&cfg);
    hooks.sd_mount = rs_sd_mount;
    hooks.sd_ctx = &rs;
    hooks.segment_init = rs_seg_init;
    hooks.segment_ctx = &rs;
    hooks.segment_begin = rs_seg_begin;
    hooks.begin_ctx = &rs;
    hooks.segment_close = rs_seg_close;
    hooks.close_ctx = &rs;
    hooks.segment_abort = rs_seg_abort;
    hooks.abort_ctx = &rs;
    hooks.publish_drain = rs_drain;
    hooks.drain_ctx = &rs;
    hooks.query_recording = rs_query_recording;
    hooks.rec_ctx = &rs;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_supervisor_init(&s, &hooks, &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_current_id(
                                  &rs_w, pre_id, dir));
    strcpy(pre_dir, dir);
    rs_mkframe(frame, 256u, 3u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_append(&rs_w, frame, 256u,
                                              1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_fault(
                                 &s, VDOG_SUP_FAULT_CAM_INIT));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&rs_w, &fin));
    TEST_ASSERT_EQUAL_STRING(pre_id, fin.clip_id);
    TEST_ASSERT_EQUAL_UINT32(1, fin.frame_count);
    pre_order = fin.capture_order;
    TEST_ASSERT_TRUE(ffs_find(pre_dir) != NULL);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_removed(&s));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT8(0, s.mounted);
    TEST_ASSERT_EQUAL_UINT8(0, s.segment_ready);
    /* True fake-driver unmount: first clip files
     * survive on the fake filesystem. The fake
     * driver's quiesce hook never drops the SD
     * pad token, so the session is shut down and
     * re-initialized on the same card before
     * remount; the filesystem itself is untouched. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&rs_sd));
    TEST_ASSERT_TRUE(ffs_find(pre_dir) != NULL);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&rs_sd));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&rs_sd, &sd_cfg));
    TEST_ASSERT_TRUE(ffs_find(pre_dir) != NULL);
    /* Remount goes through the supervisor Step 4
     * hook, which re-qualifies the same card. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_TRUE(ffs_find(pre_dir) != NULL);
    r3_assert_first_clip_preserved(pre_dir, pre_id);
    TEST_ASSERT_EQUAL_UINT32(2, rs_init_calls);
    TEST_ASSERT_EQUAL_UINT32(2, rs_begin_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_current_id(
                                  &rs_w, post_id, dir));
    TEST_ASSERT_TRUE(strcmp(post_id, pre_id) != 0);
    TEST_ASSERT_TRUE(strcmp(post_id, pre_id) > 0);
    rs_mkframe(frame, 256u, 9u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_append(&rs_w, frame, 256u,
                                              2000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_fault(
                                 &s, VDOG_SUP_FAULT_CAM_INIT));
    /* segment_init resets the frozen writer, so the
     * pre-removal record does not survive re-init. */
    TEST_ASSERT_EQUAL_UINT32(1, rs_w.final_q_len);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&rs_w, &fin));
    TEST_ASSERT_EQUAL_STRING(post_id, fin.clip_id);
    TEST_ASSERT_TRUE(fin.frame_count >= 1u);
    /* The first clip survives the second clip's
     * write and finalize as well. */
    r3_assert_first_clip_preserved(pre_dir, pre_id);
    post_order = fin.capture_order;
    /* Card-local reservation survives re-init:
     * post-reinsertion order strictly exceeds the
     * pre-removal order (fallback seed would reset). */
    TEST_ASSERT_TRUE(post_order > pre_order);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_UINT32(0, rs_w.final_q_len);
    TEST_ASSERT_EQUAL_UINT32(2, rs_init_calls);
}

static void r4_rotate_case(uint8_t last, const char *want)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.entropy_bytes[15] = last;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_removed(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT32(2, f.seg_init_calls);
    TEST_ASSERT_EQUAL_STRING(want, f.seg_init_boot_id);
    TEST_ASSERT_EQUAL_STRING(want, s.boot_id);
}

void test_sup_r4_boot_id_09_rotates_to_0a(void)
{
    r4_rotate_case(0x09u, "112131415161718191a1b1c1d1e1f10a");
}

void test_sup_r4_boot_id_19_rotates_to_1a(void)
{
    r4_rotate_case(0x19u, "112131415161718191a1b1c1d1e1f11a");
}

void test_sup_r4_boot_id_0f_rotates_to_10(void)
{
    r4_rotate_case(0x0fu, "112131415161718191a1b1c1d1e1f110");
}

void test_sup_r4_boot_id_all_f_exhaustion_refuses_reinit(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    vdog_sup_snapshot_t snap;
    int code = 0;
    uint32_t i;

    make_sup(&f, &s, &hooks, &cfg);
    for (i = 0u; i < 16u; ++i) {
        f.entropy_bytes[i] = 0xFFu;
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_init_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_on_card_removed(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SEQ_EXHAUSTED,
                          vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_INT(SUP_FAULT, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&s, &snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_BOOT_INIT, snap.fault_code);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_error(&s, &code));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SEQ_EXHAUSTED, code);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_init_calls);
    TEST_ASSERT_EQUAL_STRING("ffffffffffffffffffffffffffffffff",
                             s.boot_id);
    TEST_ASSERT_EQUAL_UINT8(0, s.segment_ready);
    TEST_ASSERT_EQUAL_UINT8(1, s.segment_ever_inited);
}

void test_sup_r4_reinsert_cam_failure_runs_step10(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.cam_rc[1] = -1;
    f.cam_rc[2] = -1;
    f.cam_rc[3] = -1;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_fault(
                                &s, VDOG_SUP_FAULT_SD_IO));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT,
                          vdog_sup_on_card_inserted(&s));
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_tick(&s));
    f.now_us = 3000000ull;
    TEST_ASSERT_EQUAL_INT(-1, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_CAM_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_init_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT8(0, s.segment_ready);
    f.now_us = 4000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s.state);
    TEST_ASSERT_EQUAL_UINT32(2, f.seg_init_calls);
    TEST_ASSERT_EQUAL_UINT32(2, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT8(1, s.segment_ready);
}

void test_sup_r4_reinsert_failed_step10_blocks_cam_recovery(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&s));
    f.seg_init_rc[1] = VDOG_ERR_INVALID_ARG;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_fault(
                                &s, VDOG_SUP_FAULT_SD_IO));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_CONFIG,
                          vdog_sup_on_card_inserted(&s));
    TEST_ASSERT_EQUAL_INT(SUP_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT32(2, f.seg_init_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT8(0, s.segment_ready);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE, vdog_sup_request_fault(
                                &s, VDOG_SUP_FAULT_CAM_INIT));
    {
        uint32_t cam_before = f.cam_calls;
        f.now_us = 9000000ull;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
        TEST_ASSERT_EQUAL_UINT32(cam_before, f.cam_calls);
    }
    TEST_ASSERT_EQUAL_INT(SUP_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT32(2, f.seg_init_calls);
    TEST_ASSERT_EQUAL_UINT32(1, f.seg_begin_calls);
    TEST_ASSERT_TRUE(s.state != SUP_RECORDING);
}

void test_sup_r4_no_evictable_before_step10_refused(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;

    make_sup(&f, &s, &hooks, &cfg);
    f.cam_rc[0] = -1;
    f.cam_rc[1] = -1;
    f.cam_rc[2] = -1;
    f.cam_rc[3] = -1;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_boot(&s));
    f.now_us = 2000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INIT, vdog_sup_tick(&s));
    f.now_us = 3000000ull;
    TEST_ASSERT_EQUAL_INT(-1, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_CAM_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT8(1, s.mounted);
    TEST_ASSERT_EQUAL_UINT8(0, s.segment_ready);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE, vdog_sup_request_fault(
                                &s, VDOG_SUP_FAULT_NO_EVICTABLE));
    TEST_ASSERT_EQUAL_INT(SUP_CAM_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT32(0, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(0, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT32(0, f.seg_init_calls);
    f.now_us = 4000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_CAM_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT32(0, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(0, f.seg_init_calls);
    TEST_ASSERT_TRUE(s.state != SUP_RECORDING);
}

static void r5_latch_storage_fault_after_step10(
    vdog_supervisor_t *s)
{
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(s));
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, s->state);
    TEST_ASSERT_EQUAL_UINT8(1, s->mounted);
    TEST_ASSERT_EQUAL_UINT8(1, s->segment_ready);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_fault(
                                 s, VDOG_SUP_FAULT_RECOVERY_REQUIRED));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s->state);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_RECOVERY_REQUIRED,
                          s->fault_code);
    /* The stale mount/ready pair survives the latch;
     * only the preservation guard keeps it inert. */
    TEST_ASSERT_EQUAL_UINT8(1, s->mounted);
    TEST_ASSERT_EQUAL_UINT8(1, s->segment_ready);
}

void test_sup_r5_storage_fault_preserved_cam_init(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    uint32_t begin_before;
    uint32_t close_before;
    uint32_t init_before;
    uint32_t abort_before;

    make_sup(&f, &s, &hooks, &cfg);
    r5_latch_storage_fault_after_step10(&s);
    begin_before = f.seg_begin_calls;
    close_before = f.seg_close_calls;
    init_before = f.seg_init_calls;
    abort_before = f.abort_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE, vdog_sup_request_fault(
                                 &s, VDOG_SUP_FAULT_CAM_INIT));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE, vdog_sup_request_fault(
                                 &s, VDOG_SUP_FAULT_SD_IO));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_RECOVERY_REQUIRED,
                          s.fault_code);
    TEST_ASSERT_EQUAL_UINT32(begin_before, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(close_before, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT32(abort_before, f.abort_calls);
    f.now_us = 9000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT32(begin_before, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(init_before, f.seg_init_calls);
}

void test_sup_r5_storage_fault_preserved_no_evictable(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    uint32_t begin_before;
    uint32_t close_before;
    uint32_t init_before;

    make_sup(&f, &s, &hooks, &cfg);
    r5_latch_storage_fault_after_step10(&s);
    begin_before = f.seg_begin_calls;
    close_before = f.seg_close_calls;
    init_before = f.seg_init_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE, vdog_sup_request_fault(
                                 &s, VDOG_SUP_FAULT_NO_EVICTABLE));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_RECOVERY_REQUIRED,
                          s.fault_code);
    TEST_ASSERT_EQUAL_UINT32(begin_before, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(close_before, f.seg_close_calls);
    f.now_us = 9000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_tick(&s));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, s.state);
    TEST_ASSERT_EQUAL_UINT32(begin_before, f.seg_begin_calls);
    TEST_ASSERT_EQUAL_UINT32(init_before, f.seg_init_calls);
}

void test_sup_r5_storage_fault_shutdown_drains_queue(void)
{
    fake_sup_t f;
    vdog_supervisor_t s;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    uint32_t begin_before;

    make_sup(&f, &s, &hooks, &cfg);
    r5_latch_storage_fault_after_step10(&s);
    begin_before = f.seg_begin_calls;
    /* One queued finalized clip: one drain answers OK,
     * the next reports the queue empty. */
    f.drain_pending = 1u;
    f.drain_rc[0] = VDOG_OK;
    f.drain_rc[1] = VDOG_ERR_SEG_STATE;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_request_shutdown(&s, 0));
    TEST_ASSERT_EQUAL_INT(SUP_SHUTTING_DOWN, s.state);
    TEST_ASSERT_EQUAL_UINT32(2, f.drain_calls);
    TEST_ASSERT_EQUAL_UINT32(0, f.seg_close_calls);
    TEST_ASSERT_EQUAL_UINT32(begin_before, f.seg_begin_calls);
}

#endif /* ESP_PLATFORM */
