/*
 * Stage 1.6 finalizer/publisher battery (docs/plans/1.6-assignment.md
 * §7.1, §8): the seven-step publication pipeline, its frozen canonical
 * manifest (byte-exact against the contract fixtures), the fail-closed
 * validation matrix [B2][M5], the never-mkdir rule [M3], whole-job retry
 * idempotency [B6], the [Q2] step-7 semantics and the incremental drain
 * [Q8]. The 1.5 runner owns setUp/tearDown; this TU shares its fake_fs
 * world and harness (test_vdog_segment/vdog_pub_fixture.h).
 */
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "fake_fs.h"
#include "vdog_catalog.h"
#include "vdog_finalizer.h"
#include "vdog_fixture_manifests.h"
#include "vdog_hash.h"
#include "vdog_pub_fixture.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

extern vdog_segment_t *seg_writer(void);
extern void seg_default_cfg(vdog_segment_config_t *c);
extern uint8_t *seg_frame_buf(void);
extern void seg_mkframe(uint8_t *b, uint32_t len, uint32_t seed);

#define FIN_FW  "0.1.0"
#define FIN_HW  "xiao-esp32s3-sense-proto-a"

#ifdef ESP_PLATFORM
/* [M6] build-only qualification: the 320 KB DRAM budget cannot carry one
 * 2 KB static per case, and these buffers never hold content at once.
 * The HOST battery keeps honest per-case storage.                         */
static uint8_t s_fin_rd[2048];
#define FIN_RD_DECL(name, size) uint8_t *const name = s_fin_rd
#else
#define FIN_RD_DECL(name, size) static uint8_t name[size]
#endif

static void job_for(vdog_publish_job_t *j, const vdog_segment_final_t *f,
                    uint64_t drops)
{
    memset(j, 0, sizeof(*j));
    j->final = f;
    j->firmware_version = FIN_FW;
    j->hardware_revision = FIN_HW;
    j->dropped_frames_total = drops;
}

static int publish(vdog_catalog_t *cat, const vdog_segment_final_t *f,
                   uint64_t drops, vdog_publish_result_t *res)
{
    vdog_publish_job_t job;

    job_for(&job, f, drops);
    return vdog_publish_clip(seg_sd(), cat, &job, res);
}

/* Reads back one of the clip's artifacts; -1 when absent. */
static int clip_read(const vdog_segment_final_t *f, const char *name,
                     uint8_t *out, uint32_t cap)
{
    char path[VDOG_SD_PATH_MAX + 32u];

    pub_path(path, sizeof(path), f->clip_dir, name);
    return ffs_read_back(path, out, cap);
}

static unsigned clip_exists(const vdog_segment_final_t *f, const char *name)
{
    char path[VDOG_SD_PATH_MAX + 32u];

    pub_path(path, sizeof(path), f->clip_dir, name);
    return (ffs_find(path) != NULL) ? 1u : 0u;
}

static unsigned journal_line_count(void)
{
    char text[4096];
    uint32_t i, len = pub_journal_read(text, sizeof(text));
    unsigned lines = 0u;

    for (i = 0u; i < len; ++i) {
        if (text[i] == '\n') {
            lines++;
        }
    }
    return lines;
}

/* ---- G — the canonical manifest, byte for byte ------------------------- */

void test_fin_manifest_matches_baseline_fixture(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    FIN_RD_DECL(buf, 2048u);
    int n;

    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    TEST_ASSERT_EQUAL_UINT32(VDOG_PUB_STEP_ALL, res.steps);
    TEST_ASSERT_EQUAL_INT(VDOG_PUB_NONE, res.failed_step);
    n = clip_read(&f, "manifest.json", buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT((int)VDOG_FIX_MANIFEST_BASELINE_LEN, n);
    /* THE contract oracle: the bytes vdog_publish_clip streamed are the
     * frozen media-v1 fixture, byte for byte (contracts/fixtures/media/
     * valid/baseline/manifest.json).                                      */
    TEST_ASSERT_EQUAL_MEMORY(VDOG_FIX_MANIFEST_BASELINE, buf,
                             VDOG_FIX_MANIFEST_BASELINE_LEN);
    TEST_ASSERT_EQUAL_CHAR('\n', buf[VDOG_FIX_MANIFEST_BASELINE_LEN - 1u]);
    TEST_ASSERT_EQUAL_UINT(1u, clip_exists(&f, "video.mjpg"));
    TEST_ASSERT_EQUAL_UINT(1u, clip_exists(&f, "frames.jsonl"));
    TEST_ASSERT_EQUAL_UINT(0u, clip_exists(&f, "video.mjpg.part"));
    TEST_ASSERT_EQUAL_UINT(0u, clip_exists(&f, "frames.jsonl.part"));
    TEST_ASSERT_EQUAL_UINT(0u, clip_exists(&f, "manifest.json.tmp"));
    TEST_ASSERT_EQUAL_UINT(0u, clip_exists(&f, "active.json"));
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.publishes);
    TEST_ASSERT_EQUAL_UINT(1u, journal_line_count());
}

void test_fin_manifest_matches_clock_unknown_fixture(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    FIN_RD_DECL(buf, 2048u);
    char text[1024];
    int n;

    pub_up_root(&cat);
    pub_final_clock_unknown(&f);
    pub_seed_handoff(&f, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    n = clip_read(&f, "manifest.json", buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT((int)VDOG_FIX_MANIFEST_CLOCK_UNKNOWN_LEN, n);
    TEST_ASSERT_EQUAL_MEMORY(VDOG_FIX_MANIFEST_CLOCK_UNKNOWN, buf,
                             VDOG_FIX_MANIFEST_CLOCK_UNKNOWN_LEN);
    /* [B1] the unknown clock answers BOTH nulls, never an empty string.  */
    buf[VDOG_FIX_MANIFEST_CLOCK_UNKNOWN_LEN] = '\0';
    TEST_ASSERT_NOT_NULL(strstr((char *)buf, "\"start_utc\":null"));
    TEST_ASSERT_NOT_NULL(strstr((char *)buf, "\"uncertainty_ms\":null"));
    /* the catalog line agrees with the manifest                           */
    (void)pub_journal_read(text, sizeof(text));
    TEST_ASSERT_NOT_NULL(strstr(text, "\"start_utc\":null"));
    {
        vdog_catalog_entry_t e[4];
        vdog_catalog_page_info_t pi;

        memset(e, 0, sizeof(e));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_page(seg_sd(), &cat, NULL, 4u, e, 4u,
                                                &pi));
        TEST_ASSERT_EQUAL_UINT(1u, pi.n);
        TEST_ASSERT_EQUAL_UINT(0u, strlen(e[0].start_utc)); /* "" => null  */
        TEST_ASSERT_EQUAL_UINT64(1390ull + 211ull, e[0].bytes); /* [B4]    */
        TEST_ASSERT_EQUAL_UINT64(3ull, e[0].frame_count);
        TEST_ASSERT_EQUAL_UINT64(200000ull, e[0].duration_us);
    }
}

void test_fin_manifest_measure_agrees(void)
{
    vdog_publish_job_t job;
    vdog_segment_final_t f;
    uint32_t len = 0u;

    pub_final_baseline(&f);
    job_for(&job, &f, 0ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_manifest_measure(&job, &len));
    TEST_ASSERT_EQUAL_UINT32(VDOG_FIX_MANIFEST_BASELINE_LEN, len);
    pub_final_clock_unknown(&f);
    job_for(&job, &f, 3ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_manifest_measure(&job, &len));
    /* "dropped_frames":3 is the SAME width as the fixture's "0"           */
    TEST_ASSERT_EQUAL_UINT32(VDOG_FIX_MANIFEST_CLOCK_UNKNOWN_LEN, len);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_manifest_measure(NULL, &len));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_manifest_measure(&job,
                                                                      NULL));
}

/* ---- V — the validation matrix [B2][M5]: zero bytes for every refusal --- */

static void expect_refused(vdog_catalog_t *cat, vdog_segment_final_t *f,
                           uint64_t drops, int want)
{
    vdog_publish_result_t res;
    unsigned snap[FFS_OP_COUNT];

    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(want, publish(cat, f, drops, &res));
    TEST_ASSERT_EQUAL_INT(VDOG_PUB_AT_VALIDATE, res.failed_step);
    /* [M5] a claim that could not validate writes NOTHING: no tmp, no
     * rename, no journal line, no probe of any kind.                      */
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
}

void test_fin_validation_matrix(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t base;
    vdog_segment_final_t f;

    pub_up_root(&cat);
    pub_final_baseline(&base);
    /* the control: the untouched record IS publishable                    */
    {
        vdog_publish_result_t res;

        pub_seed_handoff(&base, 1);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &base, 0ull, &res));
    }

