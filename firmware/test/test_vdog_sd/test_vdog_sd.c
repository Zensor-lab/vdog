/*
 * Host (native environment) tests for the vdog portable SD storage
 * qualification core (package 1.4, plan A2/A4). Run with:
 *   pio test -d firmware -e native          (HOST evidence only)
 *
 * This TU pins the parts that are pure policy: the pin/claim gate, config
 * validation, the overflow-free retention pool, the MBR/BPB classifier
 * (plan v2 F1 — geometry decides, OEM bytes never do, and every refusal
 * path is proven to make ZERO mount calls, ZERO opens and ZERO writes),
 * the path-hygiene/recording gate, handle ownership and the measured
 * telemetry. Lifecycle/rollback sequences live in test_vdog_sd_lifecycle.c
 * and the REAL target adapter runs here against the host SDK emulation in
 * test_vdog_sd_adapter.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"

#include "fake_sd.h"
#include "vdog_sd.h"
#include "vdog_sd_led.h"

extern int vdog_sd_cpp_smoke(void);

/* test_vdog_sd_lifecycle.c */
extern void test_lifecycle_init_ready(void);
extern void test_lifecycle_mount_twice_refused(void);
extern void test_lifecycle_unmount_idempotent(void);
extern void test_lifecycle_error_state_needs_unmount(void);
extern void test_lifecycle_shutdown_from_every_state(void);
extern void test_lifecycle_remount_requalifies(void);
extern void test_lifecycle_card_removal_cycle(void);
extern void test_lifecycle_reject_paths_release_pad(void);
extern void test_lifecycle_handles_drained_on_fault(void);
extern void test_lifecycle_led_gate(void);
extern void test_lifecycle_clock_fault_rolls_back(void);
/* test_vdog_sd_adapter.c (the REAL components/vdog_sd adapter, host-built) */
extern void test_adapter_second_owner_refused(void);
extern void test_adapter_pad_lock_balanced(void);
extern void test_adapter_unconfigured_handle_cannot_reserve_pad(void);
extern void test_adapter_mount_fail_after_reg_rolls_back(void);
extern void test_adapter_pull_under_open_handle_is_no_card(void);
extern void test_adapter_stuck_card_probe_converges_no_card(void);
extern void test_adapter_raw_timeout_is_stall(void);
extern void test_adapter_alive_card_fault_stays_io(void);
extern void test_adapter_confirmed_wp_is_read_only(void);
extern void test_adapter_read_past_eof_never_extends(void);
extern void test_adapter_close_flushes_writes(void);
extern void test_adapter_led_effect_reserves_pad(void);
extern void test_adapter_mount_qualified_never_formats(void);
extern void test_adapter_no_card_rollback(void);
extern void test_adapter_exfat_zero_mount_calls(void);
extern void test_adapter_unformatted_zero_mount_calls(void);
extern void test_adapter_capacity_sanity(void);
extern void test_adapter_capacity_refresh_asks_the_volume_once(void);
extern void test_adapter_capacity_refresh_dead_card_is_no_card(void);
extern void test_adapter_capacity_refresh_refuses_a_lie_untouched(void);
extern void test_adapter_capacity_refresh_alive_card_fault_stays_io(void);
extern void test_adapter_recording_io(void);
extern void test_adapter_truncate_semantics(void);
extern void test_adapter_unmount_releases_bus(void);
extern void test_adapter_mount_failure_flag_stays_false(void);
extern void test_adapter_mount_uses_drive_prefixed_paths(void);
extern void test_adapter_applies_configured_bus(void);
extern void test_adapter_volume_full_is_bounded(void);
extern void test_adapter_fat_info_fail_rolls_back(void);
extern void test_adapter_init_ladder_bus_fail(void);
extern void test_adapter_init_ladder_host_fail(void);
extern void test_adapter_init_ladder_dev_fail(void);
extern void test_adapter_truncate_zero_positions_first(void);
extern void test_adapter_open_modes_no_phantom(void);
extern void test_adapter_double_setup_refused(void);
extern void test_adapter_removal_surfaces_no_card(void);
extern void test_adapter_source_has_no_format_path(void);
extern void test_adapter_rollback_attributes_current_registration_only(void);
extern void test_adapter_repeated_volbase_mismatch_no_ctx_leak(void);
extern void test_adapter_aliased_unmount_pins_and_recycles_card(void);
extern void test_adapter_fatal_teardown_keeps_pad_through_last_hw_op(void);
extern void test_adapter_unmount_path_failure_frees_card_once(void);
extern void test_adapter_aliased_unmount_lower_drive_alias(void);
extern void test_adapter_parked_rollback_releases_spi_device(void);
extern void test_adapter_stub_catches_dangling_fatfs_unmount(void);
extern void test_adapter_rollback_tracked_never_touches_foreign(void);
extern void test_adapter_mount_target_mismatch_refused(void);
extern void test_adapter_led_authorization_and_handoff_model(void);
extern void test_adapter_pad_lock_fail_closed_and_balanced(void);
extern void test_adapter_truncate_pull_is_no_card(void);
extern void test_adapter_scratch_denied_is_io_not_readonly(void);
/* stage 1.5 directory/rename seam (test_vdog_sd_dirs.c) */
extern void test_dirs_mkdir_verdicts(void);
extern void test_dirs_rename_contract(void);
extern void test_dirs_rename_gates_zero_calls(void);
extern void test_dirs_remove_model(void);
extern void test_dirs_ensure_prefix_bad_config_zero_side_effects(void);
extern void test_dirs_ensure_prefix_prequalified_refuses(void);
extern void test_dirs_ensure_prefix_exists_ok(void);
extern void test_dirs_ensure_prefix_missing_vtable(void);
extern void test_dirs_hygiene_refuses_space_and_control_aliases(void);
extern void test_dirs_ensure_prefix_refuses_alias_spellings(void);
extern void test_dirs_hygiene_refuses_nonascii_bytes(void);
extern void test_dirs_rename_remove_refuse_open_parent(void);

/* test_vdog_sd_enum.c (stage 1.6 enumeration/stat seam) */
extern void test_enum_prefix_gate_accepts_root_and_descendants(void);
extern void test_enum_gates_prequalified_zero_calls(void);
extern void test_enum_missing_vtable_is_no_entry(void);
extern void test_enum_dir_table_is_bounded(void);
extern void test_enum_dir_read_filters_and_counts(void);
extern void test_enum_overlong_raw_never_truncates(void);
extern void test_enum_driver_that_never_ends_is_driver_error(void);
extern void test_enum_forged_and_stale_handles_zero_calls(void);
extern void test_enum_mutation_refused_under_open_dir(void);
extern void test_enum_stat_verdicts(void);
extern void test_enum_partial_vtable_is_no_entry(void);
extern void test_enum_overlong_flag_counts_and_skips(void);
extern void test_enum_malformed_configured_prefix_zero_calls(void);
extern void test_enum_scripted_driver_faces(void);
extern void test_enum_teardown_releases_open_dirs(void);
extern void test_adapter_enum_seam_forwards_the_production_vtable(void);
extern void test_adapter_a_refused_dir_close_keeps_the_slot_for_the_retry(void);
extern void test_adapter_enum_overlong_counts_through_vtable(void);
extern void test_adapter_dir_open_propagates_fatal_stat(void);
extern void test_dirs_sdk_face_drive_scoped(void);
extern void test_dirs_parent_required_for_create(void);
extern void test_dirs_hygiene_refuses_fatfs_alias_spellings(void);
extern void test_adapter_dirs_seam_forwards_the_production_vtable(void);

/* test_vdog_settings_idf_adapter.c (Stage 1.9 family T): the REAL
 * vdog_settings_idf.c over the stub nvs face; bodies host-only.        */
extern void test_sad_bind_opens_namespace_once(void);
extern void test_rec_idf_m1_hook_binding(void);
extern void test_rec_idf_m2_pinned_priorities(void);
extern void test_rec_idf_m3_cmd_queue_bounded(void);
extern void test_rec_idf_m4_heartbeat_feed(void);
extern void test_rec_idf_m6_query_storage_polarity(void);
extern void test_rec_idf_m7_sd_mount_unmount_first(void);
extern void test_rec_idf_m8_pruner_set_active_run(void);
extern void test_rec_idf_m9_pool_saturation_no_deadlock(void);
extern void test_rec_idf_m10_prefix_and_init_once(void);
extern void test_rec_idf_m11_query_recording_salvage(void);
extern void test_rec_idf_m12_device_id_profile_quality(void);
extern void test_rec_idf_r1_jpeg_resolution(void);
extern void test_rec_idf_r2_producer_saturation(void);
extern void test_rec_idf_r3_producer_step_ok(void);
extern void test_rec_idf_r4_writer_start_gated(void);
extern void test_rec_idf_r5_nvs_failure_snapshot(void);
extern void test_rec_idf_r6_salvage_preserve(void);
extern void test_rec_idf_r7_publish_drain_empty_state(void);
extern void test_rec_idf_r8_writer_pruner_pending(void);
extern void test_rec_idf_q1_writer_lost_recording_stops_not_shutdown(void);
extern void test_rec_idf_q2_writer_camera_start_failure_faults(void);
extern void test_rec_idf_q3_producer_blocks_on_notify(void);
extern void test_rec_idf_q4_start_producer_failure_rolls_back(void);
extern void test_rec_idf_q5_on_fault_no_card_sequence(void);
extern void test_rec_idf_q6_on_fault_pruner_no_evictable_only(void);
extern void test_rec_idf_z1_camera_recoverable_stop_restarts(void);
extern void test_rec_idf_z2_telemetry_fail_closed(void);
extern void test_rec_idf_z3_startup_snapshot_boot_init_fields(void);
extern void test_rec_idf_z4_writer_publishes_sup_state(void);
extern void test_rec_idf_w1_shutdown_close_enqueues_pending(void);
extern void test_rec_idf_w2_storage_full_recovery_reinits_camera(void);
extern void test_rec_idf_w3_capture_stop_pending_retry(void);
extern void test_rec_idf_w4_producer_only_allowed_flag(void);
extern void test_rec_idf_w5_snapshot_published_only(void);
extern void test_rec_idf_w6_boot_err_retained(void);
extern void test_rec_idf_w7_fault_cumulative_monotonic(void);
extern void test_rec_idf_w8_task_entry_points_wdt(void);
extern void test_rec_idf_w9_shutdown_via_command_queue(void);
extern void test_rec_idf_v1_stop_commits_pending_release(void);
extern void test_rec_idf_v2_rebase_preserves_pending(void);
extern void test_rec_idf_v3_shutdown_pending_drain_retry(void);
extern void test_rec_idf_x1_stop_folds_retained_pending_release(void);
extern void test_rec_idf_r9_writer_drop_stop_folds(void);
extern void test_rec_idf_r11_camera_owned_refusal_no_rebase(void);
extern void test_rec_idf_r11_duplicate_card_inserted_preserves_recording(void);
extern void test_rec_idf_r1_writer_one_salvage_pass_per_iteration(void);
extern void test_rec_idf_r1_writer_salvage_exhaustion_latches(void);
extern void test_rec_idf_r2_writer_shutdown_parked_boot(void);
extern void test_rec_idf_r2_writer_card_removed_parked_boot_pre_deadline(void);
extern void test_rec_idf_r2_writer_multi_pass_feed_gaps(void);
extern void test_rec_idf_r3_writer_slow_pruner_one_grant_per_iteration(void);
extern void test_rec_idf_r3_writer_removal_reinsertion_one_grant(void);
extern void test_rec_idf_r3_writer_due_shutdown_zero_grants(void);
extern void test_rec_idf_r3_writer_due_card_removed_zero_grants(void);
extern void test_rec_idf_r4_writer_double_insert_deferred_after_sd_io(void);
extern void test_rec_idf_r4_writer_insert_budget_blocks_boot_same_iteration(void);
extern void test_rec_idf_r4_writer_deferred_insert_cancelled_by_removal(void);
extern void test_rec_idf_r4_writer_deferred_insert_cancelled_by_shutdown(void);
extern void test_rec_idf_x3_carry_consumed_on_close_and_unresolved(void);
extern void test_rec_idf_x4_pump_drains_two_within_single_charge(void);
extern void test_rec_idf_y1_sd_last_us_from_core_class(void);
extern void test_rec_idf_y2_seek_failing_write_stamps_class(void);
extern void test_rec_idf_r8_mount_classification_stamps_mount(void);
extern void test_sad_bind_not_initialized_is_backend_once(void);
extern void test_sad_absent_key_is_ok_not_found(void);
extern void test_sad_need_counts_nul_on_both_passes(void);
extern void test_sad_invalid_length_is_too_small(void);
extern void test_sad_read_pass_invalid_length_is_too_small(void);
extern void test_sad_full_family_maps_sixteen_six(void);
extern void test_sad_erase_absent_is_idempotent_ok(void);
extern void test_sad_refused_commit_is_backend_once(void);
extern void test_sad_nine_acts_ordered_through_real_adapter(void);
extern void test_sad_foreign_namespace_zero_calls_counts_once(void);
extern void test_sad_unbound_thunks_refuse_without_card_traffic(void);
extern void test_sad_bind_null_args_are_invalid_arg(void);
extern void test_sad_rebind_same_namespace_is_noop(void);
extern void test_sup_idf_n1_timer_negative_maps_minus_170(void);
extern void test_sup_idf_n1_timer_positive_passes_through(void);
extern void test_sup_idf_n2_entropy_bracket_order(void);
extern void test_sup_idf_n2_all_zero_entropy_refuses_minus_176(void);
extern void test_sup_idf_n3_led_routes_through_sd_idf_pair(void);
extern void test_sup_idf_n3_unbound_led_refuses(void);
extern void test_sup_idf_n4_button_unbound_returns_zero(void);
extern void test_sup_idf_n5_power_face_absent(void);
extern void test_sup_idf_r1_unbound_button_no_long_event(void);

static vdog_sd_t SD;
static vdog_sd_config_t CFG;

void setUp(void)
{
    fake_sd_reset();
    memset(&SD, 0, sizeof(SD));
    memset(&CFG, 0, sizeof(CFG));
}

void tearDown(void) {}

static void cfg_fill(vdog_sd_config_t *c, uint16_t chunk)
{
    fake_sd_fill_config(c, chunk);
}

/* Bring the core to READY with the scripted FAT32 card in place. */
static void sd_up_chunk(uint16_t chunk)
{
    cfg_fill(&CFG, chunk);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &CFG));
    fake_sd_bind_core(&SD); /* the fake's quiesce hook owns this pad token  */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READY, vdog_sd_state(&SD));
}

static void sd_up(void) { sd_up_chunk(1024u); }

static void sd_mount_ok(void)
{
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&SD));
}

static vdog_sd_handle_t *open_rec(const char *path, uint8_t create,
                              uint8_t write_access)
{
    vdog_sd_handle_t *h = fake_sd_hcell();
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_open_recording(&SD, path, create, write_access, h));
    return h;
}

/* ============================ pin / claim gate ========================== */

void test_pin_map_reviewed_passes(void)
{
    const char *reason = (const char *)0x1;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_check_pin_map(&vdog_sd_reviewed_map,
                                                          &reason));
    TEST_ASSERT_NULL(reason);
    TEST_ASSERT_EQUAL_UINT8(7u, vdog_sd_reviewed_map.sck);
    TEST_ASSERT_EQUAL_UINT8(8u, vdog_sd_reviewed_map.miso);
    TEST_ASSERT_EQUAL_UINT8(9u, vdog_sd_reviewed_map.mosi);
    TEST_ASSERT_EQUAL_UINT8(21u, vdog_sd_reviewed_map.cs);
}

void test_pin_map_null_refused(void)
{
    const char *reason = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_PINMAP, vdog_sd_check_pin_map(NULL, &reason));
    TEST_ASSERT_NOT_NULL(reason);
    /* a NULL out_reason must also be tolerated */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_PINMAP, vdog_sd_check_pin_map(NULL, NULL));
}

void test_pin_map_negative_battery(void)
{
    /* Every assignment but the reviewed one is refused — including the
     * classic SPI-SD default block and single-pin drift. */
    static const vdog_sd_pin_map_t bad[] = {
        { 18u, 19u, 23u, 5u },   /* the classic default block              */
        { 4u, 5u, 6u, 7u },
        { 7u, 8u, 9u, 10u },     /* CS elsewhere                            */
        { 7u, 9u, 8u, 21u },     /* MISO/MOSI swapped: roles wrong          */
        { 7u, 8u, 21u, 9u },     /* CS on a bus pin                         */
        { 6u, 8u, 9u, 21u },     /* SCK on strapping GPIO6                  */
        { 41u, 42u, 9u, 21u },   /* the PDM microphone pair                 */
        { 19u, 20u, 21u, 21u },  /* USB + duplicate                         */
        { 0u, 0u, 0u, 0u },
        { 48u, 47u, 46u, 45u }
    };
    size_t i;
    for (i = 0u; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        const char *reason = NULL;
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_PINMAP,
                                      vdog_sd_check_pin_map(&bad[i], &reason),
                                      "non-reviewed pin map accepted");
        TEST_ASSERT_NOT_NULL_MESSAGE(reason, "refusal without a reason");
    }
}

