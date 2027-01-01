/*
 * Host (native environment) tests for the vdog portable indexed segment
 * writer (package 1.5, docs/plans/1.5-assignment.md §4.5). Run with:
 *   pio test -d firmware -e native          (HOST evidence only)
 *
 * The suite drives the REAL vdog_sd core over the scripted fake_fs
 * medium plus the REAL writer — "real module, fake world" as in 1.4.
 * This TU owns the runner, setUp/tearDown and the H (happy path) and
 * T (timestamp) batteries; the C/S batteries live in
 * test_vdog_segment_cutover.c and F/E in test_vdog_segment_faults.c,
 * G/P in test_vdog_segment_contract.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"

#include "fake_fs.h"
#include "vdog_hash.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

extern int vdog_segment_cpp_smoke(void);
void test_segment_cpp_smoke(void);

/* cross-TU battery cases (runner lives here, cases live beside their
 * subject) */
void test_cutover_time_target(void);
void test_cutover_hard_cap(void);
void test_cutover_payload_limit(void);
void test_cutover_frame_limit(void);
void test_cutover_index_limit(void);
void test_cutover_reason_codes_begin_again(void);
void test_s_frame_size_gate(void);
void test_s_malformed_gate(void);
void test_s_limits_gate(void);
void test_s_init_envelope(void);
void test_s_state_machine(void);
void test_s_id_validators(void);
void test_s_label_clock_validators(void);
void test_s_final_path_builder(void);
void test_f_partial_write_repaired(void);
void test_f_sync_failures_retryable_before_budget(void);
void test_f_frame0_anchor_retry_burns_id(void);
void test_f_index_write_failure_keeps_pairing(void);
void test_f_repair_truncate_failure_faults(void);
void test_f_sync_after_card_gone_faults(void);
void test_f_clock_failure_preserves_persisted(void);
void test_f_finalize_failure_keeps_prior_record(void);
void test_f_cutover_cut_flag_when_republish_fails(void);
void test_cutover_oversized_frame_drops_size(void);
void test_f_silent_drop_not_finalized(void);
void test_f_rename_fault_keeps_tmp(void);
void test_f_sync_budget_storage_fault(void);
void test_f_power_loss_survives_reresolve(void);
void test_f_writer_refused_while_sd_degraded(void);
void test_f_active_publish_write_fault_terminates(void);
void test_f_finalize_close_failure_keeps_prior_record(void);
void test_f_finalize_index_close_failure_keeps_prior_record(void);
void test_f_finalize_close_fatal_tears_down_session(void);
void test_f_payload_sync_failure_defers_index_sync(void);
void test_f_durable_pair_matches_durable_acks(void);
void test_f_unpersisted_unknown_start_faults(void);
void test_f_unpersisted_window_from_first_dirty_frame(void);
void test_f_unpersisted_late_completion_faults(void);
void test_f_finalize_payload_flush_and_close_fail_pair(void);
void test_f_clock_failure_still_flushes_before_the_ack(void);
void test_f_deadline_breached_during_the_flush(void);
void test_f_finalize_advances_the_persisted_ack(void);
void test_f_fatal_payload_flush_leaves_no_dangling_index_line(void);
void test_f_finalize_flush_fail_safe_with_failing_truncates(void);
void test_f_stage_overflow_drains_through_a_pass(void);
void test_f_finalize_deadline_breach_records_storage_fault(void);
void test_f_finalize_within_budget_keeps_caller_reason(void);
void test_f_cutover_deadline_breach_records_storage_fault(void);
void test_f_sync_cadence_anchored_at_pass_start(void);
void test_f_partial_rollback_after_lost_batch_keeps_pairing(void);
void test_f_emit_rollback_failure_faults_closed(void);
void test_f_full_stage_drain_faults_on_retry_budget(void);
void test_f_full_stage_drain_faults_on_age_budget(void);
void test_f_full_stage_drain_past_deadline_rejects_frame(void);
void test_f_cutover_failed_finalize_leaves_cut_clear(void);
void test_f_terminal_fault_preserved_over_drain_budget(void);
void test_f_unknown_start_faults_when_not_due(void);
void test_f_unknown_start_latched_at_sync_ack(void);
void test_f_double_publish_keeps_both_records(void);
void test_f_handoff_queue_evicts_oldest_when_starved(void);
void test_f_failed_finalize_leaves_queue_untouched(void);
void test_cutover_index_cap_frame0_form(void);
void test_g_baseline_payload_index_bytes(void);
void test_g_index_line_exact(void);
void test_g_active_json_unknown_clock_exact(void);
void test_g_active_json_phone_clock_exact(void);
void test_g_no_checksums_manifest_writer(void);
void test_p_chunking_bounded_window(void);
void test_p_zero_driver_calls_finalized(void);
void test_p_hooks_order_and_clock_map(void);
void test_p_error_code_pairwise_distinct(void);

static vdog_sd_t SD;
static vdog_sd_config_t CFG;
static vdog_segment_t W;
static vdog_segment_config_t SCFG;

/* The suite composes every frame in this ONE shared buffer, and the widest
 * case is the 2000-byte chunking probe (test_p_chunking_bounded_window) that
 * proves the writer never hands the driver a window over 512 B. The buffer
 * must therefore cover the WIDEST frame, not the modal one: an ASAN run of
 * this suite showed a 2000-byte frame writing 976 bytes past the old 1 KB
 * FRAME, trampling whatever global sat next to it.                         */
#define SEG_FRAME_MAX 2048u
static uint8_t FRAME[SEG_FRAME_MAX];

void setUp(void)
{
    ffs_reset();
}

/* [R7-#1] vdog_pruner.c keeps ONE live-authority pointer for the whole
 * program, and only vdog_pruner_init()/vdog_pruner_deinit() move it. A case
 * that takes that seat and walks away leaves every later case's bring-up
 * answering VDOG_ERR_PRUNER_CAPACITY for a reason that has nothing to do with
 * the card - and the module cannot rescue itself, because the pointer may name
 * a case's stack frame that is already gone. The pruner suite therefore hands
 * the seat back at each case boundary; see pru_case_teardown() in
 * test_vdog_pruner.c for what it retires and why doing it unconditionally is
 * safe (deinit of a non-authority answers VDOG_OK with zero driver asks).   */
extern void pru_case_teardown(void);
#ifndef ESP_PLATFORM
extern void e2e_case_teardown(void);
#endif

void tearDown(void)
{
#ifndef ESP_PLATFORM
    e2e_case_teardown();
#endif
    pru_case_teardown();
}

/* Configure + mount the REAL sd core over fake_fs, then bind the writer
 * with a known-good media-v1 config. Chunk 512 keeps the O(1)-memory
 * ceiling tight (every driver write window must stay <= this). Shared
 * across the package's TUs (one runner owns setUp/tearDown). */
void seg_default_cfg(vdog_segment_config_t *c)
{
    vdog_segment_config_default(c);
    strcpy(c->device_id, "0123456789abcdef0123456789abcdef");
    strcpy(c->boot_id, "b8923b565f8f13e7a4938196677b17b0");
    c->width = 64u;
    c->height = 64u;
    c->nominal_fps = 15u;
    c->jpeg_quality = 40u;
    c->firmware_version = "0.1.0";
    c->hardware_revision = "xiao-esp32s3-sense-proto-a";
    c->now_us = ffs_now_us;
    c->now_ctx = NULL;
}

void seg_up_card_mode_mount(const char *record_prefix, uint8_t do_mount)
{
    ffs_scenario_fat32(4u * 1024u * 1024u);
    (void)vdog_sd_shutdown(&SD); /* idempotent from every state           */
    memset(&CFG, 0, sizeof(CFG));
    CFG.pins = vdog_sd_reviewed_map;
    CFG.spi_hz = 40000000u;
    CFG.spi_mode = 0u;
    CFG.cs_pull_up = 1u;
    CFG.chunk_max = 512u;
    CFG.stall_timeout_us = 1000000u;
    /* [B3-2] Stage 1.6 runs the same harness on the STORAGE ROOT
     * ("/vdog/v1/"); Stage 1.5 keeps the clips tree untouched. */
    CFG.record_prefix = (record_prefix != NULL) ? record_prefix
                                                : VDOG_SEG_CLIP_PREFIX;
    CFG.now_us = ffs_now_us;
    CFG.now_ctx = NULL;
    CFG.drv = fake_fs_driver();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &CFG));
    if (do_mount != 0u) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
        TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&SD));
    } else {
        /* [R2-11] the power-died-before-any-mount shape: the driver is
         * configured, the pin gate passed, NOTHING is mounted.            */
        TEST_ASSERT_EQUAL_INT(VDOG_SD_READY, vdog_sd_state(&SD));
    }

    seg_default_cfg(&SCFG);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&W, &SD, &SCFG));
}

void seg_up_card_mode(const char *record_prefix)
{
    seg_up_card_mode_mount(record_prefix, 1u);
}

void seg_up_card(void)
{
    seg_up_card_mode(VDOG_SEG_CLIP_PREFIX);
}

/* [1.6 R3-1] A writer whose RELEASE LABEL is at the media-v1 cap (1..4096 of
 * [0-9A-Za-z._+-], vdog_segment_valid_label): act_emit_active then writes an
 * active.json well past 4 KiB — still inside the writer's own
 * VDOG_SEG_ACTIVE_MAX. A seed reader bounded BELOW that ceiling silently
 * drops such a clip's reservation claim, so the 1.6 suites need this shape.
 * The label is a STRING LITERAL on purpose: vdog_segment_config_t BORROWS the
 * pointer (so it must outlive the call), and this TU is compiled into the
 * embedded test image too, where a 4 KiB writable array overflows DRAM.    */
#define SEG_LAB_16 "abcdefghijbcdefg" /* the legal label charset only        */
#define SEG_LAB_64 SEG_LAB_16 SEG_LAB_16 SEG_LAB_16 SEG_LAB_16
#define SEG_LAB_256 SEG_LAB_64 SEG_LAB_64 SEG_LAB_64 SEG_LAB_64
#define SEG_LAB_1024 SEG_LAB_256 SEG_LAB_256 SEG_LAB_256 SEG_LAB_256
#define SEG_LAB_4096 SEG_LAB_1024 SEG_LAB_1024 SEG_LAB_1024 SEG_LAB_1024
static const char seg_long_label[] = SEG_LAB_4096;

void seg_up_card_label(const char *record_prefix, const char *firmware_version)
{
    TEST_ASSERT_EQUAL_UINT(4097u, (unsigned)sizeof(seg_long_label));
    if (firmware_version == NULL) {
        firmware_version = seg_long_label;
    }
    seg_up_card_mode(record_prefix); /* card + default writer config         */
    seg_default_cfg(&SCFG);
    SCFG.firmware_version = firmware_version;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&W, &SD, &SCFG));
}

vdog_sd_t *seg_sd(void) { return &SD; }
vdog_segment_t *seg_writer(void) { return &W; }
uint8_t *seg_frame_buf(void) { return FRAME; }

/* One-shot lowercase-hex digest helper (shared by the package TUs). */
int seg_sha_hex(const uint8_t *data, size_t len,
                char out[VDOG_SHA256_HEX_CHARS + 1u])
{
    uint8_t dig[VDOG_SHA256_DIGEST_BYTES];
    if (vdog_sha256_one_shot(data, len, dig) != VDOG_OK) {
        return VDOG_ERR_INVALID_ARG;
    }
    return vdog_sha256_to_hex(dig, out);
}

static void seg_ready(void)
{
    seg_up_card();
}

/* SOI/EOI-honest synthetic frame (the writer checks signatures only). */
void seg_mkframe(uint8_t *b, uint32_t len, uint32_t seed)
{
    uint32_t i;

    TEST_ASSERT_TRUE(len >= 4u);
    TEST_ASSERT_TRUE_MESSAGE(len <= SEG_FRAME_MAX,
                             "a composed frame fits the shared buffer");
    b[0] = 0xFFu;
    b[1] = 0xD8u;
    for (i = 2u; i + 2u < len; ++i) {
        b[i] = (uint8_t)(seed + i * 7u);
    }
    b[len - 2u] = 0xFFu;
    b[len - 1u] = 0xD9u;
}

static void clip_path(char *out, size_t cap, const char *name)
{
    char id[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_current_id(&W, id, dir));
    TEST_ASSERT_TRUE(strlen(dir) + 1u + strlen(name) + 1u <= cap);
    strcpy(out, dir);
    strcat(out, "/");
    strcat(out, name);
}

static int app(vdog_segment_t *w, const uint8_t *data, uint32_t len,
               uint64_t t_us, uint8_t *cut)
{
    return vdog_segment_append(w, data, (size_t)len, t_us, cut);
}

/* ---- H — happy paths ------------------------------------------------------ */

void test_seg_begin_writes_zero_bytes(void)
{
    unsigned snap[FFS_OP_COUNT];
    uint8_t cut = 9u;
    seg_ready();
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    /* [v2 M2] lazy frame-0: begin allocated the ID but touched NO ONE. */
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(&W));
    {
        char id[VDOG_SEG_ID_CHARS + 1u];
        char dir[VDOG_SD_PATH_MAX + 1u];
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_current_id(&W, id, dir));
        TEST_ASSERT_EQUAL_STRING_LEN(
            "b8923b565f8f13e7a4938196677b17b0-00000000", id, 41u);
        TEST_ASSERT_EQUAL_STRING("/vdog/v1/clips/"
                                 "b8923b565f8f13e7a4938196677b17b0-00000000",
                                 dir);
    }
    (void)cut;
}

/* Four baseline-equivalent frames, honest SOI/EOI, closed cleanly. */
static void app_n(uint32_t n, uint32_t base_len)
{
    uint8_t cut;
    uint32_t i;
    for (i = 0u; i < n; ++i) {
        seg_mkframe(FRAME, base_len + i * 11u, i);
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
            app(&W, FRAME, base_len + i * 11u, FFS_clock + i * 66667ull, &cut));
        TEST_ASSERT_EQUAL_UINT8(0u, cut);
    }
}

void test_seg_happy_close_contract(void)
{
    vdog_segment_final_t fin;
    vdog_segment_metrics_t m;
    uint8_t buf[8192];
    char sha[VDOG_SHA256_HEX_CHARS + 1u];
    char path[VDOG_SD_PATH_MAX + 32u];
    int n;

    seg_ready();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    app_n(4u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_close(&W, VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FINALIZED, vdog_segment_state(&W));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&W, &fin));
    TEST_ASSERT_EQUAL_UINT32(4u, fin.frame_count);
    TEST_ASSERT_EQUAL_UINT64(400u + 411u + 422u + 433u, fin.payload_bytes);
    TEST_ASSERT_EQUAL_UINT64(0u, fin.dropped_frames);
    TEST_ASSERT_EQUAL_UINT8(0u, fin.recovered); /* 1.5 never claims recovery */

    /* [v2 §4.4] close FLUSHES+SYNCES+CLOSES and freezes the handoff
     * record, but the .part names and active.json STAY: rename,
     * active-removal, manifest and catalog are Stage 1.6's job. */
    clip_path(path, sizeof(path), "video.mjpg.part");
    n = ffs_read_back(path, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT((int)fin.payload_bytes, n);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(buf, (size_t)n, sha));
    TEST_ASSERT_EQUAL_STRING(sha, fin.payload_sha256); /* digest == bytes   */
    clip_path(path, sizeof(path), "frames.jsonl.part");
    n = ffs_read_back(path, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT((int)fin.index_bytes, n);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(buf, (size_t)n, sha));
    TEST_ASSERT_EQUAL_STRING(sha, fin.index_sha256);
    clip_path(path, sizeof(path), "active.json");
    TEST_ASSERT_NOT_NULL(ffs_find(path)); /* 1.6 removes it, not us        */

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&W, &m));
    TEST_ASSERT_EQUAL_UINT64(4u, m.frames_retained);
    TEST_ASSERT_EQUAL_UINT64(0u, m.frames_dropped_ts);
    TEST_ASSERT_EQUAL_UINT(0u, FFS_open_file_violations); /* B2 structural */

    /* consume -> a second begin takes the NEXT seq */
    vdog_segment_finalized_consume(&W);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    {
        char id[VDOG_SEG_ID_CHARS + 1u];
        char dir[VDOG_SD_PATH_MAX + 1u];
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_current_id(&W, id, dir));
        TEST_ASSERT_EQUAL_STRING("b8923b565f8f13e7a4938196677b17b0-00000001", id);
    }
}

void test_seg_call_order_active_before_payload(void)
{
    seg_ready();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    app_n(1u, 400u);
    /* [v2 M1] the active record must be committed BEFORE any payload or
     * index byte reaches the medium: the first open of the clip's files
     * is active.json. */
    {
        char active[VDOG_SD_PATH_MAX + 32u];
        char pay[VDOG_SD_PATH_MAX + 32u];
        int i_active, i_pay;
        clip_path(active, sizeof(active), "active.json.tmp");
        clip_path(pay, sizeof(pay), "video.mjpg.part");
        i_active = ffs_log_find(FFS_OP_OPEN, active, 0u);
        i_pay = ffs_log_find(FFS_OP_OPEN, pay, 0u);
        TEST_ASSERT_TRUE(i_active >= 0);
        TEST_ASSERT_TRUE(i_pay >= 0);
        TEST_ASSERT_TRUE(i_active < i_pay);
    }
}

void test_seg_zero_frame_close_leaves_nothing(void)
{
    unsigned before;
    seg_ready();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    before = ffs_node_count();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_close(&W, VDOG_SEG_CLOSE_SHUTDOWN));
    /* media §4: never finalize an empty clip — dispose, zero residue. */
    TEST_ASSERT_EQUAL_UINT(before, ffs_node_count());
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_IDLE, vdog_segment_state(&W));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_segment_finalized(&W, NULL));
}