#define MUT_BASE(base, stmt)                                                 \
    do {                                                                     \
        base(&f);                                                            \
        (void)(stmt);                                                        \
        expect_refused(&cat, &f, 0ull, VDOG_ERR_INVALID_ARG);                \
    } while (0)
#define MUT(stmt) MUT_BASE(pub_final_baseline, stmt)

    MUT(f.duration_us = f.last_t_us);
    MUT(f.duration_us = f.last_t_us - 1ull);
    MUT(f.duration_us = VDOG_SEG_DURATION_HARD_MAX + 1ull);
    MUT(f.frame_count = 0u);
    MUT(f.frame_count = VDOG_SEG_FRAMES_MAX + 1u);
    MUT(f.payload_bytes = 0ull);
    MUT(f.payload_bytes = VDOG_SEG_PAYLOAD_MAX + 1ull);
    MUT(f.index_bytes = 0ull);
    MUT(f.index_bytes = VDOG_SEG_INDEX_MAX + 1ull);
    MUT(f.recovered = 1u);
    MUT(f.capture_order = VDOG_SEG_UINT53_MAX + 1ull);
    MUT(f.start_boot_us = VDOG_SEG_UINT53_MAX + 1ull);
    MUT(f.close_reason = VDOG_SEG_CLOSE_RECOVERY);
    MUT(f.width = 0u);
    MUT(f.height = (uint16_t)(VDOG_SEG_DIM_MAX + 1u));
    MUT(f.nominal_fps = 0u);
    MUT(f.nominal_fps = (uint16_t)(VDOG_SEG_FPS_MAX + 1u));
    MUT(f.clip_id[0] = 'z');
    MUT(f.clip_id[5] = (f.clip_id[5] == 'a') ? 'b' : 'a'); /* boot mismatch */
    MUT(f.clip_id[41] = 'x');
    MUT(f.payload_sha256[63] = 'g');
    MUT(f.index_sha256[0] = 'G');
    MUT(f.device_id[0] = 'X');
    MUT(f.boot_id[31] = '!');
    MUT(f.clip_dir[40] = 'z');                /* dir no longer names the id */
    MUT_BASE(pub_final_clock_unknown, f.clock.has_utc = 1u); /* unknown must
                                                               * stay null   */
    MUT(f.clock.has_utc = 0u);                /* sntp must carry a stamp     */
    MUT(f.clock.has_uncertainty = 0u);        /* ... and its uncertainty     */
#undef MUT

    /* drop merge [Q3]: the manifest may never claim FEWER drops than the
     * writer measured, and the merged total is what lands on the card.
     * A distinct clip: the control above already published its id.         */
    pub_final_simple(&f, 6u, 6u, 6ull);
    f.dropped_frames = 5ull;
    expect_refused(&cat, &f, 4ull, VDOG_ERR_INVALID_ARG);
    {
        vdog_publish_result_t res;
        FIN_RD_DECL(buf, 2048u);
        int n;

        pub_seed_handoff(&f, 1);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 9ull, &res));
        n = clip_read(&f, "manifest.json", buf, sizeof(buf));
        TEST_ASSERT_TRUE(n > 0);
        buf[n] = '\0';
        TEST_ASSERT_NOT_NULL(strstr((char *)buf, "\"dropped_frames\":9"));
    }
}

void test_fin_argument_gates(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    vdog_publish_job_t job;

    pub_up_root(&cat);
    pub_final_baseline(&f);
    job_for(&job, &f, 0ull);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_publish_clip(NULL, &cat, &job, &res));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_publish_clip(seg_sd(), NULL, &job, &res));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_publish_clip(seg_sd(), &cat, NULL, &res));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_publish_clip(seg_sd(), &cat, &job, NULL));
    job.final = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_publish_clip(seg_sd(), &cat, &job, &res));
    job.final = &f;
    job.firmware_version = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_publish_clip(seg_sd(), &cat, &job, &res));
    job.firmware_version = FIN_FW;
    job.hardware_revision = "bad label!"; /* outside [0-9A-Za-z._+-]        */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_publish_clip(seg_sd(), &cat, &job, &res));
    job.hardware_revision = FIN_HW;
    /* the catalog instance must belong to the session it publishes into   */
    {
        vdog_catalog_t other;

        memcpy(&other, &cat, sizeof(other));
        other.sd = NULL; /* a foreign/uninitialised instance is refused    */
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                              vdog_publish_clip(seg_sd(), &other, &job, &res));
    }
    (void)res;
}
/* ---- P — the pipeline's shape ------------------------------------------ */

void test_fin_publish_step_order_is_pinned(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    char p[VDOG_SD_PATH_MAX + 32u];
    char q[VDOG_SD_PATH_MAX + 32u];
    int i_pay, i_idx, i_tmp, i_man, i_jour, i_rm;

    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    /* The §4.1 order, read out of the driver's own operation log: the two
     * renames, then manifest.tmp written and renamed (the SINGLE
     * publication point), then the journal append, then active.json LAST.
     * A rename is logged under its SOURCE name, so the .part spellings are
     * what the log holds.                                                   */
    pub_path(p, sizeof(p), f.clip_dir, "video.mjpg.part");
    i_pay = ffs_log_find(FFS_OP_RENAME, p, 0u);
    pub_path(p, sizeof(p), f.clip_dir, "frames.jsonl.part");
    i_idx = ffs_log_find(FFS_OP_RENAME, p, 0u);
    pub_path(q, sizeof(q), f.clip_dir, "manifest.json.tmp");
    i_tmp = ffs_log_find(FFS_OP_OPEN, q, 0u);
    i_man = ffs_log_find(FFS_OP_RENAME, q, 0u);
    pub_journal(p, sizeof(p));
    i_jour = (i_man >= 0) ? ffs_log_find(FFS_OP_OPEN, p, (unsigned)(i_man + 1))
                          : -1;
    pub_path(q, sizeof(q), f.clip_dir, "active.json");
    i_rm = ffs_log_find(FFS_OP_REMOVE, q, 0u);
    TEST_ASSERT_TRUE(i_pay >= 0);
    TEST_ASSERT_TRUE(i_idx >= 0);
    TEST_ASSERT_TRUE(i_tmp >= 0);
    TEST_ASSERT_TRUE(i_man >= 0);
    TEST_ASSERT_TRUE(i_jour >= 0);
    TEST_ASSERT_TRUE(i_rm >= 0);
    TEST_ASSERT_TRUE(i_pay < i_idx);  /* payload before index               */
    TEST_ASSERT_TRUE(i_idx < i_tmp);  /* media before the manifest bytes    */
    TEST_ASSERT_TRUE(i_tmp < i_man);  /* written, THEN renamed into place   */
    TEST_ASSERT_TRUE(i_man < i_jour); /* PUBLISHED before journaled [Q2]    */
    TEST_ASSERT_TRUE(i_jour < i_rm);  /* active.json removal is LAST        */
    TEST_ASSERT_EQUAL_UINT32(VDOG_PUB_STEP_ALL, res.steps);
    TEST_ASSERT_EQUAL_INT(VDOG_PUB_NONE, res.failed_step);
    /* and the writer's tree is exactly the published shape                 */
    TEST_ASSERT_EQUAL_UINT(0u, ffs_log_path_used("active.json.tmp"));
}

void test_fin_never_mkdirs(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    unsigned snap[FFS_OP_COUNT];

    pub_up_root(&cat);
    pub_final_baseline(&f);
    /* the clip dir does NOT exist: publish refuses rather than build a
     * tree of its own [M3] — the writer owns the directory.               */
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_FIN_NO_DIR, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_INT(VDOG_PUB_AT_VALIDATE, res.failed_step);
    TEST_ASSERT_EQUAL_UINT(0u, FFS_calls[FFS_OP_MKDIR] -
                                 snap[FFS_OP_MKDIR]); /* ZERO mkdirs       */
    TEST_ASSERT_EQUAL_UINT(0u, FFS_calls[FFS_OP_OPEN] - snap[FFS_OP_OPEN]);
}

void test_fin_chunking_stays_bounded(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;

    pub_up_root(&cat);
    pub_final_clock_unknown(&f);
    pub_seed_handoff(&f, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    /* no whole-manifest buffer: the biggest window the driver ever saw is
     * one 512-byte chunk (plan §1 "no whole-segment buffer, zero heap").  */
    TEST_ASSERT_TRUE(FFS_max_write_len <= 512u);
    /* and the session leaves NOTHING open behind                           */
    TEST_ASSERT_EQUAL_UINT(0u, pub_node_open_total());
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_dir_open_count(seg_sd()));
}

static const char *const REASON_NAMES[] = {
    "duration", "size", "settings", "clock_change", "shutdown",
    "storage_fault", "ota"
};

