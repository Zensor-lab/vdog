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
    /* [R1-B1 index leg][R5-1] The index line names bytes, so its write is
     * still fallible — it simply happens at COMMIT time now: the line is
     * staged at append and written by index_emit_staged() once the payload
     * flush of a pass has answered OK. When that write short-commits, the
     * partial emit rolls back to the acknowledged boundary, the pass fails
     * without advancing the acknowledgement, the digests never saw the
     * ghost bytes, and the retry lands the frame exactly once.          */
    vdog_segment_final_t fin;
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    uint8_t cut;
    int seq1 = 0;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut));
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    ffs_rebase_scripts();
    FFS_write_short_at = 1; /* the pass's only index write: frame 1's line */
    FFS_write_short_n = 3;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, vdog_segment_sync(seg_writer()));
    /* The pass failed BEFORE the ack: frame 1 is still unacknowledged,
     * the writer stays ACTIVE (a bounded write failure, card alive).    */
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_UINT32(810u, node_size(pay)); /* payload flush landed */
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
    /* Retry: the staged record is still held, so the SAME line lands —
     * exactly once, and with a byte-identical digest match.             */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_sync(seg_writer()));
    TEST_ASSERT_EQUAL_UINT32(2u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT64(810ull, fin.payload_bytes);
    TEST_ASSERT_EQUAL_UINT32(2u, fin.frame_count);
    {
        uint8_t buf[2048];
        char sha[VDOG_SHA256_HEX_CHARS + 1u];
        int n = ffs_read_back(pay, buf, sizeof(buf));
        const char *p;
        TEST_ASSERT_EQUAL_INT(810, n);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(buf, (size_t)n, sha));
        TEST_ASSERT_EQUAL_STRING(sha, fin.payload_sha256); /* clean digest */
        n = ffs_read_back(idx, buf, sizeof(buf) - 1u);
        buf[n > 0 ? n : 0] = '\0';
        for (p = strstr((const char *)buf, "\"seq\":1,"); p != NULL;
             p = strstr(p + 1u, "\"seq\":1,")) {
            seq1++; /* never a duplicated ghost line                     */
        }
        TEST_ASSERT_EQUAL_INT(1, seq1);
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
    /* [R3-H3] The supported ceiling is 1 000 000 us and init now refuses
     * more; this regression needs "only the FIRST pass is due", which the
     * ceiling itself provides (the old 1 000 000 000 us value was only
     * reachable because the ceiling check was missing).                    */
    c.sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX;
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
     * only after every flush, close and digest answered OK.
     * [R3-H1] Both CLOSE legs (payload, index) and the fatal-close teardown
     * are pinned by the finalize_close_leg() siblings below — a discarded
     * f_close verdict used to be exactly the hole this promise missed.   */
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

/* ==================== [R3] review-round-3 regressions ==================== */

/* A version label at the schema cap (4096 chars) makes the active.json
 * record ~4.3 KiB: it streams through the 512-byte accumulator in NINE
 * chunks, so a write failure lands mid-record with the accumulator full.
 * [R3-B1] That used to hang frame 0 forever: act_flush() set err and
 * returned immediately while act_put() kept "copying" 0 bytes, so append
 * never returned and publication rollback never ran. */
static char s_big_label[VDOG_SEG_VERSION_STR_MAX + 1u];

static void big_label_up(const char *boot)
{
    vdog_segment_config_t c;

    memset(s_big_label, 'a', sizeof(s_big_label) - 1u);
    s_big_label[sizeof(s_big_label) - 1u] = '\0';
    seg_default_cfg(&c);
    c.firmware_version = s_big_label;
    strcpy(c.boot_id, boot);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
}

void test_f_active_publish_write_fault_terminates(void)
{
    char id1[VDOG_SEG_ID_CHARS + 1u];
    char id2[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    char tmp[VDOG_SD_PATH_MAX + 32u];
    char act[VDOG_SD_PATH_MAX + 32u];
    uint8_t cut = 9u;
    int rc;

    seg_up_card();
    big_label_up("44444444444444444444444444444444");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_current_id(seg_writer(), id1, dir));
    seg_path(tmp, sizeof(tmp), "active.json.tmp");
    seg_path(act, sizeof(act), "active.json");
    ffs_rebase_scripts();
    /* LEG 1: the very FIRST 512-byte chunk of the tmp record fails
     * (transient and bounded: the card stays QUALIFIED).                  */
    FFS_fail_from[FFS_OP_WRITE] = 1;
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_NO_MEM;
    rc = app1(400u, 1000000ull, &cut);
    /* THE promise: append RETURNS with the publish verdict instead of
     * spinning, and the publication rolled every artifact back.           */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_ACTIVE_PUBLISH, rc);
    TEST_ASSERT_EQUAL_UINT8(0u, cut);
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_IDLE, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_UINT(1u, ffs_call_count(FFS_OP_WRITE)); /* no spin    */
    TEST_ASSERT_NULL(ffs_find(tmp));  /* tmp disposed                      */
    TEST_ASSERT_NULL(ffs_find(act));  /* never half-published              */
    TEST_ASSERT_NULL(ffs_find(dir));  /* empty clip dir disposed           */
    TEST_ASSERT_EQUAL_UINT(0u, FFS_open_file_violations);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(seg_sd()));
    /* [R1-H3] the ID stayed burned; a fresh begin records cleanly with the
     * SAME oversized label once the medium recovers.                      */
    FFS_fail_from[FFS_OP_WRITE] = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_current_id(seg_writer(), id2, dir));
    TEST_ASSERT_TRUE(strcmp(id1, id2) != 0);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    /* LEG 2: the failure lands MID-record (chunks 1..4 committed). The
     * serializer stops at the failing chunk instead of walking the
     * remaining ~3.8 KiB.                                                 */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    seg_path(tmp, sizeof(tmp), "active.json.tmp");
    seg_path(act, sizeof(act), "active.json");
    ffs_rebase_scripts();
    FFS_fail_from[FFS_OP_WRITE] = 5;
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_NO_MEM;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_ACTIVE_PUBLISH, app1(400u, 2000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_IDLE, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_UINT(5u, ffs_call_count(FFS_OP_WRITE)); /* stopped AT
                                                               * the fault   */
    TEST_ASSERT_NULL(ffs_find(tmp));
    TEST_ASSERT_NULL(ffs_find(act));
    TEST_ASSERT_EQUAL_UINT(0u, FFS_open_file_violations);
    FFS_fail_from[FFS_OP_WRITE] = 0;
}

/* [R3-H1] Finalize must treat a FAILED CLOSE exactly like a failed flush:
 * FatFs lands dirty bytes inside f_close, and a fatal close takes the whole
 * SD session with it. The old close_handles() discarded both results, so
 * finalize answered success and REPLACED the still-unconsumed record of the
 * previous segment with a handoff for bytes the card never acknowledged.
 * leg_at picks the leg: 1 = payload close, 2 = index close (finalize closes
 * payload first). expect_qualified: 1 = bounded error (session alive),
 * 0 = fatal error (session torn down). This is the Round-1 prior-record
 * promise extended to both close legs. */
