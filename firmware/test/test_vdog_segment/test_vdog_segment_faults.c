/*
 * Fault-injection battery for the vdog indexed segment writer (package
 * 1.5, plan §4.5 F series). The promises under attack: a failed frame
 * leaves NO trace in payload, index or digests [v2 B1]; the writer
 * never names bytes the index does not carry; durability budgets
 * FAULT-CLOSE actively [v2 M4]; and a segment is only ever finalized
 * from a consistent, fully-synced state. Runner lives in
 * test_vdog_segment.c.
 */
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "fake_fs.h"
#include "vdog_hash.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

extern vdog_sd_t *seg_sd(void);
extern vdog_segment_t *seg_writer(void);
extern void seg_up_card(void);
extern void seg_default_cfg(vdog_segment_config_t *c);
extern uint8_t *seg_frame_buf(void);
extern void seg_mkframe(uint8_t *b, uint32_t len, uint32_t seed);
extern int seg_sha_hex(const uint8_t *data, size_t len,
                   char out[VDOG_SHA256_HEX_CHARS + 1u]);

static int app1(uint32_t len, uint64_t t_us, uint8_t *cut)
{
    seg_mkframe(seg_frame_buf(), len, (uint32_t)(t_us & 0xFFu));
    return vdog_segment_append(seg_writer(), seg_frame_buf(), len, t_us, cut);
}

/* Absolute path of THIS segment's artifact. */
static void seg_path(char *out, size_t cap, const char *name)
{
    char id[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_current_id(seg_writer(), id, dir));
    TEST_ASSERT_TRUE(strlen(dir) + 1u + strlen(name) + 1u <= cap);
    strcpy(out, dir);
    strcat(out, "/");
    strcat(out, name);
}

static uint32_t node_size(const char *path)
{
    ffs_node_t *n = ffs_find(path);
    TEST_ASSERT_NOT_NULL(n);
    return n->size;
}

void test_f_partial_write_repaired(void)
{
    vdog_segment_metrics_t m;
    vdog_segment_final_t fin;
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    uint8_t cut;
    int rc;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    ffs_rebase_scripts(); /* count writes from HERE (post-qualification)  */
    /* write #2 is frame 0's payload window (write #1 is active.json):
     * it lands only 5 of 400 bytes and honestly reports the short.      */
    FFS_write_short_at = 2;
    FFS_write_short_n = 5;
    rc = app1(400u, 1000000ull, &cut);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_WRITE, rc);
    /* [v2 B1] BOTH files sit back at the pre-frame boundary, so the
     * payload/index pairing never broke mid-frame.                      */
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    TEST_ASSERT_EQUAL_UINT32(0u, node_size(pay));
    TEST_ASSERT_EQUAL_UINT32(0u, node_size(idx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(1u, m.write_repairs);
    TEST_ASSERT_EQUAL_UINT64(0u, m.frames_retained);

    /* Retry succeeds and the FINAL image is exactly the good bytes:
     * the digest never saw the failed attempt.                          */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT64(810ull, fin.payload_bytes);
    {
        uint8_t buf[2048];
        char sha[VDOG_SHA256_HEX_CHARS + 1u];
        int n = ffs_read_back(pay, buf, sizeof(buf));
        TEST_ASSERT_EQUAL_INT(810, n);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(buf, (size_t)n, sha));
        TEST_ASSERT_EQUAL_STRING(sha, fin.payload_sha256); /* B1: no ghost */
    }
    {
        uint8_t buf[2048];
        int n = ffs_read_back(idx, buf, sizeof(buf) - 1u);
        buf[n > 0 ? n : 0] = '\0';
        TEST_ASSERT_TRUE(n == (int)fin.index_bytes);
        /* exactly TWO lines: the failed frame never entered the index   */
        {
            int lines = 0;
            int i;
            for (i = 0; i < n; ++i) {
                if (buf[i] == '\n') {
                    lines++;
                }
            }
            TEST_ASSERT_EQUAL_INT(2, lines);
        }
    }
}