void test_fin_close_reasons_render(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    char text[4096];
    char needle[48];
    size_t i;

    pub_up_root(&cat);
    for (i = 0u; i < sizeof(REASON_NAMES) / sizeof(REASON_NAMES[0]); ++i) {
        pub_final_simple(&f, (unsigned)i, (unsigned)i, (uint64_t)i);
        f.close_reason = (vdog_seg_close_reason_t)i;
        pub_seed_handoff(&f, 1);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
        TEST_ASSERT_EQUAL_UINT(1u, clip_exists(&f, "manifest.json"));
        (void)pub_journal_read(text, sizeof(text));
        sprintf(needle, "\"close_reason\":\"%s\"", REASON_NAMES[i]);
        TEST_ASSERT_NOT_NULL(strstr(text, needle));
        sprintf(needle, "\"close_reason\":\"%s\"", REASON_NAMES[i]);
        TEST_ASSERT_NOT_NULL(strstr(text, needle));
    }
    TEST_ASSERT_EQUAL_UINT(7u, journal_line_count());
    /* "recovery" is Stage 1.7's word, never 1.6's [B2]                     */
    pub_final_simple(&f, 9u, 9u, 9ull);
    f.close_reason = VDOG_SEG_CLOSE_RECOVERY;
    expect_refused(&cat, &f, 0ull, VDOG_ERR_INVALID_ARG);
}

/* ---- R — whole-job retry from every partial state [B6] ----------------- */

void test_fin_republish_is_idempotent(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    FIN_RD_DECL(buf, 2048u);
    int n1, n2;

    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    n1 = clip_read(&f, "manifest.json", buf, sizeof(buf));
    /* [B6] the whole job runs again from the FINISHED state: every step
     * is a verified no-op and the result is still success.                */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    TEST_ASSERT_EQUAL_UINT32(VDOG_PUB_STEP_ALL, res.steps);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    n2 = clip_read(&f, "manifest.json", buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(n1, n2);
    TEST_ASSERT_EQUAL_MEMORY(VDOG_FIX_MANIFEST_BASELINE, buf,
                             VDOG_FIX_MANIFEST_BASELINE_LEN);
    TEST_ASSERT_EQUAL_UINT64(2ull, cat.metrics.republishes);
    TEST_ASSERT_EQUAL_UINT(1u, journal_line_count()); /* never duplicated   */
}

void test_fin_republish_mismatch_fails_closed(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    FIN_RD_DECL(buf, 2048u);
    ffs_node_t *node;
    char path[VDOG_SD_PATH_MAX + 32u];
    int n;

    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    pub_path(path, sizeof(path), f.clip_dir, "manifest.json");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->data[40] = (uint8_t)(node->data[40] ^ 0x20u); /* same length     */
    node->synced = node->size;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_FIN_REPUBLISH_MISMATCH,
                          publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_INT(VDOG_PUB_AT_TMP, res.failed_step);
    /* FAIL CLOSED: the published manifest is NEVER rewritten, whatever
     * the caller believes [B6].                                            */
    n = clip_read(&f, "manifest.json", buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT((int)node->size, n);
    TEST_ASSERT_EQUAL_UINT8((uint8_t)(VDOG_FIX_MANIFEST_BASELINE[40] ^ 0x20u),
                            buf[40]);
    /* a length change is caught even more cheaply                          */
    node->size -= 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_FIN_REPUBLISH_MISMATCH,
                          publish(&cat, &f, 0ull, &res));
}

/* ---- [R2] the manifest readback failure matrix -------------------------- */

/* Step 5 is the pipeline's only "prove the bytes the volume ALREADY has are
 * the canonical bytes" seam, and it has three distinct failure faces. Two of
 * them pinned a verdict bug: an SD fault during the readback was reported as
 * VDOG_ERR_FIN_REPUBLISH_MISMATCH — a PERMANENT corruption verdict — on a
 * card that had merely failed one bounded read or one bounded close. A
 * half-read file proves NOTHING about its content, and a bounded teardown
 * failure may never displace the verdict the bytes already gave. */
void test_fin_manifest_readback_sd_failure_matrix(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    ffs_node_t *node;
    char path[VDOG_SD_PATH_MAX + 32u];
    int rc;

    /* (a) THE READBACK READ FAILS. The already-published manifest is the
     * only file this job opens (the renames before it are stat-only), so the
     * scripted read IS the step-5 read and no other.                        */
    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    pub_path(path, sizeof(path), f.clip_dir, "manifest.json");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    {
        const uint8_t keep = node->data[40];

        /* BOUNDED (state-preserving) driver face: the card refuses THIS op
         * and stays QUALIFIED, which is the face where "we could not tell"
         * is the only honest verdict. A fatal face would tear the session
         * down (a different, already-pinned path).                          */
        FFS_fail_at[FFS_OP_READ] = (int)(ffs_call_count(FFS_OP_READ) + 1u);
        FFS_fail_rc[FFS_OP_READ] = VDOG_SD_DRV_DENIED;
        rc = publish(&cat, &f, 0ull, &res);
        FFS_fail_at[FFS_OP_READ] = 0;
        FFS_fail_rc[FFS_OP_READ] = 0;
        TEST_ASSERT_MESSAGE(rc != VDOG_ERR_FIN_REPUBLISH_MISMATCH,
                            "an SD read failure was reported as corruption");
        TEST_ASSERT_NOT_EQUAL(VDOG_OK, rc);
        TEST_ASSERT_EQUAL_INT(VDOG_PUB_AT_TMP, res.failed_step);
        TEST_ASSERT_EQUAL_UINT8(0u, res.completed);
        /* FAIL CLOSED [B6]: a failed proof never rewrites the record.       */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(keep, node->data[40],
                                       "a failed readback rewrote the manifest");
    }
    /* The verdict was RETRYABLE: the same job over a healthy card is the [B6]
     * idempotent success, so the SD fault decided nothing permanent.        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    TEST_ASSERT_EQUAL_UINT32(VDOG_PUB_STEP_ALL, res.steps);

    /* (b) THE BYTES ARE IDENTICAL BUT THE READBACK CLOSE FAILS. "Already
     * published" is only a fact if the card also closed the file it just
     * verified [R2-8]; the bounded teardown verdict propagates instead of
     * proceeding to journal on a half-verified file.                        */
    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    FFS_fail_at[FFS_OP_CLOSE] = (int)(ffs_call_count(FFS_OP_CLOSE) + 1u);
    FFS_fail_rc[FFS_OP_CLOSE] = VDOG_SD_DRV_DENIED; /* bounded, as above     */
    rc = publish(&cat, &f, 0ull, &res);
    FFS_fail_at[FFS_OP_CLOSE] = 0;
    FFS_fail_rc[FFS_OP_CLOSE] = 0;
    TEST_ASSERT_MESSAGE(rc != VDOG_ERR_FIN_REPUBLISH_MISMATCH,
                        "a teardown failure was reported as corruption");
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_UINT8(0u, res.completed);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);

    /* (c) [R2-7] THE [R1-8] DIRECTORY IDENTITY IS CASE-INSENSITIVE. The
     * volume compares paths that way (fake_fs states it, FatFs does it), so
     * a catalog that spells its root in capitals names THE SAME directory
     * the writer published into — it must not refuse.                       */
    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    strcpy(cat.prefix, "/VDOG/V1/"); /* the same directory, other case       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    TEST_ASSERT_EQUAL_UINT32(VDOG_PUB_STEP_ALL, res.steps);
    /* A GENUINELY different root still refuses, before a single driver call:
     * case-equivalence may not have loosened [R1-8] into anything-goes.     */
    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    {
        unsigned snap[FFS_OP_COUNT];

        strcpy(cat.prefix, "/vdog/v2/");
        ffs_counters_snapshot(snap);
        rc = publish(&cat, &f, 0ull, &res);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, rc);
        TEST_ASSERT_EQUAL_INT(VDOG_PUB_AT_VALIDATE, res.failed_step);
        TEST_ASSERT_EQUAL_UINT8(0u, res.completed);
        TEST_ASSERT_FALSE_MESSAGE(ffs_any_call_since(snap),
                                  "a foreign-root publish touched the driver");
    }
}