static void finalize_close_leg(const char *boot, int leg_at, int leg_rc,
                               int expect_qualified)
{
    vdog_segment_final_t a;
    vdog_segment_final_t b;
    vdog_segment_metrics_t m;
    unsigned snap[FFS_OP_COUNT];
    vdog_segment_config_t c;
    uint8_t cut = 9u;

    seg_up_card();
    seg_default_cfg(&c);
    strcpy(c.boot_id, boot);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    /* segment A: two frames, closed cleanly, record deliberately UNCONSUMED */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &a));
    TEST_ASSERT_EQUAL_UINT32(2u, a.frame_count);
    /* segment B: one frame, then the chosen close leg fails               */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(300u, 2000000ull, &cut));
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_CLOSE] = leg_at;
    FFS_fail_rc[FFS_OP_CLOSE] = leg_rc;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    FFS_fail_at[FFS_OP_CLOSE] = 0;
    /* The harvest still answers the PREVIOUS complete record, byte for
     * byte: the failed segment never published a handoff.                 */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &b));
    TEST_ASSERT_EQUAL_UINT32(2u, b.frame_count);
    TEST_ASSERT_EQUAL_UINT64(810ull, b.payload_bytes);
    TEST_ASSERT_EQUAL_STRING(a.payload_sha256, b.payload_sha256);
    TEST_ASSERT_EQUAL_STRING(a.index_sha256, b.index_sha256);
    TEST_ASSERT_EQUAL_STRING(a.clip_id, b.clip_id);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_TRUE(m.sync_failures >= 1u);
    if (expect_qualified != 0) {
        /* Bounded close error: the card is ALIVE, so only the writer's own
         * refusal can keep this segment from being handed to 1.6.         */
        TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(seg_sd()));
    } else {
        /* Fatal close: the teardown reaches the writer, not just the card. */
        TEST_ASSERT_NOT_EQUAL(VDOG_SD_QUALIFIED, vdog_sd_state(seg_sd()));
    }
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED, app1(400u, 3000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap)); /* silence          */
}

void test_f_finalize_close_failure_keeps_prior_record(void)
{
    /* payload close fails, transiently (FatFs commit inside f_close lost) */
    finalize_close_leg("55555555555555555555555555555555", 1, VDOG_SD_DRV_NO_MEM, 1);
}

void test_f_finalize_index_close_failure_keeps_prior_record(void)
{
    /* index close fails: the payload/index pair is not proven closed, so
     * the segment is still never handed to 1.6                            */
    finalize_close_leg("66666666666666666666666666666666", 2, VDOG_SD_DRV_NO_MEM, 1);
}

void test_f_finalize_close_fatal_tears_down_session(void)
{
    /* fatal close: the session dies under finalize — FAULT propagates,
     * the prior record survives, zero further driver traffic              */
    finalize_close_leg("77777777777777777777777777777777", 1, VDOG_SD_DRV_IO, 0);
}

/* [R3-H2] Media v1 §5.3 order is STRICT: "flush the media file and
 * synchronize it, THEN flush and synchronize the index". The old
 * do_sync_pass() flushed both handles and only then looked at the verdicts,
 * so a retryable PAYLOAD sync failure on a still-QUALIFIED card was
 * followed by a successful index sync — power loss in that window leaves a
 * durable index record pointing at a JPEG the card never got. */
void test_f_payload_sync_failure_defers_index_sync(void)
{
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    char act[VDOG_SD_PATH_MAX + 32u];
    ffs_node_t *pn;
    ffs_node_t *in;
    vdog_segment_metrics_t m;
    uint8_t cut = 9u;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_SYNC] = 2; /* 1 = the publish's own tmp flush,
                                   * 2 = frame 0's cadence PAYLOAD sync    */
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM; /* retryable, card alive */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    /* the failed payload sync ABORTS the pass: the index is never synced
     * behind it (call #3 would be the index leg)                          */
    TEST_ASSERT_EQUAL_UINT(2u, ffs_call_count(FFS_OP_SYNC));
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    seg_path(act, sizeof(act), "active.json");
    pn = ffs_find(pay);
    in = ffs_find(idx);
    TEST_ASSERT_NOT_NULL(pn);
    TEST_ASSERT_NOT_NULL(in);
    TEST_ASSERT_EQUAL_UINT32(400u, pn->size);  /* bytes were written ...    */
    /* [R5-1] The line never even entered the index file: an index line
     * reaches the handle only after its payload flush answered OK, so the
     * aborted pass leaves an EMPTY file, not a line naming nothing.     */
    TEST_ASSERT_EQUAL_UINT32(0u, in->size);
    TEST_ASSERT_EQUAL_UINT32(0u, pn->synced);  /* ... but NEITHER committed */
    TEST_ASSERT_EQUAL_UINT32(0u, in->synced);  /* the index is never ahead  */
    TEST_ASSERT_EQUAL_UINT32(0u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(seg_writer()));
    /* retryable, not fatal: the card is still QUALIFIED                   */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(seg_sd()));
    /* Power loss in exactly that window: the pair leaves NO index record
     * naming bytes the medium never received (the old code left the line
     * durable while the JPEG vanished entirely).                          */
    ffs_power_loss();
    TEST_ASSERT_NULL(ffs_find(pay));
    TEST_ASSERT_NULL(ffs_find(idx));
    TEST_ASSERT_NOT_NULL(ffs_find(act)); /* the declared clip is 1.7's job  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_TRUE(m.sync_failures >= 1u);
}

/* The other half of the same promise, read off the PERSISTED pair: after a
 * sync pass acked frame 0 only, power loss may leave exactly frame 0's
 * bytes plus exactly frame 0's line — never a line naming a later frame. */
void test_f_durable_pair_matches_durable_acks(void)
{
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    uint8_t buf[1024];
    ffs_node_t *pn;
    ffs_node_t *in;
    int n;
    int lines = 0;
    int i;
    uint8_t cut = 9u;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    ffs_rebase_scripts(); /* count syncs from HERE (qualification excluded) */
    /* frame 0: the cadence pass fires and acks it (payload then index)     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    /* frames 1..2: inside the 1 s cadence, so they stay UNFLUSHED          */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(420u, 1133334ull, &cut));
    TEST_ASSERT_EQUAL_UINT(3u, ffs_call_count(FFS_OP_SYNC)); /* tmp flush +
                                                              * payload +
                                                              * index only  */
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    pn = ffs_find(pay);
    in = ffs_find(idx);
    TEST_ASSERT_EQUAL_UINT32(400u, pn->synced); /* acked payload committed  */
    TEST_ASSERT_EQUAL_UINT32(66u, in->synced);  /* ONLY frame 0's line      */
    /* [R5-1] The un-acked lines are STAGED, not buffered in the file: the
     * index file never gets ahead of the acknowledgement at all, so there
     * is no un-synced tail for a closing sync (or a power loss) to land.
     * (Before the staging fix this read in->size > in->synced.)          */
    TEST_ASSERT_EQUAL_UINT32(in->synced, in->size);
    ffs_power_loss();
    n = ffs_read_back(pay, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(400, n); /* the two unsynced frames vanished      */
    n = ffs_read_back(idx, buf, sizeof(buf) - 1u);
    TEST_ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    for (i = 0; i < n; ++i) {
        if (buf[i] == '\n') { lines++; }
    }
    TEST_ASSERT_EQUAL_INT(1, lines); /* exactly the acked frame             */
    /* and that one line names bytes the durable payload actually holds     */
    TEST_ASSERT_NOT_NULL(strstr((char *)buf,
                                "{\"v\":1,\"seq\":0,\"offset\":0,\"size\":400,"));
    TEST_ASSERT_NULL(strstr((char *)buf, "\"seq\":1,"));
}

/* The unpersisted-age budget (plan v2 M4) had two silent-miss holes that
 * [R3-M1] closes: the window's start was only recorded when the clock
 * happened to answer, so a first dirty append with a dead clock left the
 * budget disarmed (or started late on a later append); and a pass that
 * COMPLETED past the deadline cleared the pending state before either
 * caller looked at it, so the late sync looked like a clean one. */

static void budget_up(const char *boot)
{
    vdog_segment_config_t c;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us;                 /* scriptable writer clock    */
    c.max_unpersisted_us = 500000ull;         /* a real budget              */
    c.sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX;
    strcpy(c.boot_id, boot);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    ffs_rebase_scripts();
}