void test_pin_map_gate_before_any_driver_call(void)
{
    vdog_sd_config_t c;
    vdog_sd_t sd;
    cfg_fill(&c, 1024u);
    c.pins.sck = 18u;                     /* otherwise-perfect but not reviewed */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_PINMAP, vdog_sd_init(&sd, &c));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.probe_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.read_blocks_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_mount_calls);
}

/* ========================= config validation ============================ */

void test_init_rejects_null_args(void)
{
    cfg_fill(&CFG, 1024u);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_init(NULL, &CFG));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_init(&SD, NULL));
}

void test_init_requires_every_driver_fn(void)
{
    vdog_sd_driver_t broken;
    cfg_fill(&CFG, 1024u);
    memcpy(&broken, fake_sd_driver(), sizeof(broken));
    /* Each entry point the core depends on must be present or init refuses
     * rather than crash later (the contract is checked once, up front). */
    broken.probe = NULL;
    CFG.drv = &broken;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_init(&SD, &CFG));
    memcpy(&broken, fake_sd_driver(), sizeof(broken));
    broken.read_blocks = NULL;
    CFG.drv = &broken;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_init(&SD, &CFG));
    memcpy(&broken, fake_sd_driver(), sizeof(broken));
    broken.fs_mount = NULL;
    CFG.drv = &broken;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_init(&SD, &CFG));
    memcpy(&broken, fake_sd_driver(), sizeof(broken));
    broken.file_remove = NULL;
    CFG.drv = &broken;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_init(&SD, &CFG));
    memcpy(&broken, fake_sd_driver(), sizeof(broken));
    broken.file_truncate = NULL;
    CFG.drv = &broken;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_init(&SD, &CFG));
    /* a NULL driver at all */
    CFG.drv = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_init(&SD, &CFG));
}

void test_init_requires_clock(void)
{
    cfg_fill(&CFG, 1024u);
    CFG.now_us = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_init(&SD, &CFG));
}

void test_init_chunk_bounds(void)
{
    cfg_fill(&CFG, 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_init(&SD, &CFG));
    cfg_fill(&CFG, (uint16_t)(VDOG_SD_CHUNK_MAX + 1u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_init(&SD, &CFG));
    cfg_fill(&CFG, VDOG_SD_CHUNK_MIN);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &CFG));
    cfg_fill(&CFG, VDOG_SD_CHUNK_MAX);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &CFG));
}

/* ===================== retention pool (plan v2 F4) ====================== */

void test_usable_pool_exact_floor(void)
{
    TEST_ASSERT_EQUAL_UINT64(0ull, vdog_sd_usable_pool_bytes(0ull));
    TEST_ASSERT_EQUAL_UINT64(17ull, vdog_sd_usable_pool_bytes(20ull));
    TEST_ASSERT_EQUAL_UINT64(17ull, vdog_sd_usable_pool_bytes(21ull));
    TEST_ASSERT_EQUAL_UINT64(16ull, vdog_sd_usable_pool_bytes(19ull));
    TEST_ASSERT_EQUAL_UINT64(850ull, vdog_sd_usable_pool_bytes(1000ull));
    TEST_ASSERT_EQUAL_UINT64(859ull, vdog_sd_usable_pool_bytes(1011ull));
    TEST_ASSERT_EQUAL_UINT64(860ull, vdog_sd_usable_pool_bytes(1012ull));
}

void test_usable_pool_realistic_32gb(void)
{
    /* A "32 GB" card is 32e9 decimal bytes advertised by the vendor and
     * ~29.7 GiB of it is addressable; the pool must be floor(0.85*total)
     * computed exactly, not approximately. */
    const uint64_t total = 31940151552ull;   /* 62383104 sectors           */
    (void)total; /* the target build compiles the 64-bit asserts out       */
    TEST_ASSERT_EQUAL_UINT64(27149128819ull,
                             vdog_sd_usable_pool_bytes(total));
    TEST_ASSERT_EQUAL_UINT64(27200000000ull,
                             vdog_sd_usable_pool_bytes(32000000000ull));
}

void test_usable_pool_no_overflow(void)
{
    /* Independent formula: floor(17t/20) = t - ceil(3t/20), evaluated
     * without ever forming 3*t (which would overflow). */
    const uint64_t t = 0xFFFFFFFFFFFFFFFFull;
    const uint64_t q = t / 20ull;
    const uint64_t r = t % 20ull;
    const uint64_t ceil3 = (3ull * q) + ((3ull * r + 19ull) / 20ull);
    (void)ceil3; /* the target build compiles the 64-bit asserts out       */
    TEST_ASSERT_EQUAL_UINT64(t - ceil3, vdog_sd_usable_pool_bytes(t));
    /* and the pool never exceeds the volume, for many shapes */
    {
        unsigned i;
        for (i = 0u; i < 64u; ++i) {
            const uint64_t v = (i == 0u) ? 0ull : ((1ull << i) - 1ull);
            const uint64_t p = vdog_sd_usable_pool_bytes(v);
            TEST_ASSERT_TRUE_MESSAGE(p <= v, "pool exceeds volume");
            TEST_ASSERT_TRUE_MESSAGE(p >= (v / 2ull), "pool implausibly small");
        }
    }
}

/* ====================== classifier (plan v2 F1) ========================= */

/* The invariant that matters most: a card the core refuses must be refused
 * from RAW READS ONLY — no mount, no open, no write, ever. */
static void assert_refusal_left_the_medium_untouched(void)
{
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_vfs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_write_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_truncate_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_remove_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_sync_calls);
}

void test_mount_fat32_mbr_ok(void)
{
    vdog_sd_capacity_t cap;
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_FAT32, vdog_sd_last_fs_detail(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.probe_calls);
    TEST_ASSERT_EQUAL_UINT(2u, FAKE_SD.read_blocks_calls); /* MBR + VBR     */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_open_calls);   /* scratch only  */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_remove_calls); /* scratch gone  */
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_unmount_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.card_deinit_calls);
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_open_count(&SD));
    TEST_ASSERT_TRUE(fake_sd_exists(VDOG_SD_QUALIFY_PATH) == 0);
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&SD, &cap));
    TEST_ASSERT_EQUAL_UINT64(62500000ull * 512ull, cap.total_bytes);
    TEST_ASSERT_EQUAL_UINT64(cap.total_bytes - cap.free_bytes,
                             cap.allocated_bytes);
    TEST_ASSERT_EQUAL_UINT64(vdog_sd_usable_pool_bytes(cap.total_bytes),
                             cap.usable_bytes);
}

void test_mount_fat32_superfloppy_ok(void)
{
    /* No partition table at all: the BPB sits at LBA 0 (SDA format). */
    fake_sd_scenario_superfloppy_fat32(62491808u, "MSDOS5.0");
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.read_blocks_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_mount_calls);
}

void test_mount_no_card(void)
{
    fake_sd_card(0u);
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_CARD, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.read_blocks_calls);
    assert_refusal_left_the_medium_untouched();
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.card_deinit_calls); /* probe cleaned */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
    {
        vdog_sd_stats_t st;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
        TEST_ASSERT_EQUAL_UINT(1u, st.no_card_events);
    }
}

void test_mount_probe_io_error(void)
{
    sd_up();
    FAKE_SD.probe_rc = VDOG_SD_DRV_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, vdog_sd_state(&SD));
    assert_refusal_left_the_medium_untouched();
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
}

void test_mount_probe_no_mem_is_retryable(void)
{
    sd_up();
    FAKE_SD.probe_rc = VDOG_SD_DRV_NO_MEM;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_DRIVER, vdog_sd_mount(&SD));
    /* allocation pressure is transient: the core stays usable, pad free   */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READY, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
    FAKE_SD.probe_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&SD));
}

void test_mount_unformatted(void)
{
    fake_sd_scenario_unformatted();
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CORRUPT_FS, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.read_blocks_calls);
    assert_refusal_left_the_medium_untouched();
}

void test_mount_exfat_superfloppy(void)
{
    fake_sd_scenario_exfat_superfloppy();
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_UNSUPPORTED, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_UNSUPPORTED_FS, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_EXFAT, vdog_sd_last_fs_detail(&SD));
    assert_refusal_left_the_medium_untouched();
}

void test_mount_exfat_partition(void)
{
    fake_sd_scenario_mbr_type(0x07u);
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_UNSUPPORTED, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_EXFAT, vdog_sd_last_fs_detail(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.read_blocks_calls); /* LBA0 only     */
    assert_refusal_left_the_medium_untouched();
}

void test_mount_gpt_protective_mbr(void)
{
    fake_sd_scenario_mbr_type(0xEEu);
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_GPT, vdog_sd_last_fs_detail(&SD));
    assert_refusal_left_the_medium_untouched();
}

void test_mount_fat16_partition(void)
{
    fake_sd_scenario_mbr_type(0x06u);
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_UNSUPPORTED, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_FAT16, vdog_sd_last_fs_detail(&SD));
    assert_refusal_left_the_medium_untouched();
}

void test_mount_fat12_partition(void)
{
    fake_sd_scenario_mbr_type(0x01u);
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_UNSUPPORTED, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_FAT12, vdog_sd_last_fs_detail(&SD));
    assert_refusal_left_the_medium_untouched();
}

void test_mount_unknown_partition_type(void)
{
    fake_sd_scenario_mbr_type(0x83u);   /* Linux native: never touched      */
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    assert_refusal_left_the_medium_untouched();
}

void test_mount_self_referential_mbr(void)
{
    /* A 0x0B entry claiming to start at LBA 0 would make the parser read
     * its own boot sector forever; refused without a second read. */
    fake_sd_scenario_mbr_type(0x0Bu);
    FAKE_SD.part_lba = 0u;
    fake_sd_mbr_entry(FAKE_SD.lba0, 0u, 0x80u, 0x0Bu, 0u,
                      (uint32_t)FAKE_SD.total_sectors);
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.read_blocks_calls);
    assert_refusal_left_the_medium_untouched();
}

void test_mount_fat16_superfloppy(void)
{
    fake_sd_scenario_fat16_superfloppy();
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_UNSUPPORTED, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_FAT16, vdog_sd_last_fs_detail(&SD));
    assert_refusal_left_the_medium_untouched();
}

void test_mount_fat12_superfloppy(void)
{
    fake_sd_scenario_fat12_superfloppy();
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_UNSUPPORTED, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_FAT12, vdog_sd_last_fs_detail(&SD));
    assert_refusal_left_the_medium_untouched();
}

void test_mount_garbage_bpb(void)
{
    fake_sd_scenario_garbage_bpb();
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    assert_refusal_left_the_medium_untouched();
}

void test_mount_oem_bytes_never_decide(void)
{
    /* (a) a real FAT32 volume carrying a BSD OEM name qualifies. */
    fake_sd_scenario_superfloppy_fat32(62491808u, "BSD  4.4");
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_FAT32, vdog_sd_last_fs_detail(&SD));

    /* (b) THE TRAP: a FAT32 BPB whose OEM field literally reads
     * "EXFAT   " but whose bytes 11..63 hold live BPB data is a FAT volume
     * (only exFAT reserves those bytes), so geometry decides: qualify. */
    fake_sd_reset();
    FAKE_SD.image = FSD_IMG_SUPERFLOPPY;
    fake_sd_bpb_fat32(FAKE_SD.lba0, 62491808u, "EXFAT   ");
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_FAT32, vdog_sd_last_fs_detail(&SD));

    /* (c) a genuine exFAT VBR (reserved region all zero) is refused. */
    fake_sd_scenario_exfat_superfloppy();
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_UNSUPPORTED, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_EXFAT, vdog_sd_last_fs_detail(&SD));

    /* (d) mkfs.fat's OEM name on a FAT32 volume qualifies too. */
    fake_sd_scenario_superfloppy_fat32(62491808u, "mkfs.fat");
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
}

void test_mount_raw_read_fails(void)
{
    sd_up();
    FAKE_SD.read_rc = VDOG_SD_DRV_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, vdog_sd_state(&SD));
    assert_refusal_left_the_medium_untouched();
}

void test_mount_type_cross_check_fat16(void)
{
    /* Raw geometry says FAT32, the mounted volume says FAT16: the
     * disagreement is resolved AGAINST mounting, before any file opens. */
    sd_up();
    FAKE_SD.fs_hint = VDOG_SD_FS_FAT16;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_UNSUPPORTED, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_FAT16, vdog_sd_last_fs_detail(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_unmount_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.card_deinit_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
}

void test_mount_type_cross_check_unknown(void)
{
    sd_up();
    FAKE_SD.fs_hint = VDOG_SD_FS_NONE;   /* driver reports nothing          */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
}

/* ================= capacity sanity (plan v2 F4) ========================= */

void test_mount_capacity_zero_total(void)
{
    vdog_sd_capacity_t cap;
    sd_up();
    FAKE_SD.fs_total = 0ull;
    FAKE_SD.fs_free = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CAPACITY, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CAP_FAIL, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(0, vdog_sd_capacity(&SD, &cap));
    TEST_ASSERT_EQUAL_UINT64(0ull, cap.allocated_bytes); /* never underflow */
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_unmount_calls);
}

void test_mount_capacity_free_exceeds_total(void)
{
    vdog_sd_capacity_t cap;
    sd_up();
    FAKE_SD.fs_total = 1048576ull;
    FAKE_SD.fs_free = 2097152ull;   /* driver nonsense: free > total        */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CAPACITY, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CAP_FAIL, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(0, vdog_sd_capacity(&SD, &cap));
    TEST_ASSERT_EQUAL_UINT64(0ull, cap.allocated_bytes);
    TEST_ASSERT_EQUAL_UINT64(0ull, cap.total_bytes);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
}

void test_mount_capacity_32gb_geometry(void)
{
    vdog_sd_capacity_t cap;
    sd_up();
    FAKE_SD.fs_total = 31940151552ull;                 /* ~29.7 GiB         */
    FAKE_SD.fs_free = 30000000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&SD, &cap));
    TEST_ASSERT_EQUAL_UINT64(31940151552ull, cap.total_bytes);
    TEST_ASSERT_EQUAL_UINT64(1940151552ull, cap.allocated_bytes);
    TEST_ASSERT_EQUAL_UINT64(27149128819ull, cap.usable_bytes);
}

/* ============ [S1.8A] the volume re-read (plan 1.8 §6.1, row by row) =====
 * vdog_sd_capacity_refresh() is the ONE question a pruner asks before it
 * prices anything, so every row of its contract is pinned with the driver
 * CALL COUNTER — including the two rows that must make no call at all.
 * The geometry half matters as much as the volume half: every price the
 * pruner derives is a multiple of the cluster unit the boot record stated,
 * so a re-read that disturbed it would silently re-price the whole card. */

/* ---- 64-bit equality that means the same thing in BOTH builds -----------
 * The native env links Unity 2.6.1 (64-bit asserts live). The embedded env's
 * IDF unity config has UNITY_SUPPORT_64 off, where TEST_ASSERT_EQUAL_UINT64
 * expands to a UnityStrErr64 failure that never READS its operands, so a
 * figure this suite exists to pin would go unread in that build (and the
 * xtensa gcc says "set but not used"). This is the convention stage 1.3's
 * capture suite carries (test/test_vdog_capture/fake_capture.h:ASSERT_U64):
 * full width, both operands genuinely read, names them on failure.        */
#ifndef ASSERT_U64
#define ASSERT_U64_M(expected, actual, msg)                                \
    TEST_ASSERT_TRUE_MESSAGE((uint64_t)(expected) == (uint64_t)(actual),   \
                             (msg))
#define ASSERT_U64(expected, actual)                                       \
    ASSERT_U64_M(expected, actual, #expected " == " #actual)
#endif
void test_cap_refresh_tracks_the_card(void)
{
    vdog_sd_capacity_t cap;

    sd_mount_ok();
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&SD, &cap));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(4096u, cap.bytes_per_cluster,
                                   "the fake's BPB states 8 sectors/cluster");
    FAKE_SD.fs_total = 2000000000ull;   /* the card has shrunk since boot  */
    FAKE_SD.fs_free = 1500000000ull;
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_cap_calls); /* qualification did
                                                       * NOT ask through the
                                                       * re-read entry      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_capacity_refresh(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_cap_calls); /* exactly one ask   */
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&SD, &cap));
    ASSERT_U64(2000000000ull, cap.total_bytes);
    ASSERT_U64(1500000000ull, cap.free_bytes);
    ASSERT_U64(500000000ull, cap.allocated_bytes);
    ASSERT_U64(vdog_sd_usable_pool_bytes(2000000000ull),
               cap.usable_bytes);
    /* GEOMETRY survives a volume re-read: a free-space change is not a
     * format change, and the pruner prices in this unit [Q4].            */
    TEST_ASSERT_EQUAL_UINT(4096u, cap.bytes_per_cluster);
    TEST_ASSERT_EQUAL_UINT((unsigned)VDOG_SD_QUALIFIED,
                           (unsigned)vdog_sd_state(&SD));
}