void test_seg_abort_disposes_and_advances_seq(void)
{
    char id1[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    unsigned before;

    seg_ready();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    before = ffs_node_count(); /* lazy frame-0: begin created NOTHING      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_abort(&W));
    TEST_ASSERT_EQUAL_UINT(before, ffs_node_count()); /* zero residue      */
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_IDLE, vdog_segment_state(&W));
    (void)id1;
    /* [v2 Q2] an issued ID is NEVER handed out again, even when the
     * attempt aborted before frame 0 landed: the next begin advances.  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    {
        char id2[VDOG_SEG_ID_CHARS + 1u];
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_current_id(&W, id2, dir));
        TEST_ASSERT_EQUAL_STRING("b8923b565f8f13e7a4938196677b17b0-00000001", id2);
    }
}

void test_seg_abort_after_frames_faults(void)
{
    unsigned snap[FFS_OP_COUNT];
    uint8_t cut;

    seg_ready();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    app_n(2u, 400u); /* frames ARE durable: dropping them breaks pairing   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_abort(&W));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(&W));
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED, vdog_segment_begin(&W));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED,
                          app(&W, FRAME, 400u, FFS_clock, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED,
                          vdog_segment_close(&W, VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap)); /* no driver I/O   */
}

void test_seg_frame0_failure_advances_seq(void)
{
    char id1[VDOG_SEG_ID_CHARS + 1u];
    char id2[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    uint8_t cut;

    seg_ready();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_current_id(&W, id1, dir));
    /* First payload write lands nothing (media lie) -> append fails.   */
    FFS_write_silent = 1;
    seg_mkframe(FRAME, 420u, 0u);
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, app(&W, FRAME, 420u, FFS_clock, &cut));
    TEST_ASSERT_NOT_EQUAL(VDOG_SEGMENT_FAULT, vdog_segment_state(&W));
    /* [R1-H3] The frame-0 attempt BURNED this clip_id: the writer left
     * ACTIVE — a later append cannot reuse it, only begin() can.        */
    if (vdog_segment_state(&W) == VDOG_SEGMENT_ACTIVE) {
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE,
                              app(&W, FRAME, 420u, FFS_clock, &cut));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_abort(&W));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_current_id(&W, id2, dir));
    TEST_ASSERT_TRUE(strcmp(id1, id2) != 0); /* [v2 Q2] never reused       */
}

void test_seg_sync_api_passes(void)
{
    seg_ready();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    app_n(2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_sync(&W));
    {
        vdog_segment_metrics_t m;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&W, &m));
        TEST_ASSERT_TRUE(m.sync_passes >= 1u);
    }
    /* persisted-frame counter advances with every committed sync pass   */
    TEST_ASSERT_EQUAL_UINT32(2u, vdog_segment_persisted_frames(&W));
}

/* ---- T — timestamp policy -------------------------------------------------- */

void test_t_first_frame_relative_zero(void)
{
    vdog_segment_final_t fin;
    uint8_t buf[4096];
    uint8_t cut;
    char path[VDOG_SD_PATH_MAX + 32u];
    int n;

    seg_ready();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    /* The writer anchors at the FIRST accepted frame whatever its
     * absolute clock says (media §2: t_us is relative to segment start). */
    seg_mkframe(FRAME, 400u, 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app(&W, FRAME, 400u, 987654321ull, &cut));
    seg_mkframe(FRAME, 400u, 1u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app(&W, FRAME, 400u, 987654321ull + 50ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_close(&W, VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&W, &fin));
    clip_path(path, sizeof(path), "frames.jsonl.part");
    n = ffs_read_back(path, buf, sizeof(buf) - 1u);
    TEST_ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    TEST_ASSERT_NOT_NULL(strstr((char *)buf, "\"t_us\":0"));
    TEST_ASSERT_NOT_NULL(strstr((char *)buf, "\"t_us\":50"));
}

void test_t_backwards_and_equal_dropped(void)
{
    vdog_segment_metrics_t m;
    uint8_t cut;

    seg_ready();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    seg_mkframe(FRAME, 400u, 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app(&W, FRAME, 400u, 1000ull, &cut));
    seg_mkframe(FRAME, 401u, 1u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app(&W, FRAME, 401u, 2000ull, &cut));
    seg_mkframe(FRAME, 402u, 2u);
    /* backwards -> DISTINCT drop return (plan v2 L2)                    */
    TEST_ASSERT_EQUAL_INT(VDOG_SEG_DROPPED_TS, app(&W, FRAME, 402u, 1500ull, &cut));
    /* equal (tie) -> also dropped, monotonic strictly-increasing index   */
    TEST_ASSERT_EQUAL_INT(VDOG_SEG_DROPPED_TS, app(&W, FRAME, 402u, 1500ull, &cut));
    /* beyond UINT53_MAX is not representable in the JSON contract         */
    TEST_ASSERT_EQUAL_INT(VDOG_SEG_DROPPED_TS,
                          app(&W, FRAME, 402u, VDOG_SEG_UINT53_MAX + 1ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&W, &m));
    TEST_ASSERT_EQUAL_UINT64(2u, m.frames_retained);
    TEST_ASSERT_EQUAL_UINT64(3u, m.frames_dropped_ts);
    TEST_ASSERT_EQUAL_UINT64(0u, m.frames_dropped_size);
    TEST_ASSERT_EQUAL_UINT64(0u, m.frames_dropped_bad);
}

void test_t_clock_failure_never_silently_skips_sync(void)
{
    vdog_segment_metrics_t m;
    uint8_t cut;
    uint32_t i;

    seg_ready();
    /* Writer gets its OWN clock hook so the sd telemetry is untouched:
     * it dies on call #3 (unpersisted-stamp, cadence, sync-stamp) —
     * the writer must treat an unusable clock as DUE (force the pass),
     * never as "not yet due".                                           */
    SCFG.now_us = ffs_wclock_us;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&W, &SD, &SCFG));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
    FFS_wfail_at = 3;
    for (i = 0u; i < 6u; ++i) {
        seg_mkframe(FRAME, 400u, (uint8_t)i);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, app(&W, FRAME, 400u, i * 66667ull, &cut));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&W, &m));
    TEST_ASSERT_TRUE(m.clock_failures >= 1u);
    TEST_ASSERT_TRUE(m.sync_passes >= 1u); /* cadence was NOT starved      */
}

void test_t_uint53_hook_order(void)
{
    /* capture_order_start above UINT53_MAX would emit a JSON number the
     * contract cannot parse — the sequential fallback refuses begin
     * with a bounded code and ZERO media writes (plan v2 Q5).            */
    seg_ready();
    SCFG.capture_order_start = VDOG_SEG_UINT53_MAX + 1ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_CONFIG,
                          vdog_segment_init(&W, &SD, &SCFG));
    /* exactly UINT53_MAX is representable and accepted                    */
    SCFG.capture_order_start = VDOG_SEG_UINT53_MAX;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&W, &SD, &SCFG));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&W));
}

/* Stage 1.6 finalizer + catalog batteries (cases live in
 * test_vdog_finalizer.c / test_vdog_catalog.c; the runner stays
 * here so the whole package runs as one app). */
void test_cat_init_refuses_bad_roots(void);
void test_cat_init_zero_calls_on_empty_card(void);
void test_cat_init_seeds_from_foreign_journal(void);
void test_cat_init_seed_counts_clip_orders_too(void);
void test_cat_reserve_durable_monotonic(void);
void test_cat_reserve_failure_rolls_back_and_reuses(void);
void test_cat_reserve_needs_qualified(void);
void test_cat_seed_scan_budget_fails_closed(void);
void test_cat_seed_active_rejects_torn_or_foreign(void);
void test_cat_seed_active_rejects_nested_or_trailing(void);
void test_cat_seed_adopts_long_label_active_json(void);
void test_cat_seed_raw_entry_budget_fails_closed(void);
void test_cat_seed_active_stops_at_the_writers_ceiling(void);
void test_cat_seed_charges_the_filtered_suffix_before_eof(void);
void test_sd_dir_scan_total_latches_the_handle(void);
void test_sd_dir_scan_bound_stops_midcall(void);
void test_cat_seed_active_rejects_escaped_keys(void);
void test_cat_seed_active_validates_utf8_strings(void);
void test_cat_build_clip_line_never_writes_past_cap(void);
void test_cat_page_ties_manifest_to_journal_row(void);
void test_cat_append_repairs_line_missing_final_lf(void);
void test_cat_blank_card_writer_reserves_durable_order(void);
void test_cat_append_line_is_canonical_and_dedupes(void);
void test_cat_append_clock_unknown_line(void);
void test_cat_append_rejects_bad_claims(void);
void test_cat_append_discards_torn_tail(void);
void test_cat_append_size_failure_never_zeroes_journal(void);
void test_cat_reserve_creates_its_own_root(void);
void test_cat_seed_honours_live_active_json(void);
void test_cat_page_refuses_same_size_forgery(void);
void test_cat_page_proves_a_row_split_across_the_chunk_edge(void);
void test_cat_page_requires_both_media_at_declared_size(void);
void test_cat_page_propagates_close_failure(void);
void test_cat_append_survives_power_loss_shape(void);
void test_cat_page_requires_manifest_proof(void);
void test_cat_page_bytes_match_the_frozen_backend_fixture(void);
void test_cat_page_manifest_size_window(void);
void test_cat_page_manifest_may_not_be_a_directory(void);
void test_cat_page_paging_and_cursor(void);
void test_cat_page_arg_refusals_zero_io(void);
void test_cat_cursor_expired_is_distinct(void);
void test_cat_page_survives_garbage_lines(void);
void test_cat_no_handle_or_dir_leaks(void);
void test_cat_journal_path_and_names(void);
void test_fin_manifest_matches_baseline_fixture(void);
void test_fin_manifest_matches_clock_unknown_fixture(void);
void test_fin_manifest_measure_agrees(void);
void test_fin_validation_matrix(void);
void test_fin_argument_gates(void);
void test_fin_publish_step_order_is_pinned(void);
void test_fin_never_mkdirs(void);
void test_fin_chunking_stays_bounded(void);
void test_fin_close_reasons_render(void);
void test_fin_republish_is_idempotent(void);
void test_fin_republish_mismatch_fails_closed(void);
void test_fin_manifest_readback_sd_failure_matrix(void);
void test_fin_recovers_from_partial_state(void);
void test_fin_ambiguous_state_refuses(void);
void test_fin_step_seven_remove_failure_is_nonfatal(void);
void test_fin_catalog_failure_then_retry(void);
void test_fin_drain_publishes_the_whole_queue(void);
void test_fin_drain_retry_budget_is_bounded_and_retains(void);
void test_fin_never_trusts_same_size_tmp_residue(void);
void test_fin_refuses_noncanonical_clip_dir(void);
void test_fin_drain_snapshots_drops_per_clip(void);
void test_fin_publish_reads_track_journal_size(void);
void test_fin_wired_cutover_prices_both_journal_lines(void);
void test_fin_drain_aborts_when_card_not_qualified(void);
void test_fin_publish_needs_a_qualified_card(void);
void test_fin_publish_op_count_is_pinned(void);
void test_fin_soak_steady_state_1000(void);
void test_fin_starvation_evicts_oldest_and_keeps_it_recoverable(void);
void test_fin_interleaved_drain_bounds_the_queue(void);
void test_finalizer_cpp_smoke(void);
void test_catalog_cpp_smoke(void);

/* [S1.7] boot-salvage battery cases (test_vdog_salvage.c) */
void test_sal_clean_boot_zero_media_opens(void);
void test_sal_recovers_partial_prefix(void);
void test_sal_golden_recovered_manifest_bytes(void);
void test_sal_quarantines_bad_crc(void);
void test_sal_quarantines_broken_index_chain(void);
void test_sal_quarantines_broken_grammar(void);
void test_sal_quarantines_untrusted_active(void);
void test_sal_quarantine_is_tombstone_first_and_idempotent(void);
void test_sal_rebuild_damaged_journal(void);
void test_sal_rebuild_absent_journal_zero_media(void);
void test_sal_torn_tail_is_not_damage_and_never_claimed(void);
void test_sal_rebuild_fail_closed_on_write_fault(void);
void test_sal_dry_run_zero_mutations(void);
void test_sal_budget_stops_the_pass(void);
void test_sal_refuses_verify_hash_off_and_bad_cfg(void);
void test_sal_not_ready_states(void);
void test_sal_mixed_spellings_quarantined(void);
void test_sal_stale_active_cleaned_on_published_clip(void);
void test_sal_watermark_never_reissues_quarantined_orders(void);
void test_sal_report_artifact_written(void);
void test_sal_report_write_refuses_long_prefix_and_excess_candidates(void);
void test_sal_id_and_rel_paths(void);
void test_sal_line_builders_pairing(void);
void test_sal_journal_health_census(void);
void test_sal_active_validator_spans_and_refusals(void);
void test_sal_active_validator_rejects_boot_id_prefix_mismatch(void);
void test_sal_boot_id_mismatch_quarantined_under_profile(void);
void test_sal_probe_and_known(void);
void test_sal_live_writer_refusals_are_kept(void);
void test_sal_label_readmission_refuses_mutation(void);
void test_sal_marker_chain_publishes_verified_prefix(void);
void test_sal_jpeg_garbage_after_eoi_cuts_prefix(void);
void test_sal_quarantine_forces_journal_rebuild(void);
void test_sal_r2_manifest_precedence_divergent_publishes(void);
void test_sal_r2_old_survives_until_rebuild_commit(void);
void test_sal_r2_reserve_claim_is_a_real_line(void);
void test_sal_r2_sweep_scales_under_budget(void);
void test_sal_r2_quarantine_collision_denied(void);
void test_sal_r2_quarantine_resume_is_cap_neutral(void);
void test_sal_r2_tomb_replay_ignores_junk(void);
void test_sal_r2_oversized_tombstone_deleted(void);
void test_sal_r2_t_us_hard_max_cuts_prefix(void);
void test_sal_r2_ff_fill_tail_not_restored(void);
void test_sal_r2_row_conflict_holds_publish(void);
void test_sal_r2_close_failure_refuses_rebuild(void);
void test_sal_r2_clean_boot_writes_no_report(void);
void test_sal_r2_archive_only_card_rebuilds_reserve(void);
void test_sal_r2_failed_rebuild_never_mounts(void);
void test_sal_r2_fixture_active_with_manifest(void);
void test_sal_r2_fixture_torn_manifest_recovers(void);
void test_sal_r2_sof_eoi_without_sos_rejected(void);
void test_sal_r2_ff_fill_marker_accepted(void);
void test_sal_r2_close_failure_sidecar_refuses(void);
void test_sal_r2_close_failure_truncate_refuses(void);
void test_sal_r2_long_label_manifest_recovers(void);
void test_sal_r3_tomb_multipage_replays_last(void);
void test_sal_r3_tomb_retry_after_refused_move(void);
void test_sal_r3_slot9_survives_interrupted_rotation(void);
void test_sal_r4_two_interrupted_rotations_keep_the_high_reservation(void);
void test_sal_r4_resumed_hop_reads_nothing(void);
void test_sal_r4_quarantine_holds_the_sole_reservation(void);
void test_sal_r4_stale_geometry_manifest_cannot_veto(void);
void test_sal_r4_malformed_tombstone_remove_failure_fails_closed(void);
void test_sal_a_refused_dir_close_is_answered_and_the_park_survives(void);
void test_sal_a_refused_close_of_a_listing_it_never_parked_still_owns_it(void);
void test_sal_a_refused_close_of_the_rebuild_listing_keeps_it_askable(void);
void test_sal_a_refused_close_at_the_boot_boundary_is_the_boot_s_answer(void);
void test_sal_a_refused_eof_close_of_a_parked_page_kills_its_cursor(void);
void test_sal_a_local_listing_the_card_refuses_to_put_down_stays_askable(void);
void test_sal_a_refused_startup_re_asks_the_release_it_refused(void);
void test_sal_r4_listing_and_stat_are_charged(void);
void test_sal_r4_dry_run_refuses_mount_and_freezes_the_cursor(void);
void test_sal_r4_rejected_init_is_the_pass_error(void);
void test_sal_r5_equal_grants_converge_across_rebuild_and_drain(void);
void test_sal_r5_frame_larger_than_grant_advances(void);
void test_sal_r5_hop_budget_stop_is_not_a_short_file(void);
void test_sal_r5_ambiguous_dir_claim_read_error_holds_the_directory(void);
void test_sal_r5_healthy_census_scales_linearly(void);
void test_sal_r6_order0_reservation_survives_rotation(void);
void test_sal_r6_slot9_winner_vacates_slot9_for_the_shift(void);
void test_sal_r6_rebuild_grant_parks_the_tmp(void);
void test_sal_r8_probe_resumes_after_budget(void);
void test_sal_r8_reopen_failure_restarts_selection(void);
void test_sal_r8_starved_listing_advances_forward(void);
void test_sal_r8_foreign_session_invalidates_caches(void);
void test_sal_r8_torn_part_repair_with_parked_root(void);
void test_sal_r8_filtered_entries_billed(void);
void test_sal_r8_resumed_journal_charge_is_honest(void);
void test_sal_r8_rebuild_rotates_once(void);
void test_sal_r9_rotate_retry_keeps_slot9(void);
void test_sal_r9_selection_reserve_boundary(void);
void test_sal_r9_abandoned_session_releases_park(void);
void test_sal_r9_raw_calls_fit_the_grant(void);
void test_sal_r9_post_swap_drain_is_charged(void);
void test_sal_r9_archive_charge_bounded(void);
void test_sal_r9_partial_page_no_prefix_rewalk(void);
void test_sal_r9_selection_second_stop_no_dupes(void);
void test_sal_r11_midshift_fault_keeps_slot9(void);
void test_sal_r11_fresh_rotation_shifts_whole_chain(void);
void test_sal_r11_foreign_init_keeps_resume(void);
void test_sal_r11_park_cells_are_allocated(void);
void test_sal_r11_grant_pays_every_dir_read(void);
void test_sal_r11_dir_bound_pauses_not_eof(void);
void test_sal_r11_forty_clip_rebuild_keeps_every_row(void);
void test_sal_r11_one_boot_pays_its_burst(void);
void test_sal_r11_missing_row_append_is_paid_for(void);
void test_sal_r12_init_of_other_keeps_live_park(void);
void test_sal_r12_rotate_budget_stop_keeps_tmp(void);
void test_sal_r12_recovered_row_appends_the_ledger_once(void);
void test_sal_r12_torn_tail_heal_is_bounded(void);
void test_sal_r12_bounded_dir_call_honours_its_pointers(void);
void test_sal_r12_selection_second_stop_parks_the_cursor(void);
void test_sal_r13_oversized_torn_tail_reconciles(void);
void test_sal_r13_torn_walk_is_charged_before_the_row(void);
void test_sal_r14_pruned_tombstone_never_returns_in_a_rebuild(void);
void test_sal_r14_close_verdict_decides_the_heal_claim(void);
void test_sal_r15_replacement_journal_owes_the_skipped_orders_reservation(void);
void test_sal_r15_both_journal_doors_need_flush_and_close(void);
void test_sal_r15_a_paused_pass_claims_no_elsewhere_heal(void);
void test_sal_r17_tombstone_fold_pauses_on_its_own_page(void);
void test_sal_r17_discarded_replacement_owes_every_row_again(void);
void test_sal_r17_completed_pass_never_lowers_the_cursor(void);
void test_sal_r18_rebuilt_seal_covers_the_live_allocator(void);
void test_sal_r16_rebuilt_journal_reserves_every_outstanding_intent(void);
void test_sal_r14_a_boot_reports_only_its_own_heal(void);
void test_sal_r6_frame0_and_second_clip_digests_true(void);
void test_sal_r6_deferred_row_reevaluated_not_stale_ok(void);
void test_sal_r6_intraframe_hop_fault_fails_closed(void);
void test_sal_r6_duplicate_spelling_forces_deep_proof(void);
void test_sal_r6_unreadable_claim_disagreement_is_ambiguous(void);
void test_sal_r6_healthy_census_beyond_table_converges_billed(void);
void test_sal_r6_ready_boot_first_reserve_immediate(void);
void test_sal_r6_deferred_seed_first_reserve_lands(void);
void test_sal_r7_failed_swap_retry_emits_each_clip_once(void);
void test_sal_r7_selection_pause_advances_and_tmp_is_durable(void);
void test_sal_r7_five_conflicts_all_discharged_before_ready(void);
void test_sal_r7_repair_in_later_window_completes(void);
void test_sal_r7_dir_billing_edge_and_filtered_progress(void);
void test_sal_r7_orphan_tmp_mandates_rebuild(void);
void test_sal_r7_claim_free_ready_first_reserve_zero(void);
void test_sal_r5_scan_incomplete_seed_still_recovers(void);
void test_sal_r4_budget_cut_in_the_drain_is_finished_by_resume(void);
void test_sal_r4_defer_overflow_refuses_mount_then_converges(void);
void test_sal_r4_rebuild_sweeps_past_the_old_batch_cap(void);
void test_sal_r3_dry_run_zero_mutations_all_shapes(void);
void test_sal_r3_dry_run_ready_never_mounts(void);
void test_sal_r3_orphan_tombstone_retires_at_cap(void);
void test_sal_r3_empty_active_claim_survives(void);
void test_sal_r3_replayed_order_not_reissued(void);
void test_sal_r3_ready_zeroed_catalog_boots(void);
void test_sal_r3_cap_one_still_completes(void);
void test_sal_r3_equal_grants_finish(void);
void test_sal_r3_unproven_manifest_cannot_veto(void);
void test_sal_r3_malformed_tail_keeps_prefix(void);
void test_sal_r3_sweep_reads_each_entry_once(void);
void test_sal_r3_census_beyond_table_stays_healthy(void);
void test_sal_r2_row_conflict_manifest_path_keeps_active(void);
void test_sal_r2_active_removal_failure_keeps_record(void);
void test_sal_r2_boot_from_ready_mounts_card(void);
void test_sal_sof_dims_disagree_quarantined(void);
void test_sal_junk_index_tail_is_not_a_tear(void);
void test_sal_torn_tail_publishes_verified_prefix(void);
void test_sal_quarantine_tree_sidecar_and_tombstone_retired(void);
void test_sal_quarantine_cap_refused_when_full(void);
void test_sal_tombstone_replay_prunes_and_never_resurrects(void);
void test_sal_rebuild_keeps_watermark_reserve(void);
void test_sal_rebuild_skips_manifest_without_finals(void);
void test_sal_rebuild_orders_by_capture_order_not_dir_order(void);
void test_sal_recovered_row_projection_repair(void);
void test_sal_recovered_manifest_keeps_quality(void);
void test_sal_wide_quality_claim_is_archived(void);
void test_sal_manifest_wide_quality_is_archived(void);
void test_sal_publish_keeps_wide_quality(void);
void test_sal_stale_active_yields_to_verified_manifest(void);
void test_sal_duplicate_spelling_quarantine_uses_manifest_order(void);
void test_sal_valid_manifest_without_active_clears_matching_parts(void);
void test_sal_r1_01_index_part_equal_grants_finish(void);
void test_sal_r2_01_clear_parts_error_retires_verification_checkpoint(void);
void test_sal_same_length_media_corruption_keeps_active(void);
void test_sal_lone_final_file_without_records_is_archived(void);
void test_sal_foreign_child_in_active_clip_is_archived(void);
void test_sal_zero_frame_final_is_archived_not_journalled(void);
void test_sal_journal_census_is_not_per_clip(void);
void test_sal_cpp_smoke(void);