void test_f_unpersisted_unknown_start_faults(void)
{
    vdog_segment_final_t fin;
    vdog_segment_metrics_t m;
    uint8_t cut = 9u;

    budget_up("88888888888888888888888888888888");
    FFS_wfail_at = 1; /* frame 0 cannot be stamped: no start point exists   */
    FFS_fail_at[FFS_OP_SYNC] = 2; /* and its cadence sync fails (retryable) */
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM;
    /* The window has no provable start and the bytes are still unpersisted:
     * the budget the caller asked for CANNOT be honoured, so the answer is
     * an active fault-close, never a silently skipped budget.             */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_TRUE(m.clock_failures >= 1u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(1u, fin.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_STORAGE_FAULT, (int)fin.close_reason);
}

void test_f_unpersisted_window_from_first_dirty_frame(void)
{
    /* [R3-M1] The window opens at the FIRST frame that became unpersisted
     * and is NEVER re-anchored by a later append. Here every cadence pass
     * stays honest (no injection at all): frame 0 is acked, frames 1..3 are
     * appended inside the 1 s cadence, and the budget is judged from frame
     * 1's stamp — 600 ms later, not from the newest append's 300 ms. Had
     * the timer been re-started by each dirty append, this append would
     * have answered VDOG_OK and the budget would have been missed.       */
    vdog_segment_final_t fin;
    uint8_t cut = 9u;

    budget_up("99999999999999999999999999999999");
    /* frame 0: acked by the cadence pass (clock 1 000 000)                */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    /* frames 1..3: all inside the cadence, so they stay unpersisted. The
     * window opens at frame 1 (clock 1 100 000) and stays there.          */
    FFS_clock += 100000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut));
    FFS_clock += 200000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(420u, 1133334ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    /* +300 ms: 600 000 us since the FIRST dirty frame (only 300 000 since
     * the newest one) — the breach is measured from the anchor.           */
    FFS_clock += 300000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, app1(430u, 1200000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    /* the budget fault-closes ACTIVELY with the storage_fault reason      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(4u, fin.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_STORAGE_FAULT, (int)fin.close_reason);
}

void test_f_unpersisted_late_completion_faults(void)
{
    vdog_segment_final_t fin;
    vdog_segment_metrics_t m;
    uint64_t passes = 0u;
    uint8_t cut = 9u;

    budget_up("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    FFS_fail_at[FFS_OP_SYNC] = 2; /* frame 0's cadence sync fails           */
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT32(0u, vdog_segment_persisted_frames(seg_writer()));
    FFS_clock += 600000ull; /* the window is now long past the deadline     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    passes = m.sync_passes;
    /* The manual sync COMPLETES — and that is exactly the point: the ack
     * is legitimate (the bytes are durable now) but the window was blown,
     * so the verdict must survive the pending-state clear inside the pass.
     * The old code cleared first and checked after: VDOG_OK, still ACTIVE. */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, vdog_segment_sync(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_TRUE(m.sync_passes == passes + 1u); /* the pass DID complete */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(1u, fin.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_STORAGE_FAULT, (int)fin.close_reason);
}

/* ---- Round 4: finalize close-sync, clock-last passes, completion
 * deadlines, and the finalized acknowledgement -------------------------- */

void test_f_finalize_payload_flush_and_close_fail_pair(void)
{
    /* [R4-F1][R5-1] The production close path syncs dirty bytes (the
     * adapter f_sync's before f_close, and f_close syncs again). When
     * finalize's payload flush AND its payload close both fail, the index
     * close that follows must not commit anything the payload does not
     * match. Staging makes that structural: the un-acked frame-1 line is
     * still a writer-side RECORD at this moment, so the durable index
     * stays exactly at the acknowledged boundary with no cleanup truncate
     * to rely on. */
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    uint8_t buf[512];
    ffs_node_t *pn;
    ffs_node_t *in;
    uint32_t acked_index;
    uint32_t lines = 0u;
    int n;
    int i;
    uint8_t cut = 9u;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* acked */
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut)); /* dirty */
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    pn = ffs_find(pay);
    in = ffs_find(idx);
    TEST_ASSERT_NOT_NULL(pn);
    TEST_ASSERT_NOT_NULL(in);
    TEST_ASSERT_EQUAL_UINT32(810u, pn->size);
    TEST_ASSERT_EQUAL_UINT32(400u, pn->synced);
    /* [R5-1] Frame 1's line is STAGED, not in the file: the index handle
     * holds nothing beyond the acknowledged boundary, so the closing
     * syncs have nothing unsafe left to commit — this is the structural
     * form of the [R4-F1] promise (no cleanup truncate involved).      */
    acked_index = in->synced;                /* what frame 0 left durable  */
    TEST_ASSERT_EQUAL_UINT32(acked_index, in->size);
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_SYNC] = 1;  /* finalize's payload flush fails       */
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM;
    FFS_fail_at[FFS_OP_CLOSE] = 1; /* and so does the payload's close      */
    FFS_fail_rc[FFS_OP_CLOSE] = VDOG_SD_DRV_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    /* The payload never went durable...                                   */
    TEST_ASSERT_EQUAL_UINT32(400u, pn->synced);
    /* ...and the index's closing sync never named it: the durable file
     * stays exactly at the acknowledged boundary (the pre-fix code left
     * the un-acked frame-1 line committed here).                          */
    TEST_ASSERT_EQUAL_UINT32(acked_index, in->synced);
    n = ffs_read_back(idx, buf, sizeof(buf));
    TEST_ASSERT_TRUE(n >= 0);
    for (i = 0; i < n; ++i) {
        if (buf[i] == '\n') {
            lines += 1u;
        }
    }
    TEST_ASSERT_EQUAL_UINT32(1u, lines); /* only frame 0's line survived   */
}