void test_cap_refresh_refuses_a_lie_and_updates_nothing(void)
{
    vdog_sd_capacity_t cap;
    uint64_t good_total, good_free, good_alloc;
    int err_before;

    sd_mount_ok();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_capacity_refresh(&SD));
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&SD, &cap));
    good_total = cap.total_bytes;
    good_free = cap.free_bytes;
    good_alloc = cap.allocated_bytes;
    err_before = vdog_sd_last_error(&SD);

    FAKE_SD.fs_total = 1000000ull;
    FAKE_SD.fs_free = 1000001ull;  /* impossible: free above total         */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CAPACITY,
                          vdog_sd_capacity_refresh(&SD));
    TEST_ASSERT_EQUAL_UINT(2u, FAKE_SD.fs_cap_calls); /* asked, then refused*/
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&SD, &cap));
    ASSERT_U64_M(good_total, cap.total_bytes,
                 "a capacity lie updated the snapshot");
    ASSERT_U64(good_free, cap.free_bytes);
    ASSERT_U64(good_alloc, cap.allocated_bytes);
    TEST_ASSERT_EQUAL_UINT(1u, cap.valid);
    /* A LIE IS NOT A DRIVER FAULT: the session stays up (the operator can
     * still read the card) and last_error keeps its previous meaning,
     * because a core-computed refusal reports no driver verdict.         */
    TEST_ASSERT_EQUAL_UINT((unsigned)VDOG_SD_QUALIFIED,
                           (unsigned)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(err_before, vdog_sd_last_error(&SD));
}

void test_cap_refresh_refused_before_qualification(void)
{
    sd_up(); /* READY: configured, nothing mounted, nothing qualified      */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
                          vdog_sd_capacity_refresh(&SD));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_cap_calls); /* ZERO driver asks   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_capacity_refresh(NULL));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_cap_calls);
}

void test_cap_refresh_absent_entry_invents_nothing(void)
{
    vdog_sd_config_t cfg;
    vdog_sd_capacity_t cap;
    uint64_t stale_total;

    cfg_fill(&cfg, 1024u);
    cfg.drv = fake_sd_driver_no_capacity(); /* a pre-1.8 driver            */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &cfg));
    fake_sd_bind_core(&SD);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&SD, &cap));
    stale_total = cap.total_bytes;
    FAKE_SD.fs_total = 123456789ull; /* the card now says something else   */
    FAKE_SD.fs_free = 1ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_ENTRY,
                          vdog_sd_capacity_refresh(&SD));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_cap_calls); /* entry never reached*/
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&SD, &cap));
    ASSERT_U64_M(stale_total, cap.total_bytes,
                 "the core invented a volume figure");
    TEST_ASSERT_EQUAL_UINT((unsigned)VDOG_SD_QUALIFIED,
                           (unsigned)vdog_sd_state(&SD));
}

void test_cap_refresh_bounded_refusal_preserves_the_card(void)
{
    vdog_sd_capacity_t cap;
    uint64_t kept_total;

    sd_mount_ok();
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&SD, &cap));
    kept_total = cap.total_bytes;
    FAKE_SD.fs_cap_rc = VDOG_SD_DRV_DENIED; /* filesystem says no: bounded  */
    FAKE_SD.fs_total = 7ull;                /* would be a lie if believed  */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED, vdog_sd_capacity_refresh(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_cap_calls);
    TEST_ASSERT_EQUAL_UINT((unsigned)VDOG_SD_QUALIFIED,
                           (unsigned)vdog_sd_state(&SD)); /* session lives  */
    ASSERT_U64(kept_total, cap.total_bytes);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_unmount_calls);
    /* and it is retryable: disarm and the very next ask succeeds          */
    FAKE_SD.fs_cap_rc = 0;
    FAKE_SD.fs_total = 900000000ull;
    FAKE_SD.fs_free = 800000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_capacity_refresh(&SD));
    TEST_ASSERT_EQUAL_UINT(2u, FAKE_SD.fs_cap_calls);
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&SD, &cap));
    ASSERT_U64(900000000ull, cap.total_bytes);
}

void test_cap_refresh_driver_refusal_fails_the_session(void)
{
    sd_mount_ok();
    FAKE_SD.fs_cap_rc = VDOG_SD_DRV_IO; /* a fatal driver face (plan §4.6) */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_capacity_refresh(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_cap_calls);
    TEST_ASSERT_EQUAL_UINT((unsigned)VDOG_SD_IO_FAULT,
                           (unsigned)vdog_sd_state(&SD));
    /* the SAME teardown every other fatal driver answer pays — a capacity
     * probe that faults cannot leave a half-mounted card behind.          */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_unmount_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.card_deinit_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
    /* and the next ask is refused WITHOUT a driver call: the handle is no
     * longer QUALIFIED, so a stale snapshot can never be re-blessed.     */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
                          vdog_sd_capacity_refresh(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_cap_calls);
}


/* ================= qualification of the scratch file ==================== */

void test_mount_readonly_card(void)
{
    fake_sd_write_protect(1u);
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_READ_ONLY, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READ_ONLY, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_open_calls); /* the scratch try */
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_write_calls); /* never written   */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.card_deinit_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
}

void test_mount_qualification_readback_mismatch(void)
{
    /* The driver reports success but the bytes never land: only a real
     * read-back comparison can catch this, so the core does one. */
    sd_up();
    FAKE_SD.corrupt_writes = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, vdog_sd_state(&SD));
    TEST_ASSERT_TRUE(FAKE_SD.file_write_calls > 0u);
    TEST_ASSERT_TRUE(FAKE_SD.file_read_calls > 0u);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.card_deinit_calls);
}

void test_mount_qualification_sync_fails(void)
{
    /* FatFs defers writes, so a media fault surfaces at the sync. A
     * READABLE medium does NOT prove write protection (review R1-11):
     * the READ_ONLY state belongs to the driver's own verdict (see the
     * write-protect card cases), never to a read-probe guess. A generic
     * IO sync failure lands honestly on IO_FAULT. */
    sd_up();
    FAKE_SD.file_sync_rc = VDOG_SD_DRV_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_unmount_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.card_deinit_calls);
}

void test_mount_qualification_write_fails_dead_media(void)
{
    /* Same write-step failure, but the medium cannot even serve reads:
     * that is a transport fault, NOT a write-protected card. */
    sd_up();
    FAKE_SD.file_write_rc = VDOG_SD_DRV_IO;
    /* classification reads LBA0 + VBR (2 reads); everything after that —
     * including the WP health probe — reports a transport fault        */
    FAKE_SD.read_fail_after = 2;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_unmount_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.card_deinit_calls);
}

void test_mount_qualification_write_fails_readable_is_io_fault(void)
{
    /* Review R1-11: a card that still serves READS while its qualification
     * WRITE fails on a generic driver error is a TRANSPORT fault, not a
     * write-protected card. READ_ONLY requires the driver's own verdict. */
    sd_up();
    FAKE_SD.file_write_rc = VDOG_SD_DRV_IO; /* writes refused, reads fine  */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.card_deinit_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
}

void test_mount_qualification_truncate_fails(void)
{
    sd_up();
    FAKE_SD.file_truncate_rc = VDOG_SD_DRV_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, vdog_sd_state(&SD));
}

void test_mount_qualification_stall(void)
{
    sd_up();
    FAKE_SD.file_sync_rc = VDOG_SD_DRV_TIMEOUT;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STALL, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_STALL, vdog_sd_state(&SD));
}

void test_mount_scratch_must_be_removed(void)
{
    /* "qualified" includes "scratch gone": a card that cannot remove its
     * own scratch file is not qualified (it would leak a stray file). */
    sd_up();
    FAKE_SD.file_remove_rc = VDOG_SD_DRV_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
}

void test_mount_qualification_is_chunked(void)
{
    /* 1 KiB of qualification material through a 256-byte chunk window:
     * four writes, four reads — the driver never sees an unbounded call. */
    sd_up_chunk(256u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_UINT(4u, FAKE_SD.file_write_calls);
    TEST_ASSERT_EQUAL_UINT(4u, FAKE_SD.file_read_calls);
}

/* ==================== recording gate + path hygiene ===================== */

void test_open_rejects_null(void)
{
    vdog_sd_handle_t *h = NULL;
    sd_mount_ok();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_open_recording(NULL, "/recordings/a.bin", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_open_recording(&SD, "/recordings/a.bin", 1, 1, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_open_recording(&SD, NULL, 1, 1, (h = fake_sd_hcell())));
}

void test_open_path_hygiene(void)
{
    static const char *bad[] = {
        "",                          /* empty                               */
        "recordings/a.bin",          /* relative                            */
        "/",                         /* the volume root itself              */
        "/recordings/",              /* a prefix, not a file                */
        "/recordings//a.bin",        /* empty element                       */
        "/recordings/./a.bin",       /* "." element                         */
        "/recordings/../secret.bin", /* traversal                           */
        "/../etc/passwd",            /* traversal at the top                */
        "/recordings\\a.bin",        /* backslash is not a separator        */
        "/RECORDINGS/a.bin/../b.bin",/* traversal under any case            */
        "/recordings/\0pad",         /* embedded NUL stops at 0 length      */
    };
    size_t i;
    sd_mount_ok();
    for (i = 0u; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        vdog_sd_handle_t *h = NULL;
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG,
            vdog_sd_open_recording(&SD, bad[i], 1, 1, (h = fake_sd_hcell())),
            "unhygienic path accepted");
        TEST_ASSERT_EQUAL_UINT(0u, h->magic); /* nothing stamped out        */
    }
    /* zero driver involvement for every refusal above */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_open_calls); /* the scratch     */
}

void test_open_rejects_overlong_path(void)
{
    char path[VDOG_SD_PATH_MAX + 32u];
    vdog_sd_handle_t *h = NULL;
    unsigned i;
    sd_mount_ok();
    path[0] = '/';
    for (i = 1u; i < sizeof(path) - 1u; ++i) {
        path[i] = 'a';
    }
    path[sizeof(path) - 1u] = '\0';
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_open_recording(&SD, path, 1, 1, (h = fake_sd_hcell())));
    /* exactly at the limit is fine */
    memset(path, 'b', VDOG_SD_PATH_MAX);
    memcpy(path, "/recordings/", 12u);
    path[VDOG_SD_PATH_MAX] = '\0';
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_open_recording(&SD, path, 1, 1, (h = fake_sd_hcell())));
}

void test_open_rejects_scratch_path(void)
{
    vdog_sd_handle_t *h = NULL;
    sd_mount_ok();
    /* The qualification scratch file is never a recording target, and FAT
     * volumes are case-insensitive, so the comparison must be too. */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_open_recording(&SD, VDOG_SD_QUALIFY_PATH, 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_open_recording(&SD, "/VDOG_SD_QUAL.TMP", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_open_recording(&SD, "/recordings/../../vdog_sd_qual.tmp", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_open_calls);
}

void test_open_outside_record_prefix(void)
{
    vdog_sd_handle_t *h = NULL;
    sd_mount_ok();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_open_recording(&SD, "/boot.bin", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_open_recording(&SD, "/recordings", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_open_recording(&SD, "/recordingsx/a.bin", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_open_calls);
}

void test_open_refused_before_qualification(void)
{
    vdog_sd_handle_t *h = NULL;
    unsigned opens_before;
    vdog_sd_stats_t st;
    sd_up();                                  /* READY, never mounted       */
    opens_before = FAKE_SD.file_open_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
        vdog_sd_open_recording(&SD, "/recordings/a.bin", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_UINT(0u, h->magic); /* refused: nothing stamped out   */
    TEST_ASSERT_EQUAL_UINT(opens_before, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_EQUAL_UINT(1u, st.refused_prequal);
    /* and in every error state too */
    fake_sd_scenario_exfat_superfloppy();
    (void)vdog_sd_mount(&SD);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
        vdog_sd_open_recording(&SD, "/recordings/a.bin", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_UINT(opens_before, FAKE_SD.file_open_calls);
}

void test_open_refused_after_unmount(void)
{
    vdog_sd_handle_t *h = NULL;
    sd_mount_ok();
    h = open_rec("/recordings/a.bin", 1, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READY, vdog_sd_state(&SD));
    /* the gate re-locks immediately: no recording I/O without a fresh
     * full qualification */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
        vdog_sd_open_recording(&SD, "/recordings/b.bin", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_open_recording(&SD, "/recordings/b.bin", 1, 1, (h = fake_sd_hcell())));
}

void test_open_handle_table_full(void)
{
    vdog_sd_handle_t *h[VDOG_SD_MAX_HANDLES + 2u];
    unsigned i;
    sd_mount_ok();
    for (i = 0u; i < VDOG_SD_MAX_HANDLES; ++i) {
        char name[32];
        sprintf(name, "/recordings/f%u.bin", i);
        h[i] = NULL;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
            vdog_sd_open_recording(&SD, name, 1, 1, (h[i] = fake_sd_hcell())));
        TEST_ASSERT_NOT_NULL(h[i]);
    }
    TEST_ASSERT_EQUAL_UINT8(VDOG_SD_MAX_HANDLES, vdog_sd_open_count(&SD));
    h[i] = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE,
        vdog_sd_open_recording(&SD, "/recordings/overflow.bin", 1, 1, (h[i] = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_UINT(0u, h[i]->magic); /* full table bounded, no leak */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h[0]));
    h[i] = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_open_recording(&SD, "/recordings/recycled.bin", 1, 1, (h[i] = fake_sd_hcell())));
}

/* ========================= handle ownership ============================= */

void test_handle_rejects(void)
{
    vdog_sd_handle_t *h;
    vdog_sd_handle_t forged;
    vdog_sd_stats_t st;
    unsigned opens_before, writes_before;
    sd_mount_ok();
    h = open_rec("/recordings/a.bin", 1, 1);

    /* Forged VALUES: handles are caller-owned values, so forgery means
     * tampering with the stamped fields — every variant is refused here
     * and NEVER reaches the driver. (An honest, LIVE copy is a valid
     * handle by design; what must die is a STALE one — see the
     * slot-reuse case below and the stale-after-close asserts.)   */
    forged = *h;
    opens_before = FAKE_SD.file_open_calls;
    writes_before = FAKE_SD.file_write_calls;
    {
        uint8_t buf[8] = {0};
        uint32_t n = 0u;
        forged = *h; forged.magic ^= 0x1u;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_write(&SD, &forged, buf, 8u, &n));
        forged = *h; forged.slot = (uint16_t)(VDOG_SD_MAX_HANDLES + 3u);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_read(&SD, &forged, buf, 8u, &n));
        forged = *h; forged._reserved = 0xA5u;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_flush(&SD, &forged));
        forged = *h; forged.gen += 1u;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_truncate(&SD, &forged, 0u));
        {
            uint64_t sz = 0ull;
            forged = *h; forged.magic = 0u;
            TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_size(&SD, &forged, &sz));
        }
        forged = *h; forged.gen ^= 0xFFFF0000u;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_seek(&SD, &forged, 0u));
        forged = *h; forged.magic ^= 0xFFu;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_close(&SD, &forged));
    }
    TEST_ASSERT_EQUAL_UINT(writes_before, FAKE_SD.file_write_calls);
    TEST_ASSERT_EQUAL_UINT(opens_before, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_TRUE(st.handle_rejects >= 7u);

    /* a zeroed / bogus handle */
    {
        vdog_sd_handle_t zero;
        memset(&zero, 0, sizeof(zero));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_seek(&SD, &zero, 0u));
        zero.magic = VDOG_SD_HANDLE_MAGIC;
        zero.slot = (uint16_t)(VDOG_SD_MAX_HANDLES + 3u);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_seek(&SD, &zero, 0u));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
    /* stale after close (generation bumped) */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_seek(&SD, h, 0u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_close(&SD, h)); /* double */
}

void test_handle_stale_after_unmount(void)
{
    vdog_sd_handle_t *h;
    const vdog_sd_handle_t *h2;
    sd_mount_ok();
    h = open_rec("/recordings/a.bin", 1, 1);
    h2 = open_rec("/recordings/b.bin", 1, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));  /* drains both   */
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_open_count(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_seek(&SD, h, 0u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_close(&SD, h2));
    /* the driver saw both closes (plus the qualification scratch close):
     * no leaked file objects */
    TEST_ASSERT_EQUAL_UINT(3u, FAKE_SD.file_close_calls);
}

/* Reviewer round-1 finding A (mutation M6): closing a file bumps the
 * generation; opening ANOTHER file in the SAME slot must still refuse the
 * old handle. If the core merely compared "is this pointer in the table",
 * a recycled slot would silently accept a dangling handle — so this test
 * reuses a slot deliberately and asserts the stale value is rejected with
 * zero driver traffic. */
void test_handle_stale_after_slot_reuse(void)
{
    vdog_sd_handle_t *h1, stale, *h2;
    uint8_t buf[16] = {0};
    uint32_t n = 0u;
    uint64_t sz = 0ull;
    vdog_sd_stats_t st0, st1;
    unsigned opens0, writes0, closes0;

    sd_mount_ok();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st0));
    h1 = open_rec("/recordings/first.bin", 1, 1);
    stale = *h1;                              /* a valid COPY of live data  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h1));
    /* the very next open must land in the just-freed slot 0 (reuse) */
    h2 = open_rec("/recordings/second.bin", 1, 1);
    TEST_ASSERT_EQUAL_UINT16(h1->slot, h2->slot); /* same slot, new file    */

    opens0 = FAKE_SD.file_open_calls;
    writes0 = FAKE_SD.file_write_calls;
    closes0 = FAKE_SD.file_close_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_seek(&SD, &stale, 0u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_write(&SD, &stale, buf, 8u, &n));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_read(&SD, &stale, buf, 8u, &n));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_flush(&SD, &stale));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_size(&SD, &stale, &sz));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_truncate(&SD, &stale, 0u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_close(&SD, &stale));
    /* the driver never saw the recycled-slot handle */
    TEST_ASSERT_EQUAL_UINT(opens0, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_UINT(writes0, FAKE_SD.file_write_calls);
    TEST_ASSERT_EQUAL_UINT(closes0, FAKE_SD.file_close_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st1));
    TEST_ASSERT_TRUE(st1.handle_rejects >= st0.handle_rejects + 7u);
    /* and the live handle in that same slot still works */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h2, 0u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h2));
}