/* Stage 1.8A WP-1 (test_vdog_pruner.c): the storage-policy accounting. */
void test_pru_pool_is_the_frozen_85_percent_floor(void);
void test_pru_need_is_two_full_bundles_at_the_cards_own_unit(void);
void test_pru_admission_is_headroom_against_the_two_bundles(void);
void test_pru_the_margin_above_the_pool_is_never_usable(void);
void test_pru_the_volume_is_always_reread_and_the_walk_only_when_owed(void);
void test_pru_a_capacity_lie_is_refused_and_never_believed(void);
void test_pru_a_driver_refusal_faults_the_pass_and_stays_faulted(void);
void test_pru_only_a_row_the_card_agrees_to_prices_anything(void);
void test_pru_a_stray_active_record_is_priced_too(void);
void test_pru_a_rollback_is_priced_against_free_not_total(void);
void test_pru_an_over_committed_book_is_named_not_clamped(void);
void test_pru_a_grant_parks_and_the_resumed_pass_prices_once(void);
void test_pru_price_active_budget_parks_before_phase_b(void);
void test_pru_the_register_is_the_oldest_k_and_the_active_never(void);
void test_pru_no_protection_walk_has_run_so_nothing_is_evictable(void);
void test_pru_short_without_a_walk_never_claims_full(void);
void test_pru_init_refuses_what_it_cannot_honour(void);
void test_pru_a_record_copied_under_another_name_binds_nothing(void);
void test_pru_a_refused_record_write_leaves_nothing_behind(void);
void test_pru_a_claim_before_the_card_is_measured_is_refused(void);
void test_pru_a_stale_lease_handle_answers_for_nothing(void);
void test_pru_a_record_that_is_not_the_canonical_rendering_is_refused(void);
void test_pru_a_claim_the_card_does_not_agree_to_is_refused(void);
void test_pru_nothing_is_deleted_before_the_journal_has_been_fully_seen(void);
void test_pru_the_oldest_clip_goes_first_and_a_tie_breaks_on_the_id(void);
void test_pru_a_refused_intent_deletes_nothing(void);
void test_pru_a_removal_that_did_not_finish_keeps_its_intent(void);
void test_pru_full_asks_for_the_safe_close_and_refuses_new_claims(void);
void test_pru_the_intent_the_pruner_writes_is_the_grammars_own_bytes(void);
void test_pru_a_run_that_could_not_finish_keeps_its_place(void);
void test_pru_no_deletion_past_any_intent_boundary(void);
void test_pru_a_pruned_card_boots_clean(void);
void test_pru_an_interrupted_prune_converges_on_boot(void);
void test_pru_the_grant_not_the_card_sets_the_price(void);
void test_pru_a_delete_the_card_does_not_acknowledge_credits_nothing(void);
void test_pru_after_a_deletion_the_pass_asks_the_journal_again(void);
void test_pru_two_events_naming_one_clip_protect_it_once(void);
void test_pru_a_record_that_is_not_a_record_protects_nothing(void);
void test_pru_truncated_pin_record_is_refused(void);
void test_pru_the_walk_parks_its_listing_and_keeps_its_place(void);
void test_pru_a_claim_past_the_ceiling_leaves_no_record_behind(void);
void test_pru_the_same_set_is_a_noop_and_another_set_conflicts(void);
void test_pru_a_lease_is_refused_when_nothing_else_is_freeable(void);
void test_pru_a_lease_protects_only_while_it_is_live(void);
void test_pru_page_marks_answer_all_three_sources(void);
void test_pru_a_removed_card_takes_every_lease_and_claim_with_it(void);
void test_pru_a_walk_that_ran_out_mid_record_finishes_that_record(void);
void test_pru_a_fresh_instance_files_no_claim_before_the_walk_ran(void);
void test_pru_the_books_let_go_of_every_clip_the_card_gave_back(void);
void test_pru_an_answered_batch_never_becomes_the_whole_card(void);
void test_pru_two_pin_doors_never_stand_inside_the_pruner_together(void);
void test_pru_a_pass_and_the_lease_door_never_read_the_pruner_apart(void);
void test_pru_init_refuses_a_grant_that_cannot_finish_a_deletion(void);
void test_pru_one_stat_grant_covers_the_whole_call(void);
void test_pru_a_refresh_folded_into_a_parked_walk_keeps_the_quota(void);
void test_pru_a_displaced_candidate_is_not_the_whole_card(void);
void test_pru_a_record_the_card_no_longer_holds_stops_protecting(void);
void test_pru_set_active_does_not_write_through_a_running_pass(void);
void test_pru_the_doors_refuse_while_a_pass_is_inside_the_driver(void);
void test_pru_evicting_a_file_the_card_denies_refuses_the_eviction(void);
void test_pru_re_initialising_a_pruner_with_a_parked_walk_releases_it(void);
void test_pru_a_scanner_io_failure_is_a_verdict_not_a_pause(void);
void test_pru_the_sweep_of_its_own_residue_asks_the_card_for_real(void);
void test_pru_a_handle_from_a_previous_instance_frees_nothing(void);
void test_pru_a_line_that_never_ends_refuses_inside_its_grant(void);
void test_pru_a_repaired_record_reprices_the_clips_it_names(void);
void test_pru_an_error_reset_shuts_the_quota_door_until_the_walk_answers(void);
void test_pru_a_card_answered_batch_still_owes_the_unasked_clip(void);
void test_pru_a_call_crossing_both_phases_pays_for_its_tombstone_stat(void);
void test_pru_a_scanner_at_its_line_cap_answers_what_the_card_said(void);
void test_pru_a_listing_the_card_keeps_is_not_forgotten(void);
void test_pru_a_refused_listing_close_is_answered_not_recorded(void);
void test_pru_a_lifecycle_door_never_forgets_a_listing_the_card_kept(void);
void test_pru_a_active_update_just_before_the_delete_stops_the_pass(void);
void test_pru_a_writer_word_at_the_deletion_boundary_is_answered_not_lost(void);
void test_pru_a_writer_word_at_the_deletion_boundary_is_never_adopted(void);
void test_pru_init_of_a_fresh_instance_reads_no_word_it_was_never_given(void);
void test_pru_a_batch_that_freed_bytes_owes_a_walk_before_it_gives_up(void);
void test_pru_a_second_live_instance_is_refused_and_owes_nothing(void);
void test_sal_a_refused_handover_leaves_the_buffers_with_their_owner(void);
void test_sal_a_refused_close_stays_askable_and_cells_do_not_share_it(void);
void test_sal_an_orphaned_listing_tells_the_session_that_parked_it(void);
void test_sal_a_pass_that_parked_an_orphan_drains_it_on_its_own_retry(void);
void test_sal_a_foreign_release_never_touches_the_parked_session(void);
void test_sal_r10_a_faulted_orphan_close_is_the_pass_s_own_error(void);
void test_sal_r10_a_quiesce_put_the_orphan_down_before_the_archive_ran(void);
void test_sal_r10_a_local_orphan_is_asked_before_the_mutation_behind_it(void);
void test_sal_r11_a_fatal_close_after_a_pause_answers_the_same_report(void);
void test_sal_r11_a_refused_orphan_close_pauses_the_pass(void);
void test_sal_r11_a_a_gated_mutation_waits_for_the_orphan(void);
void test_sal_r12_a_refused_local_close_pauses_the_next_census(void);
void test_sal_r12_a_resumed_report_loses_the_stale_format_advice(void);
void test_sal_r12_a_faulted_rebuild_names_the_card_not_the_wrapper(void);
void test_pru_a_second_pruner_never_deletes_what_the_live_one_leased(void);
void test_pru_a_reader_never_answers_while_a_pass_is_inside(void);
void test_pru_a_reinit_after_a_parked_listing_owes_no_phantom_debt(void);
void test_pru_a_lifecycle_call_never_forgets_a_live_lease_or_active_clip(void);
void test_pru_a_claim_made_before_the_first_capacity_read_refuses_both(void);
void test_pru_a_copied_instance_is_refused_and_marks_nothing(void);
void test_pru_a_refused_dir_remove_owes_the_walk_the_batch_answered(void);
void test_pru_reinitialising_an_older_live_instance_closes_what_it_owed(void);
void test_pru_a_lifecycle_door_while_a_pass_runs_changes_nothing(void);
void test_pru_a_lifecycle_close_the_session_cannot_honour_is_not_kept(void);
void test_pru_a_rebind_to_a_new_card_closes_what_the_old_card_owed(void);
void test_pru_retiring_one_instance_never_forgets_another_s_debt(void);
void test_pru_the_selection_floor_records_the_newest_refusal(void);
void test_pru_a_row_that_aged_out_owes_the_rewalk_that_finds_a_clean_clip(void);
void test_pru_unpin_releases_the_receipt_not_the_cards_latest_word(void);
void test_pru_a_damaged_record_can_still_give_its_name_back(void);
void test_pru_a_lease_and_a_deletion_never_both_happen_to_one_clip(void);
void test_pru_a_hostile_listing_pays_for_what_the_card_examined(void);
/* The WP-1 battery is HOST-ONLY for the same reason the 95 instance-driving
 * test_pru_* rows above it are: each pose drives a `static vdog_pruner_t` of
 * its own against the fake card, and under ESP_PLATFORM the pruner pool is
 * the null pointer (Round 8's [M6]). The embedded environment here is a
 * COMPILE-AND-LINK qualification whose app_main() never runs, so registering
 * cases that could only dereference null there would be a trap, not a gate. */
#ifndef ESP_PLATFORM
void test_po_a_bad_argument_is_answered_before_the_card_is_asked(
    void);
void test_po_every_gate_refusal_costs_zero_driver_ops_and_creates_no_file(void);
void test_po_init_refuses_a_line_cap_it_cannot_honour(void);
void test_po_a_quiet_card_is_not_reported_as_a_residue(void);
void test_po_an_orphan_scratch_goes_when_the_journal_stands(void);
void test_po_residue_without_the_token_touches_nothing(void);
void test_po_a_token_that_does_not_seal_its_own_bytes_licenses_nothing(void);
void test_po_the_token_that_describes_both_files_clears_both(void);
void test_po_a_token_that_disagrees_with_either_file_removes_nothing(void);
void test_po_the_journal_is_promoted_only_from_a_file_the_token_describes(void);
void test_po_the_settle_is_metadata_only_and_bounded(void);
void test_po_a_pass_inside_the_latch_busy_and_a_bad_argument_are_two_answers(
    void);
void test_po_a_zero_order_journal_still_buys_its_reserve_row(void);
void test_po_a_settle_asked_mid_build_leaves_the_act_alone(void);
void test_po_a_journal_the_act_cannot_stat_arms_nothing(void);
void test_po_a_commit_park_resumes_the_commit_it_parked_on(void);
void test_po_a_token_left_behind_a_completed_swap_reconciles(void);
void test_po_a_token_of_an_unknown_version_licenses_nothing(void);
void test_po_a_cold_reconcile_prices_its_unlink_before_it_moves_anything(void);
void test_po_a_cold_unlink_the_grant_refuses_parks_and_lands(void);
void test_po_a_token_retirement_the_grant_refuses_parks_and_lands(void);
void test_po_a_scratch_that_vanished_mid_build_restarts_the_act_cleanly(void);
void test_po_the_act_bills_the_card_s_own_price_not_a_memory(void);
void test_po_a_line_too_long_to_judge_refuses_as_a_boundary_not_a_fault(void);
void test_po_a_bad_row_before_a_torn_tail_refuses_instead_of_parking(void);
void test_po_a_tail_row_at_the_emission_cap_parks_and_lands_next_call(void);
void test_po_a_refused_intent_flush_or_close_renames_nothing(void);
void test_po_a_token_that_never_shrank_the_file_retires_nothing(void);
void test_po_e1_card_state_boots_cold_through_the_pinned_order(void);
void test_po_e2_card_state_boots_cold_through_the_pinned_order(void);
void test_po_e3_card_state_boots_cold_through_the_pinned_order(void);
void test_po_e4_card_state_boots_cold_through_the_pinned_order(void);
void test_po_e5_card_state_boots_cold_through_the_pinned_order(void);
void test_po_e6_card_state_boots_cold_through_the_pinned_order(void);
void test_po_e6a_card_state_boots_cold_through_the_pinned_order(void);
void test_po_e6b_card_state_boots_cold_through_the_pinned_order(void);
void test_po_e7_card_state_boots_cold_through_the_pinned_order(void);
void test_po_e8_card_state_boots_cold_through_the_pinned_order(void);
void test_po_e9_card_state_boots_cold_through_the_pinned_order(void);
void test_po_e10_card_state_boots_cold_through_the_pinned_order(void);
void test_po_e11_card_state_boots_cold_through_the_pinned_order(void);

void test_po_the_act_drops_every_dead_row_and_rewrites_the_journal(void);
void test_po_compaction_keeps_a_recovered_clip(void);
void test_po_a_row_the_card_vouches_for_nothing_refuses_the_whole_rotation(
    void);
void test_po_reserve_rows_collapse_to_one_line_and_the_watermark_moves(void);
void test_po_an_unterminated_final_line_is_a_pause_the_act_never_consumes(
    void);
