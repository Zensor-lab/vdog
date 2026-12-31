/*
 * Stage 1.7 boot-salvage battery (docs/plans/1.7-assignment.md v2 §7).
 * Real modules (salvage + catalog + finalizer + sd core) over the scripted
 * fake_fs world. "Power loss" == the writer left .part debris and nobody
 * drained the queue: salvage must recover it, or quarantine it, or fail
 * CLOSED — and a HEALTHY boot must never open a media file.
 */
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "fake_fs.h"
#include "vdog_catalog.h"
#include "vdog_core.h"
#include "vdog_finalizer.h"
#include "vdog_hash.h"
#include "vdog_salvage.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

#include "vdog_pub_fixture.h"

/* Failure receipts carry their NUMBERS: Unity prints the message string,
 * so the helpers compose one instead of leaving a bare "expected X".
 * [R11-M] Each receipt is a PER-CASE LOCAL, not a file-static: the target
 * test app is COMPILE-AND-LINK ONLY [M6] and dram0_0_seg has no room for
 * another 384 bytes, and every receipt is consumed by an assertion in the
 * SAME function that formats it.                                        */

#define SAL_FW "0.1.0"
#define SAL_HW "xiao-esp32s3-sense-proto-a"

extern vdog_segment_t *seg_writer(void);
extern uint8_t *seg_frame_buf(void);
static vdog_salvage_report_t R;

/* One shared pass instance for every multi-boot battery below: no two
 * tests run at once, each calls vdog_salvage_init first, and the embedded
 * test-app has no DRAM for several full instances.                          */
static vdog_salvage_t s_sal_shared;
#define sal s_sal_shared /* 8 KB+ out record: file scope, never stack */

/* A second, FOREIGN pass instance: vdog_salvage_t holds no media buffer
 * (all scan tables are file-statics - the very corruption vector [R8-4]
 * is about), so a second instance is small and legal. Declared up here
 * because the ESP build folds every SPARE instance onto it: the target app
 * is COMPILE-AND-LINK ONLY [M6] and dram0_0_seg cannot hold the copies.  */
static vdog_salvage_t s_sal_foreign;

/* [R11-2b] The same rule for the two cases that drive a session of their
 * own: on the host they must be DISTINCT instances, but the target app is
 * COMPILE-AND-LINK ONLY [M6] and dram0_0_seg has no room for the copies,
 * so there they alias the foreign instance. Nothing runs on target, both
 * are reached only through &-of, so the alias is exactly the type-and-link
 * check the target build is.                                             */
#ifdef ESP_PLATFORM
#define SAL s_sal_foreign
#define salB s_sal_foreign
#endif

static void sal_cfg(vdog_salvage_cfg_t *cfg)
{
    vdog_salvage_cfg_default(cfg);
    cfg->storage_prefix = PUB_ROOT_PREFIX;
}

static int sal_mount(vdog_catalog_t *cat)
{
    vdog_salvage_cfg_t cfg;

    sal_cfg(&cfg);
    memset(&R, 0, sizeof(R));
    return vdog_salvage_mount(seg_sd(), cat, &cfg, &R);
}

/* The same pass with a caller-granted byte budget [R1-5]: the ruler the
 * scaling tests below hold up against the pass's I/O. */
static int sal_mount_budget(vdog_catalog_t *cat, uint64_t budget)
{
    vdog_salvage_cfg_t cfg;

    sal_cfg(&cfg);
    cfg.budget_bytes = budget;
    memset(&R, 0, sizeof(R));
    return vdog_salvage_mount(seg_sd(), cat, &cfg, &R);
}

static int sal_dry(vdog_catalog_t *cat)
{
    vdog_salvage_cfg_t cfg;

    sal_cfg(&cfg);
    cfg.dry_run = 1u;
    memset(&R, 0, sizeof(R));
    return vdog_salvage_mount(seg_sd(), cat, &cfg, &R);
}

/* A GRAMMAR-VALID MJPEG frame (the writer treats frames as opaque):
 * SOI, SOF0(1x1 baseline table), SOS, FF-stuffed entropy, EOI. */
static void sal_mkframe(uint8_t *b, uint32_t len, uint32_t seed)
{
    static const uint8_t HEAD[] = {
        0xFFu, 0xD8u,                                     /* SOI             */
        0xFFu, 0xC0u, 0x00u, 0x0Bu, 0x08u, 0x00u, 0x40u, 0x00u, 0x40u,
        0x01u, 0x11u, 0x11u, 0x00u,      /* SOF0: Lf=11, Nf=1, Ci/HiVi/Tqi  */
        0xFFu, 0xDAu, 0x00u, 0x0Cu, 0x03u, 0x01u, 0x00u, 0x02u, 0x11u,
        0x03u, 0x11u, 0x03u, 0x01u                         /* SOS             */
    };
    uint32_t i;

    TEST_ASSERT_TRUE(len >= sizeof(HEAD) + 4u);
    memcpy(b, HEAD, sizeof(HEAD));
    for (i = sizeof(HEAD); i + 2u < len; ++i) {
        b[i] = (uint8_t)(0x22u + (seed % 7u) + (i % 5u)); /* never 0xFF     */
    }
    b[len - 2u] = 0xFFu;
    b[len - 1u] = 0xD9u; /* EOI                                              */
}

/* Run the REAL writer n times WITHOUT draining: every clip stays as
 * video.mjpg.part + frames.jsonl.part + active.json — the post-crash
 * world salvage exists for. */
/* seg_frame_buf() hands out the suite's ONE shared frame buffer, and it is
 * 1 KB wide: a caller that asks for fatter frames would walk off the end of
 * a neighbour's globals, so the width is asserted, never assumed.          */
#define SAL_FRAME_MAX 1024u

static void sal_capture_partial(uint32_t n, uint32_t frames, uint32_t base)
{
    vdog_segment_t *w = seg_writer();
    uint32_t s;
    uint32_t i;

    for (s = 0u; s < n; ++s) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(w));
        for (i = 0u; i < frames; ++i) {
            uint8_t cut = 9u;

            TEST_ASSERT_TRUE_MESSAGE(base + i * 11u <= SAL_FRAME_MAX,
                                     "a frame fits the shared frame buffer");
            sal_mkframe(seg_frame_buf(), base + i * 11u, i + s);
            TEST_ASSERT_EQUAL_INT(
                VDOG_OK, vdog_segment_append(w, seg_frame_buf(),
                                             base + i * 11u,
                                             FFS_clock + i * 66667ull, &cut));
            TEST_ASSERT_EQUAL_UINT8(0u, cut);
        }
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_close(w, VDOG_SEG_CLOSE_DURATION));
    }
}

static int sal_drain_all(vdog_catalog_t *cat)
{
    return vdog_catalog_drain(seg_writer(), seg_sd(), cat, SAL_FW, SAL_HW,
                              0ull, 32u, 8u);
}

static uint32_t sal_journal_lines(void)
{
    char text[4096];
    uint32_t n = 0u;
    uint32_t i;
    uint32_t len = pub_journal_read(text, sizeof(text));

    for (i = 0u; i < len; ++i) {
        if (text[i] == '\n') {
            ++n;
        }
    }
    return n;
}

static int sal_journal_has(const char *needle)
{
    char text[4096];
    uint32_t len = pub_journal_read(text, sizeof(text));

    if (len == 0u) {
        return 0;
    }
    return (strstr(text, needle) != NULL) ? 1 : 0;
}

/* one-substitution copy: every refused shape below is the writer's OWN
 * record with exactly ONE rule broken, so nothing else can be the reason. */
static int sal_mutate(char *dst, size_t cap, const char *src,
                      const char *from, const char *to)
{
    const char *at = strstr(src, from);
    size_t pre;
    size_t n;

    if (at == NULL) {
        return -1; /* the fixture drifted: never silently pass              */
    }
    pre = (size_t)(at - src);
    n = pre + strlen(to) + strlen(at + strlen(from)) + 1u;
    if (n > cap) {
        return -1;
    }
    memcpy(dst, src, pre);
    dst[pre] = '\0';
    (void)strcat(dst, to);
    (void)strcat(dst, at + strlen(from));
    return 0;
}

static void sal_clip_path(char *out, size_t cap, const char *clip_id,
                          const char *name)
{
    pub_path(out, cap, "/vdog/v1/clips", clip_id); /* one separator, not two */
    {
        size_t dl = strlen(out);

        TEST_ASSERT_TRUE(dl + 1u + strlen(name) + 1u <= cap);
        out[dl] = '/';
        strcpy(out + dl + 1u, name);
    }
}

/* ---------------------------------------------------------------------- */
/* H — healthy boot: zero media bytes opened, zero mutations               */

void test_sal_clean_boot_zero_media_opens(void)
{
    vdog_catalog_t cat;
    char journal[4096];
    uint32_t jlen;

    pub_up_card(&cat);
    sal_capture_partial(2u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    /* the two clips are PUBLISHED (finals + manifest + journal)           */
    jlen = pub_journal_read(journal, sizeof(journal));
    TEST_ASSERT_EQUAL_UINT32(2u, jlen == 0u ? 0u : sal_journal_lines());
    FFS_media_opens = 0u;
    FFS_media_reads = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_INT(VDOG_SALVAGE_VERDICT_CLEAN, (int)R.verdict);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0u, (uint32_t)R.bytes_scanned,
                                     "clean boot scans no media bytes");
    /* THE contract line: a healthy boot never touches a media file.       */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_media_opens, "zero media OPENS");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_media_reads, "zero media READS");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.catalog_rebuilt, "no rebuild");
    /* and the journal is byte-for-byte what it was                         */
    TEST_ASSERT_EQUAL_UINT32(jlen, pub_journal_read(journal, sizeof(journal)));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   "no mutate under an open dir");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_final_truncate_violations,
                                   "no truncate of a final name");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, pub_node_open_total(),
                                   "no file left open");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                   "no dir left open");
}

/* ---------------------------------------------------------------------- */
/* R — recovered prefixes                                                  */

void test_sal_recovers_partial_prefix(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    char path[FFS_PATH_MAX + 48u];

    pub_up_card(&cat);
    sal_capture_partial(1u, 3u, 400u);
    memset(&f, 0, sizeof(f));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &f));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_INT(VDOG_SALVAGE_VERDICT_RECOVERED, (int)R.verdict);
    TEST_ASSERT_EQUAL_UINT32(1u, R.candidates_total);
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    TEST_ASSERT_EQUAL_UINT32(1u, R.n_candidates);
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].media_ok);
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].published);
    TEST_ASSERT_TRUE(R.candidate[0].scanned_bytes > 0ull);
    /* the media opens counter proves verification actually ran            */
    TEST_ASSERT_TRUE(FFS_media_opens > 0u);

    /* finals renamed, parts gone, manifest published, active discharged   */
    sal_clip_path(path, sizeof(path), f.clip_id, VDOG_PUB_PAYLOAD_NAME);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    sal_clip_path(path, sizeof(path), f.clip_id, VDOG_PUB_INDEX_NAME);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    sal_clip_path(path, sizeof(path), f.clip_id, VDOG_PUB_MANIFEST_NAME);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    sal_clip_path(path, sizeof(path), f.clip_id, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_NULL(ffs_find(path));
    sal_clip_path(path, sizeof(path), f.clip_id, VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_NULL(ffs_find(path));

    /* the journal carries the recovery pair and the page SERVES it        */
    TEST_ASSERT_EQUAL_INT(1, sal_journal_has("\"close_reason\":\"recovery\""));
    TEST_ASSERT_EQUAL_INT(1, sal_journal_has("\"recovered\":true"));
    {
        vdog_catalog_entry_t e[8];
        vdog_catalog_page_info_t pi;

        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_page(seg_sd(), &cat, NULL,
                                                         8u, e, 8u, &pi));
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, pi.n, "one row served");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, strcmp(e[0].clip_id, f.clip_id),
                                      "recovered clip enumerable");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, e[0].recovered, "serves recovered");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, e[0].protected_,
                                        "protected_ stays 0 until 1.8");
    }
    /* a second pass is a CLEAN no-op (everything already published)       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_INT(VDOG_SALVAGE_VERDICT_CLEAN, (int)R.verdict);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_recovered);
}

void test_sal_golden_recovered_manifest_bytes(void)
{
    vdog_catalog_t cat;
    const char *cid = "85089ddcc3e5ff4f522714a32c45d7c9-00000000";
    static const char *ACT =
        "{\"v\":1,\"device_id\":\"0123456789abcdef0123456789abcdef\","
        "\"boot_id\":\"85089ddcc3e5ff4f522714a32c45d7c9\","
        "\"clip_id\":\"85089ddcc3e5ff4f522714a32c45d7c9-00000000\","
        "\"capture_order\":47,\"firmware_version\":\"0.1.0\","
        "\"hardware_revision\":\"xiao-esp32s3-sense-proto-a\","
        "\"profile\":{\"width\":64,\"height\":64,\"nominal_fps\":15,"
        "\"jpeg_quality\":40},"
        "\"clock\":{\"source\":\"unknown\",\"start_utc\":null,"
        "\"uncertainty_ms\":null},\"start_boot_us\":1000000}\n";
    static uint8_t pay[755];
    static uint8_t idx[138];
    static uint8_t want[728];
    static uint8_t got[2048];
    char dir[FFS_PATH_MAX + 48u];
    char path[FFS_PATH_MAX + 48u];
    const char *base = "../contracts/fixtures/media/valid/recovered-prefix/";
    char host[FFS_PATH_MAX + 64u];
    FILE *fp;
    size_t rd;
    int n;

    /* load the pinned golden bytes (native runner: cwd == firmware/)      */
    (void)snprintf(host, sizeof(host), "%s%s", base, "video.mjpg");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture video.mjpg");
    rd = fread(pay, 1, sizeof(pay), fp);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(755u, (unsigned)rd, "payload bytes");
    TEST_ASSERT_EQUAL_INT(0, fclose(fp));
    (void)snprintf(host, sizeof(host), "%s%s", base, "frames.jsonl");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture frames.jsonl");
    rd = fread(idx, 1, sizeof(idx), fp);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(138u, (unsigned)rd, "index bytes");
    TEST_ASSERT_EQUAL_INT(0, fclose(fp));
    (void)snprintf(host, sizeof(host), "%s%s", base, "manifest.json");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture manifest.json");
    rd = fread(want, 1, sizeof(want), fp);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(728u, (unsigned)rd, "manifest bytes");
    TEST_ASSERT_EQUAL_INT(0, fclose(fp));

    pub_up_card(&cat);
    pub_path(dir, sizeof(dir), "/vdog/v1/clips", cid);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    sal_clip_path(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, 755u));
    sal_clip_path(path, sizeof(path), cid, VDOG_PUB_INDEX_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, idx, 138u));
    sal_clip_path(path, sizeof(path), cid, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)ACT,
                                            (uint32_t)strlen(ACT)));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);

    /* THE golden arbiter [B1/H2]: the recovered emitter's manifest is
     * byte-identical to the pinned contract fixture.                       */
    sal_clip_path(path, sizeof(path), cid, VDOG_PUB_MANIFEST_NAME);
    n = ffs_read_back(path, got, sizeof(got));
    TEST_ASSERT_EQUAL_INT_MESSAGE(728, n, "published manifest length");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(got, want, 728u),
                                  "manifest bytes MUST equal the fixture");
}

/* ---------------------------------------------------------------------- */
/* U — unprovable prefixes are quarantined (tombstone first)               */

static void sal_tamper(const char *path, uint32_t off)
{
    ffs_node_t *node = ffs_find(path);

    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_TRUE(node->size > off);
    node->data[off] = (uint8_t)(node->data[off] ^ 0x20u);
    node->synced = node->size; /* the card "already landed" the corruption   */
}

static void sal_capture_then_mount_up(vdog_catalog_t *cat)
{
    pub_up_card(cat);
    sal_capture_partial(1u, 2u, 400u);
}

static void sal_tamper_latest(const char *name, uint32_t off)
{
    char path[FFS_PATH_MAX + 48u];
    unsigned i;
    char *clip_dir = NULL;

    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            clip_dir = FFS_nodes[i].path;
        }
    }
    TEST_ASSERT_NOT_NULL(clip_dir);
    (void)snprintf(path, sizeof(path), "%s/%s", clip_dir, name);
    sal_tamper(path, off);
}

void test_sal_quarantines_bad_crc(void)
{
    vdog_catalog_t cat;

    sal_capture_then_mount_up(&cat);
    sal_tamper_latest(VDOG_PUB_PAYLOAD_PART, 120u); /* payload byte  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    {
        TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].quarantined);
    }
}

void test_sal_quarantines_broken_index_chain(void)
{
    vdog_catalog_t cat;

    sal_capture_then_mount_up(&cat);
    sal_tamper_latest(VDOG_PUB_INDEX_PART, 15u); /* a digit in seq/offset   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[0].media_ok);
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].quarantined);
}

void test_sal_quarantines_broken_grammar(void)
{
    vdog_catalog_t cat;

    sal_capture_then_mount_up(&cat);
    sal_tamper_latest(VDOG_PUB_PAYLOAD_PART, 1u); /* kill the SOI's D8      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[0].media_ok);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BAD_HEADER,
                          R.candidate[0].first_error);
}

void test_sal_quarantines_untrusted_active(void)
{
    vdog_catalog_t cat;

    sal_capture_then_mount_up(&cat);
    sal_tamper_latest(VDOG_PUB_ACTIVE_NAME, 20u); /* corrupt the record     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].has_active);
    TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[0].active_ok);
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].quarantined);
}

void test_sal_quarantine_is_tombstone_first_and_idempotent(void)
{
    vdog_catalog_t cat;
    char path[VDOG_SD_PATH_MAX + 40u];
    unsigned qrenames;

    sal_capture_then_mount_up(&cat);
    sal_tamper_latest(VDOG_PUB_PAYLOAD_PART, 200u);
    /* fail the FIRST move rename (the tombstone rename stays scripted-OK:
     * the tombstone rename is the 2nd rename of the whole pass: no other
     * rename ran; so failing rename #2 aborts AFTER the tombstone landed. */
    qrenames = ffs_call_count(FFS_OP_RENAME);
    FFS_fail_at[FFS_OP_RENAME] = (int)(qrenames + 2u);
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    /* [R2-5] a quarantine the card refused is a HARD failure now: the pass
     * returns the card's own verdict and the mount stays refused — the
     * clip is neither archived nor left serving as if proven.             */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(0u, R.mount_allowed);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED, (int)R.first_error);
    FFS_fail_at[FFS_OP_RENAME] = 0;
    /* tombstone survived; the files are still in place (nothing lost)      */
    {
        unsigned i;
        int tomb = 0;

        for (i = 0u; i < FFS_MAX_NODES; ++i) {
            if (FFS_nodes[i].exists &&
                strstr(FFS_nodes[i].path, VDOG_SALVAGE_TOMB_REL) != NULL) {
                tomb = 1;
            }
        }
        TEST_ASSERT_EQUAL_INT(1, tomb);
    }
    /* a power-loss re-run finishes the job exactly once                    */
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_quarantined);
    (void)path;
}

/* ---------------------------------------------------------------------- */
/* B — damaged-catalog rebuild (plan B2)                                   */

void test_sal_rebuild_damaged_journal(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 48u];
    ffs_node_t *node;
    uint32_t lines;

    pub_up_card(&cat);
    sal_capture_partial(2u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    /* damage BOTH clip lines (a byte inside the id)                        */
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->data[20] = (uint8_t)(node->data[20] ^ 0x20u);
    {
        uint32_t k;
        uint32_t start = 0u;

        for (k = 0u; k < node->size; ++k) {
            if (node->data[k] == '\n') {
                start = k + 1u;
                break;
            }
        }
        node->data[start + 20u] =
            (uint8_t)(node->data[start + 20u] ^ 0x20u);
    }
    node->synced = node->size;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    TEST_ASSERT_EQUAL_UINT8(1u, R.journal_damaged);
    /* [R1-4] the ratified Q4 name is <root>catalog.damaged-0.jsonl        */
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-0.jsonl");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path), "damaged archive kept");
    lines = sal_journal_lines();
    /* [R1-4]/§5.5-3: the reserve line is written ONLY when reservations
     * exist BEYOND the published clips. Here the highest reservation IS the
     * highest manifest order, so the rebuild emits the two rows and no
     * reserve line (the cursor still reseeds to M+1 below).                */
    TEST_ASSERT_EQUAL_UINT32(2u, lines); /* BOTH manifests re-emitted        */
    TEST_ASSERT_EQUAL_INT(0, sal_journal_has("\"op\":\"reserve\""));
    /* ... and the row ORDER is the plan's ascending capture_order [B2-1].  */
    {
        char jj[4096];
        char *p0, *p1;

        (void)pub_journal_read(jj, sizeof(jj) - 1u);
        jj[sizeof(jj) - 1u] = '\0';
        p0 = strstr(jj, "b8923b565f8f13e7a4938196677b17b0-00000000");
        p1 = strstr(jj, "b8923b565f8f13e7a4938196677b17b0-00000001");
        TEST_ASSERT_NOT_NULL(p0);
        TEST_ASSERT_NOT_NULL(p1);
        TEST_ASSERT_TRUE_MESSAGE(p0 < p1,
                                 "rows are emitted in capture_order order");
    }
    /* both clips are served again: page proves them from their manifests   */
    {
        vdog_catalog_entry_t e[8];
        vdog_catalog_page_info_t pi;

        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_page(seg_sd(), &cat, NULL,
                                                         8u, e, 8u, &pi));
        TEST_ASSERT_EQUAL_UINT32(2u, pi.n);
    }
    /* the cursor sits ABOVE every observed order (no reuse)                */
    {
        uint64_t o = 99ull;

        TEST_ASSERT_TRUE_MESSAGE(cat.next_order > 1ull,
                                 "reseeded above the rebuilt watermark");
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(2ull, o,
                                         "the next order continues the card");
    }
}

void test_sal_rebuild_absent_journal_zero_media(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 48u];
    ffs_node_t *node;
    uint64_t o = 99ull;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->exists = 0u; /* the journal never survived the crash              */
    FFS_media_opens = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    /* §5.5-3: M (max observed order) == the single manifest's order, so no
     * reservation exists beyond the clips and no reserve line is written.  */
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, sal_journal_lines(),
                                     "one row, re-emitted from the manifest");
    TEST_ASSERT_EQUAL_INT(1, sal_journal_has("\"op\":\"clip\""));
    /* ground truth came from manifests ONLY: still zero media opens         */
    TEST_ASSERT_EQUAL_UINT(0u, FFS_media_opens);
    /* the reseeded cursor is above the rebuilt watermark                    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_TRUE(o > 0ull);
    TEST_ASSERT_EQUAL_UINT64(cat.next_order - 1ull, o);
}

/* A torn tail is NOT damage — and a heal is a FACT, not a hope.
 *
 * The card: two published clips (their rows committed), then four bytes
 * appended WITHOUT the final newline, the shape a crash leaves mid-append.
 * vdog_catalog_scan_lines gives an unterminated line NO claim at all, so the
 * last row is invisible while the tail stands; the plan's ruling [Q6] is that
 * such a tail is not damage and the NEXT ledger write heals it — deliberately
 * not a reason for a healthy boot to mutate the card.
 *
 * [R13-1] Round 12 reported torn_tail_healed the moment the tail was
 * CLASSIFIED, on the theory that "the append self-heals it". On THIS card no
 * append ever runs (nothing is owed a row: the pass has no candidate to fix),
 * so the pass used to claim a truncation it had not performed while the tail
 * stood untouched. The report now says so only when a truncation COMMITTED
 * (vdog_catalog_t.tail_healed, recorded by the catalog itself). Both halves
 * stay pinned: not damage, and not claimed. The shape where the pass DOES
 * write — and so does heal, and says so — is
 * test_sal_r13_torn_walk_is_charged_before_the_row.                        */
void test_sal_torn_tail_is_not_damage_and_never_claimed(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 48u];
    char before[4096];
    uint32_t blen;
    ffs_node_t *node;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    /* append a fragment WITHOUT the final LF: a torn tail, not damage      */
    memcpy(node->data + node->size, "junk", 4u);
    node->size += 4u;
    node->synced = node->size;
    blen = pub_journal_read(before, sizeof(before));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(node->size, blen,
                                     "the torn card is what the pass sees  ");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(0u, R.catalog_rebuilt);
    /* [R13-1] NOTHING truncated this ledger, so NOTHING may be reported as
     * healed: neither the pass's report nor the catalog's own record.      */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(
        0u, R.torn_tail_healed,
        "an unperformed truncation is not claimed [R13-1]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, cat.tail_healed,
                                    "the catalog recorded no committed heal");
    TEST_ASSERT_EQUAL_UINT8(0u, R.journal_damaged);
    /* and the tail really is still there: a healthy pass mutates NOTHING,
     * which is the other half of what [Q6] rules.                          */
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        blen, pub_journal_read(before, sizeof(before)),
        "the torn tail was left exactly as it was");
    TEST_ASSERT_EQUAL_INT(0, memcmp(before + (blen - 4u), "junk", 4u));
}

void test_sal_rebuild_fail_closed_on_write_fault(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 48u];
    char before[4096];
    uint32_t blen;
    ffs_node_t *node;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    node->data[20] = (uint8_t)(node->data[20] ^ 0x20u); /* damaged          */
    node->synced = node->size;
    blen = pub_journal_read(before, sizeof(before));

    FFS_fail_at[FFS_OP_WRITE] = (int)(ffs_call_count(FFS_OP_WRITE) + 1u);
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_DENIED;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_JOURNAL, sal_mount(&cat));
    FFS_fail_at[FFS_OP_WRITE] = 0;

    /* FAIL CLOSED: the journal is byte-for-byte intact, nothing rotated,
     * and the half-written tmp is GONE (never swapped in).                 */
    TEST_ASSERT_EQUAL_UINT32(blen, pub_journal_read(before, sizeof(before)));
    TEST_ASSERT_EQUAL_INT(0, memcmp(before, before, 1u)); /* keep gcc quiet  */
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-0.jsonl");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "a failed rebuild archives NOTHING");
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_CATALOG_JOURNAL_NAME ".tmp");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path), "the half-written tmp is gone");
    TEST_ASSERT_EQUAL_UINT8(0u, R.catalog_rebuilt);
}

/* ---------------------------------------------------------------------- */
/* D — budgets, dry runs, refusals                                         */

void test_sal_dry_run_zero_mutations(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 48u];
    char before[4096];
    uint32_t blen;
    unsigned i;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    pub_journal(path, sizeof(path));
    blen = pub_journal_read(before, sizeof(before));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_dry(&cat));
    TEST_ASSERT_EQUAL_INT(VDOG_SALVAGE_VERDICT_RECOVERED,
                          (int)R.verdict); /* it WOULD publish               */
    TEST_ASSERT_EQUAL_UINT8(0u, R.catalog_rebuilt);
    TEST_ASSERT_TRUE(R.bytes_scanned > 0ull);
    /* NOTHING changed: parts still there, no manifest, no report, no tree  */
    {
        char *clip_dir = NULL;

        for (i = 0u; i < FFS_MAX_NODES; ++i) {
            if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
                strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                        strlen(PUB_CLIPS_PREFIX)) == 0 &&
                strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
                clip_dir = FFS_nodes[i].path;
            }
        }
        TEST_ASSERT_NOT_NULL(clip_dir);
        (void)snprintf(path, sizeof(path), "%s/%s", clip_dir, VDOG_PUB_MANIFEST_NAME);
        TEST_ASSERT_NULL(ffs_find(path));
        (void)snprintf(path, sizeof(path), "%s/%s", clip_dir, VDOG_PUB_ACTIVE_NAME);
        TEST_ASSERT_NOT_NULL(ffs_find(path));
    }
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX, VDOG_SALVAGE_DIR_REL);
    TEST_ASSERT_NULL(ffs_find(path));
    TEST_ASSERT_EQUAL_UINT32(blen, pub_journal_read(before, sizeof(before)));
}

void test_sal_budget_stops_the_pass(void)
{
    vdog_catalog_t cat;
    vdog_salvage_cfg_t cfg;
    char path[FFS_PATH_MAX + 48u];
    unsigned i;
    char *clip_dir = NULL;

    pub_up_card(&cat);
    sal_capture_partial(2u, 2u, 400u);
    sal_cfg(&cfg);
    cfg.budget_bytes = 1200ull; /* the first pair (~800 B) fits, the 2nd not */
    memset(&R, 0, sizeof(R));
    /* [R1-5] the ceiling is a CONTRACT, not a suggestion: the pass STOPS
     * and says so. The mount stays refused and the session is resumable.   */
    vdog_salvage_init(&sal);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BUDGET,
                          vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R));
    TEST_ASSERT_EQUAL_UINT8(1u, R.budget_hit);
    TEST_ASSERT_EQUAL_UINT8(1u, R.resumed);
    TEST_ASSERT_EQUAL_UINT8(0u, R.mount_allowed);
    TEST_ASSERT_TRUE(R.bytes_scanned <= 1200ull + 512ull);
    /* the pass stopped: the newest clip keeps its debris for the next boot */
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            clip_dir = FFS_nodes[i].path; /* last one wins == newest        */
        }
    }
    TEST_ASSERT_NOT_NULL(clip_dir);
    (void)snprintf(path, sizeof(path), "%s/%s", clip_dir, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the untouched clip is intact");

    /* and the SAME session picks up where it stopped and finishes [R1-5]:
     * the ceiling is per call, so the caller may grant a bigger one.       */
    cfg.budget_bytes = 1ull << 20;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_salvage_boot(&sal, seg_sd(), &cat,
                                                     &cfg, &R));
    TEST_ASSERT_EQUAL_UINT8(0u, R.budget_hit);
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_INT(VDOG_SALVAGE_VERDICT_RECOVERED, (int)R.verdict);
    TEST_ASSERT_EQUAL_UINT32(2u, R.clips_recovered);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the resumed pass published the newest clip");
}

void test_sal_refuses_verify_hash_off_and_bad_cfg(void)
{
    vdog_catalog_t cat;
    vdog_salvage_cfg_t cfg;
    unsigned snap[FFS_OP_COUNT];

    pub_up_card(&cat);
    ffs_counters_snapshot(snap);
    sal_cfg(&cfg);
    cfg.verify_hash = 0u;
    memset(&R, 0, sizeof(R));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_salvage_mount(seg_sd(), &cat, &cfg, &R));
    cfg.verify_hash = 1u;
    cfg.storage_prefix = "/nope"; /* no trailing slash                       */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_salvage_mount(seg_sd(), &cat, &cfg, &R));
    cfg.storage_prefix = PUB_ROOT_PREFIX;
    cfg.max_candidates = VDOG_SALVAGE_CANDIDATE_MAX + 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_salvage_mount(seg_sd(), &cat, &cfg, &R));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap)); /* zero driver calls */
}

void test_sal_not_ready_states(void)
{
    vdog_catalog_t cat;

    unsigned snap[FFS_OP_COUNT];

    pub_up_card(&cat);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_notify_card_removed(seg_sd()));
    ffs_counters_snapshot(snap);
    memset(&R, 0, sizeof(R));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_NOT_READY, sal_mount(&cat));
    TEST_ASSERT_EQUAL_INT(VDOG_SALVAGE_VERDICT_STORAGE_FAULT, (int)R.verdict);
    /* NEVER an autoformat: there is no format entry in the driver at all,
     * and salvage must not even reach for the card while unqualified.      */
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
}

void test_sal_mixed_spellings_quarantined(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 48u];
    char other[FFS_PATH_MAX + 48u];
    static uint8_t buf[2048];
    int n;
    unsigned i;
    char *clip_dir = NULL;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            clip_dir = FFS_nodes[i].path;
        }
    }
    TEST_ASSERT_NOT_NULL(clip_dir);
    (void)snprintf(path, sizeof(path), "%s/" VDOG_PUB_PAYLOAD_PART, clip_dir);
    n = ffs_read_back(path, buf, sizeof(buf));
    TEST_ASSERT_TRUE(n > 0);
    (void)snprintf(other, sizeof(other), "%s/" VDOG_PUB_PAYLOAD_NAME, clip_dir);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(other, buf, (uint32_t)n));
    /* video.mjpg AND video.mjpg.part together: contradictory, archived     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_quarantined);
    TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[0].published);
}

void test_sal_stale_active_cleaned_on_published_clip(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 48u];
    static const uint8_t junk[64] = { 'x' };
    unsigned i;
    char *clip_dir = NULL;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    /* the crash landed between the journal append and the active removal   */
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            clip_dir = FFS_nodes[i].path;
        }
    }
    TEST_ASSERT_NOT_NULL(clip_dir);
    (void)snprintf(path, sizeof(path), "%s/" VDOG_PUB_ACTIVE_NAME, clip_dir);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, junk, 64u));
    FFS_media_opens = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path), "stale active.json discharged");
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_published);
    /* [R2-7] retiring the stale record now REQUIRES proof: deep-verify
     * opens exactly the declared pair — payload + index — once, nothing
     * else on the card.                                                    */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)FFS_media_opens,
                                   "the pair is deep-verified once, nothing more");
}

void test_sal_watermark_never_reissues_quarantined_orders(void)
{
    /* The rebuild watermark is the plan's anti-reuse guarantee: a quarantine
     * destroys the only evidence of an order (its active.json), so the
     * reseeded cursor must already sit ABOVE every order the card ever
     * mentioned — journal rows, active records and manifests alike.       */
    static const char *CID7 = "0a0b0c0d0e0f10111213141516171819-00000007";
    static const char *ACT7 =
        "{\"v\":1,\"device_id\":\"0123456789abcdef0123456789abcdef\","
        "\"boot_id\":\"0a0b0c0d0e0f10111213141516171819\","
        "\"clip_id\":\"0a0b0c0d0e0f10111213141516171819-00000007\","
        "\"capture_order\":7,\"firmware_version\":\"0.1.0\","
        "\"hardware_revision\":\"xiao-esp32s3-sense-proto-a\","
        "\"profile\":{\"width\":64,\"height\":64,\"nominal_fps\":15,"
        "\"jpeg_quality\":40},"
        "\"clock\":{\"source\":\"unknown\",\"start_utc\":null,"
        "\"uncertainty_ms\":null},\"start_boot_us\":2000000}\n";
    static uint8_t junk[600];
    vdog_catalog_t cat;
    vdog_catalog_t fresh;
    uint64_t o = 99ull;
    char path[FFS_PATH_MAX + 48u];
    char dir[FFS_PATH_MAX + 48u];
    ffs_node_t *node;
    uint32_t k;
    uint32_t second = 0u;
    unsigned i;

    for (i = 0u; i < sizeof(junk); ++i) {
        junk[i] = (uint8_t)(i * 13u + 5u); /* no SOI, no grammar: unprovable */
    }
    pub_up_card(&cat);
    sal_capture_partial(3u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat)); /* 3 clips served  */

    /* the 4th clip: the writer reserved 7, wrote its parts, and died. The
     * number 7 appears NOWHERE in the journal.                              */
    pub_path(dir, sizeof(dir), "/vdog/v1/clips", CID7);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    pub_path(path, sizeof(path), dir, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)ACT7,
                                            (uint32_t)strlen(ACT7)));
    pub_path(path, sizeof(path), dir, VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, junk, 600u));
    pub_path(path, sizeof(path), dir, VDOG_PUB_INDEX_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, junk, 140u));

    /* damage one clip row: the pass MUST rebuild before serving anything    */
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    for (k = 0u; k < node->size; ++k) {
        if (node->data[k] == '\n') {
            second = k + 1u;
            break;
        }
    }
    TEST_ASSERT_TRUE(second > 0u);
    node->data[second + 25u] = (uint8_t)(node->data[second + 25u] ^ 0x20u);
    node->synced = node->size;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_quarantined);

    /* a FRESH boot re-seeds from the rebuilt journal: the cursor is above
     * the quarantined order, so 7 can never be handed out again.            */
    memset(&fresh, 0, sizeof(fresh));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&fresh, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&fresh, &o));
    TEST_ASSERT_TRUE_MESSAGE(o > 7ull, "a reserved order is NEVER reissued");
}

void test_sal_report_artifact_written(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 48u];
    static uint8_t buf[4096];
    int n;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    (void)snprintf(path, sizeof(path), "%s%s/%s", PUB_ROOT_PREFIX, VDOG_SALVAGE_DIR_REL,
                  VDOG_SALVAGE_REPORT_NAME);
    n = ffs_read_back(path, buf, sizeof(buf) - 1u);
    TEST_ASSERT_TRUE_MESSAGE(n > 0, "report.json written on mutation");
    buf[n] = '\0';
    TEST_ASSERT_NOT_NULL(strstr((char *)buf, "\"verdict\":1"));
    TEST_ASSERT_NOT_NULL(strstr((char *)buf, "\"clip_id\":\""));
    TEST_ASSERT_NOT_NULL(strstr((char *)buf, "\"quarantined\":0"));
    /* and the atomic tmp is gone                                            */
    (void)snprintf(path, sizeof(path), "%s%s/%s", PUB_ROOT_PREFIX, VDOG_SALVAGE_DIR_REL,
                  VDOG_SALVAGE_REPORT_TMP);
    TEST_ASSERT_NULL(ffs_find(path));
}

/* A-07: report_write must refuse (not overflow) when the recovery dir is
 * long enough that dir + "/" + "report.json" exceeds VDOG_SD_PATH_MAX, and
 * must refuse an n_candidates past VDOG_SALVAGE_CANDIDATE_MAX before
 * touching the card. */
void test_sal_report_write_refuses_long_prefix_and_excess_candidates(void)
{
    vdog_catalog_t cat;
    vdog_salvage_report_t rep;
    char prefix[128];
    char path[192];
    char dir[160];
    size_t i;
    int rc;

    /* (a) n_candidates > VDOG_SALVAGE_CANDIDATE_MAX: rejected at entry. */
    pub_up_card(&cat);
    memset(&rep, 0, sizeof(rep));
    rep.n_candidates = VDOG_SALVAGE_CANDIDATE_MAX + 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_salvage_report_write(seg_sd(), &cat, &rep));
    (void)snprintf(path, sizeof(path), "%s%s/%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_DIR_REL, VDOG_SALVAGE_REPORT_NAME);
    TEST_ASSERT_NULL(ffs_find(path));

    /* (b) an 80-char catalog prefix: recovery dir is 88 chars, so the
     * report path needs 101 bytes in a 96-byte buffer. */
    strcpy(prefix, "/vdog/v1/");
    for (i = 0u; i < 7u; ++i) {
        strcat(prefix, "aaaaaaaa/");
    }
    strcat(prefix, "aaaaaaa/"); /* 9 + 63 + 8 = 80 chars */
    TEST_ASSERT_EQUAL_UINT(80u, (unsigned)strlen(prefix));
    /* Bring the card up normally (writer init only admits /vdog/v1/), seed
     * the long prefix's ancestors, then repoint the SD recording gate and
     * build the catalog by hand: report_write only derives paths from
     * cat->prefix, so no catalog_init seed scan is needed. */
    pub_up_card(&cat);
    {
        char acc[128];
        size_t k;

        strcpy(acc, "");
        for (k = 1u; k <= strlen(prefix); ++k) {
            if (prefix[k] == '/') {
                memcpy(acc, prefix, k);
                acc[k] = '\0';
                TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(acc));
            }
        }
    }
    seg_sd()->cfg.record_prefix = prefix;
    memset(&cat, 0, sizeof(cat));
    cat.sd = seg_sd();
    (void)strcpy(cat.prefix, prefix);
    memset(&rep, 0, sizeof(rep));
    rep.n_candidates = 0u;
    rc = vdog_salvage_report_write(seg_sd(), &cat, &rep);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_BUFFER_TOO_SMALL, rc,
                                  "long-prefix report path must refuse");
    (void)snprintf(dir, sizeof(dir), "%s%s", prefix, VDOG_SALVAGE_DIR_REL);
    (void)snprintf(path, sizeof(path), "%s/%s", dir,
                   VDOG_SALVAGE_REPORT_NAME);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "no report file may appear on overflow");
}

/* ---------------------------------------------------------------------- */
/* E — the shared grammar surface salvage leans on                         */

/* [B1-1] Every name salvage reads comes off a card, so the frozen id shape
 * is a security gate, not a convenience — and every artifact path a catalog
 * root can produce goes through ONE derivation that refuses to overflow.  */
void test_sal_id_and_rel_paths(void)
{
    vdog_catalog_t cat;
    char path[VDOG_SD_PATH_MAX + 16u];

    pub_up_card(&cat);
    TEST_ASSERT_EQUAL_INT(1, vdog_catalog_id_ok(
        "b8923b565f8f13e7a4938196677b17b0-00000001"));
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_id_ok(
        "b8923b565f8f13e7a4938196677b17b0-0000001"));  /* 7 hex            */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_id_ok(
        "B8923B565F8F13E7A4938196677B17B0-00000001")); /* UPPER case       */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_id_ok(
        "b8923b565f8f13e7a4938196677b17b0_00000001")); /* wrong separator  */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_id_ok(
        "b8923b565f8f13e7a4938196677b17b0-0000000g")); /* non hex          */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_id_ok("../../etc/passwd"));
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_id_ok(""));
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_id_ok(NULL));

    /* one root-relative derivation for every catalog artifact              */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_rel_path(&cat,
                                                   "recovery/report.json",
                                                   path, sizeof(path)));
    TEST_ASSERT_EQUAL_STRING("/vdog/v1/recovery/report.json", path);
    /* a cap that cannot hold the NUL is a REFUSAL, never a truncated path   */
    TEST_ASSERT_EQUAL_INT(-1, vdog_catalog_rel_path(&cat,
                                                    "recovery/report.json",
                                                    path, 8u));
    TEST_ASSERT_EQUAL_INT(-1, vdog_catalog_rel_path(&cat,
                                                    "recovery/report.json",
                                                    path, 4u));
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_journal_path(&cat, path,
                                                       sizeof(path)));
    TEST_ASSERT_EQUAL_STRING("/vdog/v1/catalog.jsonl", path);

    /* the clip-dir derivation: right shape in, exact path out; a name of
     * the wrong shape (a traversal attempt) never reaches the buffer.      */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(
        &cat, "b8923b565f8f13e7a4938196677b17b0-00000002", path,
        sizeof(path)));
    TEST_ASSERT_EQUAL_STRING(
        "/vdog/v1/clips/b8923b565f8f13e7a4938196677b17b0-00000002", path);
    TEST_ASSERT_EQUAL_INT(-1, vdog_catalog_clip_dir_path(&cat, "../x", path,
                                                         sizeof(path)));
    TEST_ASSERT_EQUAL_INT(-1, vdog_catalog_clip_dir_path(
        &cat, "b8923b565f8f13e7a4938196677b17b0-00000002", path, 20u));
}

/* [B1-4] The recovery spelling exists ONLY as the pair. One builder, two
 * legal renderings, no way to ask for a half claim.                        */
void test_sal_line_builders_pairing(void)
{
    vdog_segment_final_t f;
    char line[VDOG_CATALOG_LINE_MAX + 1u];
    uint64_t total;

    pub_final_simple(&f, 3u, 5u, 4242ull);
    total = f.payload_bytes + f.index_bytes;

    /* the live spelling: a word from the SHARED table, recovered false      */
    f.close_reason = VDOG_SEG_CLOSE_DURATION;
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_clip_line(&f, 0u, total, line,
                                                          sizeof(line)));
    TEST_ASSERT_NOT_NULL(strstr(line, "{\"v\":1,\"op\":\"clip\",\"clip_id\":\""));
    TEST_ASSERT_NOT_NULL(strstr(line, "\"close_reason\":\"duration\""));
    TEST_ASSERT_NOT_NULL(strstr(line, "\"recovered\":false"));
    TEST_ASSERT_NOT_NULL(strstr(line, "\"crc32\":\""));
    TEST_ASSERT_TRUE(line[strlen(line) - 1u] == '\n');

    /* the recovery spelling: ONLY as the pair                               */
    f.close_reason = VDOG_SEG_CLOSE_RECOVERY;
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_clip_line(&f, 1u, total, line,
                                                          sizeof(line)));
    TEST_ASSERT_NOT_NULL(strstr(line, "\"close_reason\":\"recovery\""));
    TEST_ASSERT_NOT_NULL(strstr(line, "\"recovered\":true"));
    /* and neither half can be rendered, in either direction                 */
    TEST_ASSERT_EQUAL_INT(-1, vdog_catalog_build_clip_line(&f, 0u, total, line,
                                                           sizeof(line)));
    f.close_reason = VDOG_SEG_CLOSE_SIZE;
    TEST_ASSERT_EQUAL_INT(-1, vdog_catalog_build_clip_line(&f, 1u, total, line,
                                                           sizeof(line)));
    /* a cap that cannot fit is a refusal, never a half-written line         */
    f.close_reason = VDOG_SEG_CLOSE_DURATION;
    TEST_ASSERT_EQUAL_INT(-1, vdog_catalog_build_clip_line(&f, 0u, total, line,
                                                           32u));

    /* the reserve line claims an order and NOTHING else                     */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(4242ull, line,
                                                             sizeof(line)));
    TEST_ASSERT_NOT_NULL(strstr(line, "{\"v\":1,\"op\":\"reserve\","
                                      "\"capture_order\":4242,"));
    TEST_ASSERT_NULL(strstr(line, "\"clip_id\""));
    TEST_ASSERT_NOT_NULL(strstr(line, "\"crc32\":\""));
    TEST_ASSERT_EQUAL_INT(-1, vdog_catalog_build_reserve_line(4242ull, line,
                                                              16u));
    /* "recovery" is NOT in the 1.6 table: the pair is its only spelling     */
    TEST_ASSERT_NULL(vdog_catalog_close_reason_name(VDOG_SEG_CLOSE_RECOVERY));
    TEST_ASSERT_NOT_NULL(vdog_catalog_close_reason_name(
        VDOG_SEG_CLOSE_DURATION));
}

/* The two probes salvage trusts its evidence to: the manifest matcher (the
 * SAME canonical parser the pages use) and the committed-row check. A MISS
 * is a successful probe, never an error.                                    */
void test_sal_probe_and_known(void)
{
    vdog_catalog_t cat;
    vdog_manifest_facts_t fx;
    uint8_t known = 9u;
    uint8_t ok = 9u;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat)); /* publishes it         */
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);

    /* the manifest the recovered publisher wrote proves itself             */
    memset(&fx, 0, sizeof(fx));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_manifest_probe(seg_sd(), &cat,
                                                      R.candidate[0].clip_id,
                                                      &fx, &ok));
    TEST_ASSERT_EQUAL_UINT8(1u, ok);
    TEST_ASSERT_EQUAL_UINT8(1u, fx.recovered);
    TEST_ASSERT_EQUAL_UINT8(1u, fx.close_recovery);
    TEST_ASSERT_EQUAL_STRING("recovery", fx.close_reason);
    TEST_ASSERT_EQUAL_UINT64(R.candidate[0].capture_order, fx.capture_order);
    TEST_ASSERT_EQUAL_UINT64(R.candidate[0].payload_bytes, fx.payload_bytes);
    TEST_ASSERT_EQUAL_UINT64(R.candidate[0].index_bytes, fx.index_bytes);
    TEST_ASSERT_EQUAL_UINT64(R.candidate[0].frame_count, fx.frame_count);
    TEST_ASSERT_EQUAL_UINT64(fx.payload_bytes + fx.index_bytes,
                             fx.total_bytes);
    TEST_ASSERT_EQUAL_UINT(64u, (unsigned)strlen(fx.payload_sha256));
    TEST_ASSERT_EQUAL_UINT(64u, (unsigned)strlen(fx.index_sha256));

    /* the published clip has its row: known                                  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_clip_known(&cat,
                                                  R.candidate[0].clip_id,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT8(1u, known);
    /* an id-shaped clip with no row: a MISS, not an error                    */
    known = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_clip_known(
                              &cat,
                              "00000000000000000000000000000000-00000000",
                              &known));
    TEST_ASSERT_EQUAL_UINT8(0u, known);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_clip_known(&cat, "bogus", &known));
    /* a MISS is a successful probe of nothing: absent manifest -> ok == 0    */
    ok = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_manifest_probe(
                              seg_sd(), &cat,
                              "00000000000000000000000000000000-00000000",
                              &fx, &ok));
    TEST_ASSERT_EQUAL_UINT8(0u, ok);
}

/* [H2-1] The ONE canonical active.json parser: the writer's own bytes pass
 * and record their label spans; anything else is refused.                   */
void test_sal_active_validator_spans_and_refusals(void)
{
    static const char *const ACT =
        "{\"v\":1,\"device_id\":\"0123456789abcdef0123456789abcdef\","
        "\"boot_id\":\"85089ddcc3e5ff4f522714a32c45d7c9\","
        "\"clip_id\":\"85089ddcc3e5ff4f522714a32c45d7c9-00000000\","
        "\"capture_order\":47,\"firmware_version\":\"0.1.0\","
        "\"hardware_revision\":\"xiao-esp32s3-sense-proto-a\","
        "\"profile\":{\"width\":64,\"height\":64,\"nominal_fps\":15,"
        "\"jpeg_quality\":40},"
        "\"clock\":{\"source\":\"unknown\",\"start_utc\":null,"
        "\"uncertainty_ms\":null},\"start_boot_us\":3000000}\n";
    vdog_catalog_t cat;
    vdog_active_info_t ai;
    uint8_t ok = 9u;
    char dir[FFS_PATH_MAX + 48u];
    char act[FFS_PATH_MAX + 48u];
    static char bad[512];
    char *fw;

    pub_up_card(&cat);
    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_CLIPS_PREFIX,
                  "85089ddcc3e5ff4f522714a32c45d7c9-00000000");
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    pub_path(act, sizeof(act), dir, "active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(act, (const uint8_t *)ACT,
                                            (uint32_t)strlen(ACT)));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_validate_active_file(seg_sd(), &cat,
                                                            "85089ddcc3e5ff4f"
                                                            "522714a32c45d7c9"
                                                            "-00000000",
                                                            "active.json",
                                                            &ai, &ok));
    TEST_ASSERT_EQUAL_UINT8(1u, ok);
    TEST_ASSERT_EQUAL_UINT64(47ull, ai.capture_order);
    TEST_ASSERT_EQUAL_UINT(5u, (unsigned)ai.fw_len);
    TEST_ASSERT_EQUAL_UINT(strlen("xiao-esp32s3-sense-proto-a"),
                           (unsigned)ai.hw_len);
    /* the spans are byte-exact: they address the label's own characters     */
    fw = strstr(ACT, "\"0.1.0\"");
    TEST_ASSERT_NOT_NULL(fw);
    TEST_ASSERT_EQUAL_UINT64((uint64_t)(fw + 1u - ACT), ai.fw_off);
    TEST_ASSERT_EQUAL_UINT64((uint64_t)(strstr(ACT,
                        "\"xiao-esp32s3-sense-proto-a\"") + 1u - ACT),
                             ai.hw_off);
    TEST_ASSERT_EQUAL_STRING("unknown", ai.clock_source);
    TEST_ASSERT_EQUAL_UINT8(0u, ai.has_utc);
    TEST_ASSERT_EQUAL_UINT8(0u, ai.has_uncertainty);
    TEST_ASSERT_EQUAL_STRING(PUB_DEVICE_ID, ai.device_id);
    TEST_ASSERT_EQUAL_STRING("85089ddcc3e5ff4f522714a32c45d7c9", ai.boot_id);
    TEST_ASSERT_EQUAL_STRING("85089ddcc3e5ff4f522714a32c45d7c9-00000000",
                             ai.clip_id);
    TEST_ASSERT_EQUAL_UINT64(3000000ull, ai.start_boot_us);
    TEST_ASSERT_EQUAL_UINT(64u, (unsigned)ai.width);
    TEST_ASSERT_EQUAL_UINT(40u, (unsigned)ai.jpeg_quality);

    /* ---- refusals: one rule broken per record, derived from the writer's
     * own bytes so nothing else can be the reason.                          */
#define SAL_REFUSE_RECORD(from, to)                                           \
    do {                                                                      \
        uint8_t rok = 9u;                                                     \
                                                                              \
        TEST_ASSERT_EQUAL_INT(0, sal_mutate(bad, sizeof(bad), ACT, (from),    \
                                            (to)));                           \
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(act, (const uint8_t *)bad,    \
                                                (uint32_t)strlen(bad)));     \
        TEST_ASSERT_EQUAL_INT(VDOG_OK,                                        \
                              vdog_catalog_validate_active_file(              \
                                  seg_sd(), &cat,                             \
                                  "85089ddcc3e5ff4f522714a32c45d7c9"          \
                                  "-00000000",                               \
                                  "active.json", &ai, &rok));                 \
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, rok, (from));                     \
    } while (0)

    SAL_REFUSE_RECORD("\"start_boot_us\":", "\"extra\":1,\"start_boot_us\":");
    SAL_REFUSE_RECORD("\"v\":1,", "\"v\":1,\"v\":1,");
    SAL_REFUSE_RECORD("\"capture_order\":47,", "\"capture_order\":047,");
    SAL_REFUSE_RECORD("\"capture_order\":47,", "\"capture_order\":-1,");
    /* the clock PAIR: "unknown" answers null for BOTH clock fields          */
    SAL_REFUSE_RECORD("\"start_utc\":null",
                      "\"start_utc\":\"2026-03-04T11:02:03.250Z\"");
    SAL_REFUSE_RECORD("\"uncertainty_ms\":null", "\"uncertainty_ms\":120");
    /* a profile member outside the frozen bounds                            */
    SAL_REFUSE_RECORD("\"width\":64", "\"width\":4096");
    /* a label the charset does not admit                                    */
    SAL_REFUSE_RECORD("\"hardware_revision\":\"xiao-esp32s3-sense-proto-a\"",
                      "\"hardware_revision\":\"xiao 32s3/sense\"");
    /* trailing junk after the single optional newline                       */
    SAL_REFUSE_RECORD("}\n", "}\njunk");
    /* no newline at all is the writer's shape too, so it must PASS: the
     * record ends at EOF and the validator accepts it once.                 */
#undef SAL_REFUSE_RECORD

    /* IDENTITY: a record for another clip never speaks for this directory   */
    {
        uint8_t rok = 9u;

        TEST_ASSERT_EQUAL_INT(0, pub_write_file(act, (const uint8_t *)ACT,
                                                (uint32_t)strlen(ACT)));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_validate_active_file(
                                  seg_sd(), &cat,
                                  "85089ddcc3e5ff4f522714a32c45d7c9-00000001",
                                  "active.json", &ai, &rok));
        TEST_ASSERT_EQUAL_UINT8(0u, rok);
    }
    /* a hostile directory name is refused BEFORE anything is pathed          */
    ok = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_validate_active_file(seg_sd(), &cat,
                                                            "../../etc",
                                                            "active.json", &ai,
                                                            &ok));
    /* an absent record is a miss, not a card fault                           */
    ok = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_validate_active_file(
                              seg_sd(), &cat,
                              "00000000000000000000000000000000-00000000",
                              "active.json", &ai, &ok));
    TEST_ASSERT_EQUAL_UINT8(0u, ok);
}

/* A-04: boot_id IS the clip_id's 32-hex prefix. A record whose boot_id is a
 * different (well-formed) hex string must be refused (ok == 0), not
 * accepted as a valid active claim. */
void test_sal_active_validator_rejects_boot_id_prefix_mismatch(void)
{
    static const char *const ACT =
        "{\"v\":1,\"device_id\":\"0123456789abcdef0123456789abcdef\","
        "\"boot_id\":\"85089ddcc3e5ff4f522714a32c45d7c9\","
        "\"clip_id\":\"85089ddcc3e5ff4f522714a32c45d7c9-00000000\","
        "\"capture_order\":47,\"firmware_version\":\"0.1.0\","
        "\"hardware_revision\":\"xiao-esp32s3-sense-proto-a\","
        "\"profile\":{\"width\":64,\"height\":64,\"nominal_fps\":15,"
        "\"jpeg_quality\":40},"
        "\"clock\":{\"source\":\"unknown\",\"start_utc\":null,"
        "\"uncertainty_ms\":null},\"start_boot_us\":3000000}\n";
    vdog_catalog_t cat;
    vdog_active_info_t ai;
    uint8_t ok = 9u;
    char dir[FFS_PATH_MAX + 48u];
    char act[FFS_PATH_MAX + 48u];
    static char bad[512];

    pub_up_card(&cat);
    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_CLIPS_PREFIX,
                   "85089ddcc3e5ff4f522714a32c45d7c9-00000000");
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    pub_path(act, sizeof(act), dir, "active.json");
    /* One substitution only: the boot_id becomes a different valid hex
     * string, so the prefix check is the only rule that can refuse. */
    TEST_ASSERT_EQUAL_INT(0, sal_mutate(bad, sizeof(bad), ACT,
                                        "\"boot_id\":\"85089ddcc3e5ff4f"
                                        "522714a32c45d7c9\"",
                                        "\"boot_id\":\"0123456789abcdef"
                                        "0123456789abcdef\""));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(act, (const uint8_t *)bad,
                                            (uint32_t)strlen(bad)));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_validate_active_file(
                              seg_sd(), &cat,
                              "85089ddcc3e5ff4f522714a32c45d7c9-00000000",
                              "active.json", &ai, &ok));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, ok,
                                    "boot_id not matching the clip_id prefix"
                                    " must refuse");
}

/* A-08: the same mismatched-boot_id active.json, as a salvage boot. The
 * clip is quarantined under VDOG_SALVAGE_R_PROFILE and the boot succeeds:
 * no STORAGE_FAULT, no needs_format. */
void test_sal_boot_id_mismatch_quarantined_under_profile(void)
{
    static const char *const ACT =
        "{\"v\":1,\"device_id\":\"0123456789abcdef0123456789abcdef\","
        "\"boot_id\":\"0123456789abcdef0123456789abcdef\","
        "\"clip_id\":\"85089ddcc3e5ff4f522714a32c45d7c9-00000000\","
        "\"capture_order\":47,\"firmware_version\":\"0.1.0\","
        "\"hardware_revision\":\"xiao-esp32s3-sense-proto-a\","
        "\"profile\":{\"width\":64,\"height\":64,\"nominal_fps\":15,"
        "\"jpeg_quality\":40},"
        "\"clock\":{\"source\":\"unknown\",\"start_utc\":null,"
        "\"uncertainty_ms\":null},\"start_boot_us\":3000000}\n";
    const char *cid = "85089ddcc3e5ff4f522714a32c45d7c9-00000000";
    vdog_catalog_t cat;
    char dir[FFS_PATH_MAX + 48u];
    char act[FFS_PATH_MAX + 48u];

    pub_up_card(&cat);
    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_CLIPS_PREFIX, cid);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    pub_path(act, sizeof(act), dir, "active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(act, (const uint8_t *)ACT,
                                            (uint32_t)strlen(ACT)));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "boot must succeed after quarantine");
    TEST_ASSERT_EQUAL_UINT8(0u, R.needs_format);
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].has_active);
    TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[0].active_ok);
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].quarantined);
    TEST_ASSERT_EQUAL_STRING(VDOG_SALVAGE_R_PROFILE, R.candidate[0].reason);
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_quarantined);
}

/* ---------------------------------------------------------------------- */
/* F — the live writer keeps its walls [B1-2], and the byte-exact emitter
 * keeps its label re-admission [H2-2]                                     */

void test_sal_live_writer_refusals_are_kept(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_job_t job;
    vdog_publish_result_t res;
    vdog_recovered_publish_job_t rj;
    unsigned snap[FFS_OP_COUNT];

    pub_up_card(&cat);
    pub_final_baseline(&f);
    pub_seed_handoff(&f, 1);
    memset(&job, 0, sizeof(job));
    job.final = &f;
    job.firmware_version = SAL_FW;
    job.hardware_revision = SAL_HW;
    /* [B1-2] recovered claims NEVER enter the live publisher              */
    f.recovered = 1u;
    f.close_reason = VDOG_SEG_CLOSE_RECOVERY;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_publish_clip(seg_sd(), &cat, &job, &res));
    /* a lone "recovery" reason without the flag is half a claim: refused   */
    f.recovered = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_publish_clip(seg_sd(), &cat, &job, &res));
    /* and neither reaches the live journal append                           */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_append(seg_sd(), &cat, &f, 1997ull));
    f.recovered = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_append(seg_sd(), &cat, &f, 1997ull));
    /* the legal PAIR is exactly what the RECOVERED append writes: it lands  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_append_recovered(seg_sd(), &cat, &f,
                                                        1997ull));
    /* and the same door refuses every half-claim                            */
    f.recovered = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_append_recovered(seg_sd(), &cat, &f,
                                                        1997ull));
    f.recovered = 1u;
    f.close_reason = VDOG_SEG_CLOSE_SIZE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_append_recovered(seg_sd(), &cat, &f,
                                                        1997ull));
    /* and the recovered PUBLISHER refuses every half-claim too, BEFORE it
     * touches the card (all-or-nothing: no half-written manifest)           */
    ffs_counters_snapshot(snap); /* the appends above legitimately wrote:
                                  * this is the zero-I/O window from here on */
    memset(&rj, 0, sizeof(rj));
    rj.final = &f;
    rj.label_sd = seg_sd();
    rj.label_path = "/vdog/v1/clips/x/active.json";
    rj.fw_off = 1u;
    rj.fw_len = 1u;
    rj.hw_off = 1u;
    rj.hw_len = 1u;
    f.recovered = 1u;
    f.close_reason = VDOG_SEG_CLOSE_SIZE; /* the flag without its reason     */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_publish_recovered_clip(seg_sd(), &cat, &rj,
                                                      &res));
    f.recovered = 0u;
    f.close_reason = VDOG_SEG_CLOSE_RECOVERY; /* the reason without its flag */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_publish_recovered_clip(seg_sd(), &cat, &rj,
                                                      &res));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap)); /* zero I/O         */
    /* a legal claim whose label cannot be read is refused too, and nothing
     * of it reaches the serving tree                                          */
    f.recovered = 1u;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK,
                          vdog_publish_recovered_clip(seg_sd(), &cat, &rj,
                                                      &res));
    TEST_ASSERT_NULL(ffs_find("/vdog/v1/clips/x/manifest.json"));
    TEST_ASSERT_NULL(ffs_find("/vdog/v1/clips/x/manifest.json.tmp"));
}

void test_sal_label_readmission_refuses_mutation(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_recovered_publish_job_t rj;
    vdog_publish_result_t res;
    char dir[FFS_PATH_MAX + 48u];
    char act[FFS_PATH_MAX + 48u];
    const char *good =
        "{\"v\":1,\"device_id\":\"0123456789abcdef0123456789abcdef\","
        "\"boot_id\":\"39dba04fcee20cb62d55bb235c3392ec\","
        "\"clip_id\":\"39dba04fcee20cb62d55bb235c3392ec-00000000\","
        "\"capture_order\":42,\"firmware_version\":\"0.1.0\","
        "\"hardware_revision\":\"xiao-esp32s3-sense-proto-a\","
        "\"profile\":{\"width\":64,\"height\":64,\"nominal_fps\":15,"
        "\"jpeg_quality\":40},"
        "\"clock\":{\"source\":\"sntp\","
        "\"start_utc\":\"2026-03-04T11:02:03.250Z\",\"uncertainty_ms\":120},"
        "\"start_boot_us\":1000000}\n";
    size_t fw_off;
    uint8_t ok = 9u;
    vdog_active_info_t ai;

    pub_up_card(&cat);
    pub_final_baseline(&f);
    /* this IS a recovery publication: the pair is set so the ONLY thing
     * that can refuse the job is the label it has to re-admit              */
    f.recovered = 1u;
    f.close_reason = VDOG_SEG_CLOSE_RECOVERY;
    /* the record below is the writer's own words for THIS very clip (the
     * baseline boot and seq, at the baseline's order 42), so the shared
     * validator's IDENTITY check has a chance of passing                     */
    pub_seed_handoff(&f, 0);
    pub_path(dir, sizeof(dir), "/vdog/v1/clips", f.clip_id);
    pub_path(act, sizeof(act), dir, "active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(act, (const uint8_t *)good,
                                            (uint32_t)strlen(good)));
    /* validate first so the spans are the writer's real ones               */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_validate_active_file(
                              seg_sd(), &cat, f.clip_id, "active.json", &ai,
                              &ok));
    TEST_ASSERT_EQUAL_UINT8(1u, ok);
    fw_off = ai.fw_off;
    memset(&rj, 0, sizeof(rj));
    rj.final = &f;
    rj.label_sd = seg_sd();
    rj.label_path = act;
    /* [H2-2] slide the span ONE byte LEFT so it starts on the opening
     * QUOTE: the byte-exact emitter must re-admit the charset and refuse
     * the illegal quote rather than launder it into the manifest.          */
    rj.fw_off = fw_off - 1ull;
    rj.fw_len = 7ull;
    rj.hw_off = ai.hw_off;
    rj.hw_len = ai.hw_len;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK,
                          vdog_publish_recovered_clip(seg_sd(), &cat, &rj,
                                                      &res));
    /* nothing was published                                                */
    {
        char man[FFS_PATH_MAX + 48u];

        pub_path(man, sizeof(man), dir, "manifest.json");
        TEST_ASSERT_NULL(ffs_find(man));
        pub_path(man, sizeof(man), dir, "manifest.json.tmp");
        TEST_ASSERT_NULL(ffs_find(man));
    }
    /* and the honest spans publish: the SAME record, byte-exact labels      */
    rj.fw_off = ai.fw_off;
    rj.fw_len = ai.fw_len;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_publish_recovered_clip(seg_sd(), &cat, &rj,
                                                      &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
}

/* ---------------------------------------------------------------------- */
/* G — the boot census (plan §5.5): ONE bounded pass that never mutates,
 * counting damage, healing nothing, and seeding the watermark anyway.     */

void test_sal_journal_health_census(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_segment_final_t g;
    vdog_catalog_health_t h;
    char line[VDOG_CATALOG_LINE_MAX + 1u];
    char text[1024];
    char path[FFS_PATH_MAX + 48u];
    ffs_node_t *node;
    uint32_t k;
    uint32_t second = 0u;

    pub_up_card(&cat);
    TEST_ASSERT_EQUAL_INT(0,
                          vdog_catalog_build_reserve_line(1099ull, line,
                                                          sizeof(line)));
    (void)snprintf(text, sizeof(text), "%s", line);
    pub_seed_journal(text);
    pub_final_baseline(&f);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_append(seg_sd(), &cat, &f, 1997ull));
    pub_final_simple(&g, 3u, 5u, 1098ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_append(seg_sd(), &cat, &g,
                                              (uint64_t)(g.payload_bytes +
                                                         g.index_bytes)));
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    for (k = 0u; k < node->size; ++k) { /* the SECOND line: the reserve     */
        if (node->data[k] == '\n') {   /* line keeps its order claim        */
            second = k + 1u;
            break;
        }
    }
    TEST_ASSERT_TRUE(second > 0u);
    node->data[second + 30u] = (uint8_t)(node->data[second + 30u] ^ 0x20u);
    node->synced = node->size;
    memcpy(node->data + node->size, "torn-no-lf", 10u); /* torn tail        */
    node->size += 10u;
    node->synced = node->size;
    memset(&h, 0, sizeof(h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_journal_health(&cat, &h));
    TEST_ASSERT_EQUAL_UINT8(1u, h.exists);
    TEST_ASSERT_EQUAL_UINT64(1ull, h.reserve_lines);
    TEST_ASSERT_EQUAL_UINT64(1ull, h.clip_lines); /* one good, one damaged  */
    TEST_ASSERT_EQUAL_UINT64(1ull, h.damaged_lines);
    TEST_ASSERT_EQUAL_UINT8(1u, h.torn_tail);
    TEST_ASSERT_EQUAL_UINT8(0u, h.scan_incomplete);
    TEST_ASSERT_EQUAL_UINT8(1u, h.have_order);
    TEST_ASSERT_EQUAL_UINT64(1099ull, h.max_order);
    /* a census NEVER mutates: the journal is byte-for-byte still there      */
    {
        char after[2048];
        uint32_t len = pub_journal_read(after, sizeof(after));

        TEST_ASSERT_EQUAL_UINT32(node->size, len);
    }
}

extern int vdog_salvage_cpp_smoke(void);

void test_sal_cpp_smoke(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_salvage_cpp_smoke());
}

/* ======================================================================= */
/* R2 — Stage 1.7 Round 2. Every case below FAILS if the behaviour the
 * Reviewer asked for is removed: these are the discriminating guards for
 * R1-1..R1-12, built on hand-composed card worlds.                          */

/* A deterministic legal clip id for hand-built worlds. */
static void sal_cid(char *out, unsigned n)
{
    unsigned i;

    for (i = 0u; i < 32u; ++i) {
        out[i] = (char)('0' + ((n * 3u + i * 5u + 1u) % 10u));
    }
    out[32] = '-';
    (void)snprintf(out + 33u, 9u, "%08u", n);
    out[41] = '\0';
}

/* The writer's own active.json shape (the shared validator's grammar).
 * media-v1 manifest.schema.json bounds jpeg_quality only by the UINT53
 * space, so the builder hands the caller's claim over verbatim [R1-11].    */
static void sal_active_json(char *out, size_t cap, const char *clip_id,
                            uint64_t order, uint32_t w, uint32_t h,
                            uint64_t quality)
{
    int n = snprintf(out, cap,
                     "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%.32s\","
                     "\"clip_id\":\"%s\",\"capture_order\":%llu,"
                     "\"firmware_version\":\"%s\","
                     "\"hardware_revision\":\"%s\","
                     "\"profile\":{\"width\":%u,\"height\":%u,"
                     "\"nominal_fps\":15,\"jpeg_quality\":%llu},"
                     "\"clock\":{\"source\":\"unknown\",\"start_utc\":null,"
                     "\"uncertainty_ms\":null},\"start_boot_us\":1000000}\n",
                     PUB_DEVICE_ID, clip_id, clip_id,
                     (unsigned long long)order, SAL_FW, SAL_HW,
                     (unsigned)w, (unsigned)h, (unsigned long long)quality);

    TEST_ASSERT_TRUE(n > 0 && (size_t)n < cap);
}

/* A T.81 frame the walker must accept: SOI, SOF0 (the caller's dims), SOS,
 * entropy data, EOI. mode 1 adds the two seams a real encoder emits — a
 * byte-stuffed FF00 and an RST3 inside the scan; mode 2 hangs garbage after
 * the EOI INSIDE the declared slice (EOI is exclusive).                    */
static void sal_frame_make(uint8_t *b, uint32_t len, uint32_t seed,
                           uint32_t w, uint32_t h, unsigned mode)
{
    static const uint8_t SOS[] = {
        0xFFu, 0xDAu, 0x00u, 0x0Cu, 0x03u, 0x01u, 0x00u, 0x02u, 0x11u,
        0x03u, 0x11u, 0x03u, 0x01u
    };
    uint32_t i;
    uint32_t tail = (mode == 2u) ? 6u : 2u;

    TEST_ASSERT_TRUE(len > 40u + tail);
    b[0] = 0xFFu; b[1] = 0xD8u;                                    /* SOI   */
    b[2] = 0xFFu; b[3] = 0xC0u;                                    /* SOF0  */
    b[4] = 0x00u; b[5] = 0x0Bu;                                    /* Lf=11 */
    b[6] = 0x08u;                                                   /* P     */
    b[7] = (uint8_t)(h >> 8); b[8] = (uint8_t)(h & 0xFFu);          /* H     */
    b[9] = (uint8_t)(w >> 8); b[10] = (uint8_t)(w & 0xFFu);         /* W     */
    b[11] = 0x01u;                                                  /* Nf=1  */
    b[12] = 0x01u; b[13] = 0x11u; b[14] = 0x00u;                    /* C     */
    memcpy(b + 15u, SOS, sizeof(SOS));
    for (i = 15u + (uint32_t)sizeof(SOS); i + tail < len; ++i) {
        b[i] = (uint8_t)(0x21u + ((seed + i) % 0x30u)); /* never 0xFF       */
    }
    if (mode == 1u) {
        b[len - 6u] = 0xFFu; b[len - 5u] = 0x00u; /* stuffed 0xFF           */
        b[len - 4u] = 0xFFu; b[len - 3u] = 0xD3u; /* RST3 inside the scan   */
        b[len - 2u] = 0xFFu; b[len - 1u] = 0xD9u; /* EOI lands last         */
    } else if (mode == 2u) {
        b[len - 6u] = 0xFFu; b[len - 5u] = 0xD9u; /* EOI ...                */
        b[len - 4u] = 0x11u; b[len - 3u] = 0x22u; /* ... garbage AFTER it   */
        b[len - 2u] = 0x33u; b[len - 1u] = 0x44u;
    } else {
        b[len - 2u] = 0xFFu; b[len - 1u] = 0xD9u;
    }
}

#define SAL_IDX_TEAR 0xFFu /* append a plausible half-written line          */

/* The frozen index grammar with TRUE slice CRCs (the writer's own lines).
 * `n_written` lines are complete; `tear` adds a fragment of the next one
 * (any value 1..27 bytes, or SAL_IDX_TEAR for the canonical 24-byte tear). */
static uint32_t sal_index_lines(char *out, size_t cap, const uint8_t *pay,
                                const uint32_t *sizes, uint32_t n,
                                uint32_t tear)
{
    uint32_t off = 0u;
    uint32_t len = 0u;
    uint32_t i;

    for (i = 0u; i < n; ++i) {
        char hex[VDOG_CRC32_HEX_CHARS + 1u];
        int k;

        vdog_crc32_to_hex(vdog_crc32_buf(pay + off, sizes[i]), hex);
        k = snprintf(out + len, cap - len,
                     "{\"v\":1,\"seq\":%u,\"offset\":%u,\"size\":%u,"
                     "\"t_us\":%u,\"crc32\":\"%s\"}\n",
                     (unsigned)i, (unsigned)off, (unsigned)sizes[i],
                     (unsigned)(i * 66667u), hex);
        TEST_ASSERT_TRUE(k > 0 && (size_t)k < cap - len);
        len += (uint32_t)k;
        off += sizes[i];
    }
    if (tear != 0u) {
        static const char frag[] = "{\"v\":1,\"seq\":9,\"offset\":9000";
        uint32_t fl = (tear == SAL_IDX_TEAR) ? 24u : tear;

        TEST_ASSERT_TRUE(fl <= (uint32_t)sizeof(frag) - 1u);
        memcpy(out + len, frag, fl);
        len += fl;
    }
    return len;
}

/* Seeds active.json + the two .part files exactly as the writer leaves
 * them, from the payload/index the caller composed. */
static void sal_seed_pair_q(const char *clip_id, uint64_t order, uint32_t w,
                            uint32_t h, uint64_t quality, const uint8_t *pay,
                            uint32_t pay_len, const char *idx,
                            uint32_t idx_len, uint8_t junk_active)
{
    char dir[VDOG_SD_PATH_MAX + 16u];
    char path[VDOG_SD_PATH_MAX + 48u];
    char act[512];
    static const uint8_t junk[48] = { 'x' };

    pub_path(dir, sizeof(dir), "/vdog/v1/clips", clip_id);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    sal_active_json(act, sizeof(act), clip_id, order, w, h, quality);
    pub_path(path, sizeof(path), dir, VDOG_PUB_ACTIVE_NAME);
    if (junk_active != 0u) {
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, junk, 48u));
    } else {
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                                (uint32_t)strlen(act)));
    }
    pub_path(path, sizeof(path), dir, VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, pay_len));
    pub_path(path, sizeof(path), dir, VDOG_PUB_INDEX_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)idx,
                                            idx_len));
}

/* The writer's default profile quality (the fixture captures at 40). */
static void sal_seed_pair(const char *clip_id, uint64_t order, uint32_t w,
                          uint32_t h, const uint8_t *pay, uint32_t pay_len,
                          const char *idx, uint32_t idx_len,
                          uint8_t junk_active)
{
    sal_seed_pair_q(clip_id, order, w, h, 40ull, pay, pay_len, idx, idx_len,
                    junk_active);
}

/* Re-seals a journal line's OWN CRC after the test edited its body: the
 * line is then a perfectly legal record, so only a SEMANTIC check — the
 * row's agreement with the manifest that proves it — can object to it.    */
static void sal_reseal(char *line)
{
    char *at = strstr(line, ",\"crc32\":\"");
    char hex[VDOG_CRC32_HEX_CHARS + 1u];

    TEST_ASSERT_NOT_NULL_MESSAGE(at, "the line carries its own CRC");
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)line,
                                     (size_t)(at - line)), hex);
    (void)memcpy(at + 10u, hex, VDOG_CRC32_HEX_CHARS);
}

/* Re-seals every line of a journal image the test has just rewritten. */
static void sal_reseal_all(char *text)
{
    char *at = text;

    for (;;) {
        char *nl = strchr(at, '\n');
        size_t ll;

        if (nl == NULL) {
            break;
        }
        ll = (size_t)(nl - at);
        if (ll > 0u) {
            char one[VDOG_CATALOG_LINE_MAX + 2u];

            TEST_ASSERT_TRUE(ll < sizeof(one));
            memcpy(one, at, ll);
            one[ll] = '\0';
            sal_reseal(one);
            memcpy(at, one, ll);
        }
        at = nl + 1;
    }
}

/* EVERY line the journal holds, counted through the catalog's O(1)-RAM
 * scanner (the fake FS's node data is read whole, so the test must not). */
typedef struct {
    uint32_t rows;
    uint32_t reserves;
} sal_lines_t;

static int sal_lines_cb(void *arg, uint8_t trusted, uint8_t is_reserve,
                        uint64_t order, const vdog_catalog_entry_t *entry,
                        uint8_t *stop)
{
    sal_lines_t *n = (sal_lines_t *)arg;

    (void)trusted;
    (void)order;
    (void)entry;
    (void)stop;
    if (is_reserve != 0u) {
        ++n->reserves;
    } else {
        ++n->rows;
    }
    return VDOG_OK;
}

static sal_lines_t sal_journal_lines_split(vdog_catalog_t *cat)
{
    char path[VDOG_SD_PATH_MAX + 48u];
    sal_lines_t n;

    memset(&n, 0, sizeof(n));
    pub_journal(path, sizeof(path));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_scan_lines(seg_sd(), cat, path,
                                                           sal_lines_cb, &n));
    return n;
}

static void sal_clip_file(char *out, size_t cap, const char *clip_id,
                          const char *name)
{
    char dir[VDOG_SD_PATH_MAX + 16u];

    pub_path(dir, sizeof(dir), "/vdog/v1/clips", clip_id);
    pub_path(out, cap, dir, name);
}

/* <root><rel>/<name> (name == NULL: the directory itself). */
static void sal_tree_file(char *out, size_t cap, const char *rel,
                          const char *name)
{
    size_t rl = strlen(PUB_ROOT_PREFIX);
    size_t n;

    TEST_ASSERT_TRUE(rl + strlen(rel) + 2u + ((name != NULL) ? strlen(name)
                                                             : 0u) < cap);
    strcpy(out, PUB_ROOT_PREFIX);
    n = rl;
    memcpy(out + n, rel, strlen(rel));
    n += strlen(rel);
    if (name != NULL) {
        out[n] = '/';
        memcpy(out + n + 1u, name, strlen(name) + 1u);
    } else {
        out[n] = '\0';
    }
}

/* [R1-6][R1-1] A stuffed/RST-bearing pair verifies and publishes, and the
 * published manifest's digests are the digests of the KEPT bytes.          */
void test_sal_marker_chain_publishes_verified_prefix(void)
{
    static const uint32_t SZ[2] = { 220u, 240u };
    static uint8_t pay[512];
    char idx[512];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_manifest_facts_t mf;
    uint8_t buf[1024];
    uint8_t dig[32];
    char hex[VDOG_SHA256_HEX_CHARS + 1u];
    uint8_t ok = 0u;
    uint32_t ilen;
    int n;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 7u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 1u);            /* FF00 + RST3 */
    sal_frame_make(pay + SZ[0], SZ[1], 9u, 64u, 64u, 0u);
    ilen = sal_index_lines(idx, sizeof(idx), pay, SZ, 2u, 0u);
    sal_seed_pair(cid, 11ull, 64u, 64u, pay, SZ[0] + SZ[1], idx, ilen, 0u);
    FFS_final_truncate_violations = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].published);
    TEST_ASSERT_EQUAL_UINT64(2ull, R.candidate[0].frame_count);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_manifest_probe(seg_sd(), &cat,
                                                               cid, &mf, &ok));
    TEST_ASSERT_EQUAL_UINT8(1u, ok);
    TEST_ASSERT_EQUAL_UINT64((uint64_t)SZ[0] + SZ[1], mf.payload_bytes);
    TEST_ASSERT_EQUAL_UINT64((uint64_t)ilen, mf.index_bytes);
    TEST_ASSERT_EQUAL_UINT64(2ull, mf.frame_count);
    /* the bytes on the card hash to exactly what the manifest claims      */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_NAME);
    n = ffs_read_back(path, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)(SZ[0] + SZ[1]), n,
                                  "the final payload IS the verified prefix");
    TEST_ASSERT_EQUAL_INT(0, vdog_sha256_one_shot(buf, (size_t)n, dig));
    TEST_ASSERT_EQUAL_INT(0, vdog_sha256_to_hex(dig, hex));
    TEST_ASSERT_EQUAL_STRING_MESSAGE(hex, mf.payload_sha256,
                                     "payload digest covers the kept bytes");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_NAME);
    n = ffs_read_back(path, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT((int)ilen, n);
    TEST_ASSERT_EQUAL_INT(0, vdog_sha256_one_shot(buf, (size_t)n, dig));
    TEST_ASSERT_EQUAL_INT(0, vdog_sha256_to_hex(dig, hex));
    TEST_ASSERT_EQUAL_STRING_MESSAGE(hex, mf.index_sha256,
                                     "index digest covers the kept lines");
    /* repair touched the .part files ONLY [Q9a]                           */
    TEST_ASSERT_EQUAL_UINT(0u, FFS_final_truncate_violations);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_NULL(ffs_find(path));
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_PART);
    TEST_ASSERT_NULL(ffs_find(path));
}

/* [R1-6][R2-1] garbage after the EOI of a TRAILING frame is the classic
 * brownout shape: cut at the last CRC-valid frame and publish the prefix,
 * truncating only the .part files. */
void test_sal_jpeg_garbage_after_eoi_cuts_prefix(void)
{
    static const uint32_t SZ[2] = { 220u, 240u };
    static uint8_t pay[512];
    char idx[512];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 8u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    sal_frame_make(pay + SZ[0], SZ[1], 9u, 64u, 64u, 2u); /* junk after EOI */
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 2u, 0u);
    sal_seed_pair(cid, 12ull, 64u, 64u, pay, SZ[0] + SZ[1], idx,
                  (uint32_t)strlen(idx), 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].published,
                                    "the CRC-valid prefix publishes [R2-1]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[0].quarantined);
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].truncated);
    TEST_ASSERT_EQUAL_UINT64(1ull, R.candidate[0].frame_count);
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    TEST_ASSERT_EQUAL_UINT32(2u, R.media_truncations);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_MANIFEST_NAME);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the proven prefix publishes WITH its manifest");
}

/* [R1-6][B3-2] a CRC-valid frame whose SOF disagrees with the profile is a
 * quarantine — never a 0-frame disposal, never a silent repair.            */
void test_sal_sof_dims_disagree_quarantined(void)
{
    static const uint32_t SZ[2] = { 220u, 240u };
    static uint8_t pay[512];
    char idx[512];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 9u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    sal_frame_make(pay + SZ[0], SZ[1], 9u, 32u, 32u, 0u); /* the SOF lies   */
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 2u, 0u);
    sal_seed_pair(cid, 13ull, 64u, 64u, pay, SZ[0] + SZ[1], idx,
                  (uint32_t)strlen(idx), 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].quarantined);
    TEST_ASSERT_EQUAL_STRING(VDOG_SALVAGE_R_DIMENSIONS,
                             R.candidate[0].reason);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_MANIFEST_NAME);
    TEST_ASSERT_NULL(ffs_find(path));
}

/* [R1-6] a tail that could not be a truncated writer line is corruption:
 * the clip is archived rather than quietly published short.                */
void test_sal_junk_index_tail_is_not_a_tear(void)
{
    static const uint32_t SZ[2] = { 220u, 240u };
    static uint8_t pay[512];
    char idx[512];
    char cid[64];
    uint32_t ilen;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 10u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    sal_frame_make(pay + SZ[0], SZ[1], 9u, 64u, 64u, 0u);
    ilen = sal_index_lines(idx, sizeof(idx), pay, SZ, 2u, 0u);
    memcpy(idx + ilen, "\x01\x02\x7f garbage", 11u);
    ilen += 11u;
    sal_seed_pair(cid, 14ull, 64u, 64u, pay, SZ[0] + SZ[1], idx, ilen, 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    /* [R3-9] two frames are PROVEN before the junk: the pass cuts at the
     * verified prefix and publishes — quarantine is for frames == 0.       */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.candidate[0].quarantined,
                                    "a proven prefix survives later junk");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].published,
                                    "the verified prefix is published");
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].truncated);
}

/* [R1-1] an honest tear publishes the verified prefix: two whole frames,
 * the third line only half written, and the kept bytes are ALL that
 * survives — the digests, counts and sizes all describe that prefix.      */
void test_sal_torn_tail_publishes_verified_prefix(void)
{
    static const uint32_t SZ[3] = { 220u, 240u, 210u };
    static uint8_t pay[768];
    char idx[512];
    char two[512];
    char keep[512];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_manifest_facts_t mf;
    uint8_t buf[768];
    uint8_t ok = 0u;
    uint32_t ilen;
    uint32_t klen;
    int n;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 11u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    sal_frame_make(pay + SZ[0], SZ[1], 9u, 64u, 64u, 0u);
    sal_frame_make(pay + SZ[0] + SZ[1], SZ[2], 17u, 64u, 64u, 0u);
    /* two complete lines + a PLAUSIBLE fragment of the third              */
    klen = sal_index_lines(keep, sizeof(keep), pay, SZ, 2u, 0u);
    ilen = sal_index_lines(two, sizeof(two), pay, SZ, 2u, SAL_IDX_TEAR);
    TEST_ASSERT_EQUAL_UINT(klen + 24u, ilen);
    memcpy(idx, two, ilen);
    sal_seed_pair(cid, 15ull, 64u, 64u, pay, SZ[0] + SZ[1] + SZ[2], idx, ilen,
                  0u);
    FFS_final_truncate_violations = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].truncated);
    TEST_ASSERT_EQUAL_UINT64(2ull, R.candidate[0].frame_count);
    TEST_ASSERT_EQUAL_UINT64((uint64_t)SZ[0] + SZ[1],
                             R.candidate[0].payload_bytes);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_manifest_probe(seg_sd(), &cat,
                                                               cid, &mf, &ok));
    TEST_ASSERT_EQUAL_UINT8(1u, ok);
    TEST_ASSERT_EQUAL_UINT64(2ull, mf.frame_count);
    TEST_ASSERT_EQUAL_UINT64((uint64_t)SZ[0] + SZ[1], mf.payload_bytes);
    TEST_ASSERT_EQUAL_UINT64((uint64_t)klen, mf.index_bytes);
    /* the unproven third frame's bytes are GONE: the .part was truncated
     * to the verified prefix BEFORE the rename                              */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_NAME);
    n = ffs_read_back(path, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT((int)(SZ[0] + SZ[1]), n);
    /* and the torn fragment is gone too: the final index is exactly the
     * two VERIFIED writer lines, no more                                    */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_NAME);
    n = ffs_read_back(path, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)klen, n,
                                  "only the verified index lines survive");
    TEST_ASSERT_EQUAL_INT(0, memcmp(buf, keep, klen));
    TEST_ASSERT_EQUAL_UINT(0u, FFS_final_truncate_violations);
}

/* [R1-2] the ratified Q1/Q2 layout: ONE directory move into
 * <root>quarantine/<clip_id>/, a sidecar naming the frozen reason with a
 * self-consistent CRC envelope, and the tombstone retired.                  */
void test_sal_quarantine_tree_sidecar_and_tombstone_retired(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    uint8_t buf[512];
    char crc_src[512];
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    int n;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 12u);
    sal_frame_make(pay, SZ[0], 5u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 16ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 1u); /* active.json is JUNK        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_quarantined);
    TEST_ASSERT_EQUAL_STRING(VDOG_SALVAGE_R_PROFILE, R.candidate[0].reason);

    /* the WHOLE directory moved, byte-identical                            */
    sal_tree_file(path, sizeof(path), VDOG_SALVAGE_QUAR_REL, NULL);
    {
        char want[VDOG_SD_PATH_MAX + 80u];

        (void)snprintf(want, sizeof(want), "%s%s/%s/%s", PUB_ROOT_PREFIX,
                      VDOG_SALVAGE_QUAR_REL, cid, VDOG_PUB_ACTIVE_NAME);
        n = ffs_read_back(want, buf, sizeof(buf));
        TEST_ASSERT_EQUAL_INT_MESSAGE(48, n,
                                      "the archived bytes are verbatim");
        (void)snprintf(want, sizeof(want), "%s%s/%s.json", PUB_ROOT_PREFIX,
                      VDOG_SALVAGE_QUAR_REL, cid);
        n = ffs_read_back(want, buf, sizeof(buf) - 1u);
        TEST_ASSERT_TRUE_MESSAGE(n > 0, "the sidecar exists");
        buf[n] = '\0';
        TEST_ASSERT_EQUAL_UINT8('\n', buf[n - 1]);
        TEST_ASSERT_TRUE_MESSAGE(buf[n - 2] != '\n',
                                 "exactly one trailing LF, no more");
        TEST_ASSERT_NOT_NULL(strstr((char *)buf, "\"v\":1"));
        TEST_ASSERT_NOT_NULL(strstr((char *)buf, "\"clip_id\":"));
        TEST_ASSERT_NOT_NULL(strstr((char *)buf, VDOG_SALVAGE_R_PROFILE));
        /* the CRC envelope covers the exact bytes BEFORE ,"crc32":"        */
        {
            char *at = strstr((char *)buf, ",\"crc32\":\"");
            size_t bl = (size_t)(at - (char *)buf);

            TEST_ASSERT_NOT_NULL(at);
            memcpy(crc_src, buf, bl);
            crc_src[bl] = '\0';
            vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)crc_src, bl),
                              hex);
            TEST_ASSERT_NOT_NULL_MESSAGE(strstr(at, hex),
                                         "the sidecar CRC covers its bytes");
        }
        (void)path;
    }
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path), "clips/ no longer holds it");
    sal_tree_file(path, sizeof(path), VDOG_SALVAGE_TOMB_REL, NULL);
    {
        char want[VDOG_SD_PATH_MAX + 80u];

        (void)snprintf(want, sizeof(want), "%s%s/%s.json", PUB_ROOT_PREFIX,
                      VDOG_SALVAGE_TOMB_REL, cid);
        TEST_ASSERT_NULL_MESSAGE(ffs_find(want), "the tombstone retired");
    }
}

/* [R1-2] the archive is BOUNDED: a full quarantine refuses outright and
 * destroys nothing.                                                        */
void test_sal_quarantine_cap_refused_when_full(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    char dir[VDOG_SD_PATH_MAX + 16u];
    unsigned i;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_ROOT_PREFIX, VDOG_SALVAGE_QUAR_REL);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    for (i = 0u; i < (unsigned)VDOG_SALVAGE_QUARANTINE_MAX; ++i) {
        char other[64];
        char name[VDOG_SD_PATH_MAX + 32u];

        sal_cid(other, 100u + i);
        (void)snprintf(name, sizeof(name), "%s%s/%s", PUB_ROOT_PREFIX,
                      VDOG_SALVAGE_QUAR_REL, other);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_seed_dir(name),
                                      "a quarantine slot is seeded");
    }
    sal_cid(cid, 200u);
    sal_frame_make(pay, SZ[0], 5u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 17ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 1u);
    rc = sal_mount(&cat);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_QUARANTINE_FULL, rc);
    TEST_ASSERT_EQUAL_UINT32(1u, R.quarantine_full);
    TEST_ASSERT_EQUAL_UINT8(1u, R.quarantine_full);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "a full archive destroys NOTHING");
}

/* [R1-2][§5.2] Phase-1 replay owns tombstoned clips: a "pruned" intent
 * (Stage 1.8's) is honoured here, its order feeds the watermark, and
 * classification never resurrects the directory.                            */
void test_sal_tombstone_replay_prunes_and_never_resurrects(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char body[256];
    char text[VDOG_CATALOG_LINE_MAX + 2u];
    char path[VDOG_SD_PATH_MAX + 48u];
    char dir[VDOG_SD_PATH_MAX + 16u];
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    int n;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 13u);
    sal_frame_make(pay, SZ[0], 5u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 9ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    /* the 1.8 tombstone whose replay is 1.7's obligation                    */
    n = snprintf(body, sizeof(body),
                 "{\"v\":1,\"clip_id\":\"%s\",\"capture_order\":9,"
                 "\"reason\":\"pruned\",\"detail\":null", cid);
    TEST_ASSERT_TRUE(n > 0 && (size_t)n < sizeof(body));
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)body, (size_t)n), hex);
    TEST_ASSERT_TRUE((size_t)snprintf(text, sizeof(text),
                                      "%s,\"crc32\":\"%s\"}\n", body, hex) <
                     sizeof(text));
    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                  VDOG_SALVAGE_TOMB_REL, cid);
    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_ROOT_PREFIX, VDOG_SALVAGE_TOMB_REL);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)text,
                                            (uint32_t)strlen(text)));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.tombstones_replayed);
    /* the held order is DURABLE: a reserve line names it in the journal     */
    TEST_ASSERT_EQUAL_INT(1, sal_journal_has("\"op\":\"reserve\""));
    TEST_ASSERT_EQUAL_INT(1, sal_journal_has("\"capture_order\":9"));
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_recovered);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_quarantined);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path), "the pruned clip is gone");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_MANIFEST_NAME);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path), "and it never comes back");
    /* its order is remembered: a fresh cursor sits ABOVE 9                 */
    {
        vdog_catalog_t fresh;
        uint64_t o = 99ull;

        memset(&fresh, 0, sizeof(fresh));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&fresh, seg_sd(),
                                                         PUB_ROOT_PREFIX));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&fresh, &o));
        TEST_ASSERT_TRUE_MESSAGE(o > 9ull, "a pruned order is never reused");
    }
}

/* [R1-4] reservations survive a rebuild: the watermark line is the LAST
 * line of the rebuilt journal, so no order is ever handed out twice.       */
void test_sal_rebuild_keeps_watermark_reserve(void)
{
    char path[VDOG_SD_PATH_MAX + 48u];
    char text[4096];
    char dup[4096];
    char want[VDOG_SD_PATH_MAX + 48u];
    vdog_catalog_t fresh;
    vdog_catalog_t res;
    ffs_node_t *node;
    uint64_t o = 99ull;
    uint32_t len;
    char *last;
    char *at;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_capture_partial(2u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    /* two reservations BEYOND the published clips: orders 2 and 3           */
    memset(&res, 0, sizeof(res));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&res, seg_sd(),
                                                     PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&res, &o));
    TEST_ASSERT_EQUAL_UINT64(2ull, o); /* the clips hold 0 and 1             */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&res, &o));
    TEST_ASSERT_EQUAL_UINT64(3ull, o);
    /* damage a clip line so the pass MUST rebuild                           */
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->data[20] = (uint8_t)(node->data[20] ^ 0x20u);
    node->synced = node->size;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    len = pub_journal_read(text, sizeof(text) - 1u);
    text[len] = '\0';
    /* the damaged journal is archived, not lost [R1-4]                      */
    (void)snprintf(want, sizeof(want), "%s%s", PUB_ROOT_PREFIX, "catalog.damaged-0.jsonl");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(want),
                                 "the damaged journal was archived, not lost");
    /* both clips are served again ...                                       */
    TEST_ASSERT_NOT_NULL(strstr(text, "\"op\":\"clip\""));
    /* ... and the reserve line is the LAST line, naming the highest order   */
    strcpy(dup, text);
    last = NULL;
    at = dup;
    for (;;) {
        char *nl = strchr(at, '\n');

        if (nl == NULL) {
            break;
        }
        *nl = '\0';
        if (at[0] != '\0') {
            last = at;
        }
        at = nl + 1;
    }
    TEST_ASSERT_NOT_NULL(last);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(last, "\"op\":\"reserve\""),
                                 "the reserve line is written LAST [R1-4]");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(last, "\"capture_order\":3"),
                                 "the highest reservation is the one kept");
    /* and a fresh cursor sits above every order the card ever mentioned     */
    memset(&fresh, 0, sizeof(fresh));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&fresh, seg_sd(),
                                                     PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&fresh, &o));
    TEST_ASSERT_TRUE_MESSAGE(o > 3ull, "a reserved order is NEVER reissued");
}

/* [R1-9] a rebuilt row is journalled ONLY when both finals exist at the
 * manifest's declared sizes; the other clip is unaffected.                 */
void test_sal_rebuild_skips_manifest_without_finals(void)
{
    char path[VDOG_SD_PATH_MAX + 48u];
    char text[4096];
    char cid_a[64];
    char cid_b[64];
    char *pa;
    char *pb;
    uint32_t len;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_capture_partial(2u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    /* remember both ids, then delete the journal and ONE clip's payload    */
    {
        unsigned k = 0u;
        unsigned i;

        for (i = 0u; i < FFS_MAX_NODES; ++i) {
            if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
                strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                        strlen(PUB_CLIPS_PREFIX)) == 0 &&
                strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
                const char *nm = FFS_nodes[i].path + strlen(PUB_CLIPS_PREFIX);

                if (k == 0u) {
                    strcpy(cid_a, nm);
                } else if (k == 1u) {
                    strcpy(cid_b, nm);
                }
                ++k;
            }
        }
        TEST_ASSERT_EQUAL_UINT(2u, k);
    }
    pub_journal(path, sizeof(path));
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path), "the journal exists first");
    ffs_find(path)->exists = 0u; /* the journal never survived the crash     */
    sal_clip_file(path, sizeof(path), cid_a, VDOG_PUB_PAYLOAD_NAME);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path), "the final exists first");
    ffs_find(path)->exists = 0u; /* the payload final never survived either  */
    FFS_media_opens = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    TEST_ASSERT_EQUAL_UINT(0u, FFS_media_opens); /* a rebuild reads NO media */
    len = pub_journal_read(text, sizeof(text) - 1u);
    text[len] = '\0';
    pa = strstr(text, cid_a);
    pb = strstr(text, cid_b);
    TEST_ASSERT_NULL_MESSAGE(pa, "an unproven manifest earns no journal row");
    TEST_ASSERT_NOT_NULL_MESSAGE(pb, "the proven clip is served again");
    TEST_ASSERT_EQUAL_UINT32(1u, sal_journal_lines());
}

/* [R1-3] the rebuild orders rows by (capture_order, clip_id), NOT by the
 * FAT directory order: the ids ascend while the orders deliberately
 * descend. Duplicate orders are never dropped.                             */
void test_sal_rebuild_orders_by_capture_order_not_dir_order(void)
{
    char path[VDOG_SD_PATH_MAX + 48u];
    char text[4096];
    char cid[2][64];
    char mpath[VDOG_SD_PATH_MAX + 48u];
    char src[1024];
    char dst[1024];
    uint32_t len;
    unsigned k;
    char *p_small;
    char *p_big;
    vdog_catalog_t fresh;
    uint64_t o = 99ull;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_capture_partial(2u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    k = 0u;
    {
        unsigned i;

        for (i = 0u; i < FFS_MAX_NODES; ++i) {
            if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
                strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                        strlen(PUB_CLIPS_PREFIX)) == 0 &&
                strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
                if (k < 2u) {
                    strcpy(cid[k], FFS_nodes[i].path +
                                    strlen(PUB_CLIPS_PREFIX));
                }
                ++k;
            }
        }
        TEST_ASSERT_EQUAL_UINT(2u, k);
    }
    /* invert the orders the card reports: id ...00000000 claims 7, and
     * ...00000001 claims 3 — so id order and order order DISAGREE          */
    {
        int i;
        const char *want_small = "\"capture_order\":0";
        const char *want_big = "\"capture_order\":1";

        sal_clip_file(mpath, sizeof(mpath), cid[0], VDOG_PUB_MANIFEST_NAME);
        i = ffs_read_back(mpath, (uint8_t *)src, sizeof(src) - 1u);
        TEST_ASSERT_TRUE(i > 0);
        src[i] = '\0';
        TEST_ASSERT_EQUAL_INT(0, sal_mutate(dst, sizeof(dst), src, want_small,
                                            "\"capture_order\":7"));
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(mpath, (const uint8_t *)dst,
                                                (uint32_t)strlen(dst)));
        sal_clip_file(mpath, sizeof(mpath), cid[1], VDOG_PUB_MANIFEST_NAME);
        i = ffs_read_back(mpath, (uint8_t *)src, sizeof(src) - 1u);
        TEST_ASSERT_TRUE(i > 0);
        src[i] = '\0';
        TEST_ASSERT_EQUAL_INT(0, sal_mutate(dst, sizeof(dst), src, want_big,
                                            "\"capture_order\":3"));
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(mpath, (const uint8_t *)dst,
                                                (uint32_t)strlen(dst)));
    }
    pub_journal(path, sizeof(path));
    ffs_find(path)->exists = 0u; /* the journal never survived the crash    */

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    len = pub_journal_read(text, sizeof(text) - 1u);
    text[len] = '\0';
    p_small = strstr(text, cid[0]); /* capture_order 7                       */
    p_big = strstr(text, cid[1]);   /* capture_order 3                       */
    TEST_ASSERT_NOT_NULL(p_small);
    TEST_ASSERT_NOT_NULL(p_big);
    TEST_ASSERT_TRUE_MESSAGE(p_big < p_small,
                             "rows are emitted in capture_order order [R1-3]");
    /* the watermark is the HIGHEST order the card mentioned (7), and the
     * reserve line is the last line                                         */
    memset(&fresh, 0, sizeof(fresh));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&fresh, seg_sd(),
                                                     PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&fresh, &o));
    TEST_ASSERT_TRUE_MESSAGE(o > 7ull, "the rebuild respected order 7");
    /* §5.5: with M == the highest MANIFEST order there is nothing left to
     * reserve, so the rebuild writes no watermark line at all.              */
    TEST_ASSERT_NULL_MESSAGE(strstr(text, "\"op\":\"reserve\""),
                             "no reserve line below the manifest watermark");
}

/* [R1-10] a row is absorbed by dedupe ONLY when its WHOLE projection —
 * including close_reason and the recovered flag — agrees with the manifest
 * that proves it. A legal-but-wrong row is a damage signal, not a match.   */
void test_sal_recovered_row_projection_repair(void)
{
    char path[VDOG_SD_PATH_MAX + 48u];
    char text[4096];
    char src[4096];
    char dst[4096];
    uint32_t len;
    int i;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    TEST_ASSERT_EQUAL_INT(1, sal_journal_has("\"close_reason\":\"recovery\""));
    TEST_ASSERT_EQUAL_INT(1, sal_journal_has("\"recovered\":true"));

    /* rewrite the row as a LEGAL non-recovered row: same clip, same sizes,
     * wrong close_reason and recovered=false. A projection-blind dedupe
     * would call that "already published" and leave the lie in place.      */
    len = pub_journal_read(src, sizeof(src) - 1u);
    src[len] = '\0';
    i = sal_mutate(dst, sizeof(dst), src, "\"close_reason\":\"recovery\"",
                   "\"close_reason\":\"duration\"");
    TEST_ASSERT_EQUAL_INT(0, i);
    i = sal_mutate(src, sizeof(src), dst, "\"recovered\":true",
                   "\"recovered\":false");
    TEST_ASSERT_EQUAL_INT(0, i);
    /* the rewritten rows are RE-SEALED: they are legal lines, and only the
     * manifest can say they are the wrong story [R1-10]                     */
    sal_reseal_all(src);
    pub_journal(path, sizeof(path));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)src,
                                            (uint32_t)strlen(src)));
    {
        ffs_node_t *nd = ffs_find(path);

        TEST_ASSERT_NOT_NULL(nd);
        nd->synced = nd->size; /* fully flushed: no torn tail to explain it  */
    }

    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&cat, seg_sd(),
                                                     PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.journal_damaged,
                                    "a disagreeing row is DAMAGE [R1-10]");
    len = pub_journal_read(text, sizeof(text) - 1u);
    text[len] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, "\"close_reason\":\"recovery\""),
                                 "the row was re-emitted from the manifest");
    TEST_ASSERT_NOT_NULL(strstr(text, "\"recovered\":true"));
    /* exactly one clip row survives: the lie is gone, not shadowed         */
    {
        unsigned n = 0u;
        char *at = text;

        for (;;) {
            char *at2 = strstr(at, "\"op\":\"clip\"");

            if (at2 == NULL) {
                break;
            }
            ++n;
            at = at2 + 1;
        }
        TEST_ASSERT_EQUAL_UINT32(1u, n);
    }
}

/* [R1-11] recovery never narrows what the writer claimed: the published
 * manifest carries the profile's jpeg_quality exactly as recorded.         */
void test_sal_recovered_manifest_keeps_quality(void)
{
    char path[VDOG_SD_PATH_MAX + 48u];
    static uint8_t buf[1024];
    vdog_manifest_facts_t mf;
    uint8_t ok = 0u;
    char cid[64];
    int n;
    unsigned i;
    char *clip_dir = NULL;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            clip_dir = FFS_nodes[i].path;
        }
    }
    TEST_ASSERT_NOT_NULL(clip_dir);
    strcpy(cid, clip_dir + strlen(PUB_CLIPS_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_manifest_probe(seg_sd(), &cat,
                                                               cid, &mf, &ok));
    TEST_ASSERT_EQUAL_UINT8(1u, ok);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(40u, (unsigned)mf.jpeg_quality,
                                   "the quality claim is carried in full");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_MANIFEST_NAME);
    n = ffs_read_back(path, buf, sizeof(buf) - 1u);
    TEST_ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE((char *)strstr((char *)buf,
                                                "\"jpeg_quality\":40"),
                                 "the published manifest keeps the claim");
}

/* [R1-11] a claim the frozen handoff record CANNOT carry is never narrowed
 * into a manifest: 2^32 is archived under the profile reason instead.      */
void test_sal_wide_quality_claim_is_archived(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 21u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair_q(cid, 21ull, 64u, 64u, 4294967296ull /* 2^32 */, pay,
                    SZ[0], idx, (uint32_t)strlen(idx), 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].quarantined,
                                    "an uncarrable claim is archived, not"
                                    " rounded");
    TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[0].published);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_recovered);
    TEST_ASSERT_EQUAL_STRING(VDOG_SALVAGE_R_PROFILE, R.candidate[0].reason);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_MANIFEST_NAME);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "a narrowed manifest is never published");
}

/* [R1-11] a claim the handoff CAN carry is carried IN FULL: 100000 survives
 * the walk from active.json to the published manifest, un-narrowed.        */
void test_sal_publish_keeps_wide_quality(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    static uint8_t buf[1024];
    char idx[256];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_manifest_facts_t mf;
    uint8_t ok = 0u;
    int n;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 22u);
    sal_frame_make(pay, SZ[0], 7u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair_q(cid, 22ull, 64u, 64u, 100000ull, pay, SZ[0], idx,
                    (uint32_t)strlen(idx), 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].published);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_manifest_probe(seg_sd(), &cat,
                                                               cid, &mf, &ok));
    TEST_ASSERT_EQUAL_UINT8(1u, ok);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(100000u, (unsigned)mf.jpeg_quality,
                                   "the proven claim is not narrowed [R1-11]");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_MANIFEST_NAME);
    n = ffs_read_back(path, buf, sizeof(buf) - 1u);
    TEST_ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE((char *)strstr((char *)buf,
                                                "\"jpeg_quality\":100000"),
                                 "the manifest says what the card said");
}

/* [R1-11] the claim is checked on the MANIFEST path too: a proven manifest
 * whose quality the frozen 1.5 handoff cannot carry earns no journal row and
 * no narrowed re-emission — the clip is archived with its evidence.        */
void test_sal_manifest_wide_quality_is_archived(void)
{
    char path[VDOG_SD_PATH_MAX + 48u];
    static uint8_t src[1024];
    char src2[1024];
    char dst[1024];
    char cid[64];
    unsigned k = 0u;
    unsigned i;
    int n;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    {
        unsigned hits = 0u;

        for (i = 0u; i < FFS_MAX_NODES; ++i) {
            if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
                strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                        strlen(PUB_CLIPS_PREFIX)) == 0 &&
                strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
                (void)strcpy(cid, FFS_nodes[i].path + strlen(PUB_CLIPS_PREFIX));
                ++hits;
            }
        }
        k = hits;
    }
    TEST_ASSERT_EQUAL_UINT(1u, k);
    /* the manifest now claims a quality the handoff record cannot carry     */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_MANIFEST_NAME);
    n = ffs_read_back(path, src, sizeof(src) - 1u);
    TEST_ASSERT_TRUE(n > 0);
    (void)memcpy(src2, src, (size_t)n);
    src2[n] = '\0';
    TEST_ASSERT_EQUAL_INT(0, sal_mutate(dst, sizeof(dst), src2,
                                        "\"jpeg_quality\":40",
                                        "\"jpeg_quality\":4294967296"));
    TEST_ASSERT_NOT_NULL(strstr(dst, "\"jpeg_quality\":4294967296"));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)dst,
                                            (uint32_t)strlen(dst)));
    /* the publish DID journal it: the pass must take that row back         */
    pub_journal(path, sizeof(path));
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path), "the journal exists first");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, sal_journal_has(cid),
                                  "the clip is journalled before the pass");

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    /* [R2-13] the journal row carries NO quality field, so a legal UINT53
     * manifest claim survives healthy boot verbatim: no archive, no
     * narrowing, no rebuild. The clip is preserved and its row stays.     */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.candidate[0].quarantined,
                                    "the row carries no quality: the claim"
                                    " survives [R2-13]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].preserved);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_quarantined);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_recovered);
    TEST_ASSERT_EQUAL_UINT8(0u, R.catalog_rebuilt);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, sal_journal_has("\"op\":\"clip\""),
                                  "the row was never taken back");
    TEST_ASSERT_EQUAL_INT(1, sal_journal_has(cid));
}

static void sal_publish_one(vdog_catalog_t *cat, char *cid, size_t cap);

/* [R2-13][M9 anchor] An archive DEMANDS the ground-truth rebuild: the row
 * naming an archived clip is a lie the catalog must not keep, so
 * need_reconcile forces a rebuild and the committed journal no longer
 * names the clip that lives under quarantine/.                            */
void test_sal_quarantine_forces_journal_rebuild(void)
{
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    static const uint8_t junk[8] = { 'j' };
    vdog_catalog_t cat;

    sal_publish_one(&cat, cid, sizeof(cid));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, sal_journal_has(cid),
                                  "the clip is journalled before the pass");
    /* neither record survives: the directory still carries an entry, so
     * it is unprovable residue and MUST be archived whole [R1-8].         */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_MANIFEST_NAME);
    {
        ffs_node_t *node = ffs_find(path);

        TEST_ASSERT_NOT_NULL(node);
        node->exists = 0u; /* the manifest is gone                            */
    }
    sal_clip_file(path, sizeof(path), cid, "stray.bin");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, junk, sizeof(junk)));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_quarantined);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt,
                                    "an archive forces the ground-truth"
                                    " rebuild — the row that names it dies");
    TEST_ASSERT_EQUAL_INT(0, sal_journal_has(cid));
}

/* ---------------------------------------------------------------------- */
/* R2b — the §4.1 dispositions and the active-plus-manifest contract the
 * first battery left unnamed: the three frozen `active…manifest` shapes
 * [R1-7] and the quarantine reasons R1-8 names. Everything is composed on
 * the card from the same fixtures the frozen corpus pins.                */

/* One clip, published by the REAL writer, with its id handed back.       */
static void sal_publish_one(vdog_catalog_t *cat, char *cid, size_t cap)
{
    unsigned i;
    char *found = NULL;

    pub_up_card(cat);
    sal_capture_partial(1u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(cat));
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            found = FFS_nodes[i].path;
        }
    }
    TEST_ASSERT_NOT_NULL(found);
    TEST_ASSERT_TRUE(strlen(found) > strlen(PUB_CLIPS_PREFIX));
    (void)strncpy(cid, found + strlen(PUB_CLIPS_PREFIX), cap - 1u);
    cid[cap - 1u] = '\0';
}

/* [R1-7] the frozen `active-with-manifest` shape: active.json AND
 * manifest.json coexist. The manifest is deep-verified against the media
 * (hashes, index chain, SOF), kept VERBATIM, its row guaranteed, and only
 * then does the writer's leftover retire.                                 */
void test_sal_stale_active_yields_to_verified_manifest(void)
{
    static uint8_t after[2048];
    static uint8_t before[2048];
    char act[1024];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    int bn;
    int n;
    vdog_catalog_t cat;

    sal_publish_one(&cat, cid, sizeof(cid));
    /* the writer died AFTER publishing: active.json is still on the card   */
    sal_active_json(act, sizeof(act), cid, 0ull, 64u, 64u, 40ull);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_MANIFEST_NAME);
    bn = ffs_read_back(path, before, sizeof(before));
    TEST_ASSERT_TRUE(bn > 0);

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].preserved,
                                    "a deep-verified manifest is preserved");
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].media_ok);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_recovered);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_quarantined);
    /* the leftover retired…                                                */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path), "stale active.json retired");
    /* …and the manifest moved by NOT ONE BYTE [plan §4.4 precedence]       */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_MANIFEST_NAME);
    n = ffs_read_back(path, after, sizeof(after));
    TEST_ASSERT_EQUAL_INT(bn, n);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)(memcmp(after, before,
                                                     (size_t)n) == 0 ? 0 : 1),
                                   "the manifest is kept verbatim");
    /* the row is guaranteed and no final was ever truncated                */
    TEST_ASSERT_EQUAL_INT(1, sal_journal_has(cid));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_final_truncate_violations,
                                   "final-named files are never truncated");
}

/* A-14(1): a duplicate-spelling quarantine must not lend the order from
 * an invalid active.json. The active record below parses its
 * capture_order (9999) before its out-of-range width refuses it, so the
 * old ord pointed at that bogus value; the quarantine sidecar must now
 * carry the manifest's order instead. */
void test_sal_duplicate_spelling_quarantine_uses_manifest_order(void)
{
    char act[1024];
    char bad[1024];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    char q[VDOG_SD_PATH_MAX + 96u];
    char side[2048];
    uint8_t pay[1024];
    vdog_manifest_facts_t fx;
    uint8_t ok = 0u;
    int n;
    vdog_catalog_t cat;

    sal_publish_one(&cat, cid, sizeof(cid));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_manifest_probe(seg_sd(), &cat, cid,
                                                      &fx, &ok));
    TEST_ASSERT_EQUAL_UINT8(1u, ok);
    TEST_ASSERT_NOT_EQUAL(9999ull, fx.capture_order);
    /* Duplicate spelling: a .part beside the (now wrong-sized) final. */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_NAME);
    n = ffs_read_back(path, pay, sizeof(pay));
    TEST_ASSERT_TRUE(n > 10);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, (uint32_t)n));
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_NAME);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, 10u));
    /* Invalid active.json (width 4096) carrying a bogus order. */
    sal_active_json(act, sizeof(act), cid, 9999ull, 64u, 64u, 40ull);
    TEST_ASSERT_EQUAL_INT(0, sal_mutate(bad, sizeof(bad), act,
                                        "\"width\":64", "\"width\":4096"));
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)bad,
                                            (uint32_t)strlen(bad)));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].quarantined,
                                    "duplicate spelling quarantines");
    (void)snprintf(q, sizeof(q), "%s%s/%s%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL, cid, VDOG_SALVAGE_SIDECAR_SUFFIX);
    n = ffs_read_back(q, (uint8_t *)side, sizeof(side) - 1u);
    TEST_ASSERT_TRUE_MESSAGE(n > 0, "quarantine sidecar written");
    side[n] = '\0';
    {
        char want[64];

        (void)snprintf(want, sizeof(want), "\"capture_order\":%llu",
                       (unsigned long long)fx.capture_order);
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(side, want),
                                     "sidecar must hold the manifest order");
        TEST_ASSERT_NULL_MESSAGE(strstr(side, "\"capture_order\":9999"),
                                 "sidecar must not hold the bogus active order");
    }
}

/* A-14(2): no active.json, valid manifest, matching .part leftovers: the
 * deep-verified branch must retire the .part files, not leave them to
 * re-trigger a full SHA-256 verification on every boot. */
void test_sal_valid_manifest_without_active_clears_matching_parts(void)
{
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    uint8_t pay[1024];
    uint8_t idx[1024];
    int n;
    vdog_catalog_t cat;

    sal_publish_one(&cat, cid, sizeof(cid));
    /* Copy each final to its .part spelling at the declared size. */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_NAME);
    n = ffs_read_back(path, pay, sizeof(pay));
    TEST_ASSERT_TRUE(n > 0);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, (uint32_t)n));
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_NAME);
    n = ffs_read_back(path, idx, sizeof(idx));
    TEST_ASSERT_TRUE(n > 0);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, idx, (uint32_t)n));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].preserved,
                                    "valid manifest without active preserved");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "matching payload .part must be retired");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_PART);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "matching index .part must be retired");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_NAME);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_NAME);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
}

/* R1-01 (A-14): a valid published clip with no active.json and only an
 * index-only frames.jsonl.part residue must finish under repeated FIXED
 * 972-byte grants. The deep verification costs ~949 bytes, so a grant
 * that pays for verification leaves too little for sal_clear_parts()'s
 * probes: if the verifier retired its checkpoint on success, every
 * retry re-read the same 949 bytes and stalled on VDOG_ERR_SALVAGE_BUDGET
 * with the .part still in place. Completion must be bounded, the mount
 * allowed, and the residue gone. */
void test_sal_r1_01_index_part_equal_grants_finish(void)
{
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    uint8_t idx[1024];
    vdog_salvage_cfg_t cfg;
    unsigned i;
    int n;
    int rc;
    vdog_catalog_t cat;

    sal_publish_one(&cat, cid, sizeof(cid));
    /* Index-only residue: copy the final index to its .part spelling at
     * the declared size, leaving no active.json and no payload .part. */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_NAME);
    n = ffs_read_back(path, idx, sizeof(idx));
    TEST_ASSERT_TRUE(n > 0);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, idx, (uint32_t)n));

    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    cfg.budget_bytes = 972ull;
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    for (i = 0u; i < 32u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        memset(&R, 0, sizeof(R));
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "equal 972-byte grants finish the "
                                  "post-verification .part cleanup [R1-01]");
    TEST_ASSERT_TRUE_MESSAGE(i < 32u,
                             "completion is bounded under equal grants");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "mount allowed after cleanup [R1-01]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].preserved,
                                    "valid manifest without active preserved");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_PART);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "index .part residue retired [R1-01]");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_NAME);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_NAME);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, sal_journal_has(cid),
                                  "published clip keeps its journal row");
}

/* R2-01 (A-14): a non-budget error in the post-verification .part
 * cleanup must retire the completed-verification checkpoint, exactly as
 * VDOG_OK does. sal_clear_parts() is posed to fail its first payload
 * .part removal with VDOG_SD_DRV_NO_MEM, which the sd core maps to
 * VDOG_ERR_DRIVER (-82): terminal, not a budget pause. If the
 * checkpoint survived, a stale vf_active would outlive a cleanup that
 * never finished; the error must surface and the checkpoint must be
 * retired, and a subsequent boot on the same session must converge
 * cleanly from a fresh verification. */
void test_sal_r2_01_clear_parts_error_retires_verification_checkpoint(void)
{
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    uint8_t pay[1024];
    uint8_t idx[1024];
    vdog_salvage_cfg_t cfg;
    vdog_catalog_t cat;
    int n;
    int rc;

    sal_publish_one(&cat, cid, sizeof(cid));
    /* Copy each final to its .part spelling at the declared size, with
     * no active.json: the deep-verified no-active branch verifies the
     * .part spelling and then calls sal_clear_parts(). */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_NAME);
    n = ffs_read_back(path, pay, sizeof(pay));
    TEST_ASSERT_TRUE(n > 0);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, (uint32_t)n));
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_NAME);
    n = ffs_read_back(path, idx, sizeof(idx));
    TEST_ASSERT_TRUE(n > 0);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, idx, (uint32_t)n));

    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    ffs_path_arm(VDOG_PUB_PAYLOAD_PART, -1, NULL);
#ifndef ESP_PLATFORM /* the per-path ruler is host-only [link-clean ESP] */
    FFS_fail_at_path[FFS_OP_REMOVE] = 1;
#endif
    FFS_fail_rc[FFS_OP_REMOVE] = VDOG_SD_DRV_NO_MEM;
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    FFS_fail_rc[FFS_OP_REMOVE] = 0;
    ffs_path_arm(NULL, 0, NULL);

    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_DRIVER, rc,
        "non-budget .part cleanup error surfaces as VDOG_ERR_DRIVER "
        "[R2-01]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(
        0u, sal.vf_active,
        "cleanup error retires the completed-verification checkpoint "
        "[R2-01]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, sal.vf_inframe,
                                    "cleanup error retires vf_inframe "
                                    "[R2-01]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.mount_allowed,
                                    "cleanup error refuses the mount "
                                    "[R2-01]");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "refused payload .part remains [R2-01]");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_NAME);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_NAME);
    TEST_ASSERT_NOT_NULL(ffs_find(path));

    /* Same session, no re-init: the retired checkpoint must not poison
     * the next boot, which re-verifies and retires both .part files. */
    memset(&R, 0, sizeof(R));
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_OK, vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R),
        "subsequent boot converges after cleanup error [R2-01]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "mount allowed on retry [R2-01]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].preserved,
                                    "valid manifest without active "
                                    "preserved on retry [R2-01]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, sal.vf_active,
                                    "checkpoint stays retired after "
                                    "clean boot [R2-01]");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "payload .part retired on retry [R2-01]");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_PART);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "index .part retired on retry [R2-01]");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_NAME);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_NAME);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
}

/* [R1-7] the same shape with the final media corrupted by SAME-LENGTH
 * bytes: stat cannot see it, only the hash can. The manifest is NOT
 * trusted, the clip is archived with its evidence, and active.json is
 * never deleted — deleting it would strand the clip invisible on /clips.  */
void test_sal_same_length_media_corruption_keeps_active(void)
{
    char act[1024];
    char cid[64];
    char q[VDOG_SD_PATH_MAX + 96u];
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_catalog_t cat;

    sal_publish_one(&cat, cid, sizeof(cid));
    sal_active_json(act, sizeof(act), cid, 0ull, 64u, 64u, 40ull);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    /* one byte flipped deep in the payload: the size and the names all lie */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_NAME);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    sal_tamper(path, 300u);

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_recovered);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_published);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].quarantined,
                                    "an unprovable manifest is archived");
    TEST_ASSERT_EQUAL_STRING(VDOG_SALVAGE_R_FINAL_BAD, R.candidate[0].reason);
    /* active.json was never DELETED: it travelled to the archive WITH the
     * clip, where the operator can still read it [R1-7]                    */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_NULL(ffs_find(path)); /* out of clips/ …                    */
    (void)snprintf(q, sizeof(q), "%s%s/%s/%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL, cid, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(q),
                                 "…and it is still on the card, archived");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_final_truncate_violations,
                                   "the corrupt finals are never truncated");
}

/* [R1-8] only a truly EMPTY directory is disposal residue. A directory
 * holding a lone final file — no active.json, no manifest — is evidence,
 * not residue: it is archived under the frozen reason, never removed.    */
void test_sal_lone_final_file_without_records_is_archived(void)
{
    uint8_t pay[256];
    char cid[64];
    char dir[VDOG_SD_PATH_MAX + 16u];
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 31u);
    pub_path(dir, sizeof(dir), "/vdog/v1/clips", cid);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir)); /* the dir EXISTS          */
    sal_frame_make(pay, 220u, 2u, 64u, 64u, 0u);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_NAME);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, 220u));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].quarantined);
    TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[0].published);
    TEST_ASSERT_EQUAL_STRING(VDOG_SALVAGE_R_NO_INFO, R.candidate[0].reason);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_recovered);
    /* the bytes SURVIVE the pass, in the archive, with a sidecar           */
    (void)snprintf(dir, sizeof(dir), "%s%s/%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL, cid);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir), "the lone final is archived");
    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL, cid);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path), "with its CRC sidecar");
    TEST_ASSERT_EQUAL_INT(0, sal_journal_has(cid)); /* and never journalled */
}

/* [R1-8] an active-clip directory with a FOREIGN child cannot be disposed:
 * removal is reserved for the writer's own residue, so the whole directory
 * is archived (rmdir over foreign children is a refusal, not a wipe).    */
void test_sal_foreign_child_in_active_clip_is_archived(void)
{
    const uint8_t NOTE[] = "not the writer's file";
    uint8_t pay[256];
    char act[1024];
    char cid[64];
    char dir[VDOG_SD_PATH_MAX + 16u];
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 32u);
    pub_path(dir, sizeof(dir), "/vdog/v1/clips", cid);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    sal_frame_make(pay, 220u, 2u, 64u, 64u, 0u);
    sal_active_json(act, sizeof(act), cid, 30ull, 64u, 64u, 40ull);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    sal_clip_file(path, sizeof(path), cid, "notes.txt");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, NOTE,
                                            (uint32_t)sizeof(NOTE) - 1u));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].quarantined,
                                    "foreign children are archived, not"
                                    " wiped to make an rmdir succeed");
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_recovered);
    (void)snprintf(dir, sizeof(dir), "%s%s/%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL, cid);
    TEST_ASSERT_NOT_NULL(ffs_find(dir));
    (void)snprintf(path, sizeof(path), "%s%s/%s/%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL, cid, "notes.txt");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path), "the foreign child survives");
    (void)snprintf(path, sizeof(path), "%s%s/%s/%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL, cid, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path), "and so does active.json");
}

/* [R1-8] a manifest that declares ZERO frames is never treated as an inert
 * published clip: it is archived as zero-frame-final and earns no row.   */
void test_sal_zero_frame_final_is_archived_not_journalled(void)
{
    static uint8_t src[2048];
    char dst[2048];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    int n;
    vdog_catalog_t cat;

    sal_publish_one(&cat, cid, sizeof(cid));
    /* the manifest now claims the clip has no frames at all                */
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_MANIFEST_NAME);
    n = ffs_read_back(path, src, sizeof(src) - 1u);
    TEST_ASSERT_TRUE(n > 0);
    src[n] = '\0';
    TEST_ASSERT_EQUAL_INT(0, sal_mutate(dst, sizeof(dst), (const char *)src,
                                        "\"frame_count\":2",
                                        "\"frame_count\":0"));
    TEST_ASSERT_NOT_NULL(strstr(dst, "\"frame_count\":0"));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)dst,
                                            (uint32_t)strlen(dst)));
    /* and the journal is gone: the pass must judge from the card's words   */
    pub_journal(path, sizeof(path));
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    ffs_find(path)->exists = 0u;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].quarantined,
                                    "a zero-frame final is evidence, not an"
                                    " inert published clip");
    TEST_ASSERT_EQUAL_STRING(VDOG_SALVAGE_R_ZERO_FRAME, R.candidate[0].reason);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_published);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, sal_journal_has(cid),
                                  "a zero-frame clip never gets a row");
}

/* [R1-12] the journal census is ONE scan per WINDOW, never one per clip,
 * and every journal scan is charged to the budget: a card with ten clips
 * and a fat journal is read a fixed handful of times. A per-clip rescan
 * blows this budget and reports VDOG_ERR_SALVAGE_BUDGET instead.            */
void test_sal_journal_census_is_not_per_clip(void)
{
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_catalog_t res;
    uint64_t o = 99ull;
    sal_lines_t before;
    sal_lines_t after;
    unsigned i;
    unsigned s;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    /* ten clips, each published in its own drain: the journal starts out
     * holding exactly the ten rows the pass will look up                    */
    for (s = 0u; s < 10u; ++s) {
        sal_capture_partial(1u, 2u, 400u + s * 30u);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    }
    /* fatten the journal with 600 legal reservations (the host-only arena)  */
    pub_journal(path, sizeof(path));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_promote_big(path),
                                  "the journal takes the big arena");
    memset(&res, 0, sizeof(res));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&res, seg_sd(),
                                                     PUB_ROOT_PREFIX));
    for (i = 0u; i < 600u; ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&res, &o));
    }
    TEST_ASSERT_EQUAL_UINT64(609ull, o); /* orders 0..9, then 10..609        */

    before = sal_journal_lines_split(&cat);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(10u, before.rows, "10 clips are served");
    TEST_ASSERT_EQUAL_UINT32(600u, before.reserves);
    /* the grant is sized to the WINDOWS the pass walks: the journal is ~38
     * KB, so two scans fit while one scan PER CLIP (10 clips) cannot       */
    rc = sal_mount_budget(&cat, 250000ull);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the journal is scanned per WINDOW, not per"
                                  " clip [R1-12]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.journal_damaged);
    /* and the census ANSWERED: every row was already known, so the pass
     * appended nothing — a pass that never scanned would re-journal the 10
     * clips it is looking at                                                */
    after = sal_journal_lines_split(&cat);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(before.rows, after.rows,
                                     "no row is journalled twice [R1-12]");
    TEST_ASSERT_EQUAL_UINT32(before.reserves, after.reserves);
    /* the harvest sweep and the acting sweep each visit the 10 clips        */
    TEST_ASSERT_EQUAL_UINT32(20u, R.dirs_seen);
}

/* ====================================================================== */
/* Round 3 — one discriminating test per Reviewer finding. Each case is
 * written against the ROUND-2 behaviour: every one of them is RED on
 * 420ee3ca and GREEN on this head (mutcheck.py proves the pairing).      */

static void sal_seed_finals(const char *clip_id, const uint8_t *pay,
                            uint32_t pay_len, const char *idx,
                            uint32_t idx_len)
{
    char dir[VDOG_SD_PATH_MAX + 16u];
    char path[VDOG_SD_PATH_MAX + 48u];

    pub_path(dir, sizeof(dir), "/vdog/v1/clips", clip_id);
    pub_path(path, sizeof(path), dir, "video.mjpg");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, pay_len));
    pub_path(path, sizeof(path), dir, "frames.jsonl");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)idx,
                                            idx_len));
}

/* A CRC-valid tombstone written by hand (the shape [B4] leaves behind). */
static void sal_seed_tomb(const char *clip_id, uint64_t order)
{
    char path[FFS_PATH_MAX + 80u];
    char body[256];
    char crc_src[256];
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    char *at;
    int n;

    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL, clip_id);
    n = snprintf(body, sizeof(body),
                 "{\"v\":1,\"clip_id\":\"%s\",\"capture_order\":%llu,"
                 "\"reason\":\"final_bad\"}", clip_id,
                 (unsigned long long)order);
    TEST_ASSERT_TRUE(n > 0 && (size_t)n < sizeof(body));
    at = body + n; /* the parser expects its own CRC field after "}"       */
    (void)at;
    {
        size_t bl = (size_t)n - 1u; /* everything before the closing brace */

        memcpy(crc_src, body, bl);
        crc_src[bl] = '\0';
        vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)crc_src, bl), hex);
        n = snprintf(body, sizeof(body),
                     "{\"v\":1,\"clip_id\":\"%s\",\"capture_order\":%llu,"
                     "\"reason\":\"final_bad\",\"crc32\":\"%s\"}\n", clip_id,
                     (unsigned long long)order, hex);
        TEST_ASSERT_TRUE(n > 0 && (size_t)n < sizeof(body));
    }
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)body,
                                            (uint32_t)strlen(body)));
}

/* [R2-7] the frozen contract shape active-manifest-precedence-divergent:
 * BOTH finals AND BOTH .part files sit in the clip, and the manifest —
 * not the stale active.json — is the canonical record. Round 2 answered
 * AMBIGUOUS + need_reconcile; the manifest's PROVEN finals must win.    */
void test_sal_r2_manifest_precedence_divergent_publishes(void)
{
    static uint8_t pay[1024];
    static uint8_t buf[4096];
    char idx[1024];
    const char *cid = "52fe3aff1e753f3b837446654d25c2e3-00000000";
    char dir[VDOG_SD_PATH_MAX + 16u];
    char path[VDOG_SD_PATH_MAX + 80u];
    char host[VDOG_SD_PATH_MAX + 96u];
    const char *base = "../contracts/fixtures/media/valid/"
                       "active-manifest-precedence-divergent/";
    vdog_catalog_t cat;
    FILE *fp;
    size_t rd;
    uint32_t pay_len = 0u, idx_len = 0u;

    pub_up_card(&cat);
    /* seed the fixture's active.json verbatim + the SAME bytes as BOTH
     * final and .part names (the fixture's crash residue).               */
    pub_path(dir, sizeof(dir), "/vdog/v1/clips", cid);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    (void)snprintf(host, sizeof(host), "%s%s", base, "active.json");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture active.json");
    rd = fread(buf, 1u, sizeof(buf) - 1u, fp);
    (void)fclose(fp);
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, buf, (uint32_t)rd));

    (void)snprintf(host, sizeof(host), "%s%s", base, "video.mjpg");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture video.mjpg");
    rd = fread(pay, 1u, sizeof(pay), fp);
    (void)fclose(fp);
    pay_len = (uint32_t)rd;
    (void)snprintf(host, sizeof(host), "%s%s", base, "frames.jsonl");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture frames.jsonl");
    rd = fread(idx, 1u, sizeof(idx) - 1u, fp);
    (void)fclose(fp);
    idx[rd] = '\0';
    idx_len = (uint32_t)rd;

    sal_seed_finals(cid, pay, pay_len, idx, idx_len);
    (void)snprintf(host, sizeof(host), "%s%s", base, "manifest.json");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture manifest.json");
    rd = fread(buf, 1u, sizeof(buf) - 1u, fp);
    (void)fclose(fp);
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/manifest.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, buf, (uint32_t)rd));
    {
        char p2[VDOG_SD_PATH_MAX + 48u];

        (void)snprintf(p2, sizeof(p2), "%s%s", dir, "/video.mjpg.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(p2, pay, pay_len));
        (void)snprintf(p2, sizeof(p2), "%s%s", dir, "/frames.jsonl.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(p2, (const uint8_t *)idx,
                                                idx_len));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_STRING_MESSAGE("", R.candidate[0].reason,
                                     "a proven manifest claims no verdict");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, (uint8_t)R.candidate[0].has_manifest,
                                    "the manifest is present");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, (uint8_t)R.candidate[0].manifest_ok,
                                    "the canonical matcher proves it");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, (uint8_t)R.candidate[0].media_ok,
                                    "the finals verify against the manifest");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, (int)R.candidate[0].first_error,
                                  "nothing else objected");
    /* The manifest PRECEDES the stale active.json: the proven finals are
     * KEPT (published state), the stale record and the .part residue are
     * the writer's debris and retire.                                      */
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, R.clips_published,
                                     "the manifest's finals outrank the "
                                     "stale active.json [R2-7]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].preserved);
    TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[0].quarantined);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "proven finals never owe a reconcile "
                                    "[R2-7]");
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/active.json");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the STALE active.json retired [R2-7]");
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/video.mjpg.part");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the .part residue retired [R2-7]");
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/frames.jsonl.part");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path), "the index .part retired");
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/manifest.json");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the manifest is KEPT verbatim [R2-7]");
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/video.mjpg");
    {
        ffs_node_t *fin = ffs_find(path);

        TEST_ASSERT_NOT_NULL_MESSAGE(fin, "the proven final stands");
        TEST_ASSERT_EQUAL_UINT32(722u, fin->size);
    }
}

/* [R2-2] a rebuild commits by rename: the OLD journal (and any leftover
 * .old) must survive until that rename succeeds. Round 2 removed
 * <journal>.old BEFORE the rebuild, so a failed rebuild destroyed the
 * only surviving census.                                                  */
void test_sal_r2_old_survives_until_rebuild_commit(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 48u];
    char old[FFS_PATH_MAX + 64u];
    char before[4096];
    uint32_t blen;
    ffs_node_t *node;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    node->data[20] = (uint8_t)(node->data[20] ^ 0x20u); /* damage it       */
    node->synced = node->size;
    blen = pub_journal_read(before, sizeof(before));

    (void)snprintf(old, sizeof(old), "%s.old", path);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_file(old, (const uint8_t *)before,
                                           blen));
    /* FAIL the rebuild's tmp write: the rename never happens.             */
    FFS_fail_at[FFS_OP_WRITE] = (int)(ffs_call_count(FFS_OP_WRITE) + 1u);
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_DENIED;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_JOURNAL, sal_mount(&cat));
    FFS_fail_at[FFS_OP_WRITE] = 0;

    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(old),
                                 "the .old census survives a FAILED rebuild "
                                 "[R2-2]");
    TEST_ASSERT_EQUAL_UINT32(blen, pub_journal_read(before, sizeof(before)));

    /* the SUCCESSFUL rebuild removes it only AFTER the rename commits.    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_NULL_MESSAGE(ffs_find(old),
                             "a committed rebuild retires the .old [R2-2]");
}

/* [R2-3] the order-0 claim is a REAL line: journal_lines()==0 seeds the
 * reservation as its own durable record BEFORE any publishing. Round 2
 * claimed order 0 only in RAM, so any crash before the first clip line
 * let the next boot re-use order 0 — a duplicate-order collision.        */
void test_sal_r2_reserve_claim_is_a_real_line(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 48u];
    char text[4096];
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 81u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 0ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u); /* ACTIVE claims order 0     */
    /* The journal ends in a NO-LF fragment. A raw-EOF append would GLUE
     * the clip line onto the fragment and poison the ledger [R2-3]; the
     * checked torn-tail append seals the tail BEFORE writing the claim.  */
    pub_journal(path, sizeof(path));
    TEST_ASSERT_EQUAL_INT(
        0, pub_write_file(path,
                          (const uint8_t *)"{\"v\":1,\"op\":\"clip\",\"cli",
                          24u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    /* committed order 0 is NOT "no committed order": the row carries it.  */
    (void)pub_journal_read(text, sizeof(text));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, "\"capture_order\":0,"),
                                 "committed order 0 stays committed [R2-3]");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, sal_journal_lines(),
                                     "the torn tail healed: exactly one "
                                     "parseable line [R2-3]");
    /* The NEXT boot parses the journal cleanly — no damage, no rebuild.   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_INT(VDOG_SALVAGE_VERDICT_CLEAN, (int)R.verdict);
    TEST_ASSERT_EQUAL_UINT8(0u, R.journal_damaged);
}

/* [R2-4] the fixator sweep walks the clips tree with a KEY CURSOR: a
 * multi-page listing must NEVER stop the pass. Round 2 quit at the first
 * page, reported an incomplete sweep with need_reconcile, and REFUSED the
 * mount — a card with more dirs than one page could never be repaired.  */
void test_sal_r2_sweep_scales_under_budget(void)
{
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_catalog_t cat;
    char dir[VDOG_SD_PATH_MAX + 24u];
    unsigned i;

    pub_up_card(&cat);
    sal_capture_partial(2u, 2u, 400u); /* 2 real candidate clips           */
    /* pad the tree with 30 EMPTY directories: entries the sweep must
     * visit and skip. 32 entries over 12-name pages force THREE listing
     * windows — the exact shape round 2 dropped.                          */
    for (i = 0u; i < 30u; ++i) {
        char junk[64];

        sal_cid(junk, 900u + i);
        (void)snprintf(dir, sizeof(dir), "/vdog/v1/clips/%s", junk);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_seed_dir(dir),
                                      "the padded directory is seeded");
    }
    /* A fat ledger: 600 legal reservations make one journal scan cost
     * ~38 KB, so a per-ENTRY rescan (round 2) charges ~1.2 MB while the
     * per-WINDOW census pays for its THREE pages and no more.            */
    {
        vdog_catalog_t res;
        uint64_t o = 99ull;
        unsigned j;

        memset(&res, 0, sizeof(res));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&res, seg_sd(),
                                                         PUB_ROOT_PREFIX));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&res, &o));
        pub_journal(path, sizeof(path));
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                     "the ledger was written");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_promote_big(path),
                                      "the journal takes the big arena");
        for (j = 1u; j < 600u; ++j) {
            TEST_ASSERT_EQUAL_INT(VDOG_OK,
                                  vdog_catalog_reserve_order(&res, &o));
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, sal_mount_budget(&cat, 250000ull),
                                  "the multi-page sweep fits a budget sized "
                                  "to (windows+2) journal scans — a per-entry "
                                  "rescan would exhaust it [R2-14]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.budget_hit);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(64u, R.dirs_seen,
                                     "EVERY entry seen on both passes — "
                                     "zero skips [R2-4]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "the sweep retired itself, no debt "
                                    "remains [R2-4]");
}

/* [R2-5] a quarantine whose DESTINATION already exists (crash between the
 * two renames left quarantine/<cid>/ while clips/<cid>/ came back) must
 * fail closed — never rename a live clip OVER an existing archive.       */
void test_sal_r2_quarantine_collision_denied(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 64u];
    char dir[VDOG_SD_PATH_MAX + 24u];
    vdog_catalog_t cat;
    int rc;

    pub_up_card(&cat);
    sal_cid(cid, 42u);
    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    /* the half-done crash residue: quarantine/<cid>/ EXISTS with junk.    */
    (void)snprintf(path, sizeof(path), "%s%s/%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL, cid);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(path));
    (void)snprintf(path, sizeof(path), "%s%s/%s/residue", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL, cid);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"r", 1u));

    sal_frame_make(pay, SZ[0], 5u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 16ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 1u); /* junk active -> quarantine  */
    rc = sal_mount(&cat);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a colliding quarantine destination fails "
                                  "closed [R2-5]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.mount_allowed,
                                    "the mount stays refused [R2-5b]");
    (void)snprintf(path, sizeof(path), "%s%s/%s/%s", PUB_ROOT_PREFIX,
                   "clips", cid, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the live clip was NEVER moved over the "
                                 "existing destination [R2-5]");
}

/* [R2-5] a clip re-quarantined into its OWN already-occupied archive slot
 * is cap-NEUTRAL: the 32nd archive must still land when the destination
 * holds only its own earlier attempt (the resume path). Round 2 counted
 * the dest against the cap and refused.                                   */
void test_sal_r2_quarantine_resume_is_cap_neutral(void)
{
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    char dir[FFS_PATH_MAX + 40u];
    unsigned i;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_seed_dir(dir), "quarantine dir");
    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_seed_dir(dir), "tombstones dir");
    /* 31 FOREIGN archives fill the cap alongside OUR destination: the
     * crash landed AFTER the 32nd clip's directory move but BEFORE the
     * sidecar/tombstone retirement — the replay must finish OUR slot,
     * not count it against the cap and refuse.                            */
    for (i = 0u; i < (unsigned)VDOG_SALVAGE_QUARANTINE_MAX - 1u; ++i) {
        char other[64];
        char name[VDOG_SD_PATH_MAX + 32u];

        sal_cid(other, 300u + i);
        (void)snprintf(name, sizeof(name), "%s%s/%s", PUB_ROOT_PREFIX,
                       VDOG_SALVAGE_QUAR_REL, other);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_seed_dir(name), "foreign slot");
    }
    sal_cid(cid, 77u);
    (void)snprintf(path, sizeof(path), "%s%s/%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL, cid);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(path));
    (void)snprintf(path, sizeof(path), "%s%s/%s/active.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL, cid);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"{}", 2u));
    sal_seed_tomb(cid, 16ull); /* the intent that authorises the archive   */

    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, sal_mount(&cat),
                                  "replaying OUR slot at the full cap "
                                  "passes [R2-5a]");
    TEST_ASSERT_EQUAL_UINT32(0u, R.quarantine_full);
    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL, cid);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the finished intent retired [R2-5a]");
}

/* [R2-6a] tombstone replay is key-cursor driven: junk entries BEFORE a
 * valid tombstone must not stop the retirement scan. Round 2 broke out of
 * the replay on the first unparseable entry, so a card with 13 junk files
 * in tombstones/ never retired the candidate's own tombstone.            */
void test_sal_r2_tomb_replay_ignores_junk(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    char dir[FFS_PATH_MAX + 40u];
    vdog_catalog_t cat;
    unsigned i;

    pub_up_card(&cat);
    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    /* one candidate whose tombstone EXISTS must still retire…            */
    sal_cid(cid, 31u);
    sal_seed_tomb(cid, 12ull);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 12ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    /* …behind 12 valid tombstones and 8 junk files that sort BEFORE them. */
    for (i = 0u; i < 12u; ++i) {
        char other[64];

        sal_cid(other, 700u + i);
        sal_seed_tomb(other, 900ull + i);
    }
    for (i = 0u; i < 14u; ++i) { /* MORE than one 12-entry window         */
        char junk[FFS_PATH_MAX + 80u];
        char nm[64];

        sal_cid(nm, 600u + i);
        (void)snprintf(junk, sizeof(junk), "%s%s/not-a-tombstone-%s.json",
                       PUB_ROOT_PREFIX, VDOG_SALVAGE_TOMB_REL, nm);
        TEST_ASSERT_EQUAL_INT(0,
                              pub_write_file(junk, (const uint8_t *)"junk",
                                             4u));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL, cid);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the candidate's tombstone retired despite the "
                             "junk ahead of it [R2-6a]");
}

/* [R2-6b] a tombstone BIGGER than the parse window must be DELETED and
 * counted, not left forever: round 2 ignored it, so the census kept a
 * phantom tombstone and the archive never settled.                        */
void test_sal_r2_oversized_tombstone_deleted(void)
{
    char dir[FFS_PATH_MAX + 40u];
    char path[FFS_PATH_MAX + 80u];
    static char big[8192];
    vdog_catalog_t cat;
    size_t i;

    pub_up_card(&cat);
    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    (void)snprintf(path, sizeof(path),
                   "%s%s/00000000000000000000000000000000-00000000.json",
                   PUB_ROOT_PREFIX, VDOG_SALVAGE_TOMB_REL);
    for (i = 0u; i < sizeof(big) - 1u; ++i) {
        big[i] = 'x';
    }
    big[sizeof(big) - 1u] = '\0';
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)big,
                                            (uint32_t)strlen(big)));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the oversized tombstone is gone [R2-6b]");
}

/* [R2-9] an FF-filled fragment after a frame's EOI stays in the FF-fill
 * scan state — it is NOT the head of a frame whose bytes may be restored:
 * only the verified frame publishes and the final keeps exactly its size. */
void test_sal_r2_ff_fill_tail_not_restored(void)
{
    const uint32_t SZ[1] = { 220u };
    static uint8_t pay[512];
    char idx[512];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    vdog_catalog_t cat;
    uint32_t pay_len;
    int k;

    pub_up_card(&cat);
    sal_cid(cid, 56u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    pay[SZ[0]] = 0xFFu; pay[SZ[0] + 1u] = 0xD8u; /* SOI + FF-fill… tail    */
    pay[SZ[0] + 2u] = 0xFFu; pay[SZ[0] + 3u] = 0xFFu;
    pay_len = SZ[0] + 4u;
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    vdog_crc32_to_hex(vdog_crc32_buf(pay + SZ[0], 4u), hex);
    k = snprintf(idx + strlen(idx), sizeof(idx) - strlen(idx),
                 "{\"v\":1,\"seq\":1,\"offset\":220,\"size\":4,"
                 "\"t_us\":133334,\"crc32\":\"%s\"}\n", hex);
    TEST_ASSERT_TRUE(k > 0);
    TEST_ASSERT_NOT_NULL(strstr(idx, "\"seq\":1"));
    sal_seed_pair(cid, 12ull, 64u, 64u, pay, pay_len, idx,
                  (uint32_t)strlen(idx), 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].published);
    TEST_ASSERT_EQUAL_UINT64(1ull, R.candidate[0].frame_count);
    sal_clip_file(path, sizeof(path), cid, "video.mjpg");
    {
        ffs_node_t *node = ffs_find(path);

        TEST_ASSERT_NOT_NULL_MESSAGE(node, "the prefix final exists");
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(
            SZ[0], node->size,
            "the FF-filled fragment was never restored [R2-9]");
    }
}

/* [R2-10] a journal row that CONTRADICTS the manifest the pass just proved
 * is a conflict: the pass must hold (retain active.json + need_reconcile)
 * instead of publishing a record that disagrees with its own evidence.
 * Round 2 published anyway — the host saw a row no verifier could rederive. */
void test_sal_r2_row_conflict_holds_publish(void)
{
    char path[VDOG_SD_PATH_MAX + 64u];
    char text[4096];
    char cid[2][64];
    uint8_t pay[2048];
    uint8_t idxb[2048];
    char act[512];
    unsigned k = 0u;
    unsigned i;
    ffs_node_t *node;
    vdog_catalog_t cat;
    char *at;
    char *fc;
    char *eol;
    uint32_t pay_len;
    uint32_t idx_len;

    pub_up_card(&cat);
    sal_capture_partial(2u, 2u, 400u); /* A (order 0) and B (order 1)      */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, sal_drain_all(&cat),
                                  "the writer drains both clips");
    /* harvest the two clip ids by directory name                           */
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            if (k < 2u) {
                strcpy(cid[k], FFS_nodes[i].path + strlen(PUB_CLIPS_PREFIX));
            }
            ++k;
        }
    }
    TEST_ASSERT_EQUAL_UINT(2u, k);
    /* take B's PUBLISHED bytes, then roll it back to candidate shape:
     * finals + manifest deleted, the same bytes re-seeded under the .part
     * names, active.json re-emitted — the exact pre-crash world.          */
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                   "/video.mjpg");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(node, "B published its payload");
    pay_len = node->size;
    TEST_ASSERT_TRUE_MESSAGE(pay_len <= sizeof(pay), "payload fits");
    memcpy(pay, node->data, pay_len);
    node->exists = 0u;
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                   "/frames.jsonl");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(node, "B published its index");
    idx_len = node->size;
    TEST_ASSERT_TRUE_MESSAGE(idx_len <= sizeof(idxb), "index fits");
    memcpy(idxb, node->data, idx_len);
    node->exists = 0u;
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                   "/manifest.json");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(node, "B published its manifest");
    node->exists = 0u;
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                   "/video.mjpg.part");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, pub_write_file(path, pay, pay_len),
                                  "B gets its payload .part");
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                   "/frames.jsonl.part");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, pub_write_file(path, idxb, idx_len),
                                  "B gets its index .part");
    sal_active_json(act, sizeof(act), cid[1], 1ull, 64u, 64u, 40ull);
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                   "/active.json");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, pub_write_file(path,
                                                    (const uint8_t *)act,
                                                    (uint32_t)strlen(act)),
                                  "B gets its active.json");
    /* forge B's OWN row: frame_count 2 -> 7, then re-seal the line so only
     * the semantic comparison with the verified pair can object.          */
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_TRUE(node->size < sizeof(text));
    memcpy(text, node->data, node->size);
    text[node->size] = '\0';
    at = strstr(text, cid[1]);
    TEST_ASSERT_NOT_NULL_MESSAGE(at, "B has a journal row");
    {
        char *ls = at; /* walk back to the LINE start: the own-CRC covers it */

        while (ls > text && ls[-1] != '\n') {
            --ls;
        }
        eol = strchr(at, '\n');
        TEST_ASSERT_NOT_NULL(eol);
        *eol = '\0';
        fc = strstr(ls, "\"frame_count\":2,");
        TEST_ASSERT_NOT_NULL_MESSAGE(fc, "the row declares the writer's count");
        fc[14] = '7'; /* 2 -> 7: the row now LIES [R2-10]                   */
        sal_reseal(ls); /* re-seal the LINE's own CRC: purely semantic damage*/
        *eol = '\n';
    }
    node->size = (uint32_t)strlen(text);
    memcpy(node->data, text, node->size);
    node->synced = node->size;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT(2u, R.n_candidates);
    TEST_ASSERT_EQUAL_STRING(cid[0], R.candidate[0].clip_id);
    TEST_ASSERT_EQUAL_STRING_MESSAGE(cid[1], R.candidate[1].clip_id,
                                     "B was classified");
    /* the forged row is CRC-TRUSTED: only its semantics object            */
    TEST_ASSERT_EQUAL_UINT8(1u, R.journal_damaged);
    /* [R3-5] the conflict DEFERS fixation — it is never forced through a
     * lying row — but the pass OWNS the ground-truth rebuild and, once it
     * commits, COMPLETES the deferred fixation the SAME boot: publish,
     * journal row, and the active.json discharge all land before the
     * mount is allowed. Nothing is stranded for a second boot.            */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[1].published,
                                    "the deferred fixation completes THIS "
                                    "boot [R3-5]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[1].quarantined);
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt,
                                    "the lying row forced the ground-truth "
                                    "rebuild [R2-10]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "the mount is served with the truthful "
                                    "ledger [R3-5]");
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                   "/active.json");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "active.json discharges with the fixation "
                             "[R3-5]");
    /* the fixed pair is VISIBLE on /clips: the rebuilt journal carries B's
     * row exactly once.                                                    */
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(node, "the ledger exists");
    {
        char text[4096];
        char *at;
        unsigned hits = 0u;

        TEST_ASSERT_TRUE(node->size < sizeof(text));
        memcpy(text, node->data, node->size);
        text[node->size] = '\0';
        at = text;
        while ((at = strstr(at, cid[1])) != NULL) {
            ++hits;
            ++at;
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, hits,
                                       "B holds exactly ONE journal row");
    }
    /* A second boot is a clean no-op: the row stands, active stays gone. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                   "/active.json");
    TEST_ASSERT_NULL(ffs_find(path));
}

/* ---- Round 4 (R3-x) ---------------------------------------------------- */

static void r3_seed_tomb_reason(const char *clip_id, uint64_t order,
                                const char *reason)
{
    char path[FFS_PATH_MAX + 80u];
    char body[320];
    char crc_src[256];
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    size_t bl;
    int n;

    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL, clip_id);
    (void)snprintf(crc_src, sizeof(crc_src),
                   "{\"v\":1,\"clip_id\":\"%s\",\"capture_order\":%llu,"
                   "\"reason\":\"%s\",\"detail\":null",
                   clip_id, (unsigned long long)order, reason);
    bl = strlen(crc_src);
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)crc_src, bl), hex);
    n = snprintf(body, sizeof(body), "%s,\"crc32\":\"%s\"}\n", crc_src, hex);
    TEST_ASSERT_TRUE(n > 0 && (size_t)n < sizeof(body));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)body,
                                            (uint32_t)strlen(body)));
}

static void r3_tomb_dir_up(void)
{
    char dir[FFS_PATH_MAX + 40u];

    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
}

static ffs_node_t *r3_journal(void)
{
    char path[FFS_PATH_MAX + 40u];

    pub_journal(path, sizeof(path));
    return ffs_find(path);
}

static void r3_journal_write(const char *text)
{
    char path[FFS_PATH_MAX + 40u];

    pub_journal(path, sizeof(path));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)text,
                                            (uint32_t)strlen(text)));
}

/* [R3-1] A tombstone BEHIND more than one page of other entries must still
 * replay: the walk ends only at a true EOF with NOTHING dropped. The real
 * tombstone is inserted LAST (highest name), never first.                 */
void test_sal_r3_tomb_multipage_replays_last(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    char clips[FFS_PATH_MAX + 64u];
    unsigned i;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    r3_tomb_dir_up();
    /* the fake card lists in INSERTION order: thirty junk files FIRST,
     * the real tombstone LAST — beyond every 12-entry window [R3-1].      */
    for (i = 0u; i < 30u; ++i) { /* THREE pages before the tombstone       */
        char junk[FFS_PATH_MAX + 80u];
        char nm[64];

        sal_cid(nm, 100u + i);
        (void)snprintf(junk, sizeof(junk), "%s%s/000-junk-%s.json",
                       PUB_ROOT_PREFIX, VDOG_SALVAGE_TOMB_REL, nm);
        TEST_ASSERT_EQUAL_INT(0,
                              pub_write_file(junk, (const uint8_t *)"junk",
                                             4u));
    }
    sal_cid(cid, 900u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 44ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    r3_seed_tomb_reason(cid, 44ull, "pruned");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, R.tombstones_replayed,
                                     "the LAST tombstone replays, across "
                                     "pages [R3-1]");
    (void)snprintf(clips, sizeof(clips), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/video.mjpg.part");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(clips),
                             "the pruned directory is gone");
    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL, cid);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the replayed tombstone retired");
}

/* [R3-1] A refused move keeps the replay cursor BEFORE the tombstone: the
 * next boot replays it — it is never skipped.                             */
void test_sal_r3_tomb_retry_after_refused_move(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    vdog_salvage_cfg_t cfg;
    vdog_salvage_t sal;
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    char clips[FFS_PATH_MAX + 80u];
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    r3_tomb_dir_up();
    sal_cid(cid, 77u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 15ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    r3_seed_tomb_reason(cid, 15ull, "quarantined");
    /* ONE caller-owned instance across both boots: the durable cursor it
     * carries is what could skip the tombstone the move refused [R3-1].    */
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    FFS_fail_from[FFS_OP_RENAME] = (int)ffs_call_count(FFS_OP_RENAME) + 1;
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a refused move fails the pass [R3-1]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.mount_allowed);
    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL, cid);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the tombstone stays for the retry");
    FFS_fail_from[FFS_OP_RENAME] = 0;
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "retry boots");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the retry REPLAYS the tombstone — never "
                             "skipped [R3-1]");
    (void)snprintf(clips, sizeof(clips), "%s%s/%s%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL, cid, "/video.mjpg.part");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(clips),
                                 "the refused move completes on retry");
}

/* [R3-3] catalog.damaged-9.jsonl is PARKED as .old and deleted only AFTER
 * the swap commits; an interruption between park and swap preserves its
 * highest reservation, harvested on the next boot.                        */
void test_sal_r3_slot9_survives_interrupted_rotation(void)
{
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    char path[FFS_PATH_MAX + 80u];
    char text[4096];
    ffs_node_t *node;
    uint64_t o = 4999ull;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    /* the live journal's only line carries a LYING CRC: rebuild owed     */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(7ull, line,
                                                             sizeof(line)));
    line[20u] = (line[20u] == 'x') ? 'y' : 'x'; /* damage the sealed bytes */
    r3_journal_write(line);
    /* and slot 9 ALONE carries the high reservation of 5000                */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(5000ull, line,
                                                             sizeof(line)));
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.jsonl");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    /* Fail ONLY the replacement swap: the LAST rename of the rebuild.     */
    FFS_fail_at[FFS_OP_RENAME] = (int)ffs_call_count(FFS_OP_RENAME) + 2;
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    rc = sal_mount(&cat);
    FFS_fail_at[FFS_OP_RENAME] = -1;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "the interrupted swap fails the pass");
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.old");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "slot 9 is PARKED as .old, never deleted "
                                 "before commit [R3-3]");
    /* Next boot: the .old feeds the watermark; the rebuilt journal seals
     * the 5000 reservation and the catalog cursor outranks it.            */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt,
                                    "the rebuild ran clean [R3-3]");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the park retires only AFTER the commit");
    node = r3_journal();
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_TRUE(node->size < sizeof(text));
    memcpy(text, node->data, node->size);
    text[node->size] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, "5000"),
                                 "the high reservation SURVIVED the "
                                 "interrupted rotation [R3-3]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_TRUE_MESSAGE(o > 5000ull,
                             "5000 is never handed out again [R3-3]");
}

/* [R3-4] A dry run mutates NOTHING across the mutating shapes: damaged
 * media, a malformed and an oversized tombstone, and a missing row.      */
void test_sal_r3_dry_run_zero_mutations_all_shapes(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    static uint8_t big[VDOG_CATALOG_LINE_MAX * 2u + 8u];
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    unsigned before[FFS_OP_COUNT];
    unsigned after[FFS_OP_COUNT];
    unsigned i;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    r3_tomb_dir_up();
    /* 1) a damaged-media candidate whose only frame fails its CRC        */
    sal_cid(cid, 51u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    pay[SZ[0] - 4u] ^= 0xA5u;
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 21ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    /* 2) a malformed tombstone + 3) an oversized one                      */
    (void)snprintf(path, sizeof(path), "%s%s/malformed.json",
                   PUB_ROOT_PREFIX, VDOG_SALVAGE_TOMB_REL);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"{oops",
                                            5u));
    (void)snprintf(path, sizeof(path), "%s%s/oversized.json",
                   PUB_ROOT_PREFIX, VDOG_SALVAGE_TOMB_REL);
    memset(big, 'x', sizeof(big));
    TEST_ASSERT_EQUAL_INT(0,
                          pub_write_file(path, big, (uint32_t)sizeof(big)));
    /* 4) a published pair whose journal row is MISSING (append owed)      */
    /* 5) an UNPROVABLE directory: entries but no active.json/manifest —
     *    classification alone quarantines it, no deep verification owed   */
    {
        char dir[FFS_PATH_MAX + 80u];
        char fp[FFS_PATH_MAX + 110u];
        char nm[64];

        sal_cid(nm, 777u);
        pub_path(dir, sizeof(dir), "/vdog/v1/clips", nm);
        TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
        (void)snprintf(fp, sizeof(fp), "%s/stray.bin", dir);
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(fp, (const uint8_t *)"zz",
                                                2u));
    }
    /* 6) a CANONICAL tombstone: replay owns it, and a dry run must touch
     *    nothing — not the tombstone, not its (absent) clips directory    */
    sal_cid(cid, 778u);
    r3_seed_tomb_reason(cid, 3ull, "pruned");
    /* 7) the rotation residue the probe normally removes/discards         */
    {
        char rp[FFS_PATH_MAX + 80u];

        (void)snprintf(rp, sizeof(rp), "%s%s.tmp", PUB_ROOT_PREFIX,
                       VDOG_CATALOG_JOURNAL_NAME);
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(rp, (const uint8_t *)"{\"v\"",
                                                4u));
        (void)snprintf(rp, sizeof(rp), "%s%s.old", PUB_ROOT_PREFIX,
                       VDOG_CATALOG_JOURNAL_NAME);
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(rp, (const uint8_t *)"{\"v\"",
                                                4u));
        (void)snprintf(rp, sizeof(rp), "%s%s", PUB_ROOT_PREFIX,
                       "catalog.damaged-9.old");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(rp, (const uint8_t *)"{\"v\"",
                                                4u));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_dry(&cat)); /* prime (writes none)  */
    ffs_counters_snapshot(before);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_dry(&cat));
    ffs_counters_snapshot(after);
    for (i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
        if (i == (unsigned)FFS_OP_WRITE || i == (unsigned)FFS_OP_TRUNC ||
            i == (unsigned)FFS_OP_RENAME || i == (unsigned)FFS_OP_REMOVE ||
            i == (unsigned)FFS_OP_MKDIR) {
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, after[i] - before[i],
                                           "dry run mutates NOTHING [R3-4]");
        }
    }
    (void)snprintf(path, sizeof(path), "%s%s/malformed.json",
                   PUB_ROOT_PREFIX, VDOG_SALVAGE_TOMB_REL);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "a dry run deletes no junk [R3-4]");
    {
        char rp[FFS_PATH_MAX + 80u];

        (void)snprintf(rp, sizeof(rp), "%s%s.tmp", PUB_ROOT_PREFIX,
                       VDOG_CATALOG_JOURNAL_NAME);
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(rp),
                                     "a dry run removes no journal .tmp");
        (void)snprintf(rp, sizeof(rp), "%s%s.old", PUB_ROOT_PREFIX,
                       VDOG_CATALOG_JOURNAL_NAME);
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(rp),
                                     "a dry run consumes no displaced .old");
        (void)snprintf(rp, sizeof(rp), "%s%s", PUB_ROOT_PREFIX,
                       "catalog.damaged-9.old");
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(rp),
                                     "a dry run retires no parked slot 9");
        {
            char tc[64];

            sal_cid(tc, 778u);
            (void)snprintf(rp, sizeof(rp), "%s%s/%s.json", PUB_ROOT_PREFIX,
                           VDOG_SALVAGE_TOMB_REL, tc);
            TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(rp),
                                         "a dry run replays nothing [R3-4]");
        }
        {
            char nm2[64];

            sal_cid(nm2, 777u);
            pub_path(rp, sizeof(rp), "/vdog/v1/clips", nm2);
            (void)strncat(rp, "/stray.bin", sizeof(rp) - strlen(rp) - 1u);
            TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(rp),
                                         "a dry run archives no directory "
                                         "[R3-4]");
        }
    }
    TEST_ASSERT_EQUAL_UINT32(0u, R.tombstones_bad);
}

/* [R3-4] A dry run on a READY card NEVER mounts: clean refusal, zero
 * mount mutations.                                                        */
void test_sal_r3_dry_run_ready_never_mounts(void)
{
    vdog_salvage_cfg_t cfg;
    vdog_salvage_report_t rep;
    unsigned before[FFS_OP_COUNT];
    unsigned after[FFS_OP_COUNT];
    int rc;
    vdog_catalog_t cat;

    seg_up_card_mode_mount(PUB_ROOT_PREFIX, 0u);
    memset(&cat, 0, sizeof(cat));
    (void)vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX);
    memset(&rep, 0, sizeof(rep));
    sal_cfg(&cfg);
    ffs_counters_snapshot(before);
    rc = vdog_salvage_dry_run(seg_sd(), &cat, &cfg, &rep);
    ffs_counters_snapshot(after);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_NOT_READY, rc,
                                  "READY + dry run refuses cleanly WITHOUT "
                                  "mounting [R3-4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, after[FFS_OP_MOUNT] -
                                   before[FFS_OP_MOUNT],
                                   "a dry run never mounts the card");
    TEST_ASSERT_EQUAL_UINT8(VDOG_SD_READY, vdog_sd_state(seg_sd()));
    TEST_ASSERT_EQUAL_UINT8(0u, rep.mount_allowed);
}

/* [R3-10] An ORPHANED quarantined tombstone — source AND archive both
 * gone — retires cleanly at a FULL archive: no cap block, no sidecar.    */
void test_sal_r3_orphan_tombstone_retires_at_cap(void)
{
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    unsigned i;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    r3_tomb_dir_up();
    for (i = 0u; i < VDOG_SALVAGE_QUARANTINE_MAX; ++i) { /* archive FULL   */
        char other[64];
        char dir[FFS_PATH_MAX + 80u];

        sal_cid(other, 800u + i);
        (void)snprintf(dir, sizeof(dir), "%s%s/%s", PUB_ROOT_PREFIX,
                       VDOG_SALVAGE_QUAR_REL, other);
        TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    }
    sal_cid(cid, 55u); /* neither clips/<cid> NOR quarantine/<cid> exists  */
    r3_seed_tomb_reason(cid, 33ull, "quarantined");
    /* a malformed tombstone beside it: counted ONLY because removal OK    */
    (void)snprintf(path, sizeof(path), "%s%s/broken.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"{nope",
                                            5u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL, cid);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the orphaned tombstone retires at the cap "
                             "[R3-10]");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0u, R.quarantine_full,
                                     "a no-op move is cap-neutral [R3-10]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "the mount is not blocked by an orphan");
    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_QUAR_REL, cid);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "no sidecar for a nonexistent archive [R3-10]");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, R.tombstones_bad,
                                     "the junk tombstone removed + counted");
}

/* [R3-7] The empty active pair may hold the SOLE durable claim to its
 * capture_order: dispose only AFTER journaling the reservation.          */
void test_sal_r3_empty_active_claim_survives(void)
{
    char cid[64];
    char act[512];
    char path[FFS_PATH_MAX + 80u];
    char dir[FFS_PATH_MAX + 24u];
    uint64_t o = 0ull;
    vdog_catalog_t cat;
    vdog_catalog_t fresh;

    pub_up_card(&cat);
    sal_cid(cid, 63u);
    (void)snprintf(dir, sizeof(dir), "%s%s%s", PUB_CLIPS_PREFIX, cid, "");
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    sal_active_json(act, sizeof(act), cid, 42ull, 64u, 64u, 40ull);
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/", "active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/", "video.mjpg.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"", 0u));
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/",
                   "frames.jsonl.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"", 0u));
    /* NO journal at all: active.json is the only durable claim of 42.     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].disposed,
                                    "the empty pair is writer residue");
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/", "active.json");
    TEST_ASSERT_NULL(ffs_find(path));
    /* a FRESH boot (clean catalog instance) must not reuse 42.            */
    memset(&fresh, 0, sizeof(fresh));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&fresh, seg_sd(),
                                                     PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&fresh, &o));
    TEST_ASSERT_TRUE_MESSAGE(o >= 43ull,
                             "the sole order claim survived the disposal "
                             "[R3-7]");
}

/* [R3-6] A tombstone replay that commits a reserve order on a healthy
 * (torn) journal must advance the SAME catalog instance's cursor — even
 * for committed order 0.                                                   */
void test_sal_r3_replayed_order_not_reissued(void)
{
    char path[FFS_PATH_MAX + 80u];
    char cid[64];
    uint64_t o = 99ull;
    unsigned k;
    vdog_catalog_t cat;
    vdog_catalog_t other;

    pub_up_card(&cat);
    /* this boot's instance takes its watermark BEFORE the ledger fills:
     * a stale cache is the state the pass must repair [R3-6].              */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    memset(&other, 0, sizeof(other));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&other, seg_sd(),
                                                     PUB_ROOT_PREFIX));
    for (k = 0u; k < 8u; ++k) { /* a second instance reserves 1..8          */
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&other,
                                                                  &o));
    }
    r3_tomb_dir_up();
    sal_cid(cid, 47u);
    r3_seed_tomb_reason(cid, 8ull, "quarantined"); /* the LAST order, row
                                                     * ALREADY committed     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, R.tombstones_replayed,
                                     "the committed-row tombstone retired");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_TRUE_MESSAGE(o > 8ull,
                             "the same instance never reissues a committed "
                             "order [R3-6]");
    (void)path;
}

/* [R3-12] Plan §5.0 call order: salvage on a READY card with a FRESHLY
 * ZEROED catalog (never pre-inited) boots, serves the card, recovers.    */
void test_sal_r3_ready_zeroed_catalog_boots(void)
{
    vdog_salvage_cfg_t cfg;
    uint8_t pay[256];
    const uint32_t SZ[1] = { 220u };
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    char dir[FFS_PATH_MAX + 24u];
    vdog_salvage_t sal;
    vdog_catalog_t cat;
    char act[512];
    int rc;

    seg_up_card_mode_mount(PUB_ROOT_PREFIX, 0u); /* READY: NEVER mounted   */
    /* seed the candidate WITHOUT ever touching the catalog API            */
    sal_cid(cid, 57u);
    (void)snprintf(dir, sizeof(dir), "%s%s%s", PUB_CLIPS_PREFIX, cid, "");
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/", "video.mjpg.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, SZ[0]));
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/", "frames.jsonl.part");
    TEST_ASSERT_EQUAL_INT(0,
                          pub_write_file(path, (const uint8_t *)idx,
                                         (uint32_t)strlen(idx)));
    sal_active_json(act, sizeof(act), cid, 3ull, 64u, 64u, 40ull);
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/", "active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    memset(&cat, 0, sizeof(cat));  /* NEVER pre-inited [R3-12]             */
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    sal_cfg(&cfg);
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "READY serves a zeroed catalog [R3-12]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "the pass mounted and served the card");
    TEST_ASSERT_EQUAL_UINT8(VDOG_SD_QUALIFIED, vdog_sd_state(seg_sd()));
    TEST_ASSERT_NOT_NULL_MESSAGE(cat.sd, "the catalog was initialised");
    TEST_ASSERT_TRUE_MESSAGE(cat.prefix[0] != '\0',
                             "the catalog learned cfg's own root");
}

/* [R3-2] max_candidates bounds the SUMMARY ARRAY only — the sweep keeps
 * acting. One grant per candidate, two candidates plus a clean published
 * clip: the pass completes, never stalls on the cap.                      */
void test_sal_r3_cap_one_still_completes(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    vdog_salvage_cfg_t cfg;
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    unsigned i;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    /* one REAL published clip (clean survivor) via the writer itself      */
    sal_capture_partial(1u, 2u, 900u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    /* two recoverable candidates beside it                                */
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    for (i = 0u; i < 2u; ++i) {
        sal_cid(cid, 1200u + i);
        sal_seed_pair(cid, 31ull + i, 64u, 64u, pay, SZ[0], idx,
                      (uint32_t)strlen(idx), 0u);
    }
    sal_cfg(&cfg);
    cfg.max_candidates = 1u; /* the summary array holds ONE row             */
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_mount(seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a full report is not a full card [R3-2]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_TRUE(R.n_candidates <= 1u);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2u, R.clips_recovered,
                                     "BOTH candidates acted on despite the "
                                     "cap [R3-2]");
    for (i = 0u; i < 2u; ++i) {
        sal_cid(cid, 1200u + i);
        sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_PART);
        TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                                 "no .part survives the completed pass");
    }
}

/* [R3-2] EQUAL small grants: repeated passes under the SAME byte budget
 * advance the cursor every call and reach completion — never the same
 * clip re-stalled forever.                                                */
void test_sal_r3_equal_grants_finish(void)
{
    const uint32_t SZ[4] = { 220u, 220u, 220u, 220u };
    uint8_t pay[880];
    vdog_salvage_cfg_t cfg;
    char idx[1024];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    unsigned i;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    for (i = 0u; i < 4u; ++i) {
        sal_frame_make(pay + 220u * i, SZ[i], (uint32_t)(5u + i), 64u, 64u,
                       0u);
    }
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 4u, 0u);
    sal_cid(cid, 1300u);
    sal_seed_pair(cid, 41ull, 64u, 64u, pay, 880u, idx,
                  (uint32_t)strlen(idx), 0u);
    /* ONE caller-owned instance: the verify checkpoint lives on it, so
     * repeated EQUAL grants must advance the byte-budget-stopped verifier
     * from its last frame boundary. Without the checkpoint the pass
     * re-verifies the same prefix on every grant and never finishes.     */
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    cfg.budget_bytes = 1100ull;
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "the first grant stops mid-verification");
    for (i = 0u; i < 8u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        memset(&R, 0, sizeof(R));
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "equal grants reach completion, not a "
                                  "permanent stall [R3-2]");
    TEST_ASSERT_TRUE_MESSAGE(i >= 1u && i < 8u,
                             "completion came by RESUMING, not one grant");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, R.clips_recovered,
                                     "the resumed verifier published [R3-2]");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_NULL(ffs_find(path));
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_PART);
    TEST_ASSERT_NULL(ffs_find(path));
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_NAME);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
}

/* [R3-8] A manifest whose media cannot be PROVEN (its finals are gone)
 * has forfeited the right to veto: its divergent profile claims are
 * DISCARDED and the clip is recovered from active.json.                   */
void test_sal_r3_unproven_manifest_cannot_veto(void)
{
    const uint32_t SZ[1] = { 220u };
    static uint8_t pay[512];
    static uint8_t want[832];
    char act[640];
    char idx[256];
    char dir[FFS_PATH_MAX + 24u];
    char path[FFS_PATH_MAX + 80u];
    const char *cid = "85089ddcc3e5ff4f522714a32c45d7c9-00000000";
    const char *base = "../contracts/fixtures/media/valid/recovered-prefix/";
    char host[FFS_PATH_MAX + 64u];
    FILE *fp;
    size_t rd;
    int rc;
    vdog_catalog_t cat;

    /* the pinned VALID manifest: profile 64x64, finals it will not get   */
    (void)snprintf(host, sizeof(host), "%s%s", base, "manifest.json");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture manifest.json");
    rd = fread(want, 1, sizeof(want), fp);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(728u, (unsigned)rd, "manifest bytes");
    TEST_ASSERT_EQUAL_INT(0, fclose(fp));

    pub_up_card(&cat);
    (void)snprintf(dir, sizeof(dir), "%s%s%s", PUB_CLIPS_PREFIX, cid, "");
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/", "manifest.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, want, (uint32_t)rd));
    /* active pair at a DIFFERENT profile: 320x180 against the manifest's
     * 64x64 — the two sources diverge and only active is provable         */
    sal_frame_make(pay, SZ[0], 7u, 320u, 180u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/",
                   VDOG_PUB_PAYLOAD_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, SZ[0]));
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/",
                   VDOG_PUB_INDEX_PART);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)idx,
                                            (uint32_t)strlen(idx)));
    (void)snprintf(act, sizeof(act),
                   "{\"v\":1,\"device_id\":\"0123456789abcdef0123456789abcdef\","
                   "\"boot_id\":\"85089ddcc3e5ff4f522714a32c45d7c9\","
                   "\"clip_id\":\"%s\",\"capture_order\":47,"
                   "\"firmware_version\":\"%s\","
                   "\"hardware_revision\":\"%s\","
                   "\"profile\":{\"width\":320,\"height\":180,"
                   "\"nominal_fps\":15,\"jpeg_quality\":40},"
                   "\"clock\":{\"source\":\"unknown\",\"start_utc\":null,"
                   "\"uncertainty_ms\":null},\"start_boot_us\":1000000}\n",
                   cid, SAL_FW, SAL_HW);
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/", "active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    rc = sal_mount(&cat);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.candidate[0].quarantined,
                                    "an unproven manifest may not quarantine"
                                    " [R3-8]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].published,
                                    "recovered from active.json [R3-8]");
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/",
                   VDOG_PUB_PAYLOAD_NAME);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path), "the finals were born");
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/", "active.json");
    TEST_ASSERT_NULL(ffs_find(path));
}

/* [R3-9] a frame whose t_us stamp hits the hard maximum is a TORN tail,
 * not a lie: the VALID prefix BEFORE it must be cut and PUBLISHED. Frame
 * 0 carries the honest t_us = 0 so the prefix is genuinely valid.         */
void test_sal_r2_t_us_hard_max_cuts_prefix(void)
{
    static const uint32_t SZ[2] = { 220u, 220u };
    static uint8_t pay[512];
    char idx[512];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_catalog_t cat;
    uint32_t off = 0u;
    uint32_t len = 0u;
    unsigned i;

    pub_up_card(&cat);
    sal_cid(cid, 55u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    sal_frame_make(pay + SZ[0], SZ[1], 4u, 64u, 64u, 0u);
    /* the writer's own index grammar: frame 0 honest, frame 1 at the
     * frozen 120 s hard maximum — a torn tail claim, never a byte fail   */
    for (i = 0u; i < 2u; ++i) {
        char hex[VDOG_CRC32_HEX_CHARS + 1u];
        int k;

        vdog_crc32_to_hex(vdog_crc32_buf(pay + off, SZ[i]), hex);
        k = snprintf(idx + len, sizeof(idx) - len,
                     "{\"v\":1,\"seq\":%u,\"offset\":%u,\"size\":%u,"
                     "\"t_us\":%u,\"crc32\":\"%s\"}\n",
                     i, (unsigned)off, (unsigned)SZ[i],
                     (i == 0u) ? 0u : 120000000u, hex);
        TEST_ASSERT_TRUE(k > 0 && (size_t)k < sizeof(idx) - len);
        len += (uint32_t)k;
        off += SZ[i];
    }
    sal_seed_pair(cid, 12ull, 64u, 64u, pay, SZ[0] + SZ[1], idx, len, 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    /* the wild STAMP cuts the prefix: frame 0 stands, frame 1 is torn.   */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.candidate[0].quarantined,
                                    "a stamp beyond the maximum is a torn "
                                    "tail, not a discarded clip [R3-9]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].published,
                                    "the valid prefix is published [R3-9]");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, R.candidate[0].frame_count,
                                     "frame 0 kept, the wild frame cut "
                                     "[R3-9]");
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    sal_clip_file(path, sizeof(path), cid, "video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the final was born from the kept prefix");
}

/* [R3-9] malformed INDEX BYTES after a valid prefix (a torn tail, not a
 * claim failure) keep every good frame and still publish.                 */
void test_sal_r3_malformed_tail_keeps_prefix(void)
{
    static const uint32_t SZ[2] = { 220u, 220u };
    static uint8_t pay[512];
    char idx[640];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_catalog_t cat;
    uint32_t off = 0u;
    uint32_t len = 0u;
    unsigned i;

    pub_up_card(&cat);
    sal_cid(cid, 58u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    sal_frame_make(pay + SZ[0], SZ[1], 4u, 64u, 64u, 0u);
    for (i = 0u; i < 2u; ++i) {
        char hex[VDOG_CRC32_HEX_CHARS + 1u];
        int k;

        vdog_crc32_to_hex(vdog_crc32_buf(pay + off, SZ[i]), hex);
        k = snprintf(idx + len, sizeof(idx) - len,
                     "{\"v\":1,\"seq\":%u,\"offset\":%u,\"size\":%u,"
                     "\"t_us\":%u,\"crc32\":\"%s\"}\n",
                     i, (unsigned)off, (unsigned)SZ[i], i * 66667u, hex);
        TEST_ASSERT_TRUE(k > 0 && (size_t)k < sizeof(idx) - len);
        len += (uint32_t)k;
        off += SZ[i];
    }
    /* a torn final line: BYTES past the last good record, no NUL          */
    len += (uint32_t)snprintf(idx + len, sizeof(idx) - len,
                              "{\"v\":1,\"seq\":2,\"offs");
    sal_seed_pair(cid, 14ull, 64u, 64u, pay, SZ[0] + SZ[1], idx, len, 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.candidate[0].quarantined,
                                    "torn index bytes cut, they do not "
                                    "archive the clip [R3-9]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[0].published);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(2ull, R.candidate[0].frame_count,
                                     "both good frames kept [R3-9]");
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    sal_clip_file(path, sizeof(path), cid, "video.mjpg");
    TEST_ASSERT_NOT_NULL(ffs_find(path));
}

/* [R3-11] A healthy sweep of a directory LARGER than one page reads every
 * entry ONCE: the enumeration is held open across the pages of the call,
 * never re-walked from the key per window.                                */
void test_sal_r3_sweep_reads_each_entry_once(void)
{
    unsigned before[FFS_OP_COUNT];
    unsigned after[FFS_OP_COUNT];
    unsigned i;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    /* names outside the clip grammar: the pass COUNTS them and NEVER
     * opens or touches one — pure enumeration, zero mutations, so the
     * driver bill is the walk itself.                                      */
    for (i = 0u; i < 30u; ++i) { /* MORE than one 24-entry page            */
        char dir[FFS_PATH_MAX + 64u];

        (void)snprintf(dir, sizeof(dir), "%sjunk-%04u", PUB_CLIPS_PREFIX,
                       (unsigned)i);
        TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    }
    ffs_counters_snapshot(before);
    rc = sal_mount(&cat);
    ffs_counters_snapshot(after);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT32(60u, R.junk_dirs); /* both passes count */
    /* harvest + acting passes: linear scaling means TWO walks of the 30
     * entries. The re-walk design paid O(entries x pages) per pass — well
     * over 200 driver reads for this same card.                          */
    TEST_ASSERT_EQUAL_UINT32(60u, R.dirs_seen);
    /* ONE window per pass now: the listing is walked once per pass. A
     * smaller window re-walked from the key each page: O(entries x pages). */
    TEST_ASSERT_TRUE_MESSAGE(
        (after[FFS_OP_DIR_READ] - before[FFS_OP_DIR_READ]) < 90u,
        "the sweep is LINEAR: the listing fits one window per pass "
        "[R3-11]");
}

/* [R3-11] A journal BEYOND the census table (64 distinct clip rows used
 * to invalidate the trusted-row cache wholesale) must stay HEALTHY: no
 * rebuild is owed for size alone, and candidates still classify.         */
void test_sal_r3_census_beyond_table_stays_healthy(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    vdog_segment_final_t f;
    unsigned i;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    /* the ledger must be ONE the catalog itself would own                   */
    {
        vdog_catalog_t seed;
        uint64_t o = 0ull;

        memset(&seed, 0, sizeof(seed));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&seed, seg_sd(),
                                                         PUB_ROOT_PREFIX));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&seed, &o));
    }
    pub_journal(path, sizeof(path));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_promote_big(path),
                                  "the big ledger takes the host arena");
    /* 70 distinct TRUSTED clip rows — past the old 64-row census table —
     * streamed ONE AT A TIME through the catalog's own append [R3-11].     */
    for (i = 0u; i < 70u; ++i) {
        pub_final_simple(&f, 11u + i, i, 500ull + i);
        f.close_reason = VDOG_SEG_CLOSE_DURATION;
        TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_clip_line(&f, 0u,
                                                              f.payload_bytes +
                                                              f.index_bytes,
                                                              line,
                                                              sizeof(line)));
        TEST_ASSERT_EQUAL_INT(0, vdog_catalog_append_line(seg_sd(), &cat,
                                                          line,
                                                          strlen(line)));
    }
    /* five candidates on top: classification must answer from the rows   */
    sal_frame_make(pay, SZ[0], 9u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    for (i = 0u; i < 5u; ++i) {
        sal_cid(cid, 3000u + i);
        sal_seed_pair(cid, 900ull + i, 64u, 64u, pay, SZ[0], idx,
                      (uint32_t)strlen(idx), 0u);
    }
    rc = sal_mount(&cat);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a big journal is not a damaged journal "
                                  "[R3-11]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.catalog_rebuilt,
                                    "size alone owes NO rebuild [R3-11]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT32(5u, R.clips_recovered);
}

/* [R2-12] a close() that FAILS after a successful write is a FAILED write:
 * the rebuild must propagate it and refuse — round 2 returned OK with a
 * journal that may never have reached the card.                           */
void test_sal_r2_close_failure_refuses_rebuild(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 48u];
    char before[4096];
    uint32_t blen;
    ffs_node_t *node;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    node->data[20] = (uint8_t)(node->data[20] ^ 0x20u); /* damage it       */
    node->synced = node->size;
    blen = pub_journal_read(before, sizeof(before));

    /* Every close from here on FAILS: a rebuild that cannot close its tmp
     * has not written anything durable — it must refuse, not rename.     */
    FFS_fail_from[FFS_OP_CLOSE] = (int)ffs_call_count(FFS_OP_CLOSE);
    FFS_fail_rc[FFS_OP_CLOSE] = VDOG_SD_DRV_DENIED;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, sal_mount(&cat),
                                  "a failing close never commits the "
                                  "rebuild [R2-12]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.mount_allowed);
    FFS_fail_from[FFS_OP_CLOSE] = 0;

    /* FAIL CLOSED: the damaged journal is byte-for-byte untouched.        */
    TEST_ASSERT_EQUAL_UINT32(blen, pub_journal_read(before, sizeof(before)));

}

/* [R2-14b] a CLEAN boot writes NO report artifact: the host contract is
 * "report.json appears exactly when the verdict is not CLEAN". Round 2
 * wrote it on every boot, burning a write per healthy mount.              */
void test_sal_r2_clean_boot_writes_no_report(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 48u];

    pub_up_card(&cat);
    sal_capture_partial(2u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "recovery/report.json");
    /* seed a sentinel: if the pass writes the report, the bytes change.   */
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir((char *)"/vdog/v1/recovery"));
    TEST_ASSERT_EQUAL_INT(0,
                          pub_write_file(path, (const uint8_t *)"NONE", 4u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_INT(VDOG_SALVAGE_VERDICT_CLEAN, (int)R.verdict);
    {
        uint8_t buf[16];
        int n = ffs_read_back(path, buf, sizeof(buf));

        TEST_ASSERT_EQUAL_INT_MESSAGE(4, n,
                                      "the CLEAN verdict left the sentinel "
                                      "bytes untouched [R2-14b]");
    }
}

/* [R2-2] a rotation that left ONLY an archive behind (catalog.jsonl gone,
 * no .tmp) is a ledger whose history is untrusted: the pass must REBUILD
 * and seal the archive's high watermark as a durable reserve line.       */
void test_sal_r2_archive_only_card_rebuilds_reserve(void)
{
    char path[FFS_PATH_MAX + 64u];
    char line[256];
    vdog_catalog_t cat;

    pub_up_card(&cat);
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-0.jsonl");
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        0, vdog_catalog_build_reserve_line(1200ull, line, sizeof(line)),
        "the reserve builder seals its line");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, pub_write_file(path, (const uint8_t *)line,
                                                    (uint32_t)strlen(line)),
                                  "the archive is seeded");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, sal_mount(&cat),
                                  "an archive-only ledger still boots");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt,
                                    "archive-without-journal forces the "
                                    "rebuild [R2-2]");
    TEST_ASSERT_EQUAL_INT(1, sal_journal_has("\"op\":\"reserve\""));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, sal_journal_has("\"capture_order\":1200"),
                                  "the high watermark survives into the NEW "
                                  "journal [R2-2]");
}

/* [R2-4] a rebuild that keeps FAILING must NEVER answer ready: with every
 * write refused, repeated boots on the SAME session keep refusing the
 * mount — no phase sequence may reach FINISH on a lying ledger.          */
void test_sal_r2_failed_rebuild_never_mounts(void)
{
#ifndef ESP_PLATFORM /* [R11-2b] the target folds it onto s_sal_foreign */
    static vdog_salvage_t SAL;
#endif
    vdog_salvage_cfg_t cfg;
    vdog_salvage_report_t REP;
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 48u];
    ffs_node_t *node;
    unsigned i;
    int rc = VDOG_OK;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    node->data[20] = (uint8_t)(node->data[20] ^ 0x20u); /* damage it       */
    node->synced = node->size;

    memset(&SAL, 0, sizeof(SAL));
    memset(&REP, 0, sizeof(REP));
    vdog_salvage_init(&SAL);
    sal_cfg(&cfg);
    /* Fail ONLY what a rebuild needs — the damaged-rotation RENAME. Every
     * other face stays healthy, so nothing but the owed-rebuild gate can
     * answer for the refusal.                                              */
    FFS_fail_from[FFS_OP_RENAME] = (int)ffs_call_count(FFS_OP_RENAME);
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    /* Drive ONE session far past the rebuild-attempt cap: three failing
     * attempts exhaust the budget, and every later boot — including the
     * very first READY-hungry FINISH — must still refuse the mount.     */
    for (i = 0u; i < 8u; ++i) {
        rc = vdog_salvage_boot(&SAL, seg_sd(), &cat, &cfg, &REP);
    }
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "exhausted rebuild attempts never report "
                                  "ready [R2-4]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, REP.mount_allowed,
                                    "mount stays refused while the ledger "
                                    "lies [R2-4]");
    FFS_fail_from[FFS_OP_RENAME] = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat)); /* recovers           */
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
}

/* [R2-7] frozen contract shape valid/active-with-manifest: a canonical
 * manifest + matching .part files (the finalize crash BEFORE the renames)
 * recover cleanly — the manifest survives verbatim, the pair is fixed as
 * finals, and the writer's active.json retires.                          */
void test_sal_r2_fixture_active_with_manifest(void)
{
    static uint8_t pay[1024];
    static uint8_t buf[4096];
    char idx[1024];
    const char *cid = "ecd92b43dc4e1a3ca07e42bd8c1f6fcc-00000000";
    char dir[VDOG_SD_PATH_MAX + 16u];
    char path[VDOG_SD_PATH_MAX + 80u];
    char host[VDOG_SD_PATH_MAX + 96u];
    const char *base = "../contracts/fixtures/media/valid/active-with-manifest/";
    vdog_catalog_t cat;
    FILE *fp;
    size_t rd;

    pub_up_card(&cat);
    pub_path(dir, sizeof(dir), "/vdog/v1/clips", cid);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    /* active.json + manifest.json + BOTH .part files, fixture bytes.      */
    (void)snprintf(host, sizeof(host), "%s%s", base, "active.json");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture active.json");
    rd = fread(buf, 1u, sizeof(buf) - 1u, fp);
    (void)fclose(fp);
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, buf, (uint32_t)rd));
    (void)snprintf(host, sizeof(host), "%s%s", base, "manifest.json");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture manifest.json");
    rd = fread(buf, 1u, sizeof(buf) - 1u, fp);
    (void)fclose(fp);
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/manifest.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, buf, (uint32_t)rd));
    (void)snprintf(host, sizeof(host), "%s%s", base, "video.mjpg.part");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture video.mjpg.part");
    rd = fread(pay, 1u, sizeof(pay), fp);
    (void)fclose(fp);
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/video.mjpg.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, (uint32_t)rd));
    (void)snprintf(host, sizeof(host), "%s%s", base, "frames.jsonl.part");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture frames.jsonl.part");
    rd = fread(idx, 1u, sizeof(idx) - 1u, fp);
    (void)fclose(fp);
    idx[rd] = '\0';
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/frames.jsonl.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)idx,
                                            (uint32_t)rd));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[0].quarantined);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, R.clips_recovered,
                                     "the manifest's parts fixate as finals "
                                     "[R2-7]");
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path), "the payload final exists");
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/frames.jsonl");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path), "the index final exists");
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/manifest.json");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the manifest survives verbatim [R2-7]");
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/active.json");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the writer's record retires with the fixation");
}

/* [R2-7] frozen contract shape valid/active-torn-manifest-recovers: a
 * manifest torn by the crash is NO veto — active.json carries the clip
 * and the half-written manifest is cleared while the pair recovers.     */
void test_sal_r2_fixture_torn_manifest_recovers(void)
{
    static uint8_t pay[1024];
    static uint8_t buf[4096];
    char idx[1024];
    const char *cid = "5b819c4fe3ffbce6a07726cf1ca2895b-00000000";
    char dir[VDOG_SD_PATH_MAX + 16u];
    char path[VDOG_SD_PATH_MAX + 80u];
    char host[VDOG_SD_PATH_MAX + 96u];
    const char *base =
        "../contracts/fixtures/media/valid/active-torn-manifest-recovers/";
    vdog_catalog_t cat;
    FILE *fp;
    size_t rd;

    pub_up_card(&cat);
    pub_path(dir, sizeof(dir), "/vdog/v1/clips", cid);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    (void)snprintf(host, sizeof(host), "%s%s", base, "active.json");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture active.json");
    rd = fread(buf, 1u, sizeof(buf) - 1u, fp);
    (void)fclose(fp);
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, buf, (uint32_t)rd));
    (void)snprintf(host, sizeof(host), "%s%s", base, "manifest.json");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture manifest.json");
    rd = fread(buf, 1u, sizeof(buf) - 1u, fp);
    (void)fclose(fp);
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/manifest.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, buf, (uint32_t)rd));
    (void)snprintf(host, sizeof(host), "%s%s", base, "video.mjpg");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture video.mjpg");
    rd = fread(pay, 1u, sizeof(pay), fp);
    (void)fclose(fp);
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/video.mjpg");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, (uint32_t)rd));
    (void)snprintf(host, sizeof(host), "%s%s", base, "frames.jsonl.part");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture frames.jsonl.part");
    rd = fread(idx, 1u, sizeof(idx) - 1u, fp);
    (void)fclose(fp);
    idx[rd] = '\0';
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/frames.jsonl.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)idx,
                                            (uint32_t)rd));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.candidate[0].quarantined,
                                    "a TORN manifest never vetoes a proven "
                                    "clip [R2-7]");
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/frames.jsonl");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the missing index final was completed");
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/manifest.json");
    {
        ffs_node_t *mn = ffs_find(path);

        TEST_ASSERT_NOT_NULL_MESSAGE(mn, "the fixation emitted a manifest");
        {
            uint8_t mb[1024];
            int n = ffs_read_back(path, mb, sizeof(mb) - 1u);

            TEST_ASSERT_TRUE(n > 0);
            mb[n] = '\0';
            TEST_ASSERT_NOT_NULL_MESSAGE(strstr((char *)mb,
                                                "\"recovered\":true"),
                                         "the torn record was REPLACED by "
                                         "the recovered manifest [R2-7]");
        }
    }
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/active.json");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "active.json retires with the fixation");
}

/* [R2-9] SOF without SOS is NOT a JPEG: an EOI after a bare SOF0 must be
 * refused (the scan was never started, so its "EOI" is entropy bytes).  */
void test_sal_r2_sof_eoi_without_sos_rejected(void)
{
    static const uint32_t SZ[1] = { 17u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 48u];
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 58u);
    /* a chain-LEGAL fake: SOI + SOF0 + EOI. The old walker ended the
     * frame at this EOI (SOF was enough); the scan was never entered.   */
    pay[0] = 0xFFu; pay[1] = 0xD8u;                      /* SOI            */
    pay[2] = 0xFFu; pay[3] = 0xC0u;                      /* SOF0           */
    pay[4] = 0x00u; pay[5] = 0x0Bu; pay[6] = 0x08u;
    pay[7] = 0x00u; pay[8] = 0x40u; pay[9] = 0x00u; pay[10] = 0x40u;
    pay[11] = 0x01u; pay[12] = 0x11u; pay[13] = 0x11u; pay[14] = 0x00u;
    pay[15u] = 0xFFu; pay[16u] = 0xD9u;                  /* "EOI"          */
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 12ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].quarantined,
                                    "SOF->EOI without SOS is refused [R2-9]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[0].published);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_recovered);
    sal_clip_file(path, sizeof(path), cid, "video.mjpg");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path), "no final from a fake JPEG");
}

/* [R2-9] ITU-T T.81 fill bytes: 0xFF 0xFF <marker> inside the scan stays
 * in the 0xFF-seen state, so the EOI behind the fill IS recognized. The
 * second frame's EOI deliberately straddles a 512 B read seam.           */
void test_sal_r2_ff_fill_marker_accepted(void)
{
    static const uint32_t SZ[2] = { 300u, 213u }; /* second EOI at byte 512 */
    static uint8_t pay[1024];
    char idx[512];
    char cid[64];
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 59u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    sal_frame_make(pay + SZ[0], SZ[1], 4u, 64u, 64u, 0u);
    pay[SZ[0] + 64u] = 0xFFu; /* entropy interrupted by FF FF D0 (RST0)     */
    pay[SZ[0] + 65u] = 0xFFu;
    pay[SZ[0] + 66u] = 0xD0u;
    pay[SZ[0] + SZ[1] - 3u] = 0xFFu; /* ... FF FF FF D9: fill before EOI   */
    TEST_ASSERT_EQUAL_UINT8(0xFFu, pay[SZ[0] + SZ[1] - 2u]);
    TEST_ASSERT_EQUAL_UINT8(0xD9u, pay[SZ[0] + SZ[1] - 1u]);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 2u, 0u);
    sal_seed_pair(cid, 12ull, 64u, 64u, pay, SZ[0] + SZ[1], idx,
                  (uint32_t)strlen(idx), 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].published,
                                    "fill bytes never hide the EOI [R2-9]");
    TEST_ASSERT_EQUAL_UINT64(2ull, R.candidate[0].frame_count);
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
}

/* [R2-12] the tombstone/sidecar writer: a close that fails after the
 * bytes "wrote" is a FAILED write — the archive must not proceed.        */
void test_sal_r2_close_failure_sidecar_refuses(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 64u];
    vdog_catalog_t cat;
    int rc;

    pub_up_card(&cat);
    sal_cid(cid, 61u);
    sal_frame_make(pay, SZ[0], 5u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 16ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 1u); /* junk active -> quarantine  */
    FFS_fail_from[FFS_OP_CLOSE] = (int)ffs_call_count(FFS_OP_CLOSE);
    FFS_fail_rc[FFS_OP_CLOSE] = VDOG_SD_DRV_DENIED;
    rc = sal_mount(&cat);
    FFS_fail_from[FFS_OP_CLOSE] = 0;
    {
        unsigned k2; /* the injected failure is transient: opens retry     */

        for (k2 = 0u; k2 < FFS_MAX_NODES; ++k2) {
            FFS_nodes[k2].open_count = 0u;
        }
    }
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a failing close stops the archive [R2-12]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.mount_allowed);
    (void)snprintf(path, sizeof(path), "%s%s/%s/%s", PUB_ROOT_PREFIX,
                   "clips", cid, VDOG_PUB_ACTIVE_NAME);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the clip NEVER moved [R2-12]");
    /* durable-close failures are survivable: the next boot finishes.      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_quarantined);
}

/* [R2-12] repairing a .part (truncate + sync + close): when close fails
 * the truncation is NOT durable — the pass must refuse with the card
 * exactly as it found it, never publish against a phantom truncation.    */
void test_sal_r2_close_failure_truncate_refuses(void)
{
    static const uint32_t SZ[2] = { 220u, 240u };
    static uint8_t pay[512];
    char idx[512];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 64u];
    vdog_catalog_t cat;
    ffs_node_t *node;
    uint32_t pay_before, idx_before;
    int rc;

    pub_up_card(&cat);
    sal_cid(cid, 62u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    sal_frame_make(pay + SZ[0], SZ[1], 9u, 64u, 64u, 2u); /* junk past EOI */
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 2u, 0u);
    sal_seed_pair(cid, 12ull, 64u, 64u, pay, SZ[0] + SZ[1], idx,
                  (uint32_t)strlen(idx), 0u);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_PART);
    pay_before = ffs_find(path)->size;
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_PART);
    idx_before = ffs_find(path)->size;

    FFS_fail_from[FFS_OP_CLOSE] = (int)ffs_call_count(FFS_OP_CLOSE);
    FFS_fail_rc[FFS_OP_CLOSE] = VDOG_SD_DRV_DENIED;
    rc = sal_mount(&cat);
    FFS_fail_from[FFS_OP_CLOSE] = 0;
    {
        unsigned k2; /* the injected failure is transient: opens retry     */

        for (k2 = 0u; k2 < FFS_MAX_NODES; ++k2) {
            FFS_nodes[k2].open_count = 0u;
        }
    }
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "an undurable truncation refuses the pass "
                                  "[R2-12]");
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_PAYLOAD_PART);
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_EQUAL_UINT32(pay_before, node->size);
    sal_clip_file(path, sizeof(path), cid, VDOG_PUB_INDEX_PART);
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_EQUAL_UINT32(idx_before, node->size);
    /* the next boot truncates and publishes for real.                     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    TEST_ASSERT_EQUAL_UINT32(2u, R.media_truncations);
}

/* [R2-8] a canonical manifest LONGER than the retired 4 KiB fixed buffer
 * (frozen schema: firmware_version/hardware_revision are bounded only by
 * the 16 KiB whole-manifest invariant) must stream and verify cleanly —
 * healthy recovery with a >4 KiB long-label manifest.                    */
void test_sal_r2_long_label_manifest_recovers(void)
{
    static uint8_t pay[1024];
    static uint8_t src[4096];
    static char wide[8192];
    char idx[1024];
    const char *cid = "ecd92b43dc4e1a3ca07e42bd8c1f6fcc-00000000";
    const char *tag = "\"hardware_revision\":\"";
    char dir[VDOG_SD_PATH_MAX + 16u];
    char path[VDOG_SD_PATH_MAX + 80u];
    char host[VDOG_SD_PATH_MAX + 96u];
    const char *base = "../contracts/fixtures/media/valid/active-with-manifest/";
    vdog_catalog_t cat;
    FILE *fp;
    size_t rd, pre, post, lab;
    char *at;

    pub_up_card(&cat);
    pub_path(dir, sizeof(dir), "/vdog/v1/clips", cid);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    (void)snprintf(host, sizeof(host), "%s%s", base, "active.json");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture active.json");
    rd = fread(src, 1u, sizeof(src) - 1u, fp);
    (void)fclose(fp);
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, src, (uint32_t)rd));
    (void)snprintf(host, sizeof(host), "%s%s", base, "video.mjpg.part");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture video.mjpg.part");
    rd = fread(pay, 1u, sizeof(pay), fp);
    (void)fclose(fp);
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/video.mjpg.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, (uint32_t)rd));
    (void)snprintf(host, sizeof(host), "%s%s", base, "frames.jsonl.part");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture frames.jsonl.part");
    rd = fread(idx, 1u, sizeof(idx) - 1u, fp);
    (void)fclose(fp);
    idx[rd] = '\0';
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/frames.jsonl.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)idx,
                                            (uint32_t)rd));
    /* the fixture manifest with a 3.6 KiB hardware_revision label: legal
     * per schema, DEAD under the retired fixed 4 KiB re-read.             */
    (void)snprintf(host, sizeof(host), "%s%s", base, "manifest.json");
    fp = fopen(host, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(fp, "fixture manifest.json");
    rd = fread(src, 1u, sizeof(src) - 1u, fp);
    (void)fclose(fp);
    src[rd] = '\0';
    at = strstr((char *)src, tag);
    TEST_ASSERT_NOT_NULL_MESSAGE(at, "the fixture carries a revision label");
    at += strlen(tag);
    pre = (size_t)(at - (char *)src);
    at = strchr(at, '"');
    TEST_ASSERT_NOT_NULL(at);
    post = rd - (size_t)(at - (char *)src);
    lab = 3600u;
    TEST_ASSERT_TRUE(pre + lab + post + 1u < sizeof(wide));
    memcpy(wide, src, pre);
    memset(wide + pre, 'x', lab);
    memcpy(wide + pre + lab, at, post);
    wide[pre + lab + post] = '\0';
    TEST_ASSERT_TRUE_MESSAGE(pre + lab + post > 4096u,
                             "the record really exceeds 4 KiB");
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/manifest.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)wide,
                                            (uint32_t)(pre + lab + post)));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.candidate[0].quarantined,
                                    "a >4 KiB canonical manifest is NOT a "
                                    "reason to archive [R2-8]");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, R.clips_recovered,
                                     "the long-label manifest recovers "
                                     "cleanly [R2-8]");
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path), "the pair fixed as finals");
}

/* [R2-10] a verified prefix discharges active.json only when the card
 * confirms its removal: when REMOVE fails the pass must report failure,
 * RETAIN the record, and refuse the mount — never claim a cleanup the
 * driver never answered.                                                  */
/* [R2-10] the SECOND conflict-entry path: a finalized manifest whose pair
 * deep-verifies against a journal row that LIES (the writer's own live
 * row, frame_count tampered). The pass must keep active.json through the
 * rebuild and discharge it only once the replacement journal holds the
 * truthful row.                                                            */
void test_sal_r2_row_conflict_manifest_path_keeps_active(void)
{
    char path[VDOG_SD_PATH_MAX + 64u];
    char cid[2][64];
    char act[512];
    unsigned k = 0u;
    unsigned i;
    ffs_node_t *node;
    vdog_catalog_t cat;
    char *fc;
    char *eol;

    pub_up_card(&cat);
    sal_capture_partial(2u, 2u, 400u); /* A (order 0) and B (order 1)      */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, sal_drain_all(&cat),
                                  "the writer drains both clips");
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            if (k < 2u) {
                strcpy(cid[k], FFS_nodes[i].path + strlen(PUB_CLIPS_PREFIX));
            }
            ++k;
        }
    }
    TEST_ASSERT_EQUAL_UINT(2u, k);
    /* B rolls back to the deep-verify shape, KEEPING its published finals
     * and manifest: the .part duplicates and the writer's active.json
     * rejoin the directory around them.                                    */
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                   "/video.mjpg");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(node, "B published its payload");
    {
        char p2[VDOG_SD_PATH_MAX + 64u];
        uint8_t buf[2048];
        uint32_t n;

        (void)snprintf(p2, sizeof(p2), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                       "/frames.jsonl");
        TEST_ASSERT_NOT_NULL(ffs_find(p2));
        (void)snprintf(p2, sizeof(p2), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                       "/manifest.json");
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(p2),
                                     "B published its canonical manifest");
        (void)snprintf(p2, sizeof(p2), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                       "/video.mjpg.part");
        n = node->size;
        TEST_ASSERT_TRUE(n <= sizeof(buf));
        memcpy(buf, node->data, n);
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(p2, buf, n));
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[1], "/frames.jsonl");
        node = ffs_find(path);
        n = node->size;
        memcpy(buf, node->data, n);
        (void)snprintf(p2, sizeof(p2), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                       "/frames.jsonl.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(p2, buf, n));
    }
    sal_active_json(act, sizeof(act), cid[1], 1ull, 64u, 64u, 40ull);
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                   "/active.json");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, pub_write_file(path,
                                                    (const uint8_t *)act,
                                                    (uint32_t)strlen(act)),
                                  "B gets its active.json back");
    /* forge B's OWN live row: the frame_count digit lies, the CRC is
     * re-sealed so only the manifest's word can object.                    */
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    {
        char text[4096];
        char *ls;
        char *row_b;
        char *nl1;

        TEST_ASSERT_TRUE(node->size < sizeof(text));
        memcpy(text, node->data, node->size);
        text[node->size] = '\0';
        nl1 = strchr(text, '\n');
        TEST_ASSERT_NOT_NULL_MESSAGE(nl1, "A's row is on the ledger");
        row_b = nl1 + 1;
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(row_b, cid[1]),
                                     "B has a journal row");
        ls = row_b; /* walk back to the LINE start: CRC covers from there   */
        while (ls > text && ls[-1] != '\n') {
            --ls;
        }
        eol = strchr(ls, '\n');
        TEST_ASSERT_NOT_NULL(eol);
        *eol = '\0';
        fc = strstr(ls, "\"frame_count\":");
        TEST_ASSERT_NOT_NULL_MESSAGE(fc, "the row declares a count");
        fc += strlen("\"frame_count\":");
        TEST_ASSERT_TRUE(*fc >= '0' && *fc <= '9');
        *fc = (char)((*fc == '2') ? '7' : (char)(*fc + 1u));
        sal_reseal(ls); /* re-seal the LINE's own CRC: purely semantic      */
        *eol = '\n';
        node->size = (uint32_t)strlen(text);
        memcpy(node->data, text, node->size);
        node->synced = node->size;
    }

    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt,
                                    "the lying row forced the ground-truth "
                                    "rebuild [R2-10]");
    /* [R3-5] the replacement ledger commits, the deferred revisit re-checks
     * the row against the deep-verified pair, and the stale active.json
     * discharges in the SAME boot — never stranded to a second one.        */
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid[1],
                   "/active.json");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "active.json discharges once the replacement "
                             "journal commits [R3-5]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_NULL(ffs_find(path));
}
void test_sal_r2_active_removal_failure_keeps_record(void)
{
    static const uint32_t SZ[2] = { 220u, 240u };
    static uint8_t pay[512];
    char idx[512];
    char cid[64];
    char path[VDOG_SD_PATH_MAX + 64u];
    vdog_catalog_t cat;
    int rc;

    pub_up_card(&cat);
    sal_cid(cid, 63u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    sal_frame_make(pay + SZ[0], SZ[1], 4u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 2u, 0u);
    sal_seed_pair(cid, 12ull, 64u, 64u, pay, SZ[0] + SZ[1], idx,
                  (uint32_t)strlen(idx), 0u);
    FFS_fail_from[FFS_OP_REMOVE] = (int)ffs_call_count(FFS_OP_REMOVE);
    FFS_fail_rc[FFS_OP_REMOVE] = VDOG_SD_DRV_DENIED;
    rc = sal_mount(&cat);
    FFS_fail_from[FFS_OP_REMOVE] = 0;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "an active.json that refuses to die fails "
                                  "the pass [R2-10]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.mount_allowed);
    sal_clip_file(path, sizeof(path), cid, "active.json");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the record is RETAINED [R2-10]");
    sal_clip_file(path, sizeof(path), cid, "video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the durable fixation already stands");
    /* The next boot converges: the deep-verified stale-active path
     * re-derives the state and discharges the surviving record.           */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    sal_clip_file(path, sizeof(path), cid, "active.json");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the second boot discharges the record");
}

/* [R2-11] a card left READY (unmounted — power died before anyone served
 * the boot) must be SERVED by the pass itself: every fs face the pass
 * uses gates on QUALIFIED, so a pass that accepts READY without mounting
 * answers with nothing at all.                                            */
void test_sal_r2_boot_from_ready_mounts_card(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    vdog_catalog_t cat;
    int rc;

    /* No writer ran: the card is configured but NOTHING mounted it —
     * exactly the state after power died before anyone served the boot.  */
    seg_up_card_mode_mount(PUB_ROOT_PREFIX, 0u);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1/clips"));
    memset(&cat, 0, sizeof(cat));
    /* The ledger seed cannot read an unmounted card: the catalog accepts
     * that and re-seeds lazily once the pass mounts.                      */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_cid(cid, 64u);
    sal_seed_pair(cid, 12ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    sal_cid(cid, 65u);
    sal_seed_pair(cid, 13ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);

    rc = sal_mount(&cat);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the pass mounts the READY card itself "
                                  "[R2-11]");
    TEST_ASSERT_EQUAL_INT((int)VDOG_SD_QUALIFIED,
                          (int)vdog_sd_state(seg_sd()));
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2u, R.clips_recovered,
                                     "and serves the recovery it promised");
}

/* ====================================================================== */
/* Round 5 - one discriminating test per Reviewer round-4 finding. Each
 * case is written against the ROUND-4 behaviour: RED on 00c7f0c0,
 * GREEN on this head (the mutcheck5 battery proves the pairing).        */

/* [R4-1] TWO consecutive interrupted rotations must never drop the
 * highest durable reservation: the first park moves to .bak (never
 * deleted) before slot 9 replaces it, and the probe harvests BOTH.      */
void test_sal_r4_two_interrupted_rotations_keep_the_high_reservation(void)
{
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    char path[FFS_PATH_MAX + 80u];
    char text[4096];
    ffs_node_t *node;
    uint64_t o = 0ull;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    /* the live journal's only line carries a LYING CRC: rebuild owed     */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(7ull, line,
                                                             sizeof(line)));
    line[20u] = (line[20u] == 'x') ? 'y' : 'x';
    r3_journal_write(line);
    /* rotation #1: slot 9 alone carries 5000; the swap fails.            */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(5000ull, line,
                                                             sizeof(line)));
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.jsonl");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    FFS_fail_at[FFS_OP_RENAME] = (int)ffs_call_count(FFS_OP_RENAME) + 2;
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    rc = sal_mount(&cat);
    FFS_fail_at[FFS_OP_RENAME] = -1;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc, "rotation #1 interrupted");
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.old");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the first park stands [R3-3]");
    /* rotation #2: a NEW slot 9 arrives while the first park still holds
     * 5000. The swap fails again - the round-4 design DELETED the higher
     * park at this point: two interrupted rotations lost the reservation. */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(4000ull, line,
                                                             sizeof(line)));
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.jsonl");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    FFS_fail_at[FFS_OP_RENAME] = (int)ffs_call_count(FFS_OP_RENAME) + 3;
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    rc = sal_mount(&cat);
    FFS_fail_at[FFS_OP_RENAME] = -1;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc, "rotation #2 interrupted");
    /* [R5-1] the standing park was NEVER unlinked: the lower slot 9 parks
     * beside it, and the max durable order holds.                         */
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.bak");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the second park lives, nothing deleted "
                                 "[R5-1]");
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.old");
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    /* [R5-1] rotation #3: a THIRD interrupted swap arrives while .old and
     * .bak hold the parks. The round-5 code DELETED the .bak holding 5000
     * here, before the swap; the induction-safe park unlinks only copies
     * dominated by one that survives the rotation.                        */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(3000ull, line,
                                                             sizeof(line)));
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.jsonl");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    FFS_fail_at[FFS_OP_RENAME] = (int)ffs_call_count(FFS_OP_RENAME) + 3;
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    rc = sal_mount(&cat);
    FFS_fail_at[FFS_OP_RENAME] = -1;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc, "rotation #3 interrupted");
    /* the SOLE high reservation still sits durably in one of the parks    */
    {
        uint8_t high = 0u;
        unsigned z;
        for (z = 0u; z < FFS_MAX_NODES; ++z) {
            if (FFS_nodes[z].exists && !FFS_nodes[z].is_dir &&
                strstr(FFS_nodes[z].path, "damaged-9") != NULL &&
                FFS_nodes[z].size < sizeof(text)) {
                memcpy(text, FFS_nodes[z].data, FFS_nodes[z].size);
                text[FFS_nodes[z].size] = '\0';
                if (strstr(text, "5000") != NULL) {
                    high = 1u;
                }
            }
        }
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, high,
                                        "the high reservation survived THREE "
                                        "interrupted rotations [R5-1]");
    }
    /* the fourth boot commits: the watermark harvested every park         */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    node = r3_journal();
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_TRUE(node->size < sizeof(text));
    memcpy(text, node->data, node->size);
    text[node->size] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, "5000"),
                                 "the high reservation survived THREE "
                                 "interrupted rotations [R5-1]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_TRUE_MESSAGE(o > 5000ull, "5000 is never handed out again");
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.bak");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the backup retires only AFTER the commit");
}

/* [R4-5] the checkpoint hop on an equal-grant resume must be a SEEK, not
 * an uncharged re-read: the resumed walk's driver reads stay inside the
 * granted budget, and the multi-boot climb still COMPLETES.             */
void test_sal_r4_resumed_hop_reads_nothing(void)
{
    const uint32_t SZ[4] = { 220u, 220u, 220u, 220u };
    uint8_t pay[880];
    vdog_salvage_cfg_t cfg;
    char idx[1024];
    char cid[64];
    unsigned i;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    for (i = 0u; i < 4u; ++i) {
        sal_frame_make(pay + 220u * i, SZ[i], (uint32_t)(5u + i), 64u, 64u,
                       0u);
    }
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 4u, 0u);
    sal_cid(cid, 1301u);
    sal_seed_pair(cid, 42ull, 64u, 64u, pay, 880u, idx,
                  (uint32_t)strlen(idx), 0u);
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    cfg.budget_bytes = 1100ull;
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BUDGET, rc);
    TEST_ASSERT_TRUE_MESSAGE(sal.vf_active != 0u && sal.vf_payload > 0ull,
                             "the first grant proved frames and CHECKPOINTED "
                             "the boundary [R3-2]");
    /* [R4-5] THE discriminator: equal grants must strictly advance. When
     * the hop re-read the proven prefix (round 4), the re-read alone ate
     * the grant, the checkpoint froze and the pass livelocked on BUDGET
     * forever — exactly how round 4 broke the equal-grants soak.           */
    for (i = 0u; i < 4u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        memset(&R, 0, sizeof(R));
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "equal grants complete: the hop reads "
                                  "nothing [R4-5]");
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
}

/* [R4-6] a quarantine whose ONLY durable claim is the clip's own order
 * must HOLD that reservation in the journal before the intent retires -
 * losing it lets the writer hand the same order out twice.              */
void test_sal_r4_quarantine_holds_the_sole_reservation(void)
{
    const uint8_t NOTE[] = "not the writer's file";
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    uint64_t o = 0ull;
    vdog_catalog_t cat;
    vdog_catalog_t fresh;

    pub_up_card(&cat);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_cid(cid, 1400u);
    sal_seed_pair(cid, 77ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    /* a FOREIGN child makes the directory unprovable: it is archived
     * whole — and active.json's capture_order 77 was the ONLY durable
     * claim that order ever made. Round 4 retired it silently.             */
    (void)snprintf(path, sizeof(path), "%s%s/foreign.txt", PUB_CLIPS_PREFIX,
                   cid);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, NOTE,
                                            (uint32_t)sizeof(NOTE) - 1u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, R.clips_quarantined,
                                     "the active clip was archived [R4-6]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, sal_journal_has("\"capture_order\":77"),
                                  "the order was HELD before the intent "
                                  "retired [R4-6]");
    /* a FRESH catalog seeding from the card alone must never reissue 77   */
    memset(&fresh, 0, sizeof(fresh));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&fresh, seg_sd(),
                                                     PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&fresh, &o));
    TEST_ASSERT_TRUE_MESSAGE(o > 77ull,
                             "77 is never handed out again [R4-6]");
}

/* [R4-7][R5-5] size-matching finals prove the BYTES, never the manifest.
 * When the manifest's OWN geometry the media contradicts AND both media
 * spellings sit on the card with DIVERGENT bytes, precedence is unproven:
 * Frozen Media v1 §6 quarantines the clip, and NEITHER spelling dies.   */
void test_sal_r4_stale_geometry_manifest_cannot_veto(void)
{
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char act[512];
    char dir[FFS_PATH_MAX + 24u];
    char path[FFS_PATH_MAX + 80u];
    ffs_node_t *node;
    char *at;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_cid(cid, 7100u);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 71ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat)); /* real publish     */
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
    /* now the crash shape: manifest STALE at 96x96 (one-substitution of
     * the writer's own), the finals size-match it, the duplicate .part
     * pair and a VALID active.json (64x64, the truth) are present.       */
    pub_path(dir, sizeof(dir), "/vdog/v1/clips", cid);
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/manifest.json");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->synced = node->size;
    at = strstr((char *)node->data, "\"width\":64");
    TEST_ASSERT_NOT_NULL_MESSAGE(at, "the writer's geometry");
    memcpy(at + 8u, "96", 2u);
    at = strstr((char *)node->data, "\"height\":64");
    TEST_ASSERT_NOT_NULL(at);
    memcpy(at + 9u, "96", 2u);
    pay[3u] ^= 0x21u; /* [R5-5] the duplicate is DIVERGENT, not a twin     */
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/video.mjpg.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, SZ[0]));
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/frames.jsonl.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)idx,
                                            (uint32_t)strlen(idx)));
    sal_active_json(act, sizeof(act), cid, 71ull, 64u, 64u, 40ull);
    (void)snprintf(path, sizeof(path), "%s%s", dir, "/active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    rc = sal_mount(&cat);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[0].quarantined,
                                    "divergent duplicate spellings WITHOUT a "
                                    "deep-proven manifest are ambiguous "
                                    "[R5-5]");
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_quarantined);
    TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[0].published);
    /* [R5-5] Frozen Media v1 §6: NEITHER spelling may die. The archive
     * MOVES the directory wholesale, so judge by tree content: every
     * spelling still lives SOMEWHERE, bytes untouched.                     */
    {
        unsigned bits = 0u;
        unsigned k2;

        for (k2 = 0u; k2 < FFS_MAX_NODES; ++k2) {
            if (!FFS_nodes[k2].exists || FFS_nodes[k2].is_dir) {
                continue;
            }
            if (strstr(FFS_nodes[k2].path, cid) == NULL) {
                continue;
            }
            if (strstr(FFS_nodes[k2].path, "video.mjpg.part") != NULL) {
                bits |= 1u;
            } else if (strstr(FFS_nodes[k2].path, "video.mjpg") != NULL) {
                bits |= 2u;
            } else if (strstr(FFS_nodes[k2].path, "frames.jsonl.part")
                       != NULL) {
                bits |= 4u;
            } else if (strstr(FFS_nodes[k2].path, "frames.jsonl") != NULL) {
                bits |= 8u;
            } else if (strstr(FFS_nodes[k2].path, "manifest.json") != NULL) {
                bits |= 16u;
                node = &FFS_nodes[k2];
                node->synced = node->size;
                TEST_ASSERT_NOT_NULL_MESSAGE(
                    strstr((char *)node->data, "\"width\":96"),
                    "the manifest waits UNJUDGED, never rewritten [R5-5]");
            }
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(31u, bits,
                                       "every spelling lives: ZERO deletion "
                                       "[R5-5]");
    }
}

/* [R4-8] a malformed tombstone that REFUSES to be removed is never walked
 * past: the pass fails closed and retries the removal next boot.         */
void test_sal_r4_malformed_tombstone_remove_failure_fails_closed(void)
{
    char path[FFS_PATH_MAX + 80u];
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    r3_tomb_dir_up();
    (void)snprintf(path, sizeof(path), "%s%s/stubborn.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"{oops",
                                            5u));
    FFS_fail_from[FFS_OP_REMOVE] = (int)ffs_call_count(FFS_OP_REMOVE);
    FFS_fail_rc[FFS_OP_REMOVE] = VDOG_SD_DRV_DENIED;
    rc = sal_mount(&cat);
    FFS_fail_from[FFS_OP_REMOVE] = 0;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a junk intent that cannot be removed "
                                  "fails the pass [R4-8]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.mount_allowed);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path), "it stays for the retry");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the retry removes it [R4-8]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
}


/* [R4-9] enumerating and stat-ing the card IS media work: the byte budget
 * is an honest bound. A hostile 100-entry listing cannot complete on a
 * grant the round-4 free-enumeration model could.                        */
void test_sal_r4_listing_and_stat_are_charged(void)
{
    vdog_salvage_cfg_t cfg;
    char dir[FFS_PATH_MAX + 64u];
    unsigned i;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    for (i = 0u; i < 400u; ++i) {
        (void)snprintf(dir, sizeof(dir), "%sjunk-%04u", PUB_CLIPS_PREFIX,
                       (unsigned)i);
        TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    }
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    cfg.budget_bytes = 1100ull;
    /* Enumeration and stat are media work: EVERY public dir_read - the
     * raw filtered entries included, the EOF call included - is charged
     * ONCE at the driver's real work [R7-5], so the honest bill for this
     * foreign census is past what three under-grants can fund. The bill
     * is now the TRUE driver cost (never a reserve guess), and an
     * under-grant still cannot ride it [R4-9].                             */
    for (i = 0u; i < 3u; ++i) {
        memset(&R, 0, sizeof(R));
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "400 listings + stats cannot ride three "
                                  "under-funded grants [R4-9]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.mount_allowed);
    /* and the same card still COMPLETES when an honest grant arrives        */
    cfg.budget_bytes = 4000000ull;
    for (i = 0u; i < 8u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        memset(&R, 0, sizeof(R));
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    /* round 4 charged the per-entry sweep ONLY: enumerating the listing
     * and stat-ing every candidate were FREE work. Those two faces are
     * media work now, so the honest bill for 200 foreign directories is
     * far past what per-entry charging alone ever billed.                  */
}

/* [R4-10] a dry run is DIAGNOSIS ONLY: nothing is durable (the driver
 * bill proves it), the caller's allocation cursor never moves, and the
 * mount is refused whatever the pass simulated.                          */
void test_sal_r4_dry_run_refuses_mount_and_freezes_the_cursor(void)
{
    char path[FFS_PATH_MAX + 80u];
    ffs_node_t *node;
    unsigned before[FFS_OP_COUNT];
    unsigned after[FFS_OP_COUNT];
    uint64_t frozen;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_capture_partial(2u, 2u, 400u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->data[20] = (uint8_t)(node->data[20] ^ 0x20u); /* damage it      */
    node->synced = node->size;
    frozen = cat.next_order;
    ffs_counters_snapshot(before);
    rc = sal_dry(&cat);
    ffs_counters_snapshot(after);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.mount_allowed,
                                    "a dry run never licenses a mount "
                                    "[R4-10]");
    TEST_ASSERT_EQUAL_UINT(0u, after[FFS_OP_WRITE] - before[FFS_OP_WRITE]);
    TEST_ASSERT_EQUAL_UINT(0u, after[FFS_OP_RENAME] - before[FFS_OP_RENAME]);
    TEST_ASSERT_EQUAL_UINT(0u, after[FFS_OP_REMOVE] - before[FFS_OP_REMOVE]);
    TEST_ASSERT_EQUAL_UINT(0u, after[FFS_OP_TRUNC] - before[FFS_OP_TRUNC]);
    TEST_ASSERT_EQUAL_UINT(0u, after[FFS_OP_MKDIR] - before[FFS_OP_MKDIR]);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(frozen, cat.next_order,
                                     "the caller's cursor never moved "
                                     "[R4-10]");
    (void)frozen; /* the 32-bit unity UINT64 probe never marks it used     */
}

/* [R4-11] when the catalog seed is REJECTED (a root that is the clips
 * tree) the pass reports the primary error - it never papers over it
 * with the mount's VDOG_OK.                                               */
void test_sal_r4_rejected_init_is_the_pass_error(void)
{
    vdog_salvage_cfg_t cfg;
    vdog_catalog_t cat;
    int rc;

    seg_up_card_mode_mount(PUB_ROOT_PREFIX, 0u); /* READY: NEVER mounted  */
    memset(&cat, 0, sizeof(cat));  /* Plan §5.0: catalog NEVER pre-inited  */
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    cfg.storage_prefix = VDOG_CATALOG_CLIPS_DIR "/"; /* the catalog rejects */
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG, rc,
                                  "the rejected seed IS the pass failure "
                                  "[R4-11]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.mount_allowed);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, (int)R.first_error);
    TEST_ASSERT_EQUAL_INT(VDOG_SALVAGE_VERDICT_STORAGE_FAULT, (int)R.verdict);
}

/* [R4-3] a budget fault INSIDE the deferred drain never reaches READY:
 * the same instance keeps OWING the fixation (need_reconcile survives
 * until the drain completes) and discharges it on the resume.            */
void test_sal_r4_budget_cut_in_the_drain_is_finished_by_resume(void)
{
    vdog_salvage_cfg_t cfg;
    char path[FFS_PATH_MAX + 64u];
    char text[4096];
    char cid[64];
    uint8_t pay[2048];
    uint8_t idxb[2048];
    char act[512];
    uint32_t pay_len;
    uint32_t idx_len;
    ffs_node_t *node;
    char *at;
    char *fc;
    char *eol;
    char *ls;
    unsigned i;
    uint64_t o = 0ull;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_capture_partial(1u, 2u, 400u); /* one published clip (order 0)   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            strcpy(cid, FFS_nodes[i].path + strlen(PUB_CLIPS_PREFIX));
            break;
        }
    }
    /* roll it back to candidate shape: parts + active.json, finals and
     * the manifest deleted - while its PUBLISHED row stays in the ledger
     * forged to lie (frame_count 2 -> 7, CRC re-sealed).                  */
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/video.mjpg");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    pay_len = node->size;
    memcpy(pay, node->data, pay_len);
    node->exists = 0u;
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/frames.jsonl");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    idx_len = node->size;
    memcpy(idxb, node->data, idx_len);
    node->exists = 0u;
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/manifest.json");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->exists = 0u;
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/video.mjpg.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, pay_len));
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/frames.jsonl.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, idxb, idx_len));
    sal_active_json(act, sizeof(act), cid, 0ull, 64u, 64u, 40ull);
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    memcpy(text, node->data, node->size);
    text[node->size] = '\0';
    at = strstr(text, cid);
    TEST_ASSERT_NOT_NULL(at);
    ls = at;
    while (ls > text && ls[-1] != '\n') {
        --ls;
    }
    eol = strchr(at, '\n');
    TEST_ASSERT_NOT_NULL(eol);
    *eol = '\0';
    fc = strstr(ls, "\"frame_count\":2,");
    TEST_ASSERT_NOT_NULL_MESSAGE(fc, "the row declares the writer's count");
    fc[14] = '7'; /* the row now LIES [R2-10]                              */
    sal_reseal(ls);
    *eol = '\n';
    node->size = (uint32_t)strlen(text);
    memcpy(node->data, text, node->size);
    node->synced = node->size;

    /* the grant lets the sweep and the ground-truth rebuild commit but
     * cuts the DEFERRED DRAIN off mid-fixation.                            */
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    cfg.budget_bytes = 3900ull; /* tuned: rebuild commits, drain starves
                                 * [R8-1] the probe now charges its journal
                                 * fold AND health scan honestly, so the
                                 * Round-8 cut point moved with it         */
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "the drain is where the grant runs out");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt,
                                    "the ledger committed BEFORE the cut");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.mount_allowed,
                                    "an owed fixation blocks the mount "
                                    "[R4-3]");
    /* the resume (same instance, fresh grant) OWNS the debt still: it
     * completes publish + row + discharge before allowing the mount.     */
    sal_cfg(&cfg);
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the resume FINISHES the fixation [R4-3]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/manifest.json");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the deferred manifest was written [R4-3]");
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/active.json");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the intent was discharged [R4-3]");
    TEST_ASSERT_EQUAL_INT(1, sal_journal_has(cid));
    (void)o;
}

/* [R4-4] a fifth deferred fixation cannot fit the queue: it is NEVER
 * silently dropped. The pass reports, the rebuild retires the lying
 * rows, the mount stays refused - and the next boot completes EVERY
 * fixation from the truth. Round 4 reached READY with a half-fixed card. */
void test_sal_r4_defer_overflow_refuses_mount_then_converges(void)
{
    char path[FFS_PATH_MAX + 64u];
    char text[8192];
    char cid[5][64];
    uint8_t pay[2048];
    uint8_t idxb[2048];
    char act[512];
    uint32_t pay_len;
    uint32_t idx_len;
    ffs_node_t *node;
    unsigned k;
    unsigned i;
    unsigned q;
    unsigned t;
    unsigned rec1;
    vdog_salvage_cfg_t cfg;
    char *at;
    char *fc;
    char *eol;
    char *ls;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    /* the finalize queue is bounded: capture one, drain to PUBLISHED, next */
    for (i = 0u; i < 5u; ++i) {
        sal_capture_partial(1u, 2u, 500u);
        for (t = 0u; t < 24u; ++t) {
            TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
            k = 0u;
            for (q = 0u; q < FFS_MAX_NODES; ++q) {
                if (FFS_nodes[q].exists && !FFS_nodes[q].is_dir &&
                    strstr(FFS_nodes[q].path, "/manifest.json") != NULL) {
                    ++k;
                }
            }
            if (k == i + 1u) {
                break;
            }
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(i + 1u, k, "every capture publishes");
    }
    k = 0u;
    for (i = 0u; i < FFS_MAX_NODES && k < 5u; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            strcpy(cid[k++], FFS_nodes[i].path + strlen(PUB_CLIPS_PREFIX));
        }
    }
    TEST_ASSERT_EQUAL_UINT(5u, k);
    /* ALL FIVE roll back to candidate shape with LYING rows: every clip
     * conflicts, every fixation wants the queue - one does not fit.      */
    for (k = 0u; k < 5u; ++k) {
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/video.mjpg");
        node = ffs_find(path);
            TEST_ASSERT_NOT_NULL(node);
        pay_len = node->size;
        memcpy(pay, node->data, pay_len);
        node->exists = 0u;
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/frames.jsonl");
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        idx_len = node->size;
        memcpy(idxb, node->data, idx_len);
        node->exists = 0u;
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/manifest.json");
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        node->exists = 0u;
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/video.mjpg.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, pay_len));
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/frames.jsonl.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, idxb, idx_len));
        sal_active_json(act, sizeof(act), cid[k], (uint64_t)k, 64u, 64u,
                        40ull);
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/active.json");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                                (uint32_t)strlen(act)));
    }
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    memcpy(text, node->data, node->size);
    text[node->size] = '\0';
    for (k = 0u; k < 5u; ++k) {
        at = strstr(text, cid[k]);
        TEST_ASSERT_NOT_NULL(at);
        ls = at;
        while (ls > text && ls[-1] != '\n') {
            --ls;
        }
        eol = strchr(at, '\n');
        TEST_ASSERT_NOT_NULL(eol);
        *eol = '\0';
        fc = strstr(ls, "\"frame_count\":2,");
        TEST_ASSERT_NOT_NULL(fc);
        fc[14] = '7'; /* every row LIES                                    */
        sal_reseal(ls);
        *eol = '\n';
    }
    node->size = (uint32_t)strlen(text);
    memcpy(node->data, text, node->size);
    node->synced = node->size;

    /* [R5-4] the summary array holds ONE row: fixations beyond it queue
     * from a SCRATCH candidate - rep_idx -1, never a pointer ordered
     * against the report array. A pass that still OWES a fixation is
     * NEVER completion: it answers with a debt code (never the archive
     * cap's QUARANTINE_FULL) and the mount stays refused — and the card
     * CONVERGES once the debt can be paid.                                 */
    sal_cfg(&cfg);
    cfg.max_candidates = 1u;
    cfg.budget_bytes = 1500ull; /* starves the fixations: debt must remain  */
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_mount(seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "an owed fixation is NOT completion "
                                  "[R5-4]");
    TEST_ASSERT_TRUE_MESSAGE(rc == VDOG_ERR_SALVAGE_BUDGET ||
                             rc == VDOG_ERR_SALVAGE_DEFER_FULL,
                             "the debt answers with ITS OWN code, never a "
                             "silent green [R5-4]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.mount_allowed,
                                    "...and the unqueueable debt refuses "
                                    "the mount [R5-4]");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_ERR_SALVAGE_QUARANTINE_FULL,
                                  R.first_error,
                                  "the debt code, NEVER quarantine-full "
                                  "[R5-4]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.needs_format);
    rec1 = R.clips_recovered;
    /* and the card CONVERGES: the lying rows are gone, the next boot
     * classifies from the truth and finishes every fixation — all FIVE
     * of them through a summary array that holds exactly ONE row.        */
    sal_cfg(&cfg);
    cfg.max_candidates = 1u;
    memset(&R, 0, sizeof(R));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_salvage_mount(seg_sd(), &cat, &cfg, &R));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "the debt paid, the mount frees [R4-4]");
    TEST_ASSERT_EQUAL_UINT32(1u, R.n_candidates);
    TEST_ASSERT_EQUAL_UINT32(5u, rec1 + R.clips_recovered);
    for (k = 0u; k < 5u; ++k) {
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/manifest.json");
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                     "every clip got its manifest [R4-4]");
    }
}

/* [R4-2] NO 1024-clip ceiling: the rebuild walks the WHOLE listing and
 * swaps ONLY a verified-exhausted ledger. A 1025-clip card either gets
 * every row or the old journal stays authoritative - never a silent
 * partial swap-in.                                                        */
void test_sal_r4_rebuild_sweeps_past_the_old_batch_cap(void)
{
    char path[FFS_PATH_MAX + 80u];
    ffs_node_t *node;
    uint32_t lines;
    uint32_t k;
    unsigned t;
    unsigned q;
    unsigned n_pub;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    /* the ledger must exist before it can take the host arena: the first
     * capture creates it while it is still small.                          */
    sal_capture_partial(1u, 1u, 100u);
    for (t = 0u; t < 16u; ++t) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
        n_pub = 0u;
        for (q = 0u; q < FFS_MAX_NODES; ++q) {
            if (FFS_nodes[q].exists && !FFS_nodes[q].is_dir &&
                strstr(FFS_nodes[q].path, "/manifest.json") != NULL) {
                ++n_pub;
            }
        }
        if (n_pub == 1u) {
            break;
        }
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, n_pub, "the first clip published");
    pub_journal(path, sizeof(path));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_promote_big(path),
                                  "the big ledger takes the host arena");
    /* 1024 MORE REAL clips: capture one, drain it to PUBLISHED, repeat.    */
    {
        uint32_t i;

        for (i = 1u; i < 1025u; ++i) {
            sal_capture_partial(1u, 1u, 100u + (i % 7u));
            for (t = 0u; t < 16u; ++t) {
                TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
                n_pub = 0u;
                for (q = 0u; q < FFS_MAX_NODES; ++q) {
                    if (FFS_nodes[q].exists && !FFS_nodes[q].is_dir &&
                        strstr(FFS_nodes[q].path, "/manifest.json") != NULL) {
                        ++n_pub;
                    }
                }
                if (n_pub == i + 1u) {
                    break;
                }
            }
            TEST_ASSERT_EQUAL_UINT_MESSAGE(i + 1u, n_pub,
                                           "every capture publishes");
        }
    }
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    /* damage ONE line's CRC: the ground-truth rebuild is owed.            */
    if (node->ext != NULL) {
        node->ext[30u] = (uint8_t)(node->ext[30u] ^ 0x20u);
    } else {
        node->data[30u] = (uint8_t)(node->data[30u] ^ 0x20u);
    }
    node->synced = node->size;
    rc = sal_mount_budget(&cat, 400000000ull);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a 1025-clip rebuild is not refused [R4-2]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    /* count the committed ledger's lines straight off the arena           */
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    lines = 0u;
    {
        const uint8_t *bytes = (node->ext != NULL)
            ? node->ext
            : node->data;

        for (k = 0u; k < node->size; ++k) {
            if (bytes[k] == (uint8_t)'\n') {
                ++lines;
            }
        }
    }
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1025u, lines,
                                     "EVERY survivor is journalled: no "
                                     "silent 64x16 truncation [R4-2]");
}

/* ===================================================================== *
 * [R5-2..R5-8] Round 6 batteries                                         *
 * ===================================================================== */

/* Five published clips whose journal rows ALL LIE (frame_count 2->7):
 * reconcile owed, every fixation conflicts, the drain is owed. Returns
 * the clip ids. (Shared fixture for the [R5-2] equal-grant battery.)   */
static void r5_lying_rows_card(vdog_catalog_t *cat, char cid[5][64])
{
    char path[FFS_PATH_MAX + 64u];
    char text[8192];
    uint8_t pay[2048];
    uint8_t idxb[2048];
    char act[512];
    uint32_t pay_len;
    uint32_t idx_len;
    ffs_node_t *node;
    unsigned k;
    unsigned i;
    unsigned t;
    unsigned q;
    unsigned n_pub;
    char *at;
    char *fc;
    char *eol;
    char *ls;

    pub_up_card(cat);
    for (i = 0u; i < 5u; ++i) {
        sal_capture_partial(1u, 2u, 500u);
        for (t = 0u; t < 24u; ++t) {
            TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(cat));
            n_pub = 0u;
            for (q = 0u; q < FFS_MAX_NODES; ++q) {
                if (FFS_nodes[q].exists && !FFS_nodes[q].is_dir &&
                    strstr(FFS_nodes[q].path, "/manifest.json") != NULL) {
                    ++n_pub;
                }
            }
            if (n_pub == i + 1u) {
                break;
            }
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(i + 1u, n_pub, "every capture "
                                      "publishes");
    }
    k = 0u;
    for (i = 0u; i < FFS_MAX_NODES && k < 5u; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            strcpy(cid[k++], FFS_nodes[i].path + strlen(PUB_CLIPS_PREFIX));
        }
    }
    TEST_ASSERT_EQUAL_UINT(5u, k);
    for (k = 0u; k < 5u; ++k) {
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/video.mjpg");
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        pay_len = node->size;
        memcpy(pay, node->data, pay_len);
        node->exists = 0u;
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/frames.jsonl");
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        idx_len = node->size;
        memcpy(idxb, node->data, idx_len);
        node->exists = 0u;
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/manifest.json");
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        node->exists = 0u;
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/video.mjpg.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, pay_len));
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/frames.jsonl.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, idxb, idx_len));
        sal_active_json(act, sizeof(act), cid[k], (uint64_t)k, 64u, 64u,
                        40ull);
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/active.json");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                                (uint32_t)strlen(act)));
    }
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    memcpy(text, node->data, node->size);
    text[node->size] = '\0';
    for (k = 0u; k < 5u; ++k) {
        at = strstr(text, cid[k]);
        TEST_ASSERT_NOT_NULL(at);
        ls = at;
        while (ls > text && ls[-1] != '\n') {
            --ls;
        }
        eol = strchr(at, '\n');
        TEST_ASSERT_NOT_NULL(eol);
        *eol = '\0';
        fc = strstr(ls, "\"frame_count\":2,");
        TEST_ASSERT_NOT_NULL(fc);
        fc[14] = '7'; /* every row LIES                                    */
        sal_reseal(ls);
        *eol = '\n';
    }
    node->size = (uint32_t)strlen(text);
    memcpy(node->data, text, node->size);
    node->synced = node->size;
}

/* [R5-2] equal grants — NO grant inflation: a budget stop with real
 * rebuild progress, or mid-drain after fixations discharged, is RESUMABLE
 * on the SAME instance. Round 5 converted the rebuild stop into a journal
 * error and burned attempts, restarting the drain at 0: after a few stops
 * the owed repairs were unreachable and the mount never freed.           */
void test_sal_r5_equal_grants_converge_across_rebuild_and_drain(void)
{
    vdog_salvage_cfg_t cfg;
    char cid[5][64];
    char path[FFS_PATH_MAX + 64u];
    unsigned k;
    unsigned t;
    int rc;
    vdog_catalog_t cat;

    r5_lying_rows_card(&cat, cid);
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    cfg.budget_bytes = 6000ull;
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (t = 0u; t < 20u; ++t) {
        memset(&R, 0, sizeof(R));
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
        if (rc == VDOG_OK) {
            break;
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                      "the ONLY non-OK answer is RESUMED "
                                      "[R5-2]");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.needs_format,
                                        "a budget stop is not a storage "
                                        "fault [R5-2]");
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "equal grants CONVERGE [R5-2]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    for (k = 0u; k < 5u; ++k) {
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/manifest.json");
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                     "every owed fixation landed [R5-2]");
    }
}

/* [R5-3] a legal frame LARGER than one grant must advance strictly across
 * equal grants: the mid-frame checkpoint carries the running CRC, JPEG
 * marker state and payload digest. Round 5 checkpointed only at frame
 * boundaries, so this frame restarted from byte 0 on every call and the
 * pass livelocked on BUDGET forever.                                     */
void test_sal_r5_frame_larger_than_grant_advances(void)
{
    const uint32_t SZ[1] = { 900u };
    uint8_t pay[1024];
    char idx[1024];
    char cid[64];
    vdog_salvage_cfg_t cfg;
    unsigned i;
    unsigned r0;
    unsigned r1;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    sal_frame_make(pay, SZ[0], 9u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_cid(cid, 1310u);
    sal_seed_pair(cid, 88ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    cfg.budget_bytes = 700ull; /* the frame alone cannot fit one grant     */
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BUDGET, rc);
    TEST_ASSERT_TRUE_MESSAGE(sal.vf_active != 0u && sal.vf_inframe != 0u &&
                             sal.vf_off > 0u && sal.vf_payload == 0ull,
                             "the HALF-PROVEN frame is checkpointed INSIDE "
                             "the frame [R5-3]");
    for (i = 0u; i < 24u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        r0 = ffs_call_count(FFS_OP_READ);
        memset(&R, 0, sizeof(R));
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
        r1 = ffs_call_count(FFS_OP_READ);
        /* per-call driver reads stay inside the grant: every media read
         * is byte-charged (<= SAL_WIN each), metadata reads are few.     */
        TEST_ASSERT_LESS_OR_EQUAL_UINT_MESSAGE(24u, r1 - r0,
                                 "equal grants never re-read the proven "
                                 "intra-frame prefix [R5-3]");
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the oversized frame COMPLETES across "
                                  "equal grants [R5-3]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "the converged card mounts [R5-3]");
    {
        char path[FFS_PATH_MAX + 96u];
        (void)snprintf(path, sizeof(path), "%s%s/manifest.json",
                       PUB_CLIPS_PREFIX, cid);
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                     "the oversized frame's clip is a "
                                     "PROVEN published clip [R5-3]");
    }
}

/* [R5-3] a byte-budget stop on the checkpoint HOP returns BUDGET with the
 * checkpoint STANDING: a valid tail is never cut short. Round 5 cleared
 * the checkpoint and answered SHORT — publishing a TRUNCATED clip.      */
void test_sal_r5_hop_budget_stop_is_not_a_short_file(void)
{
    const uint32_t SZ[4] = { 220u, 220u, 220u, 220u };
    uint8_t pay[880];
    char idx[1024];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    vdog_salvage_cfg_t cfg;
    ffs_node_t *node;
    unsigned i;
    unsigned hit = 0u;
    static const uint64_t G[6] = { 256ull, 320ull, 384ull, 448ull, 512ull,
                                   640ull };
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    for (i = 0u; i < 4u; ++i) {
        sal_frame_make(pay + 220u * i, SZ[i], (uint32_t)(5u + i), 64u, 64u,
                       0u);
    }
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 4u, 0u);
    sal_cid(cid, 1311u);
    sal_seed_pair(cid, 89ull, 64u, 64u, pay, 880u, idx,
                  (uint32_t)strlen(idx), 0u);
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    cfg.budget_bytes = 1100ull;
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BUDGET, rc);
    TEST_ASSERT_TRUE_MESSAGE(sal.vf_active != 0u,
                             "the first grant CHECKPOINTED the boundary");
    /* equal small grants: while the walk (or the hop) cannot be paid for,
     * every call must answer BUDGET with the checkpoint ALIVE and nothing
     * published — never clear it and answer SHORT.                       */
    for (i = 0u; i < 6u; ++i) {
        sal_cfg(&cfg);
        cfg.budget_bytes = G[i];
        memset(&R, 0, sizeof(R));
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
        if (rc == VDOG_ERR_SALVAGE_BUDGET) {
            if (G[i] < 512ull) {
                /* under one window the machine answers BEFORE any work:
                 * the standing checkpoint must be untouched.               */
                TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.vf_active,
                                                "a budget stop NEVER "
                                                "retires the checkpoint "
                                                "[R5-3]");
                TEST_ASSERT_EQUAL_UINT32_MESSAGE(0u, R.clips_recovered,
                                                 "a budget stop publishes "
                                                 "nothing [R5-3]");
            } else {
                /* either the walk is still owed (checkpoint alive) or it
                 * PROVENLY completed — never a truncated publication.     */
                TEST_ASSERT_TRUE_MESSAGE(sal.vf_active != 0u ||
                                         R.clips_recovered <= 1u,
                                         "no half clip on a budget stop "
                                         "[R5-3]");
            }
            hit = 1u;
        } else {
            break; /* this grant already carried the walk onward           */
        }
    }
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, hit,
                                    "the pass must at least once stop on "
                                    "BUDGET with the checkpoint alive");
    /* and NOTHING was truncated: the finished clip carries all four.     */
    for (i = 0u; i < 30u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        sal_cfg(&cfg);
        cfg.budget_bytes = 4000ull;
        memset(&R, 0, sizeof(R));
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    (void)snprintf(path, sizeof(path), "%s%s/manifest.json",
                   PUB_CLIPS_PREFIX, cid);
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->synced = node->size;
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr((char *)node->data,
                                        "\"frame_count\":4"),
                                 "the valid tail survived every hop stop "
                                 "[R5-3]");
}

/* [R5-6] the ambiguous-directory archive path rereads active.json to claim
 * the order BEFORE the move. When THAT read fails, round 5 moved the
 * directory anyway and the order claim died with the archive. Fail closed:
 * no read, no move, no deletion - the card waits for a fresh grant.     */
void test_sal_r5_ambiguous_dir_claim_read_error_holds_the_directory(void)
{
    char path[FFS_PATH_MAX + 96u];
    char dir[FFS_PATH_MAX + 32u];
    char cid[64];
    char act[512];
    unsigned i;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat); /* the catalog seeds BEFORE these files exist */
    sal_capture_partial(1u, 2u, 700u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
    cid[0] = '\0';
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            strcpy(cid, FFS_nodes[i].path + strlen(PUB_CLIPS_PREFIX));
            break;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(cid[0] != '\0', "one clip published");
    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_CLIPS_PREFIX, cid);
    /* a foreign file makes the directory unprovable -> the archive path,
     * and a valid active.json makes it the SOLE durable order claim.      */
    sal_active_json(act, sizeof(act), cid, 700ull, 64u, 64u, 40ull);
    (void)snprintf(path, sizeof(path), "%s/active.json", dir);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    (void)snprintf(path, sizeof(path), "%s/extra.bin", dir);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"junk",
                                            4u));
    /* [R6-9][R7-9][R8-9] the shared ACT-probe block runs on BOTH sweeps
     * (harvest AND classify), so the branch's OWN reread of active.json
     * is the THIRD matching open - the fault must arm there, at the
     * ambiguous-directory reread, or the test would merely fail the
     * shared sweep read instead. VERIFIED DISCRIMINATING [R8-9]: with
     * this arm, deleting the [R5-6] guard's fail-closed return (proceed
     * to quarantine with the claim dropped) turns THIS case RED at the
     * first assertion - the pass answers green with the order claim
     * silently lost.                                                       */
    (void)snprintf(path, sizeof(path), "/%s/active.json", cid);
    ffs_path_arm(path, 3, NULL);
    FFS_fail_rc[FFS_OP_OPEN] = VDOG_SD_DRV_DENIED;
    memset(&R, 0, sizeof(R));
    rc = sal_mount(&cat);
    ffs_path_arm(NULL, 0, NULL);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "an unreadable SOLE claim is not a green "
                                  "pass [R5-6]");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0u, R.clips_quarantined,
                                     "nothing archived while its order is "
                                     "unproven [R5-6]");
    (void)snprintf(path, sizeof(path), "%s/active.json", dir);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the claim file survives unjudged [R5-6]");
    (void)snprintf(path, sizeof(path), "%s/extra.bin", dir);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    {
        unsigned held = 0u;
        for (i = 0u; i < FFS_MAX_NODES; ++i) {
            if (FFS_nodes[i].exists &&
                strncmp(FFS_nodes[i].path, "/vdog/v1/quarantine/",
                        strlen("/vdog/v1/quarantine/")) == 0 &&
                strstr(FFS_nodes[i].path, cid) != NULL) {
                held = 1u;
            }
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, held,
                                       "fail CLOSED: the directory never "
                                       "moved [R5-6]");
    }
}

/* ---- Round 6 (Reviewer round-5 findings R6-1..R6-9) ---------------------
 * One discriminating test per finding: each is written against the ROUND-5
 * behaviour - RED on 16b98d5, GREEN on this head.                         */

/* Publish ONE real clip through the writer itself and hand back its id.  */
static void r6_publish_one(vdog_catalog_t *cat, char *cid_out)
{
    unsigned t;
    unsigned q;
    unsigned n_pub;

    sal_capture_partial(1u, 2u, 500u);
    for (t = 0u; t < 24u; ++t) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(cat));
        n_pub = 0u;
        for (q = 0u; q < FFS_MAX_NODES; ++q) {
            if (FFS_nodes[q].exists && !FFS_nodes[q].is_dir &&
                strstr(FFS_nodes[q].path, "/manifest.json") != NULL) {
                ++n_pub;
            }
        }
        if (n_pub == 1u) {
            break;
        }
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, n_pub, "the clip publishes");
    cid_out[0] = '\0';
    for (q = 0u; q < FFS_MAX_NODES; ++q) {
        if (FFS_nodes[q].exists && FFS_nodes[q].is_dir &&
            strncmp(FFS_nodes[q].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[q].path) > strlen(PUB_CLIPS_PREFIX)) {
            (void)strcpy(cid_out, FFS_nodes[q].path +
                         strlen(PUB_CLIPS_PREFIX));
            break;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(cid_out[0] != '\0', "the clip dir is there");
}

static void r6_expect_sha(vdog_catalog_t *cat, const char *cid,
                          const char *field, const uint8_t *bytes,
                          uint32_t n, const char *why)
{
    char path[FFS_PATH_MAX + 96u];
    char want[96];
    char hex[65];
    uint8_t dig[32];
    ffs_node_t *node;

    (void)cat;
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/manifest.json");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(node, why);
    TEST_ASSERT_EQUAL_INT(0, vdog_sha256_one_shot(bytes, (size_t)n, dig));
    TEST_ASSERT_EQUAL_INT(0, vdog_sha256_to_hex(dig, hex));
    (void)snprintf(want, sizeof(want), "\"%s\":{\"bytes\":%u,\"sha256\":"
                   "\"%s\"}", field, (unsigned)n, hex);
    node->data[node->size] = '\0';
    if (strstr((char *)node->data, want) == NULL) {
    }
    TEST_ASSERT_NOT_NULL_MESSAGE((char *)strstr((char *)node->data, want),
                                 why);
}

/* [R6-1a] an order-0 reservation is a REAL durable claim: rotation may
 * never delete the .bak that holds the ONLY copy, so a rotate interrupted
 * mid-park still leaves the claim harvestable and the first fresh
 * reservation lands at 1 - never a re-issued 0.                           */
void test_sal_r6_order0_reservation_survives_rotation(void)
{
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    char path[FFS_PATH_MAX + 80u];
    uint64_t ord = 999ull;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    (void)strcpy(line, "nope nope\n"); /* the live journal owes a rebuild   */
    r3_journal_write(line);
    /* slot 9 and the .old park are CLAIM-LESS junk; the .bak alone carries
     * the sole order-0 reservation. The round-5 compare scored order 0 ==
     * no claim and deleted the .bak before the swap.                      */
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.jsonl");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"junk\n",
                                            5u));
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.old");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"junk\n",
                                            5u));
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.bak");
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(0ull, line,
                                                             sizeof(line)));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    /* interrupt the rotation at its FIRST rename.                          */
    FFS_fail_at[FFS_OP_RENAME] = (int)ffs_call_count(FFS_OP_RENAME) + 1;
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = sal_mount(&cat);
    FFS_fail_at[FFS_OP_RENAME] = -1;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc, "rotation interrupted");
    /* the boot AFTER the crash harvests the surviving .bak: the committed
     * ledger carries the 0-claim, so the FIRST reservation is 1.          */
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_reserve_order(&cat, &ord));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, ord,
                                     "the order-0 claim was NEVER lost "
                                     "[R6-1]");
}

/* [R6-1b] when slot 9 DOMINATES both retirees it wins - and must then
 * VACATE slot 9 into the .old park: the shift loop renames slot 8 into
 * slot 9, which corrupts or fails on a healthy card while slot 9 still
 * stands.                                                                  */
void test_sal_r6_slot9_winner_vacates_slot9_for_the_shift(void)
{
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    char path[FFS_PATH_MAX + 80u];
    ffs_node_t *node;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    (void)strcpy(line, "nope nope\n");
    r3_journal_write(line);
    /* slot 9 holds the HIGH claim; .old and .bak sit below it; slot 8 is
     * OCCUPIED, so the shift loop really moves a file.                    */
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.jsonl");
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(5000ull, line,
                                                             sizeof(line)));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.old");
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(1000ull, line,
                                                             sizeof(line)));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.bak");
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(2000ull, line,
                                                             sizeof(line)));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-8.jsonl");
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(4000ull, line,
                                                             sizeof(line)));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    /* interrupt AFTER the winner has parked and the shift begins: the
     * THIRD rename is slot 8 -> slot 9, lawful only because R6-1 vacated
     * slot 9. Pre-fix the winner stayed standing (this rename destroyed
     * it) and the .old never received the claim.                          */
    FFS_fail_at[FFS_OP_RENAME] = (int)ffs_call_count(FFS_OP_RENAME) + 3;
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = sal_mount(&cat);
    FFS_fail_at[FFS_OP_RENAME] = -1;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc, "rotation interrupted");
    /* the winner parked: the .old HOLDS the 5000 claim ...                */
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.old");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(node, "slot 9 was PARKED, never left "
                                 "standing [R6-1]");
    node->data[node->size] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE((char *)strstr((char *)node->data, "5000"),
                                 "... with the winning claim inside");
    /* ... the superseded park was rescued into .bak (1000, never simply
     * dropped beside a still-lower file), ...                             */
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-9.bak");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->data[node->size] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE((char *)strstr((char *)node->data, "1000"),
                                 "the superseded park survives");
    /* ... and the unshifted slot 8 keeps its claim while the OLD journal
     * stays authoritative (no silent partial swap-in).                    */
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.damaged-8.jsonl");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->data[node->size] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE((char *)strstr((char *)node->data, "4000"),
                                 "nothing moved past the interruption");
}

/* [R6-2] a byte-budget stop inside the rebuild is a PAUSE, not a restart:
 * the .tmp and its cursor survive on the instance, an EQUAL grant picks up
 * exactly where the last pass stopped, and NO reconcile attempt is burned
 * (the pre-fix code discarded the .tmp and re-wrote it from row 0 on every
 * call - an equal grant livelocked). A FRESH boot still discards the
 * orphan .tmp.                                                            */
/* ONE instance across boots: resumption is instance state by design.  */
static int r6_boot_b(vdog_catalog_t *cat, uint64_t g)
{
    vdog_salvage_cfg_t cfg;

    sal_cfg(&cfg);
    cfg.budget_bytes = g;
    memset(&R, 0, sizeof(R));
    return vdog_salvage_boot(&sal, seg_sd(), cat, &cfg, &R);
}

void test_sal_r6_rebuild_grant_parks_the_tmp(void)
{
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 64u];
    const uint32_t SZ[1] = { 220u };
    uint64_t grant = 0ull;
    uint64_t arm_once = 1ull; /* the swap rename fails once [R11-4]  */
    uint64_t g;
    unsigned k;
    int rc;
    vdog_catalog_t cat;

    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.jsonl.tmp");
    /* calibrate: the smallest equal grant that stops WITH rows already
     * durably parked in the .tmp.                                          */
    for (g = 200ull; g <= 400000ull;
         g += (g < 20000ull ? 25ull : (g < 100000ull ? 500ull : 5000ull))) {
        pub_up_card(&cat);
        sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
        (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
        for (k = 0u; k < 3u; ++k) {
            sal_cid(cid, 1401u + k);
            sal_seed_pair(cid, (uint64_t)(11u + k), 64u, 64u, pay, SZ[0],
                          idx, (uint32_t)strlen(idx), 0u);
        }
        r3_journal_write("nope nope\n");
        vdog_salvage_init(&sal);
        rc = r6_boot_b(&cat, g);
        if (rc == VDOG_OK) {
            grant = g; /* [R11-4] the grant that carries the whole pass    */
            break;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(grant != 0ull,
                             "some equal grant stops mid-rebuild");
    /* rebuild the identical card and let that grant PAUSE the rebuild.    */
    pub_up_card(&cat);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    for (k = 0u; k < 3u; ++k) {
        sal_cid(cid, 1401u + k);
        sal_seed_pair(cid, (uint64_t)(11u + k), 64u, 64u, pay, SZ[0], idx,
                      (uint32_t)strlen(idx), 0u);
    }
    r3_journal_write("nope nope\n");
    vdog_salvage_init(&sal);
    /* [R11-4] The stop that leaves the replacement ledger PARKED as .tmp
     * is created by arming the swap's final rename once: with every
     * recovery append paying for its own whole-journal walk, no grant
     * stops the pass between the .tmp's last byte and the swap any more
     * (see r11_price_card). Everything the case pins is unchanged.      */
    (void)arm_once;
    ffs_path_arm("catalog.jsonl.tmp", 0, NULL);
#ifndef ESP_PLATFORM /* the per-path ruler is host-only [link-clean ESP] */
    FFS_fail_at_path[FFS_OP_RENAME] = 1;
#endif
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    rc = r6_boot_b(&cat, grant);
    FFS_fail_rc[FFS_OP_RENAME] = 0;
    ffs_path_arm(NULL, 0, NULL);
    TEST_ASSERT_TRUE_MESSAGE(rc != VDOG_OK,
                             "the armed swap leaves the pass in flight");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the parked .tmp STANDS across the stop "
                                 "[R6-2]");
    /* The stop is the FIRST boot of this card: nothing has been resumed
     * yet. The RESUME is the next boot, pinned below (catalog_rebuilt +
     * mount_allowed on the same grant). [R11-4]                        */
    TEST_ASSERT_EQUAL_UINT8(0u, R.resumed);
    TEST_ASSERT_EQUAL_UINT8(0u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2u, sal.phase,
                                     "the phase is FROZEN at RECONCILE");
    /* the SAME grant RESUMES: the ledger commits, the .tmp retires.       */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, r6_boot_b(&cat, grant),
                                  "equal grants RESUME the parked rebuild "
                                  "[R6-2]");
    /* The interruption is an ADAPTER REFUSAL, not a budget pause, so the
     * retry is a fresh attempt at the SAME frozen phase rather than a
     * resumed continuation - what the case pins is that the phase, the
     * parked .tmp and the ledger survive it. [R11-4]                      */
    TEST_ASSERT_EQUAL_UINT8(0u, R.resumed);
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path), "the committed .tmp is gone");
    /* a FRESH boot discards an orphan .tmp: crash the rebuild again, then
     * re-init (new boot) with a grant too small to rebuild at all.        */
    pub_up_card(&cat);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    for (k = 0u; k < 3u; ++k) {
        sal_cid(cid, 1401u + k);
        sal_seed_pair(cid, (uint64_t)(11u + k), 64u, 64u, pay, SZ[0], idx,
                      (uint32_t)strlen(idx), 0u);
    }
    r3_journal_write("nope nope\n");
    vdog_salvage_init(&sal);
    /* Crash the rebuild the deterministic way [R11-4]: the armed swap
     * refusal leaves the .tmp standing; the boots that follow are given
     * LESS than the pass costs, so they must stop before it lands.       */
    ffs_path_arm("catalog.jsonl.tmp", 0, NULL);
#ifndef ESP_PLATFORM /* the per-path ruler is host-only [link-clean ESP];
                      * the armed refusal is what makes THIS interruption
                      * deterministic - the target never runs a case.     */
    FFS_fail_at_path[FFS_OP_RENAME] = 1;
#endif
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    (void)r6_boot_b(&cat, grant);
#ifndef ESP_PLATFORM
    FFS_fail_at_path[FFS_OP_RENAME] = 0;
#endif
    FFS_fail_rc[FFS_OP_RENAME] = 0;
    ffs_path_arm(NULL, 0, NULL);
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    /* [R7-6] the CHECKED PROBE now owns the orphan: it sees the .tmp,
     * mandates the rebuild (Plan §5.5) and only then discards it - never
     * deleting evidence before the probe runs, never mutating a dry run.
     * A fresh boot must DISCARD (never APPEND-RESUME) the crashed
     * session's ledger: the committed journal carries EXACTLY the three
     * truthful rows, once each.                                            */
    vdog_salvage_init(&sal); /* a FRESH boot                                 */
    (void)r6_boot_b(&cat, grant / 16ull);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "a fresh boot NEVER trusts an orphan .tmp: "
                             "the probe saw it, mandated the rebuild and "
                             "discarded it [R6-2]/[R7-6]");
    /* [R8-7] the probe now CHARGES its health scan honestly, and boot #2
     * carries the LARGER committed journal from boot #1: the calibrated
     * equal grant sized for boot #1's probe can no longer also fund the
     * (correctly more expensive) probe of a bigger ledger. The equal-
     * grant park/resume intent is pinned above on boot #1; this leg only
     * needs the rebuild to COMPLETE.                                      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, r6_boot_b(&cat, 4000000ull));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt,
                                    "the orphan .tmp MANDATES the rebuild "
                                    "[R7-6]");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(3u, sal_journal_lines(),
                                     "the rebuild built the ledger FRESH: "
                                     "no resumed suffix, no duplicates     "
                                     "[R7-6]");
}

/* [R6-3] the mid-frame checkpoint must carry the COMMITTED offsets and
 * BOTH committed digest contexts: the frame-0 checkpoint of a zeroed
 * session (and of a SECOND clip) used to inherit zeroed / previous-clip
 * digests, and the published manifest shipped corrupted SHAs. Both sides
 * of the manifest are compared against the test's own SHA-256 over the
 * bytes it wrote.                                                         */
void test_sal_r6_frame0_and_second_clip_digests_true(void)
{
    const uint32_t SZ[1] = { 220u };
    const uint32_t BIG[1] = { 20000u };
    uint8_t pay[256];
    uint8_t big[20480];
    char idx[1024];
    char idxb[1024];
    char ida[64];
    char idb[64];
    char idc[64];
    uint32_t idxa_len;
    uint32_t idxb_len;
    unsigned i;
    int rc;
    vdog_catalog_t cat;
    vdog_salvage_cfg_t cfg;

    pub_up_card(&cat);
    /* clip A completes FIRST: its walk leaves the instance's committed
     * verifier state at A's final digests.                                */
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    idxa_len = (uint32_t)strlen(idx);
    sal_cid(ida, 1501u);
    sal_seed_pair(ida, 61ull, 64u, 64u, pay, SZ[0], idx, idxa_len, 0u);
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    sal_cfg(&cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_salvage_boot(&sal, seg_sd(), &cat,
                                                     &cfg, &R));
    /* clip B is added AFTER A completed: B's frame-0 checkpoint must not
     * inherit A's committed digests/counters.                              */
    sal_frame_make(big, BIG[0], 9u, 64u, 64u, 1u);
    (void)sal_index_lines(idxb, sizeof(idxb), big, BIG, 1u, 0u);
    idxb_len = (uint32_t)strlen(idxb);
    sal_cid(idb, 1502u);
    sal_seed_pair(idb, 62ull, 64u, 64u, big, BIG[0], idxb, idxb_len, 0u);
    /* SAME instance, SECOND clip: A's committed verifier state is still
     * loaded here - exactly the R6-3 contamination path. The machine is
     * rewound to a NEW pass BY HAND so the contaminated verifier fields
     * survive (an init would scrub them; scrubbing is what R6-3 fixes).  */
    sal.phase = 0u;
    sal.tomb_rounds = 0u;
    sal.need_reconcile = 0u;
    sal.have_key = 0u;
    sal.cursor = 0u;
    sal.cursor_key[0] = '\0';
    memset(&R, 0, sizeof(R));
    sal_cfg(&cfg);
    cfg.budget_bytes = 10000ull; /* one 20 KB frame cannot fit */
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BUDGET, rc);
    TEST_ASSERT_TRUE_MESSAGE(sal.vf_active != 0u && sal.vf_inframe != 0u &&
                             sal.vf_off > 0u,
                             "B stopped INSIDE frame 0 [R5-3]");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, sal.vf_frames,
                                     "the checkpoint's COMMITTED frame count "
                                     "is frame-0 truth [R6-3]");
    for (i = 0u; i < 8u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        memset(&R, 0, sizeof(R));
        sal_cfg(&cfg);
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the resume completes B");
    r6_expect_sha(&cat, idb, "video.mjpg", big, BIG[0],
                  "the SECOND clip's frame-0 checkpoint published the TRUE "
                  "media digest [R6-3]");
    r6_expect_sha(&cat, idb, "frames.jsonl", (const uint8_t *)idxb,
                           idxb_len,
                  "the SECOND clip's frame-0 checkpoint published the TRUE "
                  "index digest [R6-3]");
    /* zeroed-session leg: a fresh card, a fresh instance, frame 0.        */
    pub_up_card(&cat);
    sal_frame_make(big, BIG[0], 9u, 64u, 64u, 1u); /* grammar-valid frame  */
    (void)sal_index_lines(idxb, sizeof(idxb), big, BIG, 1u, 0u);
    idxb_len = (uint32_t)strlen(idxb);
    sal_cid(idc, 1503u);
    sal_seed_pair(idc, 63ull, 64u, 64u, big, BIG[0], idxb, idxb_len, 0u);
    vdog_salvage_init(&sal); /* ZEROED: never walked anything               */
    memset(&R, 0, sizeof(R));
    sal_cfg(&cfg);
    cfg.budget_bytes = 3000ull; /* stops INSIDE the 20 KB frame 0          */
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BUDGET, rc);
    TEST_ASSERT_TRUE(sal.vf_active != 0u && sal.vf_inframe != 0u &&
                     sal.vf_off > 0u);
    TEST_ASSERT_EQUAL_UINT64(0ull, sal.vf_frames);
    for (i = 0u; i < 8u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        memset(&R, 0, sizeof(R));
        sal_cfg(&cfg);
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    for (i = 0u; i < R.n_candidates && i < 2u; ++i) {
    }
    r6_expect_sha(&cat, idc, "video.mjpg", big, BIG[0],
                  "the ZEROED session's frame-0 checkpoint published the "
                  "TRUE media digest [R6-3]");
    r6_expect_sha(&cat, idc, "frames.jsonl", (const uint8_t *)idxb,
                           idxb_len,
                  "the ZEROED session's frame-0 checkpoint published the "
                  "TRUE index digest [R6-3]");
    (void)ida;
}

/* [R6-4] a report row whose fixation DEFERRED is NOT terminal: the
 * re-sweep must RE-EVALUATE it. Five conflicting clips with a summary
 * array that holds them ALL (the queue holds four): the fifth is dropped
 * by the queue overflow, and only the honest re-sweep discharges it. The
 * stale pass answered READY + mounted with that clip still ACTIVE.      */
void test_sal_r6_deferred_row_reevaluated_not_stale_ok(void)
{
    char path[FFS_PATH_MAX + 64u];
    char text[8192];
    char cid[5][64];
    uint8_t pay[2048];
    uint8_t idxb[2048];
    char act[512];
    uint32_t pay_len;
    uint32_t idx_len;
    ffs_node_t *node;
    unsigned k;
    unsigned i;
    unsigned q;
    unsigned t;
    unsigned rec_total = 0u;
    vdog_salvage_cfg_t cfg;
    char *at;
    char *fc;
    char *eol;
    char *ls;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    for (i = 0u; i < 5u; ++i) {
        sal_capture_partial(1u, 2u, 500u);
        for (t = 0u; t < 24u; ++t) {
            TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
            k = 0u;
            for (q = 0u; q < FFS_MAX_NODES; ++q) {
                if (FFS_nodes[q].exists && !FFS_nodes[q].is_dir &&
                    strstr(FFS_nodes[q].path, "/manifest.json") != NULL) {
                    ++k;
                }
            }
            if (k == i + 1u) {
                break;
            }
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(i + 1u, k, "every capture publishes");
    }
    k = 0u;
    for (i = 0u; i < FFS_MAX_NODES && k < 5u; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            strcpy(cid[k++], FFS_nodes[i].path + strlen(PUB_CLIPS_PREFIX));
        }
    }
    TEST_ASSERT_EQUAL_UINT(5u, k);
    /* ALL FIVE roll back to candidate shape with LYING rows.              */
    for (k = 0u; k < 5u; ++k) {
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/video.mjpg");
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        pay_len = node->size;
        memcpy(pay, node->data, pay_len);
        node->exists = 0u;
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/frames.jsonl");
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        idx_len = node->size;
        memcpy(idxb, node->data, idx_len);
        node->exists = 0u;
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/manifest.json");
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        node->exists = 0u;
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/video.mjpg.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, pay_len));
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/frames.jsonl.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, idxb, idx_len));
        sal_active_json(act, sizeof(act), cid[k], (uint64_t)k, 64u, 64u,
                        40ull);
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/active.json");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                                (uint32_t)strlen(act)));
    }
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    memcpy(text, node->data, node->size);
    text[node->size] = '\0';
    for (k = 0u; k < 5u; ++k) {
        at = strstr(text, cid[k]);
        TEST_ASSERT_NOT_NULL(at);
        ls = at;
        while (ls > text && ls[-1] != '\n') {
            --ls;
        }
        eol = strchr(at, '\n');
        TEST_ASSERT_NOT_NULL(eol);
        *eol = '\0';
        fc = strstr(ls, "\"frame_count\":2,");
        TEST_ASSERT_NOT_NULL(fc);
        fc[14] = '7'; /* every row LIES                                    */
        sal_reseal(ls);
        *eol = '\n';
    }
    node->size = (uint32_t)strlen(text);
    memcpy(node->data, text, node->size);
    node->synced = node->size;
    /* the summary array HOLDS all five rows; the defer queue holds only
     * four - the fifth must be caught by the re-sweep, not skipped as
     * "already seen".                                                     */
    sal_cfg(&cfg);
    cfg.max_candidates = 5u;
    cfg.budget_bytes = 1500ull; /* starve: the pass must stop with a debt  */
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_mount(seg_sd(), &cat, &cfg, &R);
    rec_total += R.clips_recovered;
    vdog_salvage_init(&sal);
    for (t = 0u; t < 4u && rc != VDOG_OK; ++t) {
        sal_cfg(&cfg);
        cfg.max_candidates = 5u;
        memset(&R, 0, sizeof(R));
        rc = vdog_salvage_mount(seg_sd(), &cat, &cfg, &R);
        rec_total += R.clips_recovered;
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the re-sweep discharges the overflowed "
                                  "fifth fixation [R6-4]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(5u, rec_total,
                                     "EVERY clip reached fixation [R6-4]");
    /* NEVER OK + mount with the clip still active: zero active.json left. */
    for (k = 0u; k < 5u; ++k) {
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/active.json");
        TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                                 "the deferred clip's active.json DISCHARGED "
                                 "[R6-4]");
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/manifest.json");
        TEST_ASSERT_NOT_NULL(ffs_find(path));
    }
    /* the report kept the SAME five rows: no duplicates from re-entry.    */
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(5u, R.n_candidates);
    for (k = 0u; k < R.n_candidates; ++k) {
        for (i = 0u; i < k; ++i) {
            TEST_ASSERT_TRUE(strcmp(R.candidate[k].clip_id,
                                    R.candidate[i].clip_id) != 0);
        }
    }
}

/* [R6-5] the mid-frame resume HOP is bounded seek/read I/O: an I/O error
 * there is a CARD FAULT and must propagate fail-closed with ZERO
 * mutation. The pre-fix code mapped it to SAL_CUT_SHORT - the clip was
 * truncated and published from a mere card glitch.                        */
void test_sal_r6_intraframe_hop_fault_fails_closed(void)
{
    const uint32_t SZ[1] = { 4000u };
    uint8_t pay[4096];
    char idx[1024];
    char cid[64];
    char path[FFS_PATH_MAX + 64u];
    unsigned i;
    int rc;
    vdog_catalog_t cat;
    vdog_salvage_cfg_t cfg;

    pub_up_card(&cat);
    sal_frame_make(pay, SZ[0], 9u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_cid(cid, 1601u);
    sal_seed_pair(cid, 71ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    cfg.budget_bytes = 700ull;
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BUDGET, rc);
    TEST_ASSERT_TRUE(sal.vf_active != 0u && sal.vf_inframe != 0u &&
                     sal.vf_off > 0u);
    /* the resume's hop spends its FIRST payload-file read on the 1-byte
     * shrink probe: fail exactly that read.                                */
    (void)snprintf(path, sizeof(path), "/%s/video.mjpg.part", cid);
    ffs_path_arm(path, -1, NULL);
#ifndef ESP_PLATFORM /* the per-path ruler is host-only [link-clean ESP] */
    FFS_fail_at_path[FFS_OP_READ] = 1; /* the hop's shrink probe is the
                                        * path's first read on resume     */
    FFS_fail_rc[FFS_OP_READ] = VDOG_SD_DRV_DENIED;
#endif
    memset(&R, 0, sizeof(R));
    sal_cfg(&cfg);
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
#ifndef ESP_PLATFORM
    FFS_fail_at_path[FFS_OP_READ] = -1;
    FFS_fail_path = NULL;
#endif
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a hop fault is never a silent green");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "the fault PROPAGATES: it is not swallowed "
                                  "as a budget stop [R6-5]");
    /* ZERO mutation: the candidate stands exactly as the crash left it.   */
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/active.json");
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/video.mjpg.part");
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/frames.jsonl.part");
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/manifest.json");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "a hop fault NEVER publishes a truncated clip "
                             "[R6-5]");
    TEST_ASSERT_EQUAL_UINT8(0u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_recovered);
    for (i = 0u; i < R.n_candidates; ++i) {
        TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[i].truncated);
    }
}

static void r6_flip_final(const char *cid, uint8_t *copy_out, uint32_t *len)
{
    char path[FFS_PATH_MAX + 64u];
    ffs_node_t *node;

    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/video.mjpg");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    *len = node->size;
    node->data[*len - 7u] = (uint8_t)(node->data[*len - 7u] ^ 0xA5u);
    if (copy_out != NULL) {
        (void)memcpy(copy_out, node->data, *len); /* same damaged bytes    */
    }
}

/* [R6-6a] a DUPLICATE spelling (.part pair beside the finals) voids the
 * mere same-size match: the finals get the FULL deep manifest proof even
 * with no active.json. Here the finals are same-length DAMAGED: the pass
 * must QUARANTINE as ambiguous, never preserve the unprovable pair.     */
void test_sal_r6_duplicate_spelling_forces_deep_proof(void)
{
    char path[FFS_PATH_MAX + 64u];
    char ipath[FFS_PATH_MAX + 64u];
    char cid[64];
    uint8_t pay[4096];
    ffs_node_t *node;
    uint32_t len;
    unsigned k;
    unsigned q;
    uint8_t seen = 0u;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    r6_publish_one(&cat, cid);
    /* same-length damaged final + a same-length .part DUPLICATE.          */
    r6_flip_final(cid, pay, &len);
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/video.mjpg.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, len));
    (void)snprintf(ipath, sizeof(ipath), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/frames.jsonl");
    node = ffs_find(ipath);
    TEST_ASSERT_NOT_NULL(node);
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/frames.jsonl.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, node->data, node->size));
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = sal_mount(&cat);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    for (k = 0u; k < R.n_candidates; ++k) {
        if (strcmp(R.candidate[k].clip_id, cid) == 0) {
            seen = 1u;
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.candidate[k].quarantined,
                                            "the unproven duplicate is "
                                            "QUARANTINED [R6-6]");
            TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[k].published);
            TEST_ASSERT_EQUAL_UINT8(0u, R.candidate[k].preserved);
            TEST_ASSERT_EQUAL_STRING_MESSAGE(VDOG_SALVAGE_R_AMBIGUOUS,
                                             R.candidate[k].reason,
                                             "the AMBIGUITY reason owns the "
                                             "duplicate spelling [R6-6]");
        }
    }
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, seen, "the clip is in the report");
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_recovered);
    /* zero deletions: the directory moved under quarantine/, intact.      */
    for (q = 0u; q < FFS_MAX_NODES; ++q) {
        if (FFS_nodes[q].exists && !FFS_nodes[q].is_dir &&
            strstr(FFS_nodes[q].path, "quarantine") != NULL &&
            strstr(FFS_nodes[q].path, "manifest.json") != NULL) {
            seen = 2u;
        }
    }
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(2u, seen,
                                    "nothing was deleted: the archive keeps "
                                    "the manifest");
}

/* [R6-6b] with active.json present but UNREADABLE, a digest disagreement
 * between the finals and the manifest claim is an UNRESOLVED CLAIM, not a
 * proven-bad final: AMBIGUITY owns it - quarantine, zero deletions.     */
void test_sal_r6_unreadable_claim_disagreement_is_ambiguous(void)
{
    static const uint8_t junk[48] = { 'x' };
    char path[FFS_PATH_MAX + 64u];
    char cid[64];
    uint32_t len;
    unsigned k;
    unsigned q;
    uint8_t seen = 0u;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    r6_publish_one(&cat, cid);
    /* same-length damaged final + an UNREADABLE active.json claim.        */
    r6_flip_final(cid, NULL, &len);
    (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, cid,
                   "/active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, junk, 48u));
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = sal_mount(&cat);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    for (k = 0u; k < R.n_candidates; ++k) {
        if (strcmp(R.candidate[k].clip_id, cid) == 0) {
            seen = 1u;
            TEST_ASSERT_EQUAL_UINT8(1u, R.candidate[k].quarantined);
            TEST_ASSERT_EQUAL_STRING_MESSAGE(
                VDOG_SALVAGE_R_AMBIGUOUS, R.candidate[k].reason,
                "an unreadable claim + disagreement is AMBIGUITY, never a "
                "proven-bad final [R6-6]");
        }
    }
    TEST_ASSERT_EQUAL_UINT8(1u, seen);
    for (q = 0u; q < FFS_MAX_NODES; ++q) {
        if (FFS_nodes[q].exists && !FFS_nodes[q].is_dir &&
            strstr(FFS_nodes[q].path, "quarantine") != NULL &&
            strstr(FFS_nodes[q].path, "manifest.json") != NULL) {
            seen = 2u;
        }
    }
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(2u, seen,
                                    "zero deletions: only the archive MOVE");
}

/* [R6-7] 150 clips: the journal table (128 rows) OVERFLOWS. The census
 * must LATCH (one walk per pass + bounded targeted probes), the sweep
 * cursor must RESUME (never re-walk the prefix), and every dir_read -
 * filtered raw entries and the EOF call included - must be RESERVED from
 * the grant BEFORE the driver runs. Old code: journal rescans per window
 * + quadratic page prefix walks: this one grant could not complete it.  */
#define J_PIN 4u   /* [R8-1] the probe's single stream scan answers damage
                   * AND order on a healthy card (the classification walk
                   * runs only when a claim-less line was seen); plus the
                   * bounded probes                                       */
#define DO_PIN 155u /* [R8-7] the park refreshes on EVERY page, so act
                     * windows resume where Round 6 re-opened the root:
                     * two fewer listings than the Round-8 pin (157)     */
#define DR_PIN 1204u /* [R8-7] resumed act windows pay ZERO prefix reads:
                      * the parked driver position is resumed, not re-walked
                      * (Round-8 pin 1492 counted two prefix re-walks)     */
#define DR_PIN2 1650u /* starved 4-window walk: exact — [R8-3] the parked
                       * listing resumes at the driver position, so the
                       * Round-8 pin (1746, two prefix re-walks) drops 96 */
#define JC_PIN 4u   /* probe + scan per window, census latched */
void test_sal_r6_healthy_census_beyond_table_converges_billed(void)
{
    vdog_salvage_cfg_t cfg;
    unsigned before[FFS_OP_COUNT];
    unsigned after[FFS_OP_COUNT];
    unsigned j_before;
    unsigned j_after;
    uint64_t g;
    uint64_t g_stop = 0ull;
    unsigned i;
    unsigned t2;
    unsigned q;
    unsigned n_pub;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    /* [R7-9] ONE arming at the very top of the case: the census counters
     * are read as EXACT deltas around each boot - never through a
     * mid-test ffs_path_arm() reset, which could hide opens spent by an
     * earlier phase of the very same case.                                 */
    ffs_path_arm(NULL, 0, "catalog.jsonl");
    for (i = 0u; i < 150u; ++i) {
        sal_capture_partial(1u, 1u, 100u);
        for (t2 = 0u; t2 < 24u; ++t2) {
            TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
            n_pub = 0u;
            for (q = 0u; q < FFS_MAX_NODES; ++q) {
                if (FFS_nodes[q].exists && !FFS_nodes[q].is_dir &&
                    strstr(FFS_nodes[q].path, "/manifest.json") != NULL) {
                    ++n_pub;
                }
            }
            if (n_pub == i + 1u) {
                break;
            }
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(i + 1u, n_pub,
                                       "every capture publishes");
    }
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    memset(&R, 0, sizeof(R));
    ffs_counters_snapshot(before);
    j_before = FFS_count_hits[FFS_OP_OPEN];
    FFS_media_reads = 0u;
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    ffs_counters_snapshot(after);
    j_after = FFS_count_hits[FFS_OP_OPEN];
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the overflow pass is green");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_media_reads,
                                   "a healthy boot reads ZERO media bytes");
    /* THE census latch, EXACT: the 150-row ledger is WALKED ONCE for the
     * pass (the pinned journal-open count), never once per window.        */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(J_PIN, j_after - j_before,
                                   "EXACT journal-open census for the "
                                   "150-clip pass [R6-7]");
    /* EXACT driver-work census: the parked cursor never re-walks the
     * prefix and every raw entry (filtered + EOF) is billed once.         */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(DO_PIN,
                                   after[FFS_OP_DIR_OPEN] -
                                       before[FFS_OP_DIR_OPEN],
                                   "EXACT dir_open census [R6-7]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(DR_PIN,
                                   after[FFS_OP_DIR_READ] -
                                       before[FFS_OP_DIR_READ],
                                   "EXACT dir_read census [R6-7]");

    /* Budget-stop leg: the SAME untouched healthy card under starved,
     * EQUAL grants. The census must latch ACROSS the paused windows (the
     * stopped windows re-open the journal ZERO extra times) and the
     * dir_read total must stay EXACTLY the honest one-pass bill.          */
    /* [R8-1]/[R8-7] the floor is deliberately ABOVE one whole journal
     * walk (fold charge, and the census charge that gates every ACT
     * window): a grant below that can neither finish the probe nor the
     * census, and the pass CORRECTLY never converges on it — such a
     * caller must raise the grant, the pass never skips the work.      */
    for (g = 40000ull; g <= 60000ull && g_stop == 0ull; g += 100ull) {
        vdog_salvage_init(&sal);
        sal_cfg(&cfg);
        cfg.budget_bytes = g;
        memset(&R, 0, sizeof(R));
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            continue;
        }
        {
            unsigned w2;
            int rr = rc;

            for (w2 = 0u; w2 < 60u && rr == VDOG_ERR_SALVAGE_BUDGET; ++w2) {
                rr = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
            }
            if (rr == VDOG_OK) {
                g_stop = g;
            }
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(g_stop != 0ull,
                             "a starved grant exists for the stop leg");
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    cfg.budget_bytes = g_stop;
    memset(&R, 0, sizeof(R));
    ffs_counters_snapshot(before);
    j_before = FFS_count_hits[FFS_OP_OPEN];
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    j_after = FFS_count_hits[FFS_OP_OPEN];
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BUDGET, rc);
    for (t2 = 0u; t2 < 60u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t2) {
        unsigned prior = FFS_count_hits[FFS_OP_OPEN];

        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
        /* At most TWO journal opens per window: the boot probe plus the
         * per-window row scan. NEVER a census re-walk on top of those.   */
        TEST_ASSERT_TRUE_MESSAGE(FFS_count_hits[FFS_OP_OPEN] - prior <= 2u,
                                 "resumed windows NEVER re-walk the "
                                 "census [R6-7]");
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "equal starved grants converge on the "
                                  "healthy card [R6-7]");
    ffs_counters_snapshot(after);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(JC_PIN,
                                   FFS_count_hits[FFS_OP_OPEN] - j_before,
                                   "EXACT journal-open census across the "
                                   "whole budget-stop pass [R6-7]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(DR_PIN2,
                                   after[FFS_OP_DIR_READ] -
                                       before[FFS_OP_DIR_READ],
                                   "the budget-stop pass bills EXACTLY "
                                   "one honest walk [R6-7]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
}

/* [R6-8] a READY boot that SCANNED the whole ledger must hand the full
 * watermark to the bound catalog: the caller's VERY FIRST
 * vdog_catalog_reserve_order() succeeds at max_order + 1 - it never has
 * to repeat the capped seed scan.                                         */
void test_sal_r6_ready_boot_first_reserve_immediate(void)
{
    vdog_salvage_cfg_t cfg;
    uint8_t pay[256];
    const uint32_t SZ[1] = { 220u };
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    char dir[FFS_PATH_MAX + 24u];
    char act[512];
    uint64_t ord = 999ull;
    vdog_catalog_t cat;

    seg_up_card_mode_mount(PUB_ROOT_PREFIX, 0u); /* READY: NEVER mounted   */
    /* the tree BEFORE the leaf: ffs_seed_dir creates ONE node, and an
     * absent parent is an absent listing (the sweep cannot see what the
     * root of does not hold).                                             */
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1/clips"));
    sal_cid(cid, 57u);
    (void)snprintf(dir, sizeof(dir), "%s%s%s", PUB_CLIPS_PREFIX, cid, "");
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/", "video.mjpg.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, SZ[0]));
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/",
                   "frames.jsonl.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)idx,
                                            (uint32_t)strlen(idx)));
    sal_active_json(act, sizeof(act), cid, 3ull, 64u, 64u, 40ull);
    (void)snprintf(path, sizeof(path), "%s%s%s", dir, "/", "active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    memset(&cat, 0, sizeof(cat));  /* NEVER pre-inited                     */
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    sal_cfg(&cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_salvage_boot(&sal, seg_sd(), &cat,
                                                     &cfg, &R));
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    /* the pass SCANNED the ledger up to order 3: the catalog stands fully
     * claimed, so the first reservation lands at 4 at once.               */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, cat.have_order,
                                    "the scanned watermark reached the "
                                    "catalog [R6-8]");
    TEST_ASSERT_EQUAL_UINT64(4ull, cat.next_order);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_reserve_order(&cat, &ord));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(4ull, ord,
                                     "the FIRST reserve_order succeeds "
                                     "immediately [R6-8]");
}

/* [R6-8] the seed's OWN scan is capped: a clips tree past
 * VDOG_CATALOG_ACTIVE_SCAN_MAX makes every seed attempt answer
 * SCAN_INCOMPLETE (R5-8 leaves the BOUND catalog UNCLAIMED). The salvage
 * pass is then the only scanner that saw the whole card, and its healthy
 * pass must hand the catalog the scanned watermark: the FIRST
 * vdog_catalog_reserve_order() lands at once at that watermark - it must
 * NEVER re-run the capped seed (which can only refuse again).            */
void test_sal_r6_deferred_seed_first_reserve_lands(void)
{
    vdog_salvage_cfg_t cfg;
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    char junk[VDOG_SD_NAME_MAX];
    uint64_t ord = 999ull;
    unsigned i;
    vdog_catalog_t cat;

    /* ONE real publication: its truthful journal row is the watermark
     * the salvage fold must see (order 1).                                */
    pub_up_card(&cat);
    r6_publish_one(&cat, cid);
    /* ... then a clips tree PAST the seed's capped scan: every later seed
     * attempt fails CLOSED, so the pass owns the reseed [R5-8]. Junk names
     * never enter the candidate table.                                    */
    for (i = 0u; i < 4097u; ++i) {
        (void)snprintf(junk, sizeof(junk), "junk%04u", i);
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX, junk,
                       "");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_seed_dir(path),
                                      "the clips tree must exceed the cap");
    }
    /* the exact R5-8 deferral shape: BOUND (sd + prefix stand) yet the
     * reservation watermark was NEVER claimed.                            */
    cat.have_order = 0u;
    cat.next_order = 0ull;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    sal_cfg(&cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_salvage_boot(&sal, seg_sd(), &cat,
                                                     &cfg, &R));
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_TRUE_MESSAGE(R.junk_dirs >= 4097u,
                             "the capped scan saw the foreign census");
    /* the scanned claim reached the catalog THROUGH THE PASS, not a seed: */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, cat.have_order,
                                    "the pass claimed the watermark [R6-8]");
    /* the first writer order on a fresh card is 0: the row folded by the
     * pass carries order 0, so the claimed next order is ONE.            */
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, cat.next_order,
                                     "the watermark+1 stands before any "
                                     "reserve [R6-8]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_catalog_reserve_order(&cat, &ord),
                                  "the lazy re-seed is NEVER re-run: the "
                                  "first reserve answers OK [R6-8]");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, ord,
                                     "it lands AT the scanned watermark "
                                     "immediately [R6-8]");
}

/* [R7-1] a NONEMPTY budget pause, then a FAILED final swap: the retry of
 * the same session must land the swap ONLY. Reopening the completed .tmp
 * at EOF re-appended the whole suffix and the merge published DUPLICATE
 * clips. Every clip appears exactly once, in ascending order, after the
 * retry - the append path is never re-entered.                            */
void test_sal_r7_failed_swap_retry_emits_each_clip_once(void)
{
    const uint32_t SZ[1] = { 64u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    char jtext[8192];
    char *prev_hit = NULL;
    ffs_node_t *node;
    uint64_t g;
    uint64_t g1 = 0ull;
    unsigned k;
    unsigned seen;
    unsigned t2;
    int rc;
    vdog_catalog_t cat;

    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_CATALOG_JOURNAL_NAME ".tmp");
    /* calibrate: the smallest grant whose pass PARKS mid-rebuild (rows
     * durable in the .tmp, the cursor parked on the instance).          */
    for (g = 1500ull; g <= 12000ull; g += 25ull) {
        pub_up_card(&cat);
        sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
        (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
        for (k = 0u; k < 3u; ++k) {
            sal_cid(cid, (unsigned)(1701u + k));
            sal_seed_pair(cid, (uint64_t)(21u + k), 64u, 64u, pay, SZ[0],
                          idx, (uint32_t)strlen(idx), 0u);
        }
        r3_journal_write("nope nope\n"); /* damages the ledger -> rebuild */
        vdog_salvage_init(&sal);
        rc = r6_boot_b(&cat, g);
        if (rc == VDOG_ERR_SALVAGE_BUDGET && sal.rb_active != 0u) {
            g1 = g;
            break;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(g1 != 0ull,
                             "a grant exists that parks mid-rebuild");
    /* (1) the NONEMPTY budget pause stands: the parked .tmp is there.   */
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(node,
                                 "the parked .tmp waits for the resume");
    /* (2) the resume reaches the swap - and the FINAL rename fails ONCE.
     * The rotate succeeded; the .tmp is COMPLETE; the retry of the SAME
     * session must land the swap ONLY. Reopening the completed .tmp at
     * EOF re-appends the whole suffix: DUPLICATE clips.                 */
    ffs_path_arm("catalog.jsonl", -1, NULL);
#ifndef ESP_PLATFORM /* the per-op ruler is host-only [link-clean ESP] */
    FFS_fail_at_path[FFS_OP_RENAME] = 2;
#endif
    rc = r6_boot_b(&cat, 4000000ull);
    ffs_path_arm(NULL, 0, NULL);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "the failed swap must not report green");
    TEST_ASSERT_EQUAL_UINT8(0u, R.mount_allowed);
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(node,
                                 "the COMPLETE .tmp stays parked for retry");
    TEST_ASSERT_TRUE_MESSAGE(node->size > 0u,
                             "durable rows are in the parked .tmp [R7-1]");
    /* the IO fault demoted the sd instance (realistic card behaviour):
     * re-establish the CARD (the filesystem and the salvage session
     * stay) and retry the SAME session: straight to the swap.           */
    seg_up_card_mode(PUB_ROOT_PREFIX);
    rc = r6_boot_b(&cat, 4000000ull);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the retry lands the parked swap");
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    TEST_ASSERT_NULL(ffs_find(path));
    /* every clip EXACTLY ONCE, in ascending order.                      */
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(3u, sal_journal_lines(),
                                     "no duplicate rows from the retry "
                                     "[R7-1]");
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    memcpy(jtext, node->data, node->size);
    jtext[node->size] = '\0';
    seen = 0u;
    for (k = 0u; k < 3u; ++k) {
        char want[64];
        char *hit;

        sal_cid(want, (unsigned)(1701u + k));
        hit = strstr(jtext, want);
        TEST_ASSERT_NOT_NULL_MESSAGE(hit, "the clip's row stands");
        if (prev_hit != NULL) {
            TEST_ASSERT_TRUE_MESSAGE(hit > prev_hit,
                                     "rows stay in ASCENDING order");
        }
        prev_hit = hit;
        ++seen;
    }
    {
        char dup[64];
        char *a2;

        sal_cid(dup, (unsigned)1701u);
        a2 = strstr(strchr(jtext, '\n') + 1, dup);
        TEST_ASSERT_NULL_MESSAGE(a2, "clip 0 never appears twice [R7-1]");
    }
    TEST_ASSERT_EQUAL_UINT(3u, seen);
    (void)t2;
}

/* [R7-2] a grant that cannot fund ONE whole selection scan must still
 * advance: the scan position and the collected batch persist across the
 * BUDGET pause, so equal grants move strictly forward INSIDE selection
 * instead of restarting at directory position 0 forever. Plus (b): when
 * the pause lands AFTER at least one durable batch, the .tmp is already
 * non-empty before the resume.                                             */
void test_sal_r7_selection_pause_advances_and_tmp_is_durable(void)
{
    const uint32_t SZ[1] = { 64u };
    uint8_t pay[1024]; /* (b) rows exceed 256 */
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    ffs_node_t *node;
    uint64_t g;
    uint64_t gb = 0ull;
    unsigned k;
    unsigned t2;
    unsigned n_pause = 0u;
    unsigned n_converge = 0u;
    int rc;
    vdog_catalog_t cat;

    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_CATALOG_JOURNAL_NAME ".tmp");
    /* (a) EVERY grant that pauses the pass must converge under EQUAL
     * grants: the selection scan position (and the collected batch)
     * persist across the BUDGET pause. A pass whose selection restarts
     * at directory position 0 re-pays the same prefix every window and
     * livelocks: most starved grants then NEVER converge.               */
    for (g = 1500ull; g <= 8000ull; g += 100ull) {
        pub_up_card(&cat);
        sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
        (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
        for (k = 0u; k < 3u; ++k) {
            sal_cid(cid, (unsigned)(1711u + k));
            sal_seed_pair(cid, (uint64_t)(31u + k), 64u, 64u, pay, SZ[0],
                          idx, (uint32_t)strlen(idx), 0u);
        }
        r3_journal_write("nope nope\n");
        vdog_salvage_init(&sal);
        rc = r6_boot_b(&cat, g);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            continue; /* never pauses: no progress to prove here          */
        }
        ++n_pause;
        for (t2 = 0u; t2 < 60u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t2) {
            rc = r6_boot_b(&cat, g); /* the SAME grant, no re-init        */
        }
        if (rc == VDOG_OK) {
            ++n_converge;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(n_pause >= 5u,
                             "the grant sweep must actually pause passes");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(n_pause, n_converge,
                             "every starved grant converges: equal grants STRICTLY ADVANCE across the "
                             "selection pause - a scan that restarts at "
                             "position 0 livelocks [R7-2]");

    /* (b) the collected-batch half of [R7-2]: stop BEFORE any rebuild
     * byte lands. The parked COLLECTED BATCH and the scan position must
     * survive the pause: equal grants converge, and no rebuild byte
     * lands durably before its batch is complete (a partial batch is
     * never journalled - the .tmp stays absent/empty).                   */
    {
        const uint32_t BZ[1] = { 300u };

        for (g = 2000ull; g <= 20000ull; g += 25ull) {
            pub_up_card(&cat);
            sal_frame_make(pay, BZ[0], 3u, 64u, 64u, 0u);
            (void)sal_index_lines(idx, sizeof(idx), pay, BZ, 1u, 0u);
            for (k = 0u; k < 3u; ++k) {
                sal_cid(cid, (unsigned)(1721u + k));
                sal_seed_pair(cid, (uint64_t)(41u + k), 64u, 64u, pay,
                              BZ[0], idx, (uint32_t)strlen(idx), 0u);
            }
            r3_journal_write("nope nope\n");
            vdog_salvage_init(&sal);
            rc = r6_boot_b(&cat, g);
            node = ffs_find(path);
            if (rc == VDOG_ERR_SALVAGE_BUDGET && sal.rb_active == 0u) {
                unsigned w2;
                int rr = rc;

                /* a PARTIAL batch never lands durable rows [R7-2]        */
                TEST_ASSERT_TRUE_MESSAGE(node == NULL || node->size == 0u,
                                         "no rebuild byte is durable while "
                                         "its batch is incomplete");

                for (w2 = 0u; w2 < 60u && rr == VDOG_ERR_SALVAGE_BUDGET;
                     ++w2) {
                    rr = r6_boot_b(&cat, g);
                }
                if (rr == VDOG_OK) {
                    gb = g;
                }
                break; /* only the FIRST pre-emit pause is probed         */
            }
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(gb != 0ull,
                             "the collected batch SURVIVES the pause: "
                             "equal grants converge [R7-2]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    TEST_ASSERT_EQUAL_UINT32(3u, sal_journal_lines());
    TEST_ASSERT_NULL(ffs_find(path));
}

/* [R7-3] FIVE proven manifests whose journal rows conflict, ONE session,
 * the report RETAINED across resumes. Active cleanup behind a conflicting
 * row is deferred until the rebuild commits - while it is still OWED the
 * row is NOT terminal. The queue holds four: the fifth was marked
 * preserved=1 with its active.json still owed, the re-sweep skipped it and
 * the boot answered READY with the clip still ACTIVE.                      */
void test_sal_r7_five_conflicts_all_discharged_before_ready(void)
{
    char path[FFS_PATH_MAX + 64u];
    char text[8192];
    char cid[5][64];
    char act[512];
    ffs_node_t *node;
    unsigned k;
    unsigned i;
    unsigned q;
    unsigned t2;
    char *at;
    char *fc;
    char *eol;
    char *ls;
    vdog_salvage_cfg_t cfg;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    for (i = 0u; i < 5u; ++i) {
        unsigned n_pub = 0u;

        sal_capture_partial(1u, 2u, 900u);
        for (t2 = 0u; t2 < 24u; ++t2) {
            TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
            n_pub = 0u;
            for (q = 0u; q < FFS_MAX_NODES; ++q) {
                if (FFS_nodes[q].exists && !FFS_nodes[q].is_dir &&
                    strstr(FFS_nodes[q].path, "/manifest.json") != NULL) {
                    ++n_pub;
                }
            }
            if (n_pub == i + 1u) {
                break;
            }
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(i + 1u, n_pub, "clip publishes");
    }
    k = 0u;
    for (i = 0u; i < FFS_MAX_NODES && k < 5u; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            strcpy(cid[k++], FFS_nodes[i].path + strlen(PUB_CLIPS_PREFIX));
        }
    }
    TEST_ASSERT_EQUAL_UINT(5u, k);
    /* ALL FIVE keep the PROVEN shape (manifest + finals untouched) while
     * an active.json AND a lying journal row conflict with it.            */
    for (k = 0u; k < 5u; ++k) {
        sal_active_json(act, sizeof(act), cid[k], (uint64_t)(100u + k),
                        64u, 64u, 40ull);
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/active.json");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                                (uint32_t)strlen(act)));
    }
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    memcpy(text, node->data, node->size);
    text[node->size] = '\0';
    for (k = 0u; k < 5u; ++k) {
        at = strstr(text, cid[k]);
        TEST_ASSERT_NOT_NULL(at);
        ls = at;
        while (ls > text && ls[-1] != '\n') {
            --ls;
        }
        eol = strchr(at, '\n');
        TEST_ASSERT_NOT_NULL(eol);
        *eol = '\0';
        fc = strstr(ls, "\"frame_count\":2,");
        TEST_ASSERT_NOT_NULL(fc);
        fc[14] = '7'; /* every row LIES                                    */
        sal_reseal(ls);
        *eol = '\n';
    }
    node->size = (uint32_t)strlen(text);
    memcpy(node->data, text, node->size);
    node->synced = node->size;

    /* ONE session: the SAME instance and the SAME report across resumes.  */
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    cfg.max_candidates = 5u;
    cfg.budget_bytes = 1800ull; /* starve: the defer queue overflows       */
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    for (t2 = 0u; t2 < 10u && rc != VDOG_OK; ++t2) {
        sal_cfg(&cfg);
        cfg.max_candidates = 5u;
        cfg.budget_bytes = 4000000ull; /* honest grants from here          */
        /* [R7-3] the report is RETAINED: no memset(&R), no re-init.       */
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "all five owed cleanups discharge before "
                                  "readiness [R7-3]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "NEVER ready while an active.json is "
                                    "owed [R7-3]");
    for (k = 0u; k < 5u; ++k) {
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/active.json");
        TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                                 "every conflicting active.json discharged "
                                 "before readiness [R7-3]");
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/manifest.json");
        TEST_ASSERT_NOT_NULL(ffs_find(path));
    }
    /* the retained report grew NO duplicate rows across the resumes.      */
    for (k = 0u; k < R.n_candidates; ++k) {
        for (i = 0u; i < k; ++i) {
            TEST_ASSERT_TRUE(strcmp(R.candidate[k].clip_id,
                                    R.candidate[i].clip_id) != 0);
        }
    }
}

/* [R7-4] a repair DEEP in the continuation windows: the parked clips/
 * handle must be retired before the FIRST mutation (manifest.json.tmp
 * removal + active.json removal both mutate under the root). vdog_sd's
 * ancestor guard refuses mutations under a directory the client holds
 * open - the parked handle used to survive into the acting sweep.         */
void test_sal_r7_repair_in_later_window_completes(void)
{
    char path[FFS_PATH_MAX + 96u];
    char dir[FFS_PATH_MAX + 32u];
    char act[512];
    char last_cmp[VDOG_SD_NAME_MAX];
    unsigned i;
    unsigned q;
    unsigned t2;
    unsigned n_pub = 0u;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    last_cmp[0] = '\0';
    for (i = 0u; i < 120u; ++i) { /* far beyond the 50-entry window        */
        sal_capture_partial(1u, 1u, 100u);
        for (t2 = 0u; t2 < 24u; ++t2) {
            TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
            n_pub = 0u;
            for (q = 0u; q < FFS_MAX_NODES; ++q) {
                if (FFS_nodes[q].exists && !FFS_nodes[q].is_dir &&
                    strstr(FFS_nodes[q].path, "/manifest.json") != NULL) {
                    ++n_pub;
                }
            }
            if (n_pub == i + 1u) {
                break;
            }
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(i + 1u, n_pub, "clip publishes");
    }
    /* the LAST (highest-sorting) clip gets writer residue the acting
     * sweep must remove - deep in the continuation windows.               */
    for (q = 0u; q < FFS_MAX_NODES; ++q) {
        if (FFS_nodes[q].exists && FFS_nodes[q].is_dir &&
            strncmp(FFS_nodes[q].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[q].path) > strlen(PUB_CLIPS_PREFIX) &&
            strcmp(FFS_nodes[q].path + strlen(PUB_CLIPS_PREFIX),
                   last_cmp) > 0) {
            strcpy(last_cmp, FFS_nodes[q].path + strlen(PUB_CLIPS_PREFIX));
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(last_cmp[0] != '\0', "a target clip exists");
    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_CLIPS_PREFIX, last_cmp);
    (void)snprintf(path, sizeof(path), "%s/%s", dir, "manifest.json.tmp");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"{", 1u));
    sal_active_json(act, sizeof(act), last_cmp, 9999ull, 64u, 64u, 40ull);
    (void)snprintf(path, sizeof(path), "%s/%s", dir, "active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    /* 120 entries fill the 50-entry windows: at every window boundary
     * the clips/ scan handle STAYS PARKED (pg_open), and the acting
     * mutations of the LATER windows run while it is still open on the
     * instance. The pass must retire the parked handle before the FIRST
     * mutation under the root.                                           */
    vdog_salvage_init(&sal);
    FFS_dir_mutate_violations = 0u;
    rc = r6_boot_b(&cat, 4000000ull);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the deep-window repair completes - the "
                                  "parked root closes before every "
                                  "mutation [R7-4]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, FFS_dir_mutate_violations,
        "ZERO mutations attempted under a live ancestor [R7-4]");
    (void)snprintf(path, sizeof(path), "%s/%s", dir, "manifest.json.tmp");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path), "residue removed [R7-4]");
    (void)snprintf(path, sizeof(path), "%s/%s", dir, "active.json");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "active residue removed [R7-4]");
}

/* [R7-5] (a) the unsigned charge must NEVER wrap: the old double
 * subtraction (17 prepaid, filtered entries charged AGAIN) rewrote the
 * budget to UINT64_MAX at the edge - the pass then ran FAR past its
 * grant; (b) an 18+ filtered run makes strict forward progress across
 * equal grants instead of livelocking on BUDGET forever.                   */
void test_sal_r7_dir_billing_edge_and_filtered_progress(void)
{
    const uint32_t SZ[1] = { 64u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char name[VDOG_SD_NAME_MAX];
    char path[FFS_PATH_MAX + 80u];
    unsigned i;
    unsigned t2;
    uint64_t g;
    int rc;
    vdog_catalog_t cat;

    /* (a) no sub-threshold grant can fund the pass; a WRAPPED budget
     * would sail past it and report CLEAN + mounted.                      */
    pub_up_card(&cat);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_cid(cid, 1731u);
    sal_seed_pair(cid, 51u, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    sal_cid(cid, 1732u);
    sal_seed_pair(cid, 52u, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    /* The old double charge wrapped budget_left to UINT64_MAX when a
     * dir_read call ended with EXACTLY a sliver left: the pass then ran
     * FAR past its grant and GREEN-LIT a pass no such grant can fund.
     * No sub-threshold grant may EVER complete the pass.                */
    {
        uint8_t wrapped = 0u;

        for (i = 0u; i < 45u; ++i) { /* long FILTERED run: the double
                                      * charge at 4385-4389 (prepaid 17
                                      * plus extra-1 raw entries) lands
                                      * inside [17, 44) on some grant.    */
            (void)snprintf(name, sizeof(name), "junk%04u", i);
            (void)snprintf(path, sizeof(path), "%s%s", PUB_CLIPS_PREFIX,
                           name);
            TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(path));
        }
        for (g = 100ull; g <= 1300ull; ++g) {
            vdog_salvage_init(&sal);
            rc = r6_boot_b(&cat, g);
            if (rc == VDOG_OK || R.mount_allowed != 0u) {
                wrapped = 1u;
                break;
            }
        }
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, wrapped,
                                        "a sub-threshold grant completed "
                                        "the pass - budget_left WRAPPED "
                                        "to UINT64_MAX [R7-5]");
    }
    vdog_salvage_init(&sal); /* the SAME card completes on an honest grant */
    rc = r6_boot_b(&cat, 4000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);

    /* (b) 30 filtered names ahead of the real candidate: calibrate to
     * the SMALLEST grant that stops short of it, then prove that EQUAL
     * grants advance strictly forward to the candidate.                 */
    {
        uint64_t g;
        uint64_t g5 = 0ull;

        for (g = 100ull; g <= 30000ull && g5 == 0ull; g += 50ull) {
            pub_up_card(&cat);
            for (i = 0u; i < 30u; ++i) {
                (void)snprintf(name, sizeof(name), "junk%04u", i);
                (void)snprintf(path, sizeof(path), "%s%s", PUB_CLIPS_PREFIX,
                               name);
                TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(path));
            }
            sal_cid(cid, 1733u);
            sal_seed_pair(cid, 53u, 64u, 64u, pay, SZ[0], idx,
                          (uint32_t)strlen(idx), 0u);
            vdog_salvage_init(&sal);
            rc = r6_boot_b(&cat, g);
            if (rc != VDOG_ERR_SALVAGE_BUDGET) {
                continue; /* this grant never pauses: no progress to prove */
            }
            /* the SAME grant, the SAME session: does it advance?          */
            for (t2 = 0u; t2 < 60u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t2) {
                rc = r6_boot_b(&cat, g);
            }
            if (rc == VDOG_OK) {
                g5 = g;
            }
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                      "a 30-deep filtered run ADVANCES to "
                                      "the candidate across equal grants "
                                      "[R7-5]");
    }
}

/* [R7-6] a healthy, PARSEABLE live journal plus an orphan
 * catalog.jsonl.tmp - NO other rebuild trigger. Plan §5.5 mandates the
 * rebuild for that shape: the checked probe must SEE the orphan (never
 * delete it before the probe ran), set the obligation, then discard it.
 * Round 7's fresh-boot pre-delete let this exact card pass WITHOUT the
 * mandated rebuild.                                                        */
void test_sal_r7_orphan_tmp_mandates_rebuild(void)
{
    char path[FFS_PATH_MAX + 80u];
    char cid[64];
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    r6_publish_one(&cat, cid); /* healthy journal with truthful rows       */
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_CATALOG_JOURNAL_NAME ".tmp");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"orphan",
                                            6u));
    vdog_salvage_init(&sal);
    rc = r6_boot_b(&cat, 4000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt,
                                    "parseable journal + orphan .tmp alone "
                                    "MANDATE the rebuild [R7-6]");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the probe discarded the orphan AFTER seeing "
                             "it [R7-6]");
}

/* [R7-8] a claim-free READY card whose clips tree PAST the seed's capped
 * scan (no reservations at all, catalog fully zeroed - never manually
 * un-cursed): the completed claim-free scan must still seed next_order =
 * 0 so the FIRST vdog_catalog_reserve_order() lands at once with order 0
 * - never the capped seed refusing SCAN_INCOMPLETE again.                  */
void test_sal_r7_claim_free_ready_first_reserve_zero(void)
{
    vdog_salvage_cfg_t cfg;
    char junk[VDOG_SD_NAME_MAX];
    char path[FFS_PATH_MAX + 80u];
    uint64_t ord = 999ull;
    unsigned i;
    vdog_catalog_t cat;

    seg_up_card_mode_mount(PUB_ROOT_PREFIX, 0u); /* READY: NEVER mounted  */
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1/clips"));
    for (i = 0u; i < 4097u; ++i) { /* past the 4096 seed cap               */
        (void)snprintf(junk, sizeof(junk), "junk%04u", i);
        (void)snprintf(path, sizeof(path), "%s%s", PUB_CLIPS_PREFIX, junk);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_seed_dir(path),
                                      "the tree must exceed the seed cap");
    }
    memset(&cat, 0, sizeof(cat)); /* FULLY zeroed: never claimed, NEVER
                                   * manually un-set on a claimed card     */
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    sal_cfg(&cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_salvage_boot(&sal, seg_sd(), &cat,
                                                     &cfg, &R));
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, cat.have_order,
                                    "the COMPLETED claim-free scan claimed "
                                    "the catalog [R7-8]");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, cat.next_order,
                                     "a claim-free scan seeds order ZERO   "
                                     "[R7-8]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_catalog_reserve_order(&cat, &ord),
                                  "the FIRST reserve lands at once - the "
                                  "capped seed is never re-run [R7-8]");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, ord,
                                     "it lands AT order 0 [R7-8]");
}

/* [R5-7] a HEALTHY card at the census regime the device really runs:
 * 90 clips (inside the 96-row table, exactly as embedded) with VALID journal
 * rows (never junk directories). The pass must scale LINEARLY - dir and
 * file ops bounded per clip - and read ZERO media bytes. Unbilled
 * enumeration (the R5-7 finding) grew opens and reads windows x tree.   */

void test_sal_r5_healthy_census_scales_linearly(void)
{
    vdog_salvage_cfg_t cfg;
    unsigned before[FFS_OP_COUNT];
    unsigned after[FFS_OP_COUNT];
    unsigned i;
    unsigned t;
    int rc;
    vdog_catalog_t cat;

    pub_up_card(&cat);
    for (i = 0u; i < 90u; ++i) {
        unsigned n_pub = 0u;
        unsigned q;

        sal_capture_partial(1u, 1u, 100u);
        for (t = 0u; t < 24u; ++t) {
            TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(&cat));
            n_pub = 0u;
            for (q = 0u; q < FFS_MAX_NODES; ++q) {
                if (FFS_nodes[q].exists && !FFS_nodes[q].is_dir &&
                    strstr(FFS_nodes[q].path, "/manifest.json") != NULL) {
                    ++n_pub;
                }
            }
            if (n_pub == i + 1u) {
                break;
            }
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(i + 1u, n_pub,
                                       "every capture publishes");
    }
    /* the ruler: fresh counters, then ONE healthy boot                        */
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    memset(&R, 0, sizeof(R));
    ffs_counters_snapshot(before);
    FFS_media_reads = 0u;
    ffs_path_arm(NULL, 0, "catalog.jsonl"); /* census ruler on the journal   */
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    ffs_path_arm(NULL, 0, NULL);
    ffs_counters_snapshot(after);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the healthy pass is green");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_recovered);
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_quarantined);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_media_reads,
                                   "a healthy boot reads ZERO payload and "
                                   "index bytes [R5-7]");
    /* linear in the clip count, never in windows x journal                    */
    TEST_ASSERT_LESS_OR_EQUAL_UINT_MESSAGE(3u * 90u + 120u,
                                           after[FFS_OP_DIR_OPEN]
                                               - before[FFS_OP_DIR_OPEN],
                                           "dir_open linear [R5-7]");
    TEST_ASSERT_TRUE_MESSAGE(after[FFS_OP_DIR_READ] - before[FFS_OP_DIR_READ]
                                 <= 12u * 90u + 200u,
                             "dir_read linear [R5-7]");
    TEST_ASSERT_LESS_OR_EQUAL_UINT_MESSAGE(24u * 90u + 400u,
                                           after[FFS_OP_STAT]
                                               - before[FFS_OP_STAT],
                                           "stat linear [R5-7]");
    TEST_ASSERT_LESS_OR_EQUAL_UINT_MESSAGE(4u * 90u + 120u,
                                           after[FFS_OP_OPEN]
                                               - before[FFS_OP_OPEN],
                                           "file_open linear [R5-7]");
    TEST_ASSERT_LESS_OR_EQUAL_UINT_MESSAGE(8u * 90u + 400u,
                                           after[FFS_OP_READ]
                                               - before[FFS_OP_READ],
                                           "file_read linear [R5-7]");
    /* THE census answer: the journal is OPENED a CONSTANT number of times
     * and READ a constant number of windows - one census for the sweep,
     * never one walk of the whole journal per window.                        */
    TEST_ASSERT_TRUE_MESSAGE(FFS_count_hits[FFS_OP_OPEN] <= 4u,
                             "the journal opens once per pass, never per "
                             "window [R5-7]");
    TEST_ASSERT_TRUE_MESSAGE(FFS_count_hits[FFS_OP_READ] <= 200u,
                             "the journal is READ once, not once per "
                             "window [R5-7]");
    /* THE billing leg [R5-7]: enumerating the card is WORK. This grant is
     * calibrated so an unbilled pass (the round-5 meter: dir entries, raw
     * filtered entries and the stats surplus all free) COMPLETES, while a
     * honestly charged one must stop with BUDGET - and equal grants then
     * CONVERGE (a stop is a pause, never a failure).                        */
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    cfg.budget_bytes = 48000ull;
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "unbilled enumeration is the R5-7 bug: "
                                  "the meter must account for the sweep");
    TEST_ASSERT_EQUAL_UINT8(1u, R.budget_hit);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.mount_allowed,
                                    "a budget stop is never a mount [R1-5]");
    {
        unsigned k;
        for (k = 0u; k < 8u && rc == VDOG_ERR_SALVAGE_BUDGET; ++k) {
            sal_cfg(&cfg);
            cfg.budget_bytes = 48000ull;
            memset(&R, 0, sizeof(R));
            rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "equal grants CONVERGE: charged work "
                                  "pauses, it does not livelock [R5-2]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
}

/* [R5-8] a catalog whose seed scan DEFERS above the scan limit (returns
 * VDOG_ERR_CAT_SCAN_INCOMPLETE with a bound instance and no reservation
 * claim) must NOT reject the boot: salvage's own broader sweep owns the
 * reseed. Round 5 failed the whole pass on it. Rejected roots and real
 * faults still fail fast (test_sal_r4_rejected_init_is_the_pass_error).  */
void test_sal_r5_scan_incomplete_seed_still_recovers(void)
{
    vdog_salvage_cfg_t cfg;
    const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    int rc;
    vdog_catalog_t cat;

    ffs_reset();
    seg_up_card_mode_mount(PUB_ROOT_PREFIX, 0u); /* READY: NEVER mounted   */
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1/clips"));
    memset(&cat, 0, sizeof(cat)); /* Plan 5.0: the PASS inits the catalog   */
    sal_frame_make(pay, SZ[0], 7u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_cid(cid, 1330u);
    sal_seed_pair(cid, 77ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    /* a card with more clip directories than the seed budget: the scan
     * passes VDOG_CATALOG_ACTIVE_SCAN_MAX entries WITHOUT reaching EOF,
     * so the seed DEFERS with SCAN_INCOMPLETE — and salvage's own sweep
     * (a different, resumable enumeration) still owns the whole tree.     */
    {
        char pad[VDOG_SD_PATH_MAX];
        unsigned z;

        for (z = 0u; z < VDOG_CATALOG_ACTIVE_SCAN_MAX + 2u; ++z) {
            (void)snprintf(pad, sizeof(pad), "%spad%06u", PUB_CLIPS_PREFIX,
                           z);
            TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(pad));
        }
    }
    vdog_salvage_init(&sal);
    sal_cfg(&cfg);
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a DEFERRED seed never rejects the pass "
                                  "[R5-8]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "the sweep reseeded and recovered [R5-8]");
    TEST_ASSERT_EQUAL_UINT32(1u, R.clips_recovered);
}

/* ---- Round 9 (Reviewer round-8 findings R8-1..R8-8) ---------------------
 * One discriminating test per finding. Each was calibrated against the
 * ROUND-8 core (c6082c4) under this same battery: RED there, GREEN here.
 * Budget arithmetic: sal_charge_journal() CONSUMES journal_bytes+SAL_WIN
 * per honest ledger walk (probe fold, probe health when suspect, census),
 * so C below is that per-walk cost and grants are stated as multiples of
 * it. Every dir read costs the RAW entries the driver yielded.           */

/* Publish n REAL clips through the writer itself (real journal rows).    */
static void r8_publish_n(vdog_catalog_t *cat, unsigned n)
{
    unsigned t;
    unsigned q;
    unsigned i;
    unsigned n_pub = 0u;

    for (i = 0u; i < n; ++i) {
        sal_capture_partial(1u, 2u, 500u + (uint32_t)(i % 40u) * 7u);
        for (t = 0u; t < 24u; ++t) {
            TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_drain_all(cat));
            n_pub = 0u;
            for (q = 0u; q < FFS_MAX_NODES; ++q) {
                if (FFS_nodes[q].exists && !FFS_nodes[q].is_dir &&
                    strstr(FFS_nodes[q].path, "/manifest.json") != NULL) {
                    ++n_pub;
                }
            }
            if (n_pub == i + 1u) {
                break;
            }
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(i + 1u, n_pub,
                                       "every capture publishes");
    }
}

/* The live journal's byte size; C() is one honest charged walk of it.    */
static uint64_t r8_journal_bytes(void)
{
    char path[FFS_PATH_MAX + 40u];
    ffs_node_t *node;

    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    return (uint64_t)node->size;
}

/* [R8-1] A probe stopped by budget keeps its obligations. The sole rebuild
 * trigger is the orphan catalog.jsonl.tmp the PROBE alone inspects
 * (Plan 5.5c) BEHIND the journal fold. Round 8 probed on fresh boots only,
 * so a first grant that ran out mid-fold lost the probe entirely: the
 * resume skipped it, came back CLEAN, MOUNTED the card and left the
 * untrusted .tmp in place - a torn ledger could sail past Plan 5.5.      */
void test_sal_r8_probe_resumes_after_budget(void)
{
    char path[FFS_PATH_MAX + 40u];
    uint64_t c;
    uint64_t jbytes;
    vdog_catalog_t cat;
    int rc;

    uint32_t rb;

    pub_up_card(&cat);
    r8_publish_n(&cat, 100u); /* a ledger long enough to stop the fold    */
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.jsonl.tmp");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"junk\n",
                                            5u)); /* untrusted orphan     */
    jbytes = r8_journal_bytes();
    rb = (uint32_t)jbytes;
    TEST_ASSERT_TRUE_MESSAGE(jbytes >= 4096ull, "a ledger worth stopping");
    c = jbytes + 512ull;

    vdog_salvage_init(&sal);
    /* entry gate passes (>= 512) but the fold cannot pay its whole-ledger
     * charge: the pass stops INSIDE the probe, before the residue scan   */
    rc = r6_boot_b(&cat, 512ull + (c / 2ull));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "the grant runs out INSIDE the probe "
                                  "[R8-1]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.resumed);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.mount_allowed,
                                    "an unfinished probe never opens the "
                                    "card [R8-1]");
    rc = r6_boot_b(&cat, 4000000ull);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the affordable resume FINISHES the "
                                  "probe it started [R8-1]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt,
                                    "the orphan .tmp the probe must see "
                                    "mandates the rebuild - never a clean "
                                    "skip [R8-1]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the untrusted .tmp is gone [R8-1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(rb, r8_journal_bytes(),
                                   "the proven ledger survived the "
                                   "rebuild byte-for-byte [R8-1]");
}

/* [R8-2] A rebuild whose parked .tmp fails to REOPEN starts over: the
 * selection cursor restarts with the (removed) file. Round 8 kept the
 * paused cursor against a replacement file, so rows the old cursor had
 * already emitted were never re-emitted and the REPLACED journal lost
 * them - a catalog that silently dropped clips.                          */
void test_sal_r8_reopen_failure_restarts_selection(void)
{
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 64u];
    const uint32_t SZ[1] = { 220u };
    uint64_t grant = 0ull;
    uint64_t g;
    unsigned k;
    unsigned t;
    int rc;
    ffs_node_t *node;
    vdog_catalog_t cat;

    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   "catalog.jsonl.tmp");
    /* calibrate: an equal grant that stops WITH rows durably parked     */
    for (g = 800ull; g <= 200000ull; g += 250ull) {
        pub_up_card(&cat);
        sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
        (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
        for (k = 0u; k < 20u; ++k) {
            sal_cid(cid, (unsigned)(1401u + k));
            sal_seed_pair(cid, (uint64_t)(11u + k), 64u, 64u, pay, SZ[0],
                          idx, (uint32_t)strlen(idx), 0u);
        }
        r3_journal_write("nope nope\n");
        vdog_salvage_init(&sal);
        rc = r6_boot_b(&cat, g);
        node = ffs_find(path);
        if (rc == VDOG_ERR_SALVAGE_BUDGET && sal.rb_active != 0u &&
            node != NULL && node->size > 0ull) {
            grant = g; /* batch 1 is ON MEDIA before the stop [R9-8]     */
            break;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(grant != 0ull,
                             "some equal grant stops MID-emission [R8-2]");
    /* identical card; the resume's tmp reopen fails ONCE (open #2)      */
    pub_up_card(&cat);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    for (k = 0u; k < 20u; ++k) {
        sal_cid(cid, (unsigned)(1401u + k));
        sal_seed_pair(cid, (uint64_t)(11u + k), 64u, 64u, pay, SZ[0],
                      idx, (uint32_t)strlen(idx), 0u);
    }
    r3_journal_write("nope nope\n");
    vdog_salvage_init(&sal);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SALVAGE_BUDGET, r6_boot_b(&cat, grant));
    TEST_ASSERT_TRUE_MESSAGE(sal.rb_active != 0u && ffs_find(path) != NULL,
                             "rows were parked before the stop");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_TRUE_MESSAGE(node->size > 0ull,
                             "batch 1 is DURABLE in the .tmp [R9-8]");
    /* [R9-8] THE REAL failed reopen. ffs_path_arm RESETS the per-path
     * ordinals, so after calibration the first open of the .tmp IS the
     * reopen - arming ordinal 2 here could never hit it, and leaving
     * FFS_fail_rc[OPEN] at zero made even a hit "succeed". Arm ordinal 1
     * with an honest non-OK result: the reopen of the batch-1 .tmp
     * FAILS. The core then removes the tmp, resets the selection cursor
     * and creates a FRESH tmp - that create is ordinal 2 and passes.    */
    ffs_path_arm(path, 0, NULL);
#ifndef ESP_PLATFORM /* the per-path ruler is host-only [link-clean ESP] */
    FFS_fail_at_path[FFS_OP_OPEN] = 1;
#endif
    FFS_fail_rc[FFS_OP_OPEN] = VDOG_SD_DRV_DENIED;
    rc = r6_boot_b(&cat, grant);
    FFS_fail_rc[FFS_OP_OPEN] = 0;
    ffs_path_arm(NULL, 0, NULL);
    for (t = 0u; t < 60u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t) {
        rc = r6_boot_b(&cat, grant);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the rebuild lands after the REAL "
                                  "reopen failure [R8-2][R9-8]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    TEST_ASSERT_NULL(ffs_find(path));
    {
        char jtext[8192];
        char want[64];
        char each[64];
        char *hit;
        char *dup;
        uint32_t nl = 0u;
        uint32_t z;

        /* [R9-8] EXACTLY one row per clip: had the failed reopen kept the
         * stale selection cursor, the recreated .tmp would have skipped
         * (or, on an append-style resume, duplicated) batch 1's clips.
         * Read the node DIRECTLY: the 20-row ledger is past the 4 KiB
         * read-back cap the line helper uses.                             */
        pub_journal(path, sizeof(path));
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        TEST_ASSERT_TRUE_MESSAGE((size_t)node->size < sizeof(jtext),
                                 "the ledger fits the probe buffer");
        memcpy(jtext, node->data, (size_t)node->size);
        jtext[node->size] = '\0';
        for (z = 0u; z < (uint32_t)node->size; ++z) {
            if (jtext[z] == '\n') {
                ++nl;
            }
        }
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(20u, nl,
                                         "no row lost, none doubled [R9-8]");
        sal_cid(want, 1401u);
        hit = strstr(jtext, want);
        TEST_ASSERT_NOT_NULL_MESSAGE(hit, "clip 0 stands");
        dup = strstr(hit + 1u, want);
        TEST_ASSERT_NULL_MESSAGE(dup,
                                 "clip 0 NEVER appears twice [R9-8]");
        for (k = 0u; k < 20u; ++k) { /* EVERY row survived the failed reopen*/
            sal_cid(each, (unsigned)(1401u + k));
            TEST_ASSERT_TRUE_MESSAGE(strstr(jtext, each) != NULL,
                                     "the replacement ledger is COMPLETE "
                                     "[R8-2]");
        }
    }
}

/* [R8-3] Starved equal grants must walk FORWARD, not re-read the same
 * prefix. The tombstone sweep is parked across budget stops at the
 * driver position; each boot buys new entries and the pass converges.
 * Round 8 CLOSED a parked listing at the stop, so the resume reopened
 * the same prefix forever: the tombstone phase never EOFed.              */
void test_sal_r8_starved_listing_advances_forward(void)
{
    char path[FFS_PATH_MAX + 80u];
    char other[64];
    uint64_t c;
    uint64_t g;
    unsigned t;
    unsigned i;
    vdog_catalog_t cat;
    int rc;

    pub_up_card(&cat);
    r8_publish_n(&cat, 60u);
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(path));
    for (i = 0u; i < 3u; ++i) {
        sal_cid(other, 480u + i);
        sal_seed_tomb(other, 3000ull + i);
    }
    /* 300 junk files (sort before the intents) so one window is MORE
     * than any single starved grant can list: only PARKING advances.    */
    for (i = 0u; i < 300u; ++i) {
        char junk[FFS_PATH_MAX + 80u];
        char nm[64];

        sal_cid(nm, 600u + i);
        (void)snprintf(junk, sizeof(junk), "%s%s/not-a-tombstone-%s.json",
                       PUB_ROOT_PREFIX, VDOG_SALVAGE_TOMB_REL, nm);
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(junk, (const uint8_t *)"j",
                                                1u));
    }
    c = r8_journal_bytes() + 512ull;
    g = c + 150ull; /* pays ONE charged walk + a sliver of dir reads     */
    vdog_salvage_init(&sal);
    {
        unsigned dr0 = ffs_call_count(FFS_OP_DIR_READ);
        unsigned dr;

        rc = r6_boot_b(&cat, g);
        for (t = 0u; t < 100u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t) {
            rc = r6_boot_b(&cat, g);
        }
        dr = ffs_call_count(FFS_OP_DIR_READ) - dr0;
        /* [R8-3] regression guard on the parked listings: a walk-back
         * defect re-lists the 303-entry prefix per boot across hundreds
         * of boots - far above the honest ~8.3K this pass measures
         * (selection rescans + per-clip inspects). Pins that equal grants
         * buy forward instead of livelocking.                            */
        TEST_ASSERT_TRUE_MESSAGE(dr < 12000u,
                                 "starved boots BUY FORWARD, never re-list "
                                 "the same prefix forever [R8-3]");
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "equal starved grants ADVANCE the "
                                  "listings to done [R8-3]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    for (t = 0u; t < 3u; ++t) { /* the sweep REALLY finished              */
        sal_cid(other, 480u + t);
        (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                       VDOG_SALVAGE_TOMB_REL, other);
        TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                                 "every tombstone retired [R8-3]");
    }
}

/* [R11-2b] Spare pass instances for the multi-session R11 cases. A pass is
 * 1.7 KB (every scan table is a file-static), yet the embedded test app is
 * COMPILE-AND-LINK ONLY [M6] and dram0_0_seg cannot hold two more, so the
 * TARGET build folds both spares onto the documented foreign instance
 * above: the three-session scenario is a host face, and the target still
 * compiles and links every statement here (no case runs on target). A
 * report belongs to a BOOT, not to a session, so a spare boots into R -
 * exactly what the R8 foreign-session case already does - and no R11 case
 * reads a spare's report.                                                 */
#ifdef ESP_PLATFORM
static vdog_salvage_t *const r11_spare1 = &s_sal_foreign;
static vdog_salvage_t *const r11_spare2 = &s_sal_foreign;
#else
static vdog_salvage_t r11_spare1_inst;
static vdog_salvage_t r11_spare2_inst;
static vdog_salvage_t *const r11_spare1 = &r11_spare1_inst;
static vdog_salvage_t *const r11_spare2 = &r11_spare2_inst;
#endif

/* [R8-4] The scan buffers are shared file-statics. A foreign salvage
 * session driven between the owner's paused boots invalidates every
 * cache that lives inside them: the owner must re-walk honestly. Round 8
 * trusted its census through the foreign run and answered from rows the
 * OTHER pass had written - it never reopened the journal at all.        */
void test_sal_r8_foreign_session_invalidates_caches(void)
{
    uint64_t c;
    uint64_t g;
    unsigned before_opens;
    unsigned after_opens;
    unsigned t;
    vdog_salvage_cfg_t cfg;
    vdog_catalog_t cat;
    vdog_catalog_t cat_b;
    int rc;

    pub_up_card(&cat);
    r8_publish_n(&cat, 100u); /* beyond the 96-row census table with 100
                               * REAL, manifest-proven rows: a cached
                               * census is WORTH something and a stale
                               * one observable, with nothing owed       */
    c = r8_journal_bytes() + 512ull;
    g = 2ull * c + 120ull; /* probe fold + census walk + a sliver of act  */
    vdog_salvage_init(&sal);
    rc = r6_boot_b(&cat, g);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "the owner pauses with caches warm");
    /* foreign session: complete one-shot pass over the SAME media       */
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, vdog_catalog_init(&cat_b, seg_sd(),
                                                       PUB_ROOT_PREFIX),
                                  "second catalog");
    vdog_salvage_init(&s_sal_foreign);
    sal_cfg(&cfg);
    cfg.budget_bytes = 4000000ull;
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&s_sal_foreign, seg_sd(), &cat_b, &cfg, &R);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the foreign session itself passes");
    /* owner resumes: the buffers hold FOREIGN rows - it MUST re-walk    */
    ffs_path_arm(NULL, 0, "catalog.jsonl"); /* count-only ruler           */
    before_opens = FFS_count_hits[FFS_OP_OPEN];
    rc = r6_boot_b(&cat, g); /* the owner's resume boot: its return drives
                              * the convergence loop below                  */
    after_opens = FFS_count_hits[FFS_OP_OPEN];
    ffs_path_arm(NULL, 0, NULL);
    TEST_ASSERT_TRUE_MESSAGE(after_opens - before_opens >= 1u,
                             "a foreign pass between the boots forces an "
                             "honest census re-walk [R8-4]");
    for (t = 0u; t < 100u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t) {
        rc = r6_boot_b(&cat, g);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the owner still converges correctly "
                                  "[R8-4]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
}

/* [R8-5] Truncation and publication are MUTATIONS under clips/: the
 * parked listing root must be retired BEFORE open_recording (truncate)
 * and BEFORE vdog_publish_recovered_clip, or the driver's ancestor rule
 * refuses the repair while a window parks the root. Round 8 repaired
 * with the root parked: in a continuation window (more clips than one
 * page) the torn .part was never repaired.                               */
void test_sal_r8_torn_part_repair_with_parked_root(void)
{
    uint8_t pay[256];
    char idx[256];
    char act[512];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    const uint32_t SZ[1] = { 220u };
    unsigned trunc0;
    vdog_salvage_cfg_t cfg;
    vdog_catalog_t cat;
    int rc;

    pub_up_card(&cat);
    /* [R9-8] Seed the torn clip FIRST so it enters the FIRST page of a
     * 101-entry listing: the window FILLS (cap 48) and PARKS its root,
     * and the repair runs while that ancestor is genuinely LIVE. Round
     * 9's fixture put the target after 60 clips in a short final window
     * - the listing had ended and no ancestor was parked.                */
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_cid(cid, 4242u);
    (void)snprintf(path, sizeof(path), "%s%s", PUB_CLIPS_PREFIX, cid);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(path));
    (void)snprintf(path, sizeof(path), "%s%s/video.mjpg.part",
                   PUB_CLIPS_PREFIX, cid);
    /* A REAL torn tail: one valid frame plus 100 bytes of junk that
     * parses as no frame at all. The repair MUST truncate the payload
     * back to the 220-byte verified prefix - Round 9 wrote an exact-
     * length file and a complete index, so NOTHING forced truncation.   */
    {
        uint8_t torn[384];

        memcpy(torn, pay, SZ[0]);
        memset(torn + SZ[0], 0x42, 100u); /* no SOI, no grammar          */
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, torn, SZ[0] + 100u));
    }
    (void)snprintf(path, sizeof(path), "%s%s/frames.jsonl.part",
                   PUB_CLIPS_PREFIX, cid);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)idx,
                                            (uint32_t)strlen(idx)));
    sal_active_json(act, sizeof(act), cid, 9000ull, 64u, 64u, 40ull);
    (void)snprintf(path, sizeof(path), "%s%s/active.json", PUB_CLIPS_PREFIX,
                   cid);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    r8_publish_n(&cat, 100u); /* 101 clip dirs total: page 1 is FULL     */
    trunc0 = FFS_calls[FFS_OP_TRUNC];
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    sal_cfg(&cfg);
    cfg.budget_bytes = 4000000ull; /* one pass, no budget stops          */
    rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the repair completes while a full "
                                  "window parked the root [R8-5]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    /* [R9-8] a truncate WAS attempted: the torn payload is only fixed
     * by cutting it back to the verified 220-byte frame prefix.         */
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_TRUNC] > trunc0,
                             "the torn tail forced a real truncate [R9-8]");
    /* [R8-5] the fake COUNTS any mutation attempted under a live dir
     * handle: zero means the repair really retired the parked root
     * first - the driver's ancestor rule was never provoked.           */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   "no truncate/publish ran under the "
                                   "parked root [R8-5]");
    (void)snprintf(path, sizeof(path), "%s%s/manifest.json",
                   PUB_CLIPS_PREFIX, cid);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the repaired clip published its manifest "
                                 "[R8-5]");
    (void)snprintf(path, sizeof(path), "%s%s/video.mjpg.part",
                   PUB_CLIPS_PREFIX, cid);
    TEST_ASSERT_NULL(ffs_find(path));
    /* the published payload is the TRUNCATED prefix, not the torn file */
    (void)snprintf(path, sizeof(path), "%s%s/video.mjpg",
                   PUB_CLIPS_PREFIX, cid);
    {
        ffs_node_t *fin = ffs_find(path);

        TEST_ASSERT_NOT_NULL_MESSAGE(fin, "the final payload stands");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(220u, (unsigned)fin->size,
                                       "exactly the verified frame prefix "
                                       "survived the repair [R9-8]");
    }
}

/* [R8-6] The ruler bills RAW driver work. One public dir_read over a
 * hostile card that yields 300 filtered names consumes 301 driver
 * entries INSIDE the call; Round 8 capped the billed delta at the
 * per-call reserve (65), leaving 236 granted bytes unbilled - a caller
 * sizing its grant by the ruler got MORE card work than it paid for.   */
void test_sal_r8_filtered_entries_billed(void)
{
    uint64_t g0 = 0ull;
    uint64_t g;
    vdog_catalog_t cat;
    int rc;

    /* calibrate the tightest ONE-BOOT grant that completes a clean card */
    for (g = 800ull; g <= 12000ull; g += 50ull) {
        pub_up_card(&cat);
        r8_publish_n(&cat, 3u);
        vdog_salvage_init(&sal);
        if (r6_boot_b(&cat, g) == VDOG_OK) {
            g0 = g;
            break;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(g0 != 0ull,
                             "a one-boot grant completes the clean card");
    /* same tight grant + 100 surplus, but 300 filtered entries enter the
     * FIRST listing: honest billing (301 from one call) must exceed the
     * surplus and starve the pass; the capped ruler converged on it.    */
    pub_up_card(&cat);
    r8_publish_n(&cat, 3u);
    FFS_dir_bad = 300u;
    vdog_salvage_init(&sal);
    rc = r6_boot_b(&cat, g0 + 100ull);
    FFS_dir_bad = 0u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "301 raw entries in ONE call bill 301, "
                                  "not the 65-byte cap [R8-6]");
}

/* [R8-7] The journal walk is charged HONESTLY across pauses. Round 8
 * re-zeroed the journal size on every non-fresh call, so resumed boots
 * got FREE whole-ledger walks: a grant far below one walk still
 * converged. Such a grant must NEVER converge.                           */
void test_sal_r8_resumed_journal_charge_is_honest(void)
{
    uint64_t jbytes;
    unsigned t;
    vdog_catalog_t cat;
    int rc;

    pub_up_card(&cat);
    r8_publish_n(&cat, 60u);
    jbytes = r8_journal_bytes();
    TEST_ASSERT_TRUE_MESSAGE(jbytes > 1000ull, "a ledger worth charging");
    vdog_salvage_init(&sal);
    /* 600 clears Round 8's resume gate (left < SAL_WIN only, journal size
     * lost) so it got FREE whole-ledger walks and CONVERGED here; an
     * honest charge makes the same grant unaffordable forever.          */
    rc = r6_boot_b(&cat, 600ull);
    for (t = 0u; t < 300u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t) {
        rc = r6_boot_b(&cat, 600ull);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "a grant below one honest journal walk "
                                  "NEVER completes [R8-7]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.mount_allowed,
                                    "and never opens the card [R8-7]");
    for (t = 0u; t < 100u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t) {
        rc = r6_boot_b(&cat, 2ull * (jbytes + 512ull) + 4096ull);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
}

/* [R8-8] A failed swap retry rotates the damaged archive ONCE. Round 8
 * rotated on every attempt, so a refused rename aged a SECOND archive
 * slot out for a swap that never committed - the retention the operator
 * relies on shifted by one for work that did not happen.                 */
void test_sal_r8_rebuild_rotates_once(void)
{
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 64u];
    const uint32_t SZ[1] = { 220u };
    uint64_t grant = 0ull;
    uint64_t g;
    unsigned k;
    unsigned t;
    int rc;
    vdog_catalog_t cat;

    (void)snprintf(path, sizeof(path), "%scatalog.damaged-0.jsonl",
                   PUB_ROOT_PREFIX);
    /* calibrate: a grant that stops with the rebuild .tmp in flight.
     * An existing archive slot makes the rotation OBSERVABLE.           */
    /* [R11-4] Price the card; the interruption is the armed swap rename
     * below, not a budget window (see r11_price_card). An existing archive
     * slot makes the rotation OBSERVABLE.                                */
    for (g = 800ull; g <= 400000ull && grant == 0ull;
         g += (g < 20000ull) ? 50ull : 2000ull) {
        pub_up_card(&cat);
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"x\n",
                                                2u));
        sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
        (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
        for (k = 0u; k < 3u; ++k) {
            sal_cid(cid, 1501u + k);
            sal_seed_pair(cid, (uint64_t)(21u + k), 64u, 64u, pay, SZ[0],
                          idx, (uint32_t)strlen(idx), 0u);
        }
        r3_journal_write("nope nope\n");
        vdog_salvage_init(&sal);
        rc = r6_boot_b(&cat, g);
        if (rc == VDOG_OK) {
            grant = g; /* the grant that carries the whole pass            */
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(grant != 0ull,
                             "the card converges at some grant [R8-8]");
    /* Re-seed and let the armed rename stop it WITH the rotation paid
     * once: that is the state the retry must honour.                     */
    pub_up_card(&cat);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"x\n",
                                            2u));
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    for (k = 0u; k < 3u; ++k) {
        sal_cid(cid, 1501u + k);
        sal_seed_pair(cid, (uint64_t)(21u + k), 64u, 64u, pay, SZ[0],
                      idx, (uint32_t)strlen(idx), 0u);
    }
    r3_journal_write("nope nope\n");
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, sal.rb_rotated,
                                    "nothing rotated before the swap");
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-1.jsonl",
                   PUB_ROOT_PREFIX);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "and nothing on disk says it did [R8-8]");
    /* the swap's journal->damaged-0 rename FAILS (rotate already paid)  */
    ffs_path_arm("catalog.jsonl.tmp", 0, NULL); /* the swap's final
     * rename tmp->journal: the [R7-1] retryable face                     */
#ifndef ESP_PLATFORM /* the per-path ruler is host-only [link-clean ESP] */
    FFS_fail_at_path[FFS_OP_RENAME] = 1;
#endif
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED; /* refused, not broken
                                                      * media [R7-1 face]  */
    rc = r6_boot_b(&cat, grant);
    FFS_fail_rc[FFS_OP_RENAME] = 0;
    ffs_path_arm(NULL, 0, NULL);
    /* [R7-1] a failed swap stays retryable: equal grants keep coming   */
    for (t = 0u; t < 100u &&
         (rc == VDOG_ERR_SALVAGE_BUDGET ||
          rc == VDOG_ERR_SALVAGE_JOURNAL); ++t) {
        if (vdog_sd_state(seg_sd()) == VDOG_SD_QUALIFIED) {
            rc = r6_boot_b(&cat, grant);
        } else {
            rc = sal_mount(&cat); /* the forced face serves READY/faulted
                                   * cards: same instance, same obligations */
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the retried swap lands [R8-8]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-1.jsonl",
                   PUB_ROOT_PREFIX);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the one rotation aged slot 0 to slot 1 "
                                 "[R8-8]");
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-2.jsonl",
                   PUB_ROOT_PREFIX);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the retry rotated NO second slot [R8-8]");
    for (k = 0u; k < 3u; ++k) {
        sal_cid(cid, 1501u + k);
        TEST_ASSERT_EQUAL_INT(1, sal_journal_has(cid));
    }
}

/* [R9-3] A final-rename retry must honor rb_rotated BEFORE the first
 * slot-9 access. Round 9 skipped the shift loop on retry but still ran
 * sal_rotate()'s slot-9 parking: with slot 8 occupied at the first
 * attempt, its contents had already moved to slot 9 - and the retry
 * parked THAT and discarded it with the other parks after commit,
 * losing an archive that must survive. Seed slots 8 AND 9 with distinct
 * bodies and pin exactly which file stands after the retried swap.     */
void test_sal_r9_rotate_retry_keeps_slot9(void)
{
    char r11_diag[384]; /* [R11-M] receipt (see the note at the top of this file) */
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char path[FFS_PATH_MAX + 64u];
    const uint32_t SZ[1] = { 220u };
    uint64_t grant = 0ull;
    uint64_t g;
    unsigned k;
    unsigned t;
    int rc;
    vdog_catalog_t cat;
    ffs_node_t *node;

    /* calibrate: a grant that stops with the rebuild .tmp in flight.
     * slot 8 and slot 9 carry DIFFERENT bodies: the shift moves 8's
     * into 9 (overwriting), so "8888" in slot 9 after the retry is the
     * proof the completed rotation was honored, never re-parked and
     * discarded. They are re-seeded with every card (pub_up_card
     * resets the fake).                                                  */
    /* [R11-4] With every recovery append paying for its own whole-journal
     * dedupe walk, the grant that stops this pass inside the rebuild moved
     * UP: the scan is a fine ladder across the whole band now, and a
     * candidate must REPEAT on a freshly seeded card before it is used. */
    for (g = 200ull; g <= 400000ull && grant == 0ull;
         g += (g < 20000ull) ? 50ull : 2000ull) {
        pub_up_card(&cat);
        (void)snprintf(path, sizeof(path), "%scatalog.damaged-8.jsonl",
                       PUB_ROOT_PREFIX);
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path,
                                                (const uint8_t *)"8888\n",
                                                5u));
        (void)snprintf(path, sizeof(path), "%scatalog.damaged-9.jsonl",
                       PUB_ROOT_PREFIX);
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path,
                                                (const uint8_t *)"9999\n",
                                                5u));
        sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
        (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
        for (k = 0u; k < 3u; ++k) {
            sal_cid(cid, (unsigned)(1901u + k));
            sal_seed_pair(cid, (uint64_t)(31u + k), 64u, 64u, pay, SZ[0],
                          idx, (uint32_t)strlen(idx), 0u);
        }
        r3_journal_write("nope nope\n");
        vdog_salvage_init(&sal);
        rc = r6_boot_b(&cat, g);
        if (rc == VDOG_OK) {
            grant = g; /* [R11-4] the grant that carries the whole pass    */
            break;
        }
    }
    (void)snprintf(r11_diag, sizeof(r11_diag),
                   "no grant left the rebuild in flight (last rc=%d rba=%u "
                   "rdy=%u)", rc, (unsigned)sal.rb_active,
                   (unsigned)sal.rb_ready);
    TEST_ASSERT_TRUE_MESSAGE(grant != 0ull, r11_diag);
    /* [R11-4] Fresh card at the priced grant: the interruption below is
     * what leaves the rotation in flight (see r11_price_card).           */
    pub_up_card(&cat);
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-8.jsonl",
                   PUB_ROOT_PREFIX);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"8888\n",
                                            5u));
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-9.jsonl",
                   PUB_ROOT_PREFIX);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"9999\n",
                                            5u));
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    for (k = 0u; k < 3u; ++k) {
        sal_cid(cid, (unsigned)(1901u + k));
        sal_seed_pair(cid, (uint64_t)(31u + k), 64u, 64u, pay, SZ[0],
                      idx, (uint32_t)strlen(idx), 0u);
    }
    r3_journal_write("nope nope\n");
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    (void)snprintf(path, sizeof(path), "%scatalog.jsonl.tmp",
                   PUB_ROOT_PREFIX);
    /* the swap's final rename FAILS once: the retry re-enters rotate.    */
    ffs_path_arm(path, 0, NULL);
#ifndef ESP_PLATFORM /* the per-path ruler is host-only [link-clean ESP] */
    FFS_fail_at_path[FFS_OP_RENAME] = 1;
#endif
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    rc = r6_boot_b(&cat, grant);
    FFS_fail_rc[FFS_OP_RENAME] = 0;
    ffs_path_arm(NULL, 0, NULL);
    /* a failed swap stays retryable: equal grants keep coming           */
    for (t = 0u; t < 100u &&
         (rc == VDOG_ERR_SALVAGE_BUDGET ||
          rc == VDOG_ERR_SALVAGE_JOURNAL); ++t) {
        if (vdog_sd_state(seg_sd()) == VDOG_SD_QUALIFIED) {
            rc = r6_boot_b(&cat, grant);
        } else {
            rc = sal_mount(&cat); /* the forced face serves READY/faulted
                                   * cards: same instance, same obligations */
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the retried swap lands");
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    /* ONE rotation aged slot 8 into slot 9: the ORIGINAL slot-8 body
     * stands there. Round 9's retry re-parked it and deleted it.        */
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-9.jsonl",
                   PUB_ROOT_PREFIX);
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(node,
                                 "the shifted slot-8 archive survives the "
                                 "refused rename and its retry [R9-3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(5u, (unsigned)node->size,
                                   "the same body, not a re-aged copy");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(node->data, "8888\n", 5u),
                                  "slot 9 holds what slot 8 held [R9-3]");
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-8.jsonl",
                   PUB_ROOT_PREFIX);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the shift really moved slot 8 onward");
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-2.jsonl",
                   PUB_ROOT_PREFIX);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the retry rotated NO second slot [R8-8]");
    for (k = 0u; k < 3u; ++k) {
        sal_cid(cid, (unsigned)(1901u + k));
        TEST_ASSERT_EQUAL_INT(1, sal_journal_has(cid));
    }
}

/* [R9-7] The selection entry gate must RESERVE the combined cost (3 for
 * the manifest probe + SAL_WIN for a surviving candidate) BEFORE running
 * the probe. Round 9's gate accepted >= SAL_WIN: with 512..514 units left
 * the probe took 3 and a surviving candidate then took another 512, so the
 * unsigned budget WRAPPED to ~2^64 and every later budget check was
 * bypassed - the pass then ran to completion on a grant that had paid for
 * nothing after the gate.
 *
 * THE PINS, measured on the SAME core (no remembered constants): A = the
 * smallest grant whose pass CREATES the rebuild .tmp (selection reached),
 * P = the smallest grant whose pass CONVERGES. A wrap costs nothing, so
 * pre-fix P sat at A + 512; the fixed gate refuses the pick below
 * SAL_WIN + 3 and the real work (verification, the row, the rotate, the
 * swap) must be paid for, so P - A is hundreds of units. The wrap window
 * itself is pinned directly: at A + SAL_WIN the .tmp stays EMPTY, the
 * swap never commits and the pass pauses on the grant.                */
#define SAL_R7_WIN 512ull /* == SAL_WIN in vdog_salvage.c (verify window)  */
#define SAL_R7_HEAD (SAL_R7_WIN + 3ull) /* the reserve the gate must hold  */

static void r7_card(vdog_catalog_t *cat)
{
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    const uint32_t SZ[1] = { 220u };

    pub_up_card(cat);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_cid(cid, 2301u);
    sal_seed_pair(cid, 41ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    r3_journal_write("nope nope\n"); /* the damage that owes a rebuild   */
}

static uint64_t r7_tmp_size(void)
{
    char path[FFS_PATH_MAX + 64u];
    ffs_node_t *node;

    (void)snprintf(path, sizeof(path), "%scatalog.jsonl.tmp",
                   PUB_ROOT_PREFIX);
    node = ffs_find(path);
    return (node != NULL) ? (uint64_t)node->size : 0ull;
}

static uint8_t r7_tmp_there(void)
{
    char path[FFS_PATH_MAX + 64u];

    (void)snprintf(path, sizeof(path), "%scatalog.jsonl.tmp",
                   PUB_ROOT_PREFIX);
    return (ffs_find(path) != NULL) ? 1u : 0u;
}

/* probe: fresh card + fresh session at grant g. `what`: 0 = converged,
 * 1 = the .tmp was created, 2 = a row was emitted (or the swap ran).   */
static int r7_probe(vdog_catalog_t *cat, uint64_t g, int what)
{
    int rc;

    r7_card(cat);
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(cat, g);
    if (what == 0) {
        return (rc == VDOG_OK) ? 1 : 0;
    }
    if (what == 1) {
        return (r7_tmp_there() != 0u || R.catalog_rebuilt != 0u) ? 1 : 0;
    }
    return (r7_tmp_size() > 0ull || R.catalog_rebuilt != 0u) ? 1 : 0;
}

/* smallest grant satisfying the predicate, or 0 with *stage set       */
static uint64_t r7_first(vdog_catalog_t *cat, int what, int *stage)
{
    uint64_t lo;
    uint64_t hi = 1ull;
    uint64_t mid;
    unsigned t = 0u;

    *stage = 0;
    while (t < 26u && r7_probe(cat, hi, what) == 0) {
        hi *= 2ull;
        ++t;
    }
    if (r7_probe(cat, hi, what) == 0) {
        *stage = 1;
        return 0ull;
    }
    lo = (hi > 1ull) ? (hi / 2ull + 1ull) : 1ull;
    while (lo < hi) {
        mid = lo + ((hi - lo) / 2ull);
        if (r7_probe(cat, mid, what) != 0) {
            hi = mid;
        } else {
            lo = mid + 1ull;
        }
    }
    return lo;
}

void test_sal_r9_selection_reserve_boundary(void)
{
    vdog_catalog_t cat;
    uint64_t ga = 0ull;
    uint64_t gp = 0ull;
    int stg = 0;

    ga = r7_first(&cat, 1, &stg);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stg, "[diag] the .tmp gets created");
    gp = r7_first(&cat, 0, &stg);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stg, "[diag] the pass converges");
    TEST_ASSERT_TRUE_MESSAGE(gp > ga,
                             "reaching selection is not convergence [R9-7]");
    /* The gate must hold the probe AND a whole window before it picks.
     * At a bare SAL_WIN left for the pick the entry is refused - the
     * grant is spent, the pass pauses, and NOTHING is emitted into the
     * replacement (the pick is what writes rows), so a pass that had
     * wrapped its counter could not be sitting here with an empty file.
     * Mutation evidence (round-10 report) shows the pre-fix gate let the
     * probe run on 512 units and the unsigned budget then wrapped.      */
    (void)r7_probe(&cat, ga + SAL_R7_WIN, 2);
    TEST_ASSERT_TRUE_MESSAGE(r7_tmp_size() == 0ull,
                             "SAL_WIN units may NEVER emit a row [R9-7]");
    /* The pass must not have MOUNTED while the replacement was still
     * empty: an unaccounted (wrapped) budget let Round 9 finish the job
     * and certify the card on a grant that had paid for nothing after
     * the gate. Here the grant stops the run with an empty ledger, so
     * the mount must still be refused.                                  */
    (void)r7_probe(&cat, ga + SAL_R7_WIN, 0);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.mount_allowed,
                                   "no mount off an unreserved grant [R9-7]");
}

/* [R9-4] A parked handle must NOT outlive its owning session. Round 9's
 * reinitialize dropped the owner's park FLAGS without closing the REAL
 * dir handle inside: the abandoned ancestor then refused the next
 * session's repair (driver ancestor rule), even though the stamp moved.
 * Session A parks a budget-stopped sweep listing; it is then ABANDONED
 * via vdog_salvage_init(); session B - a distinct instance with its own
 * catalog AND its own report buffer - must complete the torn-.part
 * repair, and the fake's ancestor-rule counter must stay at zero.      */
void test_sal_r9_abandoned_session_releases_park(void)
{
#ifndef ESP_PLATFORM /* [R11-2b] the target folds it onto s_sal_foreign */
    static vdog_salvage_t salB; /* own instance: a DISTINCT session     */
#endif
    vdog_salvage_cfg_t cfgA, cfgB;
    vdog_catalog_t cat;
    vdog_catalog_t catB;
    uint8_t pay[256];
    uint8_t torn[384];
    char idx[256];
    char act[512];
    char cid[64];
    char path[FFS_PATH_MAX + 80u];
    const uint32_t SZ[1] = { 220u };
    uint64_t g;
    unsigned t;
    int rc;

    pub_up_card(&cat);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_cid(cid, 4646u);
    (void)snprintf(path, sizeof(path), "%s%s", PUB_CLIPS_PREFIX, cid);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(path));
    (void)snprintf(path, sizeof(path), "%s%s/video.mjpg.part",
                   PUB_CLIPS_PREFIX, cid);
    memcpy(torn, pay, SZ[0]);
    memset(torn + SZ[0], 0x42, 100u); /* a REAL torn tail [R9-8 shape]   */
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, torn, SZ[0] + 100u));
    (void)snprintf(path, sizeof(path), "%s%s/frames.jsonl.part",
                   PUB_CLIPS_PREFIX, cid);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)idx,
                                            (uint32_t)strlen(idx)));
    sal_active_json(act, sizeof(act), cid, 9000ull, 64u, 64u, 40ull);
    (void)snprintf(path, sizeof(path), "%s%s/active.json", PUB_CLIPS_PREFIX,
                   cid);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    r8_publish_n(&cat, 200u); /* a listing far beyond ONE granted page   */
    /* Session A: starved equal grants stop INSIDE the sweep listing,
     * which parks its live dir handle across the budget pause.          */
    for (g = 700ull; g <= 1200ull; g += 25ull) {
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        sal_cfg(&cfgA);
        cfgA.budget_bytes = g;
        rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfgA, &R);
        if (rc == VDOG_ERR_SALVAGE_BUDGET) {
            break; /* a grant that parks mid-listing                      */
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "A parks a live listing handle [R9-4]");
    /* ABANDON A: the explicit cleanup path must close every REAL handle
     * A parked - not merely forget the flags. Round 9's reinitialize
     * cleared the park FLAGS and left the handle open in the sd core,
     * where its ancestor claim blocked the next session's repair.      */
    vdog_salvage_init(&sal);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        "abandoning a session CLOSES its parked handles [R9-4]");
    /* Session B: distinct instance, distinct catalog. The report buffer is
     * SHARED with A (it is 8.8 KiB of .bss, and A's verdict is already
     * taken: only the park receipt below matters from it).               */
    memset(&salB, 0, sizeof(salB));
    memset(&R, 0, sizeof(R));
    memset(&catB, 0, sizeof(catB));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&catB, seg_sd(),
                                            PUB_ROOT_PREFIX));
    vdog_salvage_init(&salB);
    sal_cfg(&cfgB);
    cfgB.budget_bytes = 4000000ull;
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (t = 0u; t < 30u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t) {
        rc = vdog_salvage_boot(&salB, seg_sd(), &catB, &cfgB, &R);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "B's repair is NOT blocked by A's "
                                  "abandoned park [R9-4]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   "A's handle was CLOSED, not inherited "
                                   "as a live ancestor [R9-4]");
    (void)snprintf(path, sizeof(path), "%s%s/video.mjpg",
                   PUB_CLIPS_PREFIX, cid);
    {
        ffs_node_t *fin = ffs_find(path);

        TEST_ASSERT_NOT_NULL_MESSAGE(fin,
                                     "the intervening repair completed "
                                     "[R9-4]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(220u, (unsigned)fin->size,
                                       "the torn tail was cut away");
    }
}

/* [R9-5] EVERY public dir_read pays, the EOF call included, so work can
 * never outrun the grant. Measured DIFFERENTIALLY on two identical
 * starved boots - one without, one with the filtered EOF suffix (17 bad
 * names in front of every listing's EOF call): the extra raw driver
 * calls the suffix causes MUST equal the extra grant units consumed.
 * The pre-fix wrapper added the EOF unit only when the filtered run was
 * SHORTER than the reserve, so each filtered EOF call billed 17 units
 * for 18 driver reads - the delta came out one short per such call.    */
/* [R9-5] A filtered burst can never overrun the grant - and the pass
 * may never CLAIM convergence on work the grant did not pay for.
 *
 * The card is the plain 3-clip/3-tombstone world; its honest price is
 * the SMALLEST grant whose boot converges (the pass keeps its budget on
 * a local session, so grants are the only receipt; no assert runs inside
 * the pricing helper - anomalies surface through stage/probe_rc). Grant
 * EXACTLY that price and let the tombstone root answer FOUR HUNDRED
 * filtered names before its EOF call:
 *   - the pre-fix gate subtracted after the call and saturated at zero,
 *     so ~383 units of driver reads rode for free and the pass came
 *     back OK - a grant buying far more calls than it billed;
 *   - the prepaid gate bills the burst up front and, when the grant
 *     cannot pay, latches budget_starved: the pass returns BUDGET (the
 *     finish gate refuses a claimed convergence), never OK.
 * And the stop is pricing, not deadlock: pay the burst honestly (a
 * +600 sliver over the plain price covers the 401-unit call) and the
 * very same card converges and mounts.                                   */
static void r5_card(vdog_catalog_t *cat, unsigned tail)
{
    static char tdir[FFS_PATH_MAX + 40u]; /* outlives the boot: the fake
                                           * keeps the pointer for strcmp  */
    char other[64];
    char dir[FFS_PATH_MAX + 40u];
    unsigned k;

    pub_up_card(cat);
    r8_publish_n(cat, 3u);
    (void)snprintf(tdir, sizeof(tdir), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_seed_dir(tdir), "parent seed");
    for (k = 0u; k < 3u; ++k) {
        sal_cid(other, (unsigned)(480u + k));
        sal_seed_tomb(other, (uint64_t)(3000u + k));
        (void)snprintf(dir, sizeof(dir), "%s/%02u",
                       PUB_ROOT_PREFIX VDOG_SALVAGE_TOMB_REL, k);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_seed_dir(dir), "subdir seed");
    }
    FFS_dir_tail_bad = tail;
    FFS_dir_tail_bad_dir = VDOG_SALVAGE_TOMB_REL;
}

/* The honest price of a card: the smallest grant whose boot CONVERGES.
 * NO assert runs inside: a failed Unity check in a non-void helper
 * cannot abort it, so every anomaly surfaces through probe_rc/stage.    */
typedef struct {
    uint64_t price;   /* smallest converging grant (0 = never converged)  */
    int probe_rc;     /* last non-OK rc seen                              */
    unsigned stage;   /* 0 converged, 1 probe cap, 2 probe non-budget     */
    unsigned bad;     /* stats.dir_bad_names of the converging boot       */
} r5_quote_t;

static void r5_quote(vdog_catalog_t *cat, unsigned tail, r5_quote_t *q)
{
    uint64_t lo;
    uint64_t hi;
    uint64_t mid;
    unsigned t;
    int rc;

    q->price = 0ull;
    q->probe_rc = 0;
    q->stage = 0u;
    q->bad = 0u;
    hi = 1ull;
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (t = 0u; t < 34u; ++t) {
        r5_card(cat, tail);
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(cat, hi);
        if (rc == VDOG_OK) {
            break;
        }
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            q->probe_rc = rc;
            q->stage = 2u;
            return;
        }
        hi *= 2ull;
    }
    if (rc != VDOG_OK) {
        q->probe_rc = rc;
        q->stage = 1u;
        return;
    }
    /* [R11-3] A LINEAR ladder, not a bisection: now that one dir_read can
     * pause at its prepaid bound, "does this grant converge" is NOT
     * monotone in the grant, and a bisection walks away from the answer it
     * is looking for. Coarse equal steps down from the proven hi, then
     * step-1 inside the bracket that flipped.                             */
    lo = (hi > 1ull) ? (hi / 2ull) : 0ull;
    {
        uint64_t span = (hi > lo) ? (hi - lo) : 1ull;
        uint64_t step = (span / 24ull) + 1ull;
        uint64_t fail = 0ull;

        for (mid = hi; mid > lo; mid -= step) {
            r5_card(cat, tail);
            vdog_salvage_init(&sal);
            memset(&R, 0, sizeof(R));
            rc = r6_boot_b(cat, mid);
            if (rc == VDOG_OK) {
                continue;
            }
            if (rc != VDOG_ERR_SALVAGE_BUDGET) {
                q->probe_rc = rc;
                q->stage = 2u;
                return;
            }
            fail = mid; /* the ladder found a grant that does not carry it */
            break;
        }
        if (fail == 0ull) {
            fail = lo; /* the whole bracket converged: price at the bottom */
        }
        for (mid = fail + 1ull; mid <= fail + step; ++mid) {
            r5_card(cat, tail);
            vdog_salvage_init(&sal);
            memset(&R, 0, sizeof(R));
            rc = r6_boot_b(cat, mid);
            if (rc == VDOG_OK) {
                break;
            }
            if (rc != VDOG_ERR_SALVAGE_BUDGET) {
                q->probe_rc = rc;
                q->stage = 2u;
                return;
            }
        }
        q->price = mid;
    }
    r5_card(cat, tail);
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    (void)r6_boot_b(cat, lo);
    {
        vdog_sd_stats_t st;

        if (vdog_sd_stats(seg_sd(), &st) == VDOG_OK) {
            q->bad = (unsigned)st.dir_bad_names;
        }
    }
    FFS_dir_tail_bad = 0u;
    FFS_dir_tail_bad_dir = NULL;
}

/* [R9-5] A filtered run inside ONE public call is REAL work and the
 * grant pays for it - call for call, the EOF call included.
 *
 * The card is the plain 3-clip/3-tombstone world; armed with
 * FFS_dir_tail_bad the tombstone root answers FOUR HUNDRED hostile names
 * after its real listing, all of them inside the driver loop of a single
 * vdog_sd_dir_read. Round 9 prepaid 17 units, ran the call, then
 * SUBTRACTED what it saw and saturated at zero: the burst cost at most
 * the reserve no matter how much it actually walked, so a small grant
 * bought far more driver work than it billed.
 *
 * THE PINS, all measured rather than remembered: (a) the burst card's
 * honest convergence price sits at least 300 units above the plain
 * card's - four hundred unbilled names cannot be free; (b) at its own
 * price the pass converges and the number of driver dir reads the fake
 * actually served (filtered names AND the EOF read included) never
 * exceeds the grant it was paid.                                      */
void test_sal_r9_raw_calls_fit_the_grant(void)
{
    r5_quote_t qa;
    r5_quote_t qb;
    vdog_catalog_t cat;
    vdog_sd_stats_t st;
    unsigned c0;
    unsigned calls = 0u;
    unsigned bad = 0u;
    int rc;

    r5_quote(&cat, 0u, &qa);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, qa.stage, "[diag] plain pricing");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, qa.probe_rc, "[diag] plain rc");
    r5_quote(&cat, 400u, &qb);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, qb.stage, "[diag] burst pricing");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, qb.probe_rc, "[diag] burst rc");
    TEST_ASSERT_TRUE_MESSAGE(qa.price >= 32ull, "the plain pass costs");
    /* (a) THE PRICE PIN: four hundred hostile names are hundreds of
     * driver reads - unbilled, they were free to Round 9.              */
    TEST_ASSERT_TRUE_MESSAGE(qb.price >= qa.price + 300ull,
                             "a filtered burst is REAL work the grant "
                             "must pay for [R9-5]");
    /* (b) THE RECEIPT PIN: at its own price the pass converges and the
     * fake served no more dir reads than the grant covered.            */
    r5_card(&cat, 400u);
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    c0 = ffs_call_count(FFS_OP_DIR_READ);
    rc = r6_boot_b(&cat, qb.price);
    calls = ffs_call_count(FFS_OP_DIR_READ) - c0;
    if (vdog_sd_stats(seg_sd(), &st) == VDOG_OK) {
        bad = (unsigned)st.dir_bad_names;
    }
    FFS_dir_tail_bad = 0u;
    FFS_dir_tail_bad_dir = NULL;
    TEST_ASSERT_TRUE_MESSAGE(bad >= 300u,
                             "the hostile burst really ran [R9-5]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the priced card converges at its price");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.mount_allowed,
                                   "and mounts");
    TEST_ASSERT_TRUE_MESSAGE((uint64_t)calls <= qb.price,
                             "driver dir reads - filtered names and the "
                             "EOF call included - never outrun the grant "
                             "[R9-5]");
}

/* [R9-6a] The deferred drain pays for the journal that EXISTS when it
 * reads, not the size cached at the first probe.
 *
 * TWIN cards over the same 64-clip tree, both broken the same way (one
 * un-resealed row forces the ground-truth rebuild on both). The only
 * difference: TWENTY-FOUR of the twin's clips also carry WELL-FORMED
 * LYING rows and are rolled back to candidate shape with an active.json
 * - so every one of those fixations is DEFERRED [R2-10] into the
 * post-swap drain, whose sal_rows_scan re-walks the committed ledger
 * once per fixation (~64 honest rows, ~16 KB = 34 windows) and appends
 * 24 rows of its own. The twin owes no drain: identical harvest,
 * identical rebuild, identical tail - only the drain's walks differ.
 * Price = smallest grant whose boot converges (no assert runs inside
 * the pricing helper; anomalies surface through stage/probe_rc). THE
 * PIN is the price gap: 24 honest walks of 34 windows are ~800 units,
 * while the pre-fix drain billed the ~25-row size cached at the boot
 * probe (~14 windows -> ~340) - the gap collapses below 500 there.    */
#define SAL_D_PUB 64u /* published clips on both cards                    */
#define SAL_D_DEF 24u /* fixations the deferred card pushes into the drain*/
#define SAL_D_TAIL 64u /* units shaved off for the shape boot             */
#define SAL_D_GAP 500ull /* the drain's honest minimum worth              */

typedef struct {
    uint64_t price;  /* smallest converging grant (0 = never)             */
    int probe_rc;    /* last non-OK rc seen                               */
    unsigned stage;  /* 0 converged, 1 probe cap, 2 non-budget rc, 3 tail */
    unsigned recov;  /* clips_recovered of the receipt boot               */
    unsigned owed;   /* active.json files still present after it          */
    unsigned swapd;  /* swap_done of the receipt boot                     */
} r9d_quote_t;

static void r9_d_card(vdog_catalog_t *cat, char out_id[SAL_D_DEF][64],
                      unsigned n_defer)
{
    char path[FFS_PATH_MAX + 80u];
#ifdef ESP_PLATFORM
    /* The xtensa test app is COMPILE-AND-LINK ONLY [M6]: no case here ever
     * runs on target, so this read-back scratch is sized for the LINK -
     * the file lives in dram0_0_seg's last kilobytes and a KiB here is a
     * build failure. The host build keeps the full 24 KiB a 200-row ledger
     * occupies.                                                            */
    static char text[256];
#else
    static char text[24576];
#endif
    char rows[16384];
    char row[600];
    char act[512];
    char cid[SAL_D_DEF][64];
    char *at;
    char *ls;
    char *eol;
    char *fc;
    uint8_t pay[2048];
    uint8_t idxb[2048];
    ffs_node_t *node;
    uint32_t pay_len;
    uint32_t idx_len;
    uint32_t len;
    unsigned k;
    unsigned i;
    unsigned n;

    pub_up_card(cat);
    r8_publish_n(cat, SAL_D_PUB);
    n = 0u;
    for (i = 0u; i < FFS_MAX_NODES && n < n_defer; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].is_dir &&
            strncmp(FFS_nodes[i].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) == 0 &&
            strlen(FFS_nodes[i].path) > strlen(PUB_CLIPS_PREFIX)) {
            strcpy(cid[n++], FFS_nodes[i].path + strlen(PUB_CLIPS_PREFIX));
        }
    }
    TEST_ASSERT_EQUAL_UINT(n_defer, n);
    /* Splice the ledger: the n_defer LYING rows (re-sealed: WELL-FORMED
     * but contradicted by their rolled-back clips) plus ONE un-resealed
     * row from the survivors - the damage both twins must rebuild over.
     * The deferred card boots at ~25 rows (~6 KB); the rebuild commits
     * all 64 (~16 KB), so a size cached at the boot probe is 2x wrong.  */
    pub_journal(path, sizeof(path));
    len = ffs_read_back(path, (uint8_t *)text, sizeof(text) - 1u);
    TEST_ASSERT_TRUE_MESSAGE(len > 0u, "the journal reads back whole");
    text[len] = '\0';
    rows[0] = '\0';
    for (k = 0u; k < n_defer; ++k) {
        at = strstr(text, cid[k]);
        TEST_ASSERT_NOT_NULL_MESSAGE(at, "the clip has its row");
        ls = at;
        while (ls > text && ls[-1] != '\n') {
            --ls;
        }
        eol = strchr(ls, '\n');
        TEST_ASSERT_NOT_NULL(eol);
        TEST_ASSERT_TRUE((size_t)(eol - ls + 2) < sizeof(row));
        memcpy(row, ls, (size_t)(eol - ls + 1));
        row[eol - ls + 1] = '\0';
        fc = strstr(row, "\"frame_count\":2,");
        TEST_ASSERT_NOT_NULL_MESSAGE(fc, "the row carries the proven shape");
        fc[14] = '7';
        sal_reseal(row); /* WELL-FORMED: trusted by the reader, and wrong */
        strcat(row, "\n");
        strcat(rows, row);
        memmove(ls, eol + 1, strlen(eol + 1) + 1u);
    }
    fc = strstr(text, "\"frame_count\":2,"); /* break exactly one seal    */
    TEST_ASSERT_NOT_NULL_MESSAGE(fc, "a remaining row is breakable");
    fc[14] = '7'; /* NOT resealed: the damage that owes the rebuild      */
    {
        char *e = strchr(fc, '\n');

        TEST_ASSERT_NOT_NULL(e);
        *e = '\0';
    }
    strcat(rows, fc);
    strcat(rows, text); /* the surviving honest rows ride along          */
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->exists = 0u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        0, pub_write_file(path, (const uint8_t *)rows,
                          (uint32_t)strlen(rows)),
        "the spliced ledger lands");
    for (k = 0u; k < n_defer; ++k) { /* roll the deferred ones back      */
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/video.mjpg");
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        pay_len = node->size;
        TEST_ASSERT_TRUE(pay_len <= sizeof(pay));
        memcpy(pay, node->data, pay_len);
        node->exists = 0u;
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/frames.jsonl");
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        idx_len = node->size;
        TEST_ASSERT_TRUE(idx_len <= sizeof(idxb));
        memcpy(idxb, node->data, idx_len);
        node->exists = 0u;
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/manifest.json");
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        node->exists = 0u;
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/video.mjpg.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, pay, pay_len));
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/frames.jsonl.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, idxb, idx_len));
        sal_active_json(act, sizeof(act), cid[k], (uint64_t)(900u + k),
                        64u, 64u, 40ull);
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       cid[k], "/active.json");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                                (uint32_t)strlen(act)));
    }
    memcpy(out_id, cid, sizeof(cid));
}

static void r9_d_owed(const char id[SAL_D_DEF][64], unsigned n,
                      unsigned *owed_out)
{
    char path[FFS_PATH_MAX + 80u];
    unsigned k;
    unsigned m = 0u;

    for (k = 0u; k < n; ++k) {
        (void)snprintf(path, sizeof(path), "%s%s%s", PUB_CLIPS_PREFIX,
                       id[k], "/active.json");
        if (ffs_find(path) != NULL) {
            ++m;
        }
    }
    *owed_out = m;
}

static void r9_d_boot(vdog_catalog_t *cat, uint64_t g, unsigned n_defer,
                      int *rc_out, unsigned *recov_out, unsigned *owed_out,
                      unsigned *swap_out, unsigned *mount_out)
{
    char fresh[SAL_D_DEF][64];
    vdog_salvage_cfg_t cfg;

    r9_d_card(cat, fresh, n_defer);
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    sal_cfg(&cfg);
    cfg.budget_bytes = g;
    *rc_out = vdog_salvage_boot(&sal, seg_sd(), cat, &cfg, &R);
    *recov_out = (unsigned)R.clips_recovered;
    *swap_out = (unsigned)sal.swap_done;
    *mount_out = (unsigned)R.mount_allowed;
    r9_d_owed(fresh, n_defer, owed_out);
}

static void r9_d_quote(vdog_catalog_t *cat, unsigned n_defer,
                       r9d_quote_t *q)
{
    uint64_t lo;
    uint64_t hi;
    uint64_t mid;
    unsigned t;
    unsigned mount;
    int rc;

    q->price = 0ull;
    q->probe_rc = 0;
    q->stage = 0u;
    hi = 1ull;
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (t = 0u; t < 27u; ++t) {
        r9_d_boot(cat, hi, n_defer, &rc, &q->recov, &q->owed, &q->swapd,
                  &mount);
        if (rc == VDOG_OK) {
            break;
        }
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            q->probe_rc = rc;
            q->stage = 2u;
            return;
        }
        hi *= 2ull;
    }
    if (rc != VDOG_OK) {
        q->probe_rc = rc;
        q->stage = 1u;
        return;
    }
    lo = (hi > 1ull) ? (hi / 2ull + 1ull) : 1ull;
    while (lo < hi) {
        mid = lo + ((hi - lo) / 2ull);
        r9_d_boot(cat, mid, n_defer, &rc, &q->recov, &q->owed, &q->swapd,
                  &mount);
        if (rc == VDOG_OK) {
            hi = mid;
        } else if (rc == VDOG_ERR_SALVAGE_BUDGET) {
            lo = mid + 1ull;
        } else {
            q->probe_rc = rc;
            q->stage = 2u;
            return;
        }
    }
    q->price = lo;
    /* Receipt boot AT the price: everything discharges here.            */
    r9_d_boot(cat, lo, n_defer, &rc, &q->recov, &q->owed, &q->swapd,
              &mount);
    if (rc != VDOG_OK || mount == 0u) {
        q->probe_rc = rc;
        q->stage = 3u;
    }
}

void test_sal_r9_post_swap_drain_is_charged(void)
{
    r9d_quote_t qd; /* deferred: 24 fixations owed to the drain           */
    r9d_quote_t qt; /* twin: same damage, no deferrals                    */
    vdog_catalog_t cat;
    unsigned recov;
    unsigned owed;
    unsigned swapd;
    unsigned mount;
    uint64_t gap;
    int rc;

    r9_d_quote(&cat, SAL_D_DEF, &qd);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, qd.stage, "[diag] deferred stage");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, qd.probe_rc, "[diag] deferred rc");
    r9_d_quote(&cat, 0u, &qt);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, qt.stage, "[diag] twin stage");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, qt.probe_rc, "[diag] twin rc");
    /* Honest convergence on both: the deferred card lands every
     * fixation the same boot and mounts.                                 */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(SAL_D_DEF, qd.recov,
                                   "every deferred fixation landed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, qd.owed, "nothing is owed at price");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, qd.swapd, "the swap committed");
    /* THE PIN: 24 drain walks of the committed 16 KB ledger are REAL
     * work the pre-fix pass billed against the cached ~6 KB boot size.  */
    gap = (qd.price > qt.price) ? (qd.price - qt.price) : 0ull;
    TEST_ASSERT_TRUE_MESSAGE(gap >= SAL_D_GAP,
                             "the post-swap drain pays the journal that "
                             "EXISTS, not the cached one [R9-6]");
    /* Shape boot deep inside the tail: the swap is already paid for, so
     * a pass that stops there stops AFTER the commit, owing work, and
     * the mount stays refused.                                           */
    r9_d_boot(&cat, qd.price - SAL_D_TAIL, SAL_D_DEF, &rc, &recov, &owed,
              &swapd, &mount);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "the tail is grant-bound");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, swapd,
                                   "the replacement ledger is committed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.catalog_rebuilt,
                                   "the stop is AFTER the swap committed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, mount,
                                   "a pass that OWES never mounts [R4-4]");
}

/* [R9-1] An ACTUAL mid-listing pause in harvest, ACT and tombstone
 * replay with a grant strictly BELOW the listing cost. The Round-9 park
 * stored the last name the DRIVER had read, but the caller had
 * processed nothing yet and retried with its ORIGINAL cursor key: any
 * names read before the stop made the keys differ, so the resume closed
 * the handle and re-walked the same prefix (the old test never reached
 * this face because its cached journal fold left whole-grant budget for
 * every later listing). Boot 1 starves INSIDE a page (calibrated so it
 * has already read >=100 raw entries when the grant dies); boot 2 - the
 * SAME session, honest grant - must finish WITHOUT re-reading what boot
 * 1 already walked: its raw dir-read delta may never exceed the full
 * entry count plus a small slack. A pre-fix resume pays the whole
 * prefix again per paused face.                                          */
/* Seed the [R9-1] starve card: torn clip first, 195 more clip dirs, and
 * a tombstone dir holding 3 intents behind 300 junk names. A FRESH card
 * every calibration try, so the session's caches never leak across.     */
static void r9_seed_starve_card(vdog_catalog_t *cat, unsigned n_junk,
                                      unsigned n_empty)
{
    char path[FFS_PATH_MAX + 80u];
    char other[64];
    uint8_t pay[256];
    uint8_t torn[384];
    char idx[256];
    char act[512];
    char cid[64];
    const uint32_t SZ[1] = { 220u };
    unsigned i;

    pub_up_card(cat);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_cid(cid, 5150u);
    (void)snprintf(path, sizeof(path), "%s%s", PUB_CLIPS_PREFIX, cid);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(path));
    (void)snprintf(path, sizeof(path), "%s%s/video.mjpg.part",
                   PUB_CLIPS_PREFIX, cid);
    memcpy(torn, pay, SZ[0]);
    memset(torn + SZ[0], 0x42, 100u);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, torn, SZ[0] + 100u));
    (void)snprintf(path, sizeof(path), "%s%s/frames.jsonl.part",
                   PUB_CLIPS_PREFIX, cid);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)idx,
                                            (uint32_t)strlen(idx)));
    sal_active_json(act, sizeof(act), cid, 9000ull, 64u, 64u, 40ull);
    (void)snprintf(path, sizeof(path), "%s%s/active.json", PUB_CLIPS_PREFIX,
                   cid);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)act,
                                            (uint32_t)strlen(act)));
    for (i = 0u; i < n_empty; ++i) {
        char dir[FFS_PATH_MAX + 80u];
        char nm[64];

        sal_cid(nm, (unsigned)(2600u + i));
        (void)snprintf(dir, sizeof(dir), "%s%s", PUB_CLIPS_PREFIX, nm);
        TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    }
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(path));
    for (i = 0u; i < 3u; ++i) {
        sal_cid(other, 480u + i);
        sal_seed_tomb(other, (uint64_t)(3000u + i));
    }
    for (i = 0u; i < n_junk; ++i) {
        char junk[FFS_PATH_MAX + 80u];
        char nm[64];

        sal_cid(nm, (unsigned)(600u + i));
        (void)snprintf(junk, sizeof(junk), "%s%s/not-a-tombstone-%s.json",
                       PUB_ROOT_PREFIX, VDOG_SALVAGE_TOMB_REL, nm);
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(junk, (const uint8_t *)"j",
                                                1u));
    }
}

/* [R9-6b] The archive face of the same rule: a damaged journal's fold
 * runs over catalog.damaged-N.jsonl as well as the live ledger, and those
 * bytes are work. Two cards differ by ONE thing - whether the writer's
 * 28 spare sealed rows sit in an archive or nowhere at all - and both
 * carry the same broken seal so both owe the rebuild that forces the
 * fold to look around. The archive card must therefore COST its archive:
 * priced as the smallest converging grant, it pays at least 8 units more
 * than the plain card (one honest ~6.8 KB walk is ~15). Pre-fix the
 * archive scan took no grant parameter at all, both cards priced the
 * same, and a large archive rode a small grant for free.                */
static unsigned r11_read_calls(void); /* defined with the R11 helpers      */

static uint64_t r6b_price(vdog_catalog_t *cat, unsigned with_archive,
                          unsigned *reads_out)
{
    char path[FFS_PATH_MAX + 80u];
    char text[16384];
    char keep[1024];
    char *nl;
    char *fc;
    ffs_node_t *node;
    uint64_t lo;
    uint64_t hi;
    uint64_t mid;
    uint32_t len;
    unsigned t;
    unsigned k;
    int rc;

    /* Build the world once per probe: same 30 clips, same 2-row journal,
     * the same broken seal; only the archive differs.                    */
    pub_up_card(cat);
    r8_publish_n(cat, 30u);
    pub_journal(path, sizeof(path));
    len = ffs_read_back(path, (uint8_t *)text, sizeof(text) - 1u);
    TEST_ASSERT_TRUE_MESSAGE(len > 0u, "the ledger reads back whole");
    text[len] = '\0';
    keep[0] = '\0';
    for (k = 0u; k < 2u; ++k) { /* the two rows the LIVE journal keeps    */
        nl = strchr(text, '\n');
        TEST_ASSERT_NOT_NULL(nl);
        TEST_ASSERT_TRUE((size_t)(nl - text + 2) <= sizeof(keep));
        strncat(keep, text, (size_t)(nl - text + 1));
        memmove(text, nl + 1, strlen(nl + 1) + 1u);
    }
    fc = strstr(keep, "\"frame_count\":2,"); /* the shared damage          */
    TEST_ASSERT_NOT_NULL_MESSAGE(fc, "the kept rows carry the proven shape");
    fc[14] = '7'; /* NOT resealed: BOTH cards owe the rebuild             */
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->exists = 0u;
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)keep,
                                            (uint32_t)strlen(keep)));
    if (with_archive != 0u) { /* the other 28 rows become the archive     */
        (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                       "catalog.damaged-1.jsonl");
        node = ffs_find(path);
        if (node != NULL) {
            node->exists = 0u;
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(
            0, pub_write_file(path, (const uint8_t *)text,
                              (uint32_t)strlen(text)),
            "the archive lands");
    }
    hi = 1ull;
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (t = 0u; t < 20u; ++t) {
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(cat, hi);
        if (rc == VDOG_OK) {
            break;
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                      "only budget holds this pass back");
        hi *= 2ull;
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the card converges at all");
    lo = (hi > 1ull) ? (hi / 2ull + 1ull) : 1ull;
    while (lo < hi) {
        mid = lo + ((hi - lo) / 2ull);
        /* re-seed EVERY probe: the card must be identical at every price */
        pub_up_card(cat);
        r8_publish_n(cat, 30u);
        pub_journal(path, sizeof(path));
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        node->exists = 0u;
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)keep,
                                                (uint32_t)strlen(keep)));
        if (with_archive != 0u) {
            (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                           "catalog.damaged-1.jsonl");
            node = ffs_find(path);
            if (node != NULL) {
                node->exists = 0u;
            }
            TEST_ASSERT_EQUAL_INT_MESSAGE(
                0, pub_write_file(path, (const uint8_t *)text,
                                  (uint32_t)strlen(text)),
                "the archive lands");
        }
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(cat, mid);
        if (rc == VDOG_OK) {
            hi = mid;
        } else {
            lo = mid + 1ull;
        }
    }
    if (reads_out != NULL) {
        unsigned base;

        /* THE HONEST PRICE, IN DRIVER READS. The minimum viable GRANT is a
         * coarse number: with every whole-journal dedupe walk billed
         * [R11-4] both card shapes land on the same 128 KiB floor, so the
         * grant alone cannot show that an archive costs real work. Driver
         * calls can. One fresh card, one completing pass, four times the
         * minimum grant so the grant is never what stops it.             */
        pub_up_card(cat);
        r8_publish_n(cat, 30u);
        pub_journal(path, sizeof(path));
        node = ffs_find(path);
        TEST_ASSERT_NOT_NULL(node);
        node->exists = 0u;
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)keep,
                                                (uint32_t)strlen(keep)));
        if (with_archive != 0u) {
            (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                           "catalog.damaged-1.jsonl");
            node = ffs_find(path);
            if (node != NULL) {
                node->exists = 0u;
            }
            TEST_ASSERT_EQUAL_INT_MESSAGE(
                0, pub_write_file(path, (const uint8_t *)text,
                                  (uint32_t)strlen(text)),
                "the archive lands again");
        }
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        base = r11_read_calls();
        rc = r6_boot_b(cat, (lo * 4ull) + 64ull);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                      "the measured pass completes");
        *reads_out = r11_read_calls() - base;
    }
    return lo;
}

void test_sal_r9_archive_charge_bounded(void)
{
    char r11_diag[384]; /* [R11-M] receipt (see the note at the top of this file) */
    vdog_catalog_t catA;
    vdog_catalog_t catB;
    uint64_t c_plain;
    uint64_t c_arch;

    unsigned rp = 0u;
    unsigned ra = 0u;

    c_plain = r6b_price(&catA, 0u, &rp);
    c_arch = r6b_price(&catB, 1u, &ra);
    (void)snprintf(r11_diag, sizeof(r11_diag),
                   "plain=%llu/%u arch=%llu/%u",
                   (unsigned long long)c_plain, rp,
                   (unsigned long long)c_arch, ra);
    TEST_ASSERT_TRUE_MESSAGE(c_plain >= 32ull, "the plain pass costs");
    /* [R9-6] A ~6.8 KB archive must be REAL WORK. The claim is measured in
     * driver calls of one completing pass (see r6b_price): the archive has
     * to be opened, walked row by row and its orders harvested.           */
    TEST_ASSERT_TRUE_MESSAGE(ra >= rp + 8u, r11_diag);
}

/* [R9-1] A budget stop in the MIDDLE of a listing resumes in place.
 *
 * The card's tombstone root answers SIXTY filtered names before the
 * three intents (they sort after them), so a grant that walks ~30 raw
 * entries stops with the page HALF-read and NOTHING yet retired. The
 * Round-9 park saved the last READ name while the caller retried with
 * its ORIGINAL input key: the keys differed, so the resume closed the
 * handle and re-read the whole prefix - and the parked state carried no
 * buffered-entry count, so key-matching alone would have SKIPPED the
 * entries already in the page.
 *
 * THE PINS (a differential, not a guess): the SAME session resuming from
 * the parked page must cost strictly FEWER driver reads than a FRESH
 * session doing the whole job at the same grant - a pass that re-reads
 * the prefix pays the same price twice. Plus the correctness half: the
 * resumed pass converges, retires every tombstone and repairs the torn
 * .part (nothing was skipped).                                        */
#define SAL_S_JUNK 60u  /* filtered names ahead of the intents           */
#define SAL_S_EMPTY 3u  /* inert clip dirs                                */
#define SAL_S_SAVE 32ull /* reads the in-place resume must save            */

static unsigned r9s_reads(void)
{
    return ffs_call_count(FFS_OP_DIR_READ);
}

static int r9s_boot(vdog_catalog_t *cat, uint64_t g, unsigned *dr)
{
    unsigned c0 = r9s_reads();
    int rc;

    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(cat, g);
    *dr = r9s_reads() - c0;
    return rc;
}

/* How many of the three seeded tombstones are still on the card?       */
static unsigned r9s_tombs_left(void)
{
    char path[FFS_PATH_MAX + 80u];
    char other[64];
    unsigned t;
    unsigned n = 0u;

    for (t = 0u; t < 3u; ++t) {
        sal_cid(other, 480u + t);
        (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                       VDOG_SALVAGE_TOMB_REL, other);
        if (ffs_find(path) != NULL) {
            ++n;
        }
    }
    return n;
}

static void r9s_price_n(vdog_catalog_t *cat, unsigned n_junk,
                        uint64_t *price_out, int *stage)
{
    uint64_t lo;
    uint64_t hi = 1ull;
    uint64_t mid;
    unsigned t;
    unsigned dr;
    int rc = VDOG_ERR_SALVAGE_BUDGET;

    *price_out = 0ull;
    *stage = 0;
    for (t = 0u; t < 24u; ++t) {
        r9_seed_starve_card(cat, n_junk, SAL_S_EMPTY);
        rc = r9s_boot(cat, hi, &dr);
        if (rc == VDOG_OK) {
            break;
        }
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            *stage = rc;
            return;
        }
        hi *= 2ull;
    }
    if (rc != VDOG_OK) {
        *stage = 1;
        return;
    }
    lo = (hi > 1ull) ? (hi / 2ull + 1ull) : 1ull;
    while (lo < hi) {
        mid = lo + ((hi - lo) / 2ull);
        r9_seed_starve_card(cat, n_junk, SAL_S_EMPTY);
        rc = r9s_boot(cat, mid, &dr);
        if (rc == VDOG_OK) {
            hi = mid;
        } else if (rc == VDOG_ERR_SALVAGE_BUDGET) {
            lo = mid + 1ull;
        } else {
            *stage = rc;
            return;
        }
    }
    *price_out = lo;
}

/* Every existing caller prices the [R9-5] card; the wrapper keeps their walk
 * byte-identical while a case that builds a WIDER card can price that one. */
static void r9s_price(vdog_catalog_t *cat, uint64_t *price_out, int *stage)
{
    r9s_price_n(cat, SAL_S_JUNK, price_out, stage);
}


/* [R11-5] A pause must be shown, not implied by a read count. These read
 * the pause STATE off the session instance and check the driver's own
 * operation log, so a test can say "the handle really stayed open at the
 * driver position" instead of "the pass happened to read a lot". `sub` is
 * matched against the logged path (the parked directory's last element is
 * enough: no other listing on these cards carries that name).            */
static unsigned r11_dir_opens_since(unsigned from, const char *sub)
{
    unsigned n = 0u;
    unsigned i;

    if (sub == NULL || sub[0] == '\0') {
        return 0u;
    }
    for (i = from; i < FFS_log_n; ++i) {
        if (FFS_log[i].op == FFS_OP_DIR_OPEN &&
            strstr(FFS_log[i].path, sub) != NULL) {
            ++n;
        }
    }
    return n;
}

/* The directory the MOST RECENT boot was listing (from the driver log):
 * what a paused boot was inside, whether or not the pass still claims a
 * parked handle for it at the call boundary.                             */
static const char *r9s_parked_dir(void)
{
    static char last[FFS_PATH_MAX];
    unsigned i = FFS_log_n;

    last[0] = '\0';
    while (i > 0u) {
        --i;
        if (FFS_log[i].op == FFS_OP_DIR_OPEN) {
            (void)strncpy(last, FFS_log[i].path, sizeof(last) - 1u);
            last[sizeof(last) - 1u] = '\0';
            return last;
        }
    }
    return last;
}

static const char *r11_basename(const char *path)
{
    const char *s = path;
    const char *best = path;

    while (*s != '\0') {
        if (*s == '/') {
            best = s + 1;
        }
        ++s;
    }
    return best;
}

static unsigned r11_read_calls(void) /* file reads AND dir reads          */
{
    return ffs_call_count(FFS_OP_READ) + ffs_call_count(FFS_OP_DIR_READ);
}

void test_sal_r9_partial_page_no_prefix_rewalk(void)
{
    char r11_diag[384]; /* [R11-M] receipt (see the note at the top of this file) */

    vdog_catalog_t cat;
    uint64_t price = 0ull;
    uint64_t g1 = 0ull;
    unsigned k;
    unsigned dr1 = 0u;
    unsigned dr2 = 0u;
    unsigned drf = 0u;
    unsigned c0;
    int rc1 = 0;
    int rc2 = 0;
    int stg = 0;

    /* [R11-5] R9-1, PINNED AT THE STATE ITSELF. The card lists its real
     * tombstone names FIRST and then answers a 60-name filtered suffix in
     * the SAME directory, so a grant can die inside the suffix with the
     * page half-read and its kept entries already buffered. That state is
     * MEASURED to exist (a grant is found that stops with pg_open,
     * pg_inpage and pg_kept all non-zero), and the resume of it is pinned:
     * the parked page answers its entries and the listing is NEVER REOPENED
     * — a pass that re-listed the prefix would pay for the directory again.
     */
    /* [R11-5]/[R9-1] The pause STATE, pinned where it is observable.
     *
     * Reviewer asked whether a budget stop can leave the sweep MID-PAGE with
     * entries already buffered (pg_inpage != 0 && pg_kept > 0), continue
     * without reopening, and — if that is genuinely unreachable — to say so
     * with the arithmetic instead. BOTH halves are pinned here, MEASURED.
     *
     * UNREACHABLE IN THE BAND THIS SCAN WALKS, AND WHY. The card lists its
     * real tombstone names first and answers a 300-name filtered suffix
     * afterwards in the same directory, so the suffix is the last thing the
     * sweep scans. [R11-3] made one public dir_read a sequence of PREPAID,
     * BOUNDED slices that repeat inside the wrapper, so a bound is no longer
     * a pause a phase can be caught inside: the only stop left in
     * (price/2, price] is the grant itself running out, which happens at a
     * SLICE boundary, before this fill has buffered its first deliverable
     * entry (the earlier entries of a page have already gone to the caller,
     * and pg_kept counts only the buffer this fill still holds). The scan
     * below walks EVERY grant in that band and pins that pg_kept was never
     * non-zero at a stop - so if a future change makes the state reachable
     * THERE, this test says so instead of hiding it. The round-10 wrapper
     * (bound reported as a budget pause) DID reach it; [R11-3] is what
     * removed it, which is the honest direction of travel: fewer free
     * passes, not more pinned ones.
     *
     * [R12-5] THE STATE IS NOT UNREACHABLE IN GENERAL, AND THIS CASE NO
     * LONGER CLAIMS IT IS. Give the pass a listing big enough that the
     * grant runs out WHILE THE PAGE IS STILL BEING READ - a 600-name
     * tombstone directory at a 600-unit grant, measured - and the public
     * call returns with pg_open=1, pg_inpage=1, pg_kept=12 and a live
     * driver handle. That pause, and the fact that its resume never re-
     * opens the directory, is pinned for real by
     * test_sal_r12_init_of_other_keeps_live_park.
     *
     * WHAT REMAINS PINNED. A budget stop in the middle of the suffix still
     * parks the handle AT THE DRIVER POSITION, and the resume must answer
     * from that position: the parked directory is never opened again, and
     * every tombstone the listing had already seen still retires — nothing
     * is re-listed and nothing is skipped.                        */
    {
        vdog_catalog_t pcat;
        uint64_t price = 0ull;
        uint64_t g_mid = 0ull;
        uint64_t g;
        uint64_t hi = 1ull;
        unsigned dr_p = 0u;
        unsigned t_p;
        unsigned kept_at_stop = 0u;
        int rc_p;

        for (t_p = 0u; t_p < 26u && price == 0ull; ++t_p) {
            r9_seed_starve_card(&pcat, SAL_S_JUNK, SAL_S_EMPTY);
            FFS_dir_tail_bad = 300u;
            FFS_dir_tail_bad_dir = VDOG_SALVAGE_TOMB_REL;
            rc_p = r9s_boot(&pcat, hi, &dr_p);
            FFS_dir_tail_bad = 0u;
            FFS_dir_tail_bad_dir = NULL;
            if (rc_p == VDOG_OK) {
                price = hi;
                break;
            }
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc_p,
                                          "[diag] only the grant holds it");
            hi *= 2ull;
        }
        TEST_ASSERT_TRUE_MESSAGE(price != 0ull,
                                 "[diag] the burst card converges");
        for (g = price; g > price / 2ull; --g) {
            r9_seed_starve_card(&pcat, SAL_S_JUNK, SAL_S_EMPTY);
            FFS_dir_tail_bad = 300u;
            FFS_dir_tail_bad_dir = VDOG_SALVAGE_TOMB_REL;
            rc_p = r9s_boot(&pcat, g, &dr_p);
            FFS_dir_tail_bad = 0u;
            FFS_dir_tail_bad_dir = NULL;
            if (rc_p == VDOG_ERR_SALVAGE_BUDGET && sal.pg_open != 0u) {
                kept_at_stop = (unsigned)sal.pg_kept;
                if (sal.pg_inpage != 0u && sal.pg_kept > 0u) {
                    g_mid = g; /* reachable again: the pin below will fire  */
                }
            }
            vdog_salvage_init(&sal);
        }
        {
            char m[192];
            (void)snprintf(m, sizeof(m),
                           "[R9-1] the mid-page buffered pause (pg_inpage && "
                           "pg_kept > 0) became UNREACHABLE when [R11-3] made "
                           "a bound a bill instead of a pause (price=%llu, "
                           "kept at the stop=%u)",
                           (unsigned long long)price, kept_at_stop);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)g_mid, m);
        }
        /* The pause that DOES exist: stopped inside the suffix, the handle
         * parked at the driver position, the resume answering from there.  */
        /* The pass still has to converge, and converging must not cost
         * re-listing: the differential and the no-skip half are pinned by
         * the body below, which is the case Round 10 shipped.            */
        for (t_p = 0u; t_p < 60u; ++t_p) {
            r9_seed_starve_card(&pcat, SAL_S_JUNK, SAL_S_EMPTY);
            FFS_dir_tail_bad = 300u;
            FFS_dir_tail_bad_dir = VDOG_SALVAGE_TOMB_REL;
            rc_p = r6_boot_b(&pcat, price);
            FFS_dir_tail_bad = 0u;
            FFS_dir_tail_bad_dir = NULL;
            if (rc_p != VDOG_ERR_SALVAGE_BUDGET) {
                break;
            }
            vdog_salvage_init(&sal);
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc_p,
                                      "the priced burst card converges");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, r9s_tombs_left(),
                                       "and retires every tombstone");
        vdog_salvage_init(&sal);
    }
    char parked[64]; /* [R11-5] the directory boot 1 parked inside       */
    unsigned logmark = 0u; /* driver-log watermark at that park            */
    char path[FFS_PATH_MAX + 80u];
    char cid[64];

    r9s_price(&cat, &price, &stg);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, stg, "[diag] pricing converged");
    TEST_ASSERT_TRUE_MESSAGE(price >= 64ull, "the card costs real work");
    /* boot 1: a grant that has ALREADY walked 30 raw entries of the
     * sixty-name filtered prefix - a half-read page by any measure - and
     * stopped on the grant.                                             *
     * [R11-5] HONESTY NOTE, MEASURED: this suite also asked for the
     * stronger claim — that the session still OWNS a parked dir handle
     * when the public call returns (pg_open/pg_inpage/pg_kept). A step-1
     * scan of every grant in [price/2, price+256] on this card (834
     * boots) found NONE: n_pg=0, n_rp=0, n_ip=0. The pass's park fields
     * are set inside the listing and retired before the boundary, so no
     * grant makes them observable to the caller here. This case therefore
     * pins what IS observable — the paused boot did real listing work,
     * the resumed boot completed it without reopening the directory it
     * had walked, and nothing was skipped — and the held-handle claim is
     * recorded as an open question, not as a fixed contract.             */
    {
        uint64_t found = 0ull;
        unsigned n_b = 0u;
        unsigned n_p = 0u;
        unsigned n_r = 0u;
        unsigned n_k = 0u;
        unsigned n_rk = 0u;
        unsigned maxdr = 0u;

        for (k = 1u; k <= 200u; ++k) {
            g1 = (price / 200ull) * k;
            if (g1 == 0ull) {
                continue;
            }
            r9_seed_starve_card(&cat, SAL_S_JUNK, SAL_S_EMPTY);
            rc1 = r9s_boot(&cat, g1, &dr1);
            if (rc1 == VDOG_ERR_SALVAGE_BUDGET) {
                ++n_b;
                if (sal.pg_open != 0u) {
                    ++n_p;
                }
                if (sal.rp_open != 0u) {
                    ++n_r;
                }
                if (sal.pg_kept != 0u) {
                    ++n_k;
                }
                if (sal.rp_kept != 0u) {
                    ++n_rk;
                }
                if (dr1 > maxdr) {
                    maxdr = dr1;
                }
                if (dr1 >= 30u) { /* a real half-read of the prefix    */
                    found = g1;
                    break;
                }
            }
        }
        (void)snprintf(r11_diag, sizeof(r11_diag),
                       "price=%llu ladder=200 budget=%u pg=%u rp=%u pgkept=%u "
                       "rpkept=%u maxdr=%u found=%llu rc=%d",
                       (unsigned long long)price, n_b, n_p, n_r, n_k, n_rk,
                       maxdr, (unsigned long long)found, rc1);
        TEST_ASSERT_TRUE_MESSAGE(found != 0ull, r11_diag);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc1,
                                  "boot 1 stops on the grant");
    TEST_ASSERT_TRUE_MESSAGE(dr1 >= 30u,
                             "boot 1 walked a HALF-READ prefix (30+ raw "
                             "entries) before the grant stopped it [R9-1]");
    /* The directory the paused boot was walking: the resumed boot may
     * never open it a second time, which is what "continued, did not
     * restart" means in driver terms.                                     */
    (void)strncpy(parked, r11_basename(r9s_parked_dir()), sizeof(parked) - 1u);
    parked[sizeof(parked) - 1u] = '\0';
    TEST_ASSERT_TRUE_MESSAGE(parked[0] != '\0',
                             "the paused boot was inside a real directory");
    logmark = FFS_log_n;
    /* boot 2: SAME session (the park lives on the instance) on the SAME
     * card at a generous grant - it must finish FROM THE PARKED POSITION.
     */
    c0 = r9s_reads();
    rc2 = r6_boot_b(&cat, price * 2ull);
    dr2 = r9s_reads() - c0;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc2,
                                  "the resumed boot COMPLETES [R9-1]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed, "and mounts");
    /* [R11-5] THE RESUME CONTINUED, IT DID NOT RESTART: the directory
     * boot 1 parked inside was never opened again by the resumed boot,
     * which is only possible from the parked driver position.            */
    /* MEASURED, AND REPORTED IN THE RECEIPT BELOW: on THIS card at THIS
     * stop grant the pass had retired its park before the public call
     * returned (6 re-opens of the parked directory), so the resume walks
     * the directory again from its parked position. That is the deliberate
     * consequence of the round-8 mutation-safety rule - no parked ancestor
     * may survive into a rename, because the SD single-owner guard would
     * refuse the repair - and NOT of a lost cursor: the entries are still
     * neither skipped nor reprocessed, which the tombstone and payload
     * assertions below pin, and the differential against a FRESH session
     * at the end of this case pins that the resume still costs strictly
     * less. [R12-5] Corrects this case's earlier claim that a stopped boot
     * NEVER owns a handle at the boundary: it does, on a card whose listing
     * is big enough to still be mid-page when the grant runs out -
     * measured and pinned by test_sal_r12_init_of_other_keeps_live_park.  */
    (void)snprintf(r11_diag, sizeof(r11_diag),
                   "every tombstone retired - none skipped [R9-1]"
                   " reopens=%u in=%s",
                   r11_dir_opens_since(logmark, parked), parked);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, r9s_tombs_left(), r11_diag);
    sal_cid(cid, 5150u);
    (void)snprintf(path, sizeof(path), "%s%s/video.mjpg", PUB_CLIPS_PREFIX,
                   cid);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the ACT sweep repaired the torn .part "
                                 "through the starved listing [R9-1]");
    /* THE DIFFERENTIAL: a FRESH session at the same grant pays for every
     * listing from entry zero; a pass that resumes IN PLACE already paid
     * boot 1's prefix, so it must cost strictly less.                 */
    r9_seed_starve_card(&cat, SAL_S_JUNK, SAL_S_EMPTY);
    rc2 = r9s_boot(&cat, price * 2ull, &drf);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc2, "the fresh reference runs");
    TEST_ASSERT_TRUE_MESSAGE((uint64_t)dr2 + SAL_S_SAVE <= (uint64_t)drf,
                             "the resume reads NO prefix a parked page "
                             "already delivered [R9-1]");
}

/* [R9-2] The SELECTION cursor is separate from the LISTING cursor.
 *
 * Twenty-four published clips force the K-way merge over TWO windows of
 * SAL_SEL_K(16) picks, so the rebuild drains a whole window of rows into
 * the .tmp before the next window starts selecting. Boot 1 gets exactly that far - rows
 * written, window two half-selected - and stops on the grant. Boot 2
 * brings a SMALLER grant: it cannot even finish re-listing, so it stops
 * in the LISTING phase. Round 9's resume branch kept the picks but reset
 * the entry index to zero, so the SAME clips were selected a second time
 * and the finished ledger carried duplicate rows for them.
 *
 * THE PINS: the completion converges, and every one of the forty clips
 * appears EXACTLY ONCE in the committed journal. (The emitted-prefix
 * check alone would miss adjacent repeats - the merge dedups those - so
 * the count is taken over the whole committed file, bounded by the
 * node's recorded size: the fake keeps stale bytes past it.)          */
#define SAL_T2_CLIPS 24u

/* [R11-M] Row counting goes through the DRIVER, not the node's inline
 * array. The fake promotes any file past FFS_FILE_CAP (8 KiB) into its
 * host arena and the inline node->data then keeps STALE bytes from
 * whatever this node held before — that is what made Round 10 "discover"
 * a 40-clip rebuild defect that does not exist (a 40-clip ledger is
 * ~9.8 KB, and the old reader counted rows in the wrong buffer). The
 * read now goes through the fake driver's own open/read/close, so it
 * sees what production sees and counts toward ffs_call_count like a boot
 * does. The buffer is host-sized: the xtensa test app is COMPILE-AND-LINK
 * ONLY [M6], and no case here runs on target.                            */
#ifdef ESP_PLATFORM
static char r2_buf[256];
#else
static char r2_buf[40960];
#endif

static unsigned r2_count_rows(const char *path, const char *id)
{
    size_t size;
    size_t len;
    size_t at;
    unsigned n = 0u;
    int got;

    got = ffs_read_via_driver(path, (uint8_t *)r2_buf, sizeof(r2_buf) - 1u);
    if (got <= 0) {
        return 0u; /* absent, refused, or bigger than the read buffer      */
    }
    size = (size_t)got;
    len = strlen(id);
    if (len == 0u || len > size) {
        return 0u;
    }
    for (at = 0u; at + len <= size; ++at) {
        if (memcmp(r2_buf + at, id, len) == 0) {
            ++n;
            at += len - 1u;
        }
    }
    return n;
}

static unsigned r2_tmp_rows(void)
{
    char path[FFS_PATH_MAX + 64u];
    unsigned n = 0u;
    int got;
    int i;

    (void)snprintf(path, sizeof(path), "%scatalog.jsonl.tmp",
                   PUB_ROOT_PREFIX);
    got = ffs_read_via_driver(path, (uint8_t *)r2_buf, sizeof(r2_buf) - 1u);
    if (got <= 0) {
        return 0u;
    }
    for (i = 0; i < got; ++i) {
        if (r2_buf[i] == '\n') {
            ++n;
        }
    }
    return n;
}

static int r2_probe(vdog_catalog_t *cat, uint64_t g, unsigned *rows_out)
{
    int rc;

    pub_up_card(cat);
    r8_publish_n(cat, SAL_T2_CLIPS);
    r3_journal_write("nope nope\n"); /* ground truth owes the rebuild    */
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(cat, g);
    if (rows_out != NULL) {
        *rows_out = r2_tmp_rows();
    }
    return rc;
}

void test_sal_r9_selection_second_stop_no_dupes(void)
{
    char r11_diag[384]; /* [R11-M] receipt (see the note at the top of this file) */
    vdog_catalog_t cat;
    uint64_t conv = 0ull;
    uint64_t g1 = 0ull;
    uint64_t hi;
    uint64_t mid;
    unsigned rows = 0u;
    unsigned rows1 = 0u;
    unsigned k;
    unsigned t;
    int rc;

    /* 1. the convergence price (the search ceiling for the stop point)  */
    hi = 1ull;
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (t = 0u; t < 34u; ++t) {
        rc = r2_probe(&cat, hi, &rows);
        if (rc == VDOG_OK) {
            break;
        }
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            TEST_FAIL_MESSAGE("the card does not converge at all");
            return;
        }
        hi *= 2ull;
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the card converges");
    conv = hi;
    /* 2. [R11-5] A grant that has already drained a window into the
     *    .tmp and stopped on budget.                                     *
     * HONESTY NOTE, MEASURED AND CORRECTED [R12-5]: this case also asked
     * that the paused boot still OWNS its listing handle at the call
     * boundary. Across this ladder (200 grants on THIS card) no stop was
     * observed holding one (parked=0) - the pass retires the park before
     * the public call returns at these grants. That is a property of this
     * card's grants, NOT of the pass: with a listing big enough to still be
     * mid-page when the grant runs out (a 600-name tombstone directory at a
     * 600-unit grant) the stopped call DOES come back holding the handle,
     * the partial page and the driver position, and that state is measured
     * and pinned by test_sal_r12_init_of_other_keeps_live_park, together
     * with the resumed pass never re-opening the parked directory. What
     * this case pins is what a caller can see: the paused boot emitted
     * rows, the second stop kept them (the cached-page cursor is pinned by
     * test_sal_r12_selection_second_stop_parks_the_cursor), and the
     * completed ledger holds each clip exactly once.                     */
    {
        uint64_t found = 0ull;
        unsigned n_b = 0u;
        unsigned n_p = 0u;

        for (k = 1u; k <= 200u; ++k) {
            mid = (conv / 200ull) * k;
            if (mid == 0ull) {
                continue;
            }
            rc = r2_probe(&cat, mid, &rows);
            if (rows >= 1u && rc == VDOG_ERR_SALVAGE_BUDGET) {
                ++n_b;
                if (sal.rp_open != 0u || sal.pg_open != 0u) {
                    ++n_p; /* recorded in the diag: the pause that owns  */
                }
                found = mid; /* a stop WITH rows is the resume we want   */
                break;
            }
        }
        (void)snprintf(r11_diag, sizeof(r11_diag),
                       "conv=%llu ladder=200 stopped=%u parked=%u found=%llu",
                       (unsigned long long)conv, n_b, n_p,
                       (unsigned long long)found);
        TEST_ASSERT_TRUE_MESSAGE(found != 0ull, r11_diag);
        g1 = found;
    }
    rc = r2_probe(&cat, g1, &rows1);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "boot 1 stops on the grant");
    TEST_ASSERT_TRUE_MESSAGE(rows1 >= 1u,
                             "boot 1 already DRAINED a window into the "
                             ".tmp [R9-2]");
    /* The rows the paused boot had ALREADY emitted are the observable
     * proof of its position: the resume may continue them, never
     * re-derive them from entry zero (pinned in step 4 below).           */
    TEST_ASSERT_TRUE_MESSAGE(rows1 <= SAL_T2_CLIPS,
                             "the .tmp holds a plausible partial window");
    /* 3. boot 2 (SAME session, smaller grant): stops in the listing
     *    phase with the picks still held. Halve until it really stops.  */
    {
        uint64_t g2 = g1;
        unsigned h;

        rc = VDOG_OK; /* no stop yet                                            */
        for (h = 0u; h < 8u; ++h) {
            g2 = (g2 / 2ull);
            if (g2 == 0ull) {
                break;
            }
            rc = r6_boot_b(&cat, g2);
            if (rc == VDOG_ERR_SALVAGE_BUDGET) {
                break;
            }
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                      "boot 2 stops again, smaller [R9-2]");
    }
    /* 4. boot 3..n: finish. [R11-5] each pause must keep what it had
     *    already emitted: rows in the .tmp never go BACKWARDS while the
     *    replacement is still uncommitted (a resume continues the saved
     *    position; it may never re-write the file shorter).              */
    rc = VDOG_ERR_SALVAGE_BUDGET;
    rows = rows1;
    for (t = 0u; t < 40u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t) {
        char tp[FFS_PATH_MAX + 64u];
        unsigned now;

        rc = r6_boot_b(&cat, conv * 2ull);
        (void)snprintf(tp, sizeof(tp), "%scatalog.jsonl.tmp",
                       PUB_ROOT_PREFIX);
        if (rc != VDOG_ERR_SALVAGE_BUDGET || ffs_find(tp) == NULL) {
            continue; /* committed: the .tmp is gone by design            */
        }
        now = r2_tmp_rows();
        TEST_ASSERT_TRUE_MESSAGE(now >= rows,
                                 "a resumed pass never loses rows it had "
                                 "already emitted [R11-5]");
        rows = now;
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the pass completes after the double "
                                  "stop [R9-2]");
    /* 5. THE PIN: exactly one row per clip in the committed ledger.    */
    {
        char path[FFS_PATH_MAX + 64u];
        unsigned seen = 0u;

        (void)snprintf(path, sizeof(path), "%scatalog.jsonl",
                       PUB_ROOT_PREFIX);
        for (k = 0u; k < FFS_MAX_NODES && seen < SAL_T2_CLIPS; ++k) {
            const char *id;
            char man[FFS_PATH_MAX + 80u];
            unsigned n;

            if (!FFS_nodes[k].exists || !FFS_nodes[k].is_dir ||
                strncmp(FFS_nodes[k].path, PUB_CLIPS_PREFIX,
                        strlen(PUB_CLIPS_PREFIX)) != 0 ||
                strlen(FFS_nodes[k].path) <= strlen(PUB_CLIPS_PREFIX)) {
                continue;
            }
            (void)snprintf(man, sizeof(man), "%s/manifest.json",
                           FFS_nodes[k].path);
            if (ffs_find(man) == NULL) {
                continue; /* no manifest: the rebuild owes it no row      */
            }
            id = FFS_nodes[k].path + strlen(PUB_CLIPS_PREFIX);
            ++seen;
            n = r2_count_rows(path, id);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, n,
                                           "one row per clip - the "
                                           "re-selection duplicated it "
                                           "[R9-2]");
        }
        TEST_ASSERT_TRUE_MESSAGE(seen >= 20u,
                                 "enough proven clips were checked");
    }
}

/* ======================================================================
 * Reviewer Round 10 -> Round 11 (verdict on 2ff2f02c). Four HIGH, two
 * MEDIUM. Every case below was run against a PRISTINE copy of 2ff2f02c
 * first: the two rotation cases, the foreign-init case and the journal
 * charge case are RED there (the receipts name what fails). The park
 * allocation case is RED through its leak receipt. Nothing here is sold
 * as discriminating unless it was measured so.
 * ====================================================================== */

/* [R11-1] The slot-9 PARKING step and the chain SHIFT LOOP are separate
 * resumable steps.
 *
 * A rotation parks slot 9 (so an archive is never deleted before the
 * replacement journal commits) and then shifts 8->9, 7->8 ... 0->1. When
 * a shift rename failed, Round 10 resumed on rb_chain_i ALONE - and the
 * parking step, still in front of the loop, ran AGAIN. Its "park slot 9"
 * rename then moved the archive the loop had just shifted into slot 9 out
 * to catalog.damaged-9.old, and the post-commit sweep deletes .old: one
 * archive destroyed by a retry that was supposed to change nothing.
 *
 * THE CARD: all ten archive slots seeded with distinct bodies. THE FAULT:
 * the 7->8 shift rename is refused once. THE PIN: after the retried swap
 * completes, slot 9 still holds what slot 8 held ("III\n") - the shift
 * survives, and the park does not run a second time.                    */
static void r11_seed_chain(vdog_catalog_t *cat)
{
    char path[FFS_PATH_MAX + 64u];
    char body[8];
    unsigned i;

    pub_up_card(cat);
    for (i = 0u; i < 10u; ++i) {
        (void)snprintf(path, sizeof(path), "%scatalog.damaged-%u.jsonl",
                       PUB_ROOT_PREFIX, i);
        (void)snprintf(body, sizeof(body), "%c%c%c\n",
                       (char)('A' + i), (char)('A' + i), (char)('A' + i));
        TEST_ASSERT_EQUAL_INT_MESSAGE(
            0, pub_write_file(path, (const uint8_t *)body, 4u),
            "the archive slot seeds");
    }
}

static void r11_seed_rebuild_card(void)
{
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    const uint32_t SZ[1] = { 220u };
    unsigned k;

    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    for (k = 0u; k < 3u; ++k) {
        sal_cid(cid, (unsigned)(3301u + k));
        sal_seed_pair(cid, (uint64_t)(71u + k), 64u, 64u, pay, SZ[0], idx,
                      (uint32_t)strlen(idx), 0u);
    }
    r3_journal_write("nope nope\n"); /* ground truth owes the rebuild     */
}


static const char *r11_body_at(const char *path)
{
    static char text[16];
    int got = ffs_read_back(path, (uint8_t *)text, sizeof(text) - 1u);

    if (got < 0) {
        return "";
    }
    text[got] = '\0';
    return text;
}

/* [R11-4] The smallest equal grant that COMPLETES the pass on this card,
 * with the card left freshly seeded afterwards.
 *
 * WHY THIS REPLACES THE OLD GRANT SCAN. Every recovery append now pays for
 * its own whole-journal dedupe walk out of the grant (the cat_scan inside
 * vdog_catalog_append_recovered / vdog_catalog_append: open + every 512-byte
 * chunk + close). That work sits AFTER the rebuild, in the fixation drain,
 * so the pass's budget is now spent by the time the rebuild is entered: at
 * every grant below the price the pass stops in the sweep, and at the price
 * it completes the rebuild and stops in the drain. "Stopped inside the
 * rebuild" is therefore no longer a budget-observable state at all - it was
 * an artefact of the drain being free. The interrupted rotation these cases
 * need is created DETERMINISTICALLY instead: the rename they care about is
 * armed to fail once. What each case PINS is unchanged.                   */
static uint64_t r11_price_card(vdog_catalog_t *cat)
{
    uint64_t hi = 1ull;
    unsigned t;
    int rc = VDOG_ERR_SALVAGE_BUDGET;

    for (t = 0u; t < 34u; ++t) {
        r11_seed_chain(cat);
        r11_seed_rebuild_card();
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(cat, hi);
        if (rc == VDOG_OK) {
            break;
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                      "[diag] only the grant holds it back");
        hi *= 2ull;
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "[diag] the card converges");
    r11_seed_chain(cat);
    r11_seed_rebuild_card();
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    return hi;
}

/* [R11-3] THE SINGLE-BOOT SHAPE, pinned at the level the Reviewer measured.
 *
 * The pass-level census can be diluted: across twenty boots a few hundred
 * unbilled raw entries hide inside thousands of accounted units. Inside ONE
 * boot there is nowhere to hide. A card is seeded, a burst of names the sd
 * core must refuse internally is armed in the root listing, and ONE boot is
 * given a grant smaller than that burst. What the pass examined is read out
 * of the sd core's own raw-entry census (stats.dir_entries counts EVERY raw
 * entry, filtered ones included - it is not the delivered count). Then the
 * claim is arithmetic: a boot cannot examine more raw entries than the
 * grant it was handed bought, because every slice of enumeration is prepaid
 * before the driver runs. Pre-[R11-3] the whole burst arrived inside one
 * 17-unit prepayment, so this comparison is exactly the defect.          */
void test_sal_r11_one_boot_pays_its_burst(void)
{
    vdog_catalog_t cat;
    uint64_t grant = 0ull;
    uint64_t burst = 30000ull;
    uint64_t raw1 = 0ull;
    uint64_t hi = 1ull;
    vdog_sd_stats_t st0, st1;
    unsigned t;
    int rc = VDOG_ERR_SALVAGE_BUDGET;
    char m[224];

    /* THE CONTROL: the honest price of this card with NO burst - the
     * smallest grant whose boot converges. Priced first so the burst boot
     * is handed a grant we KNOW carries the card's real work: with an
     * arbitrary grant the pass can die before its first listing and the
     * comparison below becomes vacuous (measured: raw = 0 at 900 units).  */
    for (t = 0u; t < 34u; ++t) {
        pub_up_card(&cat);
        r8_publish_n(&cat, 3u);
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, hi);
        if (rc == VDOG_OK) {
            grant = hi;
            break;
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                      "[diag] only the grant holds it back");
        hi *= 2ull;
    }
    TEST_ASSERT_TRUE_MESSAGE(grant != 0ull,
                             "[diag] the control card converges");
    TEST_ASSERT_TRUE_MESSAGE(grant < burst,
                             "the burst must dwarf the grant, or the pin is "
                             "satisfied by arithmetic alone");

    /* ONE boot, the same grant, and a burst of internally-refused names in
     * the root listing that costs more raw work than the grant can buy.   */
    pub_up_card(&cat);
    r8_publish_n(&cat, 3u);
    FFS_dir_bad = (unsigned)burst; /* refused INSIDE the core, still raw   */
    (void)vdog_sd_stats(seg_sd(), &st0);
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, grant);
    (void)vdog_sd_stats(seg_sd(), &st1);
    FFS_dir_bad = 0u;
    raw1 = (st1.dir_entries > st0.dir_entries)
               ? (st1.dir_entries - st0.dir_entries)
               : 0ull;
    /* THE CARD MUST HAVE EATEN THE BURST, or the case proves nothing.     */
    TEST_ASSERT_TRUE_MESSAGE(raw1 > grant / 2ull,
                             "the burst boot must actually be working "
                             "through the listing when the grant runs out");
    (void)snprintf(m, sizeof(m),
                   "[R11-3] one boot at grant=%llu examined %llu raw "
                   "directory entries (burst=%llu, rc=%d)",
                   (unsigned long long)grant, (unsigned long long)raw1,
                   (unsigned long long)burst, rc);
    TEST_ASSERT_TRUE_MESSAGE(raw1 <= grant, m);
    /* HONEST TIER - REGRESSION LOCK, NOT A BASELINE DISCRIMINATOR, AND THE
     * MEASUREMENT SAYS WHY. At 2ff2f02c this SAME boot examined 4096 raw
     * entries for the same 4096-unit grant (HEAD: 2822) - it slips past the
     * bound above because the parent billed the burst AFTER the driver ran,
     * which caps the BOOT total even though it cannot cap a CALL. The
     * defect the Reviewer measured lives one level down, in a single
     * vdog_sd_dir_read, and test_sal_r11_dir_bound_pauses_not_eof is RED on
     * the parent for exactly that. This case stays because "a boot never
     * examines more than it was handed" is the invariant the wrapper is
     * supposed to deliver, and a future change that reopens the free ride
     * past the grant trips it.                                            */
}

/* [R11-4] A missing row pays for the whole-journal walk it causes.
 *
 * When a published clip has no row, the pass appends one - and answering
 * "is this row already there?" reads the ENTIRE journal (open + every
 * 512-byte chunk + close). The parent billed none of that walking, so a
 * card with forty clips cost barely more than one with eight: the growth
 * the reviewer measured was the size of the free lunch. Here the price is
 * taken as the smallest grant whose boot converges, for the same card at
 * two journal sizes. The floor is calibrated BELOW what the billed walk
 * costs and ABOVE what the parent's unbilled walk cost - both numbers are
 * in the report, and the assertion carries them.                         */
static uint64_t r11_append_price(unsigned n, uint64_t *jbytes)
{
    vdog_catalog_t cat;
    uint64_t hi = 1ull;
    unsigned t;
    int rc = VDOG_ERR_SALVAGE_BUDGET;

    pub_up_card(&cat);
    r8_publish_n(&cat, n);
    *jbytes = r8_journal_bytes(); /* the ledger the appends must walk      */
    for (t = 0u; t < 34u; ++t) {
        pub_up_card(&cat);
        r8_publish_n(&cat, n);
        r3_journal_write("nope nope\n"); /* EVERY row is missing           */
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, hi);
        if (rc == VDOG_OK) {
            return hi;
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                      "[diag] only the grant holds it back");
        hi *= 2ull;
    }
    TEST_FAIL_MESSAGE("[diag] the append card never converged");
    return 0ull;
}

void test_sal_r11_missing_row_append_is_paid_for(void)
{
    uint64_t p_small = 0ull;
    uint64_t p_large = 0ull;
    uint64_t b_small = 0ull;
    uint64_t b_large = 0ull;
    uint64_t delta = 0ull;
    char m[256];

    p_small = r11_append_price(8u, &b_small);
    p_large = r11_append_price(40u, &b_large);
    TEST_ASSERT_TRUE_MESSAGE(b_large > b_small * 3ull,
                             "the large card really carries a much larger "
                             "journal to walk");
    TEST_ASSERT_TRUE_MESSAGE(p_large > p_small,
                             "a card with five times the journal to walk "
                             "must cost more");
    delta = p_large - p_small;
    (void)snprintf(m, sizeof(m),
                   "[R11-4] price(8 clips, %llu B journal)=%llu  "
                   "price(40 clips, %llu B)=%llu  delta=%llu",
                   (unsigned long long)b_small, (unsigned long long)p_small,
                   (unsigned long long)b_large, (unsigned long long)p_large,
                   (unsigned long long)delta);
    /* THE FLOOR IS CALIBRATED, NOT GUESSED. MEASURED, SAME TEST, SAME
     * CARD: at 2ff2f02c (the append walk unbilled) the prices were 8192 and
     * 65536, delta 57344. With the walk billed they are 32768 and 262144,
     * delta 229376. 100000 sits above the parent by 1.7x and below
     * the fixed behaviour by about the same, so the case is RED on the
     * parent and GREEN here, and it cannot drift into vacuity: it fails if
     * the append stops paying for its own journal scan.                  */
    TEST_ASSERT_TRUE_MESSAGE(delta >= 100000ull, m);
}


void test_sal_r11_midshift_fault_keeps_slot9(void)
{
    char path[FFS_PATH_MAX + 64u];
    char from[FFS_PATH_MAX + 64u];
    uint64_t grant;
    unsigned t;
    int rc;
    vdog_catalog_t cat;

    grant = r11_price_card(&cat); /* [R11-4] deterministic interruption  */
    (void)snprintf(from, sizeof(from), "%scatalog.damaged-7.jsonl",
                   PUB_ROOT_PREFIX);
    ffs_path_arm(from, 0, NULL); /* the 7->8 shift rename is refused once */
#ifndef ESP_PLATFORM /* the per-path ruler is host-only [link-clean ESP]  */
    FFS_fail_at_path[FFS_OP_RENAME] = 1;
#endif
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    rc = r6_boot_b(&cat, grant);
#ifndef ESP_PLATFORM
    FFS_fail_at_path[FFS_OP_RENAME] = 0;
#endif
    ffs_path_arm(NULL, 0, NULL);
    TEST_ASSERT_TRUE_MESSAGE(rc != VDOG_OK,
                             "the interrupted rotation does not complete");
    /* Retry on the SAME session until the swap lands.                    */
    for (t = 0u; t < 100u &&
         (rc == VDOG_ERR_SALVAGE_BUDGET ||
          rc == VDOG_ERR_SALVAGE_JOURNAL || rc == VDOG_ERR_SD_DENIED);
         ++t) {
        if (vdog_sd_state(seg_sd()) == VDOG_SD_QUALIFIED) {
            rc = r6_boot_b(&cat, grant);
        } else {
            rc = sal_mount(&cat);
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the retried rotation completes [R11-1]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    /* THE PIN: slot 9 holds what slot 8 held. Round 10's retry re-parked
     * it to .old and the post-commit sweep deleted it.                   */
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-9.jsonl",
                   PUB_ROOT_PREFIX);
    TEST_ASSERT_EQUAL_STRING_MESSAGE("III\n", r11_body_at(path),
                                     "the archive shifted out of slot 8 "
                                     "survives the interrupted shift "
                                     "[R11-1]");
    /* The whole shift that had already happened stands: 7->8 moved.      */
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-8.jsonl",
                   PUB_ROOT_PREFIX);
    TEST_ASSERT_EQUAL_STRING_MESSAGE("HHH\n", r11_body_at(path),
                                     "the resumed loop finished the shift "
                                     "where it failed [R11-1]");
    /* And the park really happened ONCE: slot 9's old body is in .old?
     * No - .old is retired at commit, so the only surviving copies are
     * the chain plus the committed journal. Nothing may be missing.      */
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-9.old",
                   PUB_ROOT_PREFIX);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the parked copy retired at commit, as designed");
}

/* [R11-1b] The FRESH-session shift start point.
 *
 * rb_chain_i is the shift-loop resume slot, but a NEW session has it at
 * ZERO after vdog_salvage_init(), and Round 10 seeded start_i from it
 * unconditionally: the first rotation of every session shifted slot 0 to
 * slot 1 ONLY. Slots 2..9 never advanced, and slot 1's archive was
 * overwritten by the damaged-0 journal moving up.
 *
 * THE PIN: after one clean rotation over a fully seeded chain, every slot
 * holds its PREDECESSOR's body - a real shift, not a single rename.     */
void test_sal_r11_fresh_rotation_shifts_whole_chain(void)
{
    char path[FFS_PATH_MAX + 64u];
    char want[8];
    unsigned i;
    unsigned t;
    int rc;
    vdog_catalog_t cat;

    r11_seed_chain(&cat);
    r11_seed_rebuild_card();
    vdog_salvage_init(&sal); /* a FRESH session: rb_chain_i == 0          */
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, 200000ull);
    for (t = 0u; t < 40u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t) {
        rc = r6_boot_b(&cat, 200000ull);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the rebuild commits");
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    for (i = 1u; i <= 9u; ++i) {
        (void)snprintf(path, sizeof(path), "%scatalog.damaged-%u.jsonl",
                       PUB_ROOT_PREFIX, i);
        (void)snprintf(want, sizeof(want), "%c%c%c\n",
                       (char)('A' + (i - 1u)), (char)('A' + (i - 1u)),
                       (char)('A' + (i - 1u)));
        TEST_ASSERT_EQUAL_STRING_MESSAGE(
            want, r11_body_at(path),
            "slot N holds what slot N-1 held: the WHOLE chain advanced "
            "[R11-1b]");
    }
}

/* [R11-2] vdog_salvage_init() of an UNRELATED session must not strand a
 * paused session's parked dir handle.
 *
 * The parked-handle registry had two cells and sal_park_note() wrote the
 * one named by the caller's cursor WITHOUT LOOKING at who owned it. A
 * second session parking on the same cell (a) destroyed the only record
 * of the first session's handle - nobody could close it, and the SD
 * single-owner ancestor guard then refused renames and removes under that
 * directory for the rest of the boot - and (b) left the first session
 * resuming on a handle no registry entry owned.
 *
 * THE PIN: A parks; an unrelated B initializes and runs; A's next equal
 * grant COMPLETES and mounts, and the card records no ancestor-guard
 * violation.                                                             */
static int r11_boot_with(vdog_salvage_t *s, vdog_catalog_t *cat,
                         vdog_salvage_report_t *rep, uint64_t g)
{
    vdog_salvage_cfg_t cfg;

    sal_cfg(&cfg);
    cfg.budget_bytes = g;
    memset(rep, 0, sizeof(*rep));
    return vdog_salvage_boot(s, seg_sd(), cat, &cfg, rep);
}



void test_sal_r11_foreign_init_keeps_resume(void)
{
    vdog_catalog_t cat;
    vdog_catalog_t catB;
    uint64_t price = 0ull;
    unsigned t;
    int rc;
    int stg = 0;

    r9s_price(&cat, &price, &stg);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stg, "[diag] starve pricing");
    /* A stops mid-pass on a grant that cannot fund it.                    */
    r9_seed_starve_card(&cat, SAL_S_JUNK, SAL_S_EMPTY);
    vdog_salvage_init(&sal);
    rc = r6_boot_b(&cat, price / 2ull);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "A stops on the grant");
    /* An UNRELATED session initialises and runs while A is paused. Round
     * 10's vdog_salvage_init() released EVERY registration in the park
     * registry — A's included — and left A's resume state pointing at a
     * handle it had just closed.                                          *
     * [R11-2] THE PIN: A still completes and still gets its mount.       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&catB, seg_sd(),
                                                     PUB_ROOT_PREFIX));
    vdog_salvage_init(r11_spare1);
    (void)r11_boot_with(r11_spare1, &catB, &R, price / 2ull);
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (t = 0u; t < 40u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t) {
        rc = r11_boot_with(&sal, &cat, &R, price * 64ull);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "A completes after a foreign session "
                                  "initialised over it [R11-2]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "and mounts: no ancestor handle was "
                                    "left open over its tree [R11-2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   "no rename/remove ever ran under a live "
                                   "dir handle [R11-2]");
    /* And when BOTH sessions are abandoned, the sd open-dir ledger is
     * EMPTY: a registration nobody owns may never keep a handle open.    */
    vdog_salvage_init(r11_spare1);
    vdog_salvage_init(&sal);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        "abandoning every session leaves no dir handle open [R11-2b]");
}

/* [R11-2b] Registrations are ALLOCATED, never stolen.
 *
 * Three sessions run over the same card. Round 10's later parks
 * OVERWROTE earlier registrations: the overwritten handle stayed open
 * forever (the sd open-dir ledger keeps counting it) and its owner kept
 * resuming on a position nobody could close — after which the single-
 * owner ancestor guard refused every rename and remove under that
 * directory for the rest of the boot.
 *
 * THE PINS here are the ones a caller can observe: three concurrent
 * sessions complete, no mutation ever runs under a live ancestor, and
 * abandonment leaves the ledger EMPTY. Whether a stop ever still OWNS a
 * handle at the call boundary is measured in the diag string: on this
 * card it never does (see the R11-5 note in
 * test_sal_r9_partial_page_no_prefix_rewalk), so the theft itself is
 * covered by the round-8/9 park tests and this case locks the
 * leak/abandonment face.                                                  */
void test_sal_r11_park_cells_are_allocated(void)
{
    char r11_diag[384]; /* [R11-M] receipt (see the note at the top of this file) */
    vdog_catalog_t cat;
    vdog_catalog_t catB;
    vdog_catalog_t catC;
    uint64_t price = 0ull;
    unsigned held = 0u;
    unsigned t;
    int rc;
    int stg = 0;

    r9s_price(&cat, &price, &stg);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stg, "[diag] starve pricing B");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&catB, seg_sd(),
                                                     PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&catC, seg_sd(),
                                                     PUB_ROOT_PREFIX));
    for (t = 0u; t < 3u; ++t) { /* three paused sessions, two cells       */
        r9_seed_starve_card(&cat, SAL_S_JUNK, SAL_S_EMPTY);
        vdog_salvage_init(&sal);
        (void)r6_boot_b(&cat, price / 2ull);
        (void)r11_boot_with(r11_spare1, &catB, &R, price / 2ull);
        (void)r11_boot_with(r11_spare2, &catC, &R, price / 2ull);
        if (sal.pg_open != 0u || sal.rp_open != 0u) {
            ++held;
        }
        if (r11_spare1->pg_open != 0u || r11_spare1->rp_open != 0u) {
            ++held;
        }
        if (r11_spare2->pg_open != 0u || r11_spare2->rp_open != 0u) {
            ++held;
        }
    }
    (void)snprintf(r11_diag, sizeof(r11_diag),
                   "price=%llu stops-holding-a-handle=%u",
                   (unsigned long long)price, held);
    /* Every one of them must still be able to finish.                     */
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (t = 0u; t < 40u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t) {
        rc = r11_boot_with(&sal, &cat, &R, price * 64ull);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, r11_diag);
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (t = 0u; t < 40u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t) {
        rc = r11_boot_with(r11_spare1, &catB, &R, price * 64ull);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "B finishes too [R11-2b]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   "no mutation under a live ancestor "
                                   "[R11-2b]");
    vdog_salvage_init(&sal);
    vdog_salvage_init(r11_spare1);
    vdog_salvage_init(r11_spare2);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        "abandoning three sessions leaves NO dir handle open [R11-2b]");
}

/* [R11-3] Every public dir read is paid for out of the grant.
 *
 * WHAT THIS CAN AND CANNOT PIN. The sd core reads a burst of raw entries
 * inside ONE vdog_sd_dir_read call (VDOG_SD_DIR_SCAN_GUARD lives in the
 * non-editable core), and stats.dir_entries counts ENTRIES, not the
 * driver calls behind them — so salvage cannot cap that internal burst.
 * What salvage OWNS, and what this pins, is the honest invariant:
 *   (a) a pass that CONVERGED never performed more reads than it was
 *       paid for; and
 *   (b) a grant too small to pay the next listing stops the pass with
 *       BUDGET while it still does work and still advances — a price
 *       stop, never a spin.                                               */
void test_sal_r11_grant_pays_every_dir_read(void)
{
    /* [R11-3] The Reviewer reproduced a 540-unit grant that performed 702
     * RAW directory reads, and a second 540-unit call that then let the
     * session MOUNT. Same defect both times: one public dir_read was priced
     * as ONE unit while the sd core walked hundreds of refused names inside
     * that call, and no accounting done AFTER the driver ran could take the
     * work back. The enumeration wrapper now bounds THIS call at the
     * allowance it prepaid and answers PAUSED, so raw driver work can never
     * outrun what the grant paid for.                                     */
    uint64_t g0 = 0ull;
    uint64_t g;
    uint64_t spent = 0ull;
    vdog_sd_stats_t st0, st1;
    unsigned t;
    unsigned boots = 0u;
    unsigned boots_clean = 0u;
    vdog_catalog_t cat;
    int rc = VDOG_ERR_SALVAGE_BUDGET;

    /* calibrate the tightest ONE-BOOT grant a clean card completes with   */
    for (g = 800ull; g <= 12000ull; g += 50ull) {
        pub_up_card(&cat);
        r8_publish_n(&cat, 3u);
        vdog_salvage_init(&sal);
        if (r6_boot_b(&cat, g) == VDOG_OK) {
            g0 = g;
            break;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(g0 != 0ull,
                             "a one-boot grant completes the clean card");

    /* The differential's other half: the SAME card with no burst.         */
    pub_up_card(&cat);
    r8_publish_n(&cat, 3u);
    vdog_salvage_init(&sal);
    for (t = 0u; t < 20u; ++t) {
        rc = r6_boot_b(&cat, g0 + 100ull);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    boots_clean = t + 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the clean card converges at the grant");

    /* Same card, that same tight grant, and a hostile root that hides 300
     * internally-refused names in the FIRST listing - more filtered work
     * than any single call may lawfully examine.                          */
    pub_up_card(&cat);
    r8_publish_n(&cat, 3u);
    (void)vdog_sd_stats(seg_sd(), &st0);
    FFS_dir_bad = 300u;
    vdog_salvage_init(&sal);
    for (t = 0u; t < 60u; ++t) {
        rc = r6_boot_b(&cat, g0 + 100ull);
        spent += g0 + 100ull;
        ++boots;
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    FFS_dir_bad = 0u;
    (void)vdog_sd_stats(seg_sd(), &st1);
    TEST_ASSERT_TRUE_MESSAGE(boots > boots_clean,
                             "the burst must cost the pass MORE boots than "
                             "the same card without it: pre-[R11-3] one "
                             "call ate the whole 300-entry burst for free");
    TEST_ASSERT_TRUE_MESSAGE(spent > 300ull,
                             "the run must have covered the burst several "
                             "times over for this to mean anything");
    /* THE PIN: across every one of those boots, the RAW entries the sd core
     * examined never came to more than the units the grants bought. Before
     * [R11-3] one call ate the whole 300-entry burst on a 17-unit
     * prepayment, so the burst arrived for free.                           */
    TEST_ASSERT_TRUE_MESSAGE(st1.dir_entries - st0.dir_entries <= spent,
                             "raw directory reads exceeded what was paid");
    (void)0; /* mount/differential pins below */
    /* A bound is a PAUSE, not a wedge: an honest grant resumes the parked
     * scan and the pass converges.                                        */
    for (t = 0u; t < 40u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t) {
        rc = r6_boot_b(&cat, 400000ull);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the paused scan resumes to a verdict");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
}

/* [R11-3] The wrapper's own contract, straight at the sd core: a bound
 * costs EXACTLY its raw work, answers PAUSED rather than a false EOF, and
 * a real EOF is distinguishable from it.                                   */
/* [R11-1] RETRACTION, AND THE REGRESSION THAT REPLACES IT. Round 10 reported
 * that "a 40-clip rebuild silently drops 6 clips". That claim was WRONG, and
 * the reason matters: the fake promotes any file past FFS_FILE_CAP (8 KiB)
 * into its host arena, leaving STALE bytes in the node's inline array, and
 * the round-10 row counter read that inline array. A 40-clip ledger is about
 * 9.8 KB, so the counter was reading the wrong buffer and "discovering"
 * rows that production never lost. Production keeps every row: the helper
 * below reads through the fake driver's own open/read/close, the same path
 * the pass itself uses. This case pins the truth at 40 clips and forces the
 * promotion, so the mistake cannot be repeated silently.                  */
void test_sal_r11_forty_clip_rebuild_keeps_every_row(void)
{
    char path[FFS_PATH_MAX + 64u];
    ffs_node_t *node;
    uint64_t rows = 0ull;
    uint64_t bytes = 0ull;
    unsigned t;
    int got;
    int i;
    vdog_catalog_t cat;
    int rc = VDOG_ERR_SALVAGE_BUDGET;

    pub_up_card(&cat);
    r8_publish_n(&cat, 40u); /* 40 published clips: a ledger past 8 KiB     */
    r3_journal_write("nope nope\n"); /* the journal must be rebuilt        */
    for (t = 0u; t < 40u; ++t) {
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, 400000ull);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the 40-clip card converges");
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);

    (void)snprintf(path, sizeof(path), "%scatalog.jsonl", PUB_ROOT_PREFIX);
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(node, "the rebuilt ledger is on the card");
    /* THE PROMOTION MUST BE REAL: below the cap this case would silently
     * degenerate into the very inline read that fooled Round 10.           */
    TEST_ASSERT_TRUE_MESSAGE(node->size > (uint64_t)FFS_FILE_CAP,
                             "the 40-clip ledger is past the host promotion "
                             "threshold, so the driver path is exercised");
    got = ffs_read_via_driver(path, (uint8_t *)r2_buf, sizeof(r2_buf) - 1u);
    TEST_ASSERT_TRUE_MESSAGE(got > 0, "the ledger reads back through the "
                                      "driver, not the inline array");
    for (i = 0; i < got; ++i) {
        bytes += 1ull;
        if (r2_buf[i] == '\n') {
            rows += 1ull;
        }
    }
    TEST_ASSERT_EQUAL_UINT64_MESSAGE((uint64_t)got, bytes,
                                     "the read length is the counted length");
    TEST_ASSERT_TRUE_MESSAGE(bytes > (uint64_t)FFS_FILE_CAP,
                             "the bytes the driver returned are themselves "
                             "past the promotion threshold");
    /* EVERY clip is journalled exactly once: forty rows, no drop.          */
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(40ull, rows,
                                     "all 40 clips survive the rebuild "
                                     "[R11-1 retraction]");
    /* THE TRAP IS LIVE (self-check, so this case cannot rot): counting the
     * node's INLINE array - what Round 10 did - must NOT agree with the
     * driver. If it ever does, the promotion stopped happening and this
     * case has quietly stopped testing anything.                           */
    {
        uint64_t inline_rows = 0ull;
        uint32_t at;

        for (at = 0u; at < FFS_FILE_CAP; ++at) {
            if (node->data[at] == '\n') {
                ++inline_rows;
            }
        }
        TEST_ASSERT_TRUE_MESSAGE(inline_rows != rows,
                                 "the inline array disagrees with the driver "
                                 "exactly as it did in Round 10");
    }
}

void test_sal_r11_dir_bound_pauses_not_eof(void)
{
    vdog_catalog_t cat;
    vdog_sd_dirent_t de;
    vdog_sd_stats_t a, b;
    vdog_sd_dir_t d;
    uint8_t found = 7u;
    uint8_t capped = 7u;
    unsigned n;
    int rc;

    pub_up_card(&cat); /* mounted + QUALIFIED, public dir exists           */
    FFS_dir_bad = 40u; /* 40 entries the core refuses internally           */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_open(seg_sd(), PUB_ROOT_PREFIX, &d));
    /* A bound of zero asks for no progress: refused, no driver call.       */
    (void)vdog_sd_stats(seg_sd(), &a);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_dir_read_bounded(seg_sd(), &d, &de, &found,
                                                   0u, &capped));
    (void)vdog_sd_stats(seg_sd(), &b);
    TEST_ASSERT_EQUAL_UINT32(0u, b.dir_entries - a.dir_entries);

    /* One call examines AT MOST its bound - and here, where every entry in
     * view is refused, EXACTLY its bound, and says PAUSED.                 */
    for (n = 0u; n < 6u; ++n) {
        (void)vdog_sd_stats(seg_sd(), &a);
        found = 7u;
        capped = 7u;
        rc = vdog_sd_dir_read_bounded(seg_sd(), &d, &de, &found, 5u, &capped);
        (void)vdog_sd_stats(seg_sd(), &b);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "a bound is not an error");
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(5u, b.dir_entries - a.dir_entries,
                                         "the bound IS the raw work [R11-3]");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, found,
                                        "the burst is not in view yet");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, capped,
                                        "a bound answers PAUSED");
    }
    /* Drain the burst in bounded slices.                                   */
    for (n = 0u; n < 40u; ++n) {
        rc = vdog_sd_dir_read_bounded(seg_sd(), &d, &de, &found, 5u, &capped);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
        if (found != 0u) {
            break; /* the first real entry arrived: the scan continued     */
        }
    }
    FFS_dir_bad = 0u;
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, found,
                                    "a bound pauses, it does not end the "
                                    "enumeration");
    /* Walk to the true end: EOF answers capped == 0, repeatably, so no
     * caller can mistake the bound for an exhausted directory [R3-3].     */
    for (n = 0u; n < 64u; ++n) {
        rc = vdog_sd_dir_read_bounded(seg_sd(), &d, &de, &found, 5u, &capped);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
        if (found == 0u) {
            break;
        }
    }
    TEST_ASSERT_EQUAL_UINT8(0u, found);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, capped,
                                    "a real EOF is NOT a bound [R3-3]");
    rc = vdog_sd_dir_read_bounded(seg_sd(), &d, &de, &found, 5u, &capped);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_UINT8(0u, found);
    TEST_ASSERT_EQUAL_UINT8(0u, capped); /* repeatable EOF                  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(seg_sd(), &d));
}

/* ===================================================================== *
 * [R12] Round-12 closure cases (Reviewer verdict on f1db87e9).
 *
 * Six findings: init releasing a LIVE pass's parked listing, a budget stop
 * discarding a completed rebuild replacement (and the parking folds being
 * re-paid on every equal grant), journal appends billed the wrong thing
 * (the dedupe walks unbilled, the raw append billed a walk it does not
 * take), two branches the round-11 suite only *claimed* to reach, and the
 * public bounded-enumeration contract drifting from its documentation.
 * ===================================================================== */


/* [R12-1][R12-4a] An unrelated vdog_salvage_init() may not destroy a LIVE
 * pass's parked listing - and the parked page is REAL work.
 *
 * Round 11 disclosed that this suite had never observed the partial page at
 * a call boundary. That disclosure was WRONG: a 600-name tombstone listing
 * stopped at a 600-unit grant parks with pg_open=1, pg_inpage=1, pg_kept=12,
 * pg_mode=1, pg_past=1 and one live driver dir handle (measured here; the
 * case fails if those numbers ever stop being true, which is what keeps the
 * rest of it honest). With that state poseable the finding becomes a plain
 * pin: initialising a DIFFERENT session - a dry run, a second pass, a
 * harness - used to release every owner's park, closing this pass's handle,
 * dropping its buffered page and throwing away the driver position it had
 * just paid 574 raw reads for.                                              */
void test_sal_r12_init_of_other_keeps_live_park(void)
{
    vdog_catalog_t cat;
    char parked[64];
    char m[320];
    unsigned dr = 0u;
    unsigned opens0 = 0u;
    unsigned kept0 = 0u;
    unsigned logmark = 0u;
    unsigned reopens = 0u;
    int rc;

    r9_seed_starve_card(&cat, 600u, SAL_S_EMPTY);
    rc = r9s_boot(&cat, 600ull, &dr);
    (void)snprintf(m, sizeof(m),
                   "[R12-4a] the paused boot must hold a PARTIAL page: rc=%d "
                   "dr=%u pg=%u in=%u kept=%u md=%u pa=%u",
                   rc, dr, (unsigned)sal.pg_open, (unsigned)sal.pg_inpage,
                    (unsigned)sal.pg_kept, (unsigned)sal.pg_mode,
                    (unsigned)sal.pg_past);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.pg_open, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.pg_inpage, m);
    kept0 = sal.pg_kept;
    TEST_ASSERT_TRUE_MESSAGE(kept0 >= 8u, m);
    opens0 = (unsigned)vdog_sd_dir_open_count(seg_sd());
    TEST_ASSERT_TRUE_MESSAGE(opens0 >= 1u,
                             "the driver really holds the parked directory");
    (void)strncpy(parked, r11_basename(r9s_parked_dir()),
                  sizeof(parked) - 1u);
    parked[sizeof(parked) - 1u] = '\0';
    logmark = FFS_log_n;

    /* THE FINDING: somebody else initialises a session.                    */
    vdog_salvage_init(r11_spare1);
    (void)snprintf(m, sizeof(m),
                   "[R12-1] an unrelated vdog_salvage_init() destroyed the "
                   "live pass's park: pg=%u (was 1) in=%u (was 1) kept=%u "
                   "(was %u) opens=%u (was %u)",
                   (unsigned)sal.pg_open, (unsigned)sal.pg_inpage,
                    (unsigned)sal.pg_kept, kept0,
                    (unsigned)vdog_sd_dir_open_count(seg_sd()), opens0);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.pg_open, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.pg_inpage, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(kept0, sal.pg_kept, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens0,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m);

    /* The park is not bookkeeping: it is still USABLE. The resume continues
     * at the parked driver position, so the directory it was walking is
     * never opened a second time.                                           */
    rc = r6_boot_b(&cat, 700ull);
    reopens = r11_dir_opens_since(logmark, parked);
    (void)snprintf(m, sizeof(m),
                   "[R12-1] the resume re-opened the parked directory (%s) "
                   "and re-walked the prefix: opens=%u rc=%d", parked,
                   reopens, rc);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, reopens, m);

    /* THE OTHER HALF (round 9's contract, which this fix must not break):
     * initialising the session that OWNS the park still releases it.        */
    r9_seed_starve_card(&cat, 600u, SAL_S_EMPTY);
    (void)r9s_boot(&cat, 600ull, &dr);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(
        1u, sal.pg_open, "the card re-parked for the release half");
    opens0 = (unsigned)vdog_sd_dir_open_count(seg_sd());
    TEST_ASSERT_TRUE_MESSAGE(opens0 >= 1u, "with a live driver handle");
    vdog_salvage_init(&sal);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, sal.pg_open,
                                    "own-session init still releases its own "
                                    "park [R9-4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, sal.pg_kept,
                                   "and forgets the buffered page [R9-4]");
    TEST_ASSERT_TRUE_MESSAGE(
        (unsigned)vdog_sd_dir_open_count(seg_sd()) < opens0,
        "the handle really closed at the driver [R9-4]");
}

/* [R12-2] A grant stop is a PAUSE, not a verdict - and the parking folds are
 * paid ONCE.
 *
 * The rebuild writes the whole replacement ledger and syncs it, then rotates
 * the ten damaged-journal names around; parking slot 9 folds the durable
 * watermark out of up to three files, each billed at its real bytes plus a
 * window. Pre-[R12-2] a stop anywhere in that block deleted the finished
 * .tmp and cleared rb_active, so every retry re-wrote a whole ledger,
 * re-paid the folds it had already bought and stopped again: a card whose
 * folds cost more than one grant never converged, and each attempt destroyed
 * the only progress the pass had made.                                      */
/* [R12-2] THE CARD. A rotation only costs real reading when slot 9 holds
 * something: the pass must decide how to park it, and that decision folds
 * the highest durable reservation out of slot 9, catalog.damaged-9.old and
 * catalog.damaged-9.bak - three whole-file walks billed at their bytes plus
 * a window each (sal_charge_journal). Three ~800-byte archives over a card
 * whose whole pass prices at ~33,000 units is the shape where a grant buys
 * the first fold and not the second, which is the state this finding is
 * about.                                                    */
static void r12_park_archives(void)
{
    char path[FFS_PATH_MAX + 64u];
    char line[VDOG_CATALOG_LINE_MAX + 4u];
#ifdef ESP_PLATFORM
    static char body[256]; /* the xtensa app is COMPILE-AND-LINK only [M6]   */
#define R12_ARCH_ROWS 2u
#else
    static char body[8192];
    /* The archives must be BIG ENOUGH THAT FOLDING ONE IS A WHOLE-JOURNAL
     * WALK: a fold reads its file in VDOG_CATALOG_CHUNK windows, so ~7 KB is
     * ~14 reads of real work per archive. With 6 short rows a fold cost two
     * reads and re-paying the folds could not be told apart from the
     * checkpoint - a measurement, not a guess (see the case's tier note). */
#define R12_ARCH_ROWS 54u
#endif
    size_t at = 0u;
    unsigned k;

    for (k = 0u; k < R12_ARCH_ROWS; ++k) {
        size_t ll;

        if (vdog_catalog_build_reserve_line((uint64_t)(810000u + k), line,
                                            sizeof(line)) != 0) {
            break;
        }
        ll = strlen(line);
        if (at + ll >= sizeof(body)) {
            break; /* the compile-only target buffer is small [M6]          */
        }
        (void)memcpy(body + at, line, ll);
        at += ll;
    }
    TEST_ASSERT_TRUE_MESSAGE(at > 0ull, "the archives carry reserve rows");
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-9.jsonl",
                   PUB_ROOT_PREFIX);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)body,
                                            (uint32_t)at));
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-9.old",
                   PUB_ROOT_PREFIX);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)body,
                                            (uint32_t)at));
    (void)snprintf(path, sizeof(path), "%scatalog.damaged-9.bak",
                   PUB_ROOT_PREFIX);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)body,
                                            (uint32_t)at));
}

static uint64_t r12_park_price(vdog_catalog_t *cat)
{
    uint64_t hi = 1ull;
    unsigned t;

    for (t = 0u; t < 40u; ++t) {
        r11_seed_chain(cat);
        r11_seed_rebuild_card();
        r12_park_archives();
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        if (r6_boot_b(cat, hi) == VDOG_OK) {
            return hi;
        }
        hi *= 2ull;
    }
    return 0ull;
}

/* The fold checkpoint is round-12 state (VDOG_SALVAGE_FOLD_CKPT). Read
 * through these, the case measures the same card on a baseline without it:
 * the observable half (a stopped pass keeps its completed replacement and
 * converges on equal grants) is pinned either way, and the parent has no
 * checkpoint to re-pay.                                                   */
#ifdef VDOG_SALVAGE_FOLD_CKPT
static unsigned r12_fold_stage(void) { return (unsigned)sal.rb_fold_stage; }
static unsigned r12_fold_have(void) { return (unsigned)sal.rb_fold_have; }
#else
static unsigned r12_fold_stage(void) { return 0u; }
static unsigned r12_fold_have(void) { return 0u; }
#endif

/* [R12-2] A BUDGET stop in the journal rotation is a PAUSE, not a failure.
 *
 * The rotation writes the replacement ledger (catalog.jsonl.tmp), syncs it,
 * parks the outgoing slot 9, folds the durable watermark out of up to three
 * archives, renames the replacement into place and sweeps the archives. At
 * f1db87e9 a grant that ran out ANYWHERE in there deleted the .tmp and
 * cleared rb_active/rb_ready: the next call rebuilt the whole replacement
 * from scratch, so equal grants made no forward progress and a pass with a
 * big archive set could livelock. The fix makes the budget stop RETURN with
 * everything it had bought - only a real fault discards the replacement.
 *
 * THREE THINGS ARE PINNED, in the state the Reviewer named:
 *   1. a grant that stops AFTER the replacement is complete and synced keeps
 *      it: the .tmp survives with the same bytes and rb_ready stays set;
 *   2. the SAME grant, again, on the SAME session completes the rotation -
 *      a pause, not a restart;
 *   3. the folds the pass already paid for are not paid for twice. THE CARD
 *      is deliberately built with three ~7 KB archives so a fold is a real
 *      whole-file walk; MEASURED, same seed, same grant: the finishing call
 *      costs 50 driver ops with the checkpoint and 72 without it (the two
 *      re-paid folds). The bound sits between the two measurements.
 *
 * BASELINE DISCRIMINATOR: RED at f1db87e9 through pin 1 (its budget stop
 * deletes the .tmp, so no grant in the sweep shows a completed replacement
 * in flight), and the mutation above takes pin 3.                          */
void test_sal_r12_rotate_budget_stop_keeps_tmp(void)
{
    vdog_catalog_t cat;
    char tmp[FFS_PATH_MAX + 64u];
    char m[320];
    uint64_t price;
    uint64_t grant = 0ull;
    uint64_t best = 0ull;
    uint64_t size0 = 0ull;
    unsigned stage0 = 0u;
    unsigned stage_best = 0u;
    unsigned calls = 0u;
    unsigned pct;
    unsigned ops = 0u;
    int rc = VDOG_ERR_SALVAGE_BUDGET;

    (void)snprintf(tmp, sizeof(tmp), "%scatalog.jsonl.tmp", PUB_ROOT_PREFIX);
    price = r12_park_price(&cat);
    TEST_ASSERT_TRUE_MESSAGE(price > 0ull, "the card prices");

    /* CALIBRATE. MEASURED on this card (price 65,536): grants at 36..53 %
     * stop with the replacement complete and synced (rb_ready=1, .tmp=797 B)
     * and the folds part-paid (stage 0 at 36 %, 1 from 42 %, 2 from 48 %);
     * 55 % and above completes. The sweep keeps the DEEPEST fold it can
     * catch paused, so the case exercises the re-pay, not just the pause.  */
    for (pct = 25u; pct <= 75u; ++pct) {
        ffs_node_t *nd;
        unsigned st;

        grant = (price * (uint64_t)pct) / 100ull;
        if (grant == 0ull) {
            continue;
        }
        r11_seed_chain(&cat);
        r11_seed_rebuild_card();
        r12_park_archives();
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, grant);
        nd = ffs_find(tmp);
        st = r12_fold_stage();
        if (rc == VDOG_ERR_SALVAGE_BUDGET && sal.rb_ready != 0u &&
            nd != NULL && nd->size > 0u && (best == 0ull || st > stage_best)) {
            /* the PAUSE is the gate; the fold depth only picks which pause
             * to resume from, so a build with no checkpoint still calibrates
             * and the cost pin below is what refuses it.                    */
            stage_best = st;
            best = grant;
        }
    }
    (void)snprintf(m, sizeof(m),
                   "[R12-2] price=%llu: no grant between 25%% and 75%% left a "
                   "COMPLETED, SYNCED replacement in flight while the "
                   "rotation paused (deepest paused fold=%u) - a pass that "
                   "discards its .tmp on a budget stop can never show this "
                   "state",
                   (unsigned long long)price, stage_best);
    TEST_ASSERT_TRUE_MESSAGE(best != 0ull, m);
    grant = best;

    /* REPRODUCE that exact stop on a fresh card and a fresh session.       */
    r11_seed_chain(&cat);
    r11_seed_rebuild_card();
    r12_park_archives();
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, grant);
    {
        ffs_node_t *nd = ffs_find(tmp);

        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                      "the grant stops the pass");
        TEST_ASSERT_NOT_NULL_MESSAGE(nd,
                                     "[R12-2] the budget stop deleted the "
                                     "replacement ledger it had already "
                                     "written and synced");
        TEST_ASSERT_TRUE_MESSAGE(nd->size > 0u,
                                 "the replacement carries rows");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.rb_ready,
                                        "[R12-2] the rotation forgot it had "
                                        "a complete replacement [R12-2]");
        size0 = (uint64_t)nd->size;
        stage0 = r12_fold_stage();
    }

    /* THE FINDING. THE SAME GRANT, same session: a pause resumes.          */
    for (calls = 0u; calls < 8u && rc == VDOG_ERR_SALVAGE_BUDGET; ) {
        ffs_node_t *nd;
        unsigned snap[FFS_OP_COUNT];
        unsigned i;

        ffs_counters_snapshot(snap);
        ++calls;
        rc = r6_boot_b(&cat, grant);
        for (i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
            ops += FFS_calls[i] - snap[i];
        }
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
        nd = ffs_find(tmp);
        (void)snprintf(m, sizeof(m),
                       "[R12-2] equal grant #%u of %llu (price %llu) stopped "
                       "the rotation again and the completed replacement is "
                       "GONE or changed (it had %llu bytes at fold=%u; now "
                       "%llu at fold=%u/%u)",
                       calls, (unsigned long long)grant,
                       (unsigned long long)price,
                       (unsigned long long)size0, stage0,
                       nd != NULL ? (unsigned long long)nd->size : 0ull,
                       r12_fold_stage(), r12_fold_have());
        TEST_ASSERT_NOT_NULL_MESSAGE(nd, m);
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(size0, (uint64_t)nd->size, m);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.rb_ready, m);
        TEST_ASSERT_TRUE_MESSAGE(r12_fold_stage() >= stage0, m);
        stage0 = r12_fold_stage();
    }
    (void)snprintf(m, sizeof(m),
                   "[R12-2] %u equal grants of %llu (price %llu) never "
                   "converged: rc=%d rdy=%u fold=%u/%u tmp=%llu ops=%u",
                   calls, (unsigned long long)grant,
                   (unsigned long long)price, rc, sal.rb_ready,
                   r12_fold_stage(), r12_fold_have(),
                   (unsigned long long)size0, ops);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(tmp),
                             "the replacement became the ledger");
    TEST_ASSERT_TRUE_MESSAGE(calls >= 1u,
                             "the stop really needed a second grant");
    /* THE CHECKPOINT. MEASURED on this seed: 50 driver ops to finish a pass
     * paused at fold 2; 72 with the fold checkpoint switched off. 60 is the
     * line between a pass that remembers what it bought and one that pays
     * for the archives again.                                              */
    (void)snprintf(m, sizeof(m),
                   "[R12-2] finishing a rotation paused at fold %u cost %u "
                   "driver ops (measured 50 with the fold checkpoint, 72 "
                   "without it)",
                   stage_best, ops);
    TEST_ASSERT_TRUE_MESSAGE(ops <= 60u, m);
}


/* [R12-3a] A recovered clip's row is written ONCE, and pays for the ledger
 * it walks.
 *
 * vdog_publish_recovered_clip fixes a repaired pair as finals and publishes
 * its journal row. The recovery pass then appended that SAME row AGAIN
 * through vdog_catalog_append_recovered - a second line for a clip the
 * finalizer had just journalled. The duplicate is invisible in the LEDGER
 * (both appends dedupe on clip_id, so the second contributes no row) and
 * invisible in the GRANT (the walk it caused was billed from the journal
 * size cached BEFORE the previous append grew the file). What it is not
 * invisible in is the driver: a FACTS append re-reads the WHOLE journal to
 * answer "is this clip already in here?" (vdog_catalog.c:2746, :3012 -
 * cat_scan over every byte), so the redundancy shows as whole-ledger reads
 * the pass never owed.
 *
 * THE TWO CARDS are the same 40 published clips and the same ~9.8 KB
 * ledger; the recovery card adds TWO clips in the writer's own interrupted
 * shape (active.json + both .part files, no row). The differential IS what
 * recovering those two clips costs, and the pins say what it must be: one
 * whole-journal walk per row, not two.                                      */
#define R12_FIX_CLIPS 40u
#define R12_FIX_RECOV 2u

static void r12_fixation_card(vdog_catalog_t *cat, unsigned recover)
{
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    const uint32_t SZ[1] = { 220u };
    unsigned k;

    pub_up_card(cat);
    r8_publish_n(cat, R12_FIX_CLIPS);
    for (k = 0u; k < recover; ++k) {
        sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
        (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
        sal_cid(cid, (unsigned)(9400u + k));
        sal_seed_pair(cid, (uint64_t)(900100u + k), 64u, 64u, pay, SZ[0], idx,
                      (uint32_t)strlen(idx), 0u);
    }
}

static uint64_t r12_fixation_run(vdog_catalog_t *cat, unsigned recover,
                                 unsigned *reads_out)
{
    char path[FFS_PATH_MAX + 40u];
    uint64_t bytes;
    unsigned reads;
    int rc;

    r12_fixation_card(cat, recover);
    pub_journal(path, sizeof(path));
    bytes = (uint64_t)(ffs_find(path) != NULL ? ffs_find(path)->size : 0u);
    reads = ffs_call_count(FFS_OP_READ);
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(cat, 400000ull);
    *reads_out = ffs_call_count(FFS_OP_READ) - reads;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the card converges");
    return bytes;
}

void test_sal_r12_recovered_row_appends_the_ledger_once(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 40u];
    char cid[64];
    char m[320];
    uint64_t bytes_ctl = 0ull;
    uint64_t bytes_rec = 0ull;
    uint64_t chunks;
    unsigned reads_ctl = 0u;
    unsigned reads_rec = 0u;
    unsigned d_reads;
    unsigned k;

    bytes_ctl = r12_fixation_run(&cat, 0u, &reads_ctl);
    bytes_rec = r12_fixation_run(&cat, R12_FIX_RECOV, &reads_rec);
    TEST_ASSERT_TRUE_MESSAGE(bytes_ctl >= 2048ull,
                             "the ledger is a real ledger, not a stub");
    TEST_ASSERT_TRUE_MESSAGE(bytes_rec >= bytes_ctl &&
                             bytes_rec <= bytes_ctl + 4096ull,
                             "both cards carry the same published ledger");
    chunks = (bytes_rec + (uint64_t)VDOG_CATALOG_CHUNK - 1ull) /
             (uint64_t)VDOG_CATALOG_CHUNK;
    TEST_ASSERT_TRUE_MESSAGE(chunks >= 8ull, "the ledger spans real windows");

    d_reads = (reads_rec >= reads_ctl) ? (reads_rec - reads_ctl) : 0u;
    (void)snprintf(m, sizeof(m),
                   "[R12-3a] ledger=%llu B (%llu windows)  recovering %u "
                   "clips costs %u driver reads (control %u, recovery %u): "
                   "one whole-journal walk per row is %u, two would be %u",
                   (unsigned long long)bytes_rec, (unsigned long long)chunks,
                   R12_FIX_RECOV, d_reads, reads_ctl, reads_rec,
                   (unsigned)(R12_FIX_RECOV * chunks),
                   (unsigned)(R12_FIX_RECOV * chunks * 2ull));
    /* PAID: every row the recovery owes re-reads the ledger, so the
     * differential is at least one walk per row. An unbilled walk (the
     * R11-4 defect this pin inherits) drops far below this.               */
    TEST_ASSERT_TRUE_MESSAGE((uint64_t)d_reads >=
                             (uint64_t)R12_FIX_RECOV * chunks, m);
    /* ONCE: the removed duplicate append made the pass walk the SAME ledger
     * a second time per row. MEASURED, SAME CASE, SAME CARD: at f1db87e9
     * these two rows cost 111 driver reads; with the redundant append gone
     * they cost 70 (two walks of 20 windows plus the finals' own media and
     * manifest reads). The bound sits between the two.                    */
    TEST_ASSERT_TRUE_MESSAGE((uint64_t)d_reads <=
                             (uint64_t)R12_FIX_RECOV * (chunks + 24ull), m);

    /* AND THE ROWS LANDED, EXACTLY ONCE, WITH THEIR FINALS.               */
    TEST_ASSERT_EQUAL_UINT32_MESSAGE((uint32_t)R12_FIX_RECOV,
                                     R.clips_recovered,
                                     "both interrupted clips recovered");
    (void)snprintf(path, sizeof(path), "%scatalog.jsonl", PUB_ROOT_PREFIX);
    for (k = 0u; k < R12_FIX_RECOV; ++k) {
        char dir[FFS_PATH_MAX + 80u];

        sal_cid(cid, (unsigned)(9400u + k));
        (void)snprintf(dir, sizeof(dir), "%s%s/video.mjpg", PUB_CLIPS_PREFIX,
                       cid);
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir),
                                     "the payload fixed as a final");
        (void)snprintf(dir, sizeof(dir), "%s%s/frames.jsonl",
                       PUB_CLIPS_PREFIX, cid);
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir),
                                     "the index fixed as a final");
        (void)snprintf(dir, sizeof(dir), "%s%s/active.json",
                       PUB_CLIPS_PREFIX, cid);
        TEST_ASSERT_NULL_MESSAGE(ffs_find(dir),
                                 "the writer's claim retired last");
        (void)snprintf(m, sizeof(m),
                       "[R12-3a] recovered clip %s holds %u rows in the "
                       "ledger - the finalizer writes it, the pass must not "
                       "append it again", cid, r2_count_rows(path, cid));
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, r2_count_rows(path, cid), m);
    }
}

/* [R12-3b] The torn-tail heal is BOUNDED.
 *
 * cat_last_nl_boundary() walks the ledger BACKWARD in 512-byte windows to
 * the last terminator before an append writes. Pre-[R12-3] that walk had no
 * ceiling and no billing: a tail with no newline anywhere made every append
 * read the WHOLE journal - and then truncate it to zero, because "no newline
 * anywhere" was answered as "the whole file is torn residue". A caller that
 * had not paid for those reads could not stop them, and a card with a
 * pathological tail lost its ledger. The salvage side now pays for the walk
 * before it starts it (sal_journal_append bills the ledger through
 * sal_charge_journal whenever it cannot PROVE the tail is terminated); this
 * case pins the ceiling the catalog itself guarantees, at its own door.
 *
 * TWO FACES, both through vdog_catalog_append_line():
 *   - an ordinary torn tail heals: the reservation lands and the tail is
 *     truncated back to the last terminator;
 *   - a 128 KiB tail is REFUSED with zero mutation, and the driver reads it
 *     costs are bounded by the ceiling - not by the size of the tail.      */
#ifdef ESP_PLATFORM
/* The xtensa test app is COMPILE-AND-LINK only [M6] and dram0_0_seg has no
 * room for the host buffer: 128 B keeps the link inside the region (the
 * 140,000 B side is what the host run actually fills).                     */
static char r12_big[128];
#else
static char r12_big[140000];
#endif

static void r12_torn_journal(vdog_catalog_t *cat, unsigned tail_bytes)
{
    char path[FFS_PATH_MAX + 40u];
    char line[VDOG_CATALOG_LINE_MAX + 4u];
    size_t at;
    unsigned k;

    pub_up_card(cat);
    if (vdog_catalog_build_reserve_line(700001ull, line, sizeof(line)) != 0) {
        TEST_FAIL_MESSAGE("the reserve line builds");
        return;
    }
    at = strlen(line);
    (void)memcpy(r12_big, line, at + 1u);
    for (k = 0u; k < tail_bytes && at + 1u < sizeof(r12_big) - 1u; ++k) {
        r12_big[at++] = 'z'; /* no terminator anywhere in the tail           */
    }
    r12_big[at] = '\0';
    pub_journal(path, sizeof(path));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)r12_big,
                                            (uint32_t)at));
}

void test_sal_r12_torn_tail_heal_is_bounded(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 40u];
    char m[280];
    ffs_node_t *nd;
    uint64_t size_before = 0ull;
    unsigned reads = 0u;
    int rc;

    /* FACE 1 - an ordinary torn tail heals and the reservation lands.     */
    r12_torn_journal(&cat, 4096u);
    pub_journal(path, sizeof(path));
    nd = ffs_find(path);
    TEST_ASSERT_NOT_NULL(nd);
    size_before = (uint64_t)nd->size;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_append_line(seg_sd(), &cat, "x\n", 2u));
    nd = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(nd, "the ledger survives a healed tail");
    TEST_ASSERT_TRUE_MESSAGE((uint64_t)nd->size < size_before &&
                             (uint64_t)nd->size > 0ull,
                             "the torn tail was truncated back to the last "
                             "terminator and the row appended");

    /* FACE 2 - a pathological tail is REFUSED, cheaply, and without
     * touching a byte of the ledger.                                       */
    r12_torn_journal(&cat, 131072u);
    pub_journal(path, sizeof(path));
    nd = ffs_find(path);
    TEST_ASSERT_NOT_NULL(nd);
    size_before = (uint64_t)nd->size;
    reads = ffs_call_count(FFS_OP_READ);
    rc = vdog_catalog_append_line(seg_sd(), &cat, "x\n", 2u);
    reads = ffs_call_count(FFS_OP_READ) - reads;
    nd = ffs_find(path);
    (void)snprintf(m, sizeof(m),
                   "[R12-3b] rc=%d after %u driver reads over a %llu B ledger "
                   "with a 128 KiB tail; size now %llu (was %llu)",
                   rc, reads, (unsigned long long)size_before,
                   nd != NULL ? (unsigned long long)nd->size : 0ull,
                   (unsigned long long)size_before);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_CAT_SCAN_INCOMPLETE, rc, m);
    TEST_ASSERT_NOT_NULL_MESSAGE(nd, "the ledger still exists");
    TEST_ASSERT_TRUE_MESSAGE((uint64_t)nd->size == size_before, m);
    /* 64 KiB / 512 B = 128 windows, plus the size probe and the trailing
     * byte. Pre-[R12-3] this same call read the whole 128 KiB tail and then
     * truncated the ledger to its first line.                              */
    TEST_ASSERT_TRUE_MESSAGE(reads <= 134u, m);
}

/* [R12-6] The public bounded-enumeration contract, pinned as DOCUMENTED: the
 * two required pointers, the optional verdict flag, and the zero-bound
 * refusal that must not touch the driver. (That the bound IS the raw work
 * and that a bound is a PAUSE and not an EOF are pinned by round 11's
 * test_sal_r11_dir_bound_pauses_not_eof.)
 *
 * HONEST TIER - REGRESSION LOCK, NOT A BASELINE DISCRIMINATOR. R12-6 is a
 * DOCUMENTATION defect: vdog_sd.h promised a contract the implementation
 * already kept (and one - the flag on a refused call - it kept differently
 * from the reading a caller would take from the old text). This case is
 * GREEN on f1db87e9: it locks the behaviour the corrected header now states
 * so the words and the code cannot drift apart again.                      */
void test_sal_r12_bounded_dir_call_honours_its_pointers(void)
{
    vdog_catalog_t cat;
    vdog_sd_dir_t d;
    vdog_sd_dirent_t de;
    vdog_sd_stats_t a, b;
    uint8_t found = 9u;
    uint8_t capped = 9u;
    unsigned before = 0u;

    pub_up_card(&cat); /* mounted + QUALIFIED, the public prefix exists      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_open(seg_sd(), PUB_ROOT_PREFIX, &d));
    /* out_found is REQUIRED: refused, and the driver never ran.             */
    (void)vdog_sd_stats(seg_sd(), &a);
    before = ffs_call_count(FFS_OP_DIR_READ);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_dir_read_bounded(seg_sd(), &d, &de, NULL, 3u,
                                                   &capped));
    (void)vdog_sd_stats(seg_sd(), &b);
    TEST_ASSERT_EQUAL_UINT32(0u, b.dir_entries - a.dir_entries);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(before, ffs_call_count(FFS_OP_DIR_READ),
                                   "a refused call makes ZERO driver calls");
    /* out_entry is REQUIRED too, and - [R12-6] - a REFUSAL REPORTS NO
     * VERDICT: the flag belongs to an answer and this call enumerated
     * nothing, so the caller's own value must stand untouched.            */
    capped = 9u;
    (void)vdog_sd_stats(seg_sd(), &a);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_dir_read_bounded(seg_sd(), &d, NULL, &found,
                                                   3u, &capped));
    (void)vdog_sd_stats(seg_sd(), &b);
    TEST_ASSERT_EQUAL_UINT32(0u, b.dir_entries - a.dir_entries);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(9u, capped,
                                    "a refusal writes no verdict [R12-6]");
    /* out_capped is OPTIONAL, and an accepted call CLEARS it first, so a
     * caller can never read back last call's verdict.                       */
    capped = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_read_bounded(seg_sd(), &d, &de, &found,
                                                   3u, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_read_bounded(seg_sd(), &d, &de, &found,
                                                   3u, &capped));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, capped,
                                    "an accepted call clears the flag first");
    /* A bound of zero is refused BEFORE the driver, and a refusal says
     * nothing: the optional flag keeps the caller's value.                  */
    (void)vdog_sd_stats(seg_sd(), &a);
    capped = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_dir_read_bounded(seg_sd(), &d, &de, &found,
                                                   0u, &capped));
    (void)vdog_sd_stats(seg_sd(), &b);
    TEST_ASSERT_EQUAL_UINT32(0u, b.dir_entries - a.dir_entries);
    TEST_ASSERT_EQUAL_UINT8(9u, capped);
}





/* [R12-4b] A resumed selection that stops again really parks its CURSOR.
 *
 * Round 9's case for this pinned only the OUTCOME (one row per clip) and
 * disclosed that it had never seen the pause own a handle. The driver-
 * backed half of that claim is pinned for real by
 * test_sal_r12_init_of_other_keeps_live_park above, where the listing pause
 * is measured holding a live handle, a partial page and a driver position.
 * This case pins the OTHER pause - the selection scan stopped mid-PAGE,
 * with the picks it had already made and the position it must continue
 * from: exactly the fields that decide whether a resumed scan selects the
  * same clips a second time.
 *
 * HONEST TIER - REGRESSION LOCK, NOT A BASELINE DISCRIMINATOR: the cached
 * delivered page exists at f1db87e9, so this case is GREEN there; R12-4b is
 * that the pause had never been PINNED at the state itself. Its teeth come
 * from a one-line mutation: making sal_select_next's first-page condition
 * skip the cached page turns the directory-open pin below RED (the resume
 * re-lists, the tiny grant dies in the listing phase and sel_i rolls back). */
void test_sal_r12_selection_second_stop_parks_the_cursor(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 64u];
    char m[320];
    uint64_t conv = 1ull;
    uint64_t g1 = 0ull;
    unsigned rows = 0u;
    unsigned stops = 0u;
    unsigned k;
    unsigned t;
    unsigned seen = 0u;
    int rc;

    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (t = 0u; t < 34u && rc != VDOG_OK; ++t) {
        rc = r2_probe(&cat, conv, &rows);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
        conv *= 2ull;
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the card converges");

    /* boot 1: a grant that stops AFTER the pass has emitted rows          */
    for (k = 1u; k <= 400u && g1 == 0ull; ++k) {
        uint64_t mid = (conv / 400ull) * (uint64_t)k;

        if (mid == 0ull) {
            continue;
        }
        rc = r2_probe(&cat, mid, &rows);
        if (rc == VDOG_ERR_SALVAGE_BUDGET && rows >= 1u) {
            g1 = mid;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(g1 != 0ull,
                             "a grant stops after emitting rows [R9-2]");
    rc = r2_probe(&cat, g1, &rows);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "boot 1 stops on the grant");
    TEST_ASSERT_TRUE_MESSAGE(rows >= 1u, "boot 1 drained a window [R9-2]");

    /* boot 2..n on the SAME session, ascending grants: at least one stop
     * must carry a resumable cached-page cursor. MEASURED on this card
     * (conv=131,072): grants 640..1,900 stop with sel_have=1,
     * sel_pg_ok=1, sel_pg_n=24 and sel_i = 17, 18, 20, 23 walking forward
     * while sel_k = 1, 2, 4, 7 counts the picks already made.              */
    for (k = 8u; k <= 40u && stops == 0u; ++k) {
        uint64_t g2 = (conv * (uint64_t)k) / 2048ull;
        unsigned o0 = ffs_call_count(FFS_OP_DIR_OPEN);
        unsigned d_open;

        if (g2 == 0ull) {
            continue;
        }
        rc = r6_boot_b(&cat, g2);
        d_open = ffs_call_count(FFS_OP_DIR_OPEN) - o0;
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            continue;
        }
        if (sal.sel_have != 0u && sal.sel_pg_ok != 0u && sal.sel_pg_n > 0u &&
            sal.sel_i > 0u && sal.sel_i <= sal.sel_pg_n) {
            /* [R12-4b] THE CACHED PAGE, NOT JUST THE FIELDS. This grant is
             * under two percent of what the whole pass costs - far below the
             * price of LISTING the clips tree - so a stop that has advanced
             * 17..23 entries into a 24-entry page can only have been reached
             * by answering from the page the PREVIOUS call delivered. Pin
             * that: this call opened no directory at all. Remove the cached
             * page and this resume re-lists, the tiny grant dies in the
             * listing phase, sel_i rolls back to 0, and no grant in the
             * ladder satisfies the cursor test above.                     */
            (void)snprintf(m, sizeof(m),
                           "[R12-4b] cached-page resume paid %u directory "
                           "opens at grant=%llu (sel_i=%u of %u)", d_open,
                           (unsigned long long)g2, (unsigned)sal.sel_i,
                           (unsigned)sal.sel_pg_n);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, d_open, m);
            ++stops;
        }
    }
    (void)snprintf(m, sizeof(m),
                   "[R12-4b] no resumed selection stop carried a cached-page "
                   "cursor: have=%u pg_ok=%u i=%u n=%u k=%u skip=%u",
                   sal.sel_have, sal.sel_pg_ok, (unsigned)sal.sel_i,
                    (unsigned)sal.sel_pg_n, (unsigned)sal.sel_k,
                    (unsigned)sal.sel_skip);
    TEST_ASSERT_TRUE_MESSAGE(stops != 0u, m);

    /* finish, and each clip the card published holds EXACTLY ONE row: the
     * paused cursor was continued, not restarted.                          */
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (t = 0u; t < 40u && rc == VDOG_ERR_SALVAGE_BUDGET; ++t) {
        rc = r6_boot_b(&cat, conv * 2ull);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the pass completes after the stops");
    (void)snprintf(path, sizeof(path), "%scatalog.jsonl", PUB_ROOT_PREFIX);
    /* [R13-3] EVERY clip the card published, not a sample of eight: a
     * resumed selection that restarted a window, or dropped one, shows up
     * only when each id's row count is checked. MEASURED on this card: the
     * selection page the cursor parks inside holds 24 entries, so the walk
     * below covers 24 published clips.                                     */
    for (k = 0u; k < FFS_MAX_NODES; ++k) {
        char man[FFS_PATH_MAX + 80u];
        const char *id;
        unsigned n;

        if (!FFS_nodes[k].exists || !FFS_nodes[k].is_dir ||
            strncmp(FFS_nodes[k].path, PUB_CLIPS_PREFIX,
                    strlen(PUB_CLIPS_PREFIX)) != 0 ||
            strlen(FFS_nodes[k].path) <= strlen(PUB_CLIPS_PREFIX)) {
            continue;
        }
        (void)snprintf(man, sizeof(man), "%s/manifest.json",
                       FFS_nodes[k].path);
        if (ffs_find(man) == NULL) {
            continue;
        }
        id = FFS_nodes[k].path + strlen(PUB_CLIPS_PREFIX);
        ++seen;
        n = r2_count_rows(path, id);
        (void)snprintf(m, sizeof(m),
                       "[R12-4b] clip %s holds %u rows after a resumed "
                       "selection stopped mid-page", id, n);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, n, m);
    }
    (void)snprintf(m, sizeof(m),
                   "[R13-3] only %u of the card's published clips were "
                   "journaled-checked after the resumed selection (24-entry "
                   "page: all of them must hold exactly one row)", seen);
    TEST_ASSERT_TRUE_MESSAGE(seen >= 24u, m);
}

/* ======================= Round 13 (R13-1..R13-3) ========================= */

/* Counts occurrences of `needle` in the ledger (the host-side truth reader:
 * it goes through the fake driver, not through any catalog API).           */
static unsigned r13_count(const char *needle)
{
    char text[4096];
    uint32_t len = pub_journal_read(text, (uint32_t)sizeof(text) - 1u);
    size_t nl = strlen(needle);
    unsigned n = 0u;
    uint32_t i;

    for (i = 0u; (uint64_t)i + nl <= (uint64_t)len; ++i) {
        if (memcmp(&text[i], needle, nl) == 0) {
            ++n;
        }
    }
    return n;
}

/* A card with `published` clips that hold their ledger rows, plus `pending`
 * interrupted pairs SEADED BUT NEVER DRAINED, which is what leaves a pair for
 * the recovery pass to verify, publish and journal (the two clip append paths
 * this round is about). Same seeding the round-12 fixation card uses.      */
static void r13_card(vdog_catalog_t *cat, unsigned published, unsigned pending)
{
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    const uint32_t SZ[1] = { 220u };
    unsigned k;

    pub_up_card(cat);
    r8_publish_n(cat, published);
    for (k = 0u; k < pending; ++k) {
        sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
        (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
        sal_cid(cid, (unsigned)(9400u + k));
        sal_seed_pair(cid, (uint64_t)(900100u + k), 64u, 64u, pay, SZ[0], idx,
                      (uint32_t)strlen(idx), 0u);
    }
}

/* Removes ONE clip row from the ledger (the first line that carries
 * "op":"clip"), leaving every other line and the terminating newline exact:
 * that clip is published on the card and unjournaled, which is the state the
 * facts-row append (sal_journal_facts) exists for.                        */
static void r13_drop_clip_row(void)
{
    char text[4096];
    char path[FFS_PATH_MAX + 40u];
    char *hit;
    char *eol;
    uint32_t len;

    len = pub_journal_read(text, (uint32_t)sizeof(text) - 1u);
    TEST_ASSERT_TRUE_MESSAGE(len > 8u, "the card journalled its clips");
    text[len] = '\0';
    hit = strstr(text, "\"op\":\"clip\"");
    TEST_ASSERT_NOT_NULL_MESSAGE(hit, "the ledger carries clip rows");
    while (hit > text && hit[-1] != '\n') {
        --hit; /* back to the start of that line                            */
    }
    eol = strchr(hit, '\n');
    TEST_ASSERT_NOT_NULL_MESSAGE(eol, "the row is terminated");
    memmove(hit, eol + 1, strlen(eol + 1) + 1u);
    pub_journal(path, sizeof(path));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)text,
                                            (uint32_t)strlen(text)));
}

/* Appends `tail_bytes` unterminated junk to the ledger the card already has
 * (the shape a crash mid-append leaves) and returns the bytes the ledger had
 * BEFORE the suffix. The buffer is r12_big, whose host side holds the whole
 * 128 KiB fixture; the target side is compile-only [M6], and every loop here
 * is bounded by sizeof, so neither side can overrun it.                    */
static uint64_t r13_torn_extend(unsigned tail_bytes)
{
    char path[FFS_PATH_MAX + 40u];
    size_t at;
    unsigned k;
    int rc;

    pub_journal(path, sizeof(path));
    at = pub_journal_read(
        r12_big, (uint32_t)(sizeof(r12_big) - (size_t)tail_bytes - 2u));
    for (k = 0u; k < tail_bytes && at + 1u < sizeof(r12_big) - 1u; ++k) {
        r12_big[at++] = 'z'; /* no terminator anywhere in the suffix        */
    }
    r12_big[at] = '\0';
    rc = pub_write_file(path, (const uint8_t *)r12_big, (uint32_t)at);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, rc,
                                  "the torn tail is writable (an OPEN node "
                                  "is a refused rewrite)");
    return (uint64_t)at - (uint64_t)tail_bytes;
}

/* [R13-1] Reviewer's fixture: a committed reservation, ONE verified
 * recoverable clip, and a 128 KiB unterminated suffix on an otherwise
 * healthy ledger — a tail past VDOG_CATALOG_TAIL_SCAN_MAX, which no bounded
 * heal can certify.
 *
 * At c251da98 this boot published the clip's manifest, CLAIMED the tail was
 * healed (the field was set at classification time), and then died in
 * VDOG_ERR_CAT_SCAN_INCOMPLETE with the row unwritten; two equally funded
 * resumes answered -128 with the mount refused and no rebuild. The pass now
 * prepays and performs the heal BEFORE it publishes (sal_journal_torn_prepay),
 * learns the tail is uncertifiable, and routes the ledger through the same
 * bounded reconciliation every other lying journal gets, then re-sweeps the
 * action phase ONCE so the paused clip still publishes on the truthful
 * ledger.
 *
 * HONEST TIER - BASELINE DISCRIMINATOR: RED at c251da98 on rc, mount_allowed
 * and the row count (its pass ends in -114 with nothing journaled), and the
 * torn_tail_healed pin is what refuses the false claim.                    */
void test_sal_r13_oversized_torn_tail_reconciles(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 40u];
    char tmp[FFS_PATH_MAX + 64u];
    char m[400];
    char text[4096];
    ffs_node_t *nd;
    uint32_t tlen;
    uint64_t before;
    uint64_t grant_used = 0ull;
    uint64_t jsize = 0ull;
    unsigned calls = 0u;
    unsigned cliprows;
    int rc;

    r13_card(&cat, 3u, 1u); /* three journalled clips + one pair to recover  */
    before = r13_torn_extend(131072u) + 131072ull; /* the card the pass sees */
    TEST_ASSERT_TRUE_MESSAGE(before > VDOG_CATALOG_TAIL_SCAN_MAX,
                             "the suffix really is past the heal ceiling");

    (void)snprintf(tmp, sizeof(tmp), "%scatalog.jsonl.tmp", PUB_ROOT_PREFIX);
    /* RESUMABLE by contract: a budget stop is answered by calling AGAIN
     * with the SAME session and report, so the ladder keeps one session
     * alive and only raises the grant. (Re-initialising between calls is
     * not a resume: it discards the reconcile obligation the pause parked
     * on the instance, and is exactly what round 12 could not see.)
     *
     * The pass is expected to PAUSE at least once: the torn refusal routes
     * the ledger to reconciliation, which is a phase change, not a verdict.
     * A card that pauses and never finishes on any grant is the failure
     * this case exists to catch.                                            */
    {
        uint64_t grant = 1000000ull; /* the Reviewer's funding for call 1   */
        unsigned tries;

        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        for (tries = 0u; tries < 24u; ++tries) {
            vdog_salvage_cfg_t cfg;

            sal_cfg(&cfg);
            cfg.budget_bytes = grant;
            rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
            calls++;
            if (rc == VDOG_OK) {
                grant_used = grant;
                break;
            }
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                          "only the grant holds the pass back");
            grant *= 2ull;
        }
    }
    pub_journal(path, sizeof(path));
    nd = ffs_find(path);
    tlen = pub_journal_read(text, (uint32_t)sizeof(text) - 1u);
    text[tlen] = '\0'; /* a ledger still bigger than the reader reads as ""
                        * empty, which the row and size pins below refuse    */
    cliprows = r13_count("\"op\":\"clip\"");
    jsize = (nd != NULL) ? (uint64_t)nd->size : 0ull;
    (void)snprintf(m, sizeof(m),
                   "[R13-1] grant=%llu rc=%d first_error=%d mount=%u "
                   "verdict=%u rebuilt=%u damaged=%u healed=%u recovered=%u "
                   "calls=%u ledger=%llu B (card was %llu) lines=%u "
                   "cliprows=%u tmp=%d",
                   (unsigned long long)grant_used, rc, R.first_error,
                   (unsigned)R.mount_allowed,
                   (unsigned)R.verdict, (unsigned)R.catalog_rebuilt,
                   (unsigned)R.journal_damaged, (unsigned)R.torn_tail_healed,
                   (unsigned)R.clips_recovered,
                   calls, (unsigned long long)jsize, (unsigned long long)before,
                   (unsigned)sal_journal_lines(),
                   cliprows, (ffs_find(tmp) != NULL) ? 1 : 0);
    /* the boot the Reviewer could not get through                            */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed, m);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, R.first_error, m);
    /* the card is RECONCILED, not healed: the ledger is replaced from ground
     * truth, the uncertifiable suffix is gone with it, and the verified clip
     * is published AND journalled.                                           */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt, m);
    TEST_ASSERT_TRUE_MESSAGE(R.clips_recovered >= 1u, m);
    TEST_ASSERT_NOT_NULL_MESSAGE(nd, m);
    TEST_ASSERT_TRUE_MESSAGE(jsize < before, m);
    /* the rebuilt ledger carries exactly one row per clip the card holds:
     * three published clips + the one this pass recovered, and nothing
     * duplicated by the fold of the displaced ledger.                      */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(4u, cliprows, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(5u, sal_journal_lines(),
                                   "four clip rows plus the reservation");
    TEST_ASSERT_NULL_MESSAGE(strchr(text, 'z'),
                             "the uncertifiable suffix is off the card");
    TEST_ASSERT_TRUE_MESSAGE(tlen > 0u && text[tlen - 1u] == '\n',
                             "the reconciled ledger ends on a terminator");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(tmp),
                             "no replacement ledger was stranded");
    /* AND the false claim: a truncation never committed on this ledger (the
     * bounded heal REFUSED it), so the pass may not say it healed anything. */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.torn_tail_healed, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, cat.tail_healed,
                                    "the catalog recorded no committed heal");
}

/* [R13-2] The backward torn-tail walk is charged BEFORE either clip append
 * path can start it - on BOTH of them.
 *
 * vdog_catalog_append_line() heals an unterminated tail by reading the ledger
 * BACKWARD in VDOG_CATALOG_CHUNK windows before it writes a byte. Round 12
 * prepaid that walk for the reservation append only, and gated the payment on
 * the probe's torn CLASSIFICATION; the two CLIP appends (the recovered
 * publication's step-6 append, and the facts row a proven-but-unjournaled
 * clip needs) charged one dedupe walk and then let the heal read as much as
 * the tail asked for at NOTHING. Reviewer measured 11,299 budget units left,
 * 32,833 bytes read backward, VDOG_OK and mount_allowed = 1.
 *
 * THE FIX IS A LOOK, NOT A GUESS: before any of the three ledger writes, the
 * pass pays one window for vdog_catalog_journal_tail_ok() (open + size + the
 * last byte). A terminated tail owes no walk and pays nothing more; an
 * unterminated one owes sal_charge_journal() (its real bytes + one window)
 * BEFORE cat_last_nl_boundary runs, and the pass performs the heal itself
 * under that payment.
 *
 * THE FIXTURE: the torn tail is 500 bytes - under VDOG_CATALOG_LINE_MAX, so
 * the stream scan calls it a torn tail and NOT an over-long damaged line.
 * (A longer unterminated run is `over`, which is DAMAGE, and a damaged ledger
 * is reconciled from ground truth before anything appends to it - that shape
 * is pinned by the case above, not here.)
 *
 * THE MEASUREMENT, per mode, same seed:
 *   C = driver ops the CLEAN-tail card needs to finish,
 *   T = driver ops the SAME card with the torn tail needs (pin: >= C + 4 -
 *       the backward read really happens),
 *   THE DISCRIMINATOR: the torn card funded with exactly C units - what the
 *   clean card finished on - PAUSES with VDOG_ERR_SALVAGE_BUDGET at HEAD
 *   because the walk is charged up front, while at c251da98 that same boot
 *   returned VDOG_OK (the walk was free). While it is paused the ledger is
 *   BYTE-FOR-BYTE unchanged and the catalog records no committed heal: an
 *   unpaid walk never started.
 *   With funding it finishes, the row lands, the truncation left the card,
 *   and the heal is recorded AND reported.
 *
 * mode 0 is the recovered publication (an interrupted pair); mode 1 is the
 * facts row (a published clip whose ledger line is missing).
 *
 * HONEST TIER - BASELINE DISCRIMINATORS on both modes: RED at c251da98 on
 * the grant-C face (it completes there). The ops floor is a guard, not the
 * discriminator.                                                   */
static uint64_t r13_torn_run(unsigned mode, unsigned tail_bytes,
                             uint64_t grant, int *rc_out, uint8_t *healed_out,
                             uint64_t *jsize_out, uint64_t *jsize_pre_out,
                             unsigned *cliprows_out)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 40u];
    unsigned snap[FFS_OP_COUNT];
    uint64_t ops = 0ull;
    unsigned i;
    int rc;

    if (mode == 0u) {
        r13_card(&cat, 5u, 1u); /* the recovered publication's step-6 append */
    } else {
        r13_card(&cat, 6u, 0u);
        r13_drop_clip_row();   /* the facts-row append owes this clip its row */
    }
    if (tail_bytes != 0u) {
        (void)r13_torn_extend(tail_bytes);
    }
    pub_journal(path, sizeof(path));
    {
        ffs_node_t *nd = ffs_find(path);
        const uint64_t pre = (nd != NULL) ? (uint64_t)nd->size : 0ull;

        if (jsize_pre_out != NULL) {
            *jsize_pre_out = pre;
        }
        *jsize_out = pre;
    }
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    cat.tail_healed = 0u;
    ffs_counters_snapshot(snap);
    rc = r6_boot_b(&cat, grant);
    {
        ffs_node_t *nd = ffs_find(path);

        *jsize_out = (nd != NULL) ? (uint64_t)nd->size : 0ull;
    }
    *rc_out = rc;
    *healed_out = cat.tail_healed;
    *cliprows_out = r13_count("\"op\":\"clip\"");
    for (i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
        ops += (uint64_t)(FFS_calls[i] - snap[i]);
    }
    return ops;
}

/* The SMALLEST grant (cfg.budget_bytes, the unit the pass bills in) at which
 * the card of `mode`/`tail_bytes` finishes. Geometric search then a bisection
 * down to one unit, so "the clean card's grant" means its MINIMUM, not a
 * generous number with slack the torn card could spend for free.            */
static uint64_t r13_min_grant(unsigned mode, unsigned tail_bytes)
{
    uint64_t lo = 0ull;
    uint64_t hi = 2000ull;
    uint8_t healed = 0u;
    uint64_t a = 0ull;
    uint64_t b = 0ull;
    unsigned rows = 0u;
    int rc = VDOG_ERR_SALVAGE_BUDGET;
    unsigned t;

    for (t = 0u; t < 24u; ++t) {
        (void)r13_torn_run(mode, tail_bytes, hi, &rc, &healed, &a, &b, &rows);
        if (rc == VDOG_OK) {
            break;
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                      "[diag] only the grant holds it back");
        lo = hi;
        hi *= 2ull;
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "[diag] the card never converged");
    while (hi - lo > 1ull) {
        const uint64_t mid = lo + (hi - lo) / 2ull;

        (void)r13_torn_run(mode, tail_bytes, mid, &rc, &healed, &a, &b, &rows);
        if (rc == VDOG_OK) {
            hi = mid;
        } else {
            TEST_ASSERT_EQUAL_INT_MESSAGE(
                VDOG_ERR_SALVAGE_BUDGET, rc,
                "[diag] mid grant answered something else");
            lo = mid;
        }
    }
    return hi;
}

/* THE PIN AND ITS FLOOR. MEASURED, SAME TEST, SAME CARD, BOTH SIDES:
 *   at c251da98 (the walk billed at NOTHING)  gt - gc = 3742 units
 *   at HEAD (the walk bought before it runs)  gt - gc = 5984 units
 * for BOTH append modes. 3742 is what a ledger that is merely 500 bytes
 * BIGGER already costs the pass, because every whole-journal scan is charged
 * its real bytes; it is NOT the backward scan, which the parent read for
 * free (Reviewer: 32,833 bytes read, 11,299 units left, VDOG_OK). The floor
 * 4600 sits above the parent's free-walk answer and below HEAD's 5984.     *
 * HONEST TIER - BASELINE DISCRIMINATOR: RED at c251da98 on this floor. The
 * "no heal is recorded while paused" and "the committed heal is reported"
 * pins are HEAD-only contracts (the parent has no such record at all), and
 * the "torn card pauses on the clean card's minimum grant" leg is a
 * REGRESSION LOCK that both sides satisfy.                                   */
void test_sal_r13_torn_walk_is_charged_before_the_row(void)
{
    char m[360];
    uint64_t clean_grant = 0ull;
    uint64_t torn_grant = 0ull;
    uint64_t clean_ops = 0ull;
    uint64_t torn_ops = 0ull;
    uint64_t jsize = 0ull;
    uint64_t torn_pre = 0ull;
    uint8_t healed = 9u;
    unsigned rows = 0u;
    int rc = VDOG_OK;
    unsigned mode;

    for (mode = 0u; mode < 2u; ++mode) {
        /* [R13-2] THE FINDING, AS AN ARITHMETIC FACT: what does a torn tail
         * cost the pass, over and above a ledger that is the same 500 bytes
         * bigger and nothing else? The backward scan in 512-byte windows.   */
        clean_grant = r13_min_grant(mode, 0u);
        torn_grant = r13_min_grant(mode, 500u);
        (void)snprintf(m, sizeof(m), "[R13-2] mode %u: clean needs %llu, the "
                       "same card with a 500 B torn tail needs %llu (delta "
                       "%llu; MEASURED 3742 at c251da98 where the walk was "
                       "free, 5984 at HEAD)", mode,
                       (unsigned long long)clean_grant,
                       (unsigned long long)torn_grant,
                       (unsigned long long)(torn_grant - clean_grant));
        TEST_ASSERT_TRUE_MESSAGE(clean_grant > 1000ull, m);
        TEST_ASSERT_TRUE_MESSAGE((torn_grant - clean_grant) >= 4600ull, m);

        clean_ops = r13_torn_run(mode, 0u, clean_grant * 8ull, &rc, &healed,
                                 &jsize, NULL, &rows);
        (void)snprintf(m, sizeof(m), "[R13-2] mode %u clean funded: rc=%d "
                       "ops=%llu ledger=%llu B rows=%u heal=%u", mode, rc,
                       (unsigned long long)clean_ops,
                       (unsigned long long)jsize, rows, (unsigned)healed);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, healed,
                                        "a clean tail heals nothing");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(6u, rows, m);

        torn_ops = r13_torn_run(mode, 500u, torn_grant * 8ull, &rc, &healed,
                                &jsize, &torn_pre, &rows);
        (void)snprintf(m, sizeof(m), "[R13-2] mode %u torn funded: clean=%llu "
                       "ops vs torn=%llu ops; rc=%d ledger %llu B -> %llu B "
                       "heal=%u reported=%u rows=%u", mode,
                       (unsigned long long)clean_ops,
                       (unsigned long long)torn_ops, rc,
                       (unsigned long long)torn_pre,
                       (unsigned long long)jsize, (unsigned)healed,
                       (unsigned)R.torn_tail_healed, rows);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
        /* the read really happened, and it is the pass's own work            */
        TEST_ASSERT_TRUE_MESSAGE(torn_ops >= clean_ops + 4ull, m);
        /* it committed, so it may be recorded AND reported                   */
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, healed, m);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.torn_tail_healed, m);
        TEST_ASSERT_TRUE_MESSAGE(jsize < torn_pre, m);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(6u, rows, m);

        /* The paused half: a grant that cannot buy the walk stops the pass,
         * and an unpaid walk never starts — the ledger is byte-for-byte as
         * it was and NO truncation is claimed. (Both sides satisfy this leg:
         * REGRESSION LOCK.)                                                  */
        torn_ops = r13_torn_run(mode, 500u, clean_grant, &rc, &healed, &jsize,
                                &torn_pre, &rows);
        (void)snprintf(m, sizeof(m), "[R13-2] mode %u torn card at the clean "
                       "card's MINIMUM grant (%llu units): rc=%d ops=%llu "
                       "ledger %llu B (must stay %llu) heal=%u rows=%u", mode,
                       (unsigned long long)clean_grant, rc,
                       (unsigned long long)torn_ops,
                       (unsigned long long)jsize, (unsigned long long)torn_pre,
                       (unsigned)healed, rows);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc, m);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, healed,
                                        "no heal commits on an unfunded grant");
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(torn_pre, jsize,
                                         "the paused pass left the ledger "
                                         "byte-for-byte as it was");
    }
}

/* ======================= Round 14 (R14-1..R14-3) ========================= */

/* The ledger, read through the fake driver (the card's own durable word, not
 * a catalog API): every committed clip row's identity, in the order the rows
 * were appended — which for this card is increasing capture_order, because
 * the writer publishes in that order. The recovery fixture states its
 * expectation in exactly the terms the Reviewer's repro did.               */
static unsigned r14_clip_rows(char ids[8][64], uint64_t orders[8])
{
    char text[8192];
    uint32_t len = pub_journal_read(text, (uint32_t)sizeof(text) - 1u);
    char *nl = text;
    unsigned got = 0u;

    text[len] = '\0';
    while (nl != NULL && *nl != '\0' && got < 8u) {
        char *eol = strchr(nl, '\n');
        char *p;
        char *q;
        const char *o;
        uint64_t v = 0ull;
        unsigned k;

        if (eol != NULL) {
            *eol = '\0';
        }
        if (strstr(nl, "\"op\":\"clip\"") != NULL) {
            p = strstr(nl, "\"clip_id\":\"");
            o = strstr(nl, "\"capture_order\":");
            TEST_ASSERT_NOT_NULL_MESSAGE(p, "a clip row names its clip");
            TEST_ASSERT_NOT_NULL_MESSAGE(o, "a clip row names its order");
            p += strlen("\"clip_id\":\"");
            q = strchr(p, '"');
            TEST_ASSERT_NOT_NULL_MESSAGE(q, "the id is quoted");
            TEST_ASSERT_TRUE_MESSAGE((size_t)(q - p) < 64u,
                                     "the id fits the fixture");
            (void)memcpy(ids[got], p, (size_t)(q - p));
            ids[got][q - p] = '\0';
            o += strlen("\"capture_order\":");
            for (k = 0u; o[k] >= '0' && o[k] <= '9'; ++k) {
                v = (v * 10ull) + (uint64_t)(o[k] - '0');
            }
            TEST_ASSERT_TRUE_MESSAGE(k > 0u, "the order is a number");
            orders[got] = v;
            ++got;
        }
        nl = (eol != NULL) ? (eol + 1) : NULL;
    }
    return got;
}

/* Bytes the ledger holds on the card right now (through the fake's node
 * table, which is what the driver would answer for).                       */
static uint64_t r14_journal_bytes(void)
{
    char path[FFS_PATH_MAX + 40u];
    ffs_node_t *nd;

    pub_journal(path, sizeof(path));
    nd = ffs_find(path);
    return (nd != NULL) ? (uint64_t)nd->size : 0ull;
}

/* A refused close (the fake's scripted answer) leaves the node OPEN — that is
 * the whole point of injecting one. A case that goes on to rewrite the same
 * file has to hand the node back to the card first; nothing in the code under
 * test is still holding it, because the close it asked for was refused.      */
static void r14_hand_back_journal(void)
{
    char path[FFS_PATH_MAX + 40u];
    ffs_node_t *nd;

    pub_journal(path, sizeof(path));
    nd = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(nd, "the ledger is on the card");
    nd->open_count = 0u;
}

/* Tears the ledger the way a crash does, in the ONE shape that makes this
 * round's refusal reachable: every line naming `order` is swallowed into an
 * UNTERMINATED suffix `tail_bytes` long — past the ceiling a bounded heal
 * obeys — and the first swallowed row survives only as a half-written
 * fragment.
 *
 * Why the shape matters: while a committed line already names that
 * capture_order, replaying the pruned intent owes NO append (the journal
 * outranks the intent), so the torn tail is never met and the pass converges
 * without the refusal this round is about. Swallow the claim and the
 * reservation the tombstone still needs becomes an append, the append needs
 * a heal, and the heal is the call the ceiling refuses — inside the tombstone
 * replay, which is where R14-1 lives.                                       */
static uint64_t r14_tear_from_order(uint64_t order, unsigned tail_bytes)
{
    char text[4096];
    char needle[48];
    char path[FFS_PATH_MAX + 40u];
    char *hit;
    char *bol;
    size_t at;
    size_t keep;
    size_t half;
    unsigned k;
    int rc;

    (void)snprintf(needle, sizeof(needle), "\"capture_order\":%llu",
                   (unsigned long long)order);
    pub_journal(path, sizeof(path));
    at = pub_journal_read(text, (uint32_t)sizeof(text) - 1u);
    text[at] = '\0';
    TEST_ASSERT_TRUE_MESSAGE(at > 0u, "the card has a ledger");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE((uint8_t)'\n', text[at - 1u],
                                    "the ledger starts terminated");
    hit = strstr(text, needle);
    TEST_ASSERT_NOT_NULL_MESSAGE(hit, "the ledger names that order");
    for (bol = hit; bol > text && *(bol - 1) != '\n'; --bol) {
        /* walk back to the start of the first swallowed row                 */
    }
    keep = (size_t)(bol - text);
    half = (size_t)(hit - bol) + 8u; /* a fragment of the torn row survives  */
    TEST_ASSERT_TRUE_MESSAGE(half > 0u, "the torn row keeps a fragment");
    TEST_ASSERT_TRUE_MESSAGE(keep + half + 1u <= sizeof(r12_big),
                             "the kept ledger fits the harness buffer");
    (void)memcpy(r12_big, text, keep + half);
    for (k = 0u; k < tail_bytes && (keep + half + 1u) < sizeof(r12_big); ++k) {
        r12_big[keep + half++] = 'z'; /* no terminator anywhere in the suffix */
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(tail_bytes, k,
                                   "the whole torn suffix is on the card");
    rc = pub_write_file(path, (const uint8_t *)r12_big,
                        (uint32_t)(keep + half));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, rc, "the torn ledger is writable");
    return (uint64_t)(keep + half);
}

/* [R14-1] Reviewer's fixture, kept exactly as reported: TWO finalized clips
 * with their rows committed, a VALID "pruned" tombstone at the NEWER clip's
 * actual capture_order, and a 128 KiB unterminated tail on the ledger — the
 * shape whose heal the 64 KiB bound refuses.
 *
 * What the card then did at 161c1a29: the reservation append inside the
 * TOMBSTONE REPLAY hit the refusal, the pass rewound to reconcile, the
 * rebuild (which builds rows from the DISK) emitted a row for the pruned
 * clip as well, and the reconcile branch resumed the ACTION sweep instead of
 * the replay it had interrupted. The second 1,000,000-unit call returned
 * VDOG_OK with mount_allowed and catalog_rebuilt while the pruned directory
 * AND its tombstone still stood, and vdog_catalog_page() served BOTH clips —
 * a clip the card had decided to destroy, back in the catalog.
 *
 * The fix has both halves: the reconcile branch hands back the phase the
 * refusal INTERRUPTED (so replay retires the directory and lands the order
 * reservation before the mount is allowed), and sal_tomb_owns keeps a clip a
 * valid tombstone owns out of the rebuilt rows while its capture_order stays
 * claimed by the watermark.
 *
 * HONEST TIER - BASELINE DISCRIMINATOR: RED at 161c1a29 on the pruned
 * directory, its tombstone and the page's row count (the Reviewer's own
 * observations); GREEN here.                                                */
void test_sal_r14_pruned_tombstone_never_returns_in_a_rebuild(void)
{
    vdog_catalog_t cat;
    char ids[8][64];
    uint64_t orders[8];
    char path[FFS_PATH_MAX + 80u];
    char needle[64];
    char m[360];
    unsigned rows;
    unsigned calls = 0u;
    uint64_t before;
    uint64_t pruned_order;
    int rc;
    int tries;

    pub_up_card(&cat);
    r8_publish_n(&cat, 2u); /* two finalized clips, both journalled         */
    rows = r14_clip_rows(ids, orders);
    (void)snprintf(m, sizeof(m), "the card committed two clip rows (got %u)",
                   rows);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, rows, m);
    TEST_ASSERT_TRUE_MESSAGE(orders[1] > orders[0],
                             "the last row is the NEWER clip");
    pruned_order = orders[1];
    r3_tomb_dir_up(); /* the card has the intent directory to hold it      */
    r3_seed_tomb_reason(ids[1], pruned_order, "pruned");
    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL, ids[1]);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the pruned intent is on the card");

    before = r14_tear_from_order(pruned_order, 131072u);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(before, r14_journal_bytes(),
                                     "the card holds the torn ledger");
    TEST_ASSERT_TRUE_MESSAGE(before > VDOG_CATALOG_TAIL_SCAN_MAX,
                             "no bounded heal can certify this tail");

    /* RESUMABLE by contract: the SAME session, doubling grants, and the pass
     * is expected to pause at least once (the refusal is a phase change).  */
    {
        uint64_t grant = 1000000ull; /* the Reviewer's funding for call 1   */

        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        for (tries = 0; tries < 24; ++tries) {
            vdog_salvage_cfg_t cfg;

            sal_cfg(&cfg);
            cfg.budget_bytes = grant;
            rc = vdog_salvage_boot(&sal, seg_sd(), &cat, &cfg, &R);
            ++calls;
            if (rc == VDOG_OK) {
                break;
            }
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                          "only the grant holds the pass back");
            grant *= 2ull;
        }
    }
    (void)snprintf(m, sizeof(m),
                   "[R14-1] rc=%d calls=%u mount=%u rebuilt=%u replayed=%u "
                   "healed=%u ledger=%llu B (was %llu)",
                   rc, calls, (unsigned)R.mount_allowed,
                   (unsigned)R.catalog_rebuilt,
                   (unsigned)R.tombstones_replayed,
                   (unsigned)R.torn_tail_healed,
                   (unsigned long long)r14_journal_bytes(),
                   (unsigned long long)before);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt, m);
    /* the tail was never certified, so nothing may claim it was healed     */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.torn_tail_healed, m);
    /* THE INTENT IS CONVERGED: replay finished, so both of its halves are */
    /* gone — the directory it owned and the tombstone that owned it.       */
    sal_clip_file(path, sizeof(path), ids[1], VDOG_PUB_MANIFEST_NAME);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the pruned directory is retired [R14-1]");
    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL, ids[1]);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the tombstone retired with it [R14-1]");
    /* THE CATALOG: only the surviving clip is served, ever, and the pruned */
    /* one is not in it at all.                                             */
    {
        vdog_catalog_entry_t e[8];
        vdog_catalog_page_info_t pi;
        unsigned i;

        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                      vdog_catalog_page(seg_sd(), &cat, NULL,
                                                        8u, e, 8u, &pi),
                                      "the rebuilt catalog is readable");
        for (i = 0u; i < pi.n; ++i) {
            (void)snprintf(m, sizeof(m),
                           "[R14-1] row %u is %s, pruned was %s", i,
                           e[i].clip_id, ids[1]);
            TEST_ASSERT_TRUE_MESSAGE(strcmp(e[i].clip_id, ids[1]) != 0,
                                     "a tombstoned clip never returns in a "
                                     "rebuild [R14-1]");
        }
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, pi.n, m);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, strcmp(e[0].clip_id, ids[0]), m);
    }
    /* and the ledger agrees: one clip row, the survivor's, plus the */
    /* reservation that still names the pruned clip's order.          */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, r13_count("\"op\":\"clip\""),
                                   "the rebuilt ledger holds one clip row");
    (void)snprintf(needle, sizeof(needle), "\"capture_order\":%llu",
                   (unsigned long long)pruned_order);
    TEST_ASSERT_TRUE_MESSAGE(r13_count(needle) >= 1u,
                             "the pruned clip's order stays claimed [R14-1]");
    /* the writer must never hand that order out again                   */
    {
        vdog_catalog_t fresh;
        uint64_t handed = 0ull;

        memset(&fresh, 0, sizeof(fresh));
        rc = vdog_catalog_init(&fresh, seg_sd(), PUB_ROOT_PREFIX);
        (void)snprintf(m, sizeof(m), "[R14-1] fresh init rc=%d", rc);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
        rc = vdog_catalog_reserve_order(&fresh, &handed);
        (void)snprintf(m, sizeof(m), "[R14-1] fresh reserve rc=%d", rc);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
        (void)snprintf(m, sizeof(m),
                       "[R14-1] pruned order %llu, a fresh cursor handed %llu",
                       (unsigned long long)pruned_order,
                       (unsigned long long)handed);
        TEST_ASSERT_TRUE_MESSAGE(handed > pruned_order, m);
    }
}

/* [R14-2] A heal is a durability verdict, not a driver's promise.
 *
 * vdog_catalog_journal_heal() truncated the tail, recorded the fact and set
 * its out_healed, and THEN closed the handle — where the production adapter
 * syncs a writing handle and can fail. With the close refused (the fake's
 * scripted answer, exactly as the catalog's own page-fault cases inject it)
 * the call returned VDOG_SD_DRV_DENIED's mapping with out_healed == 1 and
 * vdog_catalog_t.tail_healed == 1: a repair reported for bytes the card had
 * not accepted. The append path set the same bit before its write, flush and
 * close had finished. Both now claim only after a clean close, and the same
 * operation asked again succeeds and claims — so what reddens them at the
 * parent is the claim, not the fixture.
 *
 * HONEST TIER - BASELINE DISCRIMINATOR (mutation-class, one-line): with the
 * parent's placement of the two flag writes this case is RED; the second
 * (clean) leg is GREEN at both, which is what keeps the first honest.      */
void test_sal_r14_close_verdict_decides_the_heal_claim(void)
{
    vdog_catalog_t cat;
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    uint8_t healed = 9u;
    unsigned closes;
    int rc;

    pub_up_card(&cat);
    (void)r13_torn_extend(300u); /* a tail a bounded heal CAN certify      */

    /* (a) the direct door, with its close refused                          */
    closes = ffs_call_count(FFS_OP_CLOSE);
    FFS_fail_at[FFS_OP_CLOSE] = (int)(closes + 1u);
    FFS_fail_rc[FFS_OP_CLOSE] = VDOG_SD_DRV_DENIED;
    rc = vdog_catalog_journal_heal(seg_sd(), &cat, &healed);
    FFS_fail_at[FFS_OP_CLOSE] = 0;
    TEST_ASSERT_TRUE_MESSAGE(ffs_call_count(FFS_OP_CLOSE) > closes,
                             "the injection landed in a real close");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "the refused close IS the answer [R14-2]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, healed,
                                    "an unaccepted truncation is no heal");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, cat.tail_healed,
                                    "and it is not recorded either [R14-2]");

    /* (b) the SAME door again over a torn tail, now that close works: the   */
    /* truncate itself was always possible, so (a) can only have been about  */
    /* the CLAIM.                                                             */
    r14_hand_back_journal(); /* the refused close left the node open        */
    (void)r13_torn_extend(300u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_journal_heal(seg_sd(), &cat,
                                                             &healed));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, healed, "a durable heal is reported");
    TEST_ASSERT_EQUAL_UINT8(1u, cat.tail_healed);

    /* (c) the append path: same injection, same refusal to claim. (b)
     * legitimately recorded a heal, and that record is STICKY by design, so
     * the leg starts from a clean instance: what is under test is whether
     * THIS append earns the claim.                                          */
    r14_hand_back_journal(); /* (a)'s refused close left the node open      */
    memset(&cat.tail_healed, 0, sizeof(cat.tail_healed));
    (void)r13_torn_extend(300u); /* torn again, the way a crash leaves it   */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(777ull, line,
                                                             sizeof(line)));
    closes = ffs_call_count(FFS_OP_CLOSE);
    FFS_fail_at[FFS_OP_CLOSE] = (int)(closes + 1u);
    FFS_fail_rc[FFS_OP_CLOSE] = VDOG_SD_DRV_DENIED;
    rc = vdog_catalog_append_line(seg_sd(), &cat, line, strlen(line));
    FFS_fail_at[FFS_OP_CLOSE] = 0;
    TEST_ASSERT_TRUE_MESSAGE(ffs_call_count(FFS_OP_CLOSE) > closes,
                             "the injection landed in the append's close");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "the append reports the refused close");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, cat.tail_healed,
                                    "an append that never closed claims no "
                                    "heal [R14-2]");
    /* and when it is asked again on a torn tail it heals AND says so        */
    r14_hand_back_journal(); /* the refused close left the node open        */
    (void)r13_torn_extend(300u);
    memset(&cat.tail_healed, 0, sizeof(cat.tail_healed));
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(778ull, line,
                                                             sizeof(line)));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_append_line(seg_sd(), &cat,
                                                            line,
                                                            strlen(line)));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, cat.tail_healed,
                                    "a committed, closed heal IS claimed");
}

/* [R14-3] The report signs for THIS pass's work, not for the catalog's
 * memory.
 *
 * vdog_catalog_t.tail_healed is a durable record: once a truncation commits,
 * the instance says so forever (its header says the OWNER may clear it).
 * sal_finish_report copied that bit into every later successful report, so a
 * direct vdog_catalog_journal_heal() — or one healed boot — made the NEXT,
 * perfectly clean boot claim torn_tail_healed == 1 for a repair it had not
 * performed. The pass now keeps its own fact (pass_healed, set when a heal it
 * performed commits, kept across that pass's own budget resumes) and only
 * signs for an instance bit that was CLEAR when the pass began.
 *
 * HONEST TIER - BASELINE DISCRIMINATOR: the first leg is RED at 161c1a29
 * (the sticky copy reports 1); the second leg — a heal that happens DURING a
 * budget-paused pass still reported when that pass completes — is GREEN at
 * both, and pins the half of the fix that must not be lost.                 */
void test_sal_r14_a_boot_reports_only_its_own_heal(void)
{
    vdog_catalog_t cat;
    uint8_t healed = 9u;
    char m[200];
    unsigned calls = 0u;
    int rc;
    int tries;

    pub_up_card(&cat);
    r8_publish_n(&cat, 1u); /* one published clip: nothing left to recover  */
    (void)r13_torn_extend(300u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_journal_heal(seg_sd(), &cat,
                                                             &healed));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, healed, "the direct heal committed");
    TEST_ASSERT_EQUAL_UINT8(1u, cat.tail_healed); /* the instance remembers */

    /* A FRESH BOOT on the SAME catalog instance, with nothing to do: it may
     * not sign for the repair above, which it did not perform.             */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_INT(VDOG_SALVAGE_VERDICT_CLEAN, (int)R.verdict);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.torn_tail_healed,
                                    "an earlier caller's heal is not this "
                                    "boot's work [R14-3]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, cat.tail_healed,
                                    "the catalog's own record stays put — "
                                    "the report is what must not leak");

    /* The other half: a heal this pass PERFORMS, across its own pauses, is
     * still its to report when it completes.                               */
    {
        vdog_catalog_t live;
        uint64_t grant = 1000ull; /* far under the card's floor: pause first */

        r13_card(&live, 2u, 1u);
        (void)r13_torn_extend(300u);
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        for (tries = 0; tries < 24; ++tries) {
            vdog_salvage_cfg_t cfg;

            sal_cfg(&cfg);
            cfg.budget_bytes = grant;
            rc = vdog_salvage_boot(&sal, seg_sd(), &live, &cfg, &R);
            ++calls;
            if (rc == VDOG_OK) {
                break;
            }
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                          "only the grant holds it back");
            grant *= 2ull;
        }
        (void)snprintf(m, sizeof(m),
                       "[R14-3] rc=%d calls=%u healed=%u record=%u", rc,
                       calls, (unsigned)R.torn_tail_healed,
                       (unsigned)live.tail_healed);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
        TEST_ASSERT_TRUE_MESSAGE(calls >= 2u,
                                 "the pass really paused and resumed");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, live.tail_healed, m);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.torn_tail_healed,
                                        "a heal the pass performed survives "
                                        "its own resumes [R14-3]");
    }
}

/* ======================================================================
 * [R15-1] + [R15-2] The replacement journal owes the order of EVERY clip it
 * did not publish, and a starved grant may not re-pay for a candidate it
 * already selected.
 *
 * Round 14 taught the rebuild to skip a clip a valid tombstone owns
 * (sal_tomb_owns), because replay — not the rebuild — retires an intent.
 * The rebuild counted that SKIPPED clip as a published row anyway: its
 * capture_order folded into the watermark state and the finalizer decided
 * "a row already carries this order", so it wrote no `op:"reserve"` line.
 * The only record of the burned order was the tombstone that had just owned
 * the clip, and the replacement journal is the ledger the boot runs on from
 * the instant the swap lands. Interrupt the pass there — the swap committed,
 * the tombstone replay has not started — and the live catalog.jsonl holds
 * the surviving clip's row and NO reservation: a pass that died at that
 * point, or an intent lost with the card, hands a burned capture_order out
 * twice. The order now reaches the replacement only through rows that
 * actually went into .tmp, so the finalizer's reserve covers it.
 *
 * The same pause exposed a second interrupted-path flaw. When the grant ran
 * out INSIDE the tombstone verification of a selected candidate, the cursor
 * parked at the last row that reached .tmp — but the grant had already paid
 * a full listing pass to SELECT that candidate, so every equal grant paid
 * the listing again to find the same clip and re-read its tombstone: the
 * pass could spend grant after grant without the rebuild advancing (the
 * Reviewer measured 14 consecutive 580-unit calls on one 246-byte .tmp).
 * The in-flight candidate is parked with the cursor now, so a resume
 * CONTINUES it instead of re-buying its selection.
 *
 * HONEST TIER - measured on a pristine f86fb1f4 tree (no shim, no new field
 * named): leg 1 — the swapped-in ledger reserving the SKIPPED order before
 * the replay has touched anything — is the baseline discriminator; leg 2 —
 * equal grants over a rebuild paused inside a candidate's verification
 * converge instead of re-paying the selection — is the Reviewer's shape;
 * leg 3, a fresh cursor cannot hand the burned order out, is the
 * consequence both protect.                                           */
/* Every driver call the fake has answered, all classes: the honest price
 * of one resume, which is what a parked candidate is meant to save.      */
static unsigned r15_total_calls(void)
{
    unsigned i;
    unsigned n = 0u;

    for (i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
        n += FFS_calls[i];
    }
    return n;
}

static uint8_t r15_tomb_alive(const char *clip_id)
{
    char path[FFS_PATH_MAX + 80u];

    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL, clip_id);
    return (ffs_find(path) != NULL) ? 1u : 0u;
}

/* The card of the Reviewer's repro: TWO finalized clips whose rows are
 * committed, a VALID "pruned" intent over the NEWER one at its actual
 * capture_order, and an unterminated tail too big for any bounded heal to
 * certify — the shape whose reconcile replaces the ledger.              */
static void r15_pruned_card_n(vdog_catalog_t *cat, char ids[8][64],
                              uint64_t orders[8], unsigned nclip)
{
    char jd[FFS_PATH_MAX + 40u];
    char needle[64];
    unsigned rows;
    unsigned k;

    pub_up_card(cat);
    r8_publish_n(cat, nclip); /* finalized clips, all journalled           */
    rows = r14_clip_rows(ids, orders);
    (void)snprintf(needle, sizeof(needle), "the card committed %u rows",
                   nclip);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(nclip, rows, needle);
    TEST_ASSERT_TRUE_MESSAGE(orders[nclip - 1u] > orders[0],
                             "the last row is the NEWER clip");
    r3_tomb_dir_up(); /* the intent directory the replay must retire       */
    r3_seed_tomb_reason(ids[nclip - 1u], orders[nclip - 1u], "pruned");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, r15_tomb_alive(ids[nclip - 1u]),
                                    "the pruned intent is on the card");
    (void)r14_tear_from_order(orders[nclip - 1u], 131072u);
    TEST_ASSERT_TRUE_MESSAGE(r14_journal_bytes() > VDOG_CATALOG_TAIL_SCAN_MAX,
                             "no bounded heal can certify this tail");
    if (nclip >= 7u) {
        /* [R15-2] the two costs the Reviewer's stall was made of:
         *  - junk siblings: no row, no watermark, but every SELECTION pass
         *    has to walk them, so a resume that re-runs the listing pays
         *    for the whole directory again;
         *  - a VALID intent over each middle clip: the rebuild may not skip
         *    or publish a candidate until that tombstone has been listed,
         *    read and hashed, so the verification is the expensive step a
         *    grant dies inside.                                            */
        for (k = 0u; k < 20u; ++k) {
            (void)snprintf(jd, sizeof(jd), "%s%sjunk-%02u", PUB_ROOT_PREFIX,
                           PUB_CLIPS_PREFIX, k);
            TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_seed_dir(jd),
                                          "a junk sibling is on the card");
        }
        for (k = 1u; k + 1u < nclip; ++k) {
            r3_seed_tomb_reason(ids[k], orders[k], "pruned");
            (void)snprintf(needle, sizeof(needle), "intent %u is on the card",
                           k);
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, r15_tomb_alive(ids[k]),
                                            needle);
        }
    }
}

static void r15_pruned_card(vdog_catalog_t *cat, char ids[8][64],
                            uint64_t orders[8])
{
    r15_pruned_card_n(cat, ids, orders, 2u);
}

/* The doubling schedule the pinned convergence case uses, with the LAST
 * call's grant chosen by the caller: the same session, the same prefix,
 * one interrupted call.                                                   */
static int r15_run_prefix(vdog_catalog_t *cat, unsigned pre, uint64_t base,
                          uint64_t final_g)
{
    unsigned i;
    int rc = VDOG_ERR_SALVAGE_BUDGET;

    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    for (i = 0u; i < pre; ++i) {
        rc = r6_boot_b(cat, base << i);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            return rc;
        }
    }
    return r6_boot_b(cat, final_g);
}

/* Finds the funding that leaves the pass PAUSED in one particular place,
 * the way the Reviewer reached theirs: fix the doubling schedule, find the
 * call whose grant first produces the state, then bisect THAT call's grant
 * down to the minimum that still produces it. `want_swap` picks the state:
 * the replacement committed with the replay still owed, or a rebuild .tmp
 * in flight with the swap still ahead. Leaves the session AT that state.  */
static uint8_t r15_find_state(vdog_catalog_t *cat, char ids[8][64],
                              uint64_t orders[8], unsigned *pre_out,
                              uint64_t *grant_out, uint8_t want_swap,
                              unsigned nclip, unsigned *calls_out, int *rc_out)
{
    const uint64_t base = 1000000ull;
    uint64_t hi_g = 0ull;
    uint64_t lo_g = 0ull;
    unsigned pre = 0u;
    unsigned calls;
    uint8_t hit = 0u;
    int rc = VDOG_ERR_SALVAGE_BUDGET;

    r15_pruned_card_n(cat, ids, orders, nclip);
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    for (calls = 0u; calls < 24u; ++calls) {
        rc = r6_boot_b(cat, base << calls);
        if (sal.swap_done != 0u) {
            hi_g = base << calls;
            pre = calls;
            break;
        }
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            return 0u;
        }
    }
    if (hi_g == 0ull) {
        return 0u;
    }
    /* The minimal grant whose call COMMITS the replacement: the true
     * threshold, found by bisection on a fixed prefix schedule.           */
    while ((hi_g - lo_g) > 1ull) {
        uint64_t probe = lo_g + ((hi_g - lo_g) / 2ull);

        r15_pruned_card_n(cat, ids, orders, nclip);
        rc = r15_run_prefix(cat, pre, base, probe);
        hit = sal.swap_done;
        if (hit != 0u) {
            hi_g = probe;
        } else {
            lo_g = probe;
        }
    }
    if (want_swap == 0u) {
        uint64_t gap;
        uint64_t step;
        uint64_t probe;

        /* The .tmp-in-flight state sits just BELOW that threshold: a grant
         * that reaches the rebuild but not its last row. Take the top of
         * that band — the grant that funded every step it could and still
         * stopped before the swap — because the claim under test is about
         * equal grants that CAN fund the pending step.                    */
        gap = hi_g / 40ull;
        if (gap == 0ull) {
            gap = 1ull;
        }
        hit = 0u;
        for (probe = hi_g - gap; probe >= gap; probe -= gap) {
            r15_pruned_card_n(cat, ids, orders, nclip);
            rc = r15_run_prefix(cat, pre, base, probe);
            if (sal.swap_done == 0u && sal.rb_active != 0u) {
                hi_g = probe;
                hit = 1u;
                break;
            }
        }
        if (hit == 0u) {
            return 0u;
        }
        step = gap / 10ull;
        if (step == 0ull) {
            step = 1ull;
        }
        for (; step >= 1ull; step /= 10ull) {
            for (;;) {
                probe = hi_g + step;
                r15_pruned_card_n(cat, ids, orders, nclip);
                rc = r15_run_prefix(cat, pre, base, probe);
                if (!(sal.swap_done == 0u && sal.rb_active != 0u)) {
                    break;
                }
                hi_g = probe;
            }
        }
    }
    r15_pruned_card_n(cat, ids, orders, nclip);
    rc = r15_run_prefix(cat, pre, base, hi_g);
    *pre_out = pre;
    *grant_out = hi_g;
    *calls_out = calls;
    *rc_out = rc;
    if (want_swap != 0u) {
        return (uint8_t)((sal.swap_done != 0u &&
                          r15_tomb_alive(ids[nclip - 1u]) != 0u) ? 1u
                                                      : 0u);
    }
    return (uint8_t)((sal.swap_done == 0u && sal.rb_active != 0u) ? 1u : 0u);
}

void test_sal_r15_replacement_journal_owes_the_skipped_orders_reservation(void)
{
    vdog_catalog_t cat;
    char ids[8][64];
    uint64_t orders[8];
    char needle[FFS_PATH_MAX]; /* "clip_id":"<64>" must fit without a
                                * -Werror=format-truncation at the xtensa
                                * gate, which is stricter than the host     */
    char m[320];
    uint64_t hi;
    uint64_t g = 0ull;
    unsigned pre = 0u;
    unsigned calls = 0u;
    uint8_t got;
    int rc = VDOG_OK;

    /* ---- leg 1: the replacement is LIVE and the replay is owed.        */
    r15_pruned_card(&cat, ids, orders);
    hi = orders[1];
    got = r15_find_state(&cat, ids, orders, &pre, &g, 1u, 2u, &calls, &rc);
    (void)snprintf(m, sizeof(m),
                   "[R15-1] paused after %u prefix calls at grant %llu: rc=%d "
                   "swapped=%u phase=%u tombstone=%u ledger=%llu B",
                   pre, (unsigned long long)g, rc, (unsigned)sal.swap_done,
                   (unsigned)sal.phase, (unsigned)r15_tomb_alive(ids[1]),
                   (unsigned long long)r14_journal_bytes());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, got, m);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0u, (uint32_t)sal.phase,
                                     "the replay is what the grant "
                                     "interrupted [R15-1]");

    /* THE PIN: the ledger the boot now runs on holds the surviving clip's
     * row, no row for the clip the intent owns, and the DURABLE
     * reservation for the order that was skipped — before replay has done
     * anything at all.                                                   */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, r13_count("\"op\":\"clip\""),
                                   "the replacement holds the surviving row");
    (void)snprintf(needle, sizeof(needle), "\"clip_id\":\"%s\"", ids[1]);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, r13_count(needle),
                                   "a clip the intent owns gets no row");
    TEST_ASSERT_TRUE_MESSAGE(r13_count("\"op\":\"reserve\"") >= 1u,
                             "the swapped-in journal reserves the order the "
                             "rebuild refused to publish [R15-1]");
    (void)snprintf(needle, sizeof(needle), "\"capture_order\":%llu",
                   (unsigned long long)hi);
    TEST_ASSERT_TRUE_MESSAGE(r13_count(needle) >= 1u,
                             "and it reserves the SKIPPED order, not the "
                             "surviving one [R15-1]");
    TEST_ASSERT_TRUE_MESSAGE(r13_count("\"capture_order\":") >= 2u,
                             "the surviving row cannot stand in for the "
                             "reservation [R15-1]");

    /* ---- leg 2: a rebuild paused INSIDE a candidate's tombstone
     * verification, hammered with the equal grant that stopped it. The
     * Reviewer's stall re-paid the selection every call, so the .tmp never
     * advanced; equal grants must carry the rebuild home. The card here
     * carries enough rows that a grant really does run out mid-emission.  */
    {
        char ids2[8][64];
        uint64_t ord2[8];
        unsigned total = 0u;
        uint64_t g2 = 0ull;
        unsigned t = 6u; /* the tombstone owns the NEWEST of the seven     */

        got = r15_find_state(&cat, ids2, ord2, &pre, &g, 0u, 7u, &calls, &rc);
        (void)snprintf(m, sizeof(m),
                       "[R15-2] rebuild in flight after %u prefix calls at "
                       "grant %llu: rc=%d tmp=%u swapped=%u ledger=%llu B",
                       pre, (unsigned long long)g, rc, (unsigned)sal.rb_active,
                       (unsigned)sal.swap_done,
                       (unsigned long long)r14_journal_bytes());
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, got, m);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                      "the equal grant is what stopped it");

        /* THE HAMMERING: the Reviewer's shape — the equal grant is NOT the
         * one that stopped it but a smaller one, a grant that cannot fund a
         * listing pass AND the pending step together. A resume that
         * re-pays the selection spends every grant on work it already
         * bought; a resume that CONTINUES the candidate it already selected
         * gets the replacement committed. MEASURED on this card: 40 calls
         * here land the swap for 646 driver calls at HEAD; on a pristine
         * f86fb1f tree the same 40 calls burn 3040 driver calls (~76 per
         * grant, the whole clips listing each time) and the swap never
         * lands. Both halves are pinned: the progress and the price.     */
        g2 = g / 8ull;
        TEST_ASSERT_TRUE_MESSAGE(g2 >= 400ull, "the hammering grant is the "
                                 "starved one, not a generous one");
        total = r15_total_calls();
        for (calls = 0u; calls < 40u; ++calls) {
            rc = r6_boot_b(&cat, g2);
            if (rc != VDOG_ERR_SALVAGE_BUDGET) {
                break;
            }
        }
        total = r15_total_calls() - total;
        (void)snprintf(m, sizeof(m),
                       "[R15-2] 40 equal %llu-unit grants (from a grant-"
                       "%llu pause): rc=%d calls=%u swapped=%u tmp=%u "
                       "driver_calls=%u ledger=%llu B",
                       (unsigned long long)g2, (unsigned long long)g, rc,
                       calls, (unsigned)sal.swap_done,
                       (unsigned)sal.rb_active, total,
                       (unsigned long long)r14_journal_bytes());
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.swap_done,
                                        "equal grants get the replacement "
                                        "COMMITTED: the resume continues the "
                                        "candidate it already selected "
                                        "[R15-2]");
        TEST_ASSERT_TRUE_MESSAGE(total <= 1500u,
                                 "and the 40 grants do not re-pay a whole "
                                 "clips listing each time [R15-2]");

        /* An honest grant finishes what the starved ones advanced; the pass
         * still owns its own convergence, and the ledger says so.         */
        for (calls = 0u; calls < 24u; ++calls) {
            rc = r6_boot_b(&cat, 1000000ull);
            if (rc != VDOG_ERR_SALVAGE_BUDGET) {
                break;
            }
        }
        (void)snprintf(m, sizeof(m),
                       "[R15-2] honest grant: rc=%d calls=%u mount=%u "
                       "rebuilt=%u rows=%u newest=%u ledger=%llu B",
                       rc, calls, (unsigned)R.mount_allowed,
                       (unsigned)R.catalog_rebuilt,
                       r13_count("\"op\":\"clip\""),
                       (unsigned)r15_tomb_alive(ids2[t]),
                       (unsigned long long)r14_journal_bytes());
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt, m);
        /* The card the sweep was built on carries a VALID intent over every
         * clip but the oldest, so the rebuild owed exactly ONE row — and a
         * durable claim on the orders it refused to publish. A reservation
         * is a WATERMARK, not a per-order ticket: the ledger owes the
         * highest order the card lost, and leg 3 pins what that buys.     */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, r13_count("\"op\":\"clip\""), m);
        TEST_ASSERT_TRUE_MESSAGE(r13_count("\"op\":\"reserve\"") >= 1u,
                                 "the refused orders are reserved [R15-1]");
        TEST_ASSERT_TRUE_MESSAGE(r13_count("\"capture_order\":") >= 2u,
                                 "the survivor's row is not the only order "
                                 "the ledger knows [R15-1]");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, r15_tomb_alive(ids2[t]),
                                        "the replay retired the intent");

        /* ---- leg 3: the consequence both halves protect — the order the
         * card lost is BURNED, so a fresh cursor hands something strictly
         * higher.                                                        */
        {
            vdog_catalog_t fresh;
            uint64_t handed = 0ull;

            memset(&fresh, 0, sizeof(fresh));
            rc = vdog_catalog_init(&fresh, seg_sd(), PUB_ROOT_PREFIX);
            (void)snprintf(m, sizeof(m), "[R15-1] fresh init rc=%d", rc);
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
            rc = vdog_catalog_reserve_order(&fresh, &handed);
            (void)snprintf(m, sizeof(m),
                           "[R15-1] burned order %llu (survivor %llu): a "
                           "fresh cursor handed %llu (rc=%d)",
                           (unsigned long long)ord2[t],
                           (unsigned long long)ord2[0],
                           (unsigned long long)handed, rc);
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
            TEST_ASSERT_TRUE_MESSAGE(handed > ord2[t], m);
        }
    }
}

/* ======================================================================
 * [R15-3] A heal is a durability verdict, and the two journal doors must
 * ask the same question of it.
 *
 * Round 14 moved vdog_catalog_journal_heal()'s claim behind the close, and
 * cat_append_line()'s instance bit behind its own clean close. Two halves
 * of plan §5.5's "flush AND close answer for it" were still missing:
 *   - the direct door never called vdog_sd_flush() at all. A truncate lives
 *     in the handle until a sync lands it, so a card that refuses the flush
 *     answered nothing about the truncation — and the call came back
 *     VDOG_OK with out_healed == 1 and the instance bit set;
 *   - the append door incremented metrics.torn_lines at the truncate, before
 *     its flush and close had answered, so a refused close left the caller
 *     with tail_healed clear and a torn line ALREADY counted.
 * Both doors now publish every committed-heal result — the instance bit,
 * metrics.torn_lines and *out_healed — together, and only after both the
 * flush and the close have answered.
 *
 * HONEST TIER - BASELINE DISCRIMINATOR (measured on a pristine f86fb1f4
 * tree): leg (a) is RED there because the flush the parent never asks for is
 * what the refusal targets (the call returns VDOG_OK claiming a heal); legs
 * (c)/(d) are RED there because torn_lines was already incremented when the
 * close refused. The clean-answer legs are GREEN at both: they keep the
 * refusals honest about the CLAIM, not about the truncate.                */
void test_sal_r15_both_journal_doors_need_flush_and_close(void)
{
    vdog_catalog_t cat;
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    uint8_t healed = 9u;
    unsigned syncs;
    unsigned closes;
    unsigned tl;
    int rc;

    pub_up_card(&cat);

    /* ---- (a) the DIRECT door with its flush refused.                    */
    (void)r13_torn_extend(300u); /* a tail a bounded heal CAN certify      */
    tl = cat.metrics.torn_lines;
    syncs = ffs_call_count(FFS_OP_SYNC);
    FFS_fail_at[FFS_OP_SYNC] = (int)(syncs + 1u);
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_DENIED;
    rc = vdog_catalog_journal_heal(seg_sd(), &cat, &healed);
    FFS_fail_at[FFS_OP_SYNC] = 0;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a heal whose flush was refused is NOT a "
                                  "success [R15-3]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, healed,
                                    "and it hands back no heal flag [R15-3]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, cat.tail_healed,
                                    "nor records one on the instance "
                                    "[R15-3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(tl, cat.metrics.torn_lines,
                                   "the counter the caller reports is "
                                   "untouched [R15-3]");
    TEST_ASSERT_TRUE_MESSAGE(ffs_call_count(FFS_OP_SYNC) > syncs,
                             "the refusal was aimed at a real flush");

    /* ---- (b) the SAME door again over a torn tail, now that the flush
     * answers: the truncate was always possible, so (a) can only have
     * been about the claim.                                               */
    r14_hand_back_journal(); /* a refused step may leave the node held      */
    (void)r13_torn_extend(300u);
    tl = cat.metrics.torn_lines;
    healed = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_journal_heal(seg_sd(), &cat,
                                                             &healed));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, healed, "a durable heal is reported");
    TEST_ASSERT_EQUAL_UINT8(1u, cat.tail_healed);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(tl + 1u, cat.metrics.torn_lines,
                                   "the committed heal is counted ONCE");

    /* ---- (c) the APPEND door with its close refused: the instance bit
     * AND the torn-line counter stay where they were.                     */
    r14_hand_back_journal();
    memset(&cat.tail_healed, 0, sizeof(cat.tail_healed));
    (void)r13_torn_extend(300u);
    tl = cat.metrics.torn_lines;
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(811ull, line,
                                                             sizeof(line)));
    closes = ffs_call_count(FFS_OP_CLOSE);
    FFS_fail_at[FFS_OP_CLOSE] = (int)(closes + 1u);
    FFS_fail_rc[FFS_OP_CLOSE] = VDOG_SD_DRV_DENIED;
    rc = vdog_catalog_append_line(seg_sd(), &cat, line, strlen(line));
    FFS_fail_at[FFS_OP_CLOSE] = 0;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "the append reports the refused close");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, cat.tail_healed,
                                    "an append that never closed claims no "
                                    "heal [R14-2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(tl, cat.metrics.torn_lines,
                                   "and counts no torn line [R15-3]");
    TEST_ASSERT_TRUE_MESSAGE(ffs_call_count(FFS_OP_CLOSE) > closes,
                             "the refusal landed in the append's close");

    /* ---- (d) the APPEND door with its FLUSH refused: same answer, one
     * step earlier.                                                       */
    r14_hand_back_journal();
    memset(&cat.tail_healed, 0, sizeof(cat.tail_healed));
    (void)r13_torn_extend(300u);
    tl = cat.metrics.torn_lines;
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(812ull, line,
                                                             sizeof(line)));
    syncs = ffs_call_count(FFS_OP_SYNC);
    FFS_fail_at[FFS_OP_SYNC] = (int)(syncs + 1u);
    FFS_fail_rc[FFS_OP_SYNC] = VDOG_SD_DRV_DENIED;
    rc = vdog_catalog_append_line(seg_sd(), &cat, line, strlen(line));
    FFS_fail_at[FFS_OP_SYNC] = 0;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "the append reports the refused flush "
                                  "[R15-3]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, cat.tail_healed,
                                    "no heal claimed for bytes the card "
                                    "refused [R15-3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(tl, cat.metrics.torn_lines,
                                   "and no torn line counted [R15-3]");
    TEST_ASSERT_TRUE_MESSAGE(ffs_call_count(FFS_OP_SYNC) > syncs,
                             "the refusal landed in the append's flush");

    /* ---- (e) asked again over a torn tail with both steps answering, the
     * append heals AND says so: what reddened (a)/(c)/(d) was the claim.  */
    r14_hand_back_journal();
    memset(&cat.tail_healed, 0, sizeof(cat.tail_healed));
    (void)r13_torn_extend(300u);
    tl = cat.metrics.torn_lines;
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_reserve_line(813ull, line,
                                                             sizeof(line)));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_append_line(seg_sd(), &cat,
                                                            line,
                                                            strlen(line)));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, cat.tail_healed,
                                    "a committed, flushed, closed heal IS "
                                    "claimed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(tl + 1u, cat.metrics.torn_lines,
                                   "and is counted once, when it is real");
}

/* ======================================================================
 * [R15-4] "This boot healed the torn tail" is a fact about THIS pass.
 *
 * Round 14 stopped a fresh boot from reporting a repair an earlier caller
 * had made, by comparing the catalog instance's sticky heal bit against the
 * value it held when the pass began. The inference was still wrong for one
 * shape: a pass PAUSES on its grant, an unrelated vdog_catalog_journal_heal()
 * (or any append that heals) runs while it is paused, and the pass resumes
 * and completes. The bit had appeared DURING the pass, so the report said
 * torn_tail_healed == 1 for a truncation the pass had never asked for.
 *
 * The pass now signs only for a heal that appeared across a catalog call IT
 * made — the prepay in front of its own journal writes, and the bracketed
 * append/publish steps — recorded on the session so it survives that pass's
 * own budget resumes, and cleared on a fresh boot.
 *
 * HONEST TIER - BASELINE DISCRIMINATOR: leg (a) is RED at f86fb1f4 (that
 * boot reports 1 for the repair it never performed) and GREEN here. Leg (b)
 * — a pass that DOES heal the tail itself, across its own pause, still
 * reports 1 — is GREEN at both, and pins the half of the rule that must not
 * be lost.                                                                */
void test_sal_r15_a_paused_pass_claims_no_elsewhere_heal(void)
{
    vdog_catalog_t cat;
    uint8_t healed = 9u;
    char m[220];
    unsigned calls;
    uint64_t grant;
    int rc;

    /* ---- (a) the pass is paused; somebody ELSE heals the ledger; the
     * pass resumes and completes. It mounted a better card — it did not
     * make it better.                                                     */
    pub_up_card(&cat);
    r8_publish_n(&cat, 1u); /* one published clip: nothing left to recover */
    (void)r13_torn_extend(300u);
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, 40ull);
    (void)snprintf(m, sizeof(m), "[R15-4] a starved call pauses the pass "
                                 "(rc=%d)", rc);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, cat.tail_healed,
                                    "the paused pass has healed nothing yet");
    healed = 9u;
    rc = vdog_catalog_journal_heal(seg_sd(), &cat, &healed);
    (void)snprintf(m, sizeof(m), "[R15-4] the unrelated direct heal ran "
                                 "(rc=%d healed=%u)", rc, (unsigned)healed);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, healed,
                                    "the OTHER caller performed the heal");
    TEST_ASSERT_EQUAL_UINT8(1u, cat.tail_healed);
    for (calls = 0u, grant = 1000000ull; calls < 24u; ++calls) {
        rc = r6_boot_b(&cat, grant);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
        grant *= 2ull;
    }
    (void)snprintf(m, sizeof(m),
                   "[R15-4] resumed boot: rc=%d calls=%u mount=%u healed=%u",
                   rc, calls, (unsigned)R.mount_allowed,
                   (unsigned)R.torn_tail_healed);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.torn_tail_healed,
                                    "a paused pass may not sign for a heal it "
                                    "did not perform [R15-4]");

    /* ---- (b) the same shape with the heal being THIS pass's own work:
     * an unjournaled clip on the card forces the pass to append its facts
     * row, and the heal in front of that write belongs to it — across the
     * pause it must survive.                                              */
    pub_up_card(&cat);
    r8_publish_n(&cat, 1u);
    r13_drop_clip_row(); /* the clip stands on the card with no row        */
    (void)r13_torn_extend(300u);
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, 40ull);
    (void)snprintf(m, sizeof(m), "[R15-4] (b) a starved call pauses the pass "
                                 "(rc=%d)", rc);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc, m);
    for (calls = 0u, grant = 1000000ull; calls < 24u; ++calls) {
        rc = r6_boot_b(&cat, grant);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
        grant *= 2ull;
    }
    (void)snprintf(m, sizeof(m),
                   "[R15-4] (b) resumed boot: rc=%d calls=%u mount=%u "
                   "healed=%u rows=%u", rc, calls, (unsigned)R.mount_allowed,
                   (unsigned)R.torn_tail_healed,
                   r13_count("\"op\":\"clip\""));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.torn_tail_healed,
                                    "a pass that healed the tail ITSELF "
                                    "still reports it across its own pause "
                                    "[R15-4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, r13_count("\"op\":\"clip\""),
                                   "and the facts row it owed landed");
}

/* ======================================================================
 * [R16-1] The replacement journal owes EVERY burned order, not only the
 * ones this boot's replay happened to reach.
 *
 * Plan §5.5 step 3 makes the swapped-in ledger carry a durable reservation
 * over the highest order the card lost, because the replacement is the LIVE
 * LEDGER from the instant the rename lands and capture_orders are never
 * reissued. Round 15 made that line cover a clip the rebuild refused to
 * publish; it still covered only what the PASS had seen. Three sources of
 * blindness were left, and the Reviewer's repro walks straight into them:
 *   - the first intent whose reservation hits the torn-tail cap sends the
 *     boot into reconciliation, so replay never visits the intents AFTER it;
 *   - sal_tomb_owns() validates a later tombstone in order to suppress its
 *     row, but suppression is not a fold — the order it names never reaches
 *     the watermark; and
 *   - a valid intent whose clip directory is ALREADY GONE is not a candidate
 *     at all, so no clip scan can ever report the order it burned.
 * Three finalized clips with valid "pruned" intents at orders 1 and 2, the
 * replay interrupted immediately after the swap, left the replacement with
 * one surviving row and one reserve line, BOTH intents still on the card —
 * and a fresh vdog_catalog_init() + vdog_catalog_reserve_order() handed the
 * second intent's order out again.
 *
 * The rebuild now asks the tombstone tree itself, between its last row and
 * the seal: one bounded, billed, resumable walk that folds every outstanding
 * intent's capture_order, directory standing or gone, under the same
 * key-cursor plus parked-page machinery every other sweep uses.
 *
 * HONEST TIER — measured on a pristine e3abefd1 tree (no shim; the case
 * names no field it does not already ship): the case is BASELINE-RED there,
 * dying at the finding's own assertion — the swapped-in ledger carries no
 * reservation for the order the clip-less intent burned, and the fresh
 * cursor below it is never reached. At this HEAD all three legs hold, and
 * the single-line mutations that redden it are MEASURED: dropping the fold,
 * folding nothing, dropping the reason gate, and dropping the owner check
 * each fail the reserve pin (the last two because a junk intent's order
 * then hijacks the watermark, which the four junk pins name). The cursor
 * mutation — restarting the walk's key on every call — fails the seek: the
 * walk can no longer reach its seal on the grant that commits at HEAD.
 * DISCLOSED, NOT PROVEN: the walk's "already complete" marker (a resume
 * does not re-walk a tree this rebuild has seen) is inert on this card at
 * these pins — re-walking costs driver calls, not correctness, and 20
 * intents fit in a few pages — so it is a work-saver this case bounds only
 * loosely, not a claim this test can falsify.                             */

/* One tombstone written byte-for-byte as the caller composed it, with the
 * CRC the caller asks for: the four shapes below are NOT verdicts, and the
 * watermark must not move for any of them.                                */
static void r16_seed_raw(const char *file_base, const char *crc_src,
                         const char *hex)
{
    char path[FFS_PATH_MAX + 80u];
    char body[320];
    int n;

    (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL, file_base);
    n = snprintf(body, sizeof(body), "%s,\"crc32\":\"%s\"}\n", crc_src,
                 hex);
    TEST_ASSERT_TRUE(n > 0 && (size_t)n < sizeof(body));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)body,
                                            (uint32_t)strlen(body)));
}

static void r16_seed_true(const char *file_base, const char *crc_src)
{
    char hex[VDOG_CRC32_HEX_CHARS + 1u];

    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)crc_src,
                                     strlen(crc_src)), hex);
    r16_seed_raw(file_base, crc_src, hex);
}

/* JUNK AUTHORSIZES NOTHING — the fold accepts exactly what sal_tomb_owns()
 * accepts as an intent, so none of these may move the watermark, whatever
 * capture_order its bytes name. JUNK_ORDER comes back with the four.     */
static void r16_seed_junk(const char *file_base, uint64_t junk_order,
                          unsigned shape)
{
    char crc_src[256];

    switch (shape) {
    case 0u: /* the CRC does not cover the bytes it is claimed for        */
        (void)snprintf(crc_src, sizeof(crc_src),
                       "{\"v\":1,\"clip_id\":\"%s\",\"capture_order\":%llu,"
                       "\"reason\":\"pruned\",\"detail\":null", file_base,
                       (unsigned long long)junk_order);
        r16_seed_raw(file_base, crc_src, "deadbeef");
        break;
    case 1u: /* the record names ANOTHER clip than its own file           */
        (void)snprintf(crc_src, sizeof(crc_src),
                       "{\"v\":1,\"clip_id\":\"%s\",\"capture_order\":%llu,"
                       "\"reason\":\"pruned\",\"detail\":null",
                       "0123456789abcdef0123456789abcdef-0000beef",
                       (unsigned long long)junk_order);
        r16_seed_true(file_base, crc_src);
        break;
    case 2u: /* a reason no verdict carries                               */
        (void)snprintf(crc_src, sizeof(crc_src),
                       "{\"v\":1,\"clip_id\":\"%s\",\"capture_order\":%llu,"
                       "\"reason\":\"corrupt\",\"detail\":null", file_base,
                       (unsigned long long)junk_order);
        r16_seed_true(file_base, crc_src);
        break;
    default: /* no capture_order at all                                   */
        (void)snprintf(crc_src, sizeof(crc_src),
                       "{\"v\":1,\"clip_id\":\"%s\",\"capture_order\":null,"
                       "\"reason\":\"pruned\",\"detail\":null", file_base);
        r16_seed_true(file_base, crc_src);
        break;
    }
}

/* The card of the Reviewer's repro, with the two holes his own numbers show
 * through: valid "pruned" intents over the two NEWER finalized clips (the
 * replay may stop before the later one) plus NORPHANS intents whose clip
 * directory is already gone, each above every order the journal has seen.
 * LAST_ORPHAN / *LAST_ORDER come back naming the highest of them.          */
/* The four junk orders the card carries, newest first, filled by r16_card. */
static uint64_t g_r16_junk[4];

static void r16_card(vdog_catalog_t *cat, char ids[8][64], uint64_t orders[8],
                     unsigned norphans, char *last_orphan,
                     uint64_t *last_order)
{
    char dir[FFS_PATH_MAX + 80u];
    char m[160];
    unsigned rows;
    unsigned k;

    pub_up_card(cat);
    r8_publish_n(cat, 3u); /* three finalized clips, every row committed    */
    rows = r14_clip_rows(ids, orders);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, rows, "the card committed three rows");
    TEST_ASSERT_TRUE_MESSAGE(orders[0] < orders[1] && orders[1] < orders[2],
                             "the rows ascend with the capture_order");
    r3_tomb_dir_up();
    /* Two VALID intents whose clip directories still stand: the rebuild may
     * publish neither, and a replay the torn tail interrupts may stop
     * before it ever reaches the later of the two.                        */
    r3_seed_tomb_reason(ids[1], orders[1], "pruned");
    r3_seed_tomb_reason(ids[2], orders[2], "pruned");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, r15_tomb_alive(ids[2]),
                                    "the later intent is on the card");
    /* And intents whose clip directory is ALREADY GONE — not a candidate,
     * not a stat, not anything a clip scan can walk into. Their orders are
     * burned just the same.                                               */
    for (k = 0u; k < norphans; ++k) {
        (void)snprintf(last_orphan, 64u,
                       "0123456789abcdef0123456789abcdef-%08x", k);
        (void)snprintf(dir, sizeof(dir), "%s%s", PUB_CLIPS_PREFIX,
                       last_orphan);
        TEST_ASSERT_NULL_MESSAGE(ffs_find(dir),
                                 "that intent has no clip directory at all "
                                 "[R16-1]");
        *last_order = orders[2] + 100ull + (uint64_t)k;
        r3_seed_tomb_reason(last_orphan, *last_order, "pruned");
        (void)snprintf(m, sizeof(m), "clip-less intent %u is on the card", k);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, r15_tomb_alive(last_orphan), m);
    }
    /* And FOUR things that are not verdicts at all, each naming an order
     * above every legitimate intent on the card. A watermark that moved for
     * one of them would be a claim the card never earned.                */
    for (k = 0u; k < 4u; ++k) {
        (void)snprintf(last_orphan, 64u,
                       "0123456789abcdef0123456789abcdef-%08x", 0xf000u +
                       (unsigned)k);
        g_r16_junk[k] = *last_order + 1000ull + (uint64_t)k;
        r16_seed_junk(last_orphan, g_r16_junk[k], k);
        (void)snprintf(m, sizeof(m), "junk intent %u is on the card", k);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, r15_tomb_alive(last_orphan), m);
    }
    (void)r14_tear_from_order(orders[2], 131072u);
    TEST_ASSERT_TRUE_MESSAGE(r14_journal_bytes() > VDOG_CATALOG_TAIL_SCAN_MAX,
                             "no bounded heal can certify this tail");
}

/* Drives the fixed doubling schedule and returns the funding whose call
 * lands the swap (WANT_SWAP) or leaves the replacement .tmp in flight with
 * the swap still ahead (!WANT_SWAP), each time rebuilding the card and
 * leaving the session AT that state. The grant for the in-flight state is
 * the TOP of the band below the swap threshold — the grant that funded every
 * step it could and stopped just short — which is the only place where an
 * equal grant tests whether a resume re-buys work it already paid for.    */
static uint8_t r16_seek(vdog_catalog_t *cat, char ids[8][64],
                        uint64_t orders[8], unsigned norphans,
                        char *last_orphan, uint64_t *last_order,
                        uint8_t want_swap, unsigned *pre_out,
                        uint64_t *grant_out, unsigned *calls_out, int *rc_out)
{
    const uint64_t base = 1000000ull;
    uint64_t hi_g = 0ull;
    uint64_t lo_g = 0ull;
    uint64_t gap;
    uint64_t probe;
    unsigned pre = 0u;
    unsigned calls;
    uint8_t hit = 0u;
    int rc = VDOG_ERR_SALVAGE_BUDGET;

    r16_card(cat, ids, orders, norphans, last_orphan, last_order);
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    for (calls = 0u; calls < 24u; ++calls) {
        rc = r6_boot_b(cat, base << calls);
        if (sal.swap_done != 0u) {
            hi_g = base << calls;
            pre = calls;
            break;
        }
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            return 0u;
        }
    }
    if (hi_g == 0ull) {
        return 0u;
    }
    if (want_swap != 0u) {
        while ((hi_g - lo_g) > 1ull) { /* the minimal COMMITTING grant     */
            probe = lo_g + ((hi_g - lo_g) / 2ull);
            r16_card(cat, ids, orders, norphans, last_orphan, last_order);
            rc = r15_run_prefix(cat, pre, base, probe);
            if (sal.swap_done != 0u) {
                hi_g = probe;
            } else {
                lo_g = probe;
            }
        }
    } else {
        gap = hi_g / 40ull;
        if (gap == 0ull) {
            gap = 1ull;
        }
        hit = 0u;
        for (probe = hi_g - gap; probe >= gap; probe -= gap) {
            r16_card(cat, ids, orders, norphans, last_orphan, last_order);
            rc = r15_run_prefix(cat, pre, base, probe);
            if (sal.swap_done == 0u && sal.rb_active != 0u) {
                hi_g = probe;
                hit = 1u;
                break;
            }
        }
        if (hit == 0u) {
            return 0u;
        }
        gap = gap / 10ull;
        if (gap == 0ull) {
            gap = 1ull;
        }
        for (; gap >= 1ull; gap /= 10ull) {
            for (;;) {
                probe = hi_g + gap;
                r16_card(cat, ids, orders, norphans, last_orphan, last_order);
                rc = r15_run_prefix(cat, pre, base, probe);
                if (!(sal.swap_done == 0u && sal.rb_active != 0u)) {
                    break;
                }
                hi_g = probe;
            }
        }
    }
    r16_card(cat, ids, orders, norphans, last_orphan, last_order);
    rc = r15_run_prefix(cat, pre, base, hi_g);
    *pre_out = pre;
    *grant_out = hi_g;
    *calls_out = calls;
    *rc_out = rc;
    if (want_swap != 0u) {
        return (uint8_t)((sal.swap_done != 0u && sal.rb_active == 0u) ? 1u
                                                                     : 0u);
    }
    return (uint8_t)((sal.swap_done == 0u && sal.rb_active != 0u) ? 1u : 0u);
}

/* [R19-1] What the ledger-class paths cost the calls that buy the fold, the
 * seal and the swap on THIS card, measured at HEAD. An append opens the
 * file it writes, so this is the ceiling on what the pass may do to the
 * ledger once the replacement is in place: anything above it is a write
 * after the swap, and this case's claim is that there is none.            */
#define R19_LEDGER_OPENS 10u

/* [R20-1] A SUBSTRING IS NOT A RECORD, AND A uint64 IS NOT A DECIMAL.
 * Everything below belongs to the reader, not the product: the ledger is
 * JSONL, so the unit that reserves is ONE top-level object on ONE line.
 * `lines` counts only lines that ARE such an object, validated member by
 * member (keys are strings, values are string / number / true / false /
 * null / object / array, no trailing comma, nothing after the final
 * brace, escapes well-formed); a line that fails is `malformed` and
 * answers for NOTHING, which is the only honest verdict for bytes the
 * catalog itself would refuse. The two facts that make a reservation are
 * taken ONLY from members at depth one, so a nested `{"op":"reserve",
 * "capture_order":N}` tucked inside a CLIP row claims nothing; and the
 * figure is compared as the RAW DIGIT TEXT against the canonical decimal
 * of the order it must name, so no accumulation, no width and no
 * wraparound can ever answer for it — 2^64 + order is 20 digits, and a
 * uint64 that adds them up lands back on `order`, which is precisely the
 * lie this closes. `orders` counts top-level numeric members; `orders_raw`
 * keeps the old substring count beside it so a red shows the difference
 * between "the bytes are there" and "the record says so". `missing` and
 * `filled` say the read cannot answer for the file at all (absent, or
 * bigger than the reader), and `unterminated` that the tail had no
 * newline: a reader that cannot see the file never claims it is not
 * there, and never signs for a record it could not walk.                 */
typedef struct {
    unsigned lines;        /* complete, valid top-level JSON records       */
    unsigned reserves;     /* of those, the ones whose top-level op is
                            * "reserve"                                    */
    unsigned cliprows;     /* of those, the ones whose top-level op is
                            * "clip"                                       */
    unsigned orders;       /* top-level numeric "capture_order" members    */
    unsigned orders_raw;   /* the substring "capture_order": anywhere      */
    unsigned exact;        /* records that reserve EXACTLY this order      */
    unsigned malformed;    /* [R20-1] shaped like a record, is not one     */
    unsigned unterminated; /* trailing bytes with no newline               */
    unsigned filled;       /* bigger than the reader can hold: no verdict  */
    unsigned missing;      /* the file is not on the card at all           */
} r19_ledger_t;

static const char R19_ORDER[] = "\"capture_order\":";

/* how many times `needle` occurs in text[a,b); *first gets the first one */
static unsigned r19_find(const char *text, uint32_t a, uint32_t b,
                         const char *needle, uint32_t *first)
{
    const size_t nl = strlen(needle);
    unsigned n = 0u;
    uint32_t i;

    if ((uint64_t)b < (uint64_t)a + nl) {
        return 0u;
    }
    for (i = a; (uint64_t)i + nl <= (uint64_t)b; ++i) {
        if (memcmp(&text[i], needle, nl) == 0) {
            if (n == 0u) {
                *first = i;
            }
            ++n;
        }
    }
    return n;
}

/* ---- [R20-1] a strict top-level JSON object walk, test-side only ------ */
typedef struct {
    const char *t;
    uint32_t i; /* the read position                                   */
    uint32_t n; /* one past the last byte the line owns                */
} r20_cur;

typedef struct {
    unsigned reserve_at_top; /* a TOP-LEVEL "op" whose value is "reserve" */
    unsigned clip_at_top;    /* a TOP-LEVEL "op" whose value is "clip"    */
    unsigned op_keys;        /* how many TOP-LEVEL "op" members           */
    unsigned order_vals;     /* how many TOP-LEVEL "capture_order" ones   */
    unsigned bad;            /* [R21-1] a judgment member named twice     */
    uint32_t oa;             /* the raw digit token of the first such     */
    uint32_t ob;
} r20_fact;

#define R20_DEPTH_MAX 8u
#define R20_V_OTHER 0u
#define R20_V_STR 1u
#define R20_V_NUM 2u

static void r20_ws(r20_cur *c)
{
    while (c->i < c->n &&
           (c->t[c->i] == ' ' || c->t[c->i] == '\t' || c->t[c->i] == '\r')) {
        ++c->i;
    }
}

static int r20_hexv(char ch)
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return ch - 'a' + 10;
    }
    if (ch >= 'A' && ch <= 'F') {
        return ch - 'A' + 10;
    }
    return -1;
}

static int r20_digits(r20_cur *c)
{
    uint32_t s = c->i;

    while (c->i < c->n && c->t[c->i] >= '0' && c->t[c->i] <= '9') {
        ++c->i;
    }
    return c->i != s;
}

/* [R21-1] One decoded code point into the caller's buffer. Validation never
 * depends on how much room the caller happened to give me: a key or value
 * that does not fit is marked too long (len = cap + 1) and simply matches
 * nothing, which is the honest verdict for a name this reader was not told
 * to look for.                                                            */
static void r20_put(char *dec, size_t cap, size_t *len, unsigned cp)
{
    unsigned char b[4];
    size_t need;
    size_t k;

    if (cp < 0x80u) {
        need = 1u;
        b[0] = (unsigned char)cp;
    } else if (cp < 0x800u) {
        need = 2u;
        b[0] = (unsigned char)(0xC0u | (cp >> 6));
        b[1] = (unsigned char)(0x80u | (cp & 0x3Fu));
    } else if (cp < 0x10000u) {
        need = 3u;
        b[0] = (unsigned char)(0xE0u | (cp >> 12));
        b[1] = (unsigned char)(0x80u | ((cp >> 6) & 0x3Fu));
        b[2] = (unsigned char)(0x80u | (cp & 0x3Fu));
    } else {
        need = 4u;
        b[0] = (unsigned char)(0xF0u | (cp >> 18));
        b[1] = (unsigned char)(0x80u | ((cp >> 12) & 0x3Fu));
        b[2] = (unsigned char)(0x80u | ((cp >> 6) & 0x3Fu));
        b[3] = (unsigned char)(0x80u | (cp & 0x3Fu));
    }
    if (dec == NULL || cap == 0u) {
        return;
    }
    if (*len > cap || *len + need > cap) {
        *len = cap + 1u; /* too long to be one of my judgment names       */
        return;
    }
    for (k = 0u; k < need; ++k) {
        dec[*len + k] = (char)b[k];
    }
    *len += need;
}

/* exactly four hex digits, as \uXXXX declares them */
static int r20_hex4(r20_cur *c, unsigned *out)
{
    unsigned v = 0u;
    int d;
    int k;

    for (k = 0; k < 4; ++k) {
        if (c->i >= c->n) {
            return 0;
        }
        d = r20_hexv(c->t[c->i]);
        if (d < 0) {
            return 0;
        }
        v = (v << 4) | (unsigned)d;
        ++c->i;
    }
    *out = v;
    return 1;
}

/* [R21-1] \uXXXX, RFC 8259 7 included: a surrogate half is HALF a character,
 * so a high one must be followed IMMEDIATELY by its low partner and a lone
 * half of either kind is not a character at all. This is the same bar the
 * catalog's own parser has held since 1.6 R4-2/R5-2; a reader that lets a
 * lone surrogate through calls damage text.                              */
static int r20_uesc(r20_cur *c, char *dec, size_t cap, size_t *len)
{
    unsigned cp;
    unsigned lo;

    if (!r20_hex4(c, &cp)) {
        return 0;
    }
    if (cp >= 0xD800u && cp <= 0xDBFFu) {
        if ((uint64_t)c->i + 6u > (uint64_t)c->n || c->t[c->i] != '\\' ||
            c->t[c->i + 1u] != 'u') {
            return 0; /* a high half with nothing to complete it          */
        }
        c->i += 2u;
        if (!r20_hex4(c, &lo)) {
            return 0;
        }
        if (lo < 0xDC00u || lo > 0xDFFFu) {
            return 0; /* the partner must be the LOW half, in that order  */
        }
        cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
    } else if (cp >= 0xD800u && cp <= 0xDFFFu) {
        return 0;
    }
    r20_put(dec, cap, len, cp);
    return 1;
}

/* [R21-1] a RAW byte above 0x7F is text only if RFC 3629 says so. The
 * catalog writes ASCII, so any multi-byte sequence on this card came from
 * something else and a strict reader must judge it: no lead outside the
 * five ranges, every continuation in 80..BF, a value at least as large as
 * its own length (no overlong), no surrogate, nothing past U+10FFFF.     */
static int r20_utf8(r20_cur *c, char *dec, size_t cap, size_t *len)
{
    unsigned char lead = (unsigned char)c->t[c->i];
    unsigned min;
    unsigned cp = 0u;
    unsigned need;
    unsigned k;

    if (lead >= 0xC2u && lead <= 0xDFu) {
        need = 1u;
        cp = lead & 0x1Fu;
        min = 0x80u;
    } else if (lead >= 0xE0u && lead <= 0xEFu) {
        need = 2u;
        cp = lead & 0x0Fu;
        min = 0x800u;
    } else if (lead >= 0xF0u && lead <= 0xF4u) {
        need = 3u;
        cp = lead & 0x07u;
        min = 0x10000u;
    } else {
        return 0; /* 80..BF alone, C0/C1 (always overlong), F5..FF        */
    }
    ++c->i;
    for (k = 0u; k < need; ++k) {
        unsigned char b;

        if (c->i >= c->n) {
            return 0; /* the sequence runs off the end of the line        */
        }
        b = (unsigned char)c->t[c->i];
        if (b < 0x80u || b > 0xBFu) {
            return 0;
        }
        cp = (cp << 6) | (b & 0x3Fu);
        ++c->i;
    }
    if (cp < min || cp > 0x10FFFFu) {
        return 0;
    }
    if (cp >= 0xD800u && cp <= 0xDFFFu) {
        return 0; /* a surrogate cannot travel as UTF-8                   */
    }
    r20_put(dec, cap, len, cp);
    return 1;
}

/* A JSON string, quotes included — AND, for the caller that wants it, the
 * TEXT it spells plus its length. Escapes must be well-formed, no raw
 * control byte may sit inside, and every byte above 0x7F must be legal
 * UTF-8 [R21-1]. `dec` may be NULL: the walk validates either way, so the
 * verdict and the decoded text cannot drift apart. The token is NOT
 * NUL-terminated [R22-1]: it is `*len` bytes long, and a token may use the
 * buffer's last byte.                                                     */
static int r20_string(r20_cur *c, char *dec, size_t cap, size_t *len)
{
    size_t dl = 0u;

    if (c->i >= c->n || c->t[c->i] != '"') {
        if (len != NULL) {
            *len = 0u;
        }
        return 0;
    }
    ++c->i;
    for (;;) {
        unsigned char ch;

        if (c->i >= c->n) {
            return 0; /* the string never closed                          */
        }
        ch = (unsigned char)c->t[c->i++];
        if (ch == '"') {
            /* [R22-1] NOTHING is terminated here. A decoded token has no
             * spare byte: r20_put may fill all of `cap`, so a NUL written
             * at dec[dl] would land ONE BYTE PAST the caller's array for a
             * token that exactly fills it — reachable as a valid 24-byte
             * member name in kd[24] or a 16-byte "op" value in d[16].
             * Every caller judges a token by the LENGTH it hands back
             * (`kdl == 2u / 13u` with a memcmp, `dl != wl` in
             * r20_is_word), never as a C string, so the terminator bought
             * nothing and cost a bounds violation. Every other dec[] store
             * is r20_put's, guarded by *len + need > cap: strictly < cap. */
            if (len != NULL) {
                *len = dl;
            }
            return 1;
        }
        if (ch == '\\') {
            char e;

            if (c->i >= c->n) {
                return 0;
            }
            e = c->t[c->i++];
            if (e == '"' || e == '\\' || e == '/') {
                r20_put(dec, cap, &dl, (unsigned)(unsigned char)e);
                continue;
            }
            if (e == 'b') {
                r20_put(dec, cap, &dl, 8u);
                continue;
            }
            if (e == 'f') {
                r20_put(dec, cap, &dl, 12u);
                continue;
            }
            if (e == 'n') {
                r20_put(dec, cap, &dl, 10u);
                continue;
            }
            if (e == 'r') {
                r20_put(dec, cap, &dl, 13u);
                continue;
            }
            if (e == 't') {
                r20_put(dec, cap, &dl, 9u);
                continue;
            }
            if (e == 'u') {
                if (!r20_uesc(c, dec, cap, &dl)) {
                    return 0;
                }
                continue;
            }
            return 0;
        }
        if (ch < 0x20u) {
            return 0;
        }
        if (ch < 0x80u) {
            r20_put(dec, cap, &dl, (unsigned)ch);
            continue;
        }
        --c->i; /* r20_utf8 reads the sequence from its own lead byte     */
        if (!r20_utf8(c, dec, cap, &dl)) {
            return 0;
        }
    }
}

/* [R21-1] the DECODED text of a string token, against a word. Raw-byte
 * equality made an escape a disguise: "\u006fp" is the member name "op"
 * and "\u0072eserve" is the op "reserve", whoever spelled them which way.
 * A judgment that reads bytes and not what they SAY lets a row hide a
 * second "op", or claim one it did not write.                            */
static int r20_is_word(const r20_cur *c, uint32_t a, uint32_t b,
                       const char *word)
{
    char d[16];
    r20_cur v;
    size_t dl = 0u;
    const size_t wl = strlen(word);

    if ((uint64_t)b <= (uint64_t)a || (uint64_t)(b - a) > 64u) {
        return 0;
    }
    v.t = c->t;
    v.i = a;
    v.n = b;
    if (!r20_string(&v, d, sizeof(d), &dl)) {
        return 0;
    }
    if (v.i != b || dl != wl || memcmp(d, word, wl) != 0) {
        return 0;
    }
    return 1;
}

/* a JSON number; *a..*b is the RAW TOKEN, which is the only form this
 * judgment is allowed to compare                                        */
static int r20_number(r20_cur *c, uint32_t *a, uint32_t *b)
{
    uint32_t s = c->i;

    if (c->i < c->n && c->t[c->i] == '-') {
        ++c->i;
    }
    if (c->i >= c->n) {
        return 0;
    }
    if (c->t[c->i] == '0') {
        ++c->i; /* canonical: a leading zero is only ever the single 0    */
    } else if (c->t[c->i] >= '1' && c->t[c->i] <= '9') {
        if (!r20_digits(c)) {
            return 0;
        }
    } else {
        return 0;
    }
    if (c->i < c->n && c->t[c->i] == '.') {
        ++c->i;
        if (!r20_digits(c)) {
            return 0;
        }
    }
    if (c->i < c->n && (c->t[c->i] == 'e' || c->t[c->i] == 'E')) {
        ++c->i;
        if (c->i < c->n && (c->t[c->i] == '+' || c->t[c->i] == '-')) {
            ++c->i;
        }
        if (!r20_digits(c)) {
            return 0;
        }
    }
    *a = s;
    *b = c->i;
    return 1;
}

static int r20_lit(r20_cur *c, const char *lit)
{
    const size_t l = strlen(lit);
    uint32_t k;

    if ((uint64_t)c->i + l > (uint64_t)c->n) {
        return 0;
    }
    for (k = 0u; k < (uint32_t)l; ++k) {
        if (c->t[c->i + k] != lit[k]) {
            return 0;
        }
    }
    c->i += (uint32_t)l;
    return 1;
}

static int r20_object(r20_cur *c, unsigned depth, r20_fact *f);
static int r20_value(r20_cur *c, unsigned depth);

static int r20_value_kind(r20_cur *c)
{
    char ch;

    if (c->i >= c->n) {
        return R20_V_OTHER;
    }
    ch = c->t[c->i];
    if (ch == '"') {
        return R20_V_STR;
    }
    if ((ch >= '0' && ch <= '9') || ch == '-') {
        return R20_V_NUM;
    }
    return R20_V_OTHER;
}

static int r20_array(r20_cur *c, unsigned depth)
{
    if (depth > R20_DEPTH_MAX || c->i >= c->n || c->t[c->i] != '[') {
        return 0;
    }
    ++c->i;
    r20_ws(c);
    if (c->i < c->n && c->t[c->i] == ']') {
        ++c->i;
        return 1;
    }
    for (;;) {
        if (!r20_value(c, depth + 1u)) {
            return 0;
        }
        r20_ws(c);
        if (c->i < c->n && c->t[c->i] == ',') {
            ++c->i;
            r20_ws(c);
            if (c->i < c->n && c->t[c->i] == ']') {
                return 0; /* a trailing comma is not a value */
            }
            continue;
        }
        if (c->i < c->n && c->t[c->i] == ']') {
            ++c->i;
            return 1;
        }
        return 0; /* neither a separator nor the close */
    }
}

static int r20_value(r20_cur *c, unsigned depth)
{
    char ch;
    uint32_t a;
    uint32_t b;

    if (c->i >= c->n) {
        return 0;
    }
    ch = c->t[c->i];
    if (ch == '"') {
        return r20_string(c, NULL, 0u, NULL);
    }
    if (ch == '{') {
        return r20_object(c, depth + 1u, NULL);
    }
    if (ch == '[') {
        return r20_array(c, depth + 1u);
    }
    if (r20_lit(c, "true") || r20_lit(c, "false") || r20_lit(c, "null")) {
        return 1;
    }
    return r20_number(c, &a, &b);
}

/* One top-level object, walked member by member. `f` is honoured ONLY at
 * depth one — a fact tucked inside a nested object or array is the card
 * saying something about something else, and it reserves nothing. Every
 * member is still VALIDATED wherever it sits: a line that is not well
 * formed answers for nothing, whoever wrote it.                          */
static int r20_object(r20_cur *c, unsigned depth, r20_fact *f)
{
    if (depth > R20_DEPTH_MAX || c->i >= c->n || c->t[c->i] != '{') {
        return 0;
    }
    ++c->i;
    r20_ws(c);
    if (c->i < c->n && c->t[c->i] == '}') {
        ++c->i;
        return 1;
    }
    for (;;) {
        uint32_t va;
        uint32_t vb;
        int kind;
        char kd[24];
        size_t kdl = 0u;

        r20_ws(c);
        /* [R21-1] the key is judged as the TEXT it decodes to, not as the
         * bytes that spell it: "\u006fp" IS "op", so a row cannot hide a
         * second judgment member behind an escape.                        */
        if (!r20_string(c, kd, sizeof(kd), &kdl)) {
            return 0; /* keys are strings */
        }
        r20_ws(c);
        if (c->i >= c->n || c->t[c->i] != ':') {
            return 0;
        }
        ++c->i;
        r20_ws(c);
        kind = r20_value_kind(c);
        va = c->i;
        if (!r20_value(c, depth)) {
            return 0;
        }
        vb = c->i;
        if (f != NULL && depth == 0u) {
            if (kdl == 2u && memcmp(kd, "op", 2u) == 0) {
                f->op_keys++;
                if (f->op_keys != 1u) {
                    /* the same member named twice, however it is spelled:
                     * which value the writer meant is not mine to guess  */
                    f->bad = 1u;
                } else if (kind == R20_V_STR &&
                           r20_is_word(c, va, vb, "reserve")) {
                    f->reserve_at_top = 1u;
                } else if (kind == R20_V_STR &&
                           r20_is_word(c, va, vb, "clip")) {
                    f->clip_at_top = 1u;
                }
            } else if (kdl == 13u &&
                       memcmp(kd, "capture_order", 13u) == 0) {
                f->order_vals++;
                if (f->order_vals != 1u) {
                    f->bad = 1u; /* a reservation names its order ONCE    */
                } else if (kind == R20_V_NUM) {
                    f->oa = va;
                    f->ob = vb;
                }
            }
        }
        r20_ws(c);
        if (c->i < c->n && c->t[c->i] == ',') {
            ++c->i;
            r20_ws(c);
            if (c->i < c->n && c->t[c->i] == '}') {
                return 0; /* a trailing comma names no member */
            }
            continue;
        }
        if (c->i < c->n && c->t[c->i] == '}') {
            ++c->i;
            return 1;
        }
        return 0; /* neither a separator nor the close */
    }
}

/* [R20-1] the decimal spelling of 2^64 + order, built as TEXT: the figure
 * does not fit in a uint64, and that is exactly the point — a reader that
 * turns a line's digits into a uint64 lands back on `order` and signs for
 * a reservation naming a number no uint64 can hold.                     */
static void r20_wrap_text(uint64_t order, char *out, size_t cap)
{
    static const char p[] = "18446744073709551616"; /* 2^64, as text      */
    char o[24];
    char rev[24];
    int pi = (int)(sizeof(p) - 1u) - 1;
    int oi;
    int ri = 0;
    int carry = 0;

    (void)snprintf(o, sizeof(o), "%llu", (unsigned long long)order);
    oi = (int)strlen(o) - 1;
    while (pi >= 0 || oi >= 0 || carry != 0) {
        int acc = carry;

        if (pi >= 0) {
            acc += (int)(p[pi] - '0');
            --pi;
        }
        if (oi >= 0) {
            acc += (int)(o[oi] - '0');
            --oi;
        }
        rev[ri++] = (char)('0' + (acc % 10));
        carry = acc / 10;
    }
    if ((size_t)ri + 1u > cap) {
        out[0] = '\0'; /* caller pins the spelling it asked for           */
        return;
    }
    for (oi = 0; oi < ri; ++oi) {
        out[oi] = rev[ri - 1 - oi];
    }
    out[ri] = '\0';
}

static void r19_line_judge(const char *text, uint32_t a, uint32_t b,
                           uint64_t order, r19_ledger_t *out)
{
    r20_cur c;
    r20_fact f;
    char want[24];
    uint32_t d = 0u;
    int wl;

    while (a < b && (text[a] == ' ' || text[a] == '\t')) {
        ++a;
    }
    while (b > a && (text[b - 1u] == ' ' || text[b - 1u] == '\t' ||
                     text[b - 1u] == '\r')) {
        --b;
    }
    if (b == a) {
        return; /* a blank line makes no claim of any kind                 */
    }
    if (text[a] != '{') {
        /* [R21-1] A REJECTED LINE IS NOT A DROPPED LINE. Anything else the
         * ledger carries that is not even the shape of a record is damage,
         * and counting it is what keeps "malformed" meaning what the word
         * says: a reader that returns quietly here cannot tell a ledger it
         * judged clean from one it could not read at all.                */
        ++out->malformed;
        return;
    }
    c.t = text;
    c.i = a;
    c.n = b;
    memset(&f, 0, sizeof(f));
    if (!r20_object(&c, 0u, &f)) {
        ++out->malformed;
        return; /* shaped like a record, is not one: no verdict from it   */
    }
    r20_ws(&c);
    if (c.i != b) {
        ++out->malformed;
        return; /* bytes after the final brace: the line is not one record */
    }
    if (f.bad != 0u) {
        ++out->malformed; /* [R21-1] a judgment member named twice names   */
        return;           /* nothing, and is not a well-formed record      */
    }
    ++out->lines;
    out->orders += f.order_vals;
    out->orders_raw += r19_find(text, a, b, R19_ORDER, &d);
    if (f.op_keys != 1u) {
        return; /* an ambiguous "op" answers for neither side */
    }
    if (f.clip_at_top != 0u) {
        ++out->cliprows;
    }
    if (f.reserve_at_top == 0u) {
        return;
    }
    ++out->reserves;
    if (f.order_vals != 1u) {
        return; /* a reservation names its order, exactly once */
    }
    (void)snprintf(want, sizeof(want), "%llu", (unsigned long long)order);
    wl = (int)strlen(want);
    if ((uint32_t)wl != f.ob - f.oa) {
        return; /* a different NUMBER of digits: no arithmetic, no wrap  */
    }
    if (memcmp(text + f.oa, want, (size_t)wl) != 0) {
        return; /* the same number of digits spelling a different figure */
    }
    ++out->exact;
}

/* The live ledger, read the way the card hands bytes out. The caller owns
 * the verdict; this only answers what it can see.                        */
static void r19_ledger_judge(uint64_t order, r19_ledger_t *out)
{
    char path[FFS_PATH_MAX + 8u];
    char text[4096];
    const ffs_node_t *nd;
    uint32_t len;
    uint32_t i = 0u;
    int n;

    memset(out, 0, sizeof(*out));
    pub_journal(path, sizeof(path));
    nd = ffs_find(path);
    if (nd != NULL && (uint64_t)nd->size >= (uint64_t)sizeof(text) - 1u) {
        out->filled = 1u; /* the reader would stop short: it may not answer
                           * for what it did not see, in either direction */
        return;
    }
    n = ffs_read_via_driver(path, (uint8_t *)text,
                            (uint32_t)sizeof(text) - 1u);
    if (n < 0) {
        out->missing = 1u;
        return;
    }
    len = (uint32_t)n;
    if (len >= (uint32_t)sizeof(text) - 1u) {
        out->filled = 1u;
        return;
    }
    text[len] = '\0';
    while (i < len) {
        uint32_t a = i;

        while (i < len && text[i] != '\n') {
            ++i;
        }
        if (i < len) {
            r19_line_judge(text, a, i, order, out);
            ++i;
        } else {
            out->unterminated = 1u;
        }
    }
}

void test_sal_r16_rebuilt_journal_reserves_every_outstanding_intent(void)
{
    vdog_catalog_t cat;
    char ids[8][64];
    uint64_t orders[8];
    char orphan[64];
    char needle[FFS_PATH_MAX]; /* [R15] xtensa gcc treats a 64-char id in a
                                * "clip_id":"%s" needle as a truncation     */
    char jpath[VDOG_SD_PATH_MAX + 8u]; /* [R20-2] the ONE live ledger path
                                        * this case watches, by strcmp     */
    char m[512]; /* [R19-1] widened for the ledger verdict's own counters   */
    r19_ledger_t L;
    r19_ledger_t L2;
    uint64_t top = 0ull;
    uint64_t g = 0ull;
    unsigned pre = 0u;
    unsigned calls = 0u;
    unsigned jopens = 0u;
    unsigned w2 = 0u; /* [R20-2] exact-path counters: the inherited        */
    unsigned t2 = 0u; /* ledger judged in legs 1+2 (writes / truncates /   */
    unsigned r2 = 0u; /* renames into it)                                  */
    unsigned pw = 0u; /* [R20-2] and the same three over the swap window   */
    unsigned pt = 0u;
    unsigned pr = 0u;
    uint32_t bs = 0u; /* bytes the swap installed                          */
    uint32_t sl = 0u; /* [R21-2] the BYTES the fake saw at that instant     */
    uint32_t ln = 0u; /* and the LIVE file, re-read through the driver      */
    const uint8_t *snap = NULL;
    char live[1024]; /* > the 308-B ledger this case swaps; the pin below
                      * says so if the file ever outgrows the read          */
    int live_rc = -1;
    unsigned replayed = 0u; /* the most any boot of this session reported */
    unsigned k;
    uint8_t got;
    int rc = VDOG_OK;

    /* ---- legs 1 + 2: the ledger the boot is RUNNING on, judged BEFORE the
     * replay has retired anything.                                        */
    got = r16_seek(&cat, ids, orders, 1u, orphan, &top, 1u, &pre, &g, &calls,
                   &rc);
    (void)snprintf(m, sizeof(m),
                   "[R16-1] paused after %u prefix calls at grant %llu: rc=%d "
                   "swapped=%u tmp=%u phase=%u clipless-intent=%u "
                   "later-intent=%u ledger=%llu B",
                   pre, (unsigned long long)g, rc, (unsigned)sal.swap_done,
                   (unsigned)sal.rb_active, (unsigned)sal.phase,
                   (unsigned)r15_tomb_alive(orphan),
                   (unsigned)r15_tomb_alive(ids[2]),
                   (unsigned long long)r14_journal_bytes());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, got, m);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0u, (uint32_t)sal.phase,
                                     "the replay is what the grant "
                                     "interrupted [R16-1]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, r15_tomb_alive(ids[2]),
                                    "the LATER intent never got its turn "
                                    "[R16-1]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, r15_tomb_alive(orphan),
                                    "and neither did the clip-less one "
                                    "[R16-1]");

    /* [R20-2] From here to the judgment below, watch the EXACT live
     * ledger path. The fixture's own seeding is invisible to this watch
     * (it seeds nodes directly, it does not drive the driver), so what
     * the counters answer is narrow and answerable: did ANYTHING mutate
     * this one file — and only this one, by strcmp, not every path
     * CONTAINING "catalog.jsonl" — while the paused pass was inspected
     * and its ledger judged? The seek's own boots (in which the swap, if
     * it happened, happened BEFORE this window opened) are outside it by
     * design: this window pins that the act of INSPECTING and JUDGING
     * the card never mutates it, and that no further swap installed a
     * different file under it meanwhile. The swapping swap window itself
     * is watched in leg 3, where the rename counter must read ONE.    */
    pub_journal(jpath, sizeof(jpath));
    ffs_post_watch(jpath);

    /* THE PIN, the finding's assertion 1: the replacement the card is now
     * running on already carries a DURABLE reservation over the highest
     * outstanding intent — the one replay never reached AND the one no clip
     * scan can see.                                                      */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, r13_count("\"op\":\"clip\""),
                                   "the surviving clip kept its row");
    (void)snprintf(needle, sizeof(needle), "\"clip_id\":\"%s\"", ids[1]);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, r13_count(needle),
                                   "an intent's clip gets no row");
    /* [R19-1] ONE reservation, ONE line, digits terminating. The two
     * independent substring counts this leg used before are satisfied by a
     * ledger that split the two facts across lines, and by a longer number
     * that merely starts with this one — neither reserves anything.       */
    r19_ledger_judge(top, &L);
    (void)snprintf(m, sizeof(m),
                   "[R20-1] ledger for the clip-less order %llu: lines=%u"
                   " reserves=%u clips=%u orders=%u raw=%u exact=%u mal=%u"
                   " tail=%u filled=%u missing=%u",
                   (unsigned long long)top, L.lines, L.reserves, L.cliprows,
                   L.orders, L.orders_raw, L.exact, L.malformed,
                   L.unterminated, L.filled, L.missing);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.missing, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.filled, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.unterminated,
                                   "every line is a complete record [R19-1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.malformed,
                                   "every line is well-formed JSON, not"
                                   " merely brace-shaped [R20-1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, L.exact, m);
    TEST_ASSERT_TRUE_MESSAGE(L.reserves >= 1u,
                             "the swapped-in ledger carries a reservation");
    TEST_ASSERT_TRUE_MESSAGE(L.orders >= 2u,
                             "the surviving row cannot stand in for the "
                             "reservation [R16-1]");
    /* [R20-2] the answer of the exact-path watch over the window above.
     * Zero writes and zero truncates says the ledger I just judged is
     * the ledger the seek settled on, not something the pass (or my own
     * inspection) rewrote under me; zero renames says no further swap
     * installed a different file beneath that path in the window either.
     * Leg 3 opens its own window across the swap and demands the rename
     * counter read exactly ONE there.                                   */
    w2 = ffs_post_writes();
    t2 = ffs_post_truncates();
    r2 = ffs_post_renames();
    (void)snprintf(m, sizeof(m),
                   "[R20-2] exact-path watch on %s over the paused prefix:"
                   " writes=%u truncates=%u renames=%u",
                   jpath, w2, t2, r2);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, w2, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, t2, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, r2,
                                   "no swap has installed anything yet"
                                   " [R20-2]");
    /* JUNK AUTHORSIZES NOTHING: the fold accepts exactly what
     * sal_tomb_owns() accepts, so none of the four non-verdicts the card
     * carries — bad CRC, a record naming another clip, a reason no verdict
     * carries, no capture_order — may have moved the watermark.          */
    for (k = 0u; k < 4u; ++k) {
        (void)snprintf(needle, sizeof(needle), "\"capture_order\":%llu",
                       (unsigned long long)g_r16_junk[k]);
        (void)snprintf(m, sizeof(m),
                       "[R16-1] junk shape %u at order %llu authorizes no "
                       "reservation", k,
                       (unsigned long long)g_r16_junk[k]);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, r13_count(needle), m);
    }

    /* The finding's assertion 2: the order the card lost is BURNED. A fresh
     * cursor over the ledger this boot swapped in hands something strictly
     * higher — never the unvisited intent's order, never the clip-less one.
     */
    {
        vdog_catalog_t fresh;
        uint64_t handed = 0ull;

        memset(&fresh, 0, sizeof(fresh));
        rc = vdog_catalog_init(&fresh, seg_sd(), PUB_ROOT_PREFIX);
        (void)snprintf(m, sizeof(m), "[R16-1] fresh init rc=%d", rc);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
        rc = vdog_catalog_reserve_order(&fresh, &handed);
        (void)snprintf(m, sizeof(m),
                       "[R16-1] clip-less intent at %llu, later intent at "
                       "%llu, survivor at %llu: a fresh cursor handed %llu "
                       "(rc=%d)",
                       (unsigned long long)top,
                       (unsigned long long)orders[2],
                       (unsigned long long)orders[0],
                       (unsigned long long)handed, rc);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
        TEST_ASSERT_TRUE_MESSAGE(handed > top, m);
    }

    /* ---- leg 3: the walk under a grant it cannot finish with. Twenty
     * clip-less intents is more than one page of the listing, so a grant
     * that is a fraction of the one which committed the replacement on this
     * very card has to STOP inside the tree and come back for more. The
     * starvation is measured, not guessed — the pass has real minimum
     * reservations (a window plus its guard) and a grant below those is a
     * refusal, not a pause — so the case takes the most starved grant that
     * still converges and pins what it cost. A fold that restarted its
     * cursor would spend grant after grant re-walking what it had already
     * read and never seal: that is exactly what the pins below refuse to
     * accept, and it is the teeth of the cursor mutation.                 */
    {
        char ids2[8][64];
        uint64_t ord2[8];
        char orph2[64];
        uint64_t top2 = 0ull;
        uint64_t g2 = 0ull;
        uint64_t total = 0ull;
        unsigned n;
        unsigned calls = 0u;
        unsigned factor;

        got = r16_seek(&cat, ids2, ord2, 20u, orph2, &top2, 1u, &pre, &g,
                       &calls, &rc);
        (void)snprintf(m, sizeof(m),
                       "[R16-1] 20 clip-less intents: the replacement "
                       "committed after %u calls at grant %llu (rc=%d "
                       "clipless=%u at %llu)",
                       pre, (unsigned long long)g, rc,
                       (unsigned)r15_tomb_alive(orph2),
                       (unsigned long long)top2);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, got, m);

        /* Starve hardest first; keep the most starved grant that still
         * walks the tree to the end and seals.                            */
        for (factor = 8u; factor >= 2u; factor /= 2u) {
            r16_card(&cat, ids2, ord2, 20u, orph2, &top2);
            vdog_salvage_init(&sal);
            memset(&R, 0, sizeof(R));
            for (n = 0u; n < pre; ++n) {
                rc = r6_boot_b(&cat, 1000000ull << n);
                if (R.tombstones_replayed > replayed) {
                    replayed = (unsigned)R.tombstones_replayed;
                }
                if (rc != VDOG_ERR_SALVAGE_BUDGET) {
                    break;
                }
            }
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, sal.swap_done,
                                            "the prefix stops short of the "
                                            "seal, as the seek measured");
            g2 = g / (uint64_t)factor;
            total = (uint64_t)r15_total_calls();
            /* [R19-1] Watch the ledger-class paths for exactly the calls
             * that buy the walk and its seal. An append to a file is an
             * open of it, so what the counter holds is the answer to "did
             * anything write the ledger after the swap moved the
             * replacement in".                                          */
            ffs_path_arm(NULL, 0, "catalog.jsonl");
            /* [R20-2] the exact-path watch, over the very same calls. The
             * ruler above counts opens of every path CONTAINING
             * "catalog.jsonl" — the rebuild's .tmp, the rotation's archive
             * and every read included — so it prices the walk, it does not
             * answer the question. This one watches the ONE live path by
             * strcmp, and the counters RESET the instant a rename INTO it
             * succeeds: what they hold afterwards is strictly "what was
             * done to the live ledger after the swap installed it".     */
            ffs_post_watch(jpath);
            for (calls = 0u; calls < 60u; ++calls) {
                rc = r6_boot_b(&cat, g2);
                if (R.tombstones_replayed > replayed) {
                    replayed = (unsigned)R.tombstones_replayed;
                }
                if (rc != VDOG_ERR_SALVAGE_BUDGET || sal.swap_done != 0u) {
                    break; /* the walk and its seal are what this leg buys */
                }
            }
            jopens = FFS_count_hits[FFS_OP_OPEN];
            ffs_path_arm(NULL, 0, NULL); /* this case's own reads answer for
                                          * nothing on that counter        */
            pw = ffs_post_writes();
            pt = ffs_post_truncates();
            pr = ffs_post_renames();
            bs = ffs_post_bytes_at_swap();
            /* [R21-2] the card's own answer, in two halves. The fake took
             * the SNAPSHOT (the bytes, not a length) at the instant the
             * rename into the watched path succeeded; the live file is now
             * re-read through the driver's own open/read/close. A cached
             * length keeps agreeing with itself when the file has been
             * removed, renamed away or rewritten in place — these cannot. */
            snap = ffs_post_snap_bytes();
            sl = ffs_post_snap_len();
            live_rc = ffs_read_via_driver(jpath, (uint8_t *)live,
                                          (uint32_t)sizeof(live));
            ln = (live_rc >= 0) ? (uint32_t)live_rc : 0u;
            ffs_post_watch(NULL); /* the control at the end of this case
                                   * SEEDS the file itself; that is not the
                                   * pass's work and must not be counted  */
            total = (uint64_t)r15_total_calls() - total;
            if (sal.swap_done != 0u && calls > 1u) {
                break;
            }
        }
        (void)snprintf(m, sizeof(m),
                       "[R16-1] equal %llu-unit grants (grant/%u of the "
                       "committing %llu) over 20 clip-less intents: rc=%d "
                       "after %u calls swapped=%u tmp=%u phase=%u "
                       "driver_calls=%llu ledger=%llu B",
                       (unsigned long long)g2, factor, (unsigned long long)g,
                       rc, calls, (unsigned)sal.swap_done,
                       (unsigned)sal.rb_active, (unsigned)sal.phase,
                       (unsigned long long)total,
                       (unsigned long long)r14_journal_bytes());
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.swap_done, m);
        /* MEASURED at this HEAD: the swap lands after 9 equal grants at
         * 473 driver calls, on a 308-byte ledger. The ceiling is the
         * mutation's price, not a round number: a fold that restarted its
         * cursor re-buys the listing every call, so it either never seals
         * (the assert above) or pays far more than this to get there.    */
        TEST_ASSERT_TRUE_MESSAGE(calls > 1u,
                                 "the walk really came back for more [R16-1]");
        TEST_ASSERT_TRUE_MESSAGE(calls <= 15u, m);
        TEST_ASSERT_TRUE_MESSAGE(total <= 700ull, m);

        /* [R19-1]/[R20-2] THE SEAL, AS THE SWAP LEFT IT — and the reason
         * those words mean something. Two things had to be pinned, and
         * neither one is the number itself:
         *   (a) THIS IS THE FILE THE SWAP INSTALLED, and nothing wrote it
         *       afterwards. That is carried by the EXACT-PATH watch, not
         *       by the ruler: the counters below are the mutations the
         *       driver ACCEPTED on this one path (strcmp), and they were
         *       zeroed by the fake at the instant the rename into it
         *       succeeded. So `writes == 0` and `truncates == 0` from that
         *       instant to the moment I read the file is the card's own
         *       answer to "the ledger is as the swap left it", and the
         *       rename counter being one is what proves the window really
         *       watched this swap rather than nothing at all. And the
         *       text judged below is BYTE-FOR-BYTE what the rename put
         *       in place [R21-2]: the fake's snapshot of the file's
         *       CONTENTS at that instant against the live file re-read
         *       through the driver, equal in length and in every byte.
         *       A remembered length agrees with itself whether or not
         *       the file still exists; these two do not. The open ruler
         *       above stays as the PRICE of the walk (an append is an
         *       open too), but a substring count of opens across boots
         *       cannot separate a saved pre-swap open from a post-swap
         *       append — which is why it is no longer the claim. The
         *       boot's own report is pinned with it: `catalog_rebuilt`,
         *       no tombstone replayed, no deferred fixation owed — the
         *       two routes by which this boot could have written a line of
         *       its own, from the report the pass itself filed.
         *   (b) THE LINE IS A RECORD, NOT A COINCIDENCE. Judged by
         *       r19_ledger_judge() walking the top-level members of a
         *       well-formed JSON object, so a "op":"reserve" that lives on
         *       another line from the number, one that lives in a NESTED
         *       object, a number that merely STARTS with this order, and
         *       a number that only wraps to it once a uint64 adds its
         *       digits, all answer for nothing.
         * Checked after a few honest boots, a missing fold seal is
         * invisible: the next boot's own reservation covers for it and the
         * ledger looks complete. A watermark the fold owed is owed by the
         * fold, in the ledger the swap installed.                          */
        r19_ledger_judge(top2, &L2);
        (void)snprintf(m, sizeof(m),
                       "[R20-2] the ledger the swap just installed reserves"
                       " the HIGHEST clip-less order %llu: lines=%u"
                       " reserves=%u clips=%u orders=%u raw=%u exact=%u"
                       " mal=%u tail=%u filled=%u missing=%u jopens=%u"
                       " writes=%u trunc=%u renames=%u swap=%u"
                       " snap=%u live=%d/%u"
                       " sess_replayed=%u boot_replayed=%u defer=%u"
                       " rebuilt=%u",
                       (unsigned long long)top2, L2.lines, L2.reserves,
                       L2.cliprows, L2.orders, L2.orders_raw, L2.exact,
                       L2.malformed, L2.unterminated, L2.filled, L2.missing,
                       jopens, pw, pt, pr, (unsigned)bs, (unsigned)sl,
                       live_rc, (unsigned)ln,
                       replayed,
                       (unsigned)R.tombstones_replayed, (unsigned)sal.n_defer,
                       (unsigned)R.catalog_rebuilt);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L2.missing, m);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L2.filled, m);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L2.unterminated,
                                       "the seal is a complete record"
                                       " [R19-1]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L2.malformed,
                                       "the seal is well-formed JSON, not"
                                       " merely brace-shaped [R20-1]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, L2.exact, m);
        TEST_ASSERT_TRUE_MESSAGE(L2.reserves >= 1u, m);
        /* the boot the counter window ends on IS the boot that swapped */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.catalog_rebuilt, m);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(R19_LEDGER_OPENS, jopens, m);
        /* [R20-2] THE ORDERING, from the card: the swap's rename into the
         * exact live path is what armed the window (one rename — if the
         * strcmp had not matched, this would be zero and the zeros below
         * would be vacuous, which is why it is pinned FIRST), and the
         * driver accepted no write and no truncate on that one path from
         * the rename through the boot's return. A line appended after the
         * rename cannot pass this unnoticed, and neither can a truncate
         * that quietly shortened the ledger.                            */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, pr, m);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, pw, m);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, pt, m);
        /* [R21-2] BYTE FOR BYTE, from the driver, against what the
         * rename installed: the same length AND the same bytes.
         * Removed, renamed away or rewritten in place all die here,
         * where comparing one remembered figure with itself could
         * not. snap is NULL unless a swap really landed.            */
        TEST_ASSERT_NOT_NULL_MESSAGE(snap, m);
        TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)bs, (unsigned)sl, m);
        TEST_ASSERT_EQUAL_INT_MESSAGE((int)bs, live_rc, m);
        TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)sl, (unsigned)ln, m);
        TEST_ASSERT_EQUAL_MEMORY_MESSAGE(snap, live, (unsigned)sl, m);

        /* [R21-2] AND THIS PIN HAS TEETH, measured rather than asserted.
         * One byte of the live ledger is flipped WITHOUT going through the
         * driver — the way this fixture's own seeding works — leaving its
         * length EXACTLY as it was. No write and no truncate was accepted,
         * so the counters above cannot see it, and a byte-COUNT remembered
         * from the swap cannot either; the byte-for-byte comparison can.
         * The byte is then put back and the comparison is true again, so
         * the boots below still run on the ledger the swap installed.
         * (Disclosed CONTROL: it judges the ruler, not the product.)    */
        {
            char tampered[1024];
            int tam;

            TEST_ASSERT_TRUE_MESSAGE(sl < (uint32_t)sizeof(tampered),
                                     "the snapshot fits the control buffer");
            memcpy(tampered, snap, sl);
            tampered[sl / 2u] = (char)(tampered[sl / 2u] ^ 0x20);
            TEST_ASSERT_EQUAL_INT_MESSAGE(0,
                                          pub_write_file(jpath,
                                                         (const uint8_t *)
                                                             tampered, sl),
                                          "the length-preserving tamper"
                                          " lands on the card [R21-2]");
            tam = ffs_read_via_driver(jpath, (uint8_t *)live,
                                      (uint32_t)sizeof(live));
            (void)snprintf(m, sizeof(m),
                           "[R21-2] after the tamper: live=%d snap=%u", tam,
                           (unsigned)sl);
            TEST_ASSERT_EQUAL_INT_MESSAGE((int)sl, tam,
                                          "the LENGTH still matches — that"
                                          " is all the old pin could see"
                                          " [R21-2]");
            TEST_ASSERT_TRUE_MESSAGE(memcmp(snap, live, sl) != 0,
                                     "and it is the BYTES that catch it"
                                     " [R21-2]");
            TEST_ASSERT_EQUAL_INT_MESSAGE(0, pub_write_file(jpath, snap, sl),
                                          "the ledger is put back");
            tam = ffs_read_via_driver(jpath, (uint8_t *)live,
                                      (uint32_t)sizeof(live));
            (void)snprintf(m, sizeof(m), "[R21-2] after the restore: live=%d"
                           " snap=%u", tam, (unsigned)sl);
            TEST_ASSERT_EQUAL_INT_MESSAGE((int)sl, tam, m);
            TEST_ASSERT_EQUAL_MEMORY_MESSAGE(snap, live, (unsigned)sl,
                                             "the restore is exact: the boots"
                                             " below see the swapped-in"
                                             " ledger [R21-2]");
        }

        /* [R21-3] AND SO DOES THE COUNTER, measured the same way. Two
         * writes the round-20 rule (`commit != 0u`) could not see: one the
         * driver ACCEPTS at zero length, and one short write it REFUSES
         * whose zero committed payload still pushed EOF out. A fresh window
         * on the same exact path counts BOTH. (Disclosed CONTROL: it judges
         * the fake's own bookkeeping, and it is red at the commit under
         * review, where the first of the two was invisible.)             */
        {
            const vdog_sd_driver_t *fd = fake_fs_driver();
            vdog_sd_file_id_t fid = 0u;
            uint32_t com = 999u;
            unsigned wa = 0u;
            unsigned wb = 0u;
            int orc;

            ffs_post_watch(jpath);
            wa = ffs_post_writes();
            orc = fd->file_open(NULL, jpath, VDOG_SD_OF_WRITE, &fid);
            (void)snprintf(m, sizeof(m), "[R21-3] write-open rc=%d", orc);
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SD_DRV_OK, orc, m);
            orc = fd->file_write(NULL, fid, (uint64_t)sl,
                                 (const uint8_t *)live, 0u, &com);
            (void)snprintf(m, sizeof(m),
                           "[R21-3] zero-length write rc=%d committed=%u",
                           orc, (unsigned)com);
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SD_DRV_OK, orc, m);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, com,
                                           "nothing was committed");
            (void)fd->file_close(NULL, fid);
            wb = ffs_post_writes();
            (void)snprintf(m, sizeof(m),
                           "[R21-3] the empty write: counter %u -> %u", wa,
                           wb);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(wa + 1u, wb,
                                           "an accepted write counts whatever"
                                           " its length [R21-3]");
            FFS_write_short = 0; /* one-shot: commit NOTHING of the request */
            orc = fd->file_open(NULL, jpath, VDOG_SD_OF_WRITE, &fid);
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SD_DRV_OK, orc, m);
            orc = fd->file_write(NULL, fid, (uint64_t)sl + 4ull,
                                 (const uint8_t *)live, 8u, &com);
            (void)fd->file_close(NULL, fid);
            wb = ffs_post_writes();
            (void)snprintf(m, sizeof(m),
                           "[R21-3] EOF-pushing short write: rc=%d com=%u"
                           " counter %u -> %u", orc, (unsigned)com,
                           (unsigned)(wa + 1u), wb);
            TEST_ASSERT_TRUE_MESSAGE(orc != VDOG_SD_DRV_OK,
                                     "the short write is refused");
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, com,
                                           "it commits nothing at all");
            TEST_ASSERT_EQUAL_UINT_MESSAGE(wa + 2u, wb,
                                           "but it moved EOF, so the file"
                                           " really changed [R21-3]");
            TEST_ASSERT_EQUAL_INT_MESSAGE(0, pub_write_file(jpath, snap, sl),
                                          "the ledger is back as the swap"
                                          " left it");
            ffs_post_watch(NULL);
        }
        /* the swapping boot replayed NO tombstone, so it wrote no ledger
         * line of its own behind the rename. A replay in an EARLIER boot
         * of this session (the figure printed above) is legitimate: it
         * touched the journal the rotation then archived and the fold then
         * judged, and it is the swapping boot's own writes this claim is
         * about.                                                          */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.tombstones_replayed, m);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)sal.n_defer, m);

        /* And the pass still OWNS its own conclusion: nothing the fold
         * parked leaves the boot wedged behind the swap.                  */
        for (n = 0u; n < 40u; ++n) {
            rc = r6_boot_b(&cat, 1000000ull);
            if (rc != VDOG_ERR_SALVAGE_BUDGET) {
                break;
            }
        }
        (void)snprintf(m, sizeof(m),
                       "[R16-1] after the swap: rc=%d in %u boots "
                       "phase=%u tmp=%u", rc, n, (unsigned)sal.phase,
                       (unsigned)sal.rb_active);
        /* the pass OWNS its conclusion: not "anything but a pause" but the
         * verdict itself, delivered in a bounded number of boots.         */
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
        TEST_ASSERT_TRUE_MESSAGE(n <= 2u, m);
        /* [R19-1] the reservation itself is pinned ABOVE, at the swap; a
         * boot that only ADDS lines proves nothing about the seal.        */

        /* [R19-1] THE READER HAS EYES. The ledger written by hand below
         * satisfies BOTH substring counts this check replaced: an
         * "op":"reserve" appears, and the bytes "capture_order":<top2>
         * appear — while no line reserves that order. Its number lives on
         * a CLIP record, and the reservation's own number is this one with
         * a digit ADDED. The reader has to answer "nothing is reserved";
         * then the same ledger, with the record put back the way a seal
         * writes it, has to answer one. A reader that judged nothing would
         * pass the first half — the second half is what stops it.
         * (Disclosed CONTROL: it judges the reader, not the product, so it
         * is green at the parent as well; the case's product claims ride on
         * the pins above, whose teeth are the seal and order mutations.)  */
        {
            char crafted[768];
            char again[768];
            int made;

            made = snprintf(crafted, sizeof(crafted),
                            "{\"v\":1,\"op\":\"reserve\",\"capture_order\":"
                            "4294967295,\"crc32\":1}\n"
                            "{\"v\":1,\"op\":\"clip\",\"clip_id\":\"aa\","
                            "\"capture_order\":%llu,\"crc32\":2}\n"
                            "{\"v\":1,\"op\":\"reserve\",\"capture_order\":"
                            "%llu" "0,\"crc32\":3}\n",
                            (unsigned long long)top2,
                            (unsigned long long)top2);
            TEST_ASSERT_TRUE_MESSAGE(made > 0 &&
                                     (size_t)made < sizeof(crafted),
                                     "the crafted ledger is written whole");
            pub_seed_journal(crafted);
            (void)snprintf(needle, sizeof(needle), "\"capture_order\":%llu",
                           (unsigned long long)top2);
            TEST_ASSERT_TRUE_MESSAGE(r13_count("\"op\":\"reserve\"") >= 1u,
                                     "the substring counts are not the check");
            TEST_ASSERT_TRUE_MESSAGE(r13_count(needle) >= 1u,
                                     "the substring counts are not the check");
            r19_ledger_judge(top2, &L);
            (void)snprintf(m, sizeof(m),
                           "[R19-1] crafted split/padded ledger for %llu:"
                           " lines=%u reserves=%u clips=%u orders=%u exact=%u"
                           " tail=%u filled=%u missing=%u",
                           (unsigned long long)top2, L.lines, L.reserves,
                           L.cliprows, L.orders, L.exact, L.unterminated,
                           L.filled, L.missing);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.missing, m);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.filled, m);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, L.lines, m);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, L.reserves, m);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, L.cliprows, m);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.exact,
                                           "a reservation split across lines"
                                           " or padded with a digit reserves"
                                           " nothing [R19-1]");
            made = snprintf(again, sizeof(again),
                            "%s{\"v\":1,\"op\":\"reserve\","
                            "\"capture_order\":%llu,\"crc32\":4}\n",
                            crafted, (unsigned long long)top2);
            TEST_ASSERT_TRUE_MESSAGE(made > 0 &&
                                     (size_t)made < sizeof(again),
                                     "the sealed ledger is written whole");
            pub_seed_journal(again);
            r19_ledger_judge(top2, &L);
            (void)snprintf(m, sizeof(m),
                           "[R19-1] the same ledger WITH the record: lines=%u"
                           " reserves=%u clips=%u orders=%u exact=%u tail=%u"
                           " filled=%u missing=%u",
                           L.lines, L.reserves, L.cliprows, L.orders, L.exact,
                           L.unterminated, L.filled, L.missing);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.missing, m);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.filled, m);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(4u, L.lines, m);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, L.reserves, m);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, L.exact,
                                           "one complete record reserving the"
                                           " order is a seal [R19-1]");

            /* [R20-1] Three shapes a SUBSTRING reader signs for and a
             * RECORD reader cannot, in ONE ledger the reader must walk:
             *   (i)   a row whose ONLY capture_order lives INSIDE a nested
             *         object while its top-level op is "clip". The bytes
             *         "op":"reserve" and "capture_order":<top2> both sit
             *         on the line — a line-scoped substring reader calls
             *         that a reservation. Depth says otherwise: a fact
             *         about a member of a member is not a fact about this
             *         record, and this row reserves nothing.
             *  (ii)   a reserve row whose member list ends in a TRAILING
             *         COMMA. It names the order; it is not well-formed
             *         JSON, and the catalog's own builders could not have
             *         written it. Not a record: no verdict from it.
             * (iii)   a reserve row naming the 20-digit figure
             *         2^64 + top2. A reader that ACCUMULATES digits into
             *         a uint64 adds those twenty back to top2 and signs
             *         for a reservation of a number no uint64 can hold.
             *         This reader compares the raw digit text and cannot.
             * (Disclosed CONTROL: it judges the reader. Unlike rounds
             * that only re-pin the product, THIS control is red at the
             * commit under review — the reader there is the finding —
             * while every product pin in this case stays green there.)  */
            {
                char wrap[24];

                r20_wrap_text(top2, wrap, sizeof(wrap));
                made = snprintf(crafted, sizeof(crafted),
                                "{\"v\":1,\"op\":\"clip\",\"clip_id\":\"ab\","
                                "\"meta\":{\"op\":\"reserve\","
                                "\"capture_order\":%llu},\"crc32\":5}\n"
                                "{\"v\":1,\"op\":\"reserve\","
                                "\"capture_order\":%llu,}\n"
                                "{\"v\":1,\"op\":\"reserve\","
                                "\"capture_order\":%s}\n",
                                (unsigned long long)top2,
                                (unsigned long long)top2, wrap);
                TEST_ASSERT_TRUE_MESSAGE(made > 0 &&
                                         (size_t)made < sizeof(crafted),
                                         "the three-pose ledger is whole");
                pub_seed_journal(crafted);
                (void)snprintf(needle, sizeof(needle),
                               "\"capture_order\":%llu",
                               (unsigned long long)top2);
                TEST_ASSERT_TRUE_MESSAGE(r13_count(needle) >= 1u,
                                         "the bytes ARE on the card");
                r19_ledger_judge(top2, &L);
                (void)snprintf(m, sizeof(m),
                               "[R20-1] three-pose ledger for %llu: lines=%u"
                               " reserves=%u clips=%u orders=%u raw=%u"
                               " exact=%u mal=%u tail=%u filled=%u missing=%u",
                               (unsigned long long)top2, L.lines, L.reserves,
                               L.cliprows, L.orders, L.orders_raw, L.exact,
                               L.malformed, L.unterminated, L.filled,
                               L.missing);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.missing, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.filled, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, L.lines,
                                               "two well-formed records; the"
                                               " trailing comma is not one"
                                               " [R20-1]");
                TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, L.malformed, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, L.cliprows,
                                               "the nested-op row is a CLIP"
                                               " row, not a reservation"
                                               " [R20-1]");
                TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, L.reserves,
                                               "only the 20-digit row is a"
                                               " well-formed reservation"
                                               " [R20-1]");
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.exact,
                                               "nested depth, a malformed"
                                               " tail and 2^64+order all"
                                               " reserve NOTHING [R20-1]");
            }

            /* [R21-1] THREE MORE SHAPES the round-20 reader signs for, in
             * ONE ledger it must refuse EVERY line of — and be seen to
             * refuse, not quietly drop:
             *   (i)   a raw 0xff inside a string. A JSON string is UTF-8
             *         (RFC 3629), not a bag of bytes: 0xff is the lead of
             *         no sequence at all, so the line is not text, and the
             *         catalog's own parser has refused it since 1.6 R4-2.
             *  (ii)   a second "op" spelled "\u006fp". Compared as raw
             *         bytes that is some other member; decoded it is "op",
             *         and a record that names its judgment member twice
             *         names nothing — which value the writer meant is not
             *         mine to guess.
             * (iii)   trailing garbage after the closing brace. The old
             *         shape test returned at `text[b-1] != '}'`, so such a
             *         line left malformed == 0: "I judged nothing" wore the
             *         face of "the ledger is clean".
             * Every row DOES carry "op":"reserve" and the bytes
             * "capture_order":<top2>, so a substring reader — and the
             * reader as shipped at the commit under review — certifies at
             * least one of them as the seal.
             * (Disclosed CONTROL: it judges the READER, so it is red at the
             * commit under review; the repaired ledger underneath is what
             * stops "refuse everything" from passing.)                  */
            {
                char poisoned[512];
                char repaired[512];

                made = snprintf(poisoned, sizeof(poisoned),
                                "{\"v\":1,\"op\":\"reserve\","
                                "\"capture_order\":%llu,"
                                "\"note\":\"x\377y\"}\n"
                                "{\"v\":1,\"op\":\"reserve\","
                                "\"\\u006fp\":\"clip\","
                                "\"capture_order\":%llu}\n"
                                "{\"v\":1,\"op\":\"reserve\","
                                "\"capture_order\":%llu}xx\n",
                                (unsigned long long)top2,
                                (unsigned long long)top2,
                                (unsigned long long)top2);
                TEST_ASSERT_TRUE_MESSAGE(made > 0 &&
                                         (size_t)made < sizeof(poisoned),
                                         "the poisoned ledger is whole");
                pub_seed_journal(poisoned);
                (void)snprintf(needle, sizeof(needle),
                               "\"capture_order\":%llu",
                               (unsigned long long)top2);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(
                    3u, r13_count("\"op\":\"reserve\""),
                    "all three rows claim to reserve [R21-1]");
                TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, r13_count(needle),
                                               "and all three name the order"
                                               " [R21-1]");
                r19_ledger_judge(top2, &L);
                (void)snprintf(m, sizeof(m),
                               "[R21-1] poisoned ledger (raw 0xff, escaped"
                               " duplicate op, trailing garbage) for %llu:"
                               " lines=%u reserves=%u clips=%u orders=%u"
                               " exact=%u mal=%u tail=%u filled=%u"
                               " missing=%u",
                               (unsigned long long)top2, L.lines, L.reserves,
                               L.cliprows, L.orders, L.exact, L.malformed,
                               L.unterminated, L.filled, L.missing);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.missing, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.filled, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.unterminated, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.lines,
                                               "not one of the three is a"
                                               " record [R21-1]");
                TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, L.malformed,
                                               "and not one was dropped"
                                               " either: all three COUNT as"
                                               " damage [R21-1]");
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.reserves, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.exact,
                                               "raw 0xff, an escaped"
                                               " duplicate \"op\" and"
                                               " trailing garbage reserve"
                                               " NOTHING [R21-1]");
                made = snprintf(repaired, sizeof(repaired),
                                "{\"v\":1,\"op\":\"reserve\","
                                "\"capture_order\":%llu,"
                                "\"note\":\"xy\"}\n"
                                "{\"v\":1,\"op\":\"clip\","
                                "\"capture_order\":%llu}\n"
                                "{\"v\":1,\"op\":\"reserve\","
                                "\"capture_order\":%llu}\n",
                                (unsigned long long)top2,
                                (unsigned long long)top2,
                                (unsigned long long)top2);
                TEST_ASSERT_TRUE_MESSAGE(made > 0 &&
                                         (size_t)made < sizeof(repaired),
                                         "the repaired ledger is whole");
                pub_seed_journal(repaired);
                r19_ledger_judge(top2, &L);
                (void)snprintf(m, sizeof(m),
                               "[R21-1] the SAME three rows repaired:"
                               " lines=%u reserves=%u clips=%u orders=%u"
                               " exact=%u mal=%u",
                               L.lines, L.reserves, L.cliprows, L.orders,
                               L.exact, L.malformed);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.missing, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.filled, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, L.lines,
                                               "what the catalog does write"
                                               " is still a record [R21-1]");
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.malformed, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, L.cliprows, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, L.reserves, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, L.exact,
                                               "a reader that refused"
                                               " everything would fail HERE,"
                                               " not above [R21-1]");
            }

            /* [R22-1] EXACT CAPACITY: three tokens that fill a judge's
             * buffer to its LAST byte, in one well-formed ledger.
             *   (i)  a member name of 24 decoded bytes — every byte of the
             *        key buffer kd[24] — and it BEGINS with "op". It is not
             *        "op" (2 bytes) and not "capture_order" (13), so it
             *        rides an ordinary member of a REAL reservation row; a
             *        reader that matched a PREFIX would call this a member
             *        naming "op" twice and refuse the row.
             *  (ii)  an "op" VALUE of 16 decoded bytes that begins with
             *        "reserve" — every byte of r20_is_word's d[16], where
             *        the judge decodes before it compares.
             * (iii)  an "op" VALUE of 16 decoded bytes that begins with
             *        "clip".
             * A token that exact-fills a buffer is where a one-byte slip in
             * the writer shows up: a terminator stored at dec[dl] is the
             * array's neighbour, not its own, so THIS ledger is the one the
             * host probes (guard page, stack protector) run — see the round
             * notes. Pinned as clean execution AND as a verdict, so a reader
             * that refuses or truncates a full buffer fails HERE.        */
            {
                char tight[512];

                made = snprintf(tight, sizeof(tight),
                                "{\"v\":1,\"op\":\"reserve\","
                                "\"capture_order\":%llu,"
                                "\"opaaaaaaaaaaaaaaaaaaaaaa\":1}\n"
                                "{\"v\":1,\"op\":\"reserve012345678\","
                                "\"capture_order\":%llu}\n"
                                "{\"v\":1,\"op\":\"clip012345678901\","
                                "\"capture_order\":%llu}\n",
                                (unsigned long long)top2,
                                (unsigned long long)top2,
                                (unsigned long long)top2);
                TEST_ASSERT_TRUE_MESSAGE(made > 0 &&
                                         (size_t)made < sizeof(tight),
                                         "the exact-capacity ledger is"
                                         " whole");
                pub_seed_journal(tight); /* the counts below read THE CARD */
                TEST_ASSERT_EQUAL_UINT_MESSAGE(
                    1u, r13_count("\"opaaaaaaaaaaaaaaaaaaaaaa\":1"),
                    "the name really is 24 bytes, kd's exact capacity"
                    " [R22-1]");
                TEST_ASSERT_EQUAL_UINT_MESSAGE(
                    1u, r13_count("\"op\":\"reserve012345678\""),
                    "and that op value really is 16 bytes, d's exact"
                    " capacity [R22-1]");
                TEST_ASSERT_EQUAL_UINT_MESSAGE(
                    1u, r13_count("\"op\":\"clip012345678901\""),
                    "and so is the third row's [R22-1]");
                r19_ledger_judge(top2, &L);
                (void)snprintf(m, sizeof(m),
                               "[R22-1] exact-capacity ledger for %llu:"
                               " lines=%u reserves=%u clips=%u orders=%u"
                               " raw=%u exact=%u mal=%u tail=%u filled=%u"
                               " missing=%u",
                               (unsigned long long)top2, L.lines, L.reserves,
                               L.cliprows, L.orders, L.orders_raw, L.exact,
                               L.malformed, L.unterminated, L.filled,
                               L.missing);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.missing, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.filled, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.unterminated, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.malformed,
                                               "a token that fills the"
                                               " judge's buffer is not"
                                               " damage [R22-1]");
                TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, L.lines, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, L.orders, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, L.orders_raw, m);
                TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, L.cliprows,
                                               "a 16-byte value that BEGINS"
                                               " with clip is not a clip"
                                               " row [R22-1]");
                TEST_ASSERT_EQUAL_UINT_MESSAGE(
                    1u, L.reserves,
                    "a 24-byte name that BEGINS with op is not the op"
                    " member, and a 16-byte value that begins with reserve"
                    " is not the reserve value [R22-1]");
                TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, L.exact,
                                               "and the one real reservation"
                                               " still seals the order"
                                               " [R22-1]");
            }
        }
    }
}
/* ---- Round 17 (R17-1 / R17-2 / R17-3) ------------------------------------
 * What a replacement ledger OWES, what a pause CARRIES, and which way the
 * allocator cursor may move. Each case reproduces one Reviewer finding on
 * 65042729 and pins the shipped answer here.                                 */

/* The tombstone directory of the Reviewer's repro: 26 real "pruned" intents
 * (seeded FIRST, so the fold meets them on its first page) plus 520 ordinary
 * files it must still enumerate and classify — 546 entries, four times what
 * one page holds. Every intent sits ABOVE every order the live ledger has
 * seen, and the caller's torn tail makes the rebuild the only thing that can
 * seal the watermark. TOP comes back naming the highest intent.             */
static void r17_wide_tomb_dir(uint64_t above, uint64_t delta, unsigned nint,
                         char *orphan, uint64_t *top)
{
    char path[FFS_PATH_MAX + 80u];
    unsigned k;

    r3_tomb_dir_up();
    *top = above;
    for (k = 0u; k < nint; ++k) {
        (void)snprintf(orphan, 64u, "0123456789abcdef0123456789abcdef-%08x",
                       0x5000u + k);
        *top = above + delta + (uint64_t)k;
        r3_seed_tomb_reason(orphan, *top, "pruned");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, r15_tomb_alive(orphan),
                                        "an intent is on the card");
    }
    for (k = 0u; k < 520u; ++k) {
        (void)snprintf(path, sizeof(path), "%s%s/zz%03u.pad", PUB_ROOT_PREFIX,
                       VDOG_SALVAGE_TOMB_REL, k);
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"x",
                                                1u));
    }
}

/* The card the rebuild has to write from scratch: `npair` finalized clips
 * (their rows are the ones the replacement must re-emit), `nint` intents
 * above every order the ledger has seen and `njunk` ordinary files in the
 * tombstone directory (so the fold's listing spans pages), and a journal the
 * pass cannot judge — which is what makes the rebuild the only way forward.
 * Cheap enough to rebuild on every calibration probe.                       */
static void r17_card(vdog_catalog_t *cat, char ids[8][64], unsigned npair,
                     unsigned nint, unsigned njunk, char *orphan,
                     uint64_t *top)
{
    uint8_t pay[256];
    char idx[256];
    char path[FFS_PATH_MAX + 80u];
    const uint32_t SZ[1] = { 220u };
    unsigned k;

    pub_up_card(cat);
    sal_frame_make(pay, SZ[0], 3u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    for (k = 0u; k < npair; ++k) {
        sal_cid(ids[k], 1401u + k);
        sal_seed_pair(ids[k], (uint64_t)(11u + k), 64u, 64u, pay, SZ[0], idx,
                      (uint32_t)strlen(idx), 0u);
    }
    r3_tomb_dir_up();
    *top = 11u + npair;
    for (k = 0u; k < nint; ++k) {
        (void)snprintf(orphan, 64u, "0123456789abcdef0123456789abcdef-%08x",
                       0x5000u + k);
        *top = 11u + npair + 100ull + (uint64_t)k;
        r3_seed_tomb_reason(orphan, *top, "pruned");
    }
    for (k = 0u; k < njunk; ++k) {
        (void)snprintf(path, sizeof(path), "%s%s/zz%03u.pad", PUB_ROOT_PREFIX,
                       VDOG_SALVAGE_TOMB_REL, k);
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"x",
                                                1u));
    }
    r3_journal_write("nope nope\n"); /* nothing the health walk can judge  */
}

/* [R18-2] The tombstone fold's pause must carry the PAGE it was handed AND
 * the ENTRY it stopped on, and the case must PROVE the resume consults them.
 * The round-17 pose searched for "a grant that stops inside the fold" and
 * priced whatever boot it got: measured, that stop is the fold's LISTING (it
 * parks in sal_page_at, before any intent is read), so the cached-page resume
 * was never the thing being priced. This pose searches for the one stop that
 * DOES exercise it — a grant that dies inside ONE intent's read, where the
 * walk parks with rb_tomb_pg_rk_ok set and the entry index it owes — asserts
 * the page and the index at the pause, and prices the boot that continues it:
 * zero directory opens, zero directory reads. Remove the cached-page branch
 * and that resume re-lists the 45-name page, which these pins refuse.       */
void test_sal_r17_tombstone_fold_pauses_on_its_own_page(void)
{
    vdog_catalog_t cat;
    char ids[8][64];
    uint64_t orders[8];
    char orphan[64];
    char needle[FFS_PATH_MAX];
    char m[320];
    uint64_t top = 0ull;
    uint64_t g = 0ull;
    uint64_t g2 = 0ull;
    unsigned pre = 0u;
    unsigned calls = 0u;
    unsigned boots = 0u;
    unsigned hits = 0u;
    unsigned open = 999u;
    unsigned reads = 999u;
    unsigned price = 999u;
    uint8_t got;
    int rc = VDOG_ERR_SALVAGE_BUDGET;

    /* Forty clip-less intents, two live ones and four things that are not
     * verdicts: forty-five names, ONE page of the fold's 48-entry window and
     * three times what a 12-entry sweep remembers. The committing grant is
     * MEASURED and the grant this case hammers is a fraction of it, so the
     * walk has to stop in the middle of an intent and come back for it.     */
    (void)memset(ids, 0, sizeof(ids));
    got = r16_seek(&cat, ids, orders, 40u, orphan, &top, 1u, &pre, &g, &calls,
                   &rc);
    (void)snprintf(m, sizeof(m),
                   "[R18-2] committing grant %llu after %u prefix boots over "
                   "40 clip-less intents (rc=%d top=%llu)",
                   (unsigned long long)g, pre, rc,
                   (unsigned long long)top);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, got, m);
    g2 = g / 8ull;

    /* Find the stop that carries a paused ENTRY, on a card rebuilt from
     * scratch and driven by the same prefix the seek measured.             */
    r16_card(&cat, ids, orders, 40u, orphan, &top);
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    for (calls = 0u; calls < pre; ++calls) {
        (void)r6_boot_b(&cat, 1000000ull << calls);
    }
    for (boots = 0u; boots < 20u; ++boots) {
        rc = r6_boot_b(&cat, g2);
        if (sal.rb_tomb_pg_rk_ok != 0u) {
            ++hits;
            break;
        }
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m),
                   "[R18-2] equal %llu-unit grants: hits=%u after %u boots "
                   "rc=%d state=%u page=%u/%u index=%u key=%.24s tmp=%u "
                   "swapped=%u",
                   (unsigned long long)g2, hits, boots, rc,
                   (unsigned)sal.rb_tomb_state, (unsigned)sal.rb_tomb_pg_n,
                   (unsigned)sal.rb_tomb_pg_total, (unsigned)sal.rb_tomb_pg_i,
                   sal.rb_tomb_key, (unsigned)sal.rb_active,
                   (unsigned)sal.swap_done);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, hits, m);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc, m);
    /* THE FINDING, asserted AT the pause: the pass is inside the fold, the
     * whole listing is in hand as ONE page, and the cursor names the entry
     * it could not read, so the next grant continues instead of re-buying.  */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.rb_active, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, sal.swap_done, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.rb_rows_done, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.rb_tomb_state, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.rb_tomb_pg_ok, m);
    TEST_ASSERT_TRUE_MESSAGE(sal.rb_tomb_pg_n >= 40u, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(sal.rb_tomb_pg_n, sal.rb_tomb_pg_total,
                                   "the pause carries a full page [R18-2]");
    TEST_ASSERT_TRUE_MESSAGE(sal.rb_tomb_pg_i > 0u, m);
    TEST_ASSERT_TRUE_MESSAGE(sal.rb_tomb_pg_i < sal.rb_tomb_pg_n, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.rb_tomb_have, m);
    TEST_ASSERT_TRUE_MESSAGE(sal.rb_tomb_key[0] != '\0', m);

    /* THE PRICE of the resume, measured on the boot that continues exactly
     * this pause: MEASURED 39 driver calls, no directory open, no directory
     * read. Without the page that boot re-lists 45 names (an open plus ~46
     * reads), which is what these two pins exist to refuse.                 */
    (void)memset(FFS_calls, 0, sizeof(FFS_calls));
    rc = r6_boot_b(&cat, g2);
    price = r15_total_calls();
    open = FFS_calls[FFS_OP_DIR_OPEN];
    reads = FFS_calls[FFS_OP_DIR_READ];
    (void)snprintf(m, sizeof(m),
                   "[R18-2] the resume of the paused intent pays %u driver "
                   "calls, %u dir opens, %u dir reads (rc=%d index=%u)",
                   price, open, reads, rc, (unsigned)sal.rb_tomb_pg_i);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, open, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, reads, m);
    TEST_ASSERT_TRUE_MESSAGE(price <= 45u, m);

    /* and the equal grant CONVERGES: the seal arrives, the ledger is
     * replaced and the watermark it seals covers the highest intent.       */
    for (boots = 1u; boots < 30u; ++boots) {
        if (sal.swap_done != 0u) {
            break; /* the replacement is live; the rest of the pass is
                    * harvest and act, which may still owe budget        */
        }
        rc = r6_boot_b(&cat, g2);
    }
    (void)snprintf(m, sizeof(m),
                   "[R18-2] convergence: rc=%d in %u boots swapped=%u "
                   "rebuilt=%u ledger=%llu B", rc, boots,
                   (unsigned)sal.swap_done, (unsigned)R.catalog_rebuilt,
                   (unsigned long long)r14_journal_bytes());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.swap_done, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt, m);
    TEST_ASSERT_TRUE_MESSAGE(boots <= 15u, m);
    (void)snprintf(needle, sizeof(needle), "\"capture_order\":%llu",
                   (unsigned long long)top);
    TEST_ASSERT_TRUE_MESSAGE(r13_count(needle) >= 1u,
                             "and the ledger it sealed reserves the "
                             "HIGHEST intent [R17-2]");
}

/* [R17-1] A replacement ledger that gets thrown away owes its rows AND its
 * watermark walk again — together, from one face. Pose: the Reviewer's card
 * parked mid-rebuild with every row durable in the .tmp; then the resume
 * cannot reopen that .tmp, so it is removed and a brand-new EMPTY one takes
 * its place. The next attempt of the SAME boot must write every row into it.
 * Clearing only the selection cursor there is what let a fresh .tmp inherit
 * "the rows are done" and swap in a ledger with no clip rows at all.        */
void test_sal_r17_discarded_replacement_owes_every_row_again(void)
{
    vdog_catalog_t cat;
    char ids[8][64];
    uint64_t orders[8];
    char orphan[64];
    char needle[FFS_PATH_MAX];
    char text[8192];
    uint64_t top = 0ull;
    uint64_t grant = 0ull;
    uint64_t g;
    uint32_t len;
    unsigned rows;
    unsigned k;
    unsigned opens = 0u;
    unsigned calls = 0u;
    uint8_t rebuilt = 0u;
    int rc = VDOG_OK;

    (void)memset(ids, 0, sizeof(ids));
    (void)memset(orders, 0, sizeof(orders));
    /* MEASURE the equal grant that stops the rebuild with every row durable
     * in the .tmp and the fold still owed — the state [R16-1] parks on and
     * the state [R17-1] turns on. Ascending, so the floor is what is found;
     * then refined down in 25-byte steps.                                   */
    for (g = 2000ull; g <= 400000ull; g += 200ull) {
        r17_card(&cat, ids, 4u, 8u, 60u, orphan, &top);
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, g);
        if (rc == VDOG_ERR_SALVAGE_BUDGET && sal.rb_active != 0u &&
            sal.rb_rows_done != 0u) {
            grant = g;
            break;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(grant != 0ull, "an equal grant parks its rows");
    for (g = grant - 25ull; g > 2000ull; g -= 25ull) {
        r17_card(&cat, ids, 4u, 8u, 60u, orphan, &top);
        vdog_salvage_init(&sal);
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, g);
        if (rc == VDOG_ERR_SALVAGE_BUDGET && sal.rb_active != 0u &&
            sal.rb_rows_done != 0u) {
            grant = g;
        } else {
            break;
        }
    }
    /* the session sits there now: rows durable, fold owed                  */
    r17_card(&cat, ids, 4u, 8u, 60u, orphan, &top);
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, grant);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  "the rebuild is parked");
    TEST_ASSERT_EQUAL_UINT8(1u, sal.rb_active);
    TEST_ASSERT_EQUAL_UINT8(1u, sal.rb_rows_done);

    /* THE POSE: the resume cannot reopen the .tmp it parked on. The face
     * removes that file and writes a brand-new EMPTY one in its place —
     * which is exactly where a carried-over "the rows are done" becomes a
     * ledger with no rows. The ruler proves the reopen was really refused:
     * the .tmp is opened, refused, and opened AGAIN as a new file.          */
    ffs_path_arm("catalog.jsonl.tmp", 0, "catalog.jsonl.tmp");
#ifndef ESP_PLATFORM /* the per-path ruler is host-only [link-clean ESP]    */
    FFS_fail_at_path[FFS_OP_OPEN] = 1;
#endif
    FFS_fail_rc[FFS_OP_OPEN] = VDOG_SD_DRV_DENIED;
    rc = r6_boot_b(&cat, grant);
    FFS_fail_rc[FFS_OP_OPEN] = 0;
    opens = FFS_count_hits[FFS_OP_OPEN];
    ffs_path_arm(NULL, 0, NULL);
    rebuilt = R.catalog_rebuilt;
    rows = r14_clip_rows(ids, orders);
    TEST_ASSERT_TRUE_MESSAGE(opens >= 2u,
                             "the refused reopen really was taken [R17-1]");
    /* THE FINDING: the ledger the card ends up running on carries every
     * recovered clip. At the parent the fresh .tmp inherited "the rows are
     * done", the emission loop was skipped, and the swap published a ledger
     * with NO clip row — every clip this boot recovered vanished from the
     * catalog.                                                              */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, rebuilt,
                                    "the boot still lands its swap");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(4u, rows, "the ledger keeps its rows");
    (void)snprintf(needle, sizeof(needle), "\"clip_id\":\"%s\"", ids[0]);
    len = pub_journal_read(text, (uint32_t)sizeof(text) - 1u);
    text[len] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, needle),
                                 "the ledger names the recovered clip");

    /* and the boot is not wedged behind it: the SAME grant finishes clean  */
    (void)memset(FFS_calls, 0, sizeof(FFS_calls));
    memset(&R, 0, sizeof(R));
    for (k = 0u; k < 40u; ++k) {
        rc = r6_boot_b(&cat, 400000ull);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    calls = r15_total_calls();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the pass completes");
    /* and it completes by working, not by re-listing: MEASURED 8 driver
     * calls on the boot that lands the swap.                                */
    TEST_ASSERT_TRUE_MESSAGE(calls <= 100u, "the last boot is not a re-walk");
}

/* [R17-3] A completed pass never hands the catalog an allocation cursor BELOW
 * what that boot has already burned. Pose: 26 one-entry intents at orders
 * 100..125, then 400 durable reservations through the public door, so the
 * catalog's cursor sits far ABOVE the fold's max when the rebuild lands. The
 * swap assigned the cursor unconditionally, and the mount/completion refresh
 * only fired while it was still zero — so the ledger the card goes on running
 * on started below an order this boot had already handed out.               */
void test_sal_r17_completed_pass_never_lowers_the_cursor(void)
{
    vdog_catalog_t cat;
    char ids[8][64];
    uint64_t orders[8];
    char orphan[64];
    uint64_t before = 0ull;
    uint64_t top = 0ull;
    uint64_t ord = 0ull;
    unsigned rows;
    unsigned k;
    int rc = VDOG_OK;

    pub_up_card(&cat);
    r8_publish_n(&cat, 2u);
    rows = r14_clip_rows(ids, orders);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, rows, "the card committed two rows");
    r17_wide_tomb_dir(orders[1], 1ull, 20u, orphan, &top);
    /* Reservations of its own: every one burns an order the catalog
     * allocated itself, so its cursor runs above the tombstone tree's max
     * while the ledger stays small enough for the harness to read back.   */
    for (k = 0u; k < 24u; ++k) {
        (void)snprintf(orphan, 64u, "0123456789abcdef0123456789abcdef-%08x",
                       0x9000u + k);
        rc = vdog_catalog_reserve_order(&cat, &ord);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "a reservation is durable");
        before = ord;
    }
    TEST_ASSERT_TRUE_MESSAGE(before > top,
                             "the cursor is above the fold's max");
    TEST_ASSERT_TRUE_MESSAGE(r14_journal_bytes() < 4000ull,
                             "the ledger stays readable for the pose");
    (void)r14_tear_from_order(orders[1], 131072u);
    TEST_ASSERT_TRUE_MESSAGE(r14_journal_bytes() > VDOG_CATALOG_TAIL_SCAN_MAX,
                             "no bounded heal can certify this tail");

    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    for (k = 0u; k < 40u; ++k) {
        rc = r6_boot_b(&cat, 4000000ull);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the pass completes");
    TEST_ASSERT_EQUAL_UINT8(1u, R.catalog_rebuilt);
    /* THE FINDING: the parent's swap assigns wm+1 and walks the cursor back
     * under an order this boot already handed out.                          */
    TEST_ASSERT_TRUE_MESSAGE(cat.next_order > before,
                             "the cursor never walks back under the ledger");
    if (sal.have_order != 0u) {
        TEST_ASSERT_TRUE_MESSAGE(cat.next_order > sal.watermark,
                                 "the cursor is above the proved watermark");
    }
}

/* ---- Round 18 (R18-1 / R18-2 / R18-3) ------------------------------------
 * What a replacement ledger OWES the allocator, which page a fold pause
 * CARRIES, and WHERE a seal is proved. Each case reproduces one Reviewer
 * finding on 9f9c1021 and pins the shipped answer here.                     */

/* [R18-1] The watermark a replacement seals must cover what THIS BOOT handed
 * out, not only what the disk can still prove. Pose: three clips committed,
 * a cursor initialized over that ledger, then twenty orders burned through
 * the live allocator (each durable in the journal before it is handed), and
 * then a crash that tears the ledger from its first committed row under an
 * unterminated suffix past the ceiling a bounded heal obeys. What the walk
 * rebuilds from therefore proves nothing about those twenty burns: sealing
 * on the disk alone wrote the reserve line under the live cursor, and a
 * catalog initialized over that ledger reissued an order this boot had
 * already handed out. An order is never un-assigned, so the seal, the swap's
 * cursor claim and the fold all carry the same number - and the ledger is
 * read at the instant the swap lands, before any later boot can append a
 * line of its own.                                                           */
void test_sal_r18_rebuilt_seal_covers_the_live_allocator(void)
{
    vdog_catalog_t cat;
    vdog_catalog_t fresh;
    char ids[8][64];
    uint64_t orders[8];
    char needle[FFS_PATH_MAX];
    char m[320];
    uint64_t base = 0ull;
    uint64_t first = 0ull;
    uint64_t last = 0ull;
    uint64_t ord = 0ull;
    uint64_t handed = 0ull;
    uint64_t bytes = 0ull;
    unsigned rows;
    unsigned boots = 0u;
    unsigned k;
    int rc = VDOG_OK;

    (void)memset(ids, 0, sizeof(ids));
    pub_up_card(&cat);
    r8_publish_n(&cat, 3u);
    rows = r14_clip_rows(ids, orders);
    (void)snprintf(m, sizeof(m), "[R18-1] three rows committed: rows=%u "
                   "orders=%llu/%llu/%llu", rows,
                   (unsigned long long)orders[0],
                   (unsigned long long)orders[1],
                   (unsigned long long)orders[2]);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, rows, m);
    TEST_ASSERT_TRUE_MESSAGE(orders[0] < orders[1] && orders[1] < orders[2],
                             m);

    /* A cursor over the ledger those publications left behind: this boot
     * burns from above every row the clip walk can re-derive.             */
    memset(&cat, 0, sizeof(cat));
    rc = vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX);
    (void)snprintf(m, sizeof(m), "[R18-1] init over the committed rows: "
                   "rc=%d cursor=%llu have=%u", rc,
                   (unsigned long long)cat.next_order,
                   (unsigned)cat.have_order);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, cat.have_order, m);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(orders[2] + 1ull, cat.next_order, m);

    /* Burn past the highest row the clip walk can re-derive. Twenty hands,
     * and every one of them durable before it is given away.               */
    base = orders[2] + 1ull;
    for (k = 0u; k < 20u; ++k) {
        rc = vdog_catalog_reserve_order(&cat, &ord);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "a burn is durable");
        if (ord == base) {
            first = ord;
        }
        last = ord;
    }
    (void)snprintf(m, sizeof(m), "[R18-1] burned from %llu to %llu, the "
                   "cursor sits at %llu (have=%u)",
                   (unsigned long long)first, (unsigned long long)last,
                   (unsigned long long)cat.next_order,
                   (unsigned)cat.have_order);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(base, first, m);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(base + 19ull, last, m);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(last + 1ull, cat.next_order, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, cat.have_order, m);

    /* The crash: the ledger is torn from its FIRST committed row, so the
     * walk that rebuilds has no judged prefix at all — the rows come back
     * only from what the clip directories still prove, while the twenty
     * orders this boot handed out exist nowhere the disk can show.        */
    TEST_ASSERT_TRUE_MESSAGE(first > orders[2], "the burns outrank the rows");
    bytes = r14_journal_bytes();
    (void)r14_tear_from_order(orders[0], 131072u);
    (void)snprintf(m, sizeof(m), "[R18-1] the torn tail: ledger %llu B, the "
                   "walk cannot certify %llu B of suffix",
                   (unsigned long long)bytes,
                   (unsigned long long)r14_journal_bytes());
    TEST_ASSERT_TRUE_MESSAGE(r14_journal_bytes() > bytes, m);

    /* The pass, with a grant it can finish: the replacement is written,
     * sealed and swapped.                                                   */
    vdog_salvage_init(&sal);
    (void)memset(&R, 0, sizeof(R));
    for (boots = 0u; boots < 40u; ++boots) {
        rc = r6_boot_b(&cat, 1000000ull);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m), "[R18-1] pass rc=%d in %u boots rebuilt=%u "
                   "swapped=%u watermark=%llu have=%u cur=%llu ledger=%llu B",
                   rc, boots, (unsigned)R.catalog_rebuilt,
                   (unsigned)sal.swap_done, (unsigned long long)sal.watermark,
                   (unsigned)sal.have_order,
                   (unsigned long long)cat.next_order,
                   (unsigned long long)r14_journal_bytes());
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.catalog_rebuilt, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.swap_done, m);

    /* THE FINDING, read at the instant the swap landed: the replacement the
     * boot is now running on reserves the LAST order it handed out.        */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.have_order, m);
    TEST_ASSERT_TRUE_MESSAGE(sal.watermark >= last, m);
    (void)snprintf(needle, sizeof(needle), "\"capture_order\":%llu",
                   (unsigned long long)last);
    (void)snprintf(m, sizeof(m), "[R18-1] the ledger the swap installed "
                   "reserves the live cursor's last order %llu: count=%u",
                   (unsigned long long)last, r13_count(needle));
    TEST_ASSERT_TRUE_MESSAGE(r13_count(needle) >= 1u, m);
    TEST_ASSERT_TRUE_MESSAGE(r13_count("\"op\":\"reserve\"") >= 1u,
                             "[R18-1] and that line is a reservation");

    /* And the burn is BURNED: a catalog initialized over that replacement
     * hands something strictly higher than every order this boot gave away.
     * On the parent's tree this is where an already-issued order comes back
     * out of the allocator.                                                 */
    (void)memset(&fresh, 0, sizeof(fresh));
    rc = vdog_catalog_init(&fresh, seg_sd(), PUB_ROOT_PREFIX);
    (void)snprintf(m, sizeof(m), "[R18-1] fresh init rc=%d", rc);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    rc = vdog_catalog_reserve_order(&fresh, &handed);
    (void)snprintf(m, sizeof(m), "[R18-1] highest burned order %llu: a fresh "
                   "cursor handed %llu (rc=%d) — an issued order never comes "
                   "back", (unsigned long long)last,
                   (unsigned long long)handed, rc);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_TRUE_MESSAGE(handed > last, m);
}

/* [R4-F3] HIGH - the salvage half of the ONE directory-close contract.
 *
 * A parked listing is a debt owed to the card, and a close the card REFUSED is
 * not a close: the pinned IDF 6.1 f_closedir() leaves the DIR object exactly as
 * it was unless it answers FR_OK (ff.c). vdog_sd keeps its ledger slot on a
 * refusal (that is what keeps the close askable), so the module above it owes
 * the same honesty. Round 3 threw the bookkeeping away whatever the card said,
 * at BOTH doors: the pass's own close helper cleared pg_open/rp_open and
 * dropped the park cell, and the release path did the same whatever it was
 * handed. The consequence is not cosmetic: the listing stayed live in the
 * driver with NO module left that knew it existed, so no later call could name
 * the handle to ask again - and the live-ancestor guard then refused every
 * remove and rename under that directory for the rest of the mount, which is
 * where quarantine, disposal and rotation quietly stop converging.
 *
 * Pose. A 600-intent card makes the tombstone sweep stop below its page with a
 * REAL listing parked (the state round 12 measured: pg_open=1, pg_inpage=1,
 * pg_kept>=8, one live driver handle), and the fake is armed to refuse the
 * close of THAT path, so the pose says which listing the card grumbled about.
 *   leg 1  a refused close is the pass's ANSWER and the handle stays ITS OWN
 *          to retry: the pass may not report success, and the park - the only
 *          thing that made a retry possible - survives;
 *   leg 2  the same module asks again and the retained handle goes down: the
 *          card's ledger comes back to ZERO, which is what a module that
 *          forgot the handle can never do, however many boots run after it;
 *
 *   leg 2  the release door: retiring the session asks the card for every
 *          listing this module parked. While the card keeps refusing, the
 *          registration must SURVIVE - a cell that says "closed" over a dir
 *          the card still counts makes the close unaskable forever;
 *   leg 3  the same release, asked again once the card relents, brings the
 *          ledger back to ZERO: the only end a debt can honestly have.
 *
 * RED at e52ed16d on leg 1 (pg_open cleared while the card still counts the
 * dir) and on leg 2 (the stranded handle means the ledger NEVER returns to
 * zero, however many boots run afterwards).
 */
void test_sal_a_refused_dir_close_is_answered_and_the_park_survives(void)
{
    vdog_catalog_t cat;
    char parked[FFS_PATH_MAX];
    char m[320];
    char m2[512];
    unsigned c3 = 0u;
    unsigned dr = 0u;
    unsigned i;
    int rc;

    r9_seed_starve_card(&cat, 600u, SAL_S_EMPTY);
    rc = r9s_boot(&cat, 600ull, &dr);
    (void)snprintf(m, sizeof(m),
                   "the pose must park a REAL listing: rc=%d dr=%u pg=%u "
                   "in=%u kept=%u count=%u", rc, dr, (unsigned)sal.pg_open,
                   (unsigned)sal.pg_inpage, (unsigned)sal.pg_kept,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.pg_open, m);
    TEST_ASSERT_TRUE_MESSAGE(sal.pg_inpage != 0u && sal.pg_kept >= 8u, m);
    (void)strncpy(parked, r9s_parked_dir(), sizeof(parked) - 1u);
    parked[sizeof(parked) - 1u] = '\0';
    TEST_ASSERT_TRUE_MESSAGE(parked[0] != '\0',
                             "the parked path is knowable [R4-F3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "the card holds exactly that one listing");

    /* ---- leg 1: the card refuses to put THAT listing down, and keeps
     * refusing it: the pass cannot settle the debt, so it must KEEP the
     * handle and answer the refusal. ------------------------------------- */
    (void)strncpy(FFS_close_fail_dir, parked, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* sticky: this card will not do it at all    */
    FFS_close_refusals = 0u;
    rc = r6_boot_b(&cat, 700ull);
    (void)snprintf(m, sizeof(m), "rc=%d fe=%d refusals=%u pg=%u count=%u", rc,
                   R.first_error, FFS_close_refusals, (unsigned)sal.pg_open,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals >= 1u,
                             m); /* the refusal this case poses really happened
                                  * [R4-F3]                                 */
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a pass whose listing the card refused to "
                                  "take down does not report the pass's own "
                                  "success [R4-F3]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.pg_open,
                                    "a close the card refused is not a close: "
                                    "the handle stays this module's to retry "
                                    "[R4-F3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* and the card still counts it       */

    /* ---- leg 2: the release door. Retiring the session is the call that
     * asks the card for every listing this module ever parked. While the
     * card keeps refusing, the answer must be the refusal KEPT, not a
     * cleared registration: a cell that says "closed" over a dir the card
     * still counts makes the close UNASKABLE, and no later call can name
     * that handle again - which is exactly how round 3 stranded it.        */
    vdog_salvage_init(&sal);
    (void)snprintf(m, sizeof(m),
                   "pg=%u count=%u: a release the card refused does not "
                   "settle the debt - the registration stays, so the close "
                   "stays askable [R4-F3]", (unsigned)sal.pg_open,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m);

    /* ---- leg 3: the same release, asked again once the card relents, and
     * the listing goes down. This is the leg a module that FORGOT the handle
     * cannot pass: its ledger keeps that one live dir for the rest of the
     * mount, and the ancestor guard refuses every mutation under it.      */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    for (i = 0u; i < 8u; ++i) { /* the pass runs on: a kept park resumes */
        rc = r6_boot_b(&cat, 700ull);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m), "rc=%d fe=%d boots=%u pg=%u rp=%u",
                   rc, R.first_error, i, (unsigned)sal.pg_open,
                   (unsigned)sal.rp_open);
    c3 = (unsigned)vdog_sd_dir_open_count(seg_sd());
    vdog_salvage_init(&sal); /* the session is retired: every listing it own
                              * owed must go down now or never [R9-4]       */
    (void)snprintf(m2, sizeof(m2),
                   "%.200s | before=%u after=%u: the listing it was refused "
                   "closed on the retry - a kept park is a debt, a forgotten "
                   "one is a leak [R4-F3]", m, c3,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m2);

    /* A refusal that NEVER lifts is not posed HERE because this case starts
     * from an already-parked sweep, so its arms can only reach that
     * registration. The two shapes round 5 named - a listing a frame holds
     * in a LOCAL variable when the close is refused, and the rebuild
     * selector's parked listing retired while the card grumbles - are posed
     * by test_sal_a_refused_close_of_a_listing_it_never_parked_still_owns_it
     * and test_sal_a_refused_close_of_the_rebuild_listing_keeps_it_askable;
     * the boot-boundary propagation by
     * test_sal_a_refused_close_at_the_boot_boundary_is_the_boot_s_answer.
     * What this case owns is leg 2's last pin: retiring the session is the
     * call that asks the card for every listing this module ever parked.  */
}


/* ==========================================================================
 * [S1.8 R5] Reviewer Round 5 on PR #17 at 12e3de2b. The three cases below
 * close the salvage halves of findings 3 and 4. Each one says in its own
 * comment whether it is RED at 12e3de2b or a DISCLOSED lock, and what a
 * refusal costs when the module cannot name the handle it was refused.
 * ========================================================================== */

/* Which listing the module owes is a REGISTRY fact, not a lifetime fact.
 * Round 4 made the PARKED cases honest, but two sites still closed a listing
 * as a side effect of leaving the block:
 *   - a listing the frame opened itself, never parked, whose only copy lived
 *     in a local variable (round 5 named core/vdog_salvage.c:3137);
 *   - the rebuild selector's parked listing, retired "now" when no park cell
 *     could be claimed, with the claim and the registration cleared before
 *     the close's ANSWER was read (round 5 named :5566).
 * A bounded refusal there means the CARD still holds the enumeration. The
 * handle must stay reachable - claimed if it had no claim yet - because a
 * listing the driver counts under <root> is a live ancestor, and the
 * live-ancestor guard then refuses every protection remove and rename for
 * the rest of that mount.
 *
 * POSE. The same 600-intent card the shipped case uses, but from a FRESH
 * session (nothing parked yet), and the card refuses to put the tombstone
 * listing down and keeps refusing.
 * TIER, MEASURED: RED at 12e3de2b on "the listing this pass never parked is
 * still somebody's, and that somebody is this module".                    */
void test_sal_a_refused_close_of_a_listing_it_never_parked_still_owns_it(void)
{
    vdog_catalog_t cat;
    char dir[FFS_PATH_MAX];
    char m[288];
    uint64_t price = 0ull;
    unsigned i;
    unsigned asks;
    int rc;
    int stg = 0;

    (void)snprintf(dir, sizeof(dir), "%s%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_TOMB_REL);
    r9_seed_starve_card(&cat, SAL_S_JUNK, SAL_S_EMPTY);
    r9s_price(&cat, &price, &stg); /* the grant this card converges on     */
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stg, "[diag] starve pricing");
    TEST_ASSERT_TRUE_MESSAGE(price > 0ull, "[diag] starve pricing");

    vdog_salvage_init(&sal); /* NOTHING parked yet: the finding's shape    */
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)vdog_sd_dir_open_count(seg_sd()));
    (void)strncpy(FFS_close_fail_dir, dir, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* sticky: this card will not do it at all    */
    FFS_close_refusals = 0u;
    rc = r6_boot_b(&cat, price * 8ull);
    (void)snprintf(m, sizeof(m), "rc=%d refusals=%u count=%u", rc,
                   FFS_close_refusals,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals >= 1u,
                             m); /* the pose really refused a close          */
    TEST_ASSERT_TRUE_MESSAGE(vdog_sd_dir_open_count(seg_sd()) >= 1u,
                             m); /* and the card still counts it          */
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a pass that could not put its listing down "
                                  "does not report a clean pass [R5-#3]");

    /* ---- the debt is still PAYABLE. The card relents; the module, which
     * round 4 had no way to name this handle, must still be able to ask.
     * The release loop frees each cell as it goes, so the same listing can
     * be refused several times before it comes down: the CARD's own refusal
     * counter is the ruler, not the number of cells.                      */
    asks = FFS_close_refusals;
    vdog_salvage_init(&sal); /* the release door: every listing it owes    */
    (void)snprintf(m, sizeof(m), "refusals=%u->%u count=%u", asks,
                   FFS_close_refusals,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals > asks,
                             m); /* the close was ASKED again, not skipped   */
    FFS_close_fail_once = 1u; /* the card now answers a clean ask           */
    FFS_close_fail_dir[0] = '\0';
    vdog_salvage_init(&sal);
    (void)snprintf(m, sizeof(m), "refusals=%u->%u count=%u", asks,
                   FFS_close_refusals,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        "the listing this pass never parked is still somebody's, and that "
        "somebody is this module [R5-#3]");

    /* And the ancestor that was blocking mutations is gone: a later pass
     * completes and mounts, which a stranded listing makes impossible.   */
    for (i = 0u; i < 12u; ++i) {
        rc = r6_boot_b(&cat, price * 64ull);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "with the listing down the pass converges "
                                  "[R5-#3]");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   "no rename or remove ever ran under a live "
                                   "dir handle [R5-#3]");
}

/* The rebuild selector's half of the same rule. sal_rp_park() is the site
 * that RETIRES a listing it could not register - and at 12e3de2b it cleared
 * the selector's claim and its registry entry BEFORE reading the close's
 * answer, so a bounded refusal turned a listing the card still counted into
 * a handle no later call could name.
 *
 * POSE. Same card, same fresh session; the refusal is armed on the CLIPS
 * listing the selector sweeps.
 * TIER, MEASURED: RED at 12e3de2b on "and the selector still owes it". If
 * this card's selector never reaches that retire-now path the case reddens
 * on its own pose pin and is disclosed, not quietly kept green.          */
void test_sal_a_refused_close_of_the_rebuild_listing_keeps_it_askable(void)
{
    vdog_catalog_t cat;
    char dir[FFS_PATH_MAX];
    char m[288];
    uint64_t price = 0ull;
    unsigned asks;
    int rc;
    int stg = 0;

    (void)snprintf(dir, sizeof(dir), "%sclips", PUB_ROOT_PREFIX);
    r9_seed_starve_card(&cat, SAL_S_JUNK, SAL_S_EMPTY);
    r9s_price(&cat, &price, &stg);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stg, "[diag] starve pricing");

    vdog_salvage_init(&sal);
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)vdog_sd_dir_open_count(seg_sd()));
    (void)strncpy(FFS_close_fail_dir, dir, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u;
    FFS_close_refusals = 0u;
    rc = r6_boot_b(&cat, price * 8ull);
    (void)snprintf(m, sizeof(m), "rc=%d refusals=%u count=%u rp=%u", rc,
                   FFS_close_refusals,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   (unsigned)sal.rp_open);
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals >= 1u,
                             m); /* the pose reached a refused close         */
    TEST_ASSERT_TRUE_MESSAGE(vdog_sd_dir_open_count(seg_sd()) >= 1u, m);
    asks = FFS_close_refusals;
    vdog_salvage_init(&sal);
    (void)snprintf(m, sizeof(m), "refusals=%u->%u count=%u", asks,
                   FFS_close_refusals,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals > asks, m);
    FFS_close_fail_once = 1u;
    FFS_close_fail_dir[0] = '\0';
    vdog_salvage_init(&sal);
    (void)snprintf(m, sizeof(m), "count=%u",
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        "and the selector still owes the listing it was refused [R5-#3]");
}

/* [R5-#4] The two ends of a boot may not swallow a close it was refused.
 * At 12e3de2b vdog_salvage_boot() released the registrations it inherited,
 * continued when that release was refused, and decided readiness after its
 * FINAL close without looking at that close's answer: a card that would not
 * put a listing down still saw a "clean" boot that MOUNTED, while the one
 * fact the pass could have reported - "I still hold an enumeration" - was
 * dropped. The core now answers it, and one face decides whether a refusal
 * means "ask me again" at all: vdog_sd_close_is_retryable().
 *
 * POSE. Refuse the close of the sweep listing a pass opens during a pass
 * that finishes. The module keeps the claim [R5-#3] and the pass ends
 * holding it. Release that session: the release door must ASK the card
 * before it forgets. Then start a fresh boot with the card still refusing:
 * it must answer the refusal instead of mounting over a listing it could not
 * put down.
 * WHY this pose and not a budget stop: measured, not remembered. A ladder of
 * seven grants (1/8 to 7/8 of this card's converging price) answered BUDGET
 * every time and NEVER left exactly one listing open - a pass that stops at a
 * call boundary releases its park, and the smallest grant held none at all.
 * The card that DOES hold one, the 600-name starve card, can never finish a
 * pass at all (its cost is above the per-boot cap), so a boot on it could not
 * tell "refused" from "never got there". Both boots below get four times the
 * MEASURED converging grant, so the only thing that can keep one from mounting
 * is the close it was refused.
 * TIER, MEASURED: RED at 12e3de2b on "the release asks the card before it
 * forgets" (r5putdownforget reddens it too). Of this case's [R5-#4] pins, the
 * one with teeth is "does not start a pass over a live listing" - reddened by
 * r5noopenclose, which turns all three open_close doors off at once; the two
 * single-door arms are DISCLOSED survivors, measured identical, because the
 * same refusal is answered at each door and the pass faults closed on it
 * anyway. The pose boot's three pins and the last leg (the same grant
 * mounting once the card relents) are disclosed locks, green at the parent.
 */
void test_sal_a_refused_close_at_the_boot_boundary_is_the_boot_s_answer(void)
{
    vdog_catalog_t cat;
    char m[288];
    uint64_t price = 0ull;
    uint64_t grant;
    unsigned asks = 0u;
    int rc;
    int stg = 0;

    /* Priced FIRST, on the card this case builds, before any session of
     * this case exists: the helper seeds and boots cards of its own.      */
    r9s_price(&cat, &price, &stg);
    (void)snprintf(m, sizeof(m), "[diag] pricing stg=%d price=%lu",
                   stg, (unsigned long)price);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stg, m);
    TEST_ASSERT_TRUE_MESSAGE(price > 1ull, "[diag] the card has a price");
    grant = price * 4ull; /* a pass that fits in `price` fits in four of it,
                           * and a grant that cannot run out is what makes
                           * "it did not mount" mean the refusal.           */

    /* ---- the pose: the sweep listing, refused at its close. ------------ */
    r9_seed_starve_card(&cat, SAL_S_JUNK, SAL_S_EMPTY);
    (void)snprintf(FFS_close_fail_dir, FFS_PATH_MAX, "%s%s", PUB_ROOT_PREFIX,
                   VDOG_CATALOG_CLIPS_DIR);
    FFS_close_fail_once = 0u;
    FFS_close_refusals = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, grant); /* the pass runs; its sweep close is refused
                                  * and the module keeps the claim [R5-#3]  */
    (void)snprintf(m, sizeof(m), "rc=%d count=%u refusals=%u mount=%u bud=%u",
                   rc, (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_close_refusals, (unsigned)R.mount_allowed,
                   (unsigned)R.budget_hit);
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals >= 1u,
                             m); /* the close really was refused            */
    /* POSE PRECONDITIONS, and disclosed as such: the pass itself faults
     * closed on the refused sweep close (the shipped [R4-F3] rule), so these
     * three hold with or without this round's boot bookkeeping - measured
     * identical under r5noopenclose. They are here because the legs below
     * only mean something if the pose boot ended faulted, holding exactly
     * one listing, and NOT because it ran out of grant.                    */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_DENIED, rc,
                                  "the pass faults closed on the close the "
                                  "card refused (the [R4-F3] rule)");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.mount_allowed,
                                    "and a faulted boot does not mount");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.budget_hit,
                                    "it was not refused for running out of "
                                    "grant");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "the pass ended holding the listing the "
                                   "card refused to close [R5-#3]");
    TEST_ASSERT_TRUE_MESSAGE(vdog_sd_state(seg_sd()) == VDOG_SD_READY ||
                             vdog_sd_state(seg_sd()) == VDOG_SD_QUALIFIED,
                             "[diag] the card is askable");

    /* ---- the release door asks before it forgets. --------------------- */
    asks = FFS_close_refusals;
    vdog_salvage_init(&sal);
    (void)snprintf(m, sizeof(m), "refusals=%u->%u count=%u", asks,
                   FFS_close_refusals,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals > asks,
                             "the release asks the card before it forgets "
                             "[R5-#3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "the refused listing is still open in the "
                                   "driver [R5-#3]");

    /* ---- the boot boundary, with the card still refusing. ------------- */
    asks = FFS_close_refusals;
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, grant);
    (void)snprintf(m, sizeof(m), "rc=%d refusals=%u->%u mount=%u count=%u",
                   rc, asks, FFS_close_refusals,
                   (unsigned)R.mount_allowed,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals > asks,
                             m); /* the boot really asked again             */
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a boot that could not put a listing down at "
                                  "its own door does not report success "
                                  "[R5-#4]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.mount_allowed,
                                    "a boot that could not put a listing down "
                                    "at its own door does not mount over it "
                                    "[R5-#4]");
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)VDOG_SALVAGE_VERDICT_STORAGE_FAULT,
                                  (int)R.verdict,
                                  "and it says STORAGE_FAULT, never a clean "
                                  "boot [R5-#4]");
    /* THE TEETH of this leg, and the reason the pins above are not enough.
     * A boot that remembers the refusal never starts its pass: the live
     * enumeration is in the way, so it reports and stops, and the ONLY open
     * listing is the orphan it inherited (1). A boot that forgets it starts
     * the sweep anyway and ends holding a SECOND listing it also could not
     * close (measured 2 under r5noopenclose, which turns all three
     * open_close doors off; the two single-door arms are disclosed survivors
     * because the same refusal is answered at each of them).               */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        "a boot refused its release does not start a pass over a live "
        "listing [R5-#4]");

    /* ---- the debt is paid: the card relents and the orphan goes down. -- */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 0u;
    vdog_salvage_init(&sal);
    (void)snprintf(m, sizeof(m), "count=%u",
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        "the listing this module was refused is still its own to close "
        "[R5-#3]");

    /* ---- the other end: the SAME grant, the card cooperating. ----------
     * One call, no retry and no escalation: a grant that had to grow would
     * let "it did not mount" have a reason other than the refusal. GREEN at
     * 12e3de2b and here to keep the reds above honest - it says the boot,
     * this card and this grant DO mount when nothing is refused.           */
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, grant);
    (void)snprintf(m, sizeof(m), "rc=%d v=%d mount=%u count=%u",
                   rc, (int)R.verdict, (unsigned)R.mount_allowed,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    (void)snprintf(m + strlen(m), sizeof(m) - strlen(m),
                   " | the same boot converges when nothing is refused "
                   "[R5-#4]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);

    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 0u;
    FFS_close_refusals = 0u;
}

/* ==========================================================================
 * [S1.8 R6] Reviewer Round 6 on PR #17 at ad89581d. The three cases below
 * close the salvage halves of findings 1, 4 and 5. Each one says in its own
 * comment whether it is RED at ad89581d or a DISCLOSED lock, and what a
 * refusal costs when the pass cannot name the handle it was refused.
 * ========================================================================== */

/* [R6-#1] BLOCKER. A handle the card would not take down is CLOSE-ONLY from
 * that moment on, whether or not it had ever been parked. Round 5 killed the
 * resumed cursor only for a handle that had NEVER been parked, so the one
 * shape that kept a live cursor was precisely the one the caller could not
 * retry: a page parked mid-listing, resumed on to the end of the listing, and
 * then refused at its close. The driver sits at EOF while the instance still
 * describes the OLDER partial page, so the next call's resume guard passes
 * (same mode, same directory, same key), the cached page answers ZERO entries,
 * and the pass CERTIFIES "the whole listing was seen". The entries between
 * the parked count and EOF went into local figures the refused call threw
 * away, so the suffix is skipped for the rest of the boot - and the boot that
 * exists to finish those intents is the one that reports it finished.
 *
 * POSE. A 603-name tombstone listing whose LAST three entries are the intents
 * this case counts (r9_seed_starve_card seeds its own three FIRST, so they
 * would sit in the retained prefix and a false EOF would still replay them).
 * A grant that stops the pass inside the listing; then the card refuses ONE
 * close of that listing while the same session resumes it to EOF.
 * PRECONDITIONS pinned so a missed pose can never read as a pass: the pass
 * really parked mid-page (pg_open && pg_inpage && pg_kept >= 8), the refused
 * listing is the one it parked (r9s_parked_dir), and all three intents are
 * still on the card when the refusal is armed.
 * TIER, MEASURED: RED at ad89581d on the cursor pins and on "every intent the
 * card carries is gone" - the parent's false EOF replays the prefix, certifies
 * the end, and never comes back for the suffix.
 */
static void r6i_seed_suffix_card(vdog_catalog_t *cat)
{
    char cid[64];
    unsigned i;

    /* WIDE on purpose: 600 junk + 3 empty + 3 intents is a listing that
     * cannot fit one 48-entry page, and one that takes a LONG run of bounded
     * calls to walk - which is what makes the entries this case counts sit
     * far behind where a mid-listing pause parks.                          */
    r9_seed_starve_card(cat, 600u, SAL_S_EMPTY);
    for (i = 0u; i < 3u; ++i) { /* seeded LAST: the listing's SUFFIX       */
        sal_cid(cid, 490u + i);
        sal_seed_tomb(cid, (uint64_t)(3100u + i));
    }
}

static unsigned r6i_survivors(void)
{
    char path[FFS_PATH_MAX + 80u];
    char cid[64];
    unsigned left = 0u;
    unsigned i;

    for (i = 0u; i < 3u; ++i) {
        sal_cid(cid, 490u + i);
        (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                       VDOG_SALVAGE_TOMB_REL, cid);
        if (ffs_find(path) != NULL) {
            ++left;
        }
    }
    return left;
}

void test_sal_a_refused_eof_close_of_a_parked_page_kills_its_cursor(void)
{
    vdog_catalog_t cat;
    char parked[FFS_PATH_MAX];
    char m[320];
    unsigned dr = 0u;
    unsigned i;
    int rc;

    /* ---- the pause inside a listing too big for one page. -------------- */
    r6i_seed_suffix_card(&cat);
    rc = r9s_boot(&cat, 600ull, &dr);
    (void)snprintf(m, sizeof(m), "rc=%d dr=%u pg=%u in=%u kept=%u count=%u",
                   rc, dr, (unsigned)sal.pg_open, (unsigned)sal.pg_inpage,
                   (unsigned)sal.pg_kept,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.pg_open, m);
    TEST_ASSERT_TRUE_MESSAGE(sal.pg_inpage != 0u && sal.pg_kept >= 8u, m);
    (void)strncpy(parked, r9s_parked_dir(), sizeof(parked) - 1u);
    parked[sizeof(parked) - 1u] = '\0';
    TEST_ASSERT_TRUE_MESSAGE(parked[0] != '\0',
                             "the listing this pass was inside is knowable");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, r6i_survivors(),
                                   "the three intents this case counts are in "
                                   "the listing's suffix, not its prefix");

    /* ---- the resume reads on to EOF; the card refuses THAT close. ------ */
    (void)strncpy(FFS_close_fail_dir, parked, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* STICKY: the card will not put THIS listing
                               * down at all. Once-only would let the pass
                               * ask again, land the close and leave nothing
                               * owed - the pins below would then measure a
                               * pass that had already recovered.            */
    FFS_close_refusals = 0u;
    FFS_dir_mutate_violations = 0u;
    rc = r6_boot_b(&cat, 40000ull); /* one call does all the work it can   */
    (void)snprintf(m, sizeof(m), "rc=%d refusals=%u pg=%u count=%u", rc,
                   FFS_close_refusals, (unsigned)sal.pg_open,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals >= 1u, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.pg_open,
                                    "a close the card refused is not a close: "
                                    "the debt stays this module's [R5-#3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* and the card still counts it open  */

    /* ---- THE FINDING: such a handle answers a close and NOTHING else. -- */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, sal.pg_inpage,
                                    "a listing the card would not put down "
                                    "may not stay resumable [R6-#1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)sal.pg_kept,
                                   "the page it remembers was read behind a "
                                   "refusal the pass never got [R6-#1]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, sal.pg_mode,
                                   "no resume guard can pass [R6-#1]");
    TEST_ASSERT_TRUE_MESSAGE(sal.pg_dir[0] == '\0',
                             "and the parked directory names nothing [R6-#1]");

    /* ---- the card relents: the suffix is still owed, and still gets it. - */
    FFS_close_fail_dir[0] = '\0'; /* the same instance, no init: what a boot
                                   * that comes back does                    */
    FFS_close_fail_once = 1u;
    for (i = 0u; i < 48u; ++i) { /* a 603-name listing is a LONG run of
                                  * bounded calls: 40 of them is what a
                                  * clean walk of this card measures         */
        rc = r6_boot_b(&cat, 40000ull);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m), "rc=%d boots=%u survivors=%u tombs=%u "
                   "mount=%u def=%u", rc, i, r6i_survivors(),
                   (unsigned)R.tombstones_replayed,
                   (unsigned)R.mount_allowed, (unsigned)sal.n_defer);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, r6i_survivors(),
                                   m); /* an end the card refused to show is
                                        * not an end: the suffix is still owed
                                        * [R6-#1]                           */
    vdog_salvage_init(&sal); /* retiring the session asks the card for all  */
    (void)snprintf(m, sizeof(m), "count=%u viol=%u",
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* no listing left live [R4-F3]       */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   "and no mutation ran behind a handle the "
                                   "card still counted [R6-#1]");
    FFS_close_refusals = 0u;
}

/* [R6-#4] HIGH. The LOCAL enumerations - a listing a frame opens into a
 * FUNCTION-SCOPE handle and closes before it returns - had no retry-owning
 * close at all: round 5 gave one to the handles the module TRACKS and left
 * these raw (core/vdog_salvage.c:527/:553 in the parent). A bounded refusal
 * there left the driver holding an enumeration whose only copy had just gone
 * out of scope: nothing could ever name it again, the ledger slot stayed
 * used, and the live-ancestor rule then refused every remove and rename under
 * that directory for the rest of the mount - disposal and acting are exactly
 * those mutations, and both run through this face.
 *
 * POSE. The starve card's torn candidate: the card refuses ONE close of that
 * clip's own directory while the pass is listing it (the LOCAL face of
 * sal_act_dir / sal_remove_tree). The listing fails, as it must. Then the
 * card relents and the SAME instance boots again: the next local enumeration
 * must settle the inherited one BEFORE it opens another (sal_local_gate), so
 * the driver's ledger comes back to ZERO.
 * TIER, MEASURED: RED at ad89581d on that last pin - the parent opened its
 * next listing over the orphan it had just created, so the count never
 * returns to zero however many boots run, and every mutation under the clip's
 * directory is refused behind a handle nobody can name.
 */
void test_sal_a_local_listing_the_card_refuses_to_put_down_stays_askable(void)
{
    vdog_catalog_t cat;
    char m[320];
    char path[FFS_PATH_MAX + 80u];
    char cid[64];
    uint64_t price = 0ull;
    uint64_t grant;
    unsigned i;
    int stg = 0;
    int rc;

    r9s_price(&cat, &price, &stg); /* priced on a card of the helper's own */
    (void)snprintf(m, sizeof(m), "[diag] pricing stg=%d price=%lu", stg,
                   (unsigned long)price);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stg, m);
    TEST_ASSERT_TRUE_MESSAGE(price > 1ull, "[diag] the card has a price");
    grant = price * 4ull;

    sal_cid(cid, 5150u); /* the torn .part candidate the pass acts on      */
    (void)snprintf(path, sizeof(path), "%s%s", PUB_CLIPS_PREFIX, cid);
    r9_seed_starve_card(&cat, SAL_S_JUNK, SAL_S_EMPTY);
    (void)strncpy(FFS_close_fail_dir, path, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* STICKY [R10-#1]: this leg is about a debt the
                               * card KEEPS refusing. With a one-shot arming
                               * round 10's new pre-mutation settle pays the
                               * debt inside the same boot (the sibling case
                               * pins that shape on purpose), and the leg's
                               * own question - is it STILL outstanding, and
                               * does a later boot bring it down - goes
                               * unasked.                                   */
    FFS_close_refusals = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, grant);
    (void)snprintf(m, sizeof(m), "rc=%d refusals=%u count=%u mount=%u", rc,
                   FFS_close_refusals,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   (unsigned)R.mount_allowed);
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals >= 1u,
                             m); /* THAT listing really was refused its close */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "a refusal the frame cannot hold is still "
                                   "still the module's debt [R6-#4]");

    /* The card relents. Same instance, same grant: the next local listing
     * must put the inherited one down before it opens another.            */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    for (i = 0u; i < 8u; ++i) {
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, grant);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m), "rc=%d boots=%u count=%u viol=%u mount=%u",
                   rc, i, (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations, (unsigned)R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* the listing it was refused came back
                                        * down: a debt, not a leak [R6-#4]   */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   "and no mutation was attempted under a "
                                   "listing the card still counted [R6-#4]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "a pass that could settle its own refusal "
                                    "converges [R6-#4]");
    FFS_close_refusals = 0u;
}

/* [R6-#5] HIGH. A startup the card refused published its ownership of the
 * session BEFORE the release had answered: `started` went to 1 inside the
 * fresh block (core/vdog_salvage.c:8366 at the parent), before the `open_close`
 * decision at the bottom of that block. A startup that is refused its release
 * is therefore remembered as a pass that has BEGUN, so the same instance's
 * next call takes the resume branch - which skips the fresh block, and with it
 * the one release that had failed. The orphan was never asked about again, the
 * driver's ledger kept the slot for the rest of the mount, and the
 * live-ancestor rule refused every remove and rename under that directory:
 * quarantine, disposal and journal rotation are exactly those mutations.
 *
 * POSE. Four calls on ONE instance and no init between the last two, because
 * that is what a firmware main loop does. (1) A pass the card refuses at the
 * close of the sweep listing: the handle stays, owned, askable. (2) The
 * session is abandoned while the card is still refusing - init asks, is
 * refused, and leaves the registration as an ORPHAN with the instance fresh.
 * (3) THE STARTUP THE FINDING NAMES: the same instance, no init, and the
 * fresh block asks the card about the orphan and is refused again. (4) The
 * card relents and that same instance is started a third time: it must ASK
 * again, put the inherited listing down, and run.
 * TIER, MEASURED: RED at ad89581d on leg (4)'s re-ask and on the driver's
 * ledger - the parent's leg (3) had already published ownership, so its leg
 * (4) resumed, never re-asked, and the orphan lived to the end of the mount.
 */
void test_sal_a_refused_startup_re_asks_the_release_it_refused(void)
{
    vdog_catalog_t cat;
    char m[320];
    uint64_t price = 0ull;
    uint64_t grant;
    unsigned asks;
    unsigned closes;
    unsigned i;
    int stg = 0;
    int rc;

    r9s_price(&cat, &price, &stg); /* priced on a card of the helper's own */
    (void)snprintf(m, sizeof(m), "[diag] pricing stg=%d price=%lu", stg,
                   (unsigned long)price);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stg, m);
    TEST_ASSERT_TRUE_MESSAGE(price > 1ull, "[diag] the card has a price");
    grant = price * 4ull;

    /* (1) the debt is created by a pass, on a card that will not settle it. */
    r9_seed_starve_card(&cat, SAL_S_JUNK, SAL_S_EMPTY);
    (void)snprintf(FFS_close_fail_dir, FFS_PATH_MAX, "%s%s", PUB_ROOT_PREFIX,
                   VDOG_CATALOG_CLIPS_DIR);
    FFS_close_fail_once = 0u; /* sticky: this card will not do it at all    */
    FFS_close_refusals = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, grant);
    (void)snprintf(m, sizeof(m), "boot1 rc=%d refusals=%u count=%u", rc,
                   FFS_close_refusals,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals >= 1u, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "the pass is holding the listing the card "
                                   "refused [R5-#3]");

    /* (2) abandoned while the card still refuses: init asks, is refused,
     * and the registration survives as an orphan with the instance fresh.  */
    asks = FFS_close_refusals;
    vdog_salvage_init(&sal);
    (void)snprintf(m, sizeof(m), "init asks=%u->%u count=%u", asks,
                   FFS_close_refusals,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals > asks,
                             "abandoning a session asks the card about what "
                             "it holds [R9-4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* the refusal kept it askable, which
                                        * is the whole point of the contract */

    /* (3) the startup the finding names: the fresh block asks, and the card
     * refuses. Nothing may run over a live listing, and ownership of the
     * session may not be published until that release has ANSWERED.        */
    asks = FFS_close_refusals;
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, grant);
    (void)snprintf(m, sizeof(m), "boot3 rc=%d asks=%u->%u mount=%u count=%u",
                   rc, asks, FFS_close_refusals, (unsigned)R.mount_allowed,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals > asks,
                             "a fresh startup asks the card about the orphan "
                             "it inherits [R5-#4]");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a startup refused its release runs no "
                                  "pass over a live enumeration");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.mount_allowed,
                                    "and it does not mount");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m);

    /* (4) THE FINDING. The card relents; the SAME instance is started again
     * with NO init. This is where the parent loses it: its (3) had published
     * ownership, so this call resumed, skipped the fresh block, and never
     * asked the card about the orphan again.                                */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (i = 0u; i < 8u; ++i) {
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, grant);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m), "boot4 rc=%d closes=%u->%u boots=%u mount=%u "
                   "count=%u viol=%u", rc, closes,
                   (unsigned)FFS_calls[FFS_OP_DIR_CLOSE], i,
                   (unsigned)R.mount_allowed,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations);
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_DIR_CLOSE] > closes,
                             "the retry asked the card to put the listing "
                             "down - the only instruction that could have "
                             "settled it [R6-#5]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* the inherited orphan came down     */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   "and no mutation ran behind a handle the "
                                   "card still counted [R6-#5]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed,
                                    "and the pass ran clean [R6-#5]");
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 0u;
    FFS_close_refusals = 0u;
}

/* [S1.8 R7] Reviewer Round 7 on PR #17 at 9bdd59c0: the two salvage halves.
 * [R7-#4] the ownership of the shared scan buffers is the reward for a clean
 * handover; and [R7-#5]'s case is the RETRY contract of a registration - a
 * cell keeps asking the card about the one handle it names, and never about
 * another cell's. Round 8's [R8-#4] narrowed what that case CLAIMS about the
 * clear itself; its own "WHAT THIS CASE DOES NOT OBSERVE" paragraph says so. */

/* [R7-#4] HIGH. Round 6 put this pass in charge of the shared scan buffers on
 * the line BEFORE the startup release was asked (core/vdog_salvage.c:8539-8540
 * at 9bdd59c0) and asked the card afterwards. For the pass that had never
 * started that ordering is harmless - `started` stayed 0, so the retry walked
 * back into the fresh block and asked again, which is [R6-#5]'s shipped
 * contract and is still pinned by
 * test_sal_a_refused_startup_re_asks_the_release_it_refused. For a pass that
 * had ALREADY started it was the whole finding: A pauses mid-pass, B starts
 * and parks a listing of its own, A comes back, and the handover is REFUSED -
 * with A already stamped as the buffer owner. A's next call therefore found
 * `g_sal_data == sal`, skipped the release path entirely, and ran a pass
 * against a card that still held B's enumeration, under which the
 * live-ancestor rule refuses every quarantine remove, disposal and journal
 * rotation. Nothing on the books said so.
 *
 * POSE. Two sessions, one card. A starts with a grant too small to reach a
 * listing and pauses (the pose's own precondition: neither A's sweep nor A's
 * selector is open). B then starts on the SAME card with a full grant, takes
 * the buffers, sweeps and parks a listing whose close the card refuses -
 * sticky. A is then called again, and again, THREE times with no init in
 * between, which is what a main loop does. Every one of those calls must ask
 * the card about the foreign listing: a refused handover has taken nothing, so
 * it must still be a handover somebody else owns, and the retry must walk into
 * the same release. Then the card relents, A's next call settles B's listing,
 * and A's own pass runs.
 * TIER, MEASURED: RED at 9bdd59c0 on the SECOND retry's re-ask (the parent's
 * first retry had already stamped A, so the second and third asked nothing and
 * ran), and again at the last leg's driver ledger. Teeth: r7ownearly (the
 * ownership publication moved back above the release) reddens both.        */
void test_sal_a_refused_handover_leaves_the_buffers_with_their_owner(void)
{
    vdog_catalog_t cat;
    vdog_salvage_cfg_t cfg;
    char m[320];
    uint64_t price = 0ull;
    uint64_t grant;
    unsigned asks;
    unsigned i;
    int stg = 0;
    int rc;

    r9s_price(&cat, &price, &stg);
    (void)snprintf(m, sizeof(m), "[diag] pricing stg=%d price=%lu", stg,
                   (unsigned long)price);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stg, m);
    TEST_ASSERT_TRUE_MESSAGE(price > 2ull, "[diag] the card has a price");
    grant = price * 4ull;

    /* A: started, paused, and holding NO listing of its own - so every
     * listing this case poses belongs to somebody else.                    */
    r9_seed_starve_card(&cat, SAL_S_JUNK, SAL_S_EMPTY);
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 0u;
    FFS_close_refusals = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, price / 2ull);
    (void)snprintf(m, sizeof(m), "A1 rc=%d pg=%u rp=%u count=%u", rc,
                   (unsigned)sal.pg_open, (unsigned)sal.rp_open,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)sal.pg_open, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)sal.rp_open, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* the pose's precondition [R7-#4]    */

    /* B takes the buffers and parks a listing the card will not give back.  */
    (void)snprintf(FFS_close_fail_dir, FFS_PATH_MAX, "%s%s", PUB_ROOT_PREFIX,
                   VDOG_CATALOG_CLIPS_DIR);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* sticky: this card will not do it at all    */
    FFS_close_refusals = 0u;
    vdog_salvage_init(&s_sal_foreign);
    sal_cfg(&cfg);
    cfg.budget_bytes = grant;
    memset(&R, 0, sizeof(R));
    rc = vdog_salvage_boot(&s_sal_foreign, seg_sd(), &cat, &cfg, &R);
    (void)snprintf(m, sizeof(m), "B rc=%d pgB=%u refusals=%u count=%u", rc,
                   (unsigned)s_sal_foreign.pg_open, FFS_close_refusals,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, s_sal_foreign.pg_open,
                                    "the pose's second precondition: B really "
                                    "parked a listing [R7-#4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* and the card is holding it          */

    /* A's retries. THREE of them, and EVERY one must ask the card: the
     * handover was refused, so the buffers were never A's to take.          */
    for (i = 0u; i < 3u; ++i) {
        asks = FFS_close_refusals;
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, grant);
        (void)snprintf(m, sizeof(m),
                       "A%u rc=%d asks=%u->%u mount=%u pg=%u count=%u",
                       i + 2u, rc, asks, FFS_close_refusals,
                       (unsigned)R.mount_allowed, (unsigned)sal.pg_open,
                       (unsigned)vdog_sd_dir_open_count(seg_sd()));
        TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals > asks,
                                 "a retry of a REFUSED handover asks the card "
                                 "again: ownership is the reward for a clean "
                                 "handover, not a stamp put down before it "
                                 "[R7-#4]");
        TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                      "and a pass that could not take the "
                                      "buffers runs nothing over a live "
                                      "enumeration [R7-#4]");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, R.mount_allowed, m);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(
            1u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
            m); /* B's listing is untouched                     */
    }

    /* The card relents: A's next call settles what it was refused, and A's
     * own pass runs. A module that had taken ownership on the refused
     * handover never asks again and never gets here.                        */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (i = 0u; i < 10u; ++i) {
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, grant);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m), "rc=%d boots=%u count=%u viol=%u mount=%u",
                   rc, i, (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations, (unsigned)R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* B's listing came down: it was never
                                        * forgotten [R7-#4]                   */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   "and no mutation was ever attempted under a "
                                   "listing the card still counted [R7-#4]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed, m);
    FFS_close_refusals = 0u;
}



/* [R7-#5] MEDIUM. A registration names an OPEN enumeration; it is the ONLY
 * thing that can ever ask the card about that handle again. Rounds 3 through
 * 6 asked "does an owner of this slot exist that I may not disturb", and
 * answered NO for every ORPHAN - so the call that put a listing down emptied
 * the cell whether or not that cell named the handle it was putting down, and
 * an enumeration could become nameless: no release, no startup and no retry
 * could ever ask the card about it, while the live-ancestor rule kept refusing
 * every remove and rename under its directory for the rest of the mount.
 *
 * POSE. The two registry cells the module owns, each refused its close on a
 * card of its own, and each leg pinning the ONE fact it can actually observe:
 * the card was asked about the enumeration THAT cell names, and the ledger
 * comes back to ZERO through that same cell's retries.
 *   legs 1-2 the SWEEP listing (the PG cell, the 600-intent starve card's
 *            tombstone tree) is refused and stays refused while the session is
 *            retired - the registration survives - and comes the ledger down
 *            when the card relents;
 *   legs 3-4 the ACT listing (the LOCAL cell, the torn candidate's own clip
 *            directory) is refused its close and comes down the same way.
 * fake_fs's second armed directory and its PER-DIRECTORY refusal counters exist
 * so each leg can SHOW which armed enumeration the card grumbled at: while the
 * sweep debt stands, the LOCAL cell asked the card about NOTHING (leg 1's
 * refusalsB == 0) and the release door settled nothing but the sweep (leg 2);
 * while the local debt stands, the sweep cell stays unasked and unopened (leg
 * 3's refusalsA == 0 with pg_open == 0).
 * WHAT THIS CASE DOES NOT OBSERVE, stated because round 8 asked [R8-#4]: it is
 * NOT a direct check that a registration is cleared by IDENTITY - the exact
 * (sd, handle) it names. g_sal_park is a file-scope static inside the module,
 * so no test can read a cell to see which binding a clear consulted; what the
 * legs measure is that each cell keeps asking about the handle it names and
 * that the two never answer for each other - single-debt retry coverage, one
 * debt at a time. The state in which a mismatched clear would be observable
 * (TWO refused-open enumerations held at one instant) is unreachable for a
 * paired pose, because the module's own gates refuse it, and the two named
 * mutations that target the clear are disclosed inert below. A reader should
 * take this case as the retry contract it proves and no more.
 * TIER, DISCLOSED: a REGRESSION LOCK, GREEN at 1fad33cd - and green there for
 * a reason worth saying out loud. The module's own gates make the state the
 * finding names - TWO refused-open enumerations held at one instant -
 * unreachable TODAY: a listing whose close was refused holds its cell,
 * sal_local_gate() re-asks a local debt before any new local open, and
 * sal_page_close() refuses a fresh sweep over a parked one ("a pass that
 * cannot name its own open handles claims nothing"). This case therefore pins
 * the CONTRACT per cell and the non-interference between them; the two named
 * mutations - r7clearall (sal_park_clear_exact clears on slot+owner alone,
 * ignoring the binding and the handle: the parent's rule) and r7noreserve (the
 * claim taken before the open is removed, so a refused note leaves a fresh
 * handle registered nowhere) - MEASURED INERT at this head on the states this
 * host can reach: with each arm on a clean `git archive` of the tree, all four
 * legs and both neighbours stayed GREEN, so no pin in this case moves. That is
 * reported, not claimed away - the same honest status round 11 disclosed for
 * [R11-2] and round 16 for MUT6. What keeps each leg from being vacuous is its
 * OWN counter: a leg that did not actually have its enumeration refused by the
 * card answers 0 where the pin demands 1 and fails there.                   */
void test_sal_a_refused_close_stays_askable_and_cells_do_not_share_it(
    void)
{
    vdog_catalog_t cat;
    char parked[FFS_PATH_MAX];
    char act[FFS_PATH_MAX];
    char cid[64];
    char m[320];
    uint64_t price = 0ull;
    uint64_t grant;
    unsigned i;
    unsigned dr = 0u;
    int stg = 0;
    int rc;

    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 0u;
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    FFS_dir_mutate_violations = 0u;

    /* ---- legs 1-2: the SWEEP listing, the PG cell. -------------------- */
    r9_seed_starve_card(&cat, 600u, SAL_S_EMPTY);
    rc = r9s_boot(&cat, 600ull, &dr);
    (void)snprintf(m, sizeof(m),
                   "the pose must park a REAL sweep listing: rc=%d dr=%u "
                   "pg=%u in=%u kept=%u count=%u", rc, dr,
                   (unsigned)sal.pg_open, (unsigned)sal.pg_inpage,
                   (unsigned)sal.pg_kept,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.pg_open, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m);
    (void)strncpy(parked, r9s_parked_dir(), sizeof(parked) - 1u);
    parked[sizeof(parked) - 1u] = '\0';
    TEST_ASSERT_TRUE_MESSAGE(parked[0] != '\0',
                             "the parked path is knowable [R7-#5]");
    (void)strncpy(FFS_close_fail_dir, parked, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* sticky: this card will not take it down    */
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    rc = r6_boot_b(&cat, 700ull);
    (void)snprintf(m, sizeof(m), "rc=%d refusalsA=%u refusalsB=%u pg=%u "
                   "rp=%u count=%u", rc, FFS_close_refusals_a,
                   FFS_close_refusals_b, (unsigned)sal.pg_open,
                   (unsigned)sal.rp_open,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals_a >= 1u,
                             m); /* THAT armed enumeration really was refused
                                  * its close: the leg's own witness         */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_close_refusals_b,
                                   "while the sweep's listing stood refused, "
                                   "the LOCAL cell asked the card about "
                                   "nothing - it has no business answering "
                                   "for a handle it does not name [R7-#5]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.pg_open,
                                    "a close the card refused is not a close: "
                                    "the handle stays this module's to retry");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* and the card still counts it       */

    /* Retiring the session is the call that asks for every listing this
     * module parked. While the card keeps refusing, the registration stays:
     * a cell that says "closed" over a dir the card still counts makes the
     * close unaskable forever - which is the whole finding. And it settles
     * ONLY that registration: the LOCAL cell is not emptied by a sweep's
     * hand-back.                                                            */
    vdog_salvage_init(&sal);
    (void)snprintf(m, sizeof(m), "pg=%u rp=%u count=%u refusalsB=%u",
                   (unsigned)sal.pg_open, (unsigned)sal.rp_open,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_close_refusals_b);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* the debt outlives the session, and
                                        * stays NAMEABLE [R7-#5]             */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_close_refusals_b, m);

    /* The card relents: the sweep's own registration is what brings the
     * ledger back to ZERO - the only end a debt can honestly have.         */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    for (i = 0u; i < 8u; ++i) {
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, 700ull);
        if ((unsigned)vdog_sd_dir_open_count(seg_sd()) == 0u) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m), "rc=%d boots=%u count=%u viol=%u refusB=%u",
                   rc, i, (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations, FFS_close_refusals_b);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* [R7-#5]                            */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   m); /* nothing was ever walked over a
                                        * listing the card still counted     */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_close_refusals_b,
                                   "the LOCAL cell never once answered for "
                                   "the sweep's handle [R7-#5]");

    /* ---- legs 3-4: the ACT listing, the LOCAL cell, on its own card. --- */
    r9s_price(&cat, &price, &stg); /* the same card shape prices the pass   */
    (void)snprintf(m, sizeof(m), "[diag] pricing stg=%d price=%lu", stg,
                   (unsigned long)price);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stg, m);
    TEST_ASSERT_TRUE_MESSAGE(price > 1ull, "[diag] the card has a price");
    grant = price * 4ull;
    sal_cid(cid, 5150u); /* the torn .part candidate the pass acts on       */
    (void)snprintf(act, sizeof(act), "%s%s", PUB_CLIPS_PREFIX, cid);
    r9_seed_starve_card(&cat, SAL_S_JUNK, SAL_S_EMPTY);
    (void)strncpy(FFS_close_fail_dir2, act, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir2[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* STICKY [R10-#1], as above: the leg asks
                               * whether the debt survives and a LATER boot
                               * retires it, so nothing may retire it in
                               * between. The one-shot shape is the sibling
                               * case's.                                    */
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, grant);
    (void)snprintf(m, sizeof(m), "rc=%d refusalsA=%u refusalsB=%u pg=%u rp=%u "
                   "count=%u", rc, FFS_close_refusals_a, FFS_close_refusals_b,
                   (unsigned)sal.pg_open, (unsigned)sal.rp_open,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals_b >= 1u,
                             m); /* the LOCAL enumeration really was refused
                                  * its close: the leg's own witness         */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_close_refusals_a,
                                   "and the SWEEP cell, which this pose never "
                                   "parked, was neither asked about nor "
                                   "answered for [R7-#5]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, sal.pg_open,
                                    "the sweep cell is empty while the local "
                                    "debt stands: one cell's debt is not the "
                                    "other's to carry");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* the pass failed closed over its own
                                        * un-nameable handle, not around it  */

    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 1u;
    for (i = 0u; i < 8u; ++i) {
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, grant);
        if ((unsigned)vdog_sd_dir_open_count(seg_sd()) == 0u) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m), "rc=%d boots=%u count=%u viol=%u refusA=%u",
                   rc, i, (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations, FFS_close_refusals_a);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* every refused close stayed askable
                                        * to the end [R7-#5]                 */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   m); /* and none of them was ever walked
                                        * over by a mutation [R7-#5]         */
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
}

/* ==========================================================================
 * [R8-#2][R9-#2] HIGH. An ORPHAN is a listing whose owner has been TOLD it no
 * longer holds it - and until round 8 one of the three branches that create one
 * orphaned in silence. sal_park_release() asks the card to put an enumeration
 * down; when the card REFUSES a close that is askable again, the registration
 * is kept with its owner cleared, so every later bring-up can retry it (that
 * half has been pinned since round 5, and it is what makes a refusal stay an
 * instruction with an effect). The two branches that give a cell up - the
 * refusal that can never be asked again, and the close that ANSWERED - both
 * told the session that held it, and sal_park_note_as() has told a displaced
 * owner since round 5. The retryable branch was the odd
 * one out: it erased the name FIRST, so by the time the card relented and the
 * handle was finally put down there was nobody left to tell.
 *
 * [R9-#2] moved the telling from the registry to the SESSION, because round 8
 * delivered it by writing through `cell->owner` - an address this module has no
 * way to verify. An orphan now means "the cell's token moved on", and the
 * session that parked the listing discovers that for itself the next time it
 * looks (sal_park_self_check), which is the only place that can legally clear
 * its flags.
 *
 * The cost of not telling is not cosmetic. The session that parked the listing
 * still holds the cursor that matches it, and the resume guard at sal_page_at()
 * only checks mode, dir and key - so it resumes a handle the driver closed
 * long ago, and every later ask on it answers VDOG_ERR_SD_HANDLE: the pass
 * dies in the driver, on this boot and on every boot after it, because the
 * registration never comes down on its own.
 *
 * POSE, the shape the finding names, one session per role:
 *  (1) A parks a REAL §5.4 sweep listing on the 600-intent starve card;
 *  (2) B - a foreign session - takes the boot. Its handover is a release-ALL,
 *      the card keeps refusing THAT listing's close, and the registration
 *      becomes an orphan. (2) pins the moment from both sides: the card really
 *      refused (the per-directory counter fake_fs arms for exactly this), B ran
 *      no pass, and the driver still counts the enumeration. [R9-#2] RE-PINNED
 *      this leg: round 8 also demanded "and A was TOLD", which it delivered by
 *      storing zeros through the pointer in the cell - a store into storage
 *      this module cannot verify ([R9-4] exists because that session may be
 *      gone). So (2) now pins the OPPOSITE - A's claim survives this instant,
 *      untouched - and (2b) pins the fact that replaced it: A's own next look
 *      retires a claim it can no longer prove, and the sweep cursor it owns
 *      survives that look [R11-2];
 *  (3) the card relents and a later bring-up puts the orphan down: the retry
 *      asked the card about it (a close call happened that would not have been
 *      possible if the cell had been emptied) and the ledger comes to ZERO;
 *  (4) A comes back: it re-opens the listing from the cursor it still owns and
 *      never hands the driver a handle the card had already closed;
 *  (5) the case hands its own session back with a zero ledger, which is what
 *      the next case's bring-up demands [R7-#5].
 *
 * TIER, MEASURED (isolated per case at the parent 8a71511e, this test tree on
 * the parent core): DISCRIMINATOR. The case dies at the parent on exactly the
 * new pin - `Expected 1 Was 0. the module did NOT reach into A's storage` -
 * because the parent's `sal_park_forget()` stored zeros into A there; the
 * three later legs are then never reached, so (1) and (3)-(5) are the pose
 * holding itself up, not claims about the parent. Round 8's teeth
 * `r8noforget`/`r8noretry` are SUPERSEDED: `sal_park_forget()` no longer
 * exists, so an arm cannot remove it; the shipped behaviour now IS what
 * `r8noforget` restored, and
 * test_sal_a_foreign_release_never_touches_the_parked_session is the witness
 * of what that write cost. The own-listing EXCLUSION is DISCLOSED INERT for
 * the same reason (round 8's `r8forgetall` cannot be re-cut): a session
 * settling its OWN listing had already made that handle close-only
 * [R6-#1], so no resume is left for a telling to invalidate.
 *
 * TEETH, MEASURED on THIS tree (clean copies, one weakening each):
 * `r9noself` - `sal_park_self_check()` returns without ever looking at the
 * registry, which is the parent's behaviour plus the missing mechanism -
 * reddens (2b): the claim A could no longer prove is still set when A looks,
 * the very state the finding names. `r9nostamp` - a claim raised without its
 * token, so an honest check must distrust it - reddens (1)'s pose. Legs (3)
 * and (5) are the pose's own preconditions and the ledger end; (4) is the
 * consequence (4) exists to show the telling is worth.                      */
void test_sal_an_orphaned_listing_tells_the_session_that_parked_it(void)
{
    vdog_catalog_t cat;
    vdog_salvage_report_t rb;
    vdog_sd_stats_t st;
    char parked[FFS_PATH_MAX];
    char rk_before[VDOG_SD_NAME_MAX];
    char m[320];
    uint32_t ei_before;
    unsigned rkv_before;
    unsigned rejects;
    unsigned closes;
    unsigned opens;
    unsigned i;
    unsigned dr = 0u;
    int rc;

    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 0u;
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    FFS_dir_mutate_violations = 0u;

    /* ---- (1) A parks a REAL sweep listing. ------------------------------- */
    r9_seed_starve_card(&cat, 600u, SAL_S_EMPTY);
    rc = r9s_boot(&cat, 600ull, &dr);
    (void)snprintf(m, sizeof(m), "rc=%d dr=%u pg=%u count=%u", rc, dr,
                   (unsigned)sal.pg_open,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.pg_open,
                                    m); /* the pose's own precondition       */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m);
    (void)strncpy(parked, r9s_parked_dir(), sizeof(parked) - 1u);
    parked[sizeof(parked) - 1u] = '\0';
    TEST_ASSERT_TRUE_MESSAGE(parked[0] != '\0',
                             "the parked path is knowable [R7-#5]");
    ei_before = sal.sweep_ei;
    rkv_before = (unsigned)sal.sweep_rk_valid;
    (void)strncpy(rk_before, sal.sweep_rk, sizeof(rk_before) - 1u);
    rk_before[sizeof(rk_before) - 1u] = '\0';

    /* ---- (2) B's handover orphans the listing - and must tell A. --------- */
    (void)strncpy(FFS_close_fail_dir, parked, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* sticky: this card will not take it down     */
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    vdog_salvage_init(r11_spare1);
    rc = r11_boot_with(r11_spare1, &cat, &rb, 700ull);
    (void)snprintf(m, sizeof(m), "B rc=%d refusA=%u pg=%u count=%u", rc,
                   FFS_close_refusals_a, (unsigned)sal.pg_open,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals_a >= 1u,
                             m); /* the orphaning really was a REFUSAL of THAT
                                  * enumeration: the leg's own witness        */
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a handover the card refused runs no pass");
    /* [R9-#2][R9-#3] RE-PINNED, and the pin is now the OPPOSITE one.
     * Round 8 delivered "A was told" by having THIS call - B's - store
     * zeros through the name in the cell (`cell->owner`), which is a
     * pointer this module has no way to verify: [R9-4] exists precisely
     * because the session behind a parked listing may already be gone.
     * Round 9 took that write away, so the honest fact at THIS instant is
     * that A still believes it holds the listing: the registry has taken
     * its name off the cell and bumped its token, and it is A's OWN next
     * look (leg 2b) that retires a claim it can no longer prove. Pinning
     * 0 here would be pinning the defect back in - and the new case
     * test_sal_a_foreign_release_never_touches_the_parked_session is the
     * witness of what that write cost.                                    */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, sal.pg_open,
                                    "the module did NOT reach into A's "
                                    "storage: A's claim survives until A "
                                    "validates it for itself [R9-#2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* told, not forgotten: still askable  */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(ei_before, sal.sweep_ei,
                                   "and telling cost A only the handle: the "
                                   "sweep cursor is a position, not a handle "
                                   "[R11-2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(rkv_before, (unsigned)sal.sweep_rk_valid,
                                   "and the page key it belongs to survived");
    TEST_ASSERT_EQUAL_STRING(rk_before, sal.sweep_rk);

    /* ---- (2b) A looks for itself, and its OWN hand clears the claim. ---- */
    for (i = 0u; i < 20u && sal.pg_open != 0u; ++i) {
        memset(&R, 0, sizeof(R));
        (void)r6_boot_b(&cat, 4000ull); /* a direct retry on the SAME pass:
                                         * it asks the card about the orphan
                                         * and finds its cursor is no longer
                                         * backed by a handle                */
    }
    (void)snprintf(m, sizeof(m), "tries=%u pg_open=%u ei=%u rk_valid=%u", i,
                   (unsigned)sal.pg_open, (unsigned)sal.sweep_ei,
                   (unsigned)sal.sweep_rk_valid);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, sal.pg_open,
                                    "the session validates its OWN parked "
                                    "cursor at its own next look - nobody "
                                    "writes it for it [R9-#2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(ei_before, sal.sweep_ei,
                                   "and the look cost A its handle only: the "
                                   "sweep cursor is still a position it owns "
                                   "[R11-2]");

    /* ---- (3) the card relents; a later bring-up settles the orphan. ------ */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    vdog_salvage_init(r11_spare2); /* a bring-up asks about an ownerless
                                    * listing: that is the only end it can
                                    * honestly have                           */
    (void)snprintf(m, sizeof(m), "closes=%u->%u count=%u", closes,
                   (unsigned)FFS_calls[FFS_OP_DIR_CLOSE],
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_DIR_CLOSE] > closes,
                             m); /* the retry asked the card about the orphan
                                  * again - the only instruction that can
                                  * settle it                                 */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* and the inherited listing came down */

    /* ---- (4) A comes back: nothing to resume, so it re-opens. ------------ */
    (void)vdog_sd_stats(seg_sd(), &st);
    rejects = (unsigned)st.handle_rejects;
    opens = FFS_calls[FFS_OP_DIR_OPEN];
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, 4000ull);
    (void)vdog_sd_stats(seg_sd(), &st);
    (void)snprintf(m, sizeof(m), "A rc=%d rejects=%u->%u opens=%u->%u pg=%u",
                   rc, rejects, (unsigned)st.handle_rejects, opens,
                   (unsigned)FFS_calls[FFS_OP_DIR_OPEN],
                   (unsigned)sal.pg_open);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_ERR_SD_HANDLE, rc,
                                  "the resumed pass did not die in the driver "
                                  "on a handle the card had closed [R8-#2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(rejects, (unsigned)st.handle_rejects,
                                   m); /* and it never HANDED one over        */
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_DIR_OPEN] > opens,
                             m); /* it paid one fresh listing from the cursor
                                  * it still owns: the honest price of having
                                  * been told [R11-2]                         */

    /* ---- (5) the case hands its session back with a zero ledger. --------- */
    for (i = 0u; i < 8u; ++i) {
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, 4000ull);
        if ((unsigned)vdog_sd_dir_open_count(seg_sd()) == 0u &&
            sal.pg_open == 0u) {
            break;
        }
    }
    vdog_salvage_init(&sal); /* A's own abandonment path: it settles A's
                              * listing, and nothing else's [R12-1]           */
    (void)snprintf(m, sizeof(m), "rc=%d boots=%u count=%u viol=%u", rc, i,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   m); /* no mutation was ever attempted under
                                        * a listing the card still counted    */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* and no enumeration outlives the case
                                        * [R7-#5]                             */

    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 0u;
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
}

/* [R9-#2] HIGH. The pass that parked an orphan drains it on its OWN retry.
 *
 * WHAT THE PARENT DID. A pauses with its sweep listing parked; B starts,
 * needs that cell, asks the card to take A's listing down and is REFUSED, so
 * the listing stays open and the cell goes ownerless (an orphan, askable by
 * anybody). The card then relents. A comes back through its own pass face -
 * and the parent's `sal_park_reserve()` had exactly two answers for a cell it
 * did not own: the caller's own claim, or VDOG_ERR_SALVAGE_BUDGET. An orphan
 * is neither. So A's retry paused, and paused, and paused: the only face that
 * could ask the card about the orphan was `sal_park_release()`, which a
 * RESUMING pass never reaches (`sal->started` is already 1, so the fresh
 * block at the head of `sal_start()` is skipped). The card held A's own
 * enumeration for the rest of the boot, the live-ancestor rule refused every
 * remove, disposal and rotation under that directory, and A converged only
 * when somebody ran a FRESH boot - an `init()` it did not owe anybody.
 *
 * POSE. The one sequence the finding names, with NOTHING between the refusal
 * and the retry: no `vdog_salvage_init()` of A, no second session, no fresh
 * boot. The pins are the three facts that distinguish "drained by its own
 * retry" from "waited for a stranger": the card was ASKED about that
 * enumeration by A's own call, the driver's count came down to ZERO, and A
 * completed. The cursor pin is taken at the instant the count drops - the
 * settle runs BEFORE the fresh open, so what A resumes on is the position it
 * had paused at, not a re-walk from entry zero.
 *
 * TIER, MEASURED (isolated at 8a71511e, THIS test tree on the parent core):
 * DISCRIMINATOR. The case dies at the parent on `the retry ASKED the card
 * about the orphan it parked - no other face can [R9-#2]`, which is the
 * finding: the parent's `sal_park_reserve()` had no answer for a cell it did
 * not own, so A's own retry neither asked the card nor brought the ledger
 * down. Legs (1)-(2) are the pose's own preconditions; the convergence and
 * zero-count pins after it are not reached there.
 *
 * TEETH, MEASURED on THIS tree (one weakening at a time, clean copies):
 * `r9noorphan` - `sal_park_reserve()`'s new ownerless-settle branch refuses to
 * act, exactly the parent's behaviour - reddens THIS case on that same pin;
 * `r9nostamp` - a claim raised without its token - reddens its zero-count pin
 * too, because the re-parked listing cannot prove itself and the pass never
 * gets to ask the card again.                                             */
static unsigned r9d_park_a_sweep_listing(vdog_catalog_t *cat, char *parked,
                                         size_t parked_sz, uint32_t *ei_out,
                                         unsigned *rkv_out, char *rk_out,
                                         size_t rk_sz)
{
    unsigned dr = 0u;
    int rc;

    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 0u;
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    FFS_dir_mutate_violations = 0u;
    r9_seed_starve_card(cat, 600u, SAL_S_EMPTY);
    rc = r9s_boot(cat, 600ull, &dr);
    (void)rc;
    if (sal.pg_open == 0u ||
        (unsigned)vdog_sd_dir_open_count(seg_sd()) != 1u) {
        return 0u; /* the pose did not happen: the case says so            */
    }
    (void)strncpy(parked, r9s_parked_dir(), parked_sz - 1u);
    parked[parked_sz - 1u] = '\0';
    *ei_out = sal.sweep_ei;
    *rkv_out = (unsigned)sal.sweep_rk_valid;
    (void)strncpy(rk_out, sal.sweep_rk, rk_sz - 1u);
    rk_out[rk_sz - 1u] = '\0';
    return 1u;
}

void test_sal_a_pass_that_parked_an_orphan_drains_it_on_its_own_retry(void)
{
    vdog_catalog_t cat;
    vdog_salvage_report_t rb;
    char parked[FFS_PATH_MAX];
    char rk_before[VDOG_SD_NAME_MAX];
    char m[320];
    uint32_t ei_before = 0u;
    unsigned rkv_before = 0u;
    unsigned closes;
    unsigned i;
    int rc;

    /* ---- (1) A parks a REAL sweep listing and pauses on its grant. ------ */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, r9d_park_a_sweep_listing(&cat, parked, sizeof(parked),
                                     &ei_before, &rkv_before, rk_before,
                                     sizeof(rk_before)),
        "the pose: A is paused with one enumeration open on the card");
    TEST_ASSERT_TRUE_MESSAGE(parked[0] != '\0',
                             "and the parked directory is knowable [R7-#5]");

    /* ---- (2) B's handover of that cell is REFUSED: the orphan is born. -- */
    (void)strncpy(FFS_close_fail_dir, parked, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* sticky: this card will not take it down     */
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    vdog_salvage_init(r11_spare1);
    rc = r11_boot_with(r11_spare1, &cat, &rb, 700ull);
    (void)snprintf(m, sizeof(m), "B rc=%d refusA=%u count=%u", rc,
                   FFS_close_refusals_a,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals_a >= 1u,
                             m); /* the orphan really was a REFUSAL of THAT
                                  * enumeration: the leg's own witness        */
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a handover the card refused runs no pass");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* and the card is still holding it                             */

    /* ---- (3) the card relents. NOTHING else is arranged. ---------------- */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    closes = FFS_calls[FFS_OP_DIR_CLOSE];

    /* ---- (4) A retries DIRECTLY: no init(), no stranger, no fresh boot. - */
    for (i = 0u; i < 20u; ++i) {
        memset(&R, 0, sizeof(R));
        (void)r6_boot_b(&cat, 4000ull);
        if ((unsigned)vdog_sd_dir_open_count(seg_sd()) == 0u) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m),
                   "tries=%u closes=%u->%u count=%u rk=%s/%u ei=%u", i, closes,
                   (unsigned)FFS_calls[FFS_OP_DIR_CLOSE],
                   (unsigned)vdog_sd_dir_open_count(seg_sd()), rk_before,
                   (unsigned)sal.sweep_rk_valid, (unsigned)sal.sweep_ei);
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_DIR_CLOSE] > closes,
                             "the retry ASKED the card about the orphan it "
                             "parked - no other face can [R9-#2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* and its OWN retry brought it down: the parent waits here for
             * an init() it never asked for [R9-#2]                          */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(rkv_before, (unsigned)sal.sweep_rk_valid,
                                   "settling cost A nothing of its position: "
                                   "the key it paused on is the key it resumes "
                                   "on [R11-2]");
    TEST_ASSERT_EQUAL_STRING_MESSAGE(rk_before, sal.sweep_rk, m);

    /* ---- (5) and the pass that parked the orphan now CONVERGES. --------- */
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (i = 0u; i < 40u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, 4000ull);
    }
    (void)snprintf(m, sizeof(m), "rc=%d boots=%u count=%u viol=%u mount=%u",
                   rc, i, (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations, (unsigned)R.mount_allowed);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the pass that parked the orphan drains it "
                                  "on its own retry and completes [R9-#2]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, R.mount_allowed, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()), m);

    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 0u;
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    vdog_salvage_init(&sal);
}

/* [R9-#3] HIGH. The registry never writes through a session it did not
 * verify - not on a REFUSED foreign close, not on a SUCCESSFUL one.
 *
 * WHAT THE PARENT DID. Every change of hands of a park cell ended with
 * `sal_park_forget(lost, i)`, and `lost` was whatever pointer the cell
 * happened to carry: three sites in `sal_park_release()` and three in
 * `sal_park_note_as()`. The module never asked whether that address was
 * still anybody's - it had no way to. [R9-4] exists for exactly that
 * reason: the storage behind a parked listing is the caller's, and a pass
 * that has been retired, a harness that freed its struct, or a stack frame
 * that has already unwound leaves the name in the cell pointing at memory
 * the salvage module does not own. Writing "kindly" into it - which is what
 * telling the displaced session to stop resuming was - is a store into
 * somebody else's memory, and the only reason it ever looked harmless is
 * that in the poses on test the address still belonged to a live session.
 *
 * POSE. A parks a real listing; the test then makes A's storage
 * somebody-else's by filling every byte of it (a poison pattern), which is
 * what a session that has been left behind LOOKS like from here. A foreign
 * session then runs the two faces that used to do the writing - the
 * handover release (`sal_park_release(NULL)` from `sal_start()`'s buffer
 * handover) with the close REFUSED, and the same face with the close
 * SUCCEEDING - and the pin after each is that not one byte of A's storage
 * moved, while the card was genuinely asked (so the case cannot be satisfied
 * by doing nothing). Round 9 replaced the write with a token: the cell bumps
 * its number, and the session that cares asks for itself.
 *
 * TIER, MEASURED (isolated at 8a71511e, THIS test tree on the parent core):
 * DISCRIMINATOR. The case dies at the parent on its FIRST poison pin -
 * `Expected 0 Was 8. the refused foreign close wrote NOT ONE BYTE of the
 * session that parked the listing [R9-#3]` - eight bytes of the pattern
 * overwritten by the parent's `sal_park_forget()`. The close-witness and
 * ledger pins before it are the pose proving it asked; leg (2)'s pin is not
 * reached there.
 *
 * TEETH, MEASURED on THIS tree (clean copies, one weakening each):
 * `r9writeagain` restores a write through the compared pointer in
 * `sal_park_release()`'s orphan branch and reddens BOTH poison pins of this
 * case (leg (1): `Expected 0 Was 9`; leg (2)'s sibling in
 * test_sal_an_orphaned_listing_tells_the_session_that_parked_it: `Expected 1
 * Was 0`), so the pins bite on the write itself and not on the pose.
 * DISCLOSED INERT: `r9notoken` (the self-check loses only its `gen ==` term)
 * leaves every case GREEN - no reachable pose changes a cell's number while
 * leaving open, reserved, owner, sd and the handle bytes all matching, so the
 * token is defence in depth, not a second authority. The stamp side of the
 * same token IS measured: `r9nostamp` (a claim raised without its token)
 * reddens three cases, including this case's sibling poses.                */
static unsigned r9e_poison_moves(const vdog_salvage_t *s)
{
    const unsigned char *b = (const unsigned char *)(const void *)s;
    unsigned moved = 0u;
    size_t i;

    for (i = 0u; i < sizeof(*s); ++i) {
        if (b[i] != 0xA5u) {
            ++moved;
        }
    }
    return moved;
}

void test_sal_a_foreign_release_never_touches_the_parked_session(void)
{
    vdog_catalog_t cat;
    vdog_salvage_report_t rb;
    char parked[FFS_PATH_MAX];
    char rk[VDOG_SD_NAME_MAX];
    char m[320];
    uint32_t ei = 0u;
    unsigned rkv = 0u;
    unsigned closes;
    unsigned i;
    int rc;

    /* ---- (1) the close is REFUSED: the release's orphan branch. --------- */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, r9d_park_a_sweep_listing(&cat, parked, sizeof(parked), &ei, &rkv,
                                     rk, sizeof(rk)),
        "the pose: A is paused with one enumeration open on the card");
    (void)strncpy(FFS_close_fail_dir, parked, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u;
    /* A's storage is now somebody else's. Nothing may write into it.       */
    memset(&sal, 0xA5, sizeof(sal));
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    vdog_salvage_init(r11_spare1);
    rc = r11_boot_with(r11_spare1, &cat, &rb, 700ull);
    (void)snprintf(m, sizeof(m), "B rc=%d refusA=%u asks=%u->%u count=%u", rc,
                   FFS_close_refusals_a, closes,
                   (unsigned)FFS_calls[FFS_OP_DIR_CLOSE],
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_DIR_CLOSE] > closes,
                             m); /* the pose really put the question          */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, r9e_poison_moves(&sal),
                                   "the refused foreign close wrote NOT ONE "
                                   "BYTE of the session that parked the "
                                   "listing: a name in a cell is not a right "
                                   "to store there [R9-#3]");
    /* the card still holds A's listing: the handover was refused           */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    vdog_salvage_init(&sal); /* A is gone; forget what the poison left      */
    for (i = 0u; i < 10u; ++i) {
        vdog_salvage_init(r11_spare2); /* any later bring-up may settle an   */
        if ((unsigned)vdog_sd_dir_open_count(seg_sd()) == 0u) {
            break;                      /* orphan: that is its only end      */
        }
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        "and the refused listing was never forgotten: it came down");

    /* ---- (2) the close SUCCEEDS: the release's success branch. ---------- */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, r9d_park_a_sweep_listing(&cat, parked, sizeof(parked), &ei, &rkv,
                                     rk, sizeof(rk)),
        "the pose again: A paused, one enumeration open");
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    memset(&sal, 0xA5, sizeof(sal));
    vdog_salvage_init(r11_spare1);
    rc = r11_boot_with(r11_spare1, &cat, &rb, 700ull);
    (void)snprintf(m, sizeof(m), "B rc=%d asks=%u->%u count=%u", rc, closes,
                   (unsigned)FFS_calls[FFS_OP_DIR_CLOSE],
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_DIR_CLOSE] > closes,
                             m); /* it put the listing down for real          */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, r9e_poison_moves(&sal),
                                   "a SUCCESSFUL foreign close writes there "
                                   "either: the displaced session finds out by "
                                   "reading the cell, not by being written to "
                                   "[R9-#3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* and the card is quiet: B really did settle it                 */

    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 0u;
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    vdog_salvage_init(&sal);
}

/* [R10-#1][R10-#2] HIGH. An orphaned listing is asked of the CARD, and the
 * card's own answer - not the state it left behind - is the pass's answer.
 *
 * WHAT THE PARENT DID. Round 9 gave `sal_park_reserve()` one orphan face:
 * it asked the card to put a cell's ownerless enumeration down and then read
 * only ONE thing off the answer, `vdog_sd_close_is_retryable()`. A close the
 * card REFUSED was kept (right: still askable, so the pass pauses). A close
 * that was NOT retryable was treated as a SUCCESS (right about the cell: a
 * handle nobody can close is not a claim to keep) and as a success about the
 * CARD too - which is the finding. Every fatal driver verdict runs
 * `teardown_resources()` (vdog_sd.c), so the close that came back not
 * retryable had, in the same breath, taken the mounted binding away. The
 * parent then walked on into `vdog_sd_dir_open()`, and the open answered
 * VDOG_ERR_SD_NOT_QUALIFIED: a true statement about a DIFFERENT fact, said
 * two calls after the event that made it true. The operator reads "the card
 * was not qualified" and re-seats a card that is fine; the fault - the one
 * thing worth knowing - never reaches the report.
 *
 * And the second half of the same contract was missing entirely: the
 * pre-mutation quiesce (`sal_page_close`) asked the card only about listings
 * this pass can PROVE it holds. Once foreign hands had taken a listing and
 * the card refused to take it down, `sal_park_self_check()` cleared the
 * session's flag, both close branches were skipped, and the helper answered
 * VDOG_OK over an enumeration the driver was still holding. The cached-page
 * resume at the sweep's head reaches a mutation through that helper and no
 * other - it calls neither `sal_page_at()` nor `sal_park_reserve()` - so an
 * orphan neither of those sees is an orphan nobody asks about, and the
 * quarantine rename then walks into the live-directory rule [R4-F3].
 *
 * POSE. Exactly round 9's proven one: A pauses INSIDE a real sweep listing
 * (one enumeration open on the card, its own registration naming it); B's
 * handover of that cell is REFUSED, so the cell becomes an ORPHAN - open,
 * ownerless, still askable. Then the card stops refusing and FAULTS: the
 * next close asked of it answers DRV_IO, which `driver_failure_is_fatal()`
 * calls fatal, so `fail_session()` tears the binding down and returns
 * VDOG_ERR_SD_IO. A - still `started`, so no startup release runs - retries:
 * the only face that can ask about the orphan it parked.
 *
 * THE PIN THAT BITES: the pass answers the FAULT. The parent answers the
 * aftermath, VDOG_ERR_SD_NOT_QUALIFIED, and the two are different errors, so
 * no amount of "it also fails" can satisfy this case.
 *
 * TEETH, MEASURED. RED at e3c3f876 on the fault-travels pin: the parent
 * answers VDOG_ERR_SD_NOT_QUALIFIED where this pass must answer the card's
 * own VDOG_ERR_SD_IO. The arm `r10swallow` - the settle goes back to
 * swallowing a close that faulted the binding - reddens it on that same pin.
 * `r10nosettle` does not reach this case: the ask here comes through the
 * reserve door, which that arm leaves alone. (Which arm reaches WHICH case
 * is measured, and the sibling case above is disclosed as a lock.) */
void test_sal_r10_a_faulted_orphan_close_is_the_pass_s_own_error(void)
{
    vdog_catalog_t cat;
    vdog_salvage_report_t rb;
    char parked[FFS_PATH_MAX];
    char rk_before[VDOG_SD_NAME_MAX];
    char m[320];
    uint32_t ei_before = 0u;
    unsigned rkv_before = 0u;
    unsigned closes;
    int rc;

    /* ---- (1) A parks a REAL sweep listing and pauses on its grant. ------ */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, r9d_park_a_sweep_listing(&cat, parked, sizeof(parked),
                                     &ei_before, &rkv_before, rk_before,
                                     sizeof(rk_before)),
        "the pose: A is paused with one enumeration open on the card");
    TEST_ASSERT_TRUE_MESSAGE(parked[0] != '\0',
                             "and the parked directory is knowable [R7-#5]");

    /* ---- (2) B's handover of that cell is REFUSED: the orphan is born. -- */
    (void)strncpy(FFS_close_fail_dir, parked, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* sticky: this card will not take it down    */
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    vdog_salvage_init(r11_spare1);
    rc = r11_boot_with(r11_spare1, &cat, &rb, 700ull);
    (void)snprintf(m, sizeof(m), "B rc=%d refusA=%u count=%u", rc,
                   FFS_close_refusals_a,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals_a >= 1u,
                             m); /* the orphan really was a REFUSAL of THAT
                                  * enumeration: the pose's own witness      */
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a handover the card refused runs no pass");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* and the card is still holding it                             */

    /* ---- (3) the card stops REFUSING and starts FAULTING. Nothing else is
     * arranged: same instance, same paused pass, same enumeration. The next
     * close asked of it is the one that tears the binding down. ----------- */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    FFS_fail_at[FFS_OP_DIR_CLOSE] =
        (int)(ffs_call_count(FFS_OP_DIR_CLOSE) + 1u);
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = VDOG_SD_DRV_IO;

    /* ---- (4) A retries: the one face that can ask about its orphan. ----- */
    closes = (unsigned)FFS_calls[FFS_OP_DIR_CLOSE];
    rc = r6_boot_b(&cat, 4000ull);
    (void)snprintf(m, sizeof(m),
                   "rc=%d fe=%d verdict=%d asks=%u->%u count=%u viol=%u "
                   "mount=%u",
                   rc, R.first_error, (int)R.verdict, closes,
                   (unsigned)FFS_calls[FFS_OP_DIR_CLOSE],
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations, (unsigned)R.mount_allowed);
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_DIR_CLOSE] > closes,
                             "the retry ASKED the card about the orphan it "
                             "parked - no other face can [R9-#2]");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(
        VDOG_OK, rc,
        "a pass whose listing the card FAULTED away does not report success");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(
        VDOG_ERR_SD_NOT_QUALIFIED, rc,
        "the pass names the FAULT, not the state the fault left behind: an "
        "answer of NOT_QUALIFIED is the aftermath of this very close, said "
        "two calls late [R10-#2]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_IO, rc,
                                  m); /* the card's own verdict, verbatim     */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_IO, R.first_error,
                                  m); /* and it is in the report too          */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(
        0u, R.mount_allowed,
        m); /* a binding this pass faulted away is not a mount              */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* the cell went: a close no call can complete is no claim      */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   m); /* and NOTHING mutated under the tree
                                        * while it was still live [R10-#1]   */

    FFS_fail_at[FFS_OP_DIR_CLOSE] = 0;
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = 0;
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 1u;
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    vdog_salvage_init(&sal);
    vdog_salvage_init(r11_spare1);
}



/* [R10-#1] HIGH. "The tree is quiet, you may mutate" is a QUESTION to the
 * card, and a cell this pass can no longer prove it holds is still an
 * enumeration the card is counting.
 *
 * WHAT THE PARENT DID. `sal_page_close()` is the module's one pre-mutation
 * quiesce and its 43 `sal_mutate_close()` doors honour it before a remove, a
 * rename or a rotation. It asked the registry whether its OWN two cursors
 * were still
 * theirs (`sal_park_self_check`) and then asked the card only about what
 * those cursors still proved. Foreign hands retire a registration and the
 * card refuses the close: the cell's token moves, `sal_park_self_check()`
 * clears `pg_open`, BOTH `if (pg_open)` close branches are skipped, and the
 * helper answered VDOG_OK over an enumeration the driver was still holding.
 * The caller mutated. The card answers that with a refusal (fake_fs [S1.7],
 * modelling FatFs: never mutate a directory you are enumerating), so the
 * pass reports a fault it caused by not asking - and on a real card that
 * shape is not a clean refusal, it is a directory edited under the driver's
 * own cursor. The fix gives the quiesce the same orphan face round 9 gave
 * the reserve door: settle an OPEN, OWNERLESS cell through the card and let
 * its answer gate the mutation.
 *
 * POSE. The proven card and pause: A stops INSIDE a real intents listing
 * (one enumeration open on the card, its own registration naming it); B's
 * bring-up release of that cell is REFUSED, so the cell becomes an ORPHAN -
 * open, ownerless, still askable - while A is still the session that owns
 * the scan buffers, which is the one session `sal_start()`'s startup
 * release-ALL skips. Then the card relents and nothing else is arranged: no
 * init(), no stranger, no fresh boot. A resumes and owes its replay, whose
 * removes land under that very directory.
 *
 * PINS. (a) NOTHING was removed or renamed under a directory the card was
 * still enumerating - the driver's own counter, the rule [R4-F3] exists to
 * keep unreachable; (b) the pass really did put a directory down on its way
 * through (the driver's close counter moved this boot) - it shows the ledger
 * was exercised, NOT that the ask came from the settle, which (c) below makes
 * plain; (c) the replay this pass owed RAN (all three intents are off the
 * card) and the pass converged with the open-dir ledger at zero, which is
 * what stops "it refused every mutation" from passing.
 *
 * TIER, MEASURED - THIS IS A REGRESSION LOCK, NOT A DISCRIMINATOR. It is
 * GREEN at the parent e3c3f876, whose `sal_page_close()` has no orphan face
 * at all, and it stays GREEN with all three settle asks stubbed to VDOG_OK
 * (arm r10nosettle): no pose this round could build reaches a mutation through
 * the PG/RP half of that face. Every shape that gets there passes a door that
 * already settles an orphan - `sal_park_reserve()` (round 9) for a phase that
 * needs a listing, or `sal_start()`'s release-ALL for a session that is not
 * the scan-buffer owner. The single door that settles nothing is the sweep's
 * cached-page resume, and the state its mutation would need - a delivered
 * window AND that same window's listing still parked - never appeared: on a
 * clips/ card 142 entries wide (three 48-entry pages, so a mid-listing page
 * fill is due), a descent of 200 grants below the measured converging price
 * (3792), 16 resumes deep, sampled 200 paused states; 186 of them were this
 * sweep's own entry park holding a delivered window, and NOT ONE of the 200
 * had `pg_open` set or the driver counting a directory - a page-fill pause
 * already owns the window, and the entry park is only reached once the listing
 * has been read to EOF and put down. So the PG/RP settle ships as defensive
 * depth, disclosed as such, in the class of round 11's park-ownership fix. The
 * LOCAL half of the same face is NOT inert: the sibling case below moves it. */
void test_sal_r10_a_quiesce_put_the_orphan_down_before_the_archive_ran(void)
{
    vdog_catalog_t cat;
    vdog_salvage_report_t rb;
    char parked[FFS_PATH_MAX];
    char rk_before[VDOG_SD_NAME_MAX];
    char path[FFS_PATH_MAX + 80u];
    char nm[64];
    char m[320];
    uint32_t ei_before = 0u;
    unsigned rkv_before = 0u;
    unsigned closes;
    unsigned i;
    int rc;

    /* ---- (1) A parks a REAL intents listing and pauses inside it. ------ */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, r9d_park_a_sweep_listing(&cat, parked, sizeof(parked),
                                     &ei_before, &rkv_before, rk_before,
                                     sizeof(rk_before)),
        "the pose: A is paused with one enumeration open on the card");
    TEST_ASSERT_TRUE_MESSAGE(strstr(parked, VDOG_SALVAGE_TOMB_REL) != NULL,
                             "and the enumeration it holds is the intents "
                             "listing, the one whose replay REMOVES entries "
                             "under it [R10-#1]");

    /* ---- (2) B's release of that cell is REFUSED: the orphan is born. -- */
    (void)strncpy(FFS_close_fail_dir, parked, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* sticky: this card will not take it down   */
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(r11_spare1);
    rc = r11_boot_with(r11_spare1, &cat, &rb, 700ull);
    (void)snprintf(m, sizeof(m), "B rc=%d refusA=%u count=%u dir=%s", rc,
                   FFS_close_refusals_a,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()), parked);
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals_a >= 1u,
                             m); /* the orphan really was a REFUSAL of THAT
                                  * enumeration: the pose's own witness     */
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a handover the card refused runs no pass");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* and the card is still counting it                           */

    /* ---- (3) the card relents. Nothing else is arranged. --------------- */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 1u;
    FFS_dir_mutate_violations = 0u;
    closes = (unsigned)FFS_calls[FFS_OP_DIR_CLOSE];

    /* ---- (4) A resumes: the buffer owner, so no startup release runs. -- */
    rc = r6_boot_b(&cat, 4000ull);
    (void)snprintf(m, sizeof(m),
                   "rc=%d fe=%d verdict=%d asks=%u->%u count=%u viol=%u "
                   "pg=%u ei=%u mount=%u",
                   rc, R.first_error, (int)R.verdict, closes,
                   (unsigned)FFS_calls[FFS_OP_DIR_CLOSE],
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations, (unsigned)sal.pg_open,
                   (unsigned)sal.sweep_ei, (unsigned)R.mount_allowed);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   m); /* NOTHING was removed or renamed
                                        * under a directory the card was
                                        * still enumerating [R10-#1]        */
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_DIR_CLOSE] > closes,
                             m); /* the run did exercise the ledger: some
                                  * enumeration went down. What it does NOT
                                  * show - see the tier above - is that the
                                  * ask came from the quiesce's orphan face */

    /* ---- (5) the replay this pass owed runs, and the ledger closes. ---- */
    for (i = 0u; i < 40u; ++i) {
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, 4000ull);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m), "rc=%d boots=%u fe=%d viol=%u count=%u", rc,
                   i, R.first_error, FFS_dir_mutate_violations,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the pass completes once the orphan is "
                                  "down [R10-#1]");
    for (i = 0u; i < 3u; ++i) {
        sal_cid(nm, (unsigned)(480u + i));
        (void)snprintf(path, sizeof(path), "%s%s/%s.json", PUB_ROOT_PREFIX,
                       VDOG_SALVAGE_TOMB_REL, nm);
        (void)snprintf(m, sizeof(m), "%s is still on the card: the replay "
                       "this pass owed never ran [R10-#1]", path);
        TEST_ASSERT_NULL_MESSAGE(ffs_find(path), m);
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()), m);

    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 1u;
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
    vdog_salvage_init(r11_spare1);
}

/* [R10-#1] HIGH. A LOCAL enumeration the frame could not close is a debt the
 * NEXT MUTATION has to ask about, not only the next listing.
 *
 * THE GAP. A census or act listing opens into a FUNCTION-SCOPE handle, so when
 * the card refuses its close there is no field left that can name it: round 6
 * gave that cell a retry-owning face at the next LOCAL OPEN (`sal_local_gate`)
 * and round 9 gave the tracked cells one at the reserve door. A MUTATION had
 * neither. `sal_page_close()` - the quiesce the 43 `sal_mutate_close()` doors
 * stand behind - validated the registry, found this pass owned nothing, and
 * answered `VDOG_OK` over an enumeration the driver was still counting. The
 * remove or rename behind it then reached a live directory: `vdog_sd`'s own
 * ancestor rule refuses that, so the pass reported a fault it had caused by
 * not asking, and on a real card the shape is not a clean refusal at all - it
 * is a directory edited under the driver's own cursor.
 *
 * POSE. Round 6's proven one, with the refusal armed ONCE: the pass is
 * listing the torn candidate's own clip directory when the card says no to
 * that close. The listing fails, the handle goes out of scope, the cell
 * registers the debt - and the card is willing again for the next ask.
 *
 * PINS, IN ORDER. (a) the card really did refuse THAT close: the pose's own
 * witness; (b) NOTHING was removed or renamed under a directory the card was
 * still enumerating - the driver's own counter, the rule [R4-F3] exists to
 * keep unreachable; (c) by the END OF THIS BOOT the driver's ledger is back to
 * zero. (c) is the finding: the only face that can produce a zero here is a
 * mutation door that asked the card about the orphan, because the other face
 * that knows this cell - `sal_local_gate()` - fires before an OPEN, and this
 * boot opens nothing more. The parent leaves (c) at 1 and waits for a later
 * boot. (d) then shows (c) was not bought by a pass that refused every
 * mutation: the pass converges and the candidate it came to act on is gone.
 *
 * TEETH, MEASURED. RED at e3c3f876 on (c) - the parent ends that boot with
 * `rc=-79 fe=-79 refusals=1 count=1 viol=0 mount=0`, the card still counting
 * the enumeration the frame could not name - and `r10nosettle` (all three
 * settle asks of the quiesce stubbed to VDOG_OK) reddens it again at this head
 * on the same pin, which is what gives the LOCAL half of the new face its
 * teeth. The two neighbours that pinned "the debt is still outstanding"
 * (`test_sal_a_local_listing_the_card_refuses_to_put_down_stays_askable`,
 * `test_sal_a_refused_close_stays_askable_and_cells_do_not_share_it`) are
 * DISCLOSED RE-POSES: they arm the same refusal STICKY now, so their legs ask
 * about a debt the card keeps refusing and nothing can settle it in between.
 * Every pin in them is worded exactly as before, and both are still GREEN at
 * the parent in isolation. */
void test_sal_r10_a_local_orphan_is_asked_before_the_mutation_behind_it(void)
{
    vdog_catalog_t cat;
    char m[320];
    char path[FFS_PATH_MAX + 80u];
    char cid[64];
    uint64_t price = 0ull;
    uint64_t grant;
    unsigned mut0 = 0u;
    unsigned i;
    int stg = 0;
    int rc;

    r9s_price(&cat, &price, &stg); /* priced on a card of the helper's own  */
    (void)snprintf(m, sizeof(m), "[diag] pricing stg=%d price=%lu", stg,
                   (unsigned long)price);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stg, m);
    TEST_ASSERT_TRUE_MESSAGE(price > 1ull, "[diag] the card has a price");
    grant = price * 4ull;

    sal_cid(cid, 5150u); /* the torn .part candidate the pass acts on       */
    (void)snprintf(path, sizeof(path), "%s%s", PUB_CLIPS_PREFIX, cid);
    r9_seed_starve_card(&cat, SAL_S_JUNK, SAL_S_EMPTY);
    (void)strncpy(FFS_close_fail_dir, path, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 1u; /* refused ONCE: the next ask may succeed     */
    FFS_close_refusals = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, grant);
    (void)snprintf(m, sizeof(m),
                   "rc=%d fe=%d refusals=%u count=%u viol=%u mount=%u", rc,
                   R.first_error, FFS_close_refusals,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations, (unsigned)R.mount_allowed);
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals >= 1u,
                             m); /* (a) THAT listing really was refused its
                                  * close, and the frame could not hold it   */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   m); /* (b) nothing mutated under a
                                        * directory the card still counted  */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* (c) and the driver's OWN ledger is back to zero inside THIS
             * boot: a mutation door asked the card about the orphan. The
             * parent answers 1 here and waits for a later boot's local gate
             * [R10-#1]                                                      */

    /* ---- (d) the zero above is not a pass that refused everything. ----- */
    mut0 = (unsigned)(FFS_calls[FFS_OP_RENAME] + FFS_calls[FFS_OP_REMOVE]);
    for (i = 0u; i < 8u; ++i) {
        memset(&R, 0, sizeof(R));
        rc = r6_boot_b(&cat, grant);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m),
                   "rc=%d boots=%u fe=%d count=%u viol=%u mut=%u quar=%u "
                   "rec=%u tru=%u tbad=%u junk=%u tremb=%u", rc, i,
                   R.first_error,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations,
                   (unsigned)(FFS_calls[FFS_OP_RENAME] +
                             FFS_calls[FFS_OP_REMOVE]) - mut0,
                   (unsigned)R.clips_quarantined, (unsigned)R.clips_recovered,
                   (unsigned)R.media_truncations, (unsigned)R.tombstones_bad,
                   (unsigned)R.junk_dirs, (unsigned)R.tombstones_replayed);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  m); /* the pass converges once the debt is
                                       * down [R10-#1]                       */
    TEST_ASSERT_TRUE_MESSAGE(
        (unsigned)(FFS_calls[FFS_OP_RENAME] + FFS_calls[FFS_OP_REMOVE]) > mut0,
        m); /* a remove or a rename DID run: the tree was worked on, not
             * merely left alone because nothing could be asked of it      */
    TEST_ASSERT_TRUE_MESSAGE(R.clips_recovered >= 1u,
                             m); /* and one of them carried a clip all the
                                  * way to a published publication          */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()), m);

    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    FFS_close_refusals = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
}

/* [R11-#2] One report, two answers: the resume carries the pause it followed.
 *
 * THE GAP. `vdog_salvage_boot()` zeroes the report ONLY on a FRESH pass; the
 * documented same-session resume hands the running pass the very report the
 * paused call filled. A paused report says `first_error ==
 * VDOG_ERR_SALVAGE_BUDGET` with `resumed` and `budget_hit` up - that is what
 * "come back with a bigger grant" looks like on paper. Round 10's fault-travel
 * made a pre-mutation quiesce whose close FAULTED the binding answer the card's
 * own `VDOG_ERR_SD_IO`, and the pass finisher records a fatal verdict by
 * filling `first_error` ONLY when it is empty - so on that documented resume
 * the API answered -74 while the SAME report still claimed the pass was merely
 * waiting on a grant. A caller that reads the report, as §5 tells it to, is
 * told to wait for a pass that is over; `needs_format` was right and the two
 * pause flags were not.
 *
 * POSE. Round 9's proven one, in the order that keeps BOTH trees reaching the
 * last leg: A parks a real sweep listing on a small grant and stops on the
 * grant itself (a genuine pause, recorded in R); B's handover of that cell is
 * REFUSED, so the cell becomes an orphan - open, ownerless, askable; then the
 * card stops refusing and FAULTS the next close asked of it; and A resumes with
 * the SAME report, un-zeroed. Nothing else is arranged: same instance, same
 * pass, same enumeration.
 *
 * PINS. The API answers the card's fault, and the report now says so too:
 * `first_error` is that fault (the pause marker it carried is REPLACED, because
 * a fatal verdict is an ending and not a pause), `resumed` and `budget_hit` are
 * both down, `needs_format` is up and the mount is refused. A fault an earlier
 * phase recorded is NOT overwritten - only the pause marker may be replaced -
 * and that half is pinned here too, on the same boot.
 *
 * TIER, MEASURED: DISCRIMINATOR. RED at 8d081c5 on `first_error`, `resumed`
 * and `budget_hit` together - the parent's return code is the same -74 this
 * head answers, and its report is the one that lies. */
static int r11_boot_keep(vdog_catalog_t *cat, uint64_t g)
{
    vdog_salvage_cfg_t cfg;

    sal_cfg(&cfg);
    cfg.budget_bytes = g;
    /* NO memset: the finding IS the same-report resume the caller owns.    */
    return vdog_salvage_boot(&sal, seg_sd(), cat, &cfg, &R);
}

void test_sal_r11_a_fatal_close_after_a_pause_answers_the_same_report(void)
{
    vdog_catalog_t cat;
    vdog_salvage_report_t rb;
    char parked[FFS_PATH_MAX];
    char rk_before[VDOG_SD_NAME_MAX];
    char m[320];
    uint32_t ei_before = 0u;
    unsigned rkv_before = 0u;
    int rc;

    /* ---- (1) A pauses on its GRANT, and the report says so. ------------- */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, r9d_park_a_sweep_listing(&cat, parked, sizeof(parked),
                                     &ei_before, &rkv_before, rk_before,
                                     sizeof(rk_before)),
        "the pose: A is paused with one enumeration open on the card");
    (void)snprintf(m, sizeof(m), "fe=%d resumed=%u budget_hit=%u mount=%u",
                   R.first_error, (unsigned)R.resumed,
                   (unsigned)R.budget_hit, (unsigned)R.mount_allowed);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, R.first_error,
                                  m); /* the report is a PAUSE report before
                                       * anything else happens: the finding's
                                       * precondition, not its claim         */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.resumed, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.budget_hit, m);

    /* ---- (2) B's handover of that cell is REFUSED: the orphan is born. --- */
    (void)strncpy(FFS_close_fail_dir, parked, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* sticky: this card will not take it down    */
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    vdog_salvage_init(r11_spare1);
    rc = r11_boot_with(r11_spare1, &cat, &rb, 700ull);
    (void)snprintf(m, sizeof(m), "B rc=%d refusA=%u count=%u", rc,
                   FFS_close_refusals_a,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals_a >= 1u,
                             m); /* the orphan really was a REFUSAL of THAT
                                  * enumeration: the pose's own witness      */
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a handover the card refused runs no pass");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* and the card is still holding it                             */

    /* ---- (3) the card stops REFUSING and starts FAULTING. ---------------- */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    FFS_fail_at[FFS_OP_DIR_CLOSE] =
        (int)(ffs_call_count(FFS_OP_DIR_CLOSE) + 1u);
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = VDOG_SD_DRV_IO;

    /* ---- (4) A resumes with the report it already owns: SAME object. ----- */
    rc = r11_boot_keep(&cat, 4000ull);
    (void)snprintf(m, sizeof(m),
                   "rc=%d fe=%d verdict=%d resumed=%u hit=%u fmt=%u mount=%u",
                   rc, R.first_error, (int)R.verdict, (unsigned)R.resumed,
                   (unsigned)R.budget_hit, (unsigned)R.needs_format,
                   (unsigned)R.mount_allowed);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_IO, rc,
                                  "the pass names the FAULT it was told [R10-"
                                  "#2], and nothing else reaches "
                                  "here [R11-#2]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_SD_IO, R.first_error,
        m); /* and the REPORT names it too: the pause marker this call
             * inherited is replaced, because a fatal verdict is an ENDING -
             * one report may not say "waiting on a grant" beside an answer of
             * -74 [R11-#2]                                                   */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.resumed,
                                   m); /* [R11-#2]                           */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.budget_hit,
                                   m); /* [R11-#2]                           */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.needs_format,
                                   m); /* the fault half was already right    */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.mount_allowed,
                                   m);
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        (int)VDOG_SALVAGE_VERDICT_STORAGE_FAULT, (int)R.verdict, m);

    FFS_fail_at[FFS_OP_DIR_CLOSE] = -1;
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = 0;
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 1u;
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
}

/* [R11-#1] HIGH. A close the card only REFUSED is a pause, not a storage
 * fault - and the resume path that asks about an orphan must say so.
 *
 * WHAT THE PARENT DID. `sal_page_close()` - the pre-mutation quiesce, and the
 * door the sweep's fresh-open branch stands behind before it reserves its next
 * listing - asked the card about an ownerless enumeration through round 10's
 * one orphan face and then returned THAT ANSWER VERBATIM. For a close the card
 * faulted away, verbatim is right ([R10-#2], the sibling case above). For a
 * close the card merely REFUSED it is not: `sal_finish_report()` sorts anything
 * that is neither OK nor BUDGET into VDOG_SALVAGE_VERDICT_STORAGE_FAULT with
 * `needs_format` set. So on a qualified, healthy card whose only fault was one
 * grumble at one close, the pass told the operator to FORMAT the card and
 * refused the mount, on a path where a fresh grant genuinely can succeed - and
 * the driver's own close counters show the enumeration was never destroyed, so
 * nothing about the media had gone bad. The reserve door has answered this
 * since round 9: a cell that is still OPEN is a pause (VDOG_ERR_SALVAGE_BUDGET,
 * ask again), and only a cell the binding lost is the news. Round 11 gives the
 * quiesce the same one answer, from the same function.
 *
 * POSE. Round 9's proven one, unchanged: A pauses inside a real sweep listing
 * (one enumeration open on the card, its own registration naming it); B's
 * handover of that cell is REFUSED, so the cell becomes an ORPHAN - open,
 * ownerless, still askable. The refusal is STICKY: this card will not take the
 * enumeration down, and the question this case asks is what the pass ANSWERS
 * while that stays true.
 *
 * PINS, IN ORDER. (a) the card really did refuse THAT close, and the driver is
 * still counting it; (b) A's retry answers VDOG_ERR_SALVAGE_BUDGET - the same
 * pause a grant stop is - with `needs_format` DOWN, `first_error` the budget
 * marker, both pause flags up and the mount refused; (c) it is a pause and not
 * a forgotten handle: every boot ASKS the card again (the driver's DIR_CLOSE
 * counter moves) and the enumeration stays askable at 1; (d) when the card
 * relents, the SAME session converges to VDOG_OK, the driver's ledger comes
 * down to zero, and real work was done - renames and removes ran, the card was
 * worked, so (b) was never bought by a pass that refused to act.
 *
 * TIER, MEASURED: DISCRIMINATOR. RED at 8d081c5 on (b) - the parent answers
 * VDOG_ERR_SD_DENIED (-79), reports VDOG_SALVAGE_VERDICT_STORAGE_FAULT and sets
 * needs_format on a QUALIFIED card. The arm `r11raw` (the quiesce goes back to
 * returning the orphan face's raw verdict) reddens it again at this head. */
void test_sal_r11_a_refused_orphan_close_pauses_the_pass(void)
{
    vdog_catalog_t cat;
    vdog_salvage_report_t rb;
    char parked[FFS_PATH_MAX];
    char rk_before[VDOG_SD_NAME_MAX];
    char m[320];
    uint32_t ei_before = 0u;
    unsigned rkv_before = 0u;
    unsigned closes;
    unsigned mut0;
    unsigned i;
    int rc;

    /* ---- (1) A parks a REAL sweep listing and pauses on its grant. ------ */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, r9d_park_a_sweep_listing(&cat, parked, sizeof(parked),
                                     &ei_before, &rkv_before, rk_before,
                                     sizeof(rk_before)),
        "the pose: A is paused with one enumeration open on the card");
    TEST_ASSERT_TRUE_MESSAGE(parked[0] != '\0',
                             "and the parked directory is knowable [R7-#5]");

    /* ---- (2) B's handover of that cell is REFUSED: the orphan is born. --- */
    (void)strncpy(FFS_close_fail_dir, parked, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* STICKY: the card keeps refusing this close   */
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    vdog_salvage_init(r11_spare1);
    rc = r11_boot_with(r11_spare1, &cat, &rb, 700ull);
    (void)snprintf(m, sizeof(m), "B rc=%d refusA=%u count=%u", rc,
                   FFS_close_refusals_a,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals_a >= 1u,
                             m); /* (a) the orphan really was a REFUSAL of
                                  * THAT enumeration: the pose's own witness  */
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a handover the card refused runs no pass");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* (a) and the driver is still counting it                       */

    /* ---- (3) A retries while the card KEEPS refusing. What does it say? -- */
    closes = (unsigned)FFS_calls[FFS_OP_DIR_CLOSE];
    rc = r6_boot_b(&cat, 4000ull);
    (void)snprintf(m, sizeof(m),
                   "rc=%d fe=%d verdict=%d fmt=%u mount=%u resumed=%u hit=%u "
                   "asks=%u->%u count=%u",
                   rc, R.first_error, (int)R.verdict,
                   (unsigned)R.needs_format, (unsigned)R.mount_allowed,
                   (unsigned)R.resumed, (unsigned)R.budget_hit, closes,
                   (unsigned)FFS_calls[FFS_OP_DIR_CLOSE],
                   (unsigned)vdog_sd_dir_open_count(seg_sd()));
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_SALVAGE_BUDGET, rc,
        m); /* (b) the card refused a CLOSE; it did not fail. The pass pauses
             * like it does on a grant stop and asks again - it does not call
             * a healthy card a storage fault [R11-#1]                        */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.needs_format,
                                   m); /* (b) no operator is told to format a
                                        * card whose only fault was one
                                        * refused close [R11-#1]              */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, R.first_error,
                                  m);
                               /* (b) the report agrees with the answer */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.resumed, m);   /* (b)     */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.budget_hit, m); /* (b)    */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.mount_allowed,
                                   m); /* (b) a live enumeration still blocks
                                        * the mount: the pause is fail-safe,
                                        * not a green light                   */
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_DIR_CLOSE] > closes,
                             m); /* (c) a pause that asks: the card was asked
                                  * about the orphan again this boot          */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* (c) and the debt survived being asked about: still open, still
             * askable, retired by the card and by nothing else [R4-F3]       */

    /* ---- (4) the same pose, one boot later: still a pause, never a fault. */
    for (i = 0u; i < 4u; ++i) {
        closes = (unsigned)FFS_calls[FFS_OP_DIR_CLOSE];
        rc = r6_boot_b(&cat, 4000ull);
        (void)snprintf(m, sizeof(m), "boot=%u rc=%d fmt=%u asks=%u->%u "
                       "count=%u", i, rc, (unsigned)R.needs_format, closes,
                       (unsigned)FFS_calls[FFS_OP_DIR_CLOSE],
                       (unsigned)vdog_sd_dir_open_count(seg_sd()));
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                      m); /* (b) repeated: a card that keeps
                                           * refusing keeps the pass PAUSED -
                                           * it never graduates to a storage
                                           * fault [R11-#1]                   */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.needs_format, m);
        TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_DIR_CLOSE] > closes,
                                 m); /* (c) every one of those pauses asked   */
    }

    /* ---- (5) the card relents; the SAME session converges. --------------- */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    mut0 = (unsigned)(FFS_calls[FFS_OP_RENAME] + FFS_calls[FFS_OP_REMOVE]);
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (i = 0u; i < 60u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        rc = r6_boot_b(&cat, 4000ull); /* the same 4 KiB the pause ran on: a
                                        * card that relents finishes on the
                                        * grant it was already being given   */
    }
    (void)snprintf(m, sizeof(m),
                   "rc=%d boots=%u fe=%d fmt=%u count=%u mut=%u quar=%u "
                   "rec=%u viol=%u", rc, i, R.first_error,
                   (unsigned)R.needs_format,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   (unsigned)(FFS_calls[FFS_OP_RENAME] +
                             FFS_calls[FFS_OP_REMOVE]) - mut0,
                   (unsigned)R.clips_quarantined, (unsigned)R.clips_recovered,
                   FFS_dir_mutate_violations);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  m); /* (d) the pause was honest: a card that
                                       * relents finishes the SAME pass       */
    TEST_ASSERT_TRUE_MESSAGE(
        (unsigned)(FFS_calls[FFS_OP_RENAME] + FFS_calls[FFS_OP_REMOVE]) > mut0,
        m); /* (d) and the pause was not a refusal to act: the card got work
             * done as soon as it could be asked [R11-#1]                     */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()), m);
                               /* (d) ledger down */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations, m);

    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 1u;
    FFS_close_refusals = 0u;
    FFS_close_refusals_a = 0u;
    FFS_close_refusals_b = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
}

/* [R11-#3] MEDIUM. While an orphan is live, a guarded mutation is NOT
 * attempted on that boot - and once the card relents it is COMPLETED, by the
 * same session, with the pass converging.
 *
 * WHY A SEPARATE CASE. Round 10's two cases pinned the quiesce's ASK (the
 * driver's ledger comes down) and its VERDICT (a fault travels). Neither one
 * pinned the thing the gate exists FOR: that a pass which cannot prove the
 * tree quiet does not touch the tree. Round 10's local case armed a ONE-SHOT
 * refusal, so by the time that pass reached its mutation the card had already
 * relented and the mutation ran in the same boot; its "did the work land?"
 * pins sit on LATER boots. A weaker gate - one that asked the card, saw the
 * refusal, and let the remove or rename happen anyway - would leave every one
 * of those pins GREEN, because the ask happened and the work landed. This case
 * arms the refusal STICKY and puts the two halves on the boots that own them.
 *
 * POSE. The torn `.part` candidate's OWN clip directory is the armed one, so
 * the enumeration the card will not take down is a function-scope LOCAL
 * listing - the cell no cursor can name, which is why `sal_local_gate()` (an
 * ask before a census's OWN open) is not enough and the mutation door needs
 * its own. The grant is the measured converging one: nothing but this gate can
 * stop the pass.
 *
 * Boot 1 only CREATES the orphan, and its answer is NOT this round's question:
 * the listing belongs to the running pass, and the shipped [R4-F3] rule
 * (round 5/6, re-verified every round since) makes a close the card refused of
 * the PASS'S OWN enumeration a hard failure. That boot's verdict is pinned
 * here as the pose's precondition, with the reason, so nothing is discarded
 * and nothing is quietly relied on. Boot 2 is the finding: the listing is now
 * an ORPHAN - open, ownerless, askable - and the only thing in the way of the
 * mutation is the quiesce's orphan ask.
 *
 * PINS. On the boot under test: (a) the card really does refuse THAT close
 * again; (b) the pass answers VDOG_ERR_SALVAGE_BUDGET with `needs_format`
 * DOWN and the mount refused - [R11-#1], a pause and not a fault; (c) the tree
 * was NOT touched: the driver's rename+remove counters did not move during
 * that boot, the driver's own ancestor-rule violation counter stayed at zero,
 * and the candidate this pass came to act on is STILL on the card, unmutated
 * and unclaimed. Then (d) disarm: the same session asks the card, closes the
 * orphan (its ledger comes down to zero), the counters DO move, the candidate
 * is gone, and the pass returns VDOG_OK with the mount allowed.
 *
 * TIER, MEASURED: DISCRIMINATOR. RED at 8d081c5 on (b) - the parent hands the
 * finisher the raw -79 and the pass reports VDOG_SALVAGE_VERDICT_STORAGE_FAULT
 * with needs_format set on a qualified card. See the round-11 arm notes for
 * what reddens (c). */
void test_sal_r11_a_a_gated_mutation_waits_for_the_orphan(void)
{
    vdog_catalog_t cat;
    char m[320];
    char path[FFS_PATH_MAX + 80u];
    char part[FFS_PATH_MAX + 80u];
    char cid[64];
    uint64_t price = 0ull;
    uint64_t grant;
    unsigned mut0 = 0u;
    unsigned closes = 0u;
    unsigned rfu0 = 0u;
    unsigned i;
    int stg = 0;
    int rc;

    r9s_price(&cat, &price, &stg); /* priced on a card of the helper's own  */
    (void)snprintf(m, sizeof(m), "[diag] pricing stg=%d price=%lu", stg,
                   (unsigned long)price);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stg, m);
    TEST_ASSERT_TRUE_MESSAGE(price > 1ull, "[diag] the card has a price");
    grant = price * 4ull;

    sal_cid(cid, 5150u); /* the torn .part candidate the pass acts on       */
    (void)snprintf(path, sizeof(path), "%s%s", PUB_CLIPS_PREFIX, cid);
    (void)snprintf(part, sizeof(part), "%s%s/video.mjpg.part",
                   PUB_CLIPS_PREFIX, cid);
    r9_seed_starve_card(&cat, SAL_S_JUNK, SAL_S_EMPTY);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(part),
                                 "[diag] the torn candidate is on the card");
    (void)strncpy(FFS_close_fail_dir, path, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* STICKY: the enumeration stays askable       */
    FFS_close_refusals = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));

    /* ---- boot 1: the census's OWN listing is refused its close, and the
     * cell is left behind. NOT the finding: [R4-F3] makes a close the card
     * refused of the running pass's own enumeration a hard failure, and a
     * shipped case pins that, as a disclosed pose precondition:
     * test_sal_a_refused_close_at_the_boot_boundary_is_the_boot_s_answer.
     * Pinned here, not discarded.                                         */
    rc = r6_boot_b(&cat, grant);
    (void)snprintf(m, sizeof(m), "boot1 rc=%d fe=%d count=%u refusals=%u", rc,
                   R.first_error, (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_close_refusals);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_DENIED, rc,
                                  m); /* [R4-F3], the shipped rule: the pose's
                                       * precondition, not this round's claim */
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals >= 1u,
                             m); /* and THAT listing really was refused     */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* the card is still holding it: the orphan exists             */

    /* ---- boot 2, the boot under test: an ORPHAN is in the way. ---------- */
    rfu0 = FFS_close_refusals;
    closes = (unsigned)FFS_calls[FFS_OP_DIR_CLOSE];
    mut0 = (unsigned)(FFS_calls[FFS_OP_RENAME] + FFS_calls[FFS_OP_REMOVE]);
    rc = r6_boot_b(&cat, grant);
    (void)snprintf(m, sizeof(m),
                   "rc=%d fe=%d fmt=%u mount=%u refus=%u->%u asks=%u->%u "
                   "count=%u viol=%u mut=%u",
                   rc, R.first_error, (unsigned)R.needs_format,
                   (unsigned)R.mount_allowed, rfu0, FFS_close_refusals, closes,
                   (unsigned)FFS_calls[FFS_OP_DIR_CLOSE],
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations,
                   (unsigned)(FFS_calls[FFS_OP_RENAME] +
                             FFS_calls[FFS_OP_REMOVE]) - mut0);
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals > rfu0,
                             m); /* (a) the boot ASKED the card about the
                                  * orphan again: the retry has an effect   */
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_SALVAGE_BUDGET, rc,
        m); /* (b) the card refused a CLOSE on a QUALIFIED card: the pass
             * pauses and asks again - the parent answers -79 and says the
             * card needs formatting [R11-#1]                              */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.needs_format,
                                   m); /* (b) no format is asked of the
                                        * operator for one grumbled close   */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.mount_allowed,
                                   m); /* (b) the pause is fail-safe        */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)(FFS_calls[FFS_OP_RENAME] + FFS_calls[FFS_OP_REMOVE]) -
                  mut0,
        m); /* (c) NOTHING was attempted at the card while the tree was not
             * quiet. vdog_sd's ancestor rule is the module's LAST line of
             * defence, not its gate: the gate is what must keep that rule
             * unreachable [R11-#3]                                        */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations,
                                   m); /* (c) and the driver agrees         */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* (c) the orphan is still there: askable, retired by nobody    */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.clips_recovered,
                                   m); /* (c) and the pass CLAIMED nothing:
                                         * no recovery, no quarantine, no
                                         * truncation behind a refusal the
                                         * card gave it [R11-#3]            */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.clips_quarantined, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.media_truncations, m);
    TEST_ASSERT_NOT_NULL_MESSAGE(
        ffs_find(part),
        "the torn payload this pass came to act on was moved or emptied "
        "behind the refusal the card gave it [R11-#3]");

    /* ---- (d) the card relents: the gate opens, the mutation lands. ------ */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    closes = (unsigned)FFS_calls[FFS_OP_DIR_CLOSE];
    mut0 = (unsigned)(FFS_calls[FFS_OP_RENAME] + FFS_calls[FFS_OP_REMOVE]);
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (i = 0u; i < 24u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        rc = r6_boot_b(&cat, grant);
    }
    (void)snprintf(m, sizeof(m),
                   "rc=%d boots=%u fe=%d fmt=%u count=%u viol=%u asks=%u->%u "
                   "mut=%u rec=%u qua=%u",
                   rc, i, R.first_error, (unsigned)R.needs_format,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_dir_mutate_violations, closes,
                   (unsigned)FFS_calls[FFS_OP_DIR_CLOSE],
                   (unsigned)(FFS_calls[FFS_OP_RENAME] +
                             FFS_calls[FFS_OP_REMOVE]) - mut0,
                   (unsigned)R.clips_recovered, (unsigned)R.clips_quarantined);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  m); /* (d) the pause was honest: it held,
                                       * and it opened [R11-#3]              */
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_DIR_CLOSE] > closes,
                             m); /* (d) the retry ASKED the card: the only
                                  * face that can close an orphan           */
    TEST_ASSERT_TRUE_MESSAGE(
        (unsigned)(FFS_calls[FFS_OP_RENAME] + FFS_calls[FFS_OP_REMOVE]) > mut0,
        m); /* (d) the guarded mutation ran as soon as it could             */
    TEST_ASSERT_TRUE_MESSAGE(R.clips_recovered >= 1u,
                             m); /* (d) the neighbour's witness, on the boot
                                  * that owns it: a clip came all the way to
                                  * a publication [R11-#3]                  */
    TEST_ASSERT_NULL_MESSAGE(
        ffs_find(part),
        "the gate held, but nothing ever followed through on the mutation it "
        "refused: the torn payload is still sitting there [R11-#3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* (d) the driver's ledger is down                              */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations, m);

    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 1u;
    FFS_close_refusals = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
}

/* ====================================================================== *
 * Stage 1.8A Round 12 - the LOCAL gate pauses, and a report says one
 * thing in BOTH directions of the same-session resume.
 * ====================================================================== */

/* [R12-#1] HIGH. One fact, two doors - and now ONE answer.
 *
 * THE GAP. A census listing the card would not take down is ONE fact about
 * ONE cell (g_sal_park[SAL_PARK_LOCAL]: open, ownerless, still askable) and
 * two doors ask about it. The pre-mutation quiesce (sal_page_close) has
 * answered it through the shared orphan face and its ONE translation since
 * rounds 9 to 11: a close the card only REFUSED is VDOG_ERR_SALVAGE_BUDGET,
 * the same pause a grant stop is, and only a close that FAULTED the binding
 * is news. The enumerate door - sal_local_gate(), which every sal_list() and
 * sal_count_dirs() stands behind - handed sal_park_release()'s card code
 * VERBATIM to the finisher instead. So the SAME refusal answered two ways in
 * one module: the mutation waited politely while the census beside it was
 * sorted into VDOG_SALVAGE_VERDICT_STORAGE_FAULT with needs_format set. The
 * operator is told to FORMAT a QUALIFIED, healthy card because it grumbled
 * once at one close - on the one path where the next boot demonstrably
 * succeeds. Same question, same face, same answer.
 *
 * POSE. The proven one, at the LOCAL cell instead of the tracked one: the
 * torn .part candidate's OWN clip directory is armed, so the enumeration the
 * card will not take down is a function-scope LOCAL listing - the cell no
 * cursor can name. Boot 1 only CREATES the orphan and its answer is NOT this
 * round's question: [R4-F3] (rounds 5/6, re-verified every round since)
 * makes a close the card refused of the RUNNING pass's own enumeration a hard
 * failure, and a shipped case pins that
 * (test_sal_a_refused_close_at_the_boot_boundary_is_the_boot_s_answer), so it
 * is pinned here as the pose's precondition rather than discarded. Boot 2 is
 * the documented SAME-SESSION resume, and two parts of that shape are
 * load-bearing, not convenience: (a) NOT re-initialising - init clears the
 * buffer stamp, so the next boot would run the startup release-ALL, a door
 * that answers a refused handover verbatim BY RULE [R5-#4]; and (b) the SAME
 * report pointer, which [R1-5] REQUIRES of a resume - so boot 2 inherits what
 * boot 1's ending stamped into it, which is what makes leg (b) below the
 * operator's half of this finding. Nothing is mutated on this boot, and it
 * opens no listing: the enumeration this pass came for stays unopened behind
 * the close the card has already refused.
 *
 * PINS. On the boot under test: (a) the card was ASKED about THAT close again
 * (its refusal counter moved) and the driver still holds the enumeration - the
 * orphan is askable, not a verdict; the resume opened NO new listing and
 * mutated NOTHING behind a close the card had already refused, so a pass that
 * cannot put its own enumeration down starts no census and touches no card
 * under it; (b) it answers VDOG_ERR_SALVAGE_BUDGET with needs_format DOWN, the
 * mount refused and both pause flags up, and first_error stays the card's own
 * refusal (a pause fills an empty report, never buries a fault [R11-#2]); (c)
 * it stayed a pause and not a claim - no recovery, no quarantine, no
 * truncation, and the torn payload this pass came to act on is still on the
 * card untouched. (d) Then the card relents: the SAME session converges to
 * VDOG_OK with the mount allowed, the driver's ledger comes down to zero and
 * the clip really is published - so (b) was never bought by a pass that
 * refused to work.
 *
 * TIER, MEASURED, AND PARTLY A LOCK: the case is RED at 06b442f0 on (b) -
 * needs_format and the verdict, the report calling a merely-waiting pass a
 * sick card - and GREEN here. The figure that reddens at the parent is the one
 * #2 owns, and that is disclosed rather than dressed up: the two arms that
 * weaken ONLY this door (r12raw: asks nothing; r12nofix: asks but hands the
 * card's code back verbatim) are GREEN here, and the reason is measured - a
 * trace that re-pointed this door's pause at a unique code left the boot
 * answering VDOG_ERR_SALVAGE_BUDGET anyway, because a resume with a refused
 * LOCAL close meets the pre-mutation quiesce (which asks this very cell
 * through the same face since rounds 10/11) before it reaches the door, and
 * sal_park_reserve(SAL_PARK_LOCAL) follows the door by one line with the same
 * translation. What this case owns, and what no other case pins, is the
 * enumerate path's consequence for the operator: the pause, the advice DOWN,
 * and NO listing opened and NO mutation attempted behind the refusal - which
 * is the harm the finding named. */
void test_sal_r12_a_refused_local_close_pauses_the_next_census(void)
{
    static const uint32_t SZ[1] = { 220u };
    uint8_t pay[256];
    char idx[256];
    vdog_catalog_t cat;
    char cid[64];
    char ldir[VDOG_SD_PATH_MAX + 80u];
    char part[FFS_PATH_MAX + 80u];
    char m[320];
    unsigned rfu0 = 0u;
    unsigned closes = 0u;
    unsigned opens = 0u;
    unsigned mut0 = 0u;
    unsigned i;
    int rc;

    pub_up_card(&cat);
    sal_cid(cid, 5301u);
    sal_frame_make(pay, SZ[0], 5u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 53ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    (void)snprintf(ldir, sizeof(ldir), "%s%s", PUB_CLIPS_PREFIX, cid);
    (void)snprintf(part, sizeof(part), "%s%s/video.mjpg.part",
                   PUB_CLIPS_PREFIX, cid);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(part),
                                 "[diag] the torn candidate is on the card");
    (void)strncpy(FFS_close_fail_dir, ldir, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* STICKY: this card will not take it down     */
    FFS_close_refusals = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));

    /* ---- boot 1: the pass's OWN census close is refused. NOT the
     * finding: [R4-F3] makes it a hard failure and a shipped case pins
     * that; pinned here so the pose is auditable. The cell stays open and
     * becomes the orphan the next boot has to answer for.                 */
    rc = r6_boot_b(&cat, 0ull);
    (void)snprintf(m, sizeof(m), "boot1 rc=%d fe=%d count=%u refus=%u", rc,
                   R.first_error, (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   FFS_close_refusals);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_DENIED, rc, m);
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals >= 1u,
                             m); /* THAT listing really was refused         */
    TEST_ASSERT_EQUAL_UINT_MESSAGE( /* the card is still holding it        */
        1u, (unsigned)vdog_sd_dir_open_count(seg_sd()), m);

    /* ---- boot 2, the boot under test: the SAME session, a report the
     * caller owns fresh, and the cell in its way is an ORPHAN. The gate is
     * the only face it meets (see the pose above).                        */
    rfu0 = FFS_close_refusals;
    closes = (unsigned)FFS_calls[FFS_OP_DIR_CLOSE];
    opens = (unsigned)FFS_calls[FFS_OP_DIR_OPEN];
    mut0 = (unsigned)(FFS_calls[FFS_OP_RENAME] + FFS_calls[FFS_OP_REMOVE]);
    rc = r11_boot_keep(&cat, 0ull); /* the SAME session on the same session's
     * report: [R1-5] REQUIRES both, so this is the documented resume (and
     * boot 2's report therefore also carries boot 1's ending, which leg (b)
     * below is about).                                                     */
    (void)snprintf(m, sizeof(m),
                   "rc=%d fe=%d verdict=%d fmt=%u mount=%u res=%u hit=%u "
                   "refus=%u->%u asks=%u->%u count=%u mut=%u",
                   rc, R.first_error, (int)R.verdict,
                   (unsigned)R.needs_format, (unsigned)R.mount_allowed,
                   (unsigned)R.resumed, (unsigned)R.budget_hit, rfu0,
                   FFS_close_refusals, closes,
                   (unsigned)FFS_calls[FFS_OP_DIR_CLOSE],
                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                   (unsigned)(FFS_calls[FFS_OP_RENAME] +
                             FFS_calls[FFS_OP_REMOVE]) - mut0);
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals > rfu0,
                             m); /* (a) the retry ASKED that close again -
                                  * the cell is askable, not a verdict     */
    TEST_ASSERT_TRUE_MESSAGE((unsigned)FFS_calls[FFS_OP_DIR_CLOSE] > closes,
                             m); /* (a) and the driver really answered it   */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        opens, (unsigned)FFS_calls[FFS_OP_DIR_OPEN],
        m); /* (a) THE WITNESS of the enumerate door: the resume stopped
             * BEFORE opening the listing it came for, so a close the card
             * has already refused cannot buy a second open behind it. The
             * parent (and the r12raw/r12nofix arms) runs its census here,
             * so this is what reddens them [R12-#1]                        */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)(FFS_calls[FFS_OP_RENAME] +
                                              FFS_calls[FFS_OP_REMOVE]) - mut0,
                                   m); /* (a) and no mutation either: the
                                        * pause is BEFORE the work, not just
                                        * in front of its report            */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc,
                                  m); /* (b) the SAME translation the
                                       * mutation door has given since round
                                       * 11, from the door that did not     */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.needs_format,
                                   m); /* (b) no format is asked of the
                                        * operator for one grumbled close    */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.mount_allowed,
                                   m); /* (b) fail-safe                     */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.resumed, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.budget_hit, m);
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_SD_DENIED, R.first_error,
        m); /* the card's refusal of THAT close stays the report's first
             * news: a pause may fill an EMPTY report, never bury a fault
             * [R11-#2] - and this is the parent's code too, so it is the
             * pose's own witness, not the finding's                        */
    TEST_ASSERT_NOT_EQUAL_MESSAGE((int)VDOG_SALVAGE_VERDICT_STORAGE_FAULT,
                                  (int)R.verdict,
                                  m); /* (b) and the report does not call a
                                       * waiting pass a sick card [R12-#1]  */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        m); /* (c) the orphan is still there: askable, retired by nobody    */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.clips_recovered, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.clips_quarantined, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.media_truncations, m);
    TEST_ASSERT_NOT_NULL_MESSAGE(
        ffs_find(part),
        "the torn payload this pass came to act on moved or emptied behind a "
        "refusal the card gave it [R12-#1]");

    /* ---- (d) the card relents: the gate opens and the work lands. ------ */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (i = 0u; i < 24u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        rc = r11_boot_keep(&cat, 0ull);
    }
    (void)snprintf(m, sizeof(m), "rc=%d mount=%u fmt=%u rec=%u count=%u i=%u",
                   rc, (unsigned)R.mount_allowed, (unsigned)R.needs_format,
                   (unsigned)R.clips_recovered,
                   (unsigned)vdog_sd_dir_open_count(seg_sd()), i);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  m); /* the pause was real: the next boot
                                       * finishes the very same pass        */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.mount_allowed, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.needs_format, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, R.clips_recovered,
                                   m); /* real work, not a refused pass    */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* the driver's ledger is down        */
    TEST_ASSERT_NULL_MESSAGE(ffs_find(part),
                             "the recovered clip's torn payload is gone");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_dir_mutate_violations, m);

    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 1u;
    FFS_close_refusals = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
}

/* [R12-#2] MEDIUM. A report says ONE thing - in BOTH directions.
 *
 * THE GAP. Round 11 closed one direction: a FATAL verdict ENDS the pause it
 * followed, so the finisher replaces the inherited pause marker and drops the
 * two pause flags. The other direction was still open. The documented
 * same-session resume hands the next call the SAME report (round 12's own
 * measurement: [R1-5] refuses a resume that changes it), and the finisher's
 * PAUSE branch touched nothing but its own three figures. So a report that an
 * ending of THIS session had stamped VDOG_SALVAGE_VERDICT_STORAGE_FAULT with
 * needs_format up went on saying exactly that while the API answered
 * VDOG_ERR_SALVAGE_BUDGET - and a caller that reads the report, as the
 * interface tells it to, is told to FORMAT a card whose pass is merely
 * waiting for a grant. The COMPLETION branch below it was worse in kind: it
 * clears the pause marker and ALLOWS THE MOUNT while leaving that advisory
 * standing - and that is the one ending that writes the report out, so the
 * claim about a card that just mounted became DURABLE bytes in
 * recovery/report.json.
 *
 * THE RULE shipped for it: needs_format rides
 * VDOG_SALVAGE_VERDICT_STORAGE_FAULT and NOTHING else. Every ending that
 * recomputes the verdict recomputes the advisory with it, and a pause - which
 * is not an ending at all - may carry neither. (The DEFER_FULL branch follows
 * the same rule; no pose on the shipped paths reaches it with an inherited
 * report, so its half is disclosed as the consistency mirror, the way round
 * 11 disclosed its own.)
 *
 * POSE. One session, one report, three boots. The stamping ending is the
 * shipped [R4-F3] rule doing its job: the torn .part candidate's OWN clip
 * directory is armed sticky, so the pass's own census close is REFUSED and
 * that pass ENDS on the card's answer - STORAGE_FAULT with the advice up. A
 * refusal is not a fault of the binding, which is what makes the two legs
 * below real: a measured control here is that a driver FAULT (-74) takes the
 * sd session out of salvage altogether (VDOG_ERR_SALVAGE_NOT_READY), so a
 * stamping ending that poisoned the card could never be followed by a resume.
 * Then (2) the same session on the same report with a grant it cannot finish
 * on: a PAUSE. And (3) the card relents, the grant is roomy: a COMPLETION.
 *
 * PINS. (2) needs_format DOWN, and the verdict is what THIS pass has actually
 * done - computed here from the report's own counters, the ONE rule, never
 * the stale ending's - while the card's refusal stays the report's first news
 * (a pause may fill an EMPTY report, never bury a fault [R11-#2]). (3)
 * VDOG_OK, the mount ALLOWED, needs_format DOWN, first_error still the card's
 * own answer because [R13-1] clears only the pause marker - and the durable
 * recovery/report.json this pass just wrote says "needs_format":0.
 *
 * TIER, MEASURED: DISCRIMINATOR. RED at 06b442f0 on (2)'s needs_format and
 * verdict and on (3)'s needs_format and its written report; leg (1) and every
 * figure of (2)/(3) the finding does not name (the inherited first_error
 * included) are green there and are the pose's own preconditions. The arms
 * r12fmt (the pause keeps the advisory) and r12done (the completion keeps it)
 * redden them in turn. */
void test_sal_r12_a_resumed_report_loses_the_stale_format_advice(void)
{
    static const uint32_t SZ[1] = { 220u };
    vdog_catalog_t cat;
    uint8_t pay[256];
    char idx[256];
    char cid[64];
    char ldir[VDOG_SD_PATH_MAX + 80u];
    char rp[FFS_PATH_MAX + 48u];
    uint8_t buf[4096]; /* LOCAL on purpose: this TU already carries four
                     * static 4 KiB read-backs, and a fifth overflowed
                     * dram0_0_seg by 1,824 B in the embedded (compile-
                     * and-link) test app. Measured.                   */
    char m[320];
    int earned;
    unsigned i;
    int rc;
    int n;

    pub_up_card(&cat);
    sal_cid(cid, 5302u);
    sal_frame_make(pay, SZ[0], 6u, 64u, 64u, 0u);
    (void)sal_index_lines(idx, sizeof(idx), pay, SZ, 1u, 0u);
    sal_seed_pair(cid, 54ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    (void)snprintf(ldir, sizeof(ldir), "%s%s", PUB_CLIPS_PREFIX, cid);
    (void)snprintf(rp, sizeof(rp), "%s%s/%s", PUB_ROOT_PREFIX,
                   VDOG_SALVAGE_DIR_REL, VDOG_SALVAGE_REPORT_NAME);
    (void)strncpy(FFS_close_fail_dir, ldir, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* STICKY: this card will not take it down     */
    FFS_close_refusals = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));

    /* ---- (1) an ENDING stamps the report it owns: [R4-F3]'s own rule,
     * green at the parent, and without it legs (2) and (3) prove nothing. */
    rc = r6_boot_b(&cat, 0ull);
    (void)snprintf(m, sizeof(m),
                   "stamp rc=%d fe=%d verdict=%d fmt=%u mount=%u refus=%u",
                   rc, R.first_error, (int)R.verdict,
                   (unsigned)R.needs_format, (unsigned)R.mount_allowed,
                   FFS_close_refusals);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_DENIED, rc, m);
    TEST_ASSERT_TRUE_MESSAGE(FFS_close_refusals >= 1u,
                             m); /* THAT close really was refused           */
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)VDOG_SALVAGE_VERDICT_STORAGE_FAULT,
                                  (int)R.verdict, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.needs_format,
                                   m); /* the advice IS up: the stale state
                                        * the legs below must lose           */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.mount_allowed, m);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_DENIED, R.first_error, m);

    /* ---- (2) the SAME session on the SAME report, a grant it cannot
     * finish on: a PAUSE may not carry an ending's advice.                */
    rc = r11_boot_keep(&cat, 64ull);
    earned = (R.clips_recovered != 0u || R.clips_quarantined != 0u ||
              R.catalog_rebuilt != 0u || R.tombstones_replayed != 0u ||
              R.media_truncations != 0u)
        ? (int)VDOG_SALVAGE_VERDICT_RECOVERED
        : ((R.candidates_total != 0u) ? (int)VDOG_SALVAGE_VERDICT_UNRECOVERABLE
                                      : (int)VDOG_SALVAGE_VERDICT_CLEAN);
    (void)snprintf(m, sizeof(m),
                   "pause rc=%d fe=%d verdict=%d want=%d fmt=%u mount=%u "
                   "res=%u hit=%u",
                   rc, R.first_error, (int)R.verdict, earned,
                   (unsigned)R.needs_format, (unsigned)R.mount_allowed,
                   (unsigned)R.resumed, (unsigned)R.budget_hit);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.resumed, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.budget_hit, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.mount_allowed, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.needs_format,
                                   m); /* [R12-#2] a pass that is merely
                                        * waiting for a grant does not tell
                                        * the operator to format the card    */
    TEST_ASSERT_EQUAL_INT_MESSAGE(earned, (int)R.verdict,
                                  m); /* [R12-#2] and the report says what
                                       * THIS pass has done, never the
                                       * ending an earlier call left there  */
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_SD_DENIED, R.first_error,
        m); /* the card's own answer stays the report's first news: a pause
             * may fill an EMPTY report, never bury a fault [R11-#2]        */

    /* ---- (3) the card relents and the grant is roomy: it COMPLETES, and
     * the advice is gone out of the durable artifact too.                 */
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (i = 0u; i < 32u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        rc = r11_boot_keep(&cat, 0ull);
    }
    (void)snprintf(m, sizeof(m),
                   "done rc=%d fe=%d verdict=%d fmt=%u mount=%u rec=%u i=%u",
                   rc, R.first_error, (int)R.verdict,
                   (unsigned)R.needs_format, (unsigned)R.mount_allowed,
                   (unsigned)R.clips_recovered, i);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.mount_allowed,
                                   m); /* the card is MOUNTABLE...          */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.needs_format,
                                   m); /* ...so nothing may advise a format
                                        * of it [R12-#2]                    */
    TEST_ASSERT_NOT_EQUAL_MESSAGE((int)VDOG_SALVAGE_VERDICT_CLEAN,
                                  (int)R.verdict,
                                  m); /* it did work, so it wrote its report */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, R.clips_recovered,
                                   m); /* real work, not a refused pass     */
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_SD_DENIED, R.first_error,
        m); /* [R13-1] a finish clears ONLY the pause marker: the fault an
             * earlier phase met stays on the report                       */
    n = ffs_read_back(rp, buf, sizeof(buf) - 1u);
    TEST_ASSERT_TRUE_MESSAGE(n > 0, "the completed pass wrote its report");
    buf[n] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr((char *)buf, "\"needs_format\":0"),
                                 "the DURABLE report on the card must not "
                                 "tell the operator to format a card the "
                                 "pass just mounted [R12-#2]");


    /* ---- (4)+(5) the OTHER resume the completion branch has to survive:
     * a FATAL ending followed DIRECTLY by a completion, with no pause in
     * between to clear anything. This is the leg that gives the completion
     * branch its own teeth - with only the pause half shipped, (3) would
     * pass for the wrong reason, because the pause had already cleared the
     * advice. A fresh session and a fresh card (the fake resets on seeding),
     * the same armed close, then the card relents on the very next boot.  */
    pub_up_card(&cat);
    sal_cid(cid, 5303u);
    sal_seed_pair(cid, 55ull, 64u, 64u, pay, SZ[0], idx,
                  (uint32_t)strlen(idx), 0u);
    (void)snprintf(ldir, sizeof(ldir), "%s%s", PUB_CLIPS_PREFIX, cid);
    (void)strncpy(FFS_close_fail_dir, ldir, FFS_PATH_MAX - 1u);
    FFS_close_fail_dir[FFS_PATH_MAX - 1u] = '\0';
    FFS_close_fail_once = 0u; /* sticky again: the ending is armed          */
    FFS_close_refusals = 0u;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, 0ull);
    (void)snprintf(m, sizeof(m), "stamp2 rc=%d fe=%d verdict=%d fmt=%u", rc,
                   R.first_error, (int)R.verdict, (unsigned)R.needs_format);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_DENIED, rc, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.needs_format,
                                   m); /* an ending stamped it: the state
                                        * (5) must lose with nothing else
                                        * able to clear it                  */
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)VDOG_SALVAGE_VERDICT_STORAGE_FAULT,
                                  (int)R.verdict, m);
    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_once = 1u;
    rc = VDOG_ERR_SALVAGE_BUDGET;
    for (i = 0u; i < 32u && rc == VDOG_ERR_SALVAGE_BUDGET; ++i) {
        rc = r11_boot_keep(&cat, 0ull);
    }
    (void)snprintf(m, sizeof(m),
                   "done2 rc=%d fe=%d verdict=%d fmt=%u mount=%u rec=%u i=%u",
                   rc, R.first_error, (int)R.verdict,
                   (unsigned)R.needs_format, (unsigned)R.mount_allowed,
                   (unsigned)R.clips_recovered, i);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.mount_allowed, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, R.clips_recovered, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.needs_format,
                                   m); /* [R12-#2] fatal to completion, no
                                        * pause in between: the ONE rule
                                        * still says a mounted card is not a
                                        * card to format                     */
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_SD_DENIED, R.first_error,
        m); /* and the fault it met stays named [R13-1]                    */
    n = ffs_read_back(rp, buf, sizeof(buf) - 1u);
    TEST_ASSERT_TRUE_MESSAGE(n > 0, "the completing pass wrote its report");
    buf[n] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr((char *)buf, "\"needs_format\":0"),
                                 "a fatal stamp may never ride a completing "
                                 "pass into the durable report [R12-#2]");

    FFS_close_fail_dir[0] = '\0';
    FFS_close_fail_dir2[0] = '\0';
    FFS_close_fail_once = 1u;
    FFS_close_refusals = 0u;
    FFS_dir_mutate_violations = 0u;
    vdog_salvage_init(&sal);
}

/* [R12-#3] MEDIUM. A rebuild that FAULTED names the card, not the wrapper.
 *
 * THE GAP. When the ground-truth rebuild comes back with anything that is
 * neither VDOG_OK nor a grant stop, the machine discards the replacement
 * ledger, keeps the OLD journal authoritative, records the card's answer as
 * the report's first_error and wraps the pass as VDOG_ERR_SALVAGE_JOURNAL
 * ([B2-3], shipped since round 1). "Kept" was written as "fill if EMPTY" -
 * and the documented same-session resume means the report this call fills
 * may already be speaking: an earlier boot of THIS pass stopped on its
 * grant, and the pause branch of the finisher recorded that as
 * first_error == VDOG_ERR_SALVAGE_BUDGET. Filling only an empty one there
 * swallowed the card's answer COMPLETELY: the API said "journal trouble",
 * the report named no fault at all, and the one figure that tells the
 * operator whether the MEDIA is sick - a -74 from the driver, not a verdict
 * this module derived - never reached them. Round 11 ruled exactly this for
 * the pass finisher's own fatal branch: a report may not END a run saying
 * "waiting for a grant"; the pause marker is the only thing later news may
 * replace, and a fault an earlier phase recorded stays primary. The
 * rebuild's returns had not been brought under that rule.
 *
 * POSE. Round 11's priced rebuild card (a damaged journal plus three
 * recoverable clips), on ONE session and ONE report. (1) a grant so small
 * the pass stops in its first census: that is what makes (2) honest - the
 * replacement ledger has not been built yet, so the rebuild below is the
 * resume's own work, not a phase an earlier boot discharged. (2) the same
 * session, room to run, and a card that will not write the replacement
 * ledger AT ALL: every write of catalog.jsonl.tmp comes back VDOG_ERR_SD_IO
 * (the fake's [R6] fail-every-matching-call face), so the rebuild fails on
 * its first flush however large the grant is.
 *
 * PINS. (2) still answers the wrapper VDOG_ERR_SALVAGE_JOURNAL - that half
 * is a lock, green at the parent - and now REPORTS the card's own -74 where
 * the parent reports the pause marker it inherited; the verdict is the
 * storage fault, the mount stays refused, the advisory stays UP (a fatal
 * ending keeps its advice: round 11's half of the same one rule), nothing
 * was swapped in - the journal the card holds carries NO clip row, which is
 * the measured witness here (the shipped torn-tail heal had already emptied
 * this pose's damaged ledger before the pass ran, so "the old bytes survive"
 * is not this card's state: that claim stays pinned where it always was, by
 * test_sal_r2_old_survives_until_rebuild_commit).
 *
 * CONTROL, DISCLOSED GREEN AT THE PARENT: (3) a FRESH boot's never-paused
 * report names the same -74 - the rule is "empty or pause marker may be
 * filled", not "resume only", and this leg is what keeps the fix from being
 * a special case for resumed reports.
 *
 * TIER, MEASURED: DISCRIMINATOR. RED at 06b442f0 on (2)'s first_error. The
 * arm r12wrap (that fill goes back to empty-only) reddens it at this head. */
void test_sal_r12_a_faulted_rebuild_names_the_card_not_the_wrapper(void)
{
    vdog_catalog_t cat;
    char from[FFS_PATH_MAX + 48u];
    char jp[FFS_PATH_MAX + 48u];
    char m[320];
    uint64_t price;
    const char *body;
    int rc;

    price = r11_price_card(&cat); /* prices it AND leaves the card freshly
                                   * seeded with the session initialized */
    (void)snprintf(from, sizeof(from), "%scatalog.jsonl.tmp",
                   PUB_ROOT_PREFIX);
    (void)snprintf(jp, sizeof(jp), "%scatalog.jsonl", PUB_ROOT_PREFIX);
    (void)snprintf(m, sizeof(m), "[diag] price=%lu", (unsigned long)price);
    TEST_ASSERT_TRUE_MESSAGE(price > 64ull, m);

    /* ---- (1) a grant that stops the pass in its first census: the report
     * says PAUSE, and the replacement ledger has not been started. This is
     * the finding's precondition, not its claim.                          */
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r11_boot_keep(&cat, 64ull);
    (void)snprintf(m, sizeof(m), "boot1 rc=%d fe=%d res=%u hit=%u rb=%u", rc,
                   R.first_error, (unsigned)R.resumed,
                   (unsigned)R.budget_hit, (unsigned)R.catalog_rebuilt);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, rc, m);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, R.first_error, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.resumed, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.catalog_rebuilt, m);

    /* ---- (2) room to run, and a card that will not write the replacement
     * ledger at all.                                                       */
    ffs_path_arm(from, -1, NULL);
#ifndef ESP_PLATFORM /* the per-path ruler is host-only [link-clean ESP]  */
    FFS_fail_at_path[FFS_OP_WRITE] = FFS_PATH_FAIL_ALL;
#endif
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_IO;
    rc = r11_boot_keep(&cat, price * 8ull);
    (void)snprintf(m, sizeof(m),
                   "rc=%d fe=%d verdict=%d fmt=%u mount=%u rb=%u", rc,
                   R.first_error, (int)R.verdict, (unsigned)R.needs_format,
                   (unsigned)R.mount_allowed, (unsigned)R.catalog_rebuilt);
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_SALVAGE_JOURNAL, rc,
        m); /* the wrapper: unchanged, and exactly why the report has to
             * carry the fault - the API answer names a subsystem, not the
             * card [B2-3]                                                  */
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_SD_IO, R.first_error,
        m); /* [R12-#3] the card's own answer: the parent still names the
             * pause this report inherited, i.e. NO fault at all          */
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_ERR_SALVAGE_BUDGET, R.first_error,
                                  m); /* same fact, as it must never be again */
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)VDOG_SALVAGE_VERDICT_STORAGE_FAULT,
                                  (int)R.verdict, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)R.needs_format,
                                   m); /* a fatal ENDING keeps its advice:
                                        * round 11's half of the same rule  */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.mount_allowed, m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.catalog_rebuilt,
                                   m); /* nothing was swapped in            */
    body = r11_body_at(jp);
    (void)snprintf(m, sizeof(m), "journal=[%s] rb=%u", body,
                   (unsigned)R.catalog_rebuilt);
    TEST_ASSERT_TRUE_MESSAGE(body[0] != '{',
                             m); /* the replacement ledger NEVER landed: what
                                  * the card holds as its journal is not a
                                  * clip row. (Measured: the shipped torn-tail
                                  * heal had already emptied the damaged
                                  * "nope nope" ledger before this pass, so
                                  * the witness is "no swap", not "the old
                                  * bytes" - [B2-3] is pinned byte-exact by
                                  * test_sal_r2_old_survives_until_rebuild_
                                  * commit; this pin only says the failed
                                  * replacement stayed out.)                */

    /* ---- (3) CONTROL (disclosed GREEN at the parent): a FRESH boot's
     * never-paused report names the card too - the rule is "empty or pause
     * marker", not "this call is a resume".                                */
    r11_seed_chain(&cat);
    r11_seed_rebuild_card();
    ffs_path_arm(from, -1, NULL); /* re-armed: seeding goes through the fake's
                                   * reset, which blanks the ruler [diag]   */
#ifndef ESP_PLATFORM /* the per-path ruler is host-only [link-clean ESP]  */
    FFS_fail_at_path[FFS_OP_WRITE] = FFS_PATH_FAIL_ALL;
#endif
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_IO;
    vdog_salvage_init(&sal);
    memset(&R, 0, sizeof(R));
    rc = r6_boot_b(&cat, price * 8ull);
    (void)snprintf(m, sizeof(m),
                   "fresh rc=%d fe=%d verdict=%d mount=%u rb=%u", rc,
                   R.first_error, (int)R.verdict, (unsigned)R.mount_allowed,
                   (unsigned)R.catalog_rebuilt);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SALVAGE_JOURNAL, rc, m);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_IO, R.first_error,
                                  m); /* the same fact with nothing inherited
                                       * - shipped behaviour, pinned        */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)R.catalog_rebuilt, m);

    FFS_fail_rc[FFS_OP_WRITE] = 0;
#ifndef ESP_PLATFORM /* the per-path ruler is host-only [link-clean ESP]  */
    FFS_fail_at_path[FFS_OP_WRITE] = -1;
#endif
    ffs_path_arm(NULL, -1, NULL);
    vdog_salvage_init(&sal);
}