void test_f_clock_failure_still_flushes_before_the_ack(void)
{
    /* [R4-F2] A dead writer-clock must cost the acknowledgement, never
     * the flush the card could still take. The pass commits payload then
     * index FIRST and samples the clock on completion; the failure keeps
     * every prior acknowledgement byte-for-byte and leaves the pending
     * window armed (the budget stays fail-safe), and the next healthy
     * pass acks everything the dead-clock pass already wrote. */
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    ffs_node_t *pn;
    ffs_node_t *in;
    vdog_segment_config_t c;
    vdog_segment_metrics_t m;
    uint64_t passes = 0u;
    uint8_t cut = 9u;
    int rc;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us; /* the SCRIPTABLE writer clock: this is the
                               * one a pass stamps with, so FFS_wfail_at
                               * can kill the completion sample alone.    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut)); /* dirty */
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    pn = ffs_find(pay);
    in = ffs_find(idx);
    TEST_ASSERT_NOT_NULL(pn);
    TEST_ASSERT_NOT_NULL(in);
    TEST_ASSERT_EQUAL_UINT32(810u, pn->size);
    TEST_ASSERT_EQUAL_UINT32(400u, pn->synced);
    ffs_rebase_scripts();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    passes = m.sync_passes;
    FFS_wfail_at = 1; /* the manual pass's completion stamp dies          */
    rc = vdog_segment_sync(seg_writer());
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, rc);
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(seg_writer()));
    /* The medium took everything it could: BOTH files are fully committed
     * even though the pass could not be stamped (the pre-fix code skipped
     * every flush on this clock failure).                                 */
    TEST_ASSERT_EQUAL_UINT32(810u, pn->synced);
    TEST_ASSERT_EQUAL_UINT32(in->size, in->synced);
    /* The acknowledgement is untouched: nothing was stamped.              */
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_TRUE(m.clock_failures >= 1u);
    TEST_ASSERT_TRUE(m.sync_failures >= 1u);
    TEST_ASSERT_TRUE(m.sync_passes == passes); /* the pass never completed  */
    /* Recovery: the healthy pass acks what the dead-clock pass wrote.     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_sync(seg_writer()));
    TEST_ASSERT_EQUAL_UINT32(2u, vdog_segment_persisted_frames(seg_writer()));
}

void test_f_deadline_breached_during_the_flush(void)
{
    /* [R4-F4] The deadline is judged on the COMPLETION stamp: a pass that
     * starts inside the window but burns the budget INSIDE the flushes is
     * a breach, not a success. The clock is honest when sampled after the
     * flushes land — and the jump happens mid-pass, which the old
     * pre-flush sample could never observe (it returned VDOG_OK here). */
    vdog_segment_final_t fin;
    vdog_segment_metrics_t m;
    uint64_t passes = 0u;
    uint8_t cut = 9u;
    int rc;

    budget_up("44444444444444444444444444444444"); /* 500 000 us budget    */
    /* Frame 0 lands inside its own pass, so the acknowledgement and the
     * pending state are both clean going in.                              */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    passes = m.sync_passes;
    /* Frame 1 opens the pending window at the CURRENT clock (inside the
     * budget) and stays dirty: the manual pass below is the one that must
     * notice the budget blowing WHILE it works.                           */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut));
    ffs_rebase_scripts();
    /* The pass's PAYLOAD flush is sync #1 of the rebased count: the clock
     * jumps right after it lands — INSIDE the pass, 600 ms past the
     * 500 ms window. A pre-flush clock sample returned a time still inside
     * the budget and let this pass be reported as a success.              */
    FFS_clock_bump_at_sync = 1;
    FFS_clock_bump_us = 600000ull;
    rc = vdog_segment_sync(seg_writer());
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, rc);
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    /* The acknowledgement itself stays legitimate (the bytes ARE durable
     * now) — but the blown window survives the pending-state clear.       */
    TEST_ASSERT_EQUAL_UINT32(2u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_TRUE(m.sync_passes == passes + 1u); /* the pass completed   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(2u, fin.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_STORAGE_FAULT, (int)fin.close_reason);
}

void test_f_finalize_advances_the_persisted_ack(void)
{
    /* [R4-F5] Once finalize's final flushes AND closes have all answered
     * OK, every byte the segment ever buffered is durable — so the
     * acknowledgement must say so. A finalized clip that still reports
     * the older cadence ack makes a power-loss verdict doubt frames the
     * card actually holds. */
    uint32_t before;
    vdog_segment_final_t fin;
    uint8_t cut = 9u;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut));
    before = vdog_segment_persisted_frames(seg_writer());
    TEST_ASSERT_TRUE(before < 2u); /* at most the cadence ack so far       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FINALIZED, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_UINT32(2u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(2u, fin.frame_count);
    /* A new segment starts the acknowledgement over at zero.              */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_UINT32(0u, vdog_segment_persisted_frames(seg_writer()));
}

/* ==================== [R5] durability round 5 ============================ */

static unsigned idx_count_lines(const char *idx)
{
    uint8_t buf[FFS_FILE_CAP];
    unsigned lines = 0u;
    int n = ffs_read_back(idx, buf, sizeof(buf));
    int i;

    TEST_ASSERT_TRUE(n >= 0);
    for (i = 0; i < n; ++i) {
        if (buf[i] == '\n') {
            lines++;
        }
    }
    return lines;
}

void test_f_fatal_payload_flush_leaves_no_dangling_index_line(void)
{
    /* [R5-1] A FATAL payload flush tears the session down UNDER the
     * writer: the driver's fatal path closes the live handles, and the
     * production adapter's close SYNCS a wrote handle before releasing it.
     * Staging makes that safe by construction: frame 0's index line is
     * still a writer-side record when the flush dies, so the closing
     * sync has nothing to commit — an index naming an unsynced JPEG is
     * structurally impossible, with no cleanup truncate to answer in
     * time. */
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    ffs_node_t *pn;
    ffs_node_t *in;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    /* Paths captured BEFORE the fault: the writer refuses current_id in
     * FAULT state, which is itself the point.                             */
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_SYNC] = 2; /* #1 = the publish's own tmp flush,
                                   * #2 = frame 0's cadence PAYLOAD flush  */
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_IO; /* FATAL: session dies     */
    {
        uint8_t cut = 9u;
        int rc = app1(400u, 1000000ull, &cut);
        TEST_ASSERT_TRUE(rc == VDOG_ERR_SEG_SYNC ||
                         rc == VDOG_ERR_SEG_FAULTED); /* the fatal verdict */
    }
    pn = ffs_find(pay);
    in = ffs_find(idx);
    TEST_ASSERT_NOT_NULL(pn);
    TEST_ASSERT_NOT_NULL(in);
    /* The payload's syncing close committed its own bytes during the
     * fatal teardown (f_close flushes dirty bytes) — payload ahead of
     * the index is always a legal state.                                  */
    TEST_ASSERT_EQUAL_UINT32(400u, pn->size);
    TEST_ASSERT_EQUAL_UINT32(400u, pn->synced);
    /* ...and NOTHING ever named them: the index file is empty through the
     * whole fatal teardown, so no syncing close could land a ghost line.  */
    TEST_ASSERT_EQUAL_UINT32(0u, in->size);
    TEST_ASSERT_EQUAL_UINT32(0u, in->synced);
    TEST_ASSERT_EQUAL_UINT32(0u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
}

void test_f_finalize_flush_fail_safe_with_failing_truncates(void)
{
    /* [R5-1] The other illegal face the reviewer named: finalize's payload
     * flush fails AND every index TRUNCATE fails (rc IGNORED, so the old
     * [R4-F1] cleanup silently did nothing). With staging there is no
     * cleanup to fail — frame 1's line never entered the handle, so the
     * syncing closes can only re-commit frame 0's already-acked pair. */
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    ffs_node_t *pn;
    ffs_node_t *in;
    uint8_t cut = 9u;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* acked */
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut)); /* staged */
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    ffs_rebase_scripts();
    FFS_fail_from[FFS_OP_TRUNC] = 1; /* EVERY truncate now fails          */
    FFS_fail_rc[FFS_OP_TRUNC] = VDOG_SD_DRV_IO;
    FFS_fail_at[FFS_OP_SYNC] = 1; /* finalize's payload flush fails        */
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    pn = ffs_find(pay);
    in = ffs_find(idx);
    TEST_ASSERT_NOT_NULL(pn);
    TEST_ASSERT_NOT_NULL(in);
    /* The payload's SYNCING CLOSE committed its own bytes on the way out
     * (f_close flushes dirty bytes) — a payload AHEAD of the index is the
     * legal direction. The safety claim is the index:                     */
    TEST_ASSERT_EQUAL_UINT32(810u, pn->synced);
    /* ...and the durable index stays EXACTLY at the acked line boundary:
     * one line, fully synced, naming nothing the medium does not hold.    */
    TEST_ASSERT_EQUAL_UINT32(in->size, in->synced);
    TEST_ASSERT_EQUAL_UINT(1u, idx_count_lines(idx));
}