void test_po_the_instance_and_the_report_fit_the_frozen_budgets(void);
void test_po_the_archive_is_verified_at_the_old_path_before_any_rename(void);
void test_po_an_incumbent_journal_is_verified_at_its_own_path(void);
void test_po_a_residue_with_no_journal_and_no_archive_removes_nothing(void);
void test_po_the_record_denies_the_archive_and_the_archive_stands(void);
void test_po_a_clip_the_module_holds_claims_for_is_never_dropped(void);
void test_po_a_refused_flush_or_close_renames_nothing(void);
void test_po_no_call_boundary_keeps_a_driver_handle_open(void);
void test_po_the_credit_is_the_card_answer_and_nothing_else(void);
void test_po_a_row_the_card_takes_back_is_kept(void);
void test_po_the_kept_rows_are_the_renderers_own_bytes(void);
void test_po_twelve_rotations_on_one_card_leave_nothing_behind(void);
void test_po_the_settle_before_the_boot_is_the_order_that_works(void);
void test_po_a_journal_that_grew_between_calls_is_built_afresh(void);
void test_po_e1_e2_the_settle_reclaims_nothing_it_did_not_delete(void);
void test_po_a_pass_pays_no_stat_and_a_refused_stat_publishes_nothing(void);
void test_po_the_dead_byte_account_is_the_cards_own_sum_across_a_resume(void);
void test_po_the_byte_figures_move_neither_the_count_nor_the_verdict(void);
void test_po_the_ruler_on_the_journal_name_counts_only_the_journal(void);
void test_po_a_non_canonical_record_licenses_nothing(void);
void test_po_a_thousand_clips_compact_down_and_leave_nothing_behind(void);
void test_po_a_scratch_that_is_not_what_we_wrote_is_never_promoted(void);
void test_po_verify_card_fault_preserves_scratch(void);
void test_po_settle_stat_budget_is_not_a_card_fault(void);
void test_po_verify_s3_stat_budget_is_not_a_card_fault(void);
#endif /* !ESP_PLATFORM */
void test_pru_cpp_smoke(void);

/* ---- runner ---------------------------------------------------------------- */


/* [R9-#4] The Stage 1.8A pruner battery drives the HOST pruner pool
 * (pru_slot() in test_vdog_pruner.c), and under ESP_PLATFORM that pool
 * is deliberately NO storage at all: the seat is a null pointer,
 * because four 3,496-byte instances overflowed dram0_0_seg. The
 * embedded environment is a COMPILE-AND-LINK qualification - app_main()
 * is never run in this stage (no card, no pins, no storage I/O) - so
 * registering those ninety-five cases there is registering ninety-five
 * ways to dereference null the day anybody does run that binary. They
 * are HOST registrations only: the same names and the same host count,
 * and no latent null deref waiting in app_main(). SEG_HOST_PRUNER_TAIL
 * is an empty entry so the macro body never ends on an X() line that a
 * subset runner might comment out. test_pru_cpp_smoke STAYS registered:
 * it compiles vdog_pruner.h as C++ and touches no instance.           */
#ifdef ESP_PLATFORM
#define SEG_HOST_PRUNER_TEST_LIST(X)
#else
#define SEG_HOST_PRUNER_TEST_LIST(X) \
    X(test_pru_pool_is_the_frozen_85_percent_floor) \
    X(test_pru_need_is_two_full_bundles_at_the_cards_own_unit) \
    X(test_pru_admission_is_headroom_against_the_two_bundles) \
    X(test_pru_the_margin_above_the_pool_is_never_usable) \
    X(test_pru_the_volume_is_always_reread_and_the_walk_only_when_owed) \
    X(test_pru_a_capacity_lie_is_refused_and_never_believed) \
    X(test_pru_a_driver_refusal_faults_the_pass_and_stays_faulted) \
    X(test_pru_only_a_row_the_card_agrees_to_prices_anything) \
    X(test_pru_a_stray_active_record_is_priced_too) \
    X(test_pru_a_rollback_is_priced_against_free_not_total) \
    X(test_pru_an_over_committed_book_is_named_not_clamped) \
    X(test_pru_a_grant_parks_and_the_resumed_pass_prices_once) \
    X(test_pru_price_active_budget_parks_before_phase_b) \
    X(test_pru_the_register_is_the_oldest_k_and_the_active_never) \
    X(test_pru_no_protection_walk_has_run_so_nothing_is_evictable) \
    X(test_pru_short_without_a_walk_never_claims_full) \
    X(test_pru_init_refuses_what_it_cannot_honour) \
    X(test_pru_a_record_copied_under_another_name_binds_nothing) \
    X(test_pru_a_refused_record_write_leaves_nothing_behind) \
    X(test_pru_a_claim_before_the_card_is_measured_is_refused) \
    X(test_pru_a_stale_lease_handle_answers_for_nothing) \
    X(test_pru_a_record_that_is_not_the_canonical_rendering_is_refused) \
    X(test_pru_a_claim_the_card_does_not_agree_to_is_refused) \
    X(test_pru_nothing_is_deleted_before_the_journal_has_been_fully_seen) \
    X(test_pru_the_oldest_clip_goes_first_and_a_tie_breaks_on_the_id) \
    X(test_pru_a_refused_intent_deletes_nothing) \
    X(test_pru_a_removal_that_did_not_finish_keeps_its_intent) \
    X(test_pru_full_asks_for_the_safe_close_and_refuses_new_claims) \
    X(test_pru_the_intent_the_pruner_writes_is_the_grammars_own_bytes) \
    X(test_pru_a_run_that_could_not_finish_keeps_its_place) \
    X(test_pru_no_deletion_past_any_intent_boundary) \
    X(test_pru_a_pruned_card_boots_clean) \
    X(test_pru_an_interrupted_prune_converges_on_boot) \
    X(test_pru_the_grant_not_the_card_sets_the_price) \
    X(test_pru_a_delete_the_card_does_not_acknowledge_credits_nothing) \
    X(test_pru_after_a_deletion_the_pass_asks_the_journal_again) \
    X(test_pru_two_events_naming_one_clip_protect_it_once) \
    X(test_pru_a_record_that_is_not_a_record_protects_nothing) \
    X(test_pru_truncated_pin_record_is_refused) \
    X(test_pru_the_walk_parks_its_listing_and_keeps_its_place) \
    X(test_pru_a_claim_past_the_ceiling_leaves_no_record_behind) \
    X(test_pru_the_same_set_is_a_noop_and_another_set_conflicts) \
    X(test_pru_a_lease_is_refused_when_nothing_else_is_freeable) \
    X(test_pru_a_lease_protects_only_while_it_is_live) \
    X(test_pru_page_marks_answer_all_three_sources) \
    X(test_pru_a_removed_card_takes_every_lease_and_claim_with_it) \
    X(test_pru_a_walk_that_ran_out_mid_record_finishes_that_record) \
    X(test_pru_a_fresh_instance_files_no_claim_before_the_walk_ran) \
    X(test_pru_the_books_let_go_of_every_clip_the_card_gave_back) \
    X(test_pru_an_answered_batch_never_becomes_the_whole_card) \
    X(test_pru_two_pin_doors_never_stand_inside_the_pruner_together) \
    X(test_pru_a_pass_and_the_lease_door_never_read_the_pruner_apart) \
    X(test_pru_init_refuses_a_grant_that_cannot_finish_a_deletion) \
    X(test_pru_one_stat_grant_covers_the_whole_call) \
    X(test_pru_a_refresh_folded_into_a_parked_walk_keeps_the_quota) \
    X(test_pru_a_displaced_candidate_is_not_the_whole_card) \
    X(test_pru_a_record_the_card_no_longer_holds_stops_protecting) \
    X(test_pru_set_active_does_not_write_through_a_running_pass) \
    X(test_pru_the_doors_refuse_while_a_pass_is_inside_the_driver) \
    X(test_pru_evicting_a_file_the_card_denies_refuses_the_eviction) \
    X(test_pru_re_initialising_a_pruner_with_a_parked_walk_releases_it) \
    X(test_pru_a_scanner_io_failure_is_a_verdict_not_a_pause) \
    X(test_pru_the_sweep_of_its_own_residue_asks_the_card_for_real) \
    X(test_pru_a_handle_from_a_previous_instance_frees_nothing) \
    X(test_pru_a_line_that_never_ends_refuses_inside_its_grant) \
    X(test_pru_a_repaired_record_reprices_the_clips_it_names) \
    X(test_pru_an_error_reset_shuts_the_quota_door_until_the_walk_answers) \
    X(test_pru_a_card_answered_batch_still_owes_the_unasked_clip) \
    X(test_pru_a_call_crossing_both_phases_pays_for_its_tombstone_stat) \
    X(test_pru_a_scanner_at_its_line_cap_answers_what_the_card_said) \
    X(test_pru_a_listing_the_card_keeps_is_not_forgotten) \
    X(test_pru_a_refused_listing_close_is_answered_not_recorded) \
    X(test_pru_a_lifecycle_door_never_forgets_a_listing_the_card_kept) \
    X(test_pru_a_active_update_just_before_the_delete_stops_the_pass) \
    X(test_pru_a_writer_word_at_the_deletion_boundary_is_answered_not_lost) \
    X(test_pru_a_writer_word_at_the_deletion_boundary_is_never_adopted) \
    X(test_pru_init_of_a_fresh_instance_reads_no_word_it_was_never_given) \
    X(test_pru_a_rebind_to_a_new_card_closes_what_the_old_card_owed) \
    X(test_pru_retiring_one_instance_never_forgets_another_s_debt) \
    X(test_pru_the_selection_floor_records_the_newest_refusal) \
    X(test_pru_a_row_that_aged_out_owes_the_rewalk_that_finds_a_clean_clip) \
    X(test_pru_unpin_releases_the_receipt_not_the_cards_latest_word) \
    X(test_pru_a_damaged_record_can_still_give_its_name_back) \
    X(test_pru_a_lease_and_a_deletion_never_both_happen_to_one_clip) \
    X(test_pru_a_batch_that_freed_bytes_owes_a_walk_before_it_gives_up) \
    X(test_pru_a_second_live_instance_is_refused_and_owes_nothing) \
    X(test_pru_a_second_pruner_never_deletes_what_the_live_one_leased) \
    X(test_pru_a_reader_never_answers_while_a_pass_is_inside) \
    X(test_pru_a_reinit_after_a_parked_listing_owes_no_phantom_debt) \
    X(test_pru_a_lifecycle_call_never_forgets_a_live_lease_or_active_clip) \
    X(test_pru_a_claim_made_before_the_first_capacity_read_refuses_both) \
    X(test_pru_a_copied_instance_is_refused_and_marks_nothing) \
    X(test_pru_a_refused_dir_remove_owes_the_walk_the_batch_answered) \
    X(test_pru_reinitialising_an_older_live_instance_closes_what_it_owed) \
    X(test_pru_a_lifecycle_door_while_a_pass_runs_changes_nothing) \
    X(test_pru_a_lifecycle_close_the_session_cannot_honour_is_not_kept) \
    X(test_pru_a_hostile_listing_pays_for_what_the_card_examined) \
    X(test_po_a_bad_argument_is_answered_before_the_card_is_asked) \
    X(test_po_every_gate_refusal_costs_zero_driver_ops_and_creates_no_file) \
    X(test_po_init_refuses_a_line_cap_it_cannot_honour) \
    X(test_po_a_quiet_card_is_not_reported_as_a_residue) \
    X(test_po_an_orphan_scratch_goes_when_the_journal_stands) \
    X(test_po_residue_without_the_token_touches_nothing) \
    X(test_po_a_token_that_does_not_seal_its_own_bytes_licenses_nothing) \
    X(test_po_the_token_that_describes_both_files_clears_both) \
    X(test_po_a_token_that_disagrees_with_either_file_removes_nothing) \
    X(test_po_the_journal_is_promoted_only_from_a_file_the_token_describes) \
    X(test_po_the_settle_is_metadata_only_and_bounded) \
    X(test_po_a_pass_inside_the_latch_busy_and_a_bad_argument_are_two_answers) \
    X(test_po_a_zero_order_journal_still_buys_its_reserve_row) \
    X(test_po_a_settle_asked_mid_build_leaves_the_act_alone) \
    X(test_po_a_journal_the_act_cannot_stat_arms_nothing) \
    X(test_po_a_commit_park_resumes_the_commit_it_parked_on) \
    X(test_po_a_token_left_behind_a_completed_swap_reconciles) \
    X(test_po_a_token_of_an_unknown_version_licenses_nothing) \
    X(test_po_a_cold_reconcile_prices_its_unlink_before_it_moves_anything) \
    X(test_po_a_cold_unlink_the_grant_refuses_parks_and_lands) \
    X(test_po_a_token_retirement_the_grant_refuses_parks_and_lands) \
    X(test_po_a_scratch_that_vanished_mid_build_restarts_the_act_cleanly) \
    X(test_po_the_act_bills_the_card_s_own_price_not_a_memory) \
    X(test_po_a_line_too_long_to_judge_refuses_as_a_boundary_not_a_fault) \
    X(test_po_a_bad_row_before_a_torn_tail_refuses_instead_of_parking) \
    X(test_po_a_tail_row_at_the_emission_cap_parks_and_lands_next_call) \
    X(test_po_a_refused_intent_flush_or_close_renames_nothing) \
    X(test_po_the_act_drops_every_dead_row_and_rewrites_the_journal) \
    X(test_po_compaction_keeps_a_recovered_clip) \
    X(test_po_a_row_the_card_vouches_for_nothing_refuses_the_whole_rotation) \
    X(test_po_reserve_rows_collapse_to_one_line_and_the_watermark_moves) \
    X(test_po_an_unterminated_final_line_is_a_pause_the_act_never_consumes) \
    X(test_po_the_instance_and_the_report_fit_the_frozen_budgets) \
    X(test_po_the_archive_is_verified_at_the_old_path_before_any_rename) \
    X(test_po_an_incumbent_journal_is_verified_at_its_own_path) \
    X(test_po_a_residue_with_no_journal_and_no_archive_removes_nothing) \
    X(test_po_the_record_denies_the_archive_and_the_archive_stands) \
    X(test_po_a_clip_the_module_holds_claims_for_is_never_dropped) \
    X(test_po_a_refused_flush_or_close_renames_nothing) \
    X(test_po_no_call_boundary_keeps_a_driver_handle_open) \
    X(test_po_the_credit_is_the_card_answer_and_nothing_else) \
    X(test_po_a_row_the_card_takes_back_is_kept) \
    X(test_po_the_kept_rows_are_the_renderers_own_bytes) \
    X(test_po_twelve_rotations_on_one_card_leave_nothing_behind) \
    X(test_po_the_settle_before_the_boot_is_the_order_that_works) \
    X(test_po_a_journal_that_grew_between_calls_is_built_afresh) \
    X(test_po_e1_e2_the_settle_reclaims_nothing_it_did_not_delete) \
    X(test_po_a_pass_pays_no_stat_and_a_refused_stat_publishes_nothing) \
    X(test_po_the_dead_byte_account_is_the_cards_own_sum_across_a_resume) \
    X(test_po_the_byte_figures_move_neither_the_count_nor_the_verdict) \
    X(test_po_the_ruler_on_the_journal_name_counts_only_the_journal) \
    X(test_po_a_non_canonical_record_licenses_nothing) \
    X(test_po_a_thousand_clips_compact_down_and_leave_nothing_behind) \
    X(test_po_a_scratch_that_is_not_what_we_wrote_is_never_promoted) \
    X(test_po_verify_card_fault_preserves_scratch) \
    X(test_po_settle_stat_budget_is_not_a_card_fault) \
    X(test_po_verify_s3_stat_budget_is_not_a_card_fault) \
    X(test_po_a_token_that_never_shrank_the_file_retires_nothing) \
    X(test_po_e1_card_state_boots_cold_through_the_pinned_order) \
    X(test_po_e2_card_state_boots_cold_through_the_pinned_order) \
    X(test_po_e3_card_state_boots_cold_through_the_pinned_order) \
    X(test_po_e4_card_state_boots_cold_through_the_pinned_order) \
    X(test_po_e5_card_state_boots_cold_through_the_pinned_order) \
    X(test_po_e6_card_state_boots_cold_through_the_pinned_order) \
    X(test_po_e6a_card_state_boots_cold_through_the_pinned_order) \
    X(test_po_e6b_card_state_boots_cold_through_the_pinned_order) \
    X(test_po_e7_card_state_boots_cold_through_the_pinned_order) \
    X(test_po_e8_card_state_boots_cold_through_the_pinned_order) \
    X(test_po_e9_card_state_boots_cold_through_the_pinned_order) \
    X(test_po_e10_card_state_boots_cold_through_the_pinned_order) \
    X(test_po_e11_card_state_boots_cold_through_the_pinned_order) \
    SEG_HOST_PRUNER_TAIL(X)
#define SEG_HOST_PRUNER_TAIL(X)
#endif /* ESP_PLATFORM */

/* ---- Stage 1.9 WP-1 clock battery (test_vdog_clock.c) -------------------
 * Every case lives under #ifndef ESP_PLATFORM in its own file (§3.2 M2),
 * so the embedded object of that TU is empty: registering the names there
 * would name forty-eight symbols that do not exist in the binary the 13-
 * suite qualification links. They are HOST registrations only, exactly in
 * the shape SEG_HOST_PRUNER_TEST_LIST already sets. The C++ smoke case is
 * host-registered too: its TU still COMPILES (and contributes zero .bss)
 * on the embedded side, which is what §3.2 asks of a compile smoke.
 */