void test_fin_recovers_from_partial_state(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    FIN_RD_DECL(buf, 2048u);
    char path[VDOG_SD_PATH_MAX + 32u];
    char done[VDOG_SD_PATH_MAX + 32u];
    ffs_node_t *part;
    int n;

    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    /* crash rehearsal A: the payload rename already happened               */
    pub_path(path, sizeof(path), f.clip_dir, "video.mjpg.part");
    part = ffs_find(path);
    TEST_ASSERT_NOT_NULL(part);
    pub_path(done, sizeof(done), f.clip_dir, "video.mjpg");
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_file(done, part->data, part->size));
    part->exists = 0u; /* the volume already renamed it                     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    n = clip_read(&f, "manifest.json", buf, sizeof(buf));
    TEST_ASSERT_EQUAL_MEMORY(VDOG_FIX_MANIFEST_BASELINE, buf,
                             VDOG_FIX_MANIFEST_BASELINE_LEN);
    /* crash rehearsal B: a manifest.tmp left over from the crash is
     * replaced by the canonical bytes, never trusted                       */
    pub_final_clock_unknown(&f);
    pub_seed_handoff(&f, 1);
    pub_path(path, sizeof(path), f.clip_dir, "manifest.json.tmp");
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_file(path, (const uint8_t *)"junk", 4u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_UINT(1u, clip_exists(&f, "manifest.json"));
    TEST_ASSERT_EQUAL_UINT(0u, clip_exists(&f, "manifest.json.tmp"));
    n = clip_read(&f, "manifest.json", buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT((int)VDOG_FIX_MANIFEST_CLOCK_UNKNOWN_LEN, n);
    TEST_ASSERT_EQUAL_MEMORY(VDOG_FIX_MANIFEST_CLOCK_UNKNOWN, buf,
                             VDOG_FIX_MANIFEST_CLOCK_UNKNOWN_LEN);
}

void test_fin_ambiguous_state_refuses(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    char path[VDOG_SD_PATH_MAX + 32u];
    ffs_node_t *n;

    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    /* BOTH spellings present: a published clip is never clobbered, so the
     * pipeline refuses CLOSED instead of guessing which is authoritative. */
    pub_path(path, sizeof(path), f.clip_dir, "video.mjpg");
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_file(path, (const uint8_t *)"x", 1u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_FIN_STATE, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_INT(VDOG_PUB_AT_RENAME_PAYLOAD, res.failed_step);
    TEST_ASSERT_EQUAL_UINT(0u, clip_exists(&f, "manifest.json"));
    TEST_ASSERT_EQUAL_UINT(1u, clip_exists(&f, "video.mjpg.part"));
    /* and a .part whose size contradicts the record is the same refusal    */
    pub_path(path, sizeof(path), f.clip_dir, "video.mjpg");
    n = ffs_find(path);
    TEST_ASSERT_NOT_NULL(n);
    n->exists = 0u;
    pub_path(path, sizeof(path), f.clip_dir, "video.mjpg.part");
    n = ffs_find(path);
    TEST_ASSERT_NOT_NULL(n);
    n->size -= 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_FIN_STATE, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_INT(VDOG_PUB_AT_RENAME_PAYLOAD, res.failed_step);
}
/* ---- S — step 7 [Q2] and the journal-failure window -------------------- */

void test_fin_step_seven_remove_failure_is_nonfatal(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;

    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    /* The clip IS published; only the LAST act fails while the card stays
     * QUALIFIED — [Q2]: a diagnostic, not a failure, and the caller
     * consumes the queue entry.                                            */
    FFS_fail_from[FFS_OP_REMOVE] =
        (int)(ffs_call_count(FFS_OP_REMOVE) + 1u); /* every remove from now */
    FFS_fail_rc[FFS_OP_REMOVE] = VDOG_SD_DRV_DENIED; /* bounded: the card
                                                      * stays QUALIFIED     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    TEST_ASSERT_NOT_EQUAL(0, res.active_remove_err);
    TEST_ASSERT_EQUAL_UINT32(VDOG_PUB_STEP_ALL & ~VDOG_PUB_STEP_REMOVE_ACTIVE,
                             res.steps);
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.stale_active_count);
    TEST_ASSERT_EQUAL_UINT(1u, clip_exists(&f, "manifest.json"));
    TEST_ASSERT_EQUAL_UINT(1u, clip_exists(&f, "active.json"));
    FFS_fail_from[FFS_OP_REMOVE] = 0;
    /* A later re-run finishes it and reports nothing unusual.              */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_INT(0, res.active_remove_err);
    TEST_ASSERT_EQUAL_UINT32(VDOG_PUB_STEP_ALL, res.steps);
    TEST_ASSERT_EQUAL_UINT(0u, clip_exists(&f, "active.json"));
    TEST_ASSERT_EQUAL_UINT(1u, journal_line_count()); /* still ONE line     */
}

void test_fin_catalog_failure_then_retry(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    FIN_RD_DECL(buf, 2048u);
    int n;

    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    /* The manifest streams as TWO chunks (748 B over a 512 B window) and
     * the journal line is this publication's THIRD write: fail from there
     * on, so exactly the journal line is the casualty.                    */
    FFS_fail_from[FFS_OP_WRITE] =
        (int)(ffs_call_count(FFS_OP_WRITE) + 3u);
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_DENIED; /* bounded refusal     */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_INT(VDOG_PUB_AT_CATALOG, res.failed_step);
    FFS_fail_from[FFS_OP_WRITE] = 0;
    /* THE crash window [Q2]: published, not yet journaled.                 */
    TEST_ASSERT_EQUAL_UINT(1u, clip_exists(&f, "manifest.json"));
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.journal_pending);
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.journal_append_fails);
    n = clip_read(&f, "manifest.json", buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT((int)VDOG_FIX_MANIFEST_BASELINE_LEN, n);
    TEST_ASSERT_EQUAL_MEMORY(VDOG_FIX_MANIFEST_BASELINE, buf,
                             VDOG_FIX_MANIFEST_BASELINE_LEN);
    /* The retry completes it: published AND journaled, exactly once.       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_UINT32(VDOG_PUB_STEP_ALL, res.steps);
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    TEST_ASSERT_EQUAL_UINT64(0ull, cat.metrics.journal_pending);
    TEST_ASSERT_EQUAL_UINT(1u, journal_line_count());
}

/* ---- [R1-1] a leftover tmp is NEVER trusted, size included ------------- */

void test_fin_never_trusts_same_size_tmp_residue(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    FIN_RD_DECL(buf, 2048u);
    char path[VDOG_SD_PATH_MAX + 32u];
    int n;

    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    /* THE [R1-1] regression: the crash left `manifest.json.tmp` holding
     * EXACTLY the canonical length with ONE hex digit of the payload
     * digest corrupted — same size, same grammar, a completion record for
     * bytes that are not this clip's. Size equality is not evidence, so
     * the residue is swept and the canonical bytes are written fresh; a
     * pipeline that trusted the incumbent would rename the LIE into the
     * clip as its immutable completion record.                            */
    memcpy(buf, VDOG_FIX_MANIFEST_BASELINE, VDOG_FIX_MANIFEST_BASELINE_LEN);
    {
        static const char needle[] = "\"sha256\":\"";
        char *q = strstr((char *)buf, needle);

        TEST_ASSERT_NOT_NULL(q); /* the FIRST digest is the payload's       */
        q += sizeof(needle) - 1u;
        *q = (*q == '0') ? '1' : '0';
    }
    pub_path(path, sizeof(path), f.clip_dir, "manifest.json.tmp");
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_file(path, buf,
                                           VDOG_FIX_MANIFEST_BASELINE_LEN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    TEST_ASSERT_EQUAL_UINT32(VDOG_PUB_STEP_ALL, res.steps);
    n = clip_read(&f, "manifest.json", buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT((int)VDOG_FIX_MANIFEST_BASELINE_LEN, n);
    TEST_ASSERT_EQUAL_MEMORY(VDOG_FIX_MANIFEST_BASELINE, buf,
                             VDOG_FIX_MANIFEST_BASELINE_LEN);
    /* the residue is gone (nothing is renamed out of it, nothing keeps it) */
    TEST_ASSERT_EQUAL_UINT(0u, clip_exists(&f, "manifest.json.tmp"));
    TEST_ASSERT_EQUAL_UINT(1u, journal_line_count());
    /* and the same clip re-runs clean: the tmp was never a prerequisite    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    TEST_ASSERT_EQUAL_UINT(1u, journal_line_count());
}

/* ---- [R1-8] the record must name THIS catalog's canonical directory ---- */

void test_fin_refuses_noncanonical_clip_dir(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;

    pub_up_root(&cat);
    /* A SIBLING tree: the basename is still the clip_id, so the identity
     * check alone passes, yet no page of THIS catalog can ever prove those
     * bytes — the publication is refused before a single driver call.     */
    pub_final_baseline(&f);
    strcpy(f.clip_dir, "/vdog/v1/old/");
    strcat(f.clip_dir, f.clip_id);
    expect_refused(&cat, &f, 0ull, VDOG_ERR_INVALID_ARG);
    /* another DEPTH under the same root is the same lie                    */
    pub_final_baseline(&f);
    strcpy(f.clip_dir, "/vdog/v1/clips/prev/");
    strcat(f.clip_dir, f.clip_id);
    expect_refused(&cat, &f, 0ull, VDOG_ERR_INVALID_ARG);
    /* and the canonical spelling of ANOTHER catalog root: the verdict is
     * against THIS catalog's derivation, not a global pattern.            */
    pub_final_baseline(&f);
    strcpy(f.clip_dir, "/vdog/v2/clips/");
    strcat(f.clip_dir, f.clip_id);
    expect_refused(&cat, &f, 0ull, VDOG_ERR_INVALID_ARG);
    /* trailing separator: the derivation carries none                      */
    pub_final_baseline(&f);
    strcat(f.clip_dir, "/");
    expect_refused(&cat, &f, 0ull, VDOG_ERR_INVALID_ARG);
    /* POSITIVE control: the canonical derivation publishes.                */
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    {
        vdog_publish_result_t res;

        TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
        TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    }
}

/* ---- D — the incremental cutover drain (§6.1, [Q8]) --------------------- */

void test_fin_drain_publishes_the_whole_queue(void)
{
    vdog_catalog_t cat;
    vdog_segment_metrics_t m;

    pub_up_card(&cat);
    pub_capture(2u, 3u, 400u); /* the handoff queue holds two records      */
    /* A bounded pass publishes ONLY its budget and leaves the rest alone.  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_drain(seg_writer(), seg_sd(),
                                                     &cat, FIN_FW, FIN_HW,
                                                     2ull, 1u, 3u));
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)cat.metrics.publishes);
    TEST_ASSERT_EQUAL_UINT(0u, pub_queue_empty()); /* 1 still queued        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_drain(seg_writer(), seg_sd(),
                                                     &cat, FIN_FW, FIN_HW,
                                                     2ull, 8u, 3u));
    TEST_ASSERT_EQUAL_UINT(1u, pub_queue_empty()); /* the queue is DRAINED  */
    TEST_ASSERT_EQUAL_UINT64(2ull, cat.metrics.publishes);
    TEST_ASSERT_EQUAL_UINT(2u, journal_line_count());
    /* every published clip is enumerable and nothing was lost              */
    {
        vdog_catalog_entry_t e[8];
        vdog_catalog_page_info_t pi;
        uint8_t body[1024];
        unsigned i;

        memset(e, 0, sizeof(e));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                                &pi));
        TEST_ASSERT_EQUAL_UINT(2u, pi.n);
        for (i = 0u; i < pi.n; ++i) {
            TEST_ASSERT_EQUAL_UINT(41u, strlen(e[i].clip_id));
            TEST_ASSERT_EQUAL_UINT8(0u, e[i].recovered);
        }
        (void)body;
    }
    /* and the writer's own queue never evicted (the §6.2 steady state)     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(0ull, m.final_evictions);
    /* nothing is left open behind                                          */
    TEST_ASSERT_EQUAL_UINT(0u, pub_node_open_total());
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_dir_open_count(seg_sd()));
}

void test_fin_drain_retry_budget_is_bounded_and_retains(void)
{
    vdog_catalog_t cat;
    unsigned snap[FFS_OP_COUNT];

    pub_up_card(&cat);
    pub_capture(1u, 2u, 400u);
    /* Every rename fails: the drain may retry a record only up to
     * max_retries [Q8] and must then RETAIN the entry (a §5.1 on-disk
     * shape for Stage 1.7), never silently drop it.                        */
    FFS_fail_from[FFS_OP_RENAME] =
        (int)(ffs_call_count(FFS_OP_RENAME) + 1u); /* every rename from now */
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED; /* bounded: QUALIFIED */
    ffs_counters_snapshot(snap);
    TEST_ASSERT_NOT_EQUAL(VDOG_OK,
                          vdog_catalog_drain(seg_writer(), seg_sd(), &cat,
                                             FIN_FW, FIN_HW, 0ull, 4u, 3u));
    /* one first attempt + max_retries retries, and not one call more      */
    TEST_ASSERT_EQUAL_UINT(4u, FFS_calls[FFS_OP_RENAME] -
                                  snap[FFS_OP_RENAME]); /* EXACTLY 1 + 3    */
    TEST_ASSERT_EQUAL_UINT(0u, pub_queue_empty()); /* RETAINED, not lost     */
    FFS_fail_from[FFS_OP_RENAME] = 0;
    /* the same entry publishes on a later pass                             */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_drain(seg_writer(), seg_sd(),
                                                     &cat, FIN_FW, FIN_HW,
                                                     0ull, 4u, 3u));
    TEST_ASSERT_EQUAL_UINT(1u, pub_queue_empty());
    TEST_ASSERT_EQUAL_UINT(1u, journal_line_count());
}

void test_fin_drain_snapshots_drops_per_clip(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    FIN_RD_DECL(buf, 2048u);
    unsigned base;
    int n;

    pub_up_card(&cat);
    pub_capture(1u, 2u, 400u); /* ONE handoff: manifest carries drops 0    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &f));
    /* Pass 1: the manifest PUBLISHES (steps 4-5) and the journal append
     * (step 6) dies, so the record is RETAINED with real bytes on the
     * card. The merged total for this entry is captured drops + 5.        */
    base = ffs_call_count(FFS_OP_WRITE);
    FFS_fail_at[FFS_OP_WRITE] = (int)(base + 3u); /* the journal line      */
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_DENIED;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED,
                          vdog_catalog_drain(seg_writer(), seg_sd(), &cat,
                                             FIN_FW, FIN_HW, 5ull, 4u, 0u));
    FFS_fail_at[FFS_OP_WRITE] = 0;
    TEST_ASSERT_EQUAL_UINT(0u, pub_queue_empty());   /* RETAINED            */
    TEST_ASSERT_EQUAL_UINT(1u, clip_exists(&f, "manifest.json"));
    TEST_ASSERT_EQUAL_UINT8(1u, cat.have_drops);     /* the snapshot is ON  */
    n = clip_read(&f, "manifest.json", buf, sizeof(buf));
    TEST_ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    TEST_ASSERT_NOT_NULL(strstr((char *)buf, "\"dropped_frames\":5"));
    /* Pass 2: the LIVE drop counter has MOVED (5 -> 9). Re-deriving the
     * total would compose "dropped_frames":9 against the bytes already on
     * the card, the byte comparison would reject the clip's OWN record as
     * a republish mismatch, and the entry would strand forever. The
     * per-clip snapshot pins the first pass's total instead.              */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_drain(seg_writer(), seg_sd(), &cat,
                                             FIN_FW, FIN_HW, 9ull, 4u, 3u));
    TEST_ASSERT_EQUAL_UINT(1u, pub_queue_empty());   /* published + drained */
    TEST_ASSERT_EQUAL_UINT8(0u, cat.have_drops);     /* released on consume */
    TEST_ASSERT_EQUAL_UINT(1u, journal_line_count()); /* NEVER a second line */
    n = clip_read(&f, "manifest.json", buf, sizeof(buf));
    TEST_ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    TEST_ASSERT_NOT_NULL(strstr((char *)buf, "\"dropped_frames\":5"));
    TEST_ASSERT_NULL(strstr((char *)buf, "\"dropped_frames\":9"));
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.publishes);
}