void test_open_missing_recording_is_bounded(void)
{
    vdog_sd_handle_t *h;
    vdog_sd_stats_t st;
    sd_mount_ok();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_FOUND,
        vdog_sd_open_recording(&SD, "/recordings/ghost.bin", 0u, 0u,
                               (h = fake_sd_hcell())));
    /* bounded: the session survives and stays QUALIFIED */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_open_count(&SD));
    /* a live read of an absent file is the same bounded answer */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_FOUND,
        vdog_sd_open_recording(&SD, "/recordings/ghost.bin", 0u, 1u,
                               (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
}

void test_readonly_handle_cannot_write(void)
{
    vdog_sd_handle_t *h;
    uint8_t buf[4] = {1, 2, 3, 4};
    uint32_t n = 0u;
    uint8_t seed[16];
    unsigned i;
    for (i = 0u; i < sizeof(seed); ++i) { seed[i] = (uint8_t)i; }
    sd_mount_ok();
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_file("/recordings/ro.bin", seed,
                                               (uint32_t)sizeof(seed)));
    h = open_rec("/recordings/ro.bin", 0, 0);        /* open-existing, read */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_write(&SD, h, buf, 4u, &n));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_write_calls); /* qualification only */
    {
        uint8_t rb[16];
        uint32_t got = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, rb, 16u, &got));
        TEST_ASSERT_EQUAL_UINT(16u, got);
        TEST_ASSERT_EQUAL_MEMORY(seed, rb, 16u);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
}

/* ============================ I/O semantics ============================= */

void test_write_read_roundtrip_chunked(void)
{
    vdog_sd_handle_t *h;
    static uint8_t payload[5000];
    static uint8_t readback[5000];
    uint32_t written = 0u, got = 0u, size = 0u;
    uint64_t sz64 = 0ull;
    unsigned i, w_before, r_before;
    sd_up_chunk(2048u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    h = open_rec("/recordings/clip1.bin", 1, 1);
    for (i = 0u; i < sizeof(payload); ++i) {
        payload[i] = (uint8_t)((i * 31u) + 7u);
    }
    w_before = FAKE_SD.file_write_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&SD, h, payload,
                                                 (uint32_t)sizeof(payload),
                                                 &written));
    TEST_ASSERT_EQUAL_UINT(sizeof(payload), written);
    /* 5000 bytes through a 2048-byte window is exactly three driver calls */
    TEST_ASSERT_EQUAL_UINT(3u, FAKE_SD.file_write_calls - w_before);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&SD, h, &sz64));
    TEST_ASSERT_EQUAL_UINT64(5000ull, sz64);
    size = (unsigned)sz64;
    TEST_ASSERT_EQUAL_UINT(sizeof(payload), size);

    r_before = FAKE_SD.file_read_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, 0ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, readback,
                                                (uint32_t)sizeof(readback),
                                                &got));
    TEST_ASSERT_EQUAL_UINT(sizeof(readback), got);
    TEST_ASSERT_EQUAL_UINT(3u, FAKE_SD.file_read_calls - r_before);
    TEST_ASSERT_EQUAL_MEMORY(payload, readback, sizeof(payload));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
    /* and the bytes are really on the medium */
    {
        const fsd_file_t *f = fake_sd_find_file("/recordings/clip1.bin");
        TEST_ASSERT_NOT_NULL(f);
        TEST_ASSERT_EQUAL_UINT(sizeof(payload), f->size);
        TEST_ASSERT_EQUAL_MEMORY(payload, f->data, sizeof(payload));
    }
}

void test_read_short_at_eof(void)
{
    vdog_sd_handle_t *h;
    uint8_t buf[64];
    uint32_t written = 0u, got = 99u;
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    h = open_rec("/recordings/short.bin", 1, 1);
    memset(buf, 0xA5u, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&SD, h, buf, 10u, &written));
    TEST_ASSERT_EQUAL_UINT(10u, written);
    memset(buf, 0u, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, buf, 64u, &got));
    TEST_ASSERT_EQUAL_UINT(0u, got);                 /* stream is at EOF    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, 4ull));
    got = 99u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, buf, 64u, &got));
    TEST_ASSERT_EQUAL_UINT(6u, got);                 /* the tail only       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, 1000ull));
    got = 99u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, buf, 64u, &got));
    TEST_ASSERT_EQUAL_UINT(0u, got);                 /* past EOF is not err */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
}

void test_range_guards_never_wrap(void)
{
    vdog_sd_handle_t *h;
    uint8_t buf[4] = {1, 2, 3, 4};
    uint32_t n = 0u;
    unsigned w_before, t_before;
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    h = open_rec("/recordings/fat32max.bin", 1, 1);
    w_before = FAKE_SD.file_write_calls;
    t_before = FAKE_SD.file_truncate_calls;

    /* offsets are 64-bit truth: anything past the FAT32 single-file limit
     * is refused cleanly, never narrowed to 32 bits and wrapped */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_RANGE,
        vdog_sd_seek(&SD, h, VDOG_SD_FAT32_MAX_BYTES + 1ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, VDOG_SD_FAT32_MAX_BYTES));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_RANGE, vdog_sd_write(&SD, h, buf, 2u, &n));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_RANGE, vdog_sd_read(&SD, h, buf, 2u, &n));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_RANGE,
        vdog_sd_truncate(&SD, h, VDOG_SD_FAT32_MAX_BYTES + 1ull));
    TEST_ASSERT_EQUAL_UINT(w_before, FAKE_SD.file_write_calls);
    TEST_ASSERT_EQUAL_UINT(t_before, FAKE_SD.file_truncate_calls);

    /* zero-length requests are legal and touch nothing */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, 0ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&SD, h, NULL, 0u, &n));
    TEST_ASSERT_EQUAL_UINT(0u, n);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, NULL, 0u, &n));
    TEST_ASSERT_EQUAL_UINT(0u, n);
    TEST_ASSERT_EQUAL_UINT(w_before, FAKE_SD.file_write_calls);
    /* NULL buffer with a nonzero length is an argument error */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_write(&SD, h, NULL, 1u, &n));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_read(&SD, h, NULL, 1u, &n));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
}

void test_truncate_shrink_and_extend_zero(void)
{
    vdog_sd_handle_t *h;
    uint8_t buf[100];
    uint8_t rb[80];
    uint32_t written = 0u, got = 0u;
    uint64_t sz = 999ull;
    unsigned i;
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    h = open_rec("/recordings/trim.bin", 1, 1);
    for (i = 0u; i < sizeof(buf); ++i) { buf[i] = (uint8_t)(i + 1u); }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&SD, h, buf, 100u, &written));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&SD, h, &sz));
    TEST_ASSERT_EQUAL_UINT64(100ull, sz);

    /* shrink: the stream offset clamps to the new end */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_truncate(&SD, h, 40ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&SD, h, &sz));
    TEST_ASSERT_EQUAL_UINT64(40ull, sz);
    got = 99u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, rb, 10u, &got));
    TEST_ASSERT_EQUAL_UINT(0u, got);                 /* offset was clamped  */

    /* extend: the gap reads back as zeros, never stale blocks */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_truncate(&SD, h, 80ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, 40ull));
    got = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, rb, 40u, &got));
    TEST_ASSERT_EQUAL_UINT(40u, got);
    for (i = 0u; i < 40u; ++i) { TEST_ASSERT_EQUAL_UINT8(0u, rb[i]); }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_truncate(&SD, h, 0ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&SD, h, &sz));
    TEST_ASSERT_EQUAL_UINT64(0ull, sz);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
}

void test_flush_and_size_are_measured_ops(void)
{
    vdog_sd_handle_t *h;
    uint8_t buf[10] = {0};
    uint32_t written = 0u;
    vdog_sd_stats_t st;
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_EQUAL_UINT(1u, st.sync.ops);
    h = open_rec("/recordings/flush.bin", 1, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&SD, h, buf, 10u, &written));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_flush(&SD, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_flush(&SD, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_EQUAL_UINT(3u, st.sync.ops);
    TEST_ASSERT_EQUAL_UINT(1u, st.truncate.ops);      /* qualification only */
    TEST_ASSERT_EQUAL_UINT(2u, st.write.ops);
    TEST_ASSERT_EQUAL_UINT(1u, st.mounts_ok);
    TEST_ASSERT_EQUAL_UINT(0u, st.write.stalls);
}

/* ===================== fault mapping / bounded errors =================== */

/* Stall counting is clock-derived, and stall_timeout_us == 0 means the
 * threshold is DISABLED (a policy knob, not a missing value): ops still
 * get full stats, but nothing is ever counted as a stall. The ==boundary
 * is "strictly greater", proven on both sides. */
void test_stall_threshold_zero_disables_counting(void)
{
    vdog_sd_stats_t st;
    sd_up();
    CFG.stall_timeout_us = 0u;                 /* 0 = never count stalls  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &CFG));
    FAKE_SD.stall_us = 100000;                 /* every op looks slow     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_EQUAL_UINT(0u, st.mount.stalls);
    TEST_ASSERT_TRUE(st.mount.ops > 0u);       /* latency still measured */
    TEST_ASSERT_TRUE(st.mount.total_us > 0ull);
}

void test_stall_boundary_is_strictly_greater(void)
{
    vdog_sd_stats_t st;
    sd_up();
    /* exactly at the threshold: not a stall */
    FAKE_SD.stall_us = 5000;                   /* cfg_fill set 500000; override */
    CFG.stall_timeout_us = 5000u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &CFG));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_EQUAL_UINT(0u, st.mount.stalls);
    /* one microsecond over: every op crosses it */
    sd_up();
    FAKE_SD.stall_us = 5001;
    CFG.stall_timeout_us = 5000u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &CFG));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_TRUE(st.mount.stalls > 0u);
}

/* The chunking policy is exercised at its extremes: chunk_max = MIN (1
 * byte per driver call) and MAX (4096) must deliver byte-identical
 * results through the bounded write->read-back->size->seek path. */
void test_chunk_boundaries_min_max(void)
{
    static const uint16_t chunks[] = { VDOG_SD_CHUNK_MIN, 2u, 3u,
                                       VDOG_SD_CHUNK_MAX };
    uint8_t src[1000];
    uint8_t rb[1000];
    uint32_t written = 0u, got = 0u;
    uint64_t sz = 999ull;
    size_t i, c;
    for (i = 0u; i < sizeof(src); ++i) { src[i] = (uint8_t)(i * 7u + 1u); }
    for (c = 0u; c < sizeof(chunks) / sizeof(chunks[0]); ++c) {
        vdog_sd_handle_t *h;
        char tag[32];
        sprintf(tag, "chunk=%u", (unsigned)chunks[c]);
        char path[48];
        sd_up_chunk(chunks[c]);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_mount(&SD), tag);
        /* Exclusive create (review R1-4) would refuse to reuse an
         * incumbent file — every pass writes its own honest file. */
        sprintf(path, "/recordings/chunked_%u.bin", (unsigned)c);
        h = open_rec(path, 1, 1);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
            vdog_sd_write(&SD, h, src, (uint32_t)sizeof(src), &written), tag);
        TEST_ASSERT_EQUAL_UINT_MESSAGE((uint32_t)sizeof(src), written, tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_flush(&SD, h), tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_size(&SD, h, &sz), tag);
        TEST_ASSERT_EQUAL_UINT64_MESSAGE((uint64_t)sizeof(src), sz, tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_seek(&SD, h, 0u), tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
            vdog_sd_read(&SD, h, rb, (uint32_t)sizeof(rb), &got), tag);
        TEST_ASSERT_EQUAL_UINT_MESSAGE((uint32_t)sizeof(src), got, tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(src, rb, sizeof(src)), tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_close(&SD, h), tag);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    }
}

/* ================= review 1.4 R1-1/R1-2: geometry at SPEC offsets ======= */

/* The Reviewer's reference 32 GB card: MBR partition at LBA 2048, VBR
 * BPB_HiddSec 2048 (disk-absolute), BPB_TotSec32 62491808 at byte 32,
 * BPB_FATSz32 7630 at byte 36, 64 sectors/cluster, 32 reserved, 2 FATs.
 * The first implementation read HiddSec(28) as TotSec32 and 16 bits at
 * 32 — and refused exactly this healthy card. Cluster count here is
 * (62491808 - 32 - 2*7630) / 64 = 976192: unambiguously FAT32. */
void test_mount_reference_32gb_geometry_mounts(void)
{
    fake_sd_reset();
    FAKE_SD.image = FSD_IMG_MBR;
    FAKE_SD.part_lba = 2048u;
    FAKE_SD.part_boot = 0x80u;
    fake_sd_mbr_entry(FAKE_SD.lba0, 0u, 0x80u, 0x0Bu, 2048u, 62495872u);
    fake_sd_set_hiddsec(2048u);
    fake_sd_bpb(FAKE_SD.vbr, 512u, 64u, 32u, 2u, 0u, 0u, 0u, 62491808u,
                7630u, "MSDOS5.0");
    FAKE_SD.vbr_valid = 1u;
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_FAT32, (int)vdog_sd_last_fs_detail(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
}

/* R1-2, refused BEFORE the read: a partition entry whose start+length
 * runs past the card is corrupt geometry — not one sector of the
 * claimed VBR may be requested. */
void test_mount_partition_overflow_refused_before_vbr(void)
{
    fake_sd_scenario_mbr_fat32_geom(62491808u, 8192u, 62491809u, 0u);
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.read_blocks_calls); /* LBA0 only    */
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD != (int)vdog_sd_state(&SD), 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));
}

void test_mount_zero_length_partition_is_corrupt(void)
{
    fake_sd_scenario_mbr_fat32_geom(62491808u, 8192u, 0u, 0u);
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.read_blocks_calls);
}

/* The volume may not claim more sectors than its partition holds, even
 * when both fit on the card: inside-partition and inside-card are TWO
 * distinct bounds (the first version checked only the card). */
void test_mount_volume_beyond_partition_extent_is_corrupt(void)
{
    fake_sd_scenario_mbr_fat32_geom(62491808u, 8192u, 62491807u, 0u);
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
}

/* BPB_HiddSec must name the partition start (or 0, the partition-
 * relative convention some formatters use) — any other value is a lie
 * about where the volume lives. */
void test_mount_hiddsec_mismatch_is_corrupt(void)
{
    fake_sd_scenario_mbr_fat32_geom(62491808u, 2048u, 62495872u, 4096u);
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
}

/* A FAT32-shaped BPB whose extended record does not start the root
 * directory at the first usable cluster (BPB_RootClus32 at 44, per the
 * pinned ff.c) is corrupt geometry, not a FAT32 volume. */
void test_mount_rootclus_not_two_is_corrupt(void)
{
    fake_sd_scenario_mbr_fat32_geom(62491808u, 8192u, 62491808u, 8192u);
    FAKE_SD.vbr[44] = 0u;
    FAKE_SD.vbr[45] = 0u;
    FAKE_SD.vbr[46] = 0u;
    FAKE_SD.vbr[47] = 0u;
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
}

/* R1-2: scratch I/O runs ONLY against a CONFIRMED FAT32 mount. An
 * UNKNOWN hint from the driver is not confirmation: refuse before a
 * single file op — never open scratch and hope. */
void test_mount_unknown_hint_refused_before_scratch(void)
{
    sd_up();
    FAKE_SD.fs_hint = VDOG_SD_FS_UNKNOWN;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_UNSUPPORTED, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_UNSUPPORTED_FS, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_UNKNOWN, (int)vdog_sd_last_fs_detail(&SD));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls); /* zero scratch   */
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_write_calls);
}

/* ============ review 1.4 R1-4: exclusive create, incumbent safe ========= */

void test_open_recording_exclusive_create_preserves_incumbent(void)
{
    vdog_sd_handle_t *h;
    static uint8_t payload[300];
    static uint8_t rb[300];
    uint32_t written = 0u, got = 99u;
    uint64_t sz = 0ull;
    unsigned i;
    for (i = 0u; i < sizeof(payload); ++i) { payload[i] = (uint8_t)(i + 5u); }
    sd_mount_ok();
    h = open_rec("/recordings/take-1.bin", 1, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&SD, h, payload, (uint32_t)sizeof(payload), &written));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
    /* Re-open with CREATE must NOT truncate: bounded EXISTS, handle dead */
    h = fake_sd_hcell();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_EXISTS,
        vdog_sd_open_recording(&SD, "/recordings/take-1.bin", 1, 1, h));
    TEST_ASSERT_EQUAL_UINT32(0u, h->magic); /* never a live value          */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    /* the incumbent is byte-for-byte still there */
    h = open_rec("/recordings/take-1.bin", 0, 0);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&SD, h, &sz));
    TEST_ASSERT_EQUAL_UINT64(sizeof(payload), sz);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_read(&SD, h, rb, (uint32_t)sizeof(rb), &got));
    TEST_ASSERT_EQUAL_UINT(sizeof(payload), got);
    TEST_ASSERT_EQUAL_MEMORY(payload, rb, sizeof(payload));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
}