#ifdef ESP_PLATFORM
#define SEG_HOST_CLOCK_TEST_LIST(X)
#else
void test_clk_a1_init_zeroes_the_instance_except_its_stamp(void);
void test_clk_a2_init_twice_leaves_the_second_inits_policy(void);
void test_clk_a3_the_instance_fits_the_frozen_budget(void);
void test_clk_a4_two_instances_never_alias(void);
void test_clk_b1_null_arguments_refuse_and_write_nothing(void);
void test_clk_b2_init_domain_refusals_leave_the_instance_unmoved(void);
void test_clk_b3_zero_drift_selects_the_fifty_ppm_default(void);
void test_clk_b4_argument_refusals_move_no_counters(void);
void test_clk_c1_a_forward_sample_advances_the_floor(void);
void test_clk_c2_a_regressed_sample_clamps_and_moves_one_counter(void);
void test_clk_c3_a_refused_read_is_a_failure_never_a_clamp(void);
void test_clk_c4_a_thousand_clamps_never_lock_the_clock_out(void);
void test_clk_d1_the_first_accept_anchors_exactly(void);
void test_clk_d2_the_last_accept_wins(void);
void test_clk_d3_non_canonical_text_refuses_minus_158(void);
void test_clk_d4_the_argument_gate_fires_before_any_sample(void);
void test_clk_d5_init_admits_exactly_its_closed_bounds(void);
void test_clk_d6_the_worst_admitted_drift_is_linear(void);
void test_clk_d7_a_backward_accept_widens_and_never_rewrites(void);
void test_clk_d8_the_band_never_narrows_and_three_verdicts_are_made(void);
void test_clk_d9_counters_are_attributable(void);
void test_clk_d9b_the_same_epoch_sntp_then_phone_order_owns_the_source(void);
void test_clk_d10_reinitialising_a_running_instance_is_a_clean_boot(void);
void test_clk_e1_orders_never_reissue_across_reboots_while_unknown(void);
void test_clk_e2_orders_survive_clock_jumps_and_a_reboot(void);
void test_clk_f1_at_the_anchor_the_projection_is_the_instant(void);
void test_clk_f2_unknown_is_answered_and_the_value_outs_stay(void);
void test_clk_f3_drift_grows_the_band_and_never_shifts_utc(void);
void test_clk_f4_the_band_grows_but_stops_at_the_cap(void);
void test_clk_f5_a_projection_past_the_calendar_walls_refuses(void);
void test_clk_f6_render_parse_round_trip_on_eight_vectors(void);
void test_clk_f7_the_renderer_refuses_overflow_and_writes_nothing(void);
void test_clk_f8_the_clock_family_is_exactly_two_codes(void);
void test_clk_g1_the_writer_publishes_what_the_hook_answered(void);
void test_clk_g2_fifty_hook_calls_leave_the_clock_byte_identical(void);
void test_clk_g3_the_hook_is_pure_and_never_samples_the_clock(void);
void test_clk_g4_a_writer_without_a_hook_never_reuses_a_stale_pair(void);
void test_clk_h1_overlapping_bands_are_no_cutover(void);
void test_clk_h2_the_source_gate_is_answered_first(void);
void test_clk_h3_the_band_boundary_is_exact_to_the_millisecond(void);
void test_clk_h4_a_grown_band_is_unc_and_a_pre_anchor_start_is_signed(void);
void test_clk_h5_a_refused_ask_writes_no_reason_and_moves_nothing(void);
void test_clk_h6_the_ask_is_read_only_and_the_verdict_travels(void);
void test_clk_h7_a_wrapped_boot_pair_refuses_instead_of_judging(void);
void test_clk_i1_an_unanchored_boot_records_clip_after_clip(void);
void test_clk_i2_progression_crosses_the_leap_day_and_the_year_wall(void);
void test_clk_i3_a_pre_anchor_projection_is_signed_and_symmetric(void);
void test_clk_i4_the_sub_millisecond_floor_is_pinned_both_ways(void);
void test_clk_i5_the_calendar_walls_are_the_exact_millisecond(void);
void test_clk_cpp_smoke_links_the_clock_surface_for_c(void);
#define SEG_HOST_CLOCK_TEST_LIST(X) \
    X(test_clk_a1_init_zeroes_the_instance_except_its_stamp) \
    X(test_clk_a2_init_twice_leaves_the_second_inits_policy) \
    X(test_clk_a3_the_instance_fits_the_frozen_budget) \
    X(test_clk_a4_two_instances_never_alias) \
    X(test_clk_b1_null_arguments_refuse_and_write_nothing) \
    X(test_clk_b2_init_domain_refusals_leave_the_instance_unmoved) \
    X(test_clk_b3_zero_drift_selects_the_fifty_ppm_default) \
    X(test_clk_b4_argument_refusals_move_no_counters) \
    X(test_clk_c1_a_forward_sample_advances_the_floor) \
    X(test_clk_c2_a_regressed_sample_clamps_and_moves_one_counter) \
    X(test_clk_c3_a_refused_read_is_a_failure_never_a_clamp) \
    X(test_clk_c4_a_thousand_clamps_never_lock_the_clock_out) \
    X(test_clk_d1_the_first_accept_anchors_exactly) \
    X(test_clk_d2_the_last_accept_wins) \
    X(test_clk_d3_non_canonical_text_refuses_minus_158) \
    X(test_clk_d4_the_argument_gate_fires_before_any_sample) \
    X(test_clk_d5_init_admits_exactly_its_closed_bounds) \
    X(test_clk_d6_the_worst_admitted_drift_is_linear) \
    X(test_clk_d7_a_backward_accept_widens_and_never_rewrites) \
    X(test_clk_d8_the_band_never_narrows_and_three_verdicts_are_made) \
    X(test_clk_d9_counters_are_attributable) \
    X(test_clk_d9b_the_same_epoch_sntp_then_phone_order_owns_the_source) \
    X(test_clk_d10_reinitialising_a_running_instance_is_a_clean_boot) \
    X(test_clk_e1_orders_never_reissue_across_reboots_while_unknown) \
    X(test_clk_e2_orders_survive_clock_jumps_and_a_reboot) \
    X(test_clk_f1_at_the_anchor_the_projection_is_the_instant) \
    X(test_clk_f2_unknown_is_answered_and_the_value_outs_stay) \
    X(test_clk_f3_drift_grows_the_band_and_never_shifts_utc) \
    X(test_clk_f4_the_band_grows_but_stops_at_the_cap) \
    X(test_clk_f5_a_projection_past_the_calendar_walls_refuses) \
    X(test_clk_f6_render_parse_round_trip_on_eight_vectors) \
    X(test_clk_f7_the_renderer_refuses_overflow_and_writes_nothing) \
    X(test_clk_f8_the_clock_family_is_exactly_two_codes) \
    X(test_clk_g1_the_writer_publishes_what_the_hook_answered) \
    X(test_clk_g2_fifty_hook_calls_leave_the_clock_byte_identical) \
    X(test_clk_g3_the_hook_is_pure_and_never_samples_the_clock) \
    X(test_clk_g4_a_writer_without_a_hook_never_reuses_a_stale_pair) \
    X(test_clk_h1_overlapping_bands_are_no_cutover) \
    X(test_clk_h2_the_source_gate_is_answered_first) \
    X(test_clk_h3_the_band_boundary_is_exact_to_the_millisecond) \
    X(test_clk_h4_a_grown_band_is_unc_and_a_pre_anchor_start_is_signed) \
    X(test_clk_h5_a_refused_ask_writes_no_reason_and_moves_nothing) \
    X(test_clk_h6_the_ask_is_read_only_and_the_verdict_travels) \
    X(test_clk_h7_a_wrapped_boot_pair_refuses_instead_of_judging) \
    X(test_clk_i1_an_unanchored_boot_records_clip_after_clip) \
    X(test_clk_i2_progression_crosses_the_leap_day_and_the_year_wall) \
    X(test_clk_i3_a_pre_anchor_projection_is_signed_and_symmetric) \
    X(test_clk_i4_the_sub_millisecond_floor_is_pinned_both_ways) \
    X(test_clk_i5_the_calendar_walls_are_the_exact_millisecond) \
    X(test_clk_cpp_smoke_links_the_clock_surface_for_c) \
    SEG_HOST_CLOCK_TAIL(X)
#define SEG_HOST_CLOCK_TAIL(X)
#endif /* ESP_PLATFORM */

/* ---- Stage 1.9 WP-2 settings battery (test_vdog_settings.c) ----------
 * Same law as the clock block above (§3.2 M2): every case is
 * #ifndef ESP_PLATFORM in its own TU, so the embedded object is empty
 * and these are HOST registrations only - including the C++ smoke case,
 * whose TU compiles (zero .bss) on the embedded side.
 */
#ifdef ESP_PLATFORM
#define SEG_HOST_SETTINGS_TEST_LIST(X)
#else
void test_set_j1_valid_act_loads_exact_and_pays_zero_writes(void);
void test_set_j2_virgin_load_is_empty_defaults_and_zero_writes(void);
void test_set_j3_licensed_stg_outranks_a_corrupt_act(void);
void test_set_j4_unlicensed_corrupt_act_is_damage_never_erased(void);
void test_set_j5_one_flipped_char_breaks_the_licence(void);
void test_set_j6_schema_ahead_refuses_queries_and_writes(void);
void test_set_j7_explicit_old_schema_reaches_the_migration_door(void);
void test_set_j8_valid_act_residue_goes_with_one_trailing_commit(void);
void test_set_j9_refused_cleanup_fails_closed_never_serves(void);
void test_set_j10_transport_refusal_on_act_is_backend(void);
void test_set_k1_default_doc_round_trips_the_fixed_golden(void);
void test_set_k2_escaping_both_ways_and_zero_u_decoding(void);
void test_set_k3_hostile_docs_are_damage_without_mutation(void);
void test_set_k4_numbers_are_canonical_decimal_only(void);
void test_set_l1_numeric_extremes_and_id_lengths(void);
void test_set_l2_ssid_and_password_spans(void);
void test_set_l3_quality_uint32_end_to_end(void);
void test_set_l5_password_pairing_refusals(void);
void test_set_l6_mode_switches_preserve_the_credential(void);
void test_set_l7_identity_ref_charset_one_door_roundtrips(void);
void test_set_l8_unselected_hostile_buffers_are_never_read(void);
void test_set_l9_the_loader_admits_no_byte_the_writer_cannot_emit(void);
void test_set_m1_each_counter_moves_only_under_its_pose(void);
void test_set_m2_the_internal_codec_is_not_a_secret_read(void);
void test_set_n1_a_store_is_durable_without_any_commit_success(void);
void test_set_n2_crash_after_each_act_freezes_a_legal_prefix(void);
void test_set_n2b_a_rollback_the_card_refuses_converges_next_boot(void);
void test_set_n3_full_refusal_maps_and_rolls_back_commit_refusal_does_not(void);
void test_set_n4_a_damage_verdict_pays_its_exact_read_census(void);
void test_set_n5_half_vtable_is_invalid_arg_never_unsupported(void);
void test_set_n6_the_answer_mapping_is_face_by_face(void);
void test_set_n7_every_face_asks_the_one_namespace(void);
void test_set_o1_v0_migrates_once_through_the_nine_acts(void);
void test_set_o2_invalid_v0_is_damage_not_repair(void);
void test_set_o3_explicit_sv_zero_mutates_nothing(void);
void test_set_o4_schema_ahead_erases_nothing(void);
void test_set_o5_a_migration_the_card_refuses_to_keep_is_backend(void);
void test_set_p1_stale_expected_revision_re_syncs_without_writes(void);
void test_set_p1b_the_retry_builds_on_the_durable_record(void);
void test_set_p1c_a_vanished_act_beside_provisioned_ram_is_damage(void);
void test_set_p1d_the_durable_schema_refuses_before_any_act(void);
void test_set_p2_the_nine_acts_run_in_the_one_legal_order(void);
void test_set_p3_refused_updates_leave_the_bytes_byte_identical(void);
void test_set_p4_update_before_a_successful_load_refuses(void);
void test_set_p5_unselected_members_keep_their_bytes(void);
void test_set_p6_null_arguments_refuse_without_touching_the_backend(void);
void test_set_p7_revision_exhaustion_refuses_before_any_op(void);
void test_set_q1_render_carries_the_credential_view_does_not(void);
void test_set_q2_password_face_exact_bytes_and_buffer_rules(void);
void test_set_q3_failed_render_touches_nothing_and_counts_nothing(void);
void test_set_q4_clear_password_removes_the_durable_member(void);
void test_set_r1_view_requires_load_and_projects_every_member(void);
void test_set_r2_one_refused_act_fails_the_whole_apply_with_rollback(void);
void test_set_r6_every_settings_code_is_its_literal(void);
void test_set_r7_undersized_buffers_answer_minus_two_untouched(void);
void test_set_s1_first_store_refused_owes_no_rollback(void);
void test_set_s2_commit_after_act_1_refuses_and_rolls_back(void);
void test_set_s3_commit_after_act_3_refuses_with_the_same_shape(void);
void test_set_s4_tail_erase_ck_refusal_reports_and_converges(void);
void test_set_s5_tail_erase_stg_refusal_leaves_lone_ck(void);
void test_set_s6_trailing_commit_refusal_is_already_final(void);
void test_set_s7_crash_after_act_5_adopts_the_new_act_not_residue(void);
void test_set_s8_crash_mid_adoption_stays_adopted_once(void);
void test_set_u1_a_hundred_corrections_change_no_manifest_byte(void);
void test_set_v1_a_profile_change_rolls_the_segment_forward(void);
void test_set_v2_the_drain_empties_the_queue_and_peeks_stably(void);
void test_set_v4_a_spent_seq_space_rotates_the_boot_id(void);
void test_set_w1_the_helper_judges_exactly_the_four_numerics(void);
void test_set_w2_a_stale_artifact_never_certifies_the_new_profile(void);
void test_set_w3_settings_metadata_never_moves_the_verdict(void);
void test_set_cpp_smoke_links_the_settings_surface_for_c(void);
#define SEG_HOST_SETTINGS_TEST_LIST(X) \
    X(test_set_j1_valid_act_loads_exact_and_pays_zero_writes) \
    X(test_set_j2_virgin_load_is_empty_defaults_and_zero_writes) \
    X(test_set_j3_licensed_stg_outranks_a_corrupt_act) \
    X(test_set_j4_unlicensed_corrupt_act_is_damage_never_erased) \
    X(test_set_j5_one_flipped_char_breaks_the_licence) \
    X(test_set_j6_schema_ahead_refuses_queries_and_writes) \
    X(test_set_j7_explicit_old_schema_reaches_the_migration_door) \
    X(test_set_j8_valid_act_residue_goes_with_one_trailing_commit) \
    X(test_set_j9_refused_cleanup_fails_closed_never_serves) \
    X(test_set_j10_transport_refusal_on_act_is_backend) \
    X(test_set_k1_default_doc_round_trips_the_fixed_golden) \
    X(test_set_k2_escaping_both_ways_and_zero_u_decoding) \
    X(test_set_k3_hostile_docs_are_damage_without_mutation) \
    X(test_set_k4_numbers_are_canonical_decimal_only) \
    X(test_set_l1_numeric_extremes_and_id_lengths) \
    X(test_set_l2_ssid_and_password_spans) \
    X(test_set_l3_quality_uint32_end_to_end) \
    X(test_set_l5_password_pairing_refusals) \
    X(test_set_l6_mode_switches_preserve_the_credential) \
    X(test_set_l7_identity_ref_charset_one_door_roundtrips) \
    X(test_set_l8_unselected_hostile_buffers_are_never_read) \
    X(test_set_l9_the_loader_admits_no_byte_the_writer_cannot_emit) \
    X(test_set_m1_each_counter_moves_only_under_its_pose) \
    X(test_set_m2_the_internal_codec_is_not_a_secret_read) \
    X(test_set_n1_a_store_is_durable_without_any_commit_success) \
    X(test_set_n2_crash_after_each_act_freezes_a_legal_prefix) \
    X(test_set_n2b_a_rollback_the_card_refuses_converges_next_boot) \
    X(test_set_n3_full_refusal_maps_and_rolls_back_commit_refusal_does_not) \
    X(test_set_n4_a_damage_verdict_pays_its_exact_read_census) \
    X(test_set_n5_half_vtable_is_invalid_arg_never_unsupported) \
    X(test_set_n6_the_answer_mapping_is_face_by_face) \
    X(test_set_n7_every_face_asks_the_one_namespace) \
    X(test_set_o1_v0_migrates_once_through_the_nine_acts) \
    X(test_set_o2_invalid_v0_is_damage_not_repair) \
    X(test_set_o3_explicit_sv_zero_mutates_nothing) \
    X(test_set_o4_schema_ahead_erases_nothing) \
    X(test_set_o5_a_migration_the_card_refuses_to_keep_is_backend) \
    X(test_set_p1_stale_expected_revision_re_syncs_without_writes) \
    X(test_set_p1b_the_retry_builds_on_the_durable_record) \
    X(test_set_p1c_a_vanished_act_beside_provisioned_ram_is_damage) \
    X(test_set_p1d_the_durable_schema_refuses_before_any_act) \
    X(test_set_p2_the_nine_acts_run_in_the_one_legal_order) \
    X(test_set_p3_refused_updates_leave_the_bytes_byte_identical) \
    X(test_set_p4_update_before_a_successful_load_refuses) \
    X(test_set_p5_unselected_members_keep_their_bytes) \
    X(test_set_p6_null_arguments_refuse_without_touching_the_backend) \
    X(test_set_p7_revision_exhaustion_refuses_before_any_op) \
    X(test_set_q1_render_carries_the_credential_view_does_not) \
    X(test_set_q2_password_face_exact_bytes_and_buffer_rules) \
    X(test_set_q3_failed_render_touches_nothing_and_counts_nothing) \
    X(test_set_q4_clear_password_removes_the_durable_member) \
    X(test_set_r1_view_requires_load_and_projects_every_member) \
    X(test_set_r2_one_refused_act_fails_the_whole_apply_with_rollback) \
    X(test_set_r6_every_settings_code_is_its_literal) \
    X(test_set_r7_undersized_buffers_answer_minus_two_untouched) \
    X(test_set_s1_first_store_refused_owes_no_rollback) \
    X(test_set_s2_commit_after_act_1_refuses_and_rolls_back) \
    X(test_set_s3_commit_after_act_3_refuses_with_the_same_shape) \
    X(test_set_s4_tail_erase_ck_refusal_reports_and_converges) \
    X(test_set_s5_tail_erase_stg_refusal_leaves_lone_ck) \
    X(test_set_s6_trailing_commit_refusal_is_already_final) \
    X(test_set_s7_crash_after_act_5_adopts_the_new_act_not_residue) \
    X(test_set_s8_crash_mid_adoption_stays_adopted_once) \
    X(test_set_u1_a_hundred_corrections_change_no_manifest_byte) \
    X(test_set_v1_a_profile_change_rolls_the_segment_forward) \
    X(test_set_v2_the_drain_empties_the_queue_and_peeks_stably) \
    X(test_set_v4_a_spent_seq_space_rotates_the_boot_id) \
    X(test_set_w1_the_helper_judges_exactly_the_four_numerics) \
    X(test_set_w2_a_stale_artifact_never_certifies_the_new_profile) \
    X(test_set_w3_settings_metadata_never_moves_the_verdict) \
    X(test_set_cpp_smoke_links_the_settings_surface_for_c)
#endif /* ESP_PLATFORM */