void test_fin_drain_aborts_when_card_not_qualified(void)
{
    vdog_catalog_t cat;
    unsigned snap[FFS_OP_COUNT];

    pub_up_card(&cat);
    pub_capture(1u, 2u, 400u);
    /* [Q8]: a retry loop must STOP the moment the card leaves QUALIFIED —
     * it may not keep hammering a dead volume.                              */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(seg_sd()));
    ffs_counters_snapshot(snap);
    TEST_ASSERT_NOT_EQUAL(VDOG_OK,
                          vdog_catalog_drain(seg_writer(), seg_sd(), &cat,
                                             FIN_FW, FIN_HW, 0ull, 4u, 9u));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap)); /* ZERO driver work */
    TEST_ASSERT_EQUAL_UINT(0u, pub_queue_empty()); /* entry still retained  */
}

void test_fin_publish_needs_a_qualified_card(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    unsigned snap[FFS_OP_COUNT];

    pub_up_root(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(seg_sd()));
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
                          publish(&cat, &f, 0ull, &res));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
}

/* ---- H — the [§8] host pinned O(1) op-count table ---------------------- */

/* ONE publication burns a PINNED driver-op table, independent of clip
 * size: 3 renames (payload, index, manifest), tmp create/write/sync/
 * close, journal open/write/sync/close, active.json remove, and a fixed
 * run of stats — ZERO rehash/reread of MEDIA bytes (READ stays at the
 * journal-tail probe only), ZERO mkdirs, ZERO truncates. The literals
 * below are the measured production table; the bench scaffold
 * (tools/firmware/bench_cutover_gap.py) reproduces it op-for-op.        */