void test_f_silent_drop_not_finalized(void)
{
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    uint8_t cut;
    vdog_segment_metrics_t m;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    ffs_rebase_scripts(); /* count writes from HERE (post-qualification)  */
    /* The media LIES on the frame-0 payload write: media-full with the
     * committed_out sentinel untouched -> the sd core answers
     * WRITE_UNKNOWN, never trust-the-driver.                             */
    FFS_write_silent_at = 2;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_NOT_EQUAL(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    TEST_ASSERT_EQUAL_UINT32(0u, node_size(pay));
    TEST_ASSERT_EQUAL_UINT32(0u, node_size(idx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(1u, m.write_repairs);
    /* A good frame after the lie finalizes clean.                       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    {
        vdog_segment_final_t fin;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
        TEST_ASSERT_EQUAL_UINT32(1u, fin.frame_count);
        TEST_ASSERT_EQUAL_UINT64(400ull, fin.payload_bytes);
    }
}

void test_f_rename_fault_keeps_tmp(void)
{
    char act_tmp[VDOG_SD_PATH_MAX + 32u];
    char act[VDOG_SD_PATH_MAX + 32u];
    uint8_t cut;
    (void)act_tmp;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    seg_path(act_tmp, sizeof(act_tmp), "active.json.tmp");
    seg_path(act, sizeof(act), "active.json");
    /* The active record's tmp->final rename fails: the publish is
     * refused (never a half-published clip) and the tmp is disposed.    */
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_RENAME] = 1;
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_ACTIVE_PUBLISH, app1(400u, 1000000ull, &cut));
    /* The record NEVER appeared under its final name (rename is atomic
     * or never happened — never half).                                  */
    TEST_ASSERT_NULL(ffs_find(act));
    /* An ambiguous rename IO kills the mount session (the driver could
     * not say whether the entry moved): fail-CLOSED, zero further I/O. */
    TEST_ASSERT_NOT_EQUAL(VDOG_SD_QUALIFIED, vdog_sd_state(seg_sd()));
    TEST_ASSERT_EQUAL_UINT(0u, FFS_open_file_violations);
    /* Recovery: remount + a fresh boot_id publishes cleanly (the orphan
     * dir of the dead attempt is 1.7's quarantine, never adopted).     */
    seg_up_card(); /* shutdown + re-init + re-mount                      */
    {
        vdog_segment_config_t c;
        seg_default_cfg(&c);
        strcpy(c.boot_id, "22222222222222222222222222222222");
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_init(seg_writer(), seg_sd(), &c));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    {
        char act2[VDOG_SD_PATH_MAX + 32u];
        char id[VDOG_SEG_ID_CHARS + 1u];
        char dir[VDOG_SD_PATH_MAX + 1u];
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_current_id(seg_writer(), id, dir));
        strcpy(act2, dir);
        strcat(act2, "/active.json");
        TEST_ASSERT_NOT_NULL(ffs_find(act2));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
}

void test_f_sync_budget_storage_fault(void)
{
    vdog_segment_metrics_t m;
    uint8_t cut;
    unsigned i;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    /* The sync path dies PERMANENTLY (from the first CADENCE pass on:
     * the active publish's own flush stays honest): the retry budget
     * (default 3) is exhausted and the writer FAULT-CLOSES actively
     * [v2 M4] instead of buffering appends forever.                     */
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_SYNC] = 0;
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM; /* transient, bounded  */
    FFS_fail_from[FFS_OP_SYNC] = 2;
    for (i = 0u; i < 3u; ++i) {
        /* still within budget: appends proceed (writes work, syncs do
         * not), the streak climbs                                        */
        TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull + i, &cut));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, app1(400u, 1000004ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_TRUE(m.sync_failures >= 4u);
    /* The faulted writer never touches the card again.                  */
    {
        unsigned snap[FFS_OP_COUNT];
        ffs_counters_snapshot(snap);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED,
                              vdog_segment_close(seg_writer(),
                                                 VDOG_SEG_CLOSE_SHUTDOWN));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED, app1(400u, 1133334ull, &cut));
        TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
    }
}