#ifdef ESP_PLATFORM
#define SEG_HOST_RECORDER_TEST_LIST(X)
#else
void test_rec_a1_sizes_pinned(void);
void test_rec_a2_init_refusals(void);
void test_rec_b1_drop_newest_preserves_queue(void);
void test_rec_b2_tie_drop_keeps_anchor(void);
void test_rec_b3_invalid_released_in_step(void);
void test_rec_c1_normal_release_once(void);
void test_rec_c2_drop_on_flush_release_once(void);
void test_rec_c3_storage_error_release_once(void);
void test_rec_a01_first_frame_publish_failure_rebegins(void);
void test_rec_a01_first_frame_publish_failure_faults_when_rebegin_refused(void);
void test_rec_c4_forged_release_refused(void);
void test_rec_c5_empty_pop(void);
void test_rec_d1_producer_invariant(void);
void test_rec_d2_writer_invariant(void);
void test_rec_d3_invariant_across_faults(void);
void test_rec_d4_mutant_skipped_release(void);
void test_rec_d5_dropped_on_shutdown(void);
void test_rec_e1_cut_drains_final_q(void);
void test_rec_e2_drain_failure_retains(void);
void test_rec_e3_final_q_drop_oldest_counted(void);
void test_rec_f1_slow_op_counted_ok(void);
void test_rec_f2_timeout_streak_fault_close(void);
void test_rec_f3_unpersisted_breach(void);
void test_rec_f4_stall_producer_drops_bounded(void);
void test_rec_g1_acquire_failure_no_release(void);
void test_rec_g2_sd_no_mem_released(void);
void test_rec_h1_removal_aborts_clean(void);
void test_rec_h2_reinsertion_distinct_clip(void);
void test_rec_h3_unsupported_no_format(void);
void test_rec_i1_ten_cycles_clean(void);
void test_rec_i2_cam_recovery_bounded(void);
void test_rec_i3_storage_fault_sticky(void);
void test_rec_j1_shutdown_producer_active(void);
void test_rec_j2_shutdown_writer_stalled(void);
void test_rec_j3_low_power_close(void);
void test_rec_j4_uncalibrated_no_low_power(void);
void test_rec_k1_boot_step_order(void);
void test_rec_k2_boot_failure_snapshot_readable(void);
void test_rec_k3_headroom_full_retry(void);
void test_rec_k4_cam_start_after_recording(void);
void test_rec_l1_probe_sample_honest(void);
void test_rec_l2_stall_fields_mirror_sd(void);
void test_rec_l3_stack_hwm_from_probe(void);
void test_rec_l5_snapshot_refusals(void);
void test_rec_r1_no_headroom_cut1_invariant(void);
void test_rec_r2_sync_error_cut1_retained(void);
void test_rec_r3_pending_drain_retry_no_cut(void);
void test_rec_r4_idle_sync_deadline(void);
void test_rec_r5_multi_epoch_invariant(void);
void test_rec_r6_lock_balance(void);
void test_rec_r7_card_removed_probe_order(void);
void test_rec_q1_pending_deltas_frozen_at_cutover(void);
void test_rec_q2_non_active_segment_does_not_pop(void);
void test_rec_q3_rebegin_after_pruner_ok(void);
void test_rec_q4_append_state_error_accounted(void);
void test_rec_z1_pending_release_timeout_then_retry(void);
void test_rec_z2_cut_metrics_timeout_boundary_frozen(void);
void test_rec_z3_idle_sync_retryable_then_fault_closed(void);
void test_rec_z4_pending_ring_two_cuts_distinct_budget(void);
void test_rec_w1_pending_release_outcome_deferred(void);
void test_rec_w2_double_publication_both_enqueued(void);
void test_rec_v1_rebase_capture_epoch(void);
void test_rec_v2_idle_sync_fault_close_freezes_boundary(void);
void test_rec_v3_shared_publication_budget(void);
void test_rec_x2_carry_accumulates_across_rebases(void);
void test_rec_y3_shared_consume_capture_drops(void);
void test_rec_r8_clean_retained_stop_folds(void);
void test_rec_r9_writer_drop_ts_stop_folds(void);
void test_rec_r9_writer_drop_size_stop_folds(void);
void test_rec_r9_writer_drop_malformed_stop_folds(void);
extern int vdog_recorder_cpp_smoke(void);
void test_rec_cpp_smoke(void);
#define SEG_HOST_RECORDER_TEST_LIST(X) \
    X(test_rec_a1_sizes_pinned) \
    X(test_rec_a2_init_refusals) \
    X(test_rec_b1_drop_newest_preserves_queue) \
    X(test_rec_b2_tie_drop_keeps_anchor) \
    X(test_rec_b3_invalid_released_in_step) \
    X(test_rec_c1_normal_release_once) \
    X(test_rec_c2_drop_on_flush_release_once) \
    X(test_rec_c3_storage_error_release_once) \
    X(test_rec_a01_first_frame_publish_failure_rebegins) \
    X(test_rec_a01_first_frame_publish_failure_faults_when_rebegin_refused) \
    X(test_rec_c4_forged_release_refused) \
    X(test_rec_c5_empty_pop) \
    X(test_rec_d1_producer_invariant) \
    X(test_rec_d2_writer_invariant) \
    X(test_rec_d3_invariant_across_faults) \
    X(test_rec_d4_mutant_skipped_release) \
    X(test_rec_d5_dropped_on_shutdown) \
    X(test_rec_e1_cut_drains_final_q) \
    X(test_rec_e2_drain_failure_retains) \
    X(test_rec_e3_final_q_drop_oldest_counted) \
    X(test_rec_f1_slow_op_counted_ok) \
    X(test_rec_f2_timeout_streak_fault_close) \
    X(test_rec_f3_unpersisted_breach) \
    X(test_rec_f4_stall_producer_drops_bounded) \
    X(test_rec_g1_acquire_failure_no_release) \
    X(test_rec_g2_sd_no_mem_released) \
    X(test_rec_h1_removal_aborts_clean) \
    X(test_rec_h2_reinsertion_distinct_clip) \
    X(test_rec_h3_unsupported_no_format) \
    X(test_rec_i1_ten_cycles_clean) \
    X(test_rec_i2_cam_recovery_bounded) \
    X(test_rec_i3_storage_fault_sticky) \
    X(test_rec_j1_shutdown_producer_active) \
    X(test_rec_j2_shutdown_writer_stalled) \
    X(test_rec_j3_low_power_close) \
    X(test_rec_j4_uncalibrated_no_low_power) \
    X(test_rec_k1_boot_step_order) \
    X(test_rec_k2_boot_failure_snapshot_readable) \
    X(test_rec_k3_headroom_full_retry) \
    X(test_rec_k4_cam_start_after_recording) \
    X(test_rec_l1_probe_sample_honest) \
    X(test_rec_l2_stall_fields_mirror_sd) \
    X(test_rec_l3_stack_hwm_from_probe) \
    X(test_rec_l5_snapshot_refusals) \
    X(test_rec_r1_no_headroom_cut1_invariant) \
    X(test_rec_r2_sync_error_cut1_retained) \
    X(test_rec_r3_pending_drain_retry_no_cut) \
    X(test_rec_r4_idle_sync_deadline) \
    X(test_rec_r5_multi_epoch_invariant) \
    X(test_rec_r6_lock_balance) \
    X(test_rec_r7_card_removed_probe_order) \
    X(test_rec_q1_pending_deltas_frozen_at_cutover) \
    X(test_rec_q2_non_active_segment_does_not_pop) \
    X(test_rec_q3_rebegin_after_pruner_ok) \
    X(test_rec_q4_append_state_error_accounted) \
    X(test_rec_z1_pending_release_timeout_then_retry) \
    X(test_rec_z2_cut_metrics_timeout_boundary_frozen) \
    X(test_rec_z3_idle_sync_retryable_then_fault_closed) \
    X(test_rec_z4_pending_ring_two_cuts_distinct_budget) \
    X(test_rec_w1_pending_release_outcome_deferred) \
    X(test_rec_w2_double_publication_both_enqueued) \
    X(test_rec_v1_rebase_capture_epoch) \
    X(test_rec_v2_idle_sync_fault_close_freezes_boundary) \
    X(test_rec_v3_shared_publication_budget) \
    X(test_rec_x2_carry_accumulates_across_rebases) \
    X(test_rec_y3_shared_consume_capture_drops) \
    X(test_rec_r8_clean_retained_stop_folds) \
    X(test_rec_r9_writer_drop_ts_stop_folds) \
    X(test_rec_r9_writer_drop_size_stop_folds) \
    X(test_rec_r9_writer_drop_malformed_stop_folds) \
    X(test_rec_cpp_smoke) \
    SEG_HOST_RECORDER_TAIL(X)
#define SEG_HOST_RECORDER_TAIL(X)
#endif /* ESP_PLATFORM */

#ifdef ESP_PLATFORM
#define SEG_HOST_E2E_TEST_LIST(X)
#else
void test_e2e_x01_one_tree_capture_segment_drain_agrees(void);
void test_e2e_x02_power_loss_salvage_recovers_valid_prefix(void);
void test_e2e_x03_salvage_boot_idempotent_replay(void);
void test_e2e_x04_settings_profile_flows_into_manifest(void);
void test_e2e_x05_caller_cutover_ask_closes_clock_change(void);
void test_e2e_x06_clock_unknown_manifest_has_no_fabricated_utc(void);
void test_e2e_x07_pruner_evicts_oldest_keeps_active(void);
void test_e2e_x08_no_evictable_refuses_segment_begin(void);
void test_e2e_x09_pump_cut_drains_real_catalog_once(void);
void test_e2e_x10_pump_no_headroom_pruner_run_resumes(void);
void test_e2e_x11_card_removed_aborts_and_invalidates_leases(void);
void test_e2e_x12_five_start_stop_cycles_one_tree(void);
void test_e2e_x13_golden_fixture_byte_exact(void);
#define SEG_HOST_E2E_TEST_LIST(X) \
    X(test_e2e_x01_one_tree_capture_segment_drain_agrees) \
    X(test_e2e_x02_power_loss_salvage_recovers_valid_prefix) \
    X(test_e2e_x03_salvage_boot_idempotent_replay) \
    X(test_e2e_x04_settings_profile_flows_into_manifest) \
    X(test_e2e_x05_caller_cutover_ask_closes_clock_change) \
    X(test_e2e_x06_clock_unknown_manifest_has_no_fabricated_utc) \
    X(test_e2e_x07_pruner_evicts_oldest_keeps_active) \
    X(test_e2e_x08_no_evictable_refuses_segment_begin) \
    X(test_e2e_x09_pump_cut_drains_real_catalog_once) \
    X(test_e2e_x10_pump_no_headroom_pruner_run_resumes) \
    X(test_e2e_x11_card_removed_aborts_and_invalidates_leases) \
    X(test_e2e_x12_five_start_stop_cycles_one_tree) \
    X(test_e2e_x13_golden_fixture_byte_exact)
#endif /* ESP_PLATFORM */