void test_f_stage_overflow_drains_through_a_pass(void)
{
    /* [R5-1] The staging buffer is FIXED memory: VDOG_SEG_IDX_STAGE_MAX
     * records. An append that would overflow it commits a pass FIRST (the
     * payload of everything staged is already written), so the backlog is
     * bounded and never unbounded. Every line is REGENERATED byte-for-byte
     * at emit time, so the digests the finalized record carries still match
     * the file the card holds after 64 drains-worth of staging. */
    vdog_segment_final_t fin;
    vdog_segment_metrics_t m;
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    uint8_t buf[8192];
    char sha[VDOG_SHA256_HEX_CHARS + 1u];
    int n;
    int k;
    uint8_t cut = 9u;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    for (k = 0; k < 70; ++k) { /* crosses the 64-record stage cap         */
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              app1(100u, 1000000ull + (uint64_t)k * 10000ull, &cut));
        TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE,
                              vdog_segment_state(seg_writer()));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_sync(seg_writer()));
    TEST_ASSERT_EQUAL_UINT32(70u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(70u, fin.frame_count);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(70u, m.frames_retained);
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    TEST_ASSERT_EQUAL_UINT32(7000u, node_size(pay));
    TEST_ASSERT_EQUAL_UINT(70u, idx_count_lines(idx));
    n = ffs_read_back(pay, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(7000, n);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(buf, (size_t)n, sha));
    TEST_ASSERT_EQUAL_STRING(sha, fin.payload_sha256);
    n = ffs_read_back(idx, buf, sizeof(buf));
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(buf, (size_t)n, sha));
    TEST_ASSERT_EQUAL_STRING(sha, fin.index_sha256); /* byte-exact lines   */
    TEST_ASSERT_EQUAL_UINT64((uint64_t)n, fin.index_bytes);
}

void test_f_finalize_deadline_breach_records_storage_fault(void)
{
    /* [R5-3] Explicit-close face: the final flushes are a durability
     * verdict like any cadence pass's, so a window that blows the budget
     * WHILE finalize's flushes run must never be recorded under the
     * caller's SHUTDOWN reason. The clock jump lands mid-finalize (sync
     * #1 = the payload flush): the completion stamp sees it, the record
     * says storage_fault, and the writer faults like durability_check's
     * fault-close — while the honest acknowledgement (the bytes ARE
     * durable) and the record itself survive. */
    vdog_segment_final_t fin;
    uint8_t cut = 9u;

    budget_up("55555555555555555555555555555555");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* acked */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut)); /* dirty */
    ffs_rebase_scripts();
    FFS_clock_bump_at_sync = 1; /* the clock burns the budget DURING the   *
                                 * final flushes: 600 ms > 500 ms budget    */
    FFS_clock_bump_us = 600000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(2u, fin.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_STORAGE_FAULT,
                          (int)fin.close_reason);
}

void test_f_finalize_within_budget_keeps_caller_reason(void)
{
    /* [R5-3] Control: a healthy finalize (dirty frames, honest clock, no
     * jump) must NOT growl — the budget check is fail-closed, not
     * fail-happy: caller reason preserved, FINALIZED state, ack advanced. */
    vdog_segment_final_t fin;
    uint8_t cut = 9u;

    budget_up("66666666666666666666666666666666");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FINALIZED,
                          vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_UINT32(2u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_SHUTDOWN, (int)fin.close_reason);
    TEST_ASSERT_EQUAL_UINT32(2u, fin.frame_count);
}

void test_f_cutover_deadline_breach_records_storage_fault(void)
{
    /* [R5-3] Cutover face: the same shared finalization path decides the
     * reason, so a SIZE cutover whose final flushes blow the budget is
     * recorded storage_fault, NOT size — otherwise the durability fact is
     * mislabeled as an ordinary cutover and 1.6 harvests it as one. */
    vdog_segment_config_t c;
    vdog_segment_final_t fin;
    uint8_t cut = 9u;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us;
    c.max_unpersisted_us = 500000ull;
    c.sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX;
    c.frame_limit = 2u; /* the cutover is forced by the frame budget      */
    strcpy(c.boot_id, "77777777777777777777777777777777");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* acked */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut)); /* staged */
    ffs_rebase_scripts();
    FFS_clock_bump_at_sync = 1; /* the cutover's final flush burns 600 ms  */
    FFS_clock_bump_us = 600000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC,
                          app1(420u, 1133333ull, &cut)); /* forces cutover */
    /* [R6-4] The storage-fault record WAS published — *cut must say so
     * even though the verdict is an error: a caller checking *cut may
     * never miss a finalized record. */
    TEST_ASSERT_EQUAL_UINT(1u, cut);
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(2u, fin.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_STORAGE_FAULT,
                          (int)fin.close_reason);
}

void test_f_sync_cadence_anchored_at_pass_start(void)
{
    /* [R5-4] Media v1 §5.3 says "at least once a second": the interval
     * between sync STARTS must never exceed sync_period_us. Anchoring
     * last_sync on the pass COMPLETION stamp made each gap grow by the
     * flush duration — a 200 ms flush + 350 ms append cadence silently
     * pushed the next pass past the period (the old code skipped every
     * pass from frame 1 on: persisted stalled at 1). With the cadence
     * anchored at the pass START, every due append fires its pass. The
     * completion clock keeps owning the deadline (pinned by
     * test_f_deadline_breached_during_the_flush). */
    vdog_segment_config_t c;
    vdog_segment_metrics_t m;
    uint8_t cut = 9u;
    int k;

    seg_up_card();
    seg_default_cfg(&c);
    c.sync_period_us = 300000u;    /* 300 ms cadence                       */
    c.max_unpersisted_us = 5000000ull;
    strcpy(c.boot_id, "88888888888888888888888888888888");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* acked */
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    /* Every successful sync costs 100 ms: one pass = payload sync +
     * index sync = 200 ms of flush duration.                               */
    FFS_clock_bump_every_us = 100000ull;
    for (k = 1; k <= 5; ++k) {
        FFS_clock += 350000ull; /* append cadence < period + flush cost   */
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              app1(400u, 1000000ull + (uint64_t)k * 350000ull, &cut));
        /* Non-drift: THIS append's pass ran and acked, every time.        */
        TEST_ASSERT_EQUAL_UINT32((uint32_t)(k + 1),
                                 vdog_segment_persisted_frames(seg_writer()));
        TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE,
                              vdog_segment_state(seg_writer()));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(6u, m.sync_passes); /* 1 + 5, none skipped    */
    FFS_clock_bump_every_us = 0ull;
}

/* ==================== [R6] emitted-boundary & drain budgets ============== */

static unsigned idx_count_seq(const char *idx, uint32_t seq)
{
    uint8_t buf[FFS_FILE_CAP];
    char needle[32];
    const char *p;
    unsigned n = 0u;
    int r = ffs_read_back(idx, buf, sizeof(buf));
    TEST_ASSERT_TRUE(r >= 0);
    buf[r] = '\0';
    sprintf(needle, "\"seq\":%u,", (unsigned)seq);
    for (p = strstr((const char *)buf, needle); p != NULL;
         p = strstr(p + 1u, needle)) {
        n++;
    }
    return n;
}