static void expect_table(const unsigned before[FFS_OP_COUNT], unsigned open,
                         unsigned read, unsigned write, unsigned size,
                         unsigned sync, unsigned close, unsigned remove,
                         unsigned rename, unsigned stat)
{
    unsigned after[FFS_OP_COUNT];

    ffs_counters_snapshot(after);
#define D(op) (after[op] - before[op])
    TEST_ASSERT_EQUAL_UINT(open, D(FFS_OP_OPEN));
    TEST_ASSERT_EQUAL_UINT(read, D(FFS_OP_READ));
    TEST_ASSERT_EQUAL_UINT(write, D(FFS_OP_WRITE));
    TEST_ASSERT_EQUAL_UINT(size, D(FFS_OP_SIZE));
    TEST_ASSERT_EQUAL_UINT(sync, D(FFS_OP_SYNC));
    TEST_ASSERT_EQUAL_UINT(close, D(FFS_OP_CLOSE));
    TEST_ASSERT_EQUAL_UINT(remove, D(FFS_OP_REMOVE));
    TEST_ASSERT_EQUAL_UINT(rename, D(FFS_OP_RENAME));
    TEST_ASSERT_EQUAL_UINT(stat, D(FFS_OP_STAT));
    TEST_ASSERT_EQUAL_UINT(0u, D(FFS_OP_MKDIR));   /* [M3] never mkdirs   */
    TEST_ASSERT_EQUAL_UINT(0u, D(FFS_OP_TRUNC));   /* never truncates     */
    TEST_ASSERT_EQUAL_UINT(0u, D(FFS_OP_PROBE));   /* no remount traffic  */
    TEST_ASSERT_EQUAL_UINT(0u, D(FFS_OP_READBLK)); /* no raw-block reread */
    TEST_ASSERT_EQUAL_UINT(0u, D(FFS_OP_DIR_OPEN));
    TEST_ASSERT_EQUAL_UINT(0u, D(FFS_OP_DIR_READ));
#undef D
}

/* One publication at the SAME journal length, at a given media size.   */
static void publish_sized(vdog_catalog_t *cat, unsigned boot_n, unsigned seq,
                          uint64_t order, uint64_t payload, uint64_t index,
                          const unsigned *table /* NULL = no check */)
{
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    unsigned snap[FFS_OP_COUNT];

    pub_final_simple(&f, boot_n, seq, order);
    f.payload_bytes = payload;
    f.index_bytes = index;
    pub_seed_handoff(&f, 1);
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(cat, &f, 0ull, &res));
    if (table != NULL) {
        expect_table(snap, table[0], table[1], table[2], table[3], table[4],
                     table[5], table[6], table[7], table[8]);
    }
}

void test_fin_publish_op_count_is_pinned(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_result_t res;
    unsigned snap[FFS_OP_COUNT];
    /* The MEASURED production tables (the bench reproduces them):
     * virgin = first publish creating the journal, steady = the journal
     * exists (one line; its chunked dedupe scan is the only READ).      */
    static const unsigned t_virgin[9] = {4u, 0u, 3u, 1u, 2u, 2u, 1u, 3u, 10u};
        static const unsigned t_steady[9] = {3u, 3u, 3u, 1u, 2u, 3u, 1u, 3u, 10u};

    /* World 1: literal pin of both regimes.                              */
    pub_up_root(&cat);
    pub_final_simple(&f, 7u, 7u, 7ull);
    pub_seed_handoff(&f, 1);
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
    expect_table(snap, t_virgin[0], t_virgin[1], t_virgin[2], t_virgin[3],
                 t_virgin[4], t_virgin[5], t_virgin[6], t_virgin[7],
                 t_virgin[8]);
    publish_sized(&cat, 8u, 8u, 8ull, 2000ull, 1500ull, t_steady);

    /* O(1) CLAIM: at the SAME journal length, media size moves NOTHING.  */
    pub_up_root(&cat);
    publish_sized(&cat, 7u, 7u, 7ull, 1007ull, 200ull, NULL);
    publish_sized(&cat, 8u, 8u, 8ull, 1400ull, 900ull, t_steady);

    pub_up_root(&cat);
    publish_sized(&cat, 7u, 7u, 7ull, 1007ull, 200ull, NULL);
    publish_sized(&cat, 8u, 8u, 8ull, 2000ull, 1500ull, t_steady);
}

/* ---- [R1-11] the ONLY journal-size dependence is the bounded scan ------ */
/* A publication walks the journal TWICE through the ONE 512-byte window:
 * the dedupe scan (ceil(bytes/512) chunk reads plus the chunk read that
 * answers EOF) and the pre-append last-byte torn-tail probe. That is the
 * whole growth law — reads = ceil(bytes/512) + 2 above an empty journal,
 * ZERO reads when the journal does not exist yet — and every OTHER op is
 * invariant, which is what keeps the cutover gap O(1) in the CLIP and
 * linear (not quadratic) in the journal. bench_cutover_gap.py models this
 * same law; the golden line length below is the second half of that
 * contract (the bench's per-line byte count).                             */
#define FIN_JOURNAL_LINE_BYTES 268u
#define FIN_JOURNAL_CHUNK      512u

/* The publication table at file scope too: the wired-cutover test reuses it
 * (and asserts below that it is the SAME table the [§8] pin holds).        */
static const unsigned t_steady_pub[9] = {3u, 3u, 3u, 1u, 2u, 3u, 1u, 3u, 10u};

void test_fin_publish_reads_track_journal_size(void)
{
    vdog_catalog_t cat;
    char jpath[VDOG_SD_PATH_MAX + 8u];
    unsigned snap[FFS_OP_COUNT];
    uint32_t prev_pre = 0u; /* the journal size BEFORE the previous pass   */
    unsigned k;
#ifdef ESP_PLATFORM
    const unsigned n = 8u; /* inline-file budget: the embedded image is
                            * build-only here [M6]                          */
#else
    const unsigned n = 33u; /* crosses several 512 B boundaries             */
#endif
    /* the [§8] steady table; READ is the one class the journal moves.     */
    static const unsigned t_steady[9] = {3u, 3u, 3u, 1u, 2u, 3u, 1u, 3u, 10u};
    static const unsigned t_virgin[9] = {4u, 0u, 3u, 1u, 2u, 2u, 1u, 3u, 10u};
    unsigned z;

    for (z = 0u; z < 9u; ++z) { /* one table, two spellings: they may not drift */
        TEST_ASSERT_EQUAL_UINT(t_steady[z], t_steady_pub[z]);
    }

    pub_up_card(&cat);
    FFS_reclaim_enabled = 1; /* the clips recycle; the journal is pinned    */
    for (k = 0u; k < n; ++k) {
        vdog_segment_final_t f;
        vdog_publish_result_t res;
        ffs_node_t *jn;
        uint32_t pre = 0u;
        unsigned reads_want;

        pub_final_simple(&f, k, k, (uint64_t)k);
        pub_seed_handoff(&f, 1);
        pub_journal(jpath, sizeof(jpath));
        jn = ffs_find(jpath);
        if (jn != NULL) {
            pre = jn->size;
        }
        if (k == 0u) {
            ffs_pin_node("/vdog");
            ffs_pin_node("/vdog/v1");
            ffs_pin_node("/vdog/v1/clips");
        } else {
            /* The bench models the journal as LINES x a PINNED nominal
             * line; the ONE honest golden is the canonical first line
             * (a single-digit order, all fields at their fixed width).
             * Every other line only has to stay inside the pinned record
             * window, which is what keeps the model's slope honest.      */
            const uint32_t delta = pre - prev_pre;

            if (k == 1u) {
                TEST_ASSERT_EQUAL_UINT(FIN_JOURNAL_LINE_BYTES, pre);
            }
            TEST_ASSERT_TRUE(delta > 0u);
            TEST_ASSERT_TRUE(delta <= VDOG_CATALOG_LINE_MAX + 1u);
        }
        reads_want = (pre == 0u)
                         ? 0u
                         : (pre + FIN_JOURNAL_CHUNK - 1u) / FIN_JOURNAL_CHUNK +
                               2u;
        ffs_counters_snapshot(snap);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
        TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
        if (k == 0u) {
            /* the journal exists NOW: move it to the host-only arena so
             * the scan can grow past the inline file cap [M6]             */
#ifndef ESP_PLATFORM
            TEST_ASSERT_EQUAL_INT(0, ffs_promote_big(jpath));
#endif
        }
        {
            unsigned after[FFS_OP_COUNT];
            const unsigned *t = (pre == 0u) ? t_virgin : t_steady;

            ffs_counters_snapshot(after);
            /* the ONE journal-driven class, exactly                          */
            TEST_ASSERT_EQUAL_UINT(reads_want,
                                   after[FFS_OP_READ] - snap[FFS_OP_READ]);
            /* and EVERY other class pinned at the table, at ANY size         */
#define D(op) (after[op] - snap[op])
            TEST_ASSERT_EQUAL_UINT(t[0], D(FFS_OP_OPEN));
            TEST_ASSERT_EQUAL_UINT(t[2], D(FFS_OP_WRITE));
            TEST_ASSERT_EQUAL_UINT(t[3], D(FFS_OP_SIZE));
            TEST_ASSERT_EQUAL_UINT(t[4], D(FFS_OP_SYNC));
            TEST_ASSERT_EQUAL_UINT(t[5], D(FFS_OP_CLOSE));
            TEST_ASSERT_EQUAL_UINT(t[6], D(FFS_OP_REMOVE));
            TEST_ASSERT_EQUAL_UINT(t[7], D(FFS_OP_RENAME));
            TEST_ASSERT_EQUAL_UINT(t[8], D(FFS_OP_STAT));
            TEST_ASSERT_EQUAL_UINT(0u, D(FFS_OP_MKDIR));
            TEST_ASSERT_EQUAL_UINT(0u, D(FFS_OP_TRUNC));
            TEST_ASSERT_EQUAL_UINT(0u, D(FFS_OP_DIR_OPEN));
            TEST_ASSERT_EQUAL_UINT(0u, D(FFS_OP_DIR_READ));
#undef D
        }
        prev_pre = pre;
    }
    FFS_reclaim_enabled = 0;
    /* the scan is bounded RAM no matter how big the journal grew: the ONE
     * window never exceeded a chunk (the fake records the widest write,
     * and the scan's reads are all chunk-sized)                            */
    TEST_ASSERT_TRUE(FFS_max_write_len <= FIN_JOURNAL_CHUNK);
}