/* A stale scratch from an interrupted session is the ONE legitimate
 * incumbent at the qualification path: remove it once, retry once,
 * qualify. Power loss must not brick the mount forever. */
/* R2-3: the sweep is EVIDENCE-based. A provable leftover of a previous
 * qualification — the full 1024-byte pattern — is removed and the mount
 * proceeds. (The round-1 test seeded ARBITRARY bytes and demanded their
 * deletion; that demand was itself the bug the Reviewer caught.)      */
static void seed_scratch(const uint8_t *bytes, uint32_t len)
{
    int slot = fsd_file_open("/vdog_sd_qual.tmp",
                             VDOG_SD_OF_READ | VDOG_SD_OF_WRITE |
                             VDOG_SD_OF_CREATE);
    TEST_ASSERT_TRUE(slot >= 0);
    TEST_ASSERT_EQUAL_INT(0, fsd_file_write(slot, 0ull, bytes, len));
}
static void fill_qualify_pattern(uint8_t *dst, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; ++i) { dst[i] = (uint8_t)((i * 31u) + 7u); }
}
void test_stale_scratch_is_preserved_and_mount_qualifies(void)
{
    /* R4-4 (the Reviewer's reproduction): a pre-existing file whose bytes
     * match the PUBLIC qualification pattern is NOT ours — content is
     * not ownership. It survives byte-for-byte at the fixed path while
     * qualification runs on a candidate file THIS attempt exclusively
     * created; the only removal is our own.                              */
    static uint8_t pat[VDOG_SD_QUALIFY_BYTES];
    static uint8_t rb[VDOG_SD_QUALIFY_BYTES];
    int slot;
    uint32_t got = 0u;
    fill_qualify_pattern(pat, sizeof(pat));
    seed_scratch(pat, sizeof(pat)); /* lookalike planted by someone else   */
    sd_up();
    FAKE_SD.file_remove_calls = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_remove_calls); /* ours only    */
    slot = fsd_file_lookup("/vdog_sd_qual.tmp");
    TEST_ASSERT_TRUE(slot >= 0); /* the lookalike lives                    */
    TEST_ASSERT_EQUAL_INT(0, fsd_file_read(slot, 0ull, rb, sizeof(rb), &got));
    TEST_ASSERT_EQUAL_UINT(sizeof(pat), got);
    TEST_ASSERT_EQUAL_INT(0, memcmp(rb, pat, sizeof(pat)));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));
    (void)fsd_file_remove("/vdog_sd_qual.tmp"); /* suite cleanup           */
}

/* R2-3 + R3-5 (the Reviewer's counterexamples): an UNRELATED file at the
 * scratch path must survive qualification with every byte. Ownership is
 * CREATION, never content-guessing: the core walks to its own candidate
 * name and unlinks only what it created this mount — the stranger is
 * never opened for deletion at all. */
void test_foreign_scratch_incumbent_is_preserved(void)
{
    static uint8_t foreign[1024];
    int slot;
    unsigned i;
    for (i = 0u; i < sizeof(foreign); ++i) { foreign[i] = (uint8_t)(0xC0u + (i % 37u)); }
    foreign[0] = 0x2Au; /* cannot match qualify_byte(0)=7                    */
    seed_scratch(foreign, sizeof(foreign));
    sd_up();
    FAKE_SD.file_remove_calls = 0u; /* count only what THIS mount does      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD)); /* our own scratch  */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    /* Exactly one removal: the scratch WE created. Never the stranger.   */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_remove_calls);
    slot = fsd_file_lookup("/vdog_sd_qual.tmp");
    TEST_ASSERT_TRUE(slot >= 0); /* the stranger lives                       */
    {
        static uint8_t readback[1024];
        uint32_t rgot = 0u;
        TEST_ASSERT_EQUAL_INT(0, fsd_file_read(slot, 0ull, readback,
                                                sizeof(readback), &rgot));
        TEST_ASSERT_EQUAL_UINT(sizeof(foreign), rgot);
        TEST_ASSERT_EQUAL_INT(0, memcmp(readback, foreign, sizeof(foreign)));
    }
    TEST_ASSERT_TRUE(fsd_file_lookup("/vdog_sd_qual.tmp.1") < 0); /* ours gone */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
}


/* An interrupted qualification may leave ANY prefix of the pattern (zero
 * bytes after the create, whole chunks after a killed write loop). All
 * are ours and all get swept. */
void test_partial_and_empty_qualification_leftovers_are_preserved(void)
{
    static uint8_t pat[512];
    static const uint8_t none[1] = { 0u };
    fill_qualify_pattern(pat, sizeof(pat));
    /* R3-5: an EMPTY incumbent proves nothing — it is preserved (any
     * unrelated empty file would "match" the old zero-byte rule), and
     * qualification proceeds on a candidate name we truly own.        */
    seed_scratch(none, 0u); /* zero-length leftover (killed after create)   */
    sd_up();
    FAKE_SD.file_remove_calls = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    TEST_ASSERT_TRUE(fsd_file_lookup("/vdog_sd_qual.tmp") >= 0); /* kept    */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_remove_calls); /* only our own  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));
    (void)fsd_file_remove("/vdog_sd_qual.tmp");
    seed_scratch(pat, sizeof(pat)); /* 512-byte chunk-prefix lookalike      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &CFG));
    fake_sd_bind_core(&SD);
    FAKE_SD.file_remove_calls = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_remove_calls); /* ours only    */
    TEST_ASSERT_TRUE(fsd_file_lookup("/vdog_sd_qual.tmp") >= 0); /* kept   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));
    (void)fsd_file_remove("/vdog_sd_qual.tmp"); /* suite cleanup           */
}

/* R3-5 (the Reviewer's reproduction): a SHORT incumbent whose bytes
 * happen to start with the qualification pattern is NOT provably ours —
 * a 4-byte prefix is 4 bytes of luck, not ownership. It survives, and
 * qualification runs on the core's own candidate file. */
void test_short_matching_scratch_incumbent_survives(void)
{
    static uint8_t pat[4];
    int slot;
    fill_qualify_pattern(pat, sizeof(pat));
    seed_scratch(pat, sizeof(pat)); /* 4 bytes, all matching the pattern   */
    sd_up();
    FAKE_SD.file_remove_calls = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_remove_calls); /* ours only     */
    slot = fsd_file_lookup("/vdog_sd_qual.tmp");
    TEST_ASSERT_TRUE(slot >= 0); /* the lookalike lives                     */
    {
        static uint8_t rb[8];
        uint32_t got = 0u;
        TEST_ASSERT_EQUAL_INT(0, fsd_file_read(slot, 0ull, rb, 8u, &got));
        TEST_ASSERT_EQUAL_UINT(4u, got);
        TEST_ASSERT_EQUAL_INT(0, memcmp(rb, pat, 4u));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));
    (void)fsd_file_remove("/vdog_sd_qual.tmp");
}

/* R2-4 (core side): the classifier's validated volume-start LBA must be
 * handed to fs_mount — partition start for MBR media, 0 for superfloppy. */
void test_mount_threads_validated_volbase(void)
{
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_TRUE(FAKE_SD.expect_volbase_valid);
    TEST_ASSERT_EQUAL_UINT64((uint64_t)FAKE_SD.part_lba,
                             FAKE_SD.last_expect_volbase);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    fake_sd_scenario_superfloppy_fat32(62491808u, "MSDOS5.0");
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_UINT64(0ull, FAKE_SD.last_expect_volbase);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
}

/* R2-5: the committed count is the DRIVER's word, not a size estimate.
 * The Reviewer's repro: a 1024-byte file overwritten at 0 where only 924
 * land. The size-based estimate would claim 1024 (size never moves on an
 * overwrite); the *bw pass-through must report exactly 924 and advance
 * the stream by 924. */
void test_short_overwrite_reports_real_committed_bytes(void)
{
    static uint8_t payload[1024];
    static uint8_t rb[1024];
    vdog_sd_handle_t *h;
    uint32_t written = 999u, got = 999u;
    uint64_t sz = 999ull;
    unsigned i;
    for (i = 0u; i < sizeof(payload); ++i) { payload[i] = (uint8_t)(i + 1u); }
    sd_mount_ok();
    h = open_rec("/recordings/overw.bin", 1, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&SD, h, payload, 1024u, &written));
    TEST_ASSERT_EQUAL_UINT(1024u, written);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, 0ull));
    FAKE_SD.write_partial_commit = 924; /* only 924 land this time         */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_OUT_OF_SPACE,
        vdog_sd_write(&SD, h, payload, 1024u, &written));
    FAKE_SD.write_partial_commit = 0;
    TEST_ASSERT_EQUAL_UINT(924u, written); /* NOT 1024: the medium's truth  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&SD, h, &sz));
    TEST_ASSERT_EQUAL_UINT64(1024ull, sz); /* overwrite: size unchanged     */
    /* the stream advanced by 924: the next read starts at 924              */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, rb, 1024u, &got));
    TEST_ASSERT_EQUAL_UINT(100u, got); /* 1024-924 tail                     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
}

/* R3-6 (the Reviewer's reproduction): a ZERO-commit OUT_OF_SPACE report
 * is a verdict, not silence. The fake medium really holds the 1024-byte
 * file; the overwrite at 0 reports "0 bytes committed". The old core
 * read 0 as "driver could not say" and size-fell-back to claiming all
 * 1024 written. The sentinel contract consumes the driver's word: 0. */
void test_zero_commit_report_never_claims_progress(void)
{
    static uint8_t payload[1024];
    vdog_sd_handle_t *h;
    uint32_t written = 999u;
    unsigned i;
    for (i = 0u; i < sizeof(payload); ++i) { payload[i] = (uint8_t)(i + 1u); }
    sd_mount_ok();
    h = open_rec("/recordings/zeroc.bin", 1, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&SD, h, payload, 1024u, &written));
    TEST_ASSERT_EQUAL_UINT(1024u, written);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, 0ull));
    FAKE_SD.write_partial_commit = 600;    /* the chunk reports media-full */
    FAKE_SD.write_committed_override = 0;  /* and claims NOTHING landed    */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_OUT_OF_SPACE,
        vdog_sd_write(&SD, h, payload, 1024u, &written));
    FAKE_SD.write_partial_commit = 0;
    FAKE_SD.write_committed_override = -1;
    TEST_ASSERT_EQUAL_UINT(0u, written); /* NOT 1024: the driver SAID zero */
    /* The stream never advanced: the next read starts at 0.               */
    {
        static uint8_t rb[4];
        uint32_t got = 999u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, rb, 4u, &got));
        TEST_ASSERT_EQUAL_UINT(4u, got);
        TEST_ASSERT_EQUAL_UINT(1u, rb[0]);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
}

/* R2-5 boundary: the pinned ff.c CLIPS a write whose end hits 4 GiB into
 * FR_OK+short-count (which would masquerade as media-full). The core must
 * refuse that before a single driver call. Last writable byte is 4 GiB-2. */
void test_write_end_at_4gib_refused_before_driver(void)
{
    static uint8_t payload[8];
    vdog_sd_handle_t *h;
    uint32_t written = 9u;
    unsigned calls_before;
    sd_mount_ok();
    h = open_rec("/recordings/edge.bin", 1, 1);
    /* end == 4 GiB: the clipped face — refused with ZERO driver calls      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h,
        VDOG_SD_FAT32_MAX_BYTES));
    calls_before = FAKE_SD.file_write_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_RANGE,
        vdog_sd_write(&SD, h, payload, 1u, &written));
    TEST_ASSERT_EQUAL_UINT(calls_before, FAKE_SD.file_write_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h,
        VDOG_SD_FAT32_MAX_BYTES - 4ull));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_RANGE,
        vdog_sd_write(&SD, h, payload, 8u, &written));
    TEST_ASSERT_EQUAL_UINT(calls_before, FAKE_SD.file_write_calls);
    /* end == 4 GiB-1 exactly: LEGAL (ff.c's non-wrap guard passes). The
     * fake file store cannot model a 4 GiB extent, so the outcome itself
     * is not asserted — only that the CORE guard let it through to the
     * driver (one call made) and that the refusals above made none.     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h,
        VDOG_SD_FAT32_MAX_BYTES - 1ull));
    calls_before = FAKE_SD.file_write_calls;
    (void)vdog_sd_write(&SD, h, payload, 1u, &written);
    TEST_ASSERT_EQUAL_UINT(calls_before + 1u, FAKE_SD.file_write_calls);
    (void)vdog_sd_close(&SD, h);
}

/* R1-3 (core side): reading at/past EOF answers zero bytes and must
 * never disturb the file — no seek-extends-the-recording surprises. */
void test_read_at_eof_is_zero_bytes_and_never_extends(void)
{
    static uint8_t payload[1000];
    static uint8_t rb[40];
    vdog_sd_handle_t *h;
    uint32_t written = 0u, got = 99u;
    uint64_t sz = 0ull;
    unsigned i;
    for (i = 0u; i < sizeof(payload); ++i) { payload[i] = (uint8_t)i; }
    sd_mount_ok();
    h = open_rec("/recordings/eof.bin", 1, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&SD, h, payload, (uint32_t)sizeof(payload), &written));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, 1000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_read(&SD, h, rb, (uint32_t)sizeof(rb), &got));
    TEST_ASSERT_EQUAL_UINT(0u, got); /* at EOF: honest zero, not an error  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, 4000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_read(&SD, h, rb, (uint32_t)sizeof(rb), &got));
    TEST_ASSERT_EQUAL_UINT(0u, got);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&SD, h, &sz));
    TEST_ASSERT_EQUAL_UINT64(1000ull, sz); /* the read never grew the file */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
}

/* R1-8: when the volume runs dry MID-CHUNK the caller gets the number
 * of bytes that actually committed — never a fabricated 0, never the
 * requested count. */
void test_write_short_reports_committed_count(void)
{
    static uint8_t payload[1000];
    vdog_sd_handle_t *h;
    uint32_t written = 999u;
    uint64_t sz = 999ull;
    unsigned i;
    for (i = 0u; i < sizeof(payload); ++i) { payload[i] = (uint8_t)(i ^ 0x5Au); }
    sd_mount_ok();
    h = open_rec("/recordings/partial.bin", 1, 1);
    FAKE_SD.write_partial_commit = 300; /* 300 land, then the chain dries  */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_OUT_OF_SPACE,
        vdog_sd_write(&SD, h, payload, (uint32_t)sizeof(payload), &written));
    FAKE_SD.write_partial_commit = 0;
    TEST_ASSERT_EQUAL_UINT(300u, written); /* exactly what hit the medium  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&SD, h, &sz));
    TEST_ASSERT_EQUAL_UINT64(300ull, sz);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
}


/* ================= review 1.4 R2-6: telemetry never rules outcomes ====== */

/* A clock death AFTER a chunk committed must keep every committed byte:
 * written_out lands, the stream offset advances, the medium stays
 * QUALIFIED — and the clock loss still surfaces as VDOG_ERR_DRIVER. */
void test_clock_fail_after_write_keeps_progress(void)
{
    static uint8_t payload[1024];
    static uint8_t rb[1040];
    vdog_sd_handle_t *h;
    uint32_t written = 999u, got = 999u;
    unsigned i;
    for (i = 0u; i < sizeof(payload); ++i) { payload[i] = (uint8_t)(i + 3u); }
    sd_mount_ok();
    h = open_rec("/recordings/clkw.bin", 1, 1);
    fake_sd_clock_mark();
    FAKE_SD.now_fail_after_rel = 1; /* t0 fine, driver runs, t1 dies      */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_DRIVER,
        vdog_sd_write(&SD, h, payload, (uint32_t)sizeof(payload), &written));
    FAKE_SD.now_fail_after_rel = -1;
    TEST_ASSERT_EQUAL_UINT(1024u, written); /* the committed truth, kept   */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    /* the stream is at 1024: a retry continues past the accepted bytes     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&SD, h, payload, 16u, &written));
    TEST_ASSERT_EQUAL_UINT(16u, written);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, 0ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, rb, 1040u, &got));
    TEST_ASSERT_EQUAL_UINT(1040u, got);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
}

/* The same clock death must NOT hide a removal or a timeout the driver
 * reported for that very op — the driver's verdict outranks telemetry. */
void test_clock_fail_hides_no_driver_verdict(void)
{
    static uint8_t payload[64];
    vdog_sd_handle_t *h;
    uint32_t written = 9u;
    sd_mount_ok();
    h = open_rec("/recordings/clkd.bin", 1, 1);
    FAKE_SD.file_write_rc = VDOG_SD_DRV_NO_CARD;
    fake_sd_clock_mark();
    FAKE_SD.now_fail_after_rel = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_CARD,
        vdog_sd_write(&SD, h, payload, (uint32_t)sizeof(payload), &written));
    FAKE_SD.now_fail_after_rel = -1;
    FAKE_SD.file_write_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    /* timeout: honest stall face, not a masked clock error                */
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    h = open_rec("/recordings/clkt.bin", 1, 1);
    FAKE_SD.file_write_rc = VDOG_SD_DRV_TIMEOUT;
    fake_sd_clock_mark();
    FAKE_SD.now_fail_after_rel = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STALL,
        vdog_sd_write(&SD, h, payload, (uint32_t)sizeof(payload), &written));
    FAKE_SD.now_fail_after_rel = -1;
    FAKE_SD.file_write_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_STALL, (int)vdog_sd_state(&SD));
}