void test_f_partial_rollback_after_lost_batch_keeps_pairing(void)
{
    /* [R6-1] Chained failure: batch 1 (frames 1-2) is EMITTED, then its
     * index flush fails — the records leave staging while the ack stays
     * behind. Batch 2 (frames 3-4) then hits a PARTIAL index write: the
     * rollback must truncate to the real emitted boundary (end of batch
     * 1), never to the older acknowledgement — erasing batch 1 while the
     * digest snapshot still covered it would certify the wrong byte
     * count and digest at finalize. Retry lands everything; the finalized
     * index_bytes and index_sha256 must match the file byte-for-byte. */
    vdog_segment_final_t fin;
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    uint8_t buf[FFS_FILE_CAP];
    char sha[VDOG_SHA256_HEX_CHARS + 1u];
    uint8_t cut = 9u;
    int n;
    uint32_t k;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* acked */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut)); /* staged */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(420u, 1133333ull, &cut)); /* staged */
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_SYNC] = 2; /* #1 payload flush OK, #2 index flush
                                   * FAILS: batch 1 emitted-but-unacked   */
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, vdog_segment_sync(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    /* Batch 1 IS in the file (emitted), though the ack has not moved.    */
    TEST_ASSERT_EQUAL_UINT(3u, idx_count_lines(idx));
    /* More frames stage behind it.                                        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(430u, 1200000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(440u, 1266667ull, &cut));
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_SYNC] = 0; /* this pass must die on the WRITE, not
                                   * on a still-armed flush failure        */
    FFS_write_short_at = 1; /* batch 2's first line short-commits         */
    FFS_write_short_n = 3;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, vdog_segment_sync(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(seg_writer()));
    /* The rollback kept batch 1 intact: still exactly its three lines.   */
    TEST_ASSERT_EQUAL_UINT(3u, idx_count_lines(idx));
    FFS_write_short_at = 0;
    FFS_fail_at[FFS_OP_SYNC] = 0; /* the retry runs clean                   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_sync(seg_writer())); /* retry */
    TEST_ASSERT_EQUAL_UINT32(5u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(5u, fin.frame_count);
    n = ffs_read_back(idx, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_UINT64((uint64_t)n, fin.index_bytes); /* byte count */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(buf, (size_t)n, sha));
    TEST_ASSERT_EQUAL_STRING(sha, fin.index_sha256);        /* digest     */
    TEST_ASSERT_EQUAL_UINT(5u, idx_count_lines(idx));
    for (k = 0u; k < 5u; ++k) { /* every line exactly once, sequential    */
        TEST_ASSERT_EQUAL_UINT(1u, idx_count_seq(idx, k));
    }
    n = ffs_read_back(pay, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(2100, n);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(buf, (size_t)n, sha));
    TEST_ASSERT_EQUAL_STRING(sha, fin.payload_sha256);
}

void test_f_emit_rollback_failure_faults_closed(void)
{
    /* [R6-1] A partial emit whose rollback CANNOT be verified (the index
     * truncate fails) must never leave an ACTIVE writer to retry on an
     * unverified file boundary: the checked truncate/seek return codes
     * FAULT the writer on the spot, and the acknowledgement is frozen. */
    char idx[VDOG_SD_PATH_MAX + 32u];
    uint8_t cut = 9u;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* acked */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut)); /* staged */
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    ffs_rebase_scripts();
    FFS_write_short_at = 1; /* the emit's first line short-commits        */
    FFS_write_short_n = 3;
    FFS_fail_from[FFS_OP_TRUNC] = 1; /* AND the rollback cannot truncate   */
    FFS_fail_rc[FFS_OP_TRUNC] = VDOG_SD_DRV_NO_MEM;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, vdog_segment_sync(seg_writer()));
    /* Fail-closed: FAULT, not ACTIVE — no retry on sand.                  */
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED,
                          app1(420u, 1133333ull, &cut)); /* frozen forever */
}

/* Fill the 64-record stage: frame 0 is acknowledged by its own first
 * cadence pass (no anchor => always due), so 65 appends leave EXACTLY
 * the 64 un-acked lines staged behind it. */
static void stage_full_stage(uint32_t len, uint64_t clock_step_us)
{
    uint8_t cut = 9u;
    int k;

    for (k = 0; k < 65; ++k) {
        FFS_clock += clock_step_us;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              app1(len, 1000000ull + (uint64_t)k * 10000ull, &cut));
    }
}

void test_f_full_stage_drain_faults_on_retry_budget(void)
{
    /* [R6-2] Bounded-drain-failure face: with the stage full, EVERY
     * append forces a drain; when the payload flush keeps failing, the
     * old code returned VDOG_ERR_SEG_SYNC forever WITHOUT ever running
     * durability_check — sync_retry_limit was unreachable, so the writer
     * livelocked accepting appends past its retry budget. The forced
     * drain now pays the same budget as any pass: exceeding the limit
     * fault-closes with a storage_fault record, and the incoming frame's
     * bytes are never written. */
    vdog_segment_config_t c;
    vdog_segment_final_t fin;
    vdog_segment_metrics_t m;
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    uint8_t cut = 9u;
    int k;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us;
    c.sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX; /* cadence idle  */
    c.max_unpersisted_us = 1000000000ull; /* age face deliberately loose   */
    c.sync_retry_limit = 1u;              /* two bounded failures, then OUT */
    strcpy(c.boot_id, "a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    stage_full_stage(100u, 0ull); /* 64 frames staged, none acked         */
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    ffs_rebase_scripts();
    FFS_fail_from[FFS_OP_SYNC] = 1; /* every drain's payload flush fails   */
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM; /* bounded, card alive */
    for (k = 0; k < 64; ++k) { /* the retry-limit face must fire long
                                * before this loop ever ends               */
        int rc = app1(100u, 2000000ull + (uint64_t)k * 10000ull, &cut);
        if (rc == VDOG_OK) {
            char msg[64];
            sprintf(msg, "drain-failing append k=%d rc=%d", k, rc);
            TEST_FAIL_MESSAGE(msg);
        }
        if (vdog_segment_state(seg_writer()) == VDOG_SEGMENT_FAULT) {
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    /* Only frame 0's first-pass acknowledgement ever landed: the drains
     * all died on the payload flush, so the stage never emitted.          */
    TEST_ASSERT_TRUE(vdog_segment_persisted_frames(seg_writer()) == 1u);
    TEST_ASSERT_EQUAL_UINT64(65u * 100ull, (uint64_t)node_size(pay));
    TEST_ASSERT_EQUAL_UINT(1u, idx_count_lines(idx)); /* only frame 0      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_TRUE(m.sync_failures >= 3u); /* the streak that broke the
                                              * limit did the job          */
    /* The fault-close's own finalize flush is scripted to fail too, so no
     * record could be published — the FAULT verdict itself is the promise
     * (the record face with a publishable close is pinned by the
     * past-deadline drain test below).                                    */
    (void)fin;
}

void test_f_full_stage_drain_faults_on_age_budget(void)
{
    /* [R6-2] Age face: same full-stage forced drain, generous retry
     * budget, but the unpersisted window has aged past
     * max_unpersisted_us while the drains keep failing. The durability
     * check the drain now owes fault-closes immediately instead of
     * accepting the incoming frame on a blown budget. */
    vdog_segment_config_t c;
    vdog_segment_final_t fin;
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    uint8_t cut = 9u;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us;
    c.sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX;
    c.max_unpersisted_us = 300000ull; /* 300 ms window                     */
    c.sync_retry_limit = 100u;        /* retry face deliberately loose     */
    strcpy(c.boot_id, "b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    stage_full_stage(100u, 1000ull); /* clock advances 1 ms per frame     */
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    ffs_rebase_scripts();
    FFS_fail_from[FFS_OP_SYNC] = 1;
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM;
    FFS_clock += 400000ull; /* the window is now 463 ms > 300 ms          */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC,
                          app1(100u, 2000000ull, &cut)); /* forced drain  */
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    TEST_ASSERT_TRUE(vdog_segment_persisted_frames(seg_writer()) == 1u);
    /* No byte of the rejected frame landed on the card, and the stage
     * never emitted behind the failing drains.                            */
    TEST_ASSERT_EQUAL_UINT64(65u * 100ull, (uint64_t)node_size(pay));
    TEST_ASSERT_EQUAL_UINT(1u, idx_count_lines(idx));
    (void)fin;
}

void test_f_full_stage_drain_past_deadline_rejects_frame(void)
{
    /* [R6-2] Successful-drain face: the drain commits and acks, but its
     * COMPLETION stamp lands past the deadline (clock jumps 600 ms
     * mid-flush against a 500 ms budget) and latches the verdict. The
     * writer must refuse the INCOMING frame before writing a single
     * byte of it — payload and index stay exactly as the drain left
     * them, and the overdue verdict is recorded as storage_fault. */
    vdog_segment_config_t c;
    vdog_segment_final_t fin;
    vdog_segment_metrics_t m;
    char pay[VDOG_SD_PATH_MAX + 32u];
    char idx[VDOG_SD_PATH_MAX + 32u];
    uint8_t cut = 9u;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us;
    c.sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX;
    c.max_unpersisted_us = 500000ull; /* the classic 500 ms budget         */
    strcpy(c.boot_id, "c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3c3");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    stage_full_stage(100u, 0ull);
    seg_path(pay, sizeof(pay), "video.mjpg.part");
    seg_path(idx, sizeof(idx), "frames.jsonl.part");
    ffs_rebase_scripts();
    FFS_clock_bump_at_sync = 1; /* the drain's payload flush burns 600 ms  */
    FFS_clock_bump_us = 600000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, app1(100u, 2000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    /* [R7-3] No cutover ran, but the overdue verdict fault-closed WITH a
     * published storage_fault record — *cut follows publication on the
     * forced-drain face too, exactly as on a direct cutover.          */
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)cut);
    /* The drain completed honestly...                                     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_TRUE(m.sync_passes == 2u); /* frame 0's pass + the drain   */
    TEST_ASSERT_EQUAL_UINT64(65u * 100ull, (uint64_t)node_size(pay));
    TEST_ASSERT_EQUAL_UINT(65u, idx_count_lines(idx));
    /* ...but the 66th frame was rejected BEFORE its bytes were written:
     * no payload growth and no line 65 behind it.                        */
    TEST_ASSERT_EQUAL_UINT(0u, idx_count_seq(idx, 65u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(65u, fin.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_STORAGE_FAULT,
                          (int)fin.close_reason);
}

void test_f_cutover_failed_finalize_leaves_cut_clear(void)
{
    /* [R6-4] The other half of the contract: when cutover finalize never
     * PUBLISHED a record (its final flush failed), *cut must stay 0 —
     * cut tracks publication, not the attempt. */
    vdog_segment_config_t c;
    uint8_t cut = 9u;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us;
    c.sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX;
    c.frame_limit = 2u;
    strcpy(c.boot_id, "d4d4d4d4d4d4d4d4d4d4d4d4d4d4d4d4");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* acked */
    cut = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1066667ull, &cut)); /* staged */
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_SYNC] = 1; /* finalize's payload flush fails        */
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC,
                          app1(420u, 1133333ull, &cut)); /* forces cutover */
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)cut); /* nothing was published    */
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
}