/* ---- [R2-9] the wired cutover prices TWO journal lines ----------------- */

/* The [§8] table prices ONE publication. The production cutover ALSO asks
 * the catalog for its capture_order — cfg.reserve_order is the writer's own
 * hook (vdog_segment.c:874) — and that append is a SECOND walk of the SAME
 * append-only journal plus a SECOND line inside it. Pricing only the
 * publication understated the device shape on both axes: per cutover the
 * journal grows by a RESERVE line AND a CLIP line, and READ is paid TWICE
 * (the publication's chunked dedupe scan + tail probe, and the reservation's
 * own tail probe). These pins are the honest wired model, and
 * bench_cutover_gap.py parses all of them: the canonical reserve line, the
 * reservation's own op table, and the growth law across both walks.       */
#define FIN_JOURNAL_RESERVE_LINE_BYTES 60u

/* ONE durable capture_order reservation (the writer's begin-time hook): the
 * journal classes it costs, READ excluded (derived from the growth law).  */
static const unsigned t_reserve[9] = {1u, 1u, 1u, 1u, 1u, 1u, 0u, 0u, 0u};
/* the FIRST reservation also CREATES the journal (an exclusive-create miss
 * costs the extra open), exactly as the publication has its own virgin
 * table.                                                                  */
static const unsigned t_reserve_virgin[9] = {2u, 0u, 1u, 1u, 1u, 1u, 0u, 0u, 0u};
/* [R3-4] THE COMBINED ZERO-JOURNAL WIRED CUTOVER, pinned as ONE table: the
 * virgin reservation CREATES the journal (so it pays no tail read), and the
 * publication that follows is therefore NOT virgin — it sees the reserve row
 * and pays a STEADY publication over that 60-byte journal. The whole first
 * cutover is 5 opens, 3 reads, 4 writes, 2 sizes, 3 syncs, 4 closes,
 * 1 remove, 3 renames, 10 stats — NOT the 1 read / 3 closes a
 * publication-only model would claim. bench_cutover_gap.py parses, re-derives
 * and prices exactly this sum.                                            */
static const unsigned t_wired_zero[9] = {5u, 3u, 4u, 2u, 3u, 4u, 1u, 3u, 10u};
static const unsigned wired_zero_ops[9] = {
    FFS_OP_OPEN,  FFS_OP_READ,  FFS_OP_WRITE, FFS_OP_SIZE, FFS_OP_SYNC,
    FFS_OP_CLOSE, FFS_OP_REMOVE, FFS_OP_RENAME, FFS_OP_STAT
};

void test_fin_wired_cutover_prices_both_journal_lines(void)
{
    vdog_catalog_t cat;
    char jpath[VDOG_SD_PATH_MAX + 8u];
    unsigned snap[FFS_OP_COUNT];
    unsigned snap0[FFS_OP_COUNT]; /* [R3-4] reservation+publication window   */
    uint32_t clip_line = 0u;
    uint32_t last_post = 0u;
    unsigned k;
    unsigned z;
#ifdef ESP_PLATFORM
    const unsigned n = 6u; /* build-only here [M6]                          */
#else
    const unsigned n = 33u; /* crosses several 512 B chunk boundaries        */
#endif

    pub_up_root(&cat);
    FFS_reclaim_enabled = 1; /* the clips recycle; the journal is pinned     */
    pub_journal(jpath, sizeof(jpath));
    for (k = 0u; k < n; ++k) {
        vdog_segment_final_t f;
        vdog_publish_result_t res;
        ffs_node_t *jn;
        unsigned after[FFS_OP_COUNT];
        uint32_t pre;
        uint32_t mid;
        uint32_t post;
        uint64_t order = 99ull;

        jn = ffs_find(jpath);
        pre = (jn != NULL) ? jn->size : 0u;

        /* (1) THE reservation — exactly what vdog_segment_begin calls.     */
        ffs_counters_snapshot(snap0); /* [R3-4] the WHOLE cutover's baseline */
        ffs_counters_snapshot(snap);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
        TEST_ASSERT_EQUAL_UINT64((uint64_t)k, order);
        jn = ffs_find(jpath);
        TEST_ASSERT_NOT_NULL(jn);
        mid = jn->size;
        ffs_counters_snapshot(after);
#define RD(op) (after[op] - snap[op])
        const unsigned *tr = (pre == 0u) ? t_reserve_virgin : t_reserve;

        TEST_ASSERT_EQUAL_UINT((pre == 0u) ? 0u : 1u, RD(FFS_OP_READ));
        TEST_ASSERT_EQUAL_UINT(tr[0], RD(FFS_OP_OPEN));
        TEST_ASSERT_EQUAL_UINT(tr[2], RD(FFS_OP_WRITE));
        TEST_ASSERT_EQUAL_UINT(tr[3], RD(FFS_OP_SIZE));
        TEST_ASSERT_EQUAL_UINT(tr[4], RD(FFS_OP_SYNC));
        TEST_ASSERT_EQUAL_UINT(tr[5], RD(FFS_OP_CLOSE));
        TEST_ASSERT_EQUAL_UINT(tr[6], RD(FFS_OP_REMOVE));
        TEST_ASSERT_EQUAL_UINT(tr[7], RD(FFS_OP_RENAME));
        TEST_ASSERT_EQUAL_UINT(tr[8], RD(FFS_OP_STAT));
        TEST_ASSERT_EQUAL_UINT(0u, RD(FFS_OP_MKDIR)); /* [M3] never mkdirs  */
        TEST_ASSERT_EQUAL_UINT(0u, RD(FFS_OP_TRUNC)); /* clean tail         */
#undef RD
        if (k < 10u) { /* capture_order is ONE digit: the canonical record   */
            TEST_ASSERT_EQUAL_UINT(FIN_JOURNAL_RESERVE_LINE_BYTES, mid - pre);
        }

        /* (2) THE publication — the drain's step 6 walks the journal again,
         * now INCLUDING the reserve line this cutover just appended.       */
        pub_final_simple(&f, k, k, order);
        pub_seed_handoff(&f, 1);
        ffs_counters_snapshot(snap);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, publish(&cat, &f, 0ull, &res));
        TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
        jn = ffs_find(jpath);
        TEST_ASSERT_NOT_NULL(jn);
        post = jn->size;
        last_post = post;
        ffs_counters_snapshot(after);
#define PD(op) (after[op] - snap[op])
        TEST_ASSERT_EQUAL_UINT((mid + FIN_JOURNAL_CHUNK - 1u) /
                                   FIN_JOURNAL_CHUNK + 2u,
                               PD(FFS_OP_READ));
        TEST_ASSERT_EQUAL_UINT(t_steady_pub[0], PD(FFS_OP_OPEN));
        TEST_ASSERT_EQUAL_UINT(t_steady_pub[2], PD(FFS_OP_WRITE));
        TEST_ASSERT_EQUAL_UINT(t_steady_pub[3], PD(FFS_OP_SIZE));
        TEST_ASSERT_EQUAL_UINT(t_steady_pub[4], PD(FFS_OP_SYNC));
        TEST_ASSERT_EQUAL_UINT(t_steady_pub[5], PD(FFS_OP_CLOSE));
        TEST_ASSERT_EQUAL_UINT(t_steady_pub[6], PD(FFS_OP_REMOVE));
        TEST_ASSERT_EQUAL_UINT(t_steady_pub[7], PD(FFS_OP_RENAME));
        TEST_ASSERT_EQUAL_UINT(t_steady_pub[8], PD(FFS_OP_STAT));
        TEST_ASSERT_EQUAL_UINT(0u, PD(FFS_OP_MKDIR));
        TEST_ASSERT_EQUAL_UINT(0u, PD(FFS_OP_TRUNC));
        TEST_ASSERT_EQUAL_UINT(0u, PD(FFS_OP_DIR_OPEN));
        TEST_ASSERT_EQUAL_UINT(0u, PD(FFS_OP_DIR_READ));
#undef PD
        if (k == 0u) {
            /* [R3-4] ONE table for the WHOLE first cutover: the virgin
             * reservation created the journal, so the publication that
             * follows is a STEADY publication over the reserve row — 3
             * reads and 4 closes for the cutover, not 1 read and 3.       */
            for (z = 0u; z < 9u; ++z) {
                TEST_ASSERT_EQUAL_UINT(
                    t_wired_zero[z],
                    after[wired_zero_ops[z]] - snap0[wired_zero_ops[z]]);
            }
            clip_line = post - mid; /* the wired clip line's canonical width  */
            TEST_ASSERT_TRUE(clip_line > 200u);
            TEST_ASSERT_TRUE(clip_line <= VDOG_CATALOG_LINE_MAX);
            ffs_pin_node("/vdog");
            ffs_pin_node("/vdog/v1");
            ffs_pin_node("/vdog/v1/clips");
#ifndef ESP_PLATFORM
            TEST_ASSERT_EQUAL_INT(0, ffs_promote_big(jpath));
#endif
        } else if (k < 10u) {
            TEST_ASSERT_EQUAL_UINT(clip_line, post - mid);
        }
    }
    FFS_reclaim_enabled = 0;
    /* BOTH line kinds are in the journal, and the whole cutover cost TWO
     * chunked walks: this is the size the bench must price per cutover.   */
    /* BOTH line kinds are in the journal for EVERY cutover; past order 9
     * the decimal fields widen, which is the only slack.                   */
    TEST_ASSERT_TRUE(last_post >= (uint32_t)n *
                                   (FIN_JOURNAL_RESERVE_LINE_BYTES +
                                    FIN_JOURNAL_LINE_BYTES));
    TEST_ASSERT_EQUAL_UINT(FIN_JOURNAL_LINE_BYTES, clip_line);
    TEST_ASSERT_TRUE(last_post <=
                     (uint32_t)n *
                         (FIN_JOURNAL_RESERVE_LINE_BYTES + clip_line + 8u));
    TEST_ASSERT_TRUE(FFS_max_write_len <= FIN_JOURNAL_CHUNK);
}