#ifdef ESP_PLATFORM
#define SEG_HOST_SUPERVISOR_TEST_LIST(X)
#else
void test_sup_a1_init_zeroes_the_instance_except_its_stamp(void);
void test_sup_a2_init_twice_leaves_the_second_inits_policy(void);
void test_sup_a3_the_instance_fits_the_frozen_budget(void);
void test_sup_a4_null_hook_in_any_slot_refuses_config(void);
void test_sup_a5_bad_retry_bounds_refuse_config(void);
void test_sup_b1_happy_path_boot_order_is_pinned(void);
void test_sup_b2_settle_precedes_salvage(void);
void test_sup_b3_settings_failure_stops_boot(void);
void test_sup_b4_clock_failure_stops_boot(void);
void test_sup_b5_entropy_exhaustion_latches_boot_id(void);
void test_sup_b6_entropy_error_or_all_zero_refuses(void);
void test_sup_b7_salvage_budget_resumes(void);
void test_sup_b8_salvage_refusal_is_recovery_required(void);
void test_sup_b9_salvage_pass_exhaustion_latches(void);
void test_boot_a02_more_than_4096_entries_reaches_salvage(void);
void test_boot_a03_unlicensed_old_routes_to_salvage(void);
void test_boot_a05_licensed_settle_multi_grant(void);
void test_sup_x1_salvage_pass_per_writer_feed(void);
void test_sup_x2_catalog_scan_incomplete_routes_to_salvage(void);
void test_sup_x3_catalog_hard_error_still_latches(void);
void test_sup_x4_settle_state_routes_to_salvage_once(void);
void test_sup_x5_settle_state_after_salvage_latches(void);
void test_sup_x6_settle_budget_parks_and_resumes(void);
void test_sup_x7_settle_budget_ceiling_latches(void);
void test_sup_b10_cam_exhaustion_and_tick_recovery(void);
void test_sup_b11_no_headroom_maps_to_storage_full(void);
void test_sup_b12_tick_before_deadline_does_no_work(void);
void test_sup_b13_sd_mount_truthful_split(void);
void test_sup_b14_settings_codes_never_minus_162(void);
void test_sup_b15_ten_cold_boots_distinct_ids(void);
void test_sup_c1_snapshot_before_settings_load(void);
void test_sup_c2_persisted_flag_is_truthful(void);
void test_sup_c3_unmounted_storage_is_null(void);
void test_sup_c4_measured_zero_free_is_zero(void);
void test_sup_c5_unknown_utc_keeps_clock_known_zero(void);
void test_sup_c6_clip_id_only_when_recording(void);
void test_sup_c7_fault_code_none_when_healthy(void);
void test_sup_d1_shutdown_close_and_bounded_drain(void);
void test_sup_d2_drain_failure_latches_fault(void);
void test_sup_d3_shutdown_empty_queue_is_clean(void);
void test_sup_d4_double_shutdown_idempotent(void);
void test_sup_d5_low_power_close_sets_fault_code(void);
void test_sup_d6_shutdown_non_recording_skips_close(void);
void test_sup_d7_request_fault_latches_and_readable(void);
void test_sup_d8_card_pull_and_reinsertion(void);
void test_sup_d9_storage_full_auto_resume(void);
void test_sup_e1_radio_enable_keeps_recording(void);
void test_sup_e2_radio_events_call_no_segment_hooks(void);
void test_sup_e3_radio_refusal_maps_minus_177(void);
void test_sup_e4_radio_off_by_default(void);
void test_sup_f8_power_sample_only_on_cadence(void);
void test_sup_g1_absent_power_yields_null_status(void);
void test_sup_g2_power_refusal_does_not_fake(void);
void test_sup_r1_no_evictable_fault_closes_writer(void);
void test_sup_r1_sd_io_fault_aborts_writer(void);
void test_sup_r1_cam_fault_closes_writer(void);
void test_sup_r1_failed_close_keeps_ownership_for_shutdown(void);
void test_sup_r1_shutdown_drains_inactive_mounted_queue(void);
void test_sup_r1_storage_full_defers_only_no_headroom(void);
void test_sup_r1_storage_full_propagates_other_failures(void);
void test_sup_r1_segment_init_failure_is_boot_init(void);
void test_sup_r1_repeat_boot_respects_deadline(void);
void test_sup_r1_early_card_handlers_are_refused(void);
void test_sup_r1_power_cache_and_snapshot_never_samples(void);
void test_sup_r1_low_power_close_and_drain(void);
void test_sup_r1_power_sampled_in_fault_state(void);
void test_sup_r2_cam_recovery_resumes_at_begin_when_initialized(void);
void test_sup_r2_cam_recovery_real_segment_preserves_queue(void);
void test_sup_r2_card_insert_after_failed_close_aborts_first(void);
void test_sup_r2_card_insert_after_failed_abort_refuses_until_released(void);
void test_sup_r2_shutdown_close_failure_clears_recording(void);
void test_sup_r2_shutdown_drain_failure_clears_recording(void);
void test_sup_r2_terminal_shutdown_absorbs_late_card_events(void);
void test_sup_r2_terminal_low_power_shutdown_absorbs_events(void);
void test_sup_r3_late_cam_fault_after_normal_shutdown_absorbed(void);
void test_sup_r3_late_cam_fault_after_low_power_shutdown_absorbed(void);
void test_sup_r3_cam_fault_while_no_card_stays_unmounted(void);
void test_sup_r3_same_card_reinsert_real_segment_distinct_clip(void);
void test_sup_r4_boot_id_09_rotates_to_0a(void);
void test_sup_r4_boot_id_19_rotates_to_1a(void);
void test_sup_r4_boot_id_0f_rotates_to_10(void);
void test_sup_r4_boot_id_all_f_exhaustion_refuses_reinit(void);
void test_sup_r4_reinsert_cam_failure_runs_step10(void);
void test_sup_r4_reinsert_failed_step10_blocks_cam_recovery(void);
void test_sup_r4_no_evictable_before_step10_refused(void);
void test_sup_r5_storage_fault_preserved_cam_init(void);
void test_sup_r5_storage_fault_preserved_no_evictable(void);
void test_sup_r5_storage_fault_shutdown_drains_queue(void);
void test_pow_f1_absent_stays_absent(void);
void test_pow_f2_mv_domain_refused(void);
void test_pow_f3_external_is_supply_only(void);
void test_pow_f4_uncalibrated_never_low(void);
void test_pow_f5_calibrated_at_threshold(void);
void test_pow_f6_no_percent_surface(void);
void test_pow_f7_calibrated_without_mv_not_low(void);
void test_ind_h1_every_state_has_distinct_pattern(void);
void test_ind_h2_unpersisted_recording_is_off(void);
void test_ind_h3_update_recomputes_each_tick(void);
void test_ind_h4_begin_refusal_suppresses(void);
void test_ind_h5_sd_owned_pad_suppresses_write(void);
void test_ind_h6_no_direct_acquire_led(void);
void test_ind_h7_bracket_is_per_write(void);
void test_ind_i1_bounce_yields_no_event(void);
void test_ind_i2_short_press_on_release(void);
void test_ind_i3_long_press_once(void);
void test_ind_i4_no_pin_claim(void);
void test_ind_i5_release_after_long_is_release(void);
void test_ind_i6_invalid_config_and_non_monotonic(void);
void test_ind_r1_fault_five_waveform(void);
void test_ind_r1_shutdown_pulse_is_finite_and_off_writes(void);
void test_ind_r1_distinct_counts_and_cadences(void);
void test_ind_r1_interrupted_press_candidate_resets(void);
void test_ind_r1_interrupted_release_candidate_resets(void);
void test_ind_r2_sparse_release_below_long_is_short(void);
void test_ind_r2_sparse_release_at_long_is_long(void);
void test_ind_r2_sparse_release_above_long_is_long(void);
void test_diag_j1_format_contains_only_safe_fields(void);
void test_diag_j2_bad_hex_id_refuses_untouched(void);
void test_diag_j3_invalid_enum_refuses_minus_175(void);
void test_diag_j4_over_uint53_refuses_minus_175(void);
void test_diag_j5_undersized_buffer_untouched(void);
void test_diag_j6_no_secret_api_surface(void);
void test_diag_j7_unknown_error_name(void);
void test_diag_k1_metrics_are_eighty_bytes(void);
void test_diag_k2_named_events_only(void);
void test_diag_r1_boot_init_renders(void);
extern int vdog_supervisor_cpp_smoke(void);
extern int vdog_power_cpp_smoke(void);
extern int vdog_indication_cpp_smoke(void);
extern int vdog_diag_cpp_smoke(void);
void test_sup_cpp_smoke(void);
void test_pow_cpp_smoke(void);
void test_ind_cpp_smoke(void);
void test_diag_cpp_smoke(void);
#define SEG_HOST_SUPERVISOR_TEST_LIST(X) \
    X(test_sup_a1_init_zeroes_the_instance_except_its_stamp) \
    X(test_sup_a2_init_twice_leaves_the_second_inits_policy) \
    X(test_sup_a3_the_instance_fits_the_frozen_budget) \
    X(test_sup_a4_null_hook_in_any_slot_refuses_config) \
    X(test_sup_a5_bad_retry_bounds_refuse_config) \
    X(test_sup_b1_happy_path_boot_order_is_pinned) \
    X(test_sup_b2_settle_precedes_salvage) \
    X(test_sup_b3_settings_failure_stops_boot) \
    X(test_sup_b4_clock_failure_stops_boot) \
    X(test_sup_b5_entropy_exhaustion_latches_boot_id) \
    X(test_sup_b6_entropy_error_or_all_zero_refuses) \
    X(test_sup_b7_salvage_budget_resumes) \
    X(test_sup_b8_salvage_refusal_is_recovery_required) \
    X(test_sup_b9_salvage_pass_exhaustion_latches) \
    X(test_boot_a02_more_than_4096_entries_reaches_salvage) \
    X(test_boot_a03_unlicensed_old_routes_to_salvage) \
    X(test_boot_a05_licensed_settle_multi_grant) \
    X(test_sup_x1_salvage_pass_per_writer_feed) \
    X(test_sup_x2_catalog_scan_incomplete_routes_to_salvage) \
    X(test_sup_x3_catalog_hard_error_still_latches) \
    X(test_sup_x4_settle_state_routes_to_salvage_once) \
    X(test_sup_x5_settle_state_after_salvage_latches) \
    X(test_sup_x6_settle_budget_parks_and_resumes) \
    X(test_sup_x7_settle_budget_ceiling_latches) \
    X(test_sup_b10_cam_exhaustion_and_tick_recovery) \
    X(test_sup_b11_no_headroom_maps_to_storage_full) \
    X(test_sup_b12_tick_before_deadline_does_no_work) \
    X(test_sup_b13_sd_mount_truthful_split) \
    X(test_sup_b14_settings_codes_never_minus_162) \
    X(test_sup_b15_ten_cold_boots_distinct_ids) \
    X(test_sup_c1_snapshot_before_settings_load) \
    X(test_sup_c2_persisted_flag_is_truthful) \
    X(test_sup_c3_unmounted_storage_is_null) \
    X(test_sup_c4_measured_zero_free_is_zero) \
    X(test_sup_c5_unknown_utc_keeps_clock_known_zero) \
    X(test_sup_c6_clip_id_only_when_recording) \
    X(test_sup_c7_fault_code_none_when_healthy) \
    X(test_sup_d1_shutdown_close_and_bounded_drain) \
    X(test_sup_d2_drain_failure_latches_fault) \
    X(test_sup_d3_shutdown_empty_queue_is_clean) \
    X(test_sup_d4_double_shutdown_idempotent) \
    X(test_sup_d5_low_power_close_sets_fault_code) \
    X(test_sup_d6_shutdown_non_recording_skips_close) \
    X(test_sup_d7_request_fault_latches_and_readable) \
    X(test_sup_d8_card_pull_and_reinsertion) \
    X(test_sup_d9_storage_full_auto_resume) \
    X(test_sup_e1_radio_enable_keeps_recording) \
    X(test_sup_e2_radio_events_call_no_segment_hooks) \
    X(test_sup_e3_radio_refusal_maps_minus_177) \
    X(test_sup_e4_radio_off_by_default) \
    X(test_sup_f8_power_sample_only_on_cadence) \
    X(test_sup_g1_absent_power_yields_null_status) \
    X(test_sup_g2_power_refusal_does_not_fake) \
    X(test_sup_r1_no_evictable_fault_closes_writer) \
    X(test_sup_r1_sd_io_fault_aborts_writer) \
    X(test_sup_r1_cam_fault_closes_writer) \
    X(test_sup_r1_failed_close_keeps_ownership_for_shutdown) \
    X(test_sup_r1_shutdown_drains_inactive_mounted_queue) \
    X(test_sup_r1_storage_full_defers_only_no_headroom) \
    X(test_sup_r1_storage_full_propagates_other_failures) \
    X(test_sup_r1_segment_init_failure_is_boot_init) \
    X(test_sup_r1_repeat_boot_respects_deadline) \
    X(test_sup_r1_early_card_handlers_are_refused) \
    X(test_sup_r1_power_cache_and_snapshot_never_samples) \
    X(test_sup_r1_low_power_close_and_drain) \
    X(test_sup_r1_power_sampled_in_fault_state) \
    X(test_sup_r2_cam_recovery_resumes_at_begin_when_initialized) \
    X(test_sup_r2_cam_recovery_real_segment_preserves_queue) \
    X(test_sup_r2_card_insert_after_failed_close_aborts_first) \
    X(test_sup_r2_card_insert_after_failed_abort_refuses_until_released) \
    X(test_sup_r2_shutdown_close_failure_clears_recording) \
    X(test_sup_r2_shutdown_drain_failure_clears_recording) \
    X(test_sup_r2_terminal_shutdown_absorbs_late_card_events) \
    X(test_sup_r2_terminal_low_power_shutdown_absorbs_events) \
    X(test_sup_r3_late_cam_fault_after_normal_shutdown_absorbed) \
    X(test_sup_r3_late_cam_fault_after_low_power_shutdown_absorbed) \
    X(test_sup_r3_cam_fault_while_no_card_stays_unmounted) \
    X(test_sup_r3_same_card_reinsert_real_segment_distinct_clip) \
    X(test_sup_r4_boot_id_09_rotates_to_0a) \
    X(test_sup_r4_boot_id_19_rotates_to_1a) \
    X(test_sup_r4_boot_id_0f_rotates_to_10) \
    X(test_sup_r4_boot_id_all_f_exhaustion_refuses_reinit) \
    X(test_sup_r4_reinsert_cam_failure_runs_step10) \
    X(test_sup_r4_reinsert_failed_step10_blocks_cam_recovery) \
    X(test_sup_r4_no_evictable_before_step10_refused) \
    X(test_sup_r5_storage_fault_preserved_cam_init) \
    X(test_sup_r5_storage_fault_preserved_no_evictable) \
    X(test_sup_r5_storage_fault_shutdown_drains_queue) \
    X(test_pow_f1_absent_stays_absent) \
    X(test_pow_f2_mv_domain_refused) \
    X(test_pow_f3_external_is_supply_only) \
    X(test_pow_f4_uncalibrated_never_low) \
    X(test_pow_f5_calibrated_at_threshold) \
    X(test_pow_f6_no_percent_surface) \
    X(test_pow_f7_calibrated_without_mv_not_low) \
    X(test_ind_h1_every_state_has_distinct_pattern) \
    X(test_ind_h2_unpersisted_recording_is_off) \
    X(test_ind_h3_update_recomputes_each_tick) \
    X(test_ind_h4_begin_refusal_suppresses) \
    X(test_ind_h5_sd_owned_pad_suppresses_write) \
    X(test_ind_h6_no_direct_acquire_led) \
    X(test_ind_h7_bracket_is_per_write) \
    X(test_ind_i1_bounce_yields_no_event) \
    X(test_ind_i2_short_press_on_release) \
    X(test_ind_i3_long_press_once) \
    X(test_ind_i4_no_pin_claim) \
    X(test_ind_i5_release_after_long_is_release) \
    X(test_ind_i6_invalid_config_and_non_monotonic) \
    X(test_ind_r1_fault_five_waveform) \
    X(test_ind_r1_shutdown_pulse_is_finite_and_off_writes) \
    X(test_ind_r1_distinct_counts_and_cadences) \
    X(test_ind_r1_interrupted_press_candidate_resets) \
    X(test_ind_r1_interrupted_release_candidate_resets) \
    X(test_ind_r2_sparse_release_below_long_is_short) \
    X(test_ind_r2_sparse_release_at_long_is_long) \
    X(test_ind_r2_sparse_release_above_long_is_long) \
    X(test_diag_j1_format_contains_only_safe_fields) \
    X(test_diag_j2_bad_hex_id_refuses_untouched) \
    X(test_diag_j3_invalid_enum_refuses_minus_175) \
    X(test_diag_j4_over_uint53_refuses_minus_175) \
    X(test_diag_j5_undersized_buffer_untouched) \
    X(test_diag_j6_no_secret_api_surface) \
    X(test_diag_j7_unknown_error_name) \
    X(test_diag_k1_metrics_are_eighty_bytes) \
    X(test_diag_k2_named_events_only) \
    X(test_diag_r1_boot_init_renders) \
    X(test_sup_cpp_smoke) \
    X(test_pow_cpp_smoke) \
    X(test_ind_cpp_smoke) \
    X(test_diag_cpp_smoke)
#endif /* ESP_PLATFORM */