/* ============ [R7] terminal fault, unknown start, uniform *cut =========== */

void test_f_terminal_fault_preserved_over_drain_budget(void)
{
    /* [R7-1] The full-stage forced drain dies the way R6-1b does —
     * payload flush OK, index emit short-commits, and the rollback's
     * truncate FAILS, so the writer terminal-FAULTs with both handles
     * closed. The age budget is meanwhile expired (the clock advanced
     * past max_unpersisted_us while 64 records sat staged). R6 ran
     * durability_check on top of that terminal FAULT: its budget path
     * called finalize_segment, which skipped every flush (handles were
     * closed), advanced persisted_frames, and PUBLISHED a bogus record
     * whose digests matched nothing on the card. [R7-1] preserves the
     * terminal verdict: no finalize, no record, no ack movement. */
    vdog_segment_config_t c;
    vdog_segment_final_t fin;
    uint8_t cut = 9u;
    int rc;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us;
    c.sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX; /* cadence idle  */
    c.max_unpersisted_us = 500000ull;                      /* 500 ms budget */
    strcpy(c.boot_id, "e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5e5");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    stage_full_stage(100u, 0ull); /* 65 frames: frame 0 acked, 64 staged   */
    FFS_clock += 600000ull; /* the staged window is now 600 ms > 500 ms    */
    ffs_rebase_scripts();
    FFS_write_short_at = 1; /* the drain's first index line short-commits  */
    FFS_write_short_n = 3;
    FFS_fail_from[FFS_OP_TRUNC] = 1; /* and the rollback cannot verify      */
    FFS_fail_rc[FFS_OP_TRUNC] = VDOG_SD_DRV_NO_MEM; /* card itself stays OK  */
    rc = app1(100u, 2000000ull, &cut); /* forces the doomed drain           */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED, rc);
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    /* No record was ever published — the bogus finalize is unreachable:
     * neither the writer's ledger nor a harvestable record moved.       */
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)cut); /* [R7-3] no publish, no cut */
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)seg_writer()->has_final);
    TEST_ASSERT_EQUAL_UINT64(0ull, seg_writer()->segments_published);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE, /* nothing to harvest          */
                          vdog_segment_finalized(seg_writer(), &fin));
    /* The acknowledgement froze at frame 0 — it did NOT run up to seq.   */
    TEST_ASSERT_EQUAL_UINT32(1u, vdog_segment_persisted_frames(seg_writer()));
    /* The card is fine: this FAULT is the writer's own terminal verdict,
     * not a dead session — and it is FINAL.                              */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(seg_sd()));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_FAULTED, app1(100u, 2066667ull, &cut));
}

void test_f_unknown_start_faults_when_not_due(void)
{
    /* [R7-2a] The first dirty frame cannot be stamped (have_dirty = 1,
     * have_unpersisted = 0, unknown start) and cadence is NOT due. The
     * old append gate keyed on have_unpersisted, so durability_check
     * never ran and the writer accepted frames forever on a budget it
     * could never prove. The gate keys on have_dirty now: the very next
     * append fault-closes with a published storage_fault record — and
     * [R7-3] *cut follows that publication on this face too. */
    vdog_segment_config_t c;
    vdog_segment_final_t fin;
    vdog_segment_metrics_t m;
    uint8_t cut = 9u;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us;
    c.sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX; /* never due     */
    c.max_unpersisted_us = 500000ull;
    strcpy(c.boot_id, "f6f6f6f6f6f6f6f6f6f6f6f6f6f6f6f6");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* acked   */
    FFS_wfail_at = (int)FFS_wnow_calls + 1; /* THIS frame's stamp dies       */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, app1(410u, 1066667ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_TRUE(m.clock_failures >= 1u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(2u, fin.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_STORAGE_FAULT, (int)fin.close_reason);
    /* [R7-3] the budget fault-close PUBLISHED — the caller must see it.  */
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)cut);
}

void test_f_unknown_start_latched_at_sync_ack(void)
{
    /* [R7-2b] Same unknown-start window, but cadence IS due when it
     * opens, so the very same append commits AND acknowledges it: the
     * old do_sync_pass cleared the pending bookkeeping, durability_check
     * then saw nothing dirty, and the unprovable window vanished —
     * VDOG_OK, ACTIVE, no record, ever. Now the ack latches the breach
     * BEFORE clearing, and the check that follows fault-closes with a
     * storage_fault record. */
    vdog_segment_config_t c;
    vdog_segment_final_t fin;
    vdog_segment_metrics_t m;
    uint8_t cut = 9u;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us;
    c.sync_period_us = 100000u;            /* due again 100 ms later        */
    c.max_unpersisted_us = 500000ull;
    strcpy(c.boot_id, "07070707070707070707070707070707");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* acked   */
    FFS_clock += 150000ull;                /* next pass is due               */
    FFS_wfail_at = (int)FFS_wnow_calls + 1; /* THIS frame's stamp dies        */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, app1(410u, 1150000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    /* The pass really ran and really acknowledged — clearing happened,
     * and the breach was latched ON the clear, not skipped by it.        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_TRUE(m.sync_passes >= 2u);
    TEST_ASSERT_TRUE(m.clock_failures >= 1u);
    TEST_ASSERT_EQUAL_UINT32(2u, vdog_segment_persisted_frames(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(2u, fin.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_STORAGE_FAULT, (int)fin.close_reason);
    /* [R7-3] published on the cadence face => *cut says so.              */
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)cut);
}

/* ============ [R8-1] double-publish handoff FIFO ========================= */

/* Verify record r's payload/index digests and byte counts against the
 * files under r.clip_dir (the record is its own pointer to the card). */