/* flush/truncate: the EFFECT applies (op counted, size changed, offset
 * clamped) even when the second clock sample dies. */
void test_clock_fail_flush_truncate_apply_effects(void)
{
    static uint8_t payload[2000];
    static uint8_t rb[200];
    vdog_sd_handle_t *h;
    uint32_t written = 0u, got = 9u;
    uint64_t sz = 9ull;
    vdog_sd_stats_t st;
    unsigned sync_before;
    sd_mount_ok();
    h = open_rec("/recordings/clkf.bin", 1, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&SD, h, payload, (uint32_t)sizeof(payload), &written));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    sync_before = st.sync.ops;
    fake_sd_clock_mark();
    FAKE_SD.now_fail_after_rel = 1; /* sync runs, t1 dies                   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_DRIVER, vdog_sd_flush(&SD, h));
    FAKE_SD.now_fail_after_rel = -1;
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_sync_calls - sync_before);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    fake_sd_clock_mark();
    FAKE_SD.now_fail_after_rel = 1; /* truncate runs, t1 dies               */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_DRIVER, vdog_sd_truncate(&SD, h, 100ull));
    FAKE_SD.now_fail_after_rel = -1;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&SD, h, &sz));
    TEST_ASSERT_EQUAL_UINT64(100ull, sz); /* the truncate LANDED            */
    /* the stream offset clamped to the new EOF despite the clock error    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, 50ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, rb, 200u, &got));
    TEST_ASSERT_EQUAL_UINT(50u, got); /* EOF sits at 100                    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
}

/* ============ review 1.4 R3-1: healthy media with BIOS drive number ==== */

/* The round-3 version check read byte 64 (BS_DrvNum32) instead of 42
 * (BPB_FSVer32) — ordinary FAT32 media, which carries 0x80 at 64, came
 * back CORRUPT_FS. These fixtures are generated independently of the
 * shared encoder (every field literal) in both partitioned and
 * superfloppy shapes, with the drive number nonzero AND zero. */
void test_mount_accepts_independent_fat32_fixtures(void)
{
    /* The BIOS drive number at byte 64 is unconstrained: 0x80 (ordinary
     * media) and 0x00 are both healthy; the version lives at 42/43.     */
    fake_sd_fixture_indep_superfloppy_fat32(62491808u, 0x80u);
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT64(0ull, FAKE_SD.last_expect_volbase);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));

    fake_sd_fixture_indep_superfloppy_fat32(62491808u, 0x00u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &CFG));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));

    fake_sd_fixture_indep_mbr_fat32(62491808u, 2048u, 0x80u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &CFG));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT64(2048ull, FAKE_SD.last_expect_volbase);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
}

/* ============ review 1.4 R2-2: reservations survive shutdown ============ */

void test_shutdown_refused_while_led_effect_holds_pad(void)
{
    vdog_sd_led_token_t tok = 0u;
    sd_mount_ok();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    /* the pad is free: reserve it for an effect — shutdown must now refuse */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_led_begin_effect(&SD.led, VDOG_SD_LED_EFFECT_BLINK, &tok));
    TEST_ASSERT_NOT_EQUAL(0, (int)tok);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_OWNED, vdog_sd_shutdown(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_LED, (int)vdog_sd_led_owner(&SD.led));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_end_effect(&SD.led, tok));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_UNINIT, (int)vdog_sd_state(&SD));
}

/* =============== review 1.4 R2-4: classifier completeness =============== */

/* Counterexamples the round-1 battery missed, each the pinned ff.c's own
 * FR_NO_FILESYSTEM face — a volume real FatFs refuses must never mount
 * here either (the round-1 shared fixture's fixed 3,079-sector FAT was
 * one of these). */
void test_mount_rejects_bad_fat32_shapes(void)
{
    static uint8_t vbr[512];
    const uint32_t tot = (uint32_t)FAKE_SD.total_sectors - 8192u;
    /* (a) FAT too small for its cluster heap (the old fixture's flaw)    */
    fake_sd_scenario_mbr_fat32_geom(tot, 8192u, tot, 8192u);
    fake_sd_bpb(vbr, 512u, 8u, 32u, 2u, 0u, 0u, 0u, tot, 3079u, NULL);
    memcpy(FAKE_SD.vbr, vbr, 512u);
    FAKE_SD.vbr_valid = 1u;
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CORRUPT_FS, (int)vdog_sd_state(&SD));
    /* (b) root cluster beyond the cluster heap (clusters+2 boundary)      */
    fake_sd_scenario_mbr_fat32_geom(tot, 8192u, tot, 8192u);
    FAKE_SD.vbr[44] = 0xFFu; FAKE_SD.vbr[45] = 0xFFu;
    FAKE_SD.vbr[46] = 0xFFu; FAKE_SD.vbr[47] = 0xFFu; /* 0xFFFFFF >= n+2   */
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    /* (c) FAT revision not 0.0 at BPB_FSVer32 (WORD at 42, pinned
     * ff.c:121/3639). Round 3's fixture wrote byte 64 — that is
     * BS_DrvNum32, the BIOS drive number (review 1.4 R3-1).             */
    fake_sd_scenario_mbr_fat32_geom(tot, 8192u, tot, 8192u);
    FAKE_SD.vbr[42] = 1u;
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    /* (d) three FATs (ff.c admits only 1 or 2)                            */
    fake_sd_scenario_mbr_fat32_geom(tot, 8192u, tot, 8192u);
    FAKE_SD.vbr[16] = 3u;
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
}

/* R1-10: slot+generation ids from a PREVIOUS session must never be
 * accepted after a fresh init — handle identity is session-bound. */
void test_stale_handle_after_fresh_init_is_refused(void)
{
    static uint8_t payload[16];
    vdog_sd_handle_t *h;
    uint32_t written = 0u;
    sd_mount_ok();
    h = open_rec("/recordings/session.bin", 1, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&SD, h, payload, (uint32_t)sizeof(payload), &written));
    /* a fresh init is a NEW session: every old handle is a foreign object */
    cfg_fill(&CFG, 1024u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &CFG));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE,
        vdog_sd_write(&SD, h, payload, (uint32_t)sizeof(payload), &written));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_flush(&SD, h));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_close(&SD, h));
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_open_count(&SD)); /* no slot steal */
}

/* A card that reports a physically absurd sector count (near UINT64_MAX,
 * the classic Card-CID corruption) must still classify: the geometry
 * check adds part_lba+part_sectors to a uint64 total without wrapping,
 * and the read clamp keeps every offset bounded. */
void test_huge_capacity_classifies_without_wrap(void)
{
    sd_up();
    FAKE_SD.total_sectors = 0xFFFFFFFFFFFFFull; /* bogus but nonzero CID */
    /* part_lba/part_sectors are sane, so the geometry stays inside the
     * (huge) medium: classification must pass and mount must qualify  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));

    /* and the bounded geometry check still fires: a card reporting FEWER
     * sectors than the MBR's partition offset (uint32 part_lba = 8192)
     * is CORRUPT — proven exactly at the boundary and just past it, so
     * the comparison cannot have been truncated to 32 bits or skipped  */
    sd_up();
    FAKE_SD.total_sectors = 8191ull; /* < part_lba 8192                */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CORRUPT_FS, (int)vdog_sd_state(&SD));
    sd_up();
    FAKE_SD.total_sectors = 8192ull; /* == part_lba: still past medium */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CORRUPT_FS, (int)vdog_sd_state(&SD));
}

void test_out_of_space_is_bounded(void)
{
    vdog_sd_handle_t *h;
    uint8_t buf[64] = {0};
    uint32_t written = 0u;
    vdog_sd_stats_t st;
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    h = open_rec("/recordings/full.bin", 1, 1);
    FAKE_SD.file_write_rc = VDOG_SD_DRV_OUT_OF_SPACE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_OUT_OF_SPACE,
                          vdog_sd_write(&SD, h, buf, 64u, &written));
    TEST_ASSERT_EQUAL_UINT(0u, written);              /* nothing claimed    */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&SD)); /* NOT a fault */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_EQUAL_UINT(1u, st.out_of_space);
    /* the session survives: material can be deleted and the same handle
     * keeps streaming (Stage 1.5 owns that policy) */
    FAKE_SD.file_write_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&SD, h, buf, 64u, &written));
    TEST_ASSERT_EQUAL_UINT(64u, written);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
}

/* R4-5 (the Reviewer's reproduction): a SILENT portable driver reporting
 * media-full must never be answered with a size guess. A 128-byte file
 * already exists; 32-byte chunks; the driver claims full while landing
 * nothing AND leaving the committed sentinel untouched. The round-4 core
 * fell back to the file size and reported 128 bytes written for an
 * overwrite that began at 0. The sentinel contract stops progress at the
 * last verified byte, credits nothing, and does not advance the offset. */
/* Review 1.4 R5-3: through round 5 VDOG_ERR_DRIVER and
 * VDOG_ERR_SD_NOT_FOUND were BOTH -77, so test_open_missing_recording
 * could not tell a bounded file-not-found from a contract/OOM/clock
 * fault. Every public code is now pairwise distinct (DRIVER moved to
 * -82); this test locks that invariant for good.                         */
void test_error_codes_pairwise_unique(void)
{
    const int v[] = { VDOG_ERR_SD_STATE, VDOG_ERR_SD_NOT_QUALIFIED,
        VDOG_ERR_SD_HANDLE, VDOG_ERR_SD_PINMAP, VDOG_ERR_SD_RANGE,
        VDOG_ERR_SD_CAPACITY, VDOG_ERR_SD_NO_CARD, VDOG_ERR_SD_UNSUPPORTED,
        VDOG_ERR_SD_CORRUPT, VDOG_ERR_SD_READ_ONLY, VDOG_ERR_SD_IO,
        VDOG_ERR_SD_STALL, VDOG_ERR_SD_OUT_OF_SPACE, VDOG_ERR_SD_NOT_FOUND,
        VDOG_ERR_DRIVER, VDOG_ERR_SD_EXISTS, VDOG_ERR_SD_DENIED,
        VDOG_ERR_SD_LOCK, VDOG_ERR_SD_WRITE_UNKNOWN };
    const unsigned n = (unsigned)(sizeof(v) / sizeof(v[0]));
    unsigned i;
    unsigned j;
    TEST_ASSERT_EQUAL_UINT(19u, n);
    for (i = 0u; i < n; ++i) {
        for (j = i + 1u; j < n; ++j) {
            TEST_ASSERT_NOT_EQUAL_MESSAGE(v[i], v[j],
                "public vdog_sd error codes must be pairwise distinct");
        }
    }
    /* The round-5 collision, pinned explicitly: */
    TEST_ASSERT_EQUAL_INT(-77, VDOG_ERR_SD_NOT_FOUND);
    TEST_ASSERT_EQUAL_INT(-82, VDOG_ERR_DRIVER);
    TEST_ASSERT_NOT_EQUAL(VDOG_ERR_SD_NOT_FOUND, VDOG_ERR_DRIVER);
}

/* Review 1.4 R5-4: a FILE-level DRV_DENIED anywhere in qualification
 * (write, sync, truncate) must NEVER mint the READ_ONLY state — that
 * verdict belongs to the driver alone (R2-8 rule; the write/sync halves
 * carried `|| DRV_DENIED -> READ_ONLY` through round 5, and truncate's
 * fail_session(rc) even left the core in READY with a half-alive
 * scratch). Each face ends the session as a bounded IO fault, and the
 * next honest mount still qualifies.                                     */
static void qual_step_denied(int *rc_slot, const char *what)
{
    sd_up(); /* healthy media + init; qualification runs inside mount      */
    *rc_slot = VDOG_SD_DRV_DENIED;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_IO, vdog_sd_mount(&SD), what);
    *rc_slot = 0;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_SD_READ_ONLY,
                                  (int)vdog_sd_state(&SD), what);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SD_IO_FAULT,
                                  (int)vdog_sd_state(&SD), what);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    /* Bounded: the very next mount on the honest medium qualifies.        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));
}

void test_qualification_write_denied_is_io_fault(void)
{
    qual_step_denied(&FAKE_SD.file_write_rc, "qualification write DENIED");
}

void test_qualification_sync_denied_is_io_fault(void)
{
    qual_step_denied(&FAKE_SD.file_sync_rc, "qualification sync DENIED");
}

void test_qualification_truncate_denied_is_io_fault(void)
{
    qual_step_denied(&FAKE_SD.file_truncate_rc, "qual truncate DENIED");
}

/* Review 1.4 R5-5: three BPB shapes round 5 accepted or mislabeled.
 * (1) A FAT16-SHAPED BPB (root entries + fatsz16, fatsz32 zero) whose
 *     cluster count reaches the FAT32 threshold: the round-5 classifier
 *     dropped the shape fact, ran the FAT32 extended-record checks on a
 *     layout that lacks them and ACCEPTED it as FAT32 — fs_mount then
 *     ran on a corrupt BPB. (2) fatsz zero: counted as FAT12/FAT16
 *     (UNSUPPORTED) instead of CORRUPT. (3) Cluster heap beyond the
 *     pinned ff.c:3628 MAX_FAT32 (0x0FFFFFF5): unbounded acceptance.
 * All three must refuse with CORRUPT and ZERO mount attempts.           */
void test_classify_non_fat32_shapes_are_corrupt(void)
{
    /* Face 1: FAT16 shape wearing FAT32 cluster counts. */
    fake_sd_scenario_superfloppy_fat32(200000u, "MSDOS5.0");
    FAKE_SD.lba0[13] = 1u;                    /* BPB_SecPerClus 1          */
    FAKE_SD.lba0[17] = 0x00u; FAKE_SD.lba0[18] = 0x02u; /* RootEnt 512    */
    FAKE_SD.lba0[22] = 0xFFu; FAKE_SD.lba0[23] = 0xFFu; /* FATSz16 65535  */
    FAKE_SD.lba0[36] = 0u; FAKE_SD.lba0[37] = 0u;
    FAKE_SD.lba0[38] = 0u; FAKE_SD.lba0[39] = 0u;       /* FATSz32 0      */
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CORRUPT_FS, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));

    /* Face 2: a FAT table that occupies no sectors at all. */
    fake_sd_scenario_superfloppy_fat32(200000u, "MSDOS5.0");
    FAKE_SD.lba0[36] = 0u; FAKE_SD.lba0[37] = 0u;
    FAKE_SD.lba0[38] = 0u; FAKE_SD.lba0[39] = 0u;       /* FATSz32 0      */
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CORRUPT_FS, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));

    /* Face 4 (R6 polish): the FAT table swallows every sector — zero
     * cluster heap. A tiny BPB whose own fatsz32 covers tot_sec leaves
     * (tot_sec - used) == 0: round 6 called that FAT12/UNSUPPORTED.     */
    fake_sd_scenario_superfloppy_fat32(200000u, "MSDOS5.0");
    FAKE_SD.lba0[13] = 1u;                    /* BPB_SecPerClus 1          */
    FAKE_SD.lba0[32] = 0x11u; FAKE_SD.lba0[33] = 0x01u;
    FAKE_SD.lba0[34] = 0x00u; FAKE_SD.lba0[35] = 0x00u; /* TotSec32 273   */
    FAKE_SD.lba0[36] = 0x80u; FAKE_SD.lba0[37] = 0x00u;
    FAKE_SD.lba0[38] = 0x00u; FAKE_SD.lba0[39] = 0x00u; /* FATSz32 128    */
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CORRUPT_FS, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));

    /* Face 3: cluster heap beyond MAX_FAT32 (0x0FFFFFF5). */
    fake_sd_scenario_superfloppy_fat32(0x10200000u, "MSDOS5.0");
    FAKE_SD.total_sectors = 0x10400000ull; /* the media LIE holds it       */
    FAKE_SD.lba0[13] = 1u;                    /* BPB_SecPerClus 1          */
    FAKE_SD.lba0[36] = 0x00u; FAKE_SD.lba0[37] = 0x00u;
    FAKE_SD.lba0[38] = 0x08u; FAKE_SD.lba0[39] = 0x00u; /* FATSz32 512Ki  */
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CORRUPT_FS, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));
}

/* R5 cleanup (vdog_sd_read): the dead-clock check must come BEFORE the
 * EOF break. A clock that dies on the t1 sample of the chunk that ends
 * the stream must still return VDOG_ERR_DRIVER with the landed bytes —
 * never a silent VDOG_OK that hides the fault behind a lucky EOF.       */