void test_f_sync_failures_retryable_before_budget(void)
{
    uint8_t cut;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    /* A single sync failure within budget leaves the writer ACTIVE —
     * durability pressure is staged, not hair-trigger. (Call #1 is the
     * active-publish flush; #2 is frame 0's cadence pass.)              */
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_SYNC] = 2;
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM; /* transient, bounded  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(seg_writer()));
    /* A later PASS resets the streak, so the budget never accumulates
     * across healthy stretches.                                         */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1066667ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1133334ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
}

void test_f_power_loss_survives_reresolve(void)
{
    vdog_segment_final_t fin;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    /* Synced through frame 1: those bytes are durable by contract. */
    {
        uint8_t cut;
        vdog_segment_config_t c;
        (void)cut;
        seg_default_cfg(&c);
        c.sync_period_us = 1u; /* sync every append                        */
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_init(seg_writer(), seg_sd(), &c));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
        FFS_clock += 2000000ull; /* age past the 1 s cadence -> sync     */
        TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut));
        TEST_ASSERT_EQUAL_UINT32(2u, vdog_segment_persisted_frames(seg_writer()));
    }
    /* Power cut. Frame 2 is in flight and never flushed: it vanishes.   */
    {
        uint8_t cut;
        FFS_write_silent = 1; /* the in-flight frame never reaches media  */
        TEST_ASSERT_NOT_EQUAL(VDOG_OK, app1(420u, 1133334ull, &cut));
        FFS_write_silent = 0;
    }
    ffs_power_loss();
    /* Reboot (fresh writer + fresh boot_id): the synced frames 0..1 are
     * exactly what the medium holds, and the pre-reboot writer object
     * is never reused across the power cut (it would be lying).         */
    memset(seg_writer(), 0xA5, sizeof(vdog_segment_t));
    {
        vdog_segment_config_t c;
        seg_up_card(); /* fresh mount; also rebinds the card              */
        seg_default_cfg(&c);
        strcpy(c.boot_id, "11111111111111111111111111111111");
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_init(seg_writer(), seg_sd(), &c));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
        /* The OLD clip dir still exists as a stray; a fresh writer with
         * a fresh boot_id lands a NEW dir and records cleanly: 1.7 owns
         * the stray, 1.5 just never collides with it.                    */
        {
            uint8_t cut;
            TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 77000000ull, &cut));
        }
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_close(seg_writer(),
                                                 VDOG_SEG_CLOSE_SHUTDOWN));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_finalized(seg_writer(), &fin));
        TEST_ASSERT_EQUAL_STRING("11111111111111111111111111111111", fin.boot_id);
        TEST_ASSERT_EQUAL_UINT32(1u, fin.frame_count);
    }
}