static void assert_record_matches_files(const vdog_segment_final_t *r,
                                        uint32_t payload_expect)
{
    char path[VDOG_SD_PATH_MAX + 32u];
    uint8_t buf[FFS_FILE_CAP];
    char sha[VDOG_SHA256_HEX_CHARS + 1u];
    int n;

    sprintf(path, "%s/video.mjpg.part", r->clip_dir);
    n = ffs_read_back(path, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT((int)payload_expect, n);
    TEST_ASSERT_EQUAL_UINT64((uint64_t)n, r->payload_bytes);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(buf, (size_t)n, sha));
    TEST_ASSERT_EQUAL_STRING(sha, r->payload_sha256);
    sprintf(path, "%s/frames.jsonl.part", r->clip_dir);
    n = ffs_read_back(path, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_UINT64((uint64_t)n, r->index_bytes);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(buf, (size_t)n, sha));
    TEST_ASSERT_EQUAL_STRING(sha, r->index_sha256);
}

void test_f_double_publish_keeps_both_records(void)
{
    /* [R8-1] One append, two publications: the frame-count cutover
     * freezes segment 1 into the handoff (cutover reason), the fresh
     * segment's first dirty frame cannot be stamped, and the very same
     * append then fault-closes segment 2 with a storage_fault record.
     * R7 stored both into ONE slot: the caller saw *cut == 1 but
     * vdog_segment_finalized() could only ever return the second —
     * segment 1's metadata was permanently lost for Stage 1.6. The
     * 2-slot FIFO keeps BOTH, drainable in capture order with accurate
     * byte counts and digests against the card. */
    vdog_segment_config_t c;
    vdog_segment_final_t r1, r2;
    vdog_segment_metrics_t m;
    char id1[VDOG_SEG_ID_CHARS + 1u];
    char dir1[VDOG_SD_PATH_MAX + 1u];
    uint8_t cut = 9u;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us;
    c.sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX; /* cadence idle  */
    c.max_unpersisted_us = 500000ull;
    c.frame_limit = 2u;                     /* cut over after 2 frames     */
    strcpy(c.boot_id, "11111111111111111111111111111111");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* acked  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1066667ull, &cut)); /* staged */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_current_id(seg_writer(), id1, dir1));
    /* The crossing frame: cutover publishes record 1 (its [R5-3] final
     * stamp consumes writer-clock call #1 and answers OK), then the
     * fresh segment's first dirty stamp — call #2 — dies [R7-2 latches
     * the breach on the acking pass] and the budget check fault-closes. */
    FFS_wfail_at = (int)FFS_wnow_calls + 2;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC, app1(400u, 1133334ull, &cut));
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)cut);
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    /* Peek is STABLE on the OLDEST pending record until consumed [v2 H4]. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &r1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &r2));
    TEST_ASSERT_EQUAL_STRING(r1.clip_id, r2.clip_id); /* one peeked record */
    /* Drain in capture order: the CUTOVER clip first...                  */
    TEST_ASSERT_EQUAL_STRING(id1, r1.clip_id); /* the old segment's ID     */
    TEST_ASSERT_EQUAL_UINT32(2u, r1.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_SIZE, (int)r1.close_reason);
    assert_record_matches_files(&r1, 800u); /* frames 0-1 of segment 1     */
    vdog_segment_finalized_consume(seg_writer());
    /* ...then the storage_fault clip — BOTH recoverable.                 */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &r2));
    TEST_ASSERT_TRUE(strcmp(r2.clip_id, id1) != 0); /* a DIFFERENT clip    */
    TEST_ASSERT_EQUAL_UINT32(1u, r2.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_STORAGE_FAULT, (int)r2.close_reason);
    assert_record_matches_files(&r2, 400u); /* the one frame of segment 2  */
    vdog_segment_finalized_consume(seg_writer());
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE,
                          vdog_segment_finalized(seg_writer(), &r1));
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)seg_writer()->final_q_len);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(0ull, m.final_evictions); /* nothing starved */
}

void test_f_handoff_queue_evicts_oldest_when_starved(void)
{
    /* [R8-1] A caller that never drains must never overflow the bounded
     * queue and never be silently corrupted: the THIRD handoff evicts
     * the OLDEST record and counts it (metrics.final_evictions), the
     * queue keeps the two newest in capture order, and a fresh init
     * starts empty. */
    vdog_segment_config_t c;
    vdog_segment_final_t r;
    vdog_segment_metrics_t m;
    uint8_t cut = 9u;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us;
    c.sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX;
    c.max_unpersisted_us = 0ull;           /* budgets off: pure cutovers  */
    c.frame_limit = 1u;                    /* every new frame cuts over   */
    strcpy(c.boot_id, "22222222222222222222222222222222");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* seg 1 */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1066667ull, &cut)); /* rec 1 */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1133334ull, &cut)); /* rec 2 */
    TEST_ASSERT_EQUAL_UINT(2u, (unsigned)seg_writer()->final_q_len);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1200001ull, &cut)); /* rec 3 */
    TEST_ASSERT_EQUAL_UINT(2u, (unsigned)seg_writer()->final_q_len); /* no overflow */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(1ull, m.final_evictions); /* the oldest went */
    /* What remains are the two NEWEST, oldest-first (capture_order).    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &r));
    TEST_ASSERT_EQUAL_UINT64(1ull, r.capture_order); /* segment 2        */
    TEST_ASSERT_EQUAL_UINT32(1u, r.frame_count);
    vdog_segment_finalized_consume(seg_writer());
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &r));
    TEST_ASSERT_EQUAL_UINT64(2ull, r.capture_order); /* segment 3        */
    vdog_segment_finalized_consume(seg_writer());
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE,
                          vdog_segment_finalized(seg_writer(), &r));
    /* init() starts a fresh writer with an EMPTY queue.                */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE,
                          vdog_segment_finalized(seg_writer(), &r));
}

void test_f_failed_finalize_leaves_queue_untouched(void)
{
    /* [R8-1]/[R1-B2] A finalize that FAILS (the close's flush dies)
     * enqueues NOTHING: the already-queued cutover record survives
     * completely untouched, and after draining it the queue is EMPTY —
     * no half-built record for the failed segment ever appears. */
    vdog_segment_config_t c;
    vdog_segment_final_t r;
    vdog_segment_metrics_t m;
    char id1[VDOG_SEG_ID_CHARS + 1u];
    char dir1[VDOG_SD_PATH_MAX + 1u];
    uint8_t cut = 9u;

    seg_up_card();
    seg_default_cfg(&c);
    c.now_us = ffs_wclock_us;
    c.sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX;
    c.max_unpersisted_us = 500000ull;
    c.frame_limit = 2u;
    strcpy(c.boot_id, "33333333333333333333333333333333");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* acked  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1066667ull, &cut)); /* staged */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_current_id(seg_writer(), id1, dir1));
    /* Crossing frame: segment 1 published (record queued), segment 2
     * starts honestly and its frame 0 is acknowledged.                  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1133334ull, &cut));
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)seg_writer()->final_q_len);
    /* Explicit close of segment 2 whose flush dies: finalize FAILS.     */
    ffs_rebase_scripts();
    FFS_fail_at[FFS_OP_SYNC] = 1;
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_NO_MEM;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_SYNC,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, vdog_segment_state(seg_writer()));
    /* The queued cutover record is COMPLETELY untouched...             */
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)seg_writer()->final_q_len);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &r));
    TEST_ASSERT_EQUAL_STRING(id1, r.clip_id);
    TEST_ASSERT_EQUAL_UINT32(2u, r.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_SIZE, (int)r.close_reason);
    /* ...and nothing of the failed segment was queued.                 */
    vdog_segment_finalized_consume(seg_writer());
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE,
                          vdog_segment_finalized(seg_writer(), &r));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(0ull, m.final_evictions);
}