/* ---- I — [§6.2] soak + starvation invariants --------------------------- */

void test_fin_soak_steady_state_1000(void)
{
    vdog_catalog_t cat;
    vdog_segment_metrics_t m;
#ifndef ESP_PLATFORM
    char jpath[VDOG_SD_PATH_MAX + 8u];
#endif
    unsigned k;
#ifdef ESP_PLATFORM
    const unsigned n = 8u; /* the embedded image is compile-only here; the
                            * 320 KB DRAM budget forbids the full soak [M6] */
#else
    const unsigned n = 1000u;
#endif

    pub_up_card(&cat);
    FFS_reclaim_enabled = 1; /* [M6] node recycling keeps the world bounded */
    for (k = 0u; k < n; ++k) {
        pub_capture(1u, 2u, 300u);
        TEST_ASSERT_TRUE(seg_writer()->final_q_len <= 1u); /* steady [1]  */
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_drain(seg_writer(), seg_sd(), &cat,
                                                 FIN_FW, FIN_HW, 0ull, 1u,
                                                 4u));
        TEST_ASSERT_EQUAL_UINT(1u, pub_queue_empty()); /* drained at once */
        if (k == 0u) {
            /* The published clips are [M6]-recyclable (they are the oldest
             * closed bytes); the objects the product NEVER recreates are
             * pinned so recycling cannot fake a corruption: the storage
             * tree and (host) the journal on the one big arena.           */
            ffs_pin_node("/vdog");
            ffs_pin_node("/vdog/v1");
            ffs_pin_node("/vdog/v1/clips");
#ifndef ESP_PLATFORM
            pub_journal(jpath, sizeof(jpath));
            TEST_ASSERT_EQUAL_INT(0, ffs_promote_big(jpath));
#endif
        }
    }
    FFS_reclaim_enabled = 0; /* leave the world as we found it            */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(0ull, m.final_evictions); /* ZERO evictions  */
    TEST_ASSERT_EQUAL_UINT64((uint64_t)n, cat.metrics.publishes);
}

void test_fin_starvation_evicts_oldest_and_keeps_it_recoverable(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f0, f1;
    vdog_segment_metrics_t m;

    pub_up_card(&cat);
    pub_capture(1u, 2u, 300u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &f0));
    pub_capture(1u, 2u, 300u); /* drain withheld across two cutovers      */
    TEST_ASSERT_EQUAL_UINT(2u, seg_writer()->final_q_len); /* max depth   */
    pub_capture(1u, 2u, 300u); /* the 3rd evicts the OLDEST               */
    TEST_ASSERT_EQUAL_UINT(2u, seg_writer()->final_q_len);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(1ull, m.final_evictions); /* counted, never
                                                        * silent          */
    /* The evicted clip stays in §5.1 shape: its handoff files remain on
     * the card for Stage 1.7 recovery.                                    */
    TEST_ASSERT_EQUAL_UINT(1u, clip_exists(&f0, "active.json"));
    TEST_ASSERT_EQUAL_UINT(1u, clip_exists(&f0, "video.mjpg.part"));
    TEST_ASSERT_EQUAL_UINT(1u, clip_exists(&f0, "frames.jsonl.part"));
    /* the queue now holds the two NEWER clips                             */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &f1));
    TEST_ASSERT_NOT_EQUAL(0, strcmp(f1.clip_id, f0.clip_id));
    /* draining cleans up: only the two survivors reach the journal        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_drain(seg_writer(), seg_sd(), &cat,
                                             FIN_FW, FIN_HW, 0ull, 8u, 4u));
    TEST_ASSERT_EQUAL_UINT(1u, pub_queue_empty());
    TEST_ASSERT_EQUAL_UINT(2u, journal_line_count());
}

void test_fin_interleaved_drain_bounds_the_queue(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t a, b;
    vdog_segment_metrics_t m;
    unsigned k;
    uint8_t len_before;

    pub_up_card(&cat);
    for (k = 0u; k < 8u; ++k) {
        pub_capture(1u, 2u, 300u); /* a cutover lands                     */
        TEST_ASSERT_TRUE(seg_writer()->final_q_len <= 2u);
        /* peek stability: two consecutive peeks agree, byte for byte     */
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_finalized(seg_writer(), &a));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_finalized(seg_writer(), &b));
        TEST_ASSERT_EQUAL_INT(0, memcmp(&a, &b, sizeof(a)));
        /* each drain pass takes ONE record of the (at most two) pending  */
        len_before = seg_writer()->final_q_len;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_drain(seg_writer(), seg_sd(),
                                                 &cat, FIN_FW, FIN_HW,
                                                 0ull, 1u, 4u));
        /* the drain consumed EXACTLY the peeked oldest (or nothing if it
         * had already gone): the queue shrank by at most one.            */
        TEST_ASSERT_TRUE(seg_writer()->final_q_len ==
                         (uint8_t)(len_before - 1u));
        if (seg_writer()->final_q_len > 0u) {
            TEST_ASSERT_EQUAL_INT(VDOG_OK,
                                  vdog_segment_finalized(seg_writer(), &b));
            if (len_before > 1u) { /* the SECOND record, not a rewrite    */
                TEST_ASSERT_NOT_EQUAL(0, strcmp(a.clip_id, b.clip_id));
            }
        }
        TEST_ASSERT_TRUE(seg_writer()->final_q_len <= 2u);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(0ull, m.final_evictions); /* bounded, no loss */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_drain(seg_writer(), seg_sd(), &cat,
                                             FIN_FW, FIN_HW, 0ull, 8u, 4u));
    TEST_ASSERT_EQUAL_UINT(1u, pub_queue_empty());
    TEST_ASSERT_EQUAL_UINT64(8ull, cat.metrics.publishes);
    TEST_ASSERT_EQUAL_UINT(8u, journal_line_count());
}

/* ---- C++ consumption smoke [L5] ----------------------------------------- */

extern int vdog_finalizer_cpp_smoke(void);

void test_finalizer_cpp_smoke(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_finalizer_cpp_smoke());
}