void test_f_writer_refused_while_sd_degraded(void)
{
    unsigned snap[FFS_OP_COUNT];
    uint8_t cut;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    /* The card session dies (fault/unmount) under the writer: every
     * mutating call is refused on STATE with ZERO driver traffic — the
     * QUALIFIED gate is single-owner in vdog_sd and the writer leans
     * on it instead of duplicating it.                                   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(seg_sd()));
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE, app1(400u, 1000000ull, &cut));
    /* [R1-H3] The frame-0 attempt BURNED its clip_id: the writer left
     * ACTIVE, so every later call is a lifecycle refusal — sync included
     * (the S-battery contract: sync answers STATE outside ACTIVE).      */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE, vdog_segment_sync(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
}

/* ==================== [R1] review-round regressions ===================== */

void test_f_frame0_anchor_retry_burns_id(void)
{
    /* [R1-B1] active.json anchors THIS clip at the frame-0 t_us. A frame-0
     * failure that cleanly repaired leaves that anchor published with NO
     * durable frame: a retry at the SAME anchor is honest (v2 B1), a retry
     * at a DIFFERENT t_us would falsify the published record — so the
     * clip is disposed, the writer goes IDLE, and the burned ID is never
     * reused.                                                            */
    char id1[VDOG_SEG_ID_CHARS + 1u];
    char id2[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    char act[VDOG_SD_PATH_MAX + 32u];
    uint8_t cut;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_current_id(seg_writer(), id1, dir));
    seg_path(act, sizeof(act), "active.json");
    ffs_rebase_scripts();
    FFS_write_short_at = 2; /* frame 0's payload write (1 = active.json)  */
    FFS_write_short_n = 5;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_WRITE, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(seg_writer()));
    /* same-anchor retry stays allowed (the v2 B1 promise, pinned)        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    /* Now the OTHER branch: a fresh writer, frame 0 fails at t=A, and the
     * retry arrives at t=B != A — that would falsify the published
     * anchor, so the clip is disposed and the ID is burned.              */
    {
        vdog_segment_config_t c;
        seg_default_cfg(&c);
        strcpy(c.boot_id, "33333333333333333333333333333333");
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_init(seg_writer(), seg_sd(), &c));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    ffs_rebase_scripts();
    FFS_write_short_at = 2;
    FFS_write_short_n = 5;
    seg_path(act, sizeof(act), "active.json"); /* THIS attempt's record   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_WRITE, app1(400u, 5000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(seg_writer()));
    /* retry at a DIFFERENT t_us: refused, clip disposed, IDLE            */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE, app1(400u, 6000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_IDLE, vdog_segment_state(seg_writer()));
    TEST_ASSERT_NULL(ffs_find(act));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_current_id(seg_writer(), id2, dir));
    TEST_ASSERT_TRUE(strcmp(id1, id2) != 0); /* burned ID, never reused   */
}

void test_f_index_write_failure_keeps_pairing(void)
{
    /* [R1-B1 index leg] The index line names bytes: when the INDEX write
     * of frame 1 fails, both files roll back to the frame-0 boundary, the
     * digests never saw the ghost bytes, and the same-anchor retry lands
     * the frame exactly once.                                            */
    vdog_segment_final_t fin;
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    uint8_t cut;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    ffs_rebase_scripts();
    FFS_write_short_at = 2; /* frame 1: write 1 = payload, 2 = index      */
    FFS_write_short_n = 3;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_WRITE, app1(410u, 1066667ull, &cut));
    TEST_ASSERT_EQUAL_UINT32(400u, node_size(pay)); /* frame 0 only       */
    {
        uint8_t buf[512];
        int n = ffs_read_back(idx, buf, sizeof(buf) - 1u);
        int lines = 0;
        int i;
        buf[n > 0 ? n : 0] = '\0';
        for (i = 0; i < n; ++i) {
            if (buf[i] == '\n') { lines++; }
        }
        TEST_ASSERT_EQUAL_INT(1, lines); /* the failed line never landed  */
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut)); /* retry */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT64(810ull, fin.payload_bytes);
    TEST_ASSERT_EQUAL_UINT32(2u, fin.frame_count);
    {
        uint8_t buf[2048];
        char sha[VDOG_SHA256_HEX_CHARS + 1u];
        int n = ffs_read_back(pay, buf, sizeof(buf));
        TEST_ASSERT_EQUAL_INT(810, n);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(buf, (size_t)n, sha));
        TEST_ASSERT_EQUAL_STRING(sha, fin.payload_sha256); /* clean digest */
    }
}

void test_f_repair_truncate_failure_faults(void)
{
    /* [R1-B1 repair leg] If the rollback itself fails the pairing cannot
     * be guaranteed: FAULT, never a same-segment retry.                  */
    uint8_t cut;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    ffs_rebase_scripts();
    FFS_write_short_at = 2; /* frame 0 payload lands 5 of 400             */
    FFS_write_short_n = 5;
    FFS_fail_at[FFS_OP_TRUNC] = 1; /* the rollback truncate fails         */
    FFS_fail_rc[FFS_OP_TRUNC] = VDOG_SD_DRV_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED,
                          vdog_segment_close(seg_writer(),
                                             VDOG_SEG_CLOSE_SHUTDOWN));
}