void test_read_dead_clock_on_eof_chunk_returns_driver(void)
{
    vdog_sd_handle_t *h;
    static uint8_t wb[40];
    static uint8_t rb[128];
    uint32_t written = 0u;
    uint32_t got = 999u;
    unsigned i;
    for (i = 0u; i < sizeof(wb); ++i) { wb[i] = (uint8_t)(i * 3u + 1u); }
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    h = open_rec("/recordings/deadclock.bin", 1, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&SD, h, wb, 40u, &written));
    TEST_ASSERT_EQUAL_UINT(40u, written);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, 0ull));
    FAKE_SD.now_fail_at = 2; /* t0 lands, the t1 of THIS single chunk dies */
    got = 999u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_DRIVER,
                          vdog_sd_read(&SD, h, rb, 128u, &got));
    FAKE_SD.now_fail_at = 0;
    TEST_ASSERT_EQUAL_UINT(40u, got); /* the bytes really landed            */
    TEST_ASSERT_EQUAL_UINT(wb[0], rb[0]);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    /* The stream is intact: the retry answers EOF cleanly.                */
    got = 999u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, rb, 128u, &got));
    TEST_ASSERT_EQUAL_UINT(0u, got);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
}

void test_silent_out_of_space_credits_no_unverified_bytes(void)
{
    static uint8_t payload[128];
    static uint8_t rb[4];
    vdog_sd_handle_t *h;
    uint32_t written = 999u, got = 999u;
    unsigned i;
    for (i = 0u; i < sizeof(payload); ++i) { payload[i] = (uint8_t)(0x81u + i); }
    sd_up_chunk(32u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    h = open_rec("/recordings/silent.bin", 1, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&SD, h, payload, 128u, &written));
    TEST_ASSERT_EQUAL_UINT(128u, written); /* honest baseline               */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&SD, h, 0ull));
    FAKE_SD.write_silent_oos = 1; /* full, and NOT ONE WORD about bytes    */
    written = 999u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_WRITE_UNKNOWN,
        vdog_sd_write(&SD, h, payload, 128u, &written));
    FAKE_SD.write_silent_oos = 0;
    TEST_ASSERT_EQUAL_UINT(0u, written); /* NOTHING credited, not 128      */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&SD));
    /* The stream did not advance over the unverified chunk: the next read
     * still starts at 0 and sees the pre-existing bytes.                  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&SD, h, rb, 4u, &got));
    TEST_ASSERT_EQUAL_UINT(4u, got);
    TEST_ASSERT_EQUAL_UINT(payload[0], rb[0]);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
}

/* R4-3 (fallback face): a driver WITHOUT the session_quiesce hook gets
 * the core's plain release — and it must come only after the session's
 * hardware work is done (close drained, unmount + card de-init called),
 * never while the medium could still see traffic. */
void test_no_hook_driver_releases_pad_after_last_hw_op(void)
{
    vdog_sd_handle_t *h;
    uint8_t buf[2048];
    uint32_t written = 0u;
    unsigned closes0;
    cfg_fill(&CFG, 1024u);
    CFG.drv = fake_sd_driver_no_quiesce(); /* no hook: plain release path   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &CFG));
    fake_sd_bind_core(&SD); /* hook is NULL; bind is harmless here          */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_SD, (int)vdog_sd_led_owner(&SD.led));
    h = open_rec("/recordings/nohook.bin", 1, 1);
    memset(buf, 0x5Au, sizeof(buf));
    closes0 = FAKE_SD.file_close_calls;
    FAKE_SD.file_write_rc = VDOG_SD_DRV_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO,
        vdog_sd_write(&SD, h, buf, (uint32_t)sizeof(buf), &written));
    /* The plain release ran (no hook exists to own it), and it ran AFTER
     * the handle close + unmount + card de-init: all three are observable
     * as completed work with the pad finally down.                        */
    TEST_ASSERT_TRUE(FAKE_SD.file_close_calls > closes0);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_unmount_calls);
    TEST_ASSERT_TRUE(FAKE_SD.card_deinit_calls >= 1u);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, (int)vdog_sd_led_owner(&SD.led));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, (int)vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));
}

void test_fatal_io_mid_write_kills_the_session(void)
{
    vdog_sd_handle_t *h;
    uint8_t buf[2048];
    uint32_t written = 0u;
    sd_up_chunk(1024u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    h = open_rec("/recordings/dying.bin", 1, 1);
    memset(buf, 0x5Au, sizeof(buf));
    FAKE_SD.file_write_rc = VDOG_SD_DRV_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO,
                          vdog_sd_write(&SD, h, buf, (uint32_t)sizeof(buf), &written));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_open_count(&SD));  /* drained       */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_unmount_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.card_deinit_calls);
    /* nothing may keep writing on a dead session */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE,
                          vdog_sd_write(&SD, h, buf, 8u, &written));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
        vdog_sd_open_recording(&SD, "/recordings/next.bin", 1, 1, (h = fake_sd_hcell())));
}

/* R3-4 (core half): a fatal write must hand the session to the driver
 * FIRST (pad-locked quiesce window) and only then close handles — so
 * the reservation can never drop between driver-internal lock drops.
 * Begin is refusal-through-write while SD holds the pad (R1-5), so the
 * reservation never overlaps a mounted session at all: the fatal path
 * can only ever release the mount's OWN token, and never disturbs an
 * LED side that is locked out. */
void test_fatal_write_quiesces_before_close_and_keeps_reservation(void)
{
    vdog_sd_handle_t *h;
    uint8_t buf[2048];
    uint32_t written = 0u;
    vdog_sd_led_token_t tok = 0u;
    int closes0;
    sd_up_chunk(1024u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD)); /* SD holds the pad */
    h = open_rec("/recordings/fatalpad.bin", 1, 1);
    memset(buf, 0x5Au, sizeof(buf));
    closes0 = FAKE_SD.file_close_calls;
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)FAKE_SD.quiesce_calls, "q pre");
    FAKE_SD.file_write_rc = VDOG_SD_DRV_IO; /* fatal mid-recording          */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO,
        vdog_sd_write(&SD, h, buf, (uint32_t)sizeof(buf), &written));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)FAKE_SD.quiesce_calls, "q post");
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, (int)vdog_sd_state(&SD));
    /* Ordering (R3-4): quiesce ran exactly once, BEFORE any handle close
     * of THIS op, while the recording handle was still checked out.     */
    {
        char m[160];
        snprintf(m, sizeof(m),
                 "q=%d dclose=%d open=%d qopen=%d qclose=%d",
                 FAKE_SD.quiesce_calls, FAKE_SD.file_close_calls - closes0,
                 (int)vdog_sd_open_count(&SD), FAKE_SD.quiesce_open_handles,
                 FAKE_SD.closes_before_quiesce - closes0);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)FAKE_SD.quiesce_calls, m);
    }
    /* R4-3 ordering: the recording handle was closed BEFORE the hook
     * (the hook runs last, after the final hardware op), and every core
     * slot was checked back in by then.                                  */
    TEST_ASSERT_EQUAL_INT(closes0 + 1, FAKE_SD.closes_before_quiesce);
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)FAKE_SD.quiesce_open_handles);
    /* The fatal teardown released the session's OWN pad token, and an
     * LED side that was locked out now gets the pad cleanly.            */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, (int)vdog_sd_led_owner(&SD.led));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_led_begin_effect(&SD.led, VDOG_SD_LED_EFFECT_BLINK, &tok));
    TEST_ASSERT_NOT_EQUAL(0u, (unsigned)tok);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_end_effect(&SD.led, tok));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
}


void test_card_removed_mid_write(void)
{
    vdog_sd_handle_t *h;
    uint8_t buf[16] = {0};
    uint32_t written = 0u;
    sd_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    /* the second file op from here (the first recording write) "pulls
     * the card" out of the socket */
    fake_sd_remove_mid_file_ops(2);
    h = open_rec("/recordings/pulled.bin", 1, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_CARD,
                          vdog_sd_write(&SD, h, buf, sizeof(buf), &written));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_open_count(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
}

/* ==================== latency telemetry (clock only) ==================== */

void test_stats_measured_from_clock_only(void)
{
    vdog_sd_handle_t *h;
    uint8_t buf[100] = {0};
    uint32_t written = 0u;
    vdog_sd_stats_t st;
    sd_up();                                   /* FAKE_STEP_US = 1000       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    /* probe + MBR read + VBR read + fs_mount + the scratch open are the
     * mount-class ops (the classification reads are timed with the rest) */
    TEST_ASSERT_EQUAL_UINT(5u, st.mount.ops);
    TEST_ASSERT_EQUAL_UINT64(1000ull, st.mount.min_us);
    TEST_ASSERT_EQUAL_UINT64(1000ull, st.mount.max_us);
    TEST_ASSERT_EQUAL_UINT64(5000ull, st.mount.total_us);
    TEST_ASSERT_EQUAL_UINT(1u, st.write.ops);
    TEST_ASSERT_EQUAL_UINT(1u, st.read.ops);
    TEST_ASSERT_EQUAL_UINT64(1000ull, st.write.last_us);
    TEST_ASSERT_EQUAL_UINT(0u, st.mount.stalls);
    h = open_rec("/recordings/timed.bin", 1, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&SD, h, buf, 100u, &written));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_flush(&SD, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_EQUAL_UINT(2u, st.write.ops);
    TEST_ASSERT_EQUAL_UINT64(2000ull, st.write.total_us);
    TEST_ASSERT_EQUAL_UINT64(1000ull, st.write.min_us);
    TEST_ASSERT_EQUAL_UINT64(1000ull, st.write.max_us);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&SD, h));
}

void test_stall_counter_from_the_clock(void)
{
    vdog_sd_stats_t st;
    sd_up();
    FAKE_STEP_US = 600000ull;                  /* every op now exceeds the
                                                  configured tolerance      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_EQUAL_UINT(5u, st.mount.stalls); /* probe + 2 reads + mount
                                                  * + scratch open         */
    TEST_ASSERT_EQUAL_UINT(1u, st.write.stalls);
    TEST_ASSERT_EQUAL_UINT(1u, st.read.stalls);
    TEST_ASSERT_EQUAL_UINT64(600000ull, st.write.max_us);
    FAKE_STEP_US = 1000ull;
}

void test_clock_regression_is_reported_as_zero(void)
{
    /* A clock that goes backwards is a driver lie: the elapsed time is
     * clamped to zero and reported honestly, never fabricated. */
    vdog_sd_stats_t st;
    sd_up();
    FAKE_NOW = 1000000ull;
    FAKE_STEP_US = 0ull;                       /* frozen clock             */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_EQUAL_UINT64(0ull, st.mount.min_us);
    TEST_ASSERT_EQUAL_UINT64(0ull, st.mount.max_us);
    TEST_ASSERT_EQUAL_UINT64(0ull, st.mount.total_us);
    TEST_ASSERT_EQUAL_UINT(0u, st.mount.stalls);
}

void test_cpp_smoke_linkage(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_sd_cpp_smoke());
}

/* ============================== runner ================================== */

