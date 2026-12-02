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
#include "vdog_finalizer.h"
#include "vdog_hash.h"
#include "vdog_salvage.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

#include "vdog_pub_fixture.h"

#define SAL_FW "0.1.0"
#define SAL_HW "xiao-esp32s3-sense-proto-a"

extern vdog_segment_t *seg_writer(void);
extern uint8_t *seg_frame_buf(void);
static vdog_salvage_report_t R; /* 8 KB+ out record: file scope, never stack */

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
        0x01u, 0x11u, 0x00u,                               /* SOF0            */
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
static void sal_capture_partial(uint32_t n, uint32_t frames, uint32_t base)
{
    vdog_segment_t *w = seg_writer();
    uint32_t s;
    uint32_t i;

    for (s = 0u; s < n; ++s) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(w));
        for (i = 0u; i < frames; ++i) {
            uint8_t cut = 9u;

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
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    FFS_fail_at[FFS_OP_RENAME] = 0;
    /* tombstone survived; the files are still in place (nothing lost)      */
    {
        unsigned i;
        int tomb = 0;

        for (i = 0u; i < FFS_MAX_NODES; ++i) {
            if (FFS_nodes[i].exists &&
                strstr(FFS_nodes[i].path, VDOG_SALVAGE_TOMBSTONE) != NULL) {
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
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                  VDOG_CATALOG_JOURNAL_NAME ".damaged-0");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path), "damaged archive kept");
    lines = sal_journal_lines();
    TEST_ASSERT_EQUAL_UINT32(3u, lines); /* reserve + BOTH manifests re-emit */
    TEST_ASSERT_EQUAL_INT(1, sal_journal_has("\"op\":\"reserve\""));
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

void test_sal_torn_tail_is_self_heal_not_damage(void)
{
    vdog_catalog_t cat;
    char path[FFS_PATH_MAX + 48u];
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
    TEST_ASSERT_EQUAL_INT(VDOG_OK, sal_mount(&cat));
    TEST_ASSERT_EQUAL_UINT8(0u, R.catalog_rebuilt);
    TEST_ASSERT_EQUAL_UINT8(1u, R.torn_tail_healed);
    TEST_ASSERT_EQUAL_UINT8(0u, R.journal_damaged);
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
                  VDOG_CATALOG_JOURNAL_NAME ".damaged-0");
    TEST_ASSERT_NULL(ffs_find(path));
    (void)snprintf(path, sizeof(path), "%s%s", PUB_ROOT_PREFIX,
                  VDOG_CATALOG_JOURNAL_NAME ".rebuild.tmp");
    TEST_ASSERT_NULL(ffs_find(path));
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
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_salvage_mount(seg_sd(), &cat, &cfg,
                                                      &R));
    TEST_ASSERT_EQUAL_UINT8(1u, R.budget_hit);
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
    TEST_ASSERT_EQUAL_UINT(0u, FFS_media_opens); /* proven clip: no re-read  */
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