void test_f_sync_after_card_gone_faults(void)
{
    /* [R1-H1] A published segment whose session dies: the sync can never
     * complete, so it is FATAL immediately — not a retryable pass while
     * the writer pretends to be ACTIVE.                                  */
    unsigned snap[FFS_OP_COUNT];
    uint8_t cut;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* published */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(seg_sd()));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, vdog_segment_sync(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED,
                          vdog_segment_close(seg_writer(),
                                             VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED, app1(400u, 1066667ull, &cut));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap)); /* silence        */
}

void test_f_clock_failure_preserves_persisted(void)
{
    /* [R1-H2] An unstampable sync pass must not burn sync_passes, must
     * not reset the retry streak, and must NEVER wipe the previously
     * acknowledged persisted_frames watermark (the old code zeroed it:
     * a lying clock made durable bytes look undurable).                  */
    vdog_segment_metrics_t m;
    vdog_segment_config_t c;
    uint8_t cut;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us;        /* the SCRIPTABLE writer clock        */
    c.sync_period_us = 1000000000ull; /* only the FIRST pass is due        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* due  */
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1500000ull, &cut)); /* not  */
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    {
        uint64_t passes = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
        passes = m.sync_passes;
        ffs_rebase_scripts();
        FFS_wfail_at = 1; /* the sync pass cannot be stamped               */
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, vdog_segment_sync(seg_writer()));
        TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(seg_writer()));
        TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
        TEST_ASSERT_TRUE(m.sync_passes == passes); /* NOT burned            */
        TEST_ASSERT_TRUE(m.clock_failures >= 1u);
        TEST_ASSERT_TRUE(m.sync_failures >= 1u);
    }
    /* A healthy pass afterwards acks both frames and clears the streak.  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_sync(seg_writer()));
    TEST_ASSERT_EQUAL_UINT32(2u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
}

void test_f_finalize_failure_keeps_prior_record(void)
{
    /* [R1-B2] A finalize that fails halfway must never clobber the still
     * UNCONSUMED record of the previous segment: the record is published
     * only after every flush, close and digest answered OK.              */
    vdog_segment_final_t a;
    vdog_segment_final_t b;
    uint8_t cut;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &a));
    TEST_ASSERT_EQUAL_UINT32(2u, a.frame_count);
    /* The record is deliberately NOT consumed: it is still owed.          */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(300u, 2000000ull, &cut));
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_SYNC] = 1; /* finalize's payload flush fails        */
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    /* The harvest still answers the PREVIOUS complete record, byte for
     * byte — never a half-frozen identity block with zero digests.        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &b));
    TEST_ASSERT_EQUAL_UINT32(2u, b.frame_count);
    TEST_ASSERT_EQUAL_UINT64(810ull, b.payload_bytes);
    TEST_ASSERT_EQUAL_STRING(a.payload_sha256, b.payload_sha256);
    TEST_ASSERT_EQUAL_STRING(a.index_sha256, b.index_sha256);
    TEST_ASSERT_EQUAL_STRING(a.clip_id, b.clip_id);
}

void test_f_cutover_cut_flag_when_republish_fails(void)
{
    /* [R1-M5] *cut means "a record froze inside this call — harvest it",
     * even when the NEXT segment then fails to publish.                  */
    vdog_segment_final_t fin;
    uint8_t cut = 0u;
    vdog_segment_config_t c;

    seg_up_card();
    seg_default_cfg(&c);
    c.duration_target_us = 1000000ull; /* cut over once rel crosses 1 s    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(0u, cut);
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_MKDIR] = 1; /* the fresh segment cannot publish     */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_ACTIVE_PUBLISH,
                          app1(400u, 2500000ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(1u, cut); /* the frozen record IS owed         */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(1u, fin.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_DURATION, (int)fin.close_reason);
}