#define SEG_TEST_LIST(X)                                                      \
    X(test_seg_begin_writes_zero_bytes)                                       \
    X(test_seg_happy_close_contract)                                          \
    X(test_seg_call_order_active_before_payload)                              \
    X(test_seg_zero_frame_close_leaves_nothing)                               \
    X(test_seg_abort_disposes_and_advances_seq)                                 \
    X(test_seg_abort_after_frames_faults)                                   \
    X(test_seg_frame0_failure_advances_seq)                                     \
    X(test_seg_sync_api_passes)                                               \
    X(test_t_first_frame_relative_zero)                                       \
    X(test_t_backwards_and_equal_dropped)                                     \
    X(test_t_clock_failure_never_silently_skips_sync)                         \
    X(test_t_uint53_hook_order)                                               \
    X(test_cutover_time_target)                                               \
    X(test_cutover_hard_cap)                                                  \
    X(test_cutover_payload_limit)                                             \
    X(test_cutover_frame_limit)                                               \
    X(test_cutover_oversized_frame_drops_size)                                \
    X(test_cutover_index_limit)                                               \
    X(test_cutover_reason_codes_begin_again)                                  \
    X(test_s_frame_size_gate)                                                 \
    X(test_s_malformed_gate)                                                  \
    X(test_s_limits_gate)                                                     \
    X(test_s_init_envelope)                                                   \
    X(test_s_state_machine)                                                   \
    X(test_s_id_validators)                                                   \
    X(test_s_label_clock_validators)                                          \
    X(test_s_final_path_builder)                                              \
    X(test_f_partial_write_repaired)                                          \
    X(test_f_sync_failures_retryable_before_budget)                           \
    X(test_f_frame0_anchor_retry_burns_id)                                    \
    X(test_f_index_write_failure_keeps_pairing)                               \
    X(test_f_repair_truncate_failure_faults)                                  \
    X(test_f_sync_after_card_gone_faults)                                     \
    X(test_f_clock_failure_preserves_persisted)                               \
    X(test_f_finalize_failure_keeps_prior_record)                             \
    X(test_f_cutover_cut_flag_when_republish_fails)                           \
    X(test_f_silent_drop_not_finalized)                                       \
    X(test_f_rename_fault_keeps_tmp)                                          \
    X(test_f_sync_budget_storage_fault)                                       \
    X(test_f_power_loss_survives_reresolve)                                   \
    X(test_f_writer_refused_while_sd_degraded)                                \
    X(test_f_active_publish_write_fault_terminates)                           \
    X(test_f_finalize_close_failure_keeps_prior_record)                       \
    X(test_f_finalize_index_close_failure_keeps_prior_record)                 \
    X(test_f_finalize_close_fatal_tears_down_session)                         \
    X(test_f_payload_sync_failure_defers_index_sync)                          \
    X(test_f_durable_pair_matches_durable_acks)                               \
    X(test_f_unpersisted_unknown_start_faults)                                \
    X(test_f_unpersisted_window_from_first_dirty_frame)                       \
    X(test_f_unpersisted_late_completion_faults)                              \
    X(test_f_finalize_payload_flush_and_close_fail_pair)                      \
    X(test_f_clock_failure_still_flushes_before_the_ack)                      \
    X(test_f_deadline_breached_during_the_flush)                              \
    X(test_f_finalize_advances_the_persisted_ack)                             \
    X(test_f_fatal_payload_flush_leaves_no_dangling_index_line)                                                            \
    X(test_f_finalize_flush_fail_safe_with_failing_truncates)                                                            \
    X(test_f_stage_overflow_drains_through_a_pass)                                                            \
    X(test_f_finalize_deadline_breach_records_storage_fault)                                                            \
    X(test_f_finalize_within_budget_keeps_caller_reason)                                                            \
    X(test_f_cutover_deadline_breach_records_storage_fault)                                                            \
    X(test_f_sync_cadence_anchored_at_pass_start)                                                            \
    X(test_f_partial_rollback_after_lost_batch_keeps_pairing)                                                            \
    X(test_f_emit_rollback_failure_faults_closed)                                                            \
    X(test_f_full_stage_drain_faults_on_retry_budget)                                                            \
    X(test_f_full_stage_drain_faults_on_age_budget)                                                            \
    X(test_f_full_stage_drain_past_deadline_rejects_frame)                                                            \
    X(test_f_cutover_failed_finalize_leaves_cut_clear)                                                            \
    X(test_f_terminal_fault_preserved_over_drain_budget)                                                            \
    X(test_f_unknown_start_faults_when_not_due)                                                            \
    X(test_f_unknown_start_latched_at_sync_ack)                                                            \
    X(test_f_double_publish_keeps_both_records)                                                            \
    X(test_f_handoff_queue_evicts_oldest_when_starved)                                                            \
    X(test_f_failed_finalize_leaves_queue_untouched)                                                            \
    X(test_cutover_index_cap_frame0_form)                                     \
    X(test_g_baseline_payload_index_bytes)                                    \
    X(test_g_index_line_exact)                                                \
    X(test_g_active_json_unknown_clock_exact)                                 \
    X(test_g_active_json_phone_clock_exact)                                   \
    X(test_g_no_checksums_manifest_writer)                                    \
    X(test_p_chunking_bounded_window)                                         \
    X(test_p_zero_driver_calls_finalized)                                     \
    X(test_p_hooks_order_and_clock_map)                                       \
    X(test_p_error_code_pairwise_distinct)                                     \
    X(test_cat_init_refuses_bad_roots)                                        \
    X(test_cat_init_zero_calls_on_empty_card)                                 \
    X(test_cat_init_seeds_from_foreign_journal)                               \
    X(test_cat_init_seed_counts_clip_orders_too)                              \
    X(test_cat_reserve_durable_monotonic)                                     \
    X(test_cat_reserve_failure_rolls_back_and_reuses)                         \
    X(test_cat_reserve_needs_qualified)                                       \
    X(test_cat_append_line_is_canonical_and_dedupes)                          \
    X(test_cat_seed_scan_budget_fails_closed)                                 \
    X(test_cat_seed_active_rejects_torn_or_foreign)                           \
    X(test_cat_seed_active_rejects_nested_or_trailing)                        \
    X(test_cat_seed_adopts_long_label_active_json)                            \
    X(test_cat_seed_raw_entry_budget_fails_closed)                            \
    X(test_cat_seed_active_stops_at_the_writers_ceiling)                      \
    X(test_cat_seed_charges_the_filtered_suffix_before_eof)                   \
    X(test_sd_dir_scan_total_latches_the_handle)                              \
    X(test_sd_dir_scan_bound_stops_midcall)                                   \
    X(test_cat_seed_active_rejects_escaped_keys)                              \
    X(test_cat_seed_active_validates_utf8_strings)                            \
    X(test_cat_build_clip_line_never_writes_past_cap)                         \
    X(test_cat_page_ties_manifest_to_journal_row)                             \
    X(test_cat_append_repairs_line_missing_final_lf)                          \
    X(test_cat_blank_card_writer_reserves_durable_order)                      \
    X(test_cat_append_clock_unknown_line)                                     \
    X(test_cat_append_rejects_bad_claims)                                     \
    X(test_cat_append_discards_torn_tail)                                     \
    X(test_cat_append_size_failure_never_zeroes_journal)                      \
    X(test_cat_reserve_creates_its_own_root)                                  \
    X(test_cat_seed_honours_live_active_json)                                 \
    X(test_cat_append_survives_power_loss_shape)                              \
    X(test_cat_page_requires_manifest_proof)                                  \
    X(test_cat_page_bytes_match_the_frozen_backend_fixture)                   \
    X(test_cat_page_manifest_size_window)                                     \
    X(test_cat_page_refuses_same_size_forgery)                                \
    X(test_cat_page_proves_a_row_split_across_the_chunk_edge)                 \
    X(test_cat_page_requires_both_media_at_declared_size)                     \
    X(test_cat_page_manifest_may_not_be_a_directory)                          \
    X(test_cat_page_paging_and_cursor)                                        \
    X(test_cat_page_arg_refusals_zero_io)                                     \
    X(test_cat_cursor_expired_is_distinct)                                    \
    X(test_cat_page_survives_garbage_lines)                                   \
    X(test_cat_no_handle_or_dir_leaks)                                        \
    X(test_cat_page_propagates_close_failure)                                 \
    X(test_cat_journal_path_and_names)                                        \
    X(test_fin_manifest_matches_baseline_fixture)                             \
    X(test_fin_manifest_matches_clock_unknown_fixture)                        \
    X(test_fin_manifest_measure_agrees)                                       \
    X(test_fin_validation_matrix)                                             \
    X(test_fin_argument_gates)                                                \
    X(test_fin_publish_step_order_is_pinned)                                  \
    X(test_fin_never_mkdirs)                                                  \
    X(test_fin_chunking_stays_bounded)                                        \
    X(test_fin_close_reasons_render)                                          \
    X(test_fin_republish_is_idempotent)                                       \
    X(test_fin_republish_mismatch_fails_closed)                               \
    X(test_fin_manifest_readback_sd_failure_matrix)                           \
    X(test_fin_recovers_from_partial_state)                                   \
    X(test_fin_ambiguous_state_refuses)                                       \
    X(test_fin_step_seven_remove_failure_is_nonfatal)                         \
    X(test_fin_catalog_failure_then_retry)                                    \
    X(test_fin_drain_publishes_the_whole_queue)                               \
    X(test_fin_drain_retry_budget_is_bounded_and_retains)                     \
    X(test_fin_never_trusts_same_size_tmp_residue)                            \
    X(test_fin_refuses_noncanonical_clip_dir)                                 \
    X(test_fin_drain_snapshots_drops_per_clip)                                \
    X(test_fin_publish_reads_track_journal_size)                              \
    X(test_fin_wired_cutover_prices_both_journal_lines)                             \
    X(test_fin_drain_aborts_when_card_not_qualified)                          \
    X(test_fin_publish_needs_a_qualified_card)                                \
    X(test_fin_publish_op_count_is_pinned)                                                          \
    X(test_fin_soak_steady_state_1000)                                                          \
    X(test_fin_starvation_evicts_oldest_and_keeps_it_recoverable)                                                          \
    X(test_fin_interleaved_drain_bounds_the_queue)                                                          \
    X(test_sal_clean_boot_zero_media_opens)                                                     \
    X(test_sal_recovers_partial_prefix)                                                         \
    X(test_sal_golden_recovered_manifest_bytes)                                                 \
    X(test_sal_quarantines_bad_crc)                                                             \
    X(test_sal_quarantines_broken_index_chain)                                                  \
    X(test_sal_quarantines_broken_grammar)                                                      \
    X(test_sal_quarantines_untrusted_active)                                                    \
    X(test_sal_quarantine_is_tombstone_first_and_idempotent)                                    \
    X(test_sal_rebuild_damaged_journal)                                                         \
    X(test_sal_rebuild_absent_journal_zero_media)                                               \
    X(test_sal_torn_tail_is_not_damage_and_never_claimed)                                               \
    X(test_sal_rebuild_fail_closed_on_write_fault)                                              \
    X(test_sal_dry_run_zero_mutations)                                                          \
    X(test_sal_budget_stops_the_pass)                                                           \
    X(test_sal_refuses_verify_hash_off_and_bad_cfg)                                             \
    X(test_sal_not_ready_states)                                                                \
    X(test_sal_mixed_spellings_quarantined)                                                     \
    X(test_sal_stale_active_cleaned_on_published_clip)                                          \
    X(test_sal_watermark_never_reissues_quarantined_orders)                                     \
    X(test_sal_report_artifact_written) \
    X(test_sal_report_write_refuses_long_prefix_and_excess_candidates)                                                         \
    X(test_sal_id_and_rel_paths)                                                                \
    X(test_sal_line_builders_pairing)                                                           \
    X(test_sal_journal_health_census)                                                           \
    X(test_sal_active_validator_spans_and_refusals) \
    X(test_sal_active_validator_rejects_boot_id_prefix_mismatch) \
    X(test_sal_boot_id_mismatch_quarantined_under_profile)                                             \
    X(test_sal_probe_and_known)                                                                 \
    X(test_sal_live_writer_refusals_are_kept)                                                   \
    X(test_sal_label_readmission_refuses_mutation)                                              \
    X(test_sal_marker_chain_publishes_verified_prefix)                                                         \
    X(test_sal_jpeg_garbage_after_eoi_cuts_prefix)                                                         \
    X(test_sal_quarantine_forces_journal_rebuild)                                                         \
    X(test_sal_r2_manifest_precedence_divergent_publishes)                                                \
    X(test_sal_r2_old_survives_until_rebuild_commit)                                                      \
    X(test_sal_r2_reserve_claim_is_a_real_line)                                                           \
    X(test_sal_r2_sweep_scales_under_budget)                                                              \
    X(test_sal_r2_quarantine_collision_denied)                                                            \
    X(test_sal_r2_quarantine_resume_is_cap_neutral)                                                       \
    X(test_sal_r2_tomb_replay_ignores_junk)                                                               \
    X(test_sal_r2_oversized_tombstone_deleted)                                                            \
    X(test_sal_r2_t_us_hard_max_cuts_prefix)                                                              \
    X(test_sal_r2_ff_fill_tail_not_restored)                                                              \
    X(test_sal_r2_row_conflict_holds_publish)                                                             \
    X(test_sal_r2_close_failure_refuses_rebuild)                                                          \
    X(test_sal_r2_clean_boot_writes_no_report)                                                            \
    X(test_sal_r2_archive_only_card_rebuilds_reserve)                                                     \
    X(test_sal_r2_failed_rebuild_never_mounts)                                                            \
    X(test_sal_r2_fixture_active_with_manifest)                                                           \
    X(test_sal_r2_fixture_torn_manifest_recovers)                                                         \
    X(test_sal_r2_sof_eoi_without_sos_rejected)                                                           \
    X(test_sal_r2_ff_fill_marker_accepted)                                                                \
    X(test_sal_r2_close_failure_sidecar_refuses)                                                          \
    X(test_sal_r2_close_failure_truncate_refuses)                                                         \
    X(test_sal_r2_long_label_manifest_recovers)                                                           \
    X(test_sal_r2_row_conflict_manifest_path_keeps_active)                                     \
    X(test_sal_r3_cap_one_still_completes)                                                                \
    X(test_sal_r3_equal_grants_finish)                                                                \
    X(test_sal_r3_unproven_manifest_cannot_veto)                                                                \
    X(test_sal_r3_malformed_tail_keeps_prefix)                                                                \
    X(test_sal_r3_sweep_reads_each_entry_once)                                                                \
    X(test_sal_r3_census_beyond_table_stays_healthy)                                                                \
    X(test_sal_r3_tomb_multipage_replays_last)                                        \
    X(test_sal_r3_tomb_retry_after_refused_move)                                      \
    X(test_sal_r3_slot9_survives_interrupted_rotation)                                \
    X(test_sal_r4_two_interrupted_rotations_keep_the_high_reservation)                                                                          \
    X(test_sal_r4_resumed_hop_reads_nothing)                                                                          \
    X(test_sal_r4_quarantine_holds_the_sole_reservation)                                                                          \
    X(test_sal_r4_stale_geometry_manifest_cannot_veto)                                                                          \
    X(test_sal_r4_malformed_tombstone_remove_failure_fails_closed)                                                                          \
    X(test_sal_a_refused_dir_close_is_answered_and_the_park_survives) \
    X(test_sal_a_refused_close_of_a_listing_it_never_parked_still_owns_it) \
    X(test_sal_a_refused_close_of_the_rebuild_listing_keeps_it_askable) \
    X(test_sal_a_refused_close_at_the_boot_boundary_is_the_boot_s_answer) \
    X(test_sal_a_refused_eof_close_of_a_parked_page_kills_its_cursor) \
    X(test_sal_a_local_listing_the_card_refuses_to_put_down_stays_askable) \
    X(test_sal_a_refused_startup_re_asks_the_release_it_refused) \
    X(test_sal_r4_listing_and_stat_are_charged)                                                                          \
    X(test_sal_r4_dry_run_refuses_mount_and_freezes_the_cursor)                                                                          \
    X(test_sal_r4_rejected_init_is_the_pass_error)                                                                          \
    X(test_sal_r4_budget_cut_in_the_drain_is_finished_by_resume)                                                                          \
    X(test_sal_r4_defer_overflow_refuses_mount_then_converges)                                                                          \
    X(test_sal_r4_rebuild_sweeps_past_the_old_batch_cap)                                                                          \
    X(test_sal_r5_equal_grants_converge_across_rebuild_and_drain)\
    X(test_sal_r5_frame_larger_than_grant_advances)\
    X(test_sal_r5_hop_budget_stop_is_not_a_short_file)\
    X(test_sal_r5_ambiguous_dir_claim_read_error_holds_the_directory)\
    X(test_sal_r5_healthy_census_scales_linearly)                                                            \
    X(test_sal_r6_order0_reservation_survives_rotation)                                          \
    X(test_sal_r6_slot9_winner_vacates_slot9_for_the_shift)                                      \
    X(test_sal_r6_rebuild_grant_parks_the_tmp)                                                   \
    X(test_sal_r8_probe_resumes_after_budget)                                                    \
    X(test_sal_r8_reopen_failure_restarts_selection)                                             \
    X(test_sal_r8_foreign_session_invalidates_caches)                                            \
    X(test_sal_r8_torn_part_repair_with_parked_root)                                             \
    X(test_sal_r8_filtered_entries_billed)                                                       \
    X(test_sal_r8_resumed_journal_charge_is_honest)                                              \
    X(test_sal_r8_rebuild_rotates_once)                                                          \
    X(test_sal_r8_starved_listing_advances_forward)                                                   \
    X(test_sal_r9_partial_page_no_prefix_rewalk)                                                      \
    X(test_sal_r9_post_swap_drain_is_charged)                                                         \
    X(test_sal_r9_archive_charge_bounded)                                                             \
    X(test_sal_r9_rotate_retry_keeps_slot9)                                                      \
    X(test_sal_r9_selection_second_stop_no_dupes)                                                \
    X(test_sal_r11_midshift_fault_keeps_slot9)                                                   \
    X(test_sal_r11_fresh_rotation_shifts_whole_chain)                                            \
    X(test_sal_r11_foreign_init_keeps_resume)                                                    \
    X(test_sal_r11_park_cells_are_allocated)                                                     \
    X(test_sal_r11_grant_pays_every_dir_read)                                                    \
    X(test_sal_r11_dir_bound_pauses_not_eof)                                                    \
    X(test_sal_r11_forty_clip_rebuild_keeps_every_row)                                                    \
    X(test_sal_r11_one_boot_pays_its_burst)                                                            \
    X(test_sal_r11_missing_row_append_is_paid_for)                                                       \
    X(test_sal_r12_init_of_other_keeps_live_park)                                                          \
    X(test_sal_r12_rotate_budget_stop_keeps_tmp)                                                          \
    X(test_sal_r12_recovered_row_appends_the_ledger_once)                                                          \
    X(test_sal_r12_torn_tail_heal_is_bounded)                                                          \
    X(test_sal_r12_bounded_dir_call_honours_its_pointers)                                                          \
    X(test_sal_r12_selection_second_stop_parks_the_cursor)                                                          \
    X(test_sal_r13_oversized_torn_tail_reconciles)                                                                  \
    X(test_sal_r13_torn_walk_is_charged_before_the_row)                                                             \
    X(test_sal_r14_a_boot_reports_only_its_own_heal)                                                                \
    X(test_sal_r14_close_verdict_decides_the_heal_claim)                                                            \
    X(test_sal_r14_pruned_tombstone_never_returns_in_a_rebuild)                                                     \
    X(test_sal_r15_replacement_journal_owes_the_skipped_orders_reservation) \
    X(test_sal_r15_both_journal_doors_need_flush_and_close) \
    X(test_sal_r15_a_paused_pass_claims_no_elsewhere_heal) \
    X(test_sal_r17_tombstone_fold_pauses_on_its_own_page) \
    X(test_sal_r17_discarded_replacement_owes_every_row_again) \
    X(test_sal_r17_completed_pass_never_lowers_the_cursor) \
    X(test_sal_r18_rebuilt_seal_covers_the_live_allocator) \
    X(test_sal_r16_rebuilt_journal_reserves_every_outstanding_intent) \
    X(test_sal_r9_raw_calls_fit_the_grant)                                                      \
    X(test_sal_r9_selection_reserve_boundary)                                                   \
    X(test_sal_r9_abandoned_session_releases_park)                                               \
    X(test_sal_r6_frame0_and_second_clip_digests_true)                                           \
    X(test_sal_r6_deferred_row_reevaluated_not_stale_ok)                                         \
    X(test_sal_r6_intraframe_hop_fault_fails_closed)                                             \
    X(test_sal_r6_duplicate_spelling_forces_deep_proof)                                          \
    X(test_sal_r6_unreadable_claim_disagreement_is_ambiguous)                                    \
    X(test_sal_r6_healthy_census_beyond_table_converges_billed)                                  \
    X(test_sal_r6_ready_boot_first_reserve_immediate)                                            \
    X(test_sal_r6_deferred_seed_first_reserve_lands)\
    X(test_sal_r7_failed_swap_retry_emits_each_clip_once)\
    X(test_sal_r7_selection_pause_advances_and_tmp_is_durable)\
    X(test_sal_r7_five_conflicts_all_discharged_before_ready)\
    X(test_sal_r7_repair_in_later_window_completes)\
    X(test_sal_r7_dir_billing_edge_and_filtered_progress)\
    X(test_sal_r7_orphan_tmp_mandates_rebuild)\
    X(test_sal_r7_claim_free_ready_first_reserve_zero)\
    X(test_sal_r5_scan_incomplete_seed_still_recovers)                                                            \
    X(test_sal_r3_dry_run_zero_mutations_all_shapes)                                  \
    X(test_sal_r3_dry_run_ready_never_mounts)                                         \
    X(test_sal_r3_orphan_tombstone_retires_at_cap)                                    \
    X(test_sal_r3_empty_active_claim_survives)                                        \
    X(test_sal_r3_replayed_order_not_reissued)                                        \
    X(test_sal_r3_ready_zeroed_catalog_boots)                                         \
    X(test_sal_r2_active_removal_failure_keeps_record)                                                       \
    X(test_sal_r2_boot_from_ready_mounts_card)                                                               \
    X(test_sal_sof_dims_disagree_quarantined)                                                         \
    X(test_sal_junk_index_tail_is_not_a_tear)                                                         \
    X(test_sal_torn_tail_publishes_verified_prefix)                                                         \
    X(test_sal_quarantine_tree_sidecar_and_tombstone_retired)                                                         \
    X(test_sal_quarantine_cap_refused_when_full)                                                         \
    X(test_sal_tombstone_replay_prunes_and_never_resurrects)                                                         \
    X(test_sal_rebuild_keeps_watermark_reserve)                                                         \
    X(test_sal_rebuild_skips_manifest_without_finals)                                                         \
    X(test_sal_rebuild_orders_by_capture_order_not_dir_order)                                                         \
    X(test_sal_recovered_row_projection_repair)                                                         \
    X(test_sal_recovered_manifest_keeps_quality)                                                         \
    X(test_sal_wide_quality_claim_is_archived)                                                           \
    X(test_sal_manifest_wide_quality_is_archived)                                                           \
    X(test_sal_publish_keeps_wide_quality)                                                           \
    X(test_sal_stale_active_yields_to_verified_manifest) \
    X(test_sal_duplicate_spelling_quarantine_uses_manifest_order) \
    X(test_sal_valid_manifest_without_active_clears_matching_parts)                                                           \
    X(test_sal_r1_01_index_part_equal_grants_finish) \
    X(test_sal_r2_01_clear_parts_error_retires_verification_checkpoint) \
    X(test_sal_same_length_media_corruption_keeps_active)                                                           \
    X(test_sal_lone_final_file_without_records_is_archived)                                                           \
    X(test_sal_foreign_child_in_active_clip_is_archived)                                                           \
    X(test_sal_zero_frame_final_is_archived_not_journalled)                                                           \
    X(test_sal_journal_census_is_not_per_clip)                                                         \
    X(test_sal_cpp_smoke)                                                                       \
    X(test_finalizer_cpp_smoke)                                               \
    X(test_catalog_cpp_smoke) \
    SEG_HOST_RECORDER_TEST_LIST(X) \
    SEG_HOST_E2E_TEST_LIST(X) \
    SEG_HOST_PRUNER_TEST_LIST(X) \
    SEG_HOST_CLOCK_TEST_LIST(X) \
    SEG_HOST_SUPERVISOR_TEST_LIST(X) \
    SEG_HOST_SETTINGS_TEST_LIST(X) \
    X(test_sal_a_refused_handover_leaves_the_buffers_with_their_owner) \
    X(test_sal_a_refused_close_stays_askable_and_cells_do_not_share_it) \
    X(test_sal_an_orphaned_listing_tells_the_session_that_parked_it) \
    X(test_sal_a_pass_that_parked_an_orphan_drains_it_on_its_own_retry) \
    X(test_sal_a_foreign_release_never_touches_the_parked_session) \
    X(test_sal_r10_a_faulted_orphan_close_is_the_pass_s_own_error) \
    X(test_sal_r10_a_quiesce_put_the_orphan_down_before_the_archive_ran) \
    X(test_sal_r10_a_local_orphan_is_asked_before_the_mutation_behind_it) \
    X(test_sal_r11_a_fatal_close_after_a_pause_answers_the_same_report) \
    X(test_sal_r11_a_refused_orphan_close_pauses_the_pass) \
    X(test_sal_r11_a_a_gated_mutation_waits_for_the_orphan) \
    X(test_sal_r12_a_refused_local_close_pauses_the_next_census) \
    X(test_sal_r12_a_resumed_report_loses_the_stale_format_advice) \
    X(test_sal_r12_a_faulted_rebuild_names_the_card_not_the_wrapper) \
    X(test_pru_cpp_smoke)
#ifdef CONFIG_IDF_TARGET_ESP32S3
/* Embedded build-only contract (compile/link qualification, NEVER run in
 * this stage: no card, no pins, no storage I/O). */
void app_main(void)
{
    UnityBegin("test/test_vdog_segment/test_vdog_segment.c");
#define X(name) RUN_TEST(name);
    SEG_TEST_LIST(X)
#undef X
    RUN_TEST(test_segment_cpp_smoke);
    (void)UnityEnd();
}
#else
int main(void)
{
    UnityBegin("test/test_vdog_segment/test_vdog_segment.c");
#define X(name) RUN_TEST(name);
    SEG_TEST_LIST(X)
#undef X
    RUN_TEST(test_segment_cpp_smoke);
    return (int)UnityEnd();
}
#endif