#define ALL_SD_TESTS()                                                          \
    RUN_TEST(test_rec_idf_m1_hook_binding); \
    RUN_TEST(test_rec_idf_m2_pinned_priorities); \
    RUN_TEST(test_rec_idf_m3_cmd_queue_bounded); \
    RUN_TEST(test_rec_idf_m4_heartbeat_feed); \
    RUN_TEST(test_rec_idf_m6_query_storage_polarity); \
    RUN_TEST(test_rec_idf_m7_sd_mount_unmount_first); \
    RUN_TEST(test_rec_idf_m8_pruner_set_active_run); \
    RUN_TEST(test_rec_idf_m9_pool_saturation_no_deadlock); \
    RUN_TEST(test_rec_idf_m10_prefix_and_init_once); \
    RUN_TEST(test_rec_idf_m11_query_recording_salvage); \
    RUN_TEST(test_rec_idf_m12_device_id_profile_quality); \
    RUN_TEST(test_rec_idf_r1_jpeg_resolution); \
    RUN_TEST(test_rec_idf_r2_producer_saturation); \
    RUN_TEST(test_rec_idf_r3_producer_step_ok); \
    RUN_TEST(test_rec_idf_r4_writer_start_gated); \
    RUN_TEST(test_rec_idf_r5_nvs_failure_snapshot); \
    RUN_TEST(test_rec_idf_r6_salvage_preserve); \
    RUN_TEST(test_rec_idf_r7_publish_drain_empty_state); \
    RUN_TEST(test_rec_idf_r8_writer_pruner_pending); \
    RUN_TEST(test_rec_idf_q1_writer_lost_recording_stops_not_shutdown); \
    RUN_TEST(test_rec_idf_q2_writer_camera_start_failure_faults); \
    RUN_TEST(test_rec_idf_q3_producer_blocks_on_notify); \
    RUN_TEST(test_rec_idf_q4_start_producer_failure_rolls_back); \
    RUN_TEST(test_rec_idf_q5_on_fault_no_card_sequence); \
    RUN_TEST(test_rec_idf_q6_on_fault_pruner_no_evictable_only); \
    RUN_TEST(test_rec_idf_z1_camera_recoverable_stop_restarts); \
    RUN_TEST(test_rec_idf_z2_telemetry_fail_closed); \
    RUN_TEST(test_rec_idf_z3_startup_snapshot_boot_init_fields); \
    RUN_TEST(test_rec_idf_z4_writer_publishes_sup_state); \
    RUN_TEST(test_rec_idf_w1_shutdown_close_enqueues_pending); \
    RUN_TEST(test_rec_idf_w2_storage_full_recovery_reinits_camera); \
    RUN_TEST(test_rec_idf_w3_capture_stop_pending_retry); \
    RUN_TEST(test_rec_idf_w4_producer_only_allowed_flag); \
    RUN_TEST(test_rec_idf_w5_snapshot_published_only); \
    RUN_TEST(test_rec_idf_w6_boot_err_retained); \
    RUN_TEST(test_rec_idf_w7_fault_cumulative_monotonic); \
    RUN_TEST(test_rec_idf_w8_task_entry_points_wdt); \
    RUN_TEST(test_rec_idf_w9_shutdown_via_command_queue); \
    RUN_TEST(test_rec_idf_v1_stop_commits_pending_release); \
    RUN_TEST(test_rec_idf_v2_rebase_preserves_pending); \
    RUN_TEST(test_rec_idf_v3_shutdown_pending_drain_retry); \
    RUN_TEST(test_rec_idf_x1_stop_folds_retained_pending_release); \
    RUN_TEST(test_rec_idf_x3_carry_consumed_on_close_and_unresolved); \
    RUN_TEST(test_rec_idf_x4_pump_drains_two_within_single_charge); \
    RUN_TEST(test_rec_idf_y1_sd_last_us_from_core_class); \
    RUN_TEST(test_rec_idf_y2_seek_failing_write_stamps_class); \
    RUN_TEST(test_rec_idf_r8_mount_classification_stamps_mount); \
    RUN_TEST(test_rec_idf_r9_writer_drop_stop_folds); \
    RUN_TEST(test_rec_idf_r11_camera_owned_refusal_no_rebase); \
    RUN_TEST(test_rec_idf_r11_duplicate_card_inserted_preserves_recording); \
    RUN_TEST(test_rec_idf_r1_writer_one_salvage_pass_per_iteration); \
    RUN_TEST(test_rec_idf_r1_writer_salvage_exhaustion_latches); \
    RUN_TEST(test_rec_idf_r2_writer_shutdown_parked_boot); \
    RUN_TEST(test_rec_idf_r2_writer_card_removed_parked_boot_pre_deadline); \
    RUN_TEST(test_rec_idf_r2_writer_multi_pass_feed_gaps); \
    RUN_TEST(test_rec_idf_r3_writer_slow_pruner_one_grant_per_iteration); \
    RUN_TEST(test_rec_idf_r3_writer_removal_reinsertion_one_grant); \
    RUN_TEST(test_rec_idf_r3_writer_due_shutdown_zero_grants); \
    RUN_TEST(test_rec_idf_r3_writer_due_card_removed_zero_grants); \
    RUN_TEST(test_rec_idf_r4_writer_double_insert_deferred_after_sd_io); \
    RUN_TEST(test_rec_idf_r4_writer_insert_budget_blocks_boot_same_iteration); \
    RUN_TEST(test_rec_idf_r4_writer_deferred_insert_cancelled_by_removal); \
    RUN_TEST(test_rec_idf_r4_writer_deferred_insert_cancelled_by_shutdown); \
    RUN_TEST(test_sup_idf_n1_timer_negative_maps_minus_170);           \
    RUN_TEST(test_sup_idf_n1_timer_positive_passes_through);           \
    RUN_TEST(test_sup_idf_n2_entropy_bracket_order);                   \
    RUN_TEST(test_sup_idf_n2_all_zero_entropy_refuses_minus_176);      \
    RUN_TEST(test_sup_idf_n3_led_routes_through_sd_idf_pair);          \
    RUN_TEST(test_sup_idf_n3_unbound_led_refuses);                     \
    RUN_TEST(test_sup_idf_n4_button_unbound_returns_zero);             \
    RUN_TEST(test_sup_idf_n5_power_face_absent);                     \
    RUN_TEST(test_sup_idf_r1_unbound_button_no_long_event);          \
    RUN_TEST(test_pin_map_reviewed_passes);                                     \
    RUN_TEST(test_pin_map_null_refused);                                        \
    RUN_TEST(test_pin_map_negative_battery);                                    \
    RUN_TEST(test_pin_map_gate_before_any_driver_call);                         \
    RUN_TEST(test_init_rejects_null_args);                                      \
    RUN_TEST(test_init_requires_every_driver_fn);                               \
    RUN_TEST(test_init_requires_clock);                                         \
    RUN_TEST(test_init_chunk_bounds);                                           \
    RUN_TEST(test_usable_pool_exact_floor);                                     \
    RUN_TEST(test_usable_pool_realistic_32gb);                                  \
    RUN_TEST(test_usable_pool_no_overflow);                                     \
    RUN_TEST(test_mount_fat32_mbr_ok);                                          \
    RUN_TEST(test_mount_fat32_superfloppy_ok);                                  \
    RUN_TEST(test_mount_no_card);                                               \
    RUN_TEST(test_mount_probe_io_error);                                        \
    RUN_TEST(test_mount_probe_no_mem_is_retryable);                             \
    RUN_TEST(test_mount_unformatted);                                           \
    RUN_TEST(test_mount_exfat_superfloppy);                                     \
    RUN_TEST(test_mount_exfat_partition);                                       \
    RUN_TEST(test_mount_gpt_protective_mbr);                                    \
    RUN_TEST(test_mount_fat16_partition);                                       \
    RUN_TEST(test_mount_fat12_partition);                                       \
    RUN_TEST(test_mount_unknown_partition_type);                                \
    RUN_TEST(test_mount_self_referential_mbr);                                  \
    RUN_TEST(test_mount_fat16_superfloppy);                                     \
    RUN_TEST(test_mount_fat12_superfloppy);                                     \
    RUN_TEST(test_mount_garbage_bpb);                                           \
    RUN_TEST(test_mount_oem_bytes_never_decide);                                \
    RUN_TEST(test_mount_raw_read_fails);                                        \
    RUN_TEST(test_mount_type_cross_check_fat16);                                \
    RUN_TEST(test_mount_type_cross_check_unknown);                              \
    RUN_TEST(test_mount_capacity_zero_total);                                   \
    RUN_TEST(test_mount_capacity_free_exceeds_total);                           \
    RUN_TEST(test_mount_capacity_32gb_geometry);                                \
    RUN_TEST(test_cap_refresh_tracks_the_card);                           \
    RUN_TEST(test_cap_refresh_refuses_a_lie_and_updates_nothing);          \
    RUN_TEST(test_cap_refresh_refused_before_qualification);               \
    RUN_TEST(test_cap_refresh_absent_entry_invents_nothing);               \
    RUN_TEST(test_cap_refresh_bounded_refusal_preserves_the_card);         \
    RUN_TEST(test_cap_refresh_driver_refusal_fails_the_session);           \
    RUN_TEST(test_mount_readonly_card);                                         \
    RUN_TEST(test_mount_qualification_readback_mismatch);                       \
    RUN_TEST(test_mount_qualification_sync_fails);                              \
    RUN_TEST(test_mount_qualification_truncate_fails);                          \
    RUN_TEST(test_mount_qualification_stall);                                   \
    RUN_TEST(test_mount_scratch_must_be_removed);                               \
    RUN_TEST(test_mount_qualification_is_chunked);                              \
    RUN_TEST(test_open_rejects_null);                                           \
    RUN_TEST(test_open_path_hygiene);                                           \
    RUN_TEST(test_open_rejects_overlong_path);                                  \
    RUN_TEST(test_open_rejects_scratch_path);                                   \
    RUN_TEST(test_open_outside_record_prefix);                                  \
    RUN_TEST(test_open_refused_before_qualification);                           \
    RUN_TEST(test_open_refused_after_unmount);                                  \
    RUN_TEST(test_open_handle_table_full);                                      \
    RUN_TEST(test_handle_rejects);                                              \
    RUN_TEST(test_handle_stale_after_unmount);                                  \
    RUN_TEST(test_readonly_handle_cannot_write);                                \
    RUN_TEST(test_write_read_roundtrip_chunked);                                \
    RUN_TEST(test_read_short_at_eof);                                           \
    RUN_TEST(test_range_guards_never_wrap);                                     \
    RUN_TEST(test_truncate_shrink_and_extend_zero);                             \
    RUN_TEST(test_flush_and_size_are_measured_ops);                             \
    RUN_TEST(test_stall_threshold_zero_disables_counting);                      \
    RUN_TEST(test_stall_boundary_is_strictly_greater);                          \
    RUN_TEST(test_chunk_boundaries_min_max);                                    \
    RUN_TEST(test_huge_capacity_classifies_without_wrap);                       \
    RUN_TEST(test_out_of_space_is_bounded);                                     \
    RUN_TEST(test_silent_out_of_space_credits_no_unverified_bytes);                           \
    RUN_TEST(test_error_codes_pairwise_unique);                                               \
    RUN_TEST(test_qualification_write_denied_is_io_fault);                                    \
    RUN_TEST(test_qualification_sync_denied_is_io_fault);                                     \
    RUN_TEST(test_qualification_truncate_denied_is_io_fault);                                 \
    RUN_TEST(test_classify_non_fat32_shapes_are_corrupt);                                     \
    RUN_TEST(test_read_dead_clock_on_eof_chunk_returns_driver);                               \
    RUN_TEST(test_no_hook_driver_releases_pad_after_last_hw_op);                              \
    RUN_TEST(test_fatal_io_mid_write_kills_the_session);                        \
    RUN_TEST(test_fatal_write_quiesces_before_close_and_keeps_reservation);                   \
    RUN_TEST(test_card_removed_mid_write);                                      \
    RUN_TEST(test_stats_measured_from_clock_only);                              \
    RUN_TEST(test_stall_counter_from_the_clock);                                \
    RUN_TEST(test_clock_regression_is_reported_as_zero);                        \
    RUN_TEST(test_cpp_smoke_linkage);                                           \
    RUN_TEST(test_lifecycle_init_ready);                                        \
    RUN_TEST(test_lifecycle_mount_twice_refused);                               \
    RUN_TEST(test_lifecycle_unmount_idempotent);                                \
    RUN_TEST(test_lifecycle_error_state_needs_unmount);                         \
    RUN_TEST(test_lifecycle_shutdown_from_every_state);                         \
    RUN_TEST(test_lifecycle_remount_requalifies);                               \
    RUN_TEST(test_lifecycle_card_removal_cycle);                                \
    RUN_TEST(test_lifecycle_reject_paths_release_pad);                          \
    RUN_TEST(test_lifecycle_handles_drained_on_fault);                          \
    RUN_TEST(test_lifecycle_led_gate);                                          \
    RUN_TEST(test_lifecycle_clock_fault_rolls_back);                              \
    RUN_TEST(test_handle_stale_after_slot_reuse);                                 \
    RUN_TEST(test_open_missing_recording_is_bounded);                             \
    RUN_TEST(test_mount_qualification_write_fails_dead_media);                    \
    RUN_TEST(test_mount_qualification_write_fails_readable_is_io_fault);         \
    RUN_TEST(test_mount_reference_32gb_geometry_mounts);                    \
    RUN_TEST(test_mount_partition_overflow_refused_before_vbr);             \
    RUN_TEST(test_mount_zero_length_partition_is_corrupt);                  \
    RUN_TEST(test_mount_volume_beyond_partition_extent_is_corrupt);         \
    RUN_TEST(test_mount_hiddsec_mismatch_is_corrupt);                       \
    RUN_TEST(test_mount_rootclus_not_two_is_corrupt);                       \
    RUN_TEST(test_mount_unknown_hint_refused_before_scratch);               \
    RUN_TEST(test_open_recording_exclusive_create_preserves_incumbent);     \
    RUN_TEST(test_stale_scratch_is_preserved_and_mount_qualifies);                            \
    RUN_TEST(test_foreign_scratch_incumbent_is_preserved);                                    \
    RUN_TEST(test_short_matching_scratch_incumbent_survives);                                 \
    RUN_TEST(test_partial_and_empty_qualification_leftovers_are_preserved);                   \
    RUN_TEST(test_mount_threads_validated_volbase);                                           \
    RUN_TEST(test_short_overwrite_reports_real_committed_bytes);                              \
    RUN_TEST(test_zero_commit_report_never_claims_progress);                                  \
    RUN_TEST(test_write_end_at_4gib_refused_before_driver);                                   \
    RUN_TEST(test_clock_fail_after_write_keeps_progress);                                     \
    RUN_TEST(test_clock_fail_hides_no_driver_verdict);                                        \
    RUN_TEST(test_clock_fail_flush_truncate_apply_effects);                                   \
    RUN_TEST(test_shutdown_refused_while_led_effect_holds_pad);                               \
    RUN_TEST(test_mount_rejects_bad_fat32_shapes);                                            \
    RUN_TEST(test_mount_accepts_independent_fat32_fixtures);                                  \
    RUN_TEST(test_read_at_eof_is_zero_bytes_and_never_extends);             \
    RUN_TEST(test_write_short_reports_committed_count);                     \
    RUN_TEST(test_stale_handle_after_fresh_init_is_refused);                \
    RUN_TEST(test_adapter_mount_qualified_never_formats);                       \
    RUN_TEST(test_adapter_second_owner_refused);                            \
    RUN_TEST(test_adapter_pad_lock_balanced);                               \
    RUN_TEST(test_adapter_unconfigured_handle_cannot_reserve_pad);                            \
    RUN_TEST(test_adapter_mount_fail_after_reg_rolls_back);                 \
    RUN_TEST(test_adapter_pull_under_open_handle_is_no_card);               \
    RUN_TEST(test_adapter_stuck_card_probe_converges_no_card);              \
    RUN_TEST(test_adapter_raw_timeout_is_stall);\
    RUN_TEST(test_adapter_alive_card_fault_stays_io);                            \
    RUN_TEST(test_adapter_confirmed_wp_is_read_only);                       \
    RUN_TEST(test_adapter_read_past_eof_never_extends);                     \
    RUN_TEST(test_adapter_close_flushes_writes);                            \
    RUN_TEST(test_adapter_led_effect_reserves_pad);                         \
    RUN_TEST(test_adapter_no_card_rollback);                                    \
    RUN_TEST(test_adapter_exfat_zero_mount_calls);                              \
    RUN_TEST(test_adapter_unformatted_zero_mount_calls);                        \
    RUN_TEST(test_adapter_capacity_sanity);                                     \
    RUN_TEST(test_adapter_capacity_refresh_asks_the_volume_once);          \
    RUN_TEST(test_adapter_capacity_refresh_dead_card_is_no_card);           \
    RUN_TEST(test_adapter_capacity_refresh_refuses_a_lie_untouched);       \
    RUN_TEST(test_adapter_capacity_refresh_alive_card_fault_stays_io);     \
    RUN_TEST(test_adapter_recording_io);                                        \
    RUN_TEST(test_adapter_truncate_semantics);                                  \
    RUN_TEST(test_adapter_unmount_releases_bus);                                \
    RUN_TEST(test_adapter_mount_failure_flag_stays_false);                                            \
    RUN_TEST(test_adapter_mount_uses_drive_prefixed_paths);                     \
    RUN_TEST(test_adapter_applies_configured_bus);                              \
    RUN_TEST(test_adapter_volume_full_is_bounded);                              \
    RUN_TEST(test_adapter_fat_info_fail_rolls_back);                            \
    RUN_TEST(test_adapter_init_ladder_bus_fail);                                \
    RUN_TEST(test_adapter_init_ladder_host_fail);                               \
    RUN_TEST(test_adapter_init_ladder_dev_fail);                                \
    RUN_TEST(test_adapter_truncate_zero_positions_first);                       \
    RUN_TEST(test_adapter_open_modes_no_phantom);                               \
    RUN_TEST(test_adapter_double_setup_refused);                                \
    RUN_TEST(test_adapter_removal_surfaces_no_card);                            \
    RUN_TEST(test_adapter_rollback_tracked_never_touches_foreign);                            \
    RUN_TEST(test_adapter_mount_target_mismatch_refused);                                     \
    RUN_TEST(test_adapter_led_authorization_and_handoff_model);                               \
    RUN_TEST(test_adapter_pad_lock_fail_closed_and_balanced);                                 \
    RUN_TEST(test_adapter_truncate_pull_is_no_card);                                          \
    RUN_TEST(test_adapter_scratch_denied_is_io_not_readonly);                                 \
    RUN_TEST(test_adapter_rollback_attributes_current_registration_only);                     \
    RUN_TEST(test_adapter_repeated_volbase_mismatch_no_ctx_leak);                             \
    RUN_TEST(test_adapter_aliased_unmount_pins_and_recycles_card);                            \
    RUN_TEST(test_adapter_fatal_teardown_keeps_pad_through_last_hw_op);                       \
    RUN_TEST(test_adapter_unmount_path_failure_frees_card_once);                              \
    RUN_TEST(test_adapter_aliased_unmount_lower_drive_alias);                                 \
    RUN_TEST(test_adapter_parked_rollback_releases_spi_device);                               \
    RUN_TEST(test_adapter_stub_catches_dangling_fatfs_unmount);                               \
    RUN_TEST(test_adapter_source_has_no_format_path);                             \
    RUN_TEST(test_dirs_mkdir_verdicts);                                             \
    RUN_TEST(test_dirs_rename_contract);                                            \
    RUN_TEST(test_dirs_rename_gates_zero_calls);                                    \
    RUN_TEST(test_dirs_remove_model);                                               \
    RUN_TEST(test_dirs_ensure_prefix_bad_config_zero_side_effects);                 \
    RUN_TEST(test_dirs_ensure_prefix_prequalified_refuses);                         \
    RUN_TEST(test_dirs_ensure_prefix_exists_ok);                                    \
    RUN_TEST(test_dirs_ensure_prefix_missing_vtable);                               \
    RUN_TEST(test_dirs_hygiene_refuses_space_and_control_aliases); \
    RUN_TEST(test_dirs_ensure_prefix_refuses_alias_spellings); \
    RUN_TEST(test_dirs_hygiene_refuses_nonascii_bytes); \
    RUN_TEST(test_dirs_rename_remove_refuse_open_parent); \
    RUN_TEST(test_dirs_sdk_face_drive_scoped);                                      \
    RUN_TEST(test_dirs_parent_required_for_create);                               \
    RUN_TEST(test_dirs_hygiene_refuses_fatfs_alias_spellings);                    \
    RUN_TEST(test_adapter_dirs_seam_forwards_the_production_vtable); \
    RUN_TEST(test_enum_prefix_gate_accepts_root_and_descendants); \
    RUN_TEST(test_enum_gates_prequalified_zero_calls); \
    RUN_TEST(test_enum_missing_vtable_is_no_entry); \
    RUN_TEST(test_enum_dir_table_is_bounded); \
    RUN_TEST(test_enum_dir_read_filters_and_counts); \
    RUN_TEST(test_enum_overlong_raw_never_truncates); \
    RUN_TEST(test_enum_driver_that_never_ends_is_driver_error); \
    RUN_TEST(test_enum_forged_and_stale_handles_zero_calls); \
    RUN_TEST(test_enum_mutation_refused_under_open_dir); \
    RUN_TEST(test_enum_stat_verdicts); \
    RUN_TEST(test_enum_partial_vtable_is_no_entry); \
    RUN_TEST(test_enum_overlong_flag_counts_and_skips); \
    RUN_TEST(test_enum_malformed_configured_prefix_zero_calls); \
    RUN_TEST(test_enum_scripted_driver_faces); \
    RUN_TEST(test_enum_teardown_releases_open_dirs); \
    RUN_TEST(test_adapter_enum_seam_forwards_the_production_vtable); \
    RUN_TEST(test_adapter_a_refused_dir_close_keeps_the_slot_for_the_retry); \
    RUN_TEST(test_adapter_enum_overlong_counts_through_vtable); \
    RUN_TEST(test_adapter_dir_open_propagates_fatal_stat);              \
    RUN_TEST(test_sad_bind_opens_namespace_once);                       \
    RUN_TEST(test_sad_bind_not_initialized_is_backend_once);            \
    RUN_TEST(test_sad_absent_key_is_ok_not_found);                      \
    RUN_TEST(test_sad_need_counts_nul_on_both_passes);                  \
    RUN_TEST(test_sad_invalid_length_is_too_small);                     \
    RUN_TEST(test_sad_read_pass_invalid_length_is_too_small);           \
    RUN_TEST(test_sad_full_family_maps_sixteen_six);                    \
    RUN_TEST(test_sad_erase_absent_is_idempotent_ok);                   \
    RUN_TEST(test_sad_refused_commit_is_backend_once);                  \
    RUN_TEST(test_sad_nine_acts_ordered_through_real_adapter);          \
    RUN_TEST(test_sad_foreign_namespace_zero_calls_counts_once);        \
    RUN_TEST(test_sad_unbound_thunks_refuse_without_card_traffic);      \
    RUN_TEST(test_sad_bind_null_args_are_invalid_arg);                  \
    RUN_TEST(test_sad_rebind_same_namespace_is_noop);                  \

#ifdef CONFIG_IDF_TARGET_ESP32S3
/* Embedded build-only contract (compile/link qualification, NEVER run in
 * package 1.4 Part A: no card, no pins, no storage I/O). */
void app_main(void)
{
    UNITY_BEGIN();
    ALL_SD_TESTS()
    UNITY_END();
}
#else
int main(void)
{
    UNITY_BEGIN();
    ALL_SD_TESTS()
    return UNITY_END();
}
#endif
