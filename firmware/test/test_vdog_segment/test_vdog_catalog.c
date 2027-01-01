/*
 * Stage 1.6 card catalog battery (docs/plans/1.6-assignment.md §7.1, §8):
 * the append-only journal's durability contract (reserve-before-capture,
 * truncate-back on failure, torn-tail healing, publish dedupe), the
 * manifest-proven page rules [H2], the exact-position cursor [H3] and the
 * frozen line grammar. The 1.5 runner owns setUp/tearDown; this TU shares
 * its fake_fs world and harness (test_vdog_segment/vdog_pub_fixture.h).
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

/* The embedded build links this suite into the ESP32-S3 test image, where
 * DRAM is the binding constraint, so the clip-file scratch buffers are ONE
 * pair shared by every test that reads a clip artifact back (tests never
 * overlap; the forgery test is the only case that needs two at once).    */
static uint8_t cat_scratch_a[1024];
static uint8_t cat_scratch_b[1024];

/* ---- an INDEPENDENT sealer ----------------------------------------------
 * The framing (exactly which bytes the crc covers) is pinned HERE against
 * the builder's output, so the catalog cannot quietly move the suffix and
 * still "verify" itself. The CRC-32/ISO-HDLC ALGORITHM itself is pinned
 * separately by test_vdog_hash, so this is a real second oracle.          */
static void seal_local(const char *body, char *out)
{
    char hex[VDOG_CRC32_HEX_CHARS + 1u];

    vdog_crc32_to_hex(
        vdog_crc32_buf((const uint8_t *)body, strlen(body)), hex);
    sprintf(out, "%s,\"crc32\":\"%s\"}\n", body, hex);
}

static void reserve_line(char *out, uint64_t order)
{
    char body[64];

    sprintf(body, "{\"v\":1,\"op\":\"reserve\",\"capture_order\":%llu",
            (unsigned long long)order);
    seal_local(body, out);
}

/* A line whose crc is wrong by ONE digit (same length: the parser must
 * still reject it on the DIGEST, not on the shape). */
static void reserve_line_bad(char *out, uint64_t order)
{
    char line[128];
    char *p;

    reserve_line(line, order);
    p = strstr(line, "\"crc32\":\"");
    TEST_ASSERT_NOT_NULL(p);
    p += 9;
    *p = (*p == '0') ? '1' : '0';
    strcpy(out, line);
}

static void clip_line_local(char *out, const vdog_segment_final_t *f,
                            uint64_t total, const char *reason,
                            const char *utc_or_null)
{
    char body[420];

    if (utc_or_null == NULL) {
        sprintf(body,
                "{\"v\":1,\"op\":\"clip\",\"clip_id\":\"%s\","
                "\"capture_order\":%llu,\"start_boot_us\":%llu,"
                "\"start_utc\":null,\"duration_us\":%llu,"
                "\"frame_count\":%u,\"bytes\":%llu,"
                "\"close_reason\":\"%s\",\"recovered\":false",
                f->clip_id, (unsigned long long)f->capture_order,
                (unsigned long long)f->start_boot_us,
                (unsigned long long)f->duration_us, (unsigned)f->frame_count,
                (unsigned long long)total, reason);
    } else {
        sprintf(body,
                "{\"v\":1,\"op\":\"clip\",\"clip_id\":\"%s\","
                "\"capture_order\":%llu,\"start_boot_us\":%llu,"
                "\"start_utc\":\"%s\",\"duration_us\":%llu,"
                "\"frame_count\":%u,\"bytes\":%llu,"
                "\"close_reason\":\"%s\",\"recovered\":false",
                f->clip_id, (unsigned long long)f->capture_order,
                (unsigned long long)f->start_boot_us, utc_or_null,
                (unsigned long long)f->duration_us, (unsigned)f->frame_count,
                (unsigned long long)total, reason);
    }
    seal_local(body, out);
}

/* ---- journal seeding / inspection -------------------------------------- */

#ifdef ESP_PLATFORM
#define PUB_TEXT_BUF 256u /* build-only qualification [M6]: the embedded
                           * image never executes the text reads          */
#else
#define PUB_TEXT_BUF 4096u
#endif

static unsigned journal_lines(void)
{
    static char text[PUB_TEXT_BUF];
    uint32_t n = pub_journal_read(text, sizeof(text));
    unsigned c = 0u;
    uint32_t i;

    for (i = 0u; i < n; ++i) {
        if (text[i] == '\n') {
            c++;
        }
    }
    return c;
}

static void append_ok(vdog_catalog_t *cat, const vdog_segment_final_t *f)
{
    TEST_ASSERT_EQUAL_INT(
        VDOG_OK, vdog_catalog_append(seg_sd(), cat, f,
                                     f->payload_bytes + f->index_bytes));
}

#define CAT_FW "1.6.0"
#define CAT_HW "sense-rev-b"

/* [R1-3] Builds the enumeration world the way the PRODUCT does: a real
 * publication of a real record (media renames, journal line, and the ONE
 * canonical manifest the finalizer composes). A page now proves the
 * manifest's GRAMMAR AND IDENTITY and both media files' declared sizes, so
 * a filler-byte manifest is precisely what must NOT appear — seeding text
 * that was never composed could only ever test the parser, never the
 * proof. `drop` names an artifact to remove AFTER the publication, which
 * is how a row becomes "journaled but incomplete". */
static void publish_real(vdog_catalog_t *cat, const vdog_segment_final_t *f,
                         const char *drop)
{
    vdog_publish_job_t job;
    vdog_publish_result_t res;
    char path[VDOG_SD_PATH_MAX + 32u];

    pub_seed_handoff(f, 1);
    memset(&job, 0, sizeof(job));
    job.final = f;
    job.firmware_version = CAT_FW;
    job.hardware_revision = CAT_HW;
    job.dropped_frames_total = f->dropped_frames;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_publish_clip(seg_sd(), cat, &job,
                                                     &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    if (drop != NULL) {
        pub_path(path, sizeof(path), f->clip_dir, drop);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(seg_sd(), path));
    }
}

/* Seeds n clips through the catalog and, per the 0/1 array, a proven
 * manifest.json (or none) for each. */
static void build_card(vdog_catalog_t *cat, unsigned n, const uint8_t *proven)
{
    vdog_segment_final_t f;
    unsigned i;

    for (i = 0u; i < n; ++i) {
        pub_final_simple(&f, i, i, (uint64_t)i);
        publish_real(cat, &f,
                     (proven != NULL && proven[i] == 0u) ? "manifest.json"
                                                          : NULL);
    }
}

/* Reads back one of the clip's artifacts; -1 when absent. */
static int clip_read(const vdog_segment_final_t *f, const char *name,
                     uint8_t *out, uint32_t cap)
{
    char path[VDOG_SD_PATH_MAX + 32u];

    pub_path(path, sizeof(path), f->clip_dir, name);
    return ffs_read_back(path, out, cap);
}

/* Overwrites one published clip's manifest with `len` filler bytes: the
 * shape of a file that is NOT the finalizer's composition, at a size the
 * caller chooses [R1-3]. */
static void spoil_manifest(const vdog_segment_final_t *f, const uint8_t *b,
                           uint32_t len)
{
    char path[VDOG_SD_PATH_MAX + 32u];

    pub_path(path, sizeof(path), f->clip_dir, "manifest.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, b, len));
}

/* ---- I — init + reservation cursor ------------------------------------- */

void test_cat_init_refuses_bad_roots(void)
{
    vdog_catalog_t cat;
    unsigned snap[FFS_OP_COUNT];
    static const char *const bad[] = {
        "", "/", "vdog/v1/", "/vdog//v1/", "/vdog/../v1/", "/vdog/v1",
        "/vdog/v1/clips/"
    };
    size_t i;

    pub_up_root(NULL);
    for (i = 0u; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        ffs_counters_snapshot(snap);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                              vdog_catalog_init(&cat, seg_sd(), bad[i]));
        /* [M5] an argument refusal is not a filesystem event: ZERO calls. */
        TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
    }
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_init(NULL, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_init(&cat, NULL, PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_init(&cat, seg_sd(), NULL));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
}

void test_cat_init_zero_calls_on_empty_card(void)
{
    vdog_catalog_t cat;

    /* No journal at all: the seed scan opens, learns the file is absent,
     * and answers OK with the cursor at zero. */
    pub_up_root(&cat);
    TEST_ASSERT_EQUAL_UINT8(1u, cat.have_order);
    TEST_ASSERT_EQUAL_UINT64(0ull, cat.next_order);
    TEST_ASSERT_EQUAL_UINT64(0ull, cat.metrics.bad_lines);
}

void test_cat_init_seeds_from_foreign_journal(void)
{
    vdog_catalog_t cat;
    char text[2048];
    char l1[128], l2[128], l3[128];
    uint64_t order = 99ull;

    /* Out-of-order reserves, a bad-crc line and a malformed tail: the
     * cursor seeds from the HIGHEST TRUSTED claim only [H4]. */
    reserve_line(l1, 7ull);
    reserve_line(l2, 41ull);
    reserve_line_bad(l3, 500ull);
    memset(text, 0, sizeof(text));
    strcat(text, l1);
    strcat(text, l2);
    strcat(text, l3);
    strcat(text, "{\"v\":1,\"op\":\"reserve\",\"capture_order\":9999}\n");
    pub_up_root(NULL);
    pub_seed_journal(text);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT64(42ull, cat.next_order);
    TEST_ASSERT_EQUAL_UINT64(2ull, cat.metrics.bad_lines); /* bad crc + junk */
    /* The next reservation continues the sequence, never reusing 41.     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(42ull, order);
}

void test_cat_init_seed_counts_clip_orders_too(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    char text[1024];
    char line[512];

    /* A card whose reserve line was lost still can't reuse a published
     * clip's order: the clip line carries it too. */
    pub_final_simple(&f, 4u, 0u, 77ull);
    clip_line_local(line, &f, f.payload_bytes + f.index_bytes, "duration",
                    "2026-04-05T06:07:08.900Z");
    memset(text, 0, sizeof(text));
    strcpy(text, line);
    pub_up_root(NULL);
    pub_seed_journal(text);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT64(78ull, cat.next_order);
    TEST_ASSERT_EQUAL_UINT64(0ull, cat.metrics.bad_lines);
}

void test_cat_reserve_durable_monotonic(void)
{
    vdog_catalog_t cat;
    uint64_t o = 12345ull;
    char text[2048];
    char want[512];
    char one[128];
    unsigned i;

    pub_up_root(&cat);
    memset(want, 0, sizeof(want));
    for (i = 0u; i < 3u; ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
        TEST_ASSERT_EQUAL_UINT64((uint64_t)i, o);
        /* EVERY reservation is durable BEFORE the order is handed out
         * (firmware.md:101-104): the journal is flushed to exactly its
         * current length at the moment the order is returned.             */
        {
            ffs_node_t *n = ffs_find("/vdog/v1/catalog.jsonl");
            TEST_ASSERT_NOT_NULL(n);
            TEST_ASSERT_EQUAL_UINT32(n->size, n->synced);
            TEST_ASSERT_EQUAL_UINT8(1u, n->ever_flushed);
        }
        reserve_line(one, (uint64_t)i); /* independent framing oracle      */
        strcat(want, one);
    }
    /* The journal is exactly the three canonical lines, byte for byte.    */
    TEST_ASSERT_EQUAL_UINT32(strlen(want), pub_journal_read(text,
                                                            sizeof(text)));
    TEST_ASSERT_EQUAL_STRING(want, text);
    /* a fresh init re-seeds from the durable journal (crash rehearsal:
     * the same card, a new boot)                                          */
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT8(1u, cat.have_order);
    TEST_ASSERT_EQUAL_UINT64(3ull, cat.next_order);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(3ull, o);
    (void)o;
}

void test_cat_reserve_failure_rolls_back_and_reuses(void)
{
    vdog_catalog_t cat;
    uint64_t o = 777ull;
    char text[2048];
    char one[128];
    uint32_t n;

    pub_up_root(&cat);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(0ull, o);
    reserve_line(one, 0ull);
    n = pub_journal_read(text, sizeof(text));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)strlen(one), n);
    TEST_ASSERT_EQUAL_STRING(one, text);
    /* The SECOND reserve's write fails: no order may be handed out, no
     * partial line may survive, and the number must be reusable [B6].    */
    /* The SECOND reserve's write fails: no order may be handed out, no
     * partial line may survive, and the number must be reusable [B6].    */
    FFS_fail_at[FFS_OP_WRITE] =
        (int)(ffs_call_count(FFS_OP_WRITE) + 1u); /* the NEXT write        */
    /* DRV_DENIED is the BOUNDED refusal face: the session stays QUALIFIED
     * (a DRV_IO would fault it, which is not what this case is about).    */
    FFS_fail_rc[FFS_OP_WRITE] = VDOG_SD_DRV_DENIED;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED,
                          vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.journal_append_fails);
    n = pub_journal_read(text, sizeof(text));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)strlen(one), n); /* rolled back     */
    TEST_ASSERT_EQUAL_STRING(one, text);
    FFS_fail_at[FFS_OP_WRITE] = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(1ull, o); /* NOT skipped, NOT doubled          */
    TEST_ASSERT_EQUAL_UINT(2u, journal_lines());
}

void test_cat_reserve_needs_qualified(void)
{
    vdog_catalog_t cat;
    uint64_t o;
    unsigned snap[FFS_OP_COUNT];

    pub_up_root(&cat);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(seg_sd()));
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
                          vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
}
/* ---- J — append: canonical bytes, torn tails, dedupe, gates ------------ */

void test_cat_append_line_is_canonical_and_dedupes(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    char text[2048];
    char want[512];

    pub_up_root(&cat);
    pub_final_baseline(&f);
    append_ok(&cat, &f);
    /* THE format oracle: the appended line equals the independently
     * sealed canonical line, byte for byte (key order, compact separators,
     * one trailing newline, crc over the exact bytes before ,"crc32":"). */
    clip_line_local(want, &f, f.payload_bytes + f.index_bytes, "duration",
                    "2026-03-04T11:02:03.250Z");
    TEST_ASSERT_EQUAL_UINT32(strlen(want), pub_journal_read(text,
                                                            sizeof(text)));
    TEST_ASSERT_EQUAL_STRING(want, text);
    /* [B6] a whole-job retry re-runs the pipeline: the journal NEVER
     * gains a second line for the same clip.                              */
    append_ok(&cat, &f);
    append_ok(&cat, &f);
    TEST_ASSERT_EQUAL_UINT(1u, journal_lines());
    TEST_ASSERT_EQUAL_UINT64(2ull, cat.metrics.republishes);
    /* a DIFFERENT clip does append                                          */
    pub_final_simple(&f, 3u, 1u, 4ull);
    append_ok(&cat, &f);
    TEST_ASSERT_EQUAL_UINT(2u, journal_lines());
}

void test_cat_append_clock_unknown_line(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    char text[2048];
    char want[512];

    pub_up_root(&cat);
    pub_final_clock_unknown(&f);
    append_ok(&cat, &f);
    clip_line_local(want, &f, f.payload_bytes + f.index_bytes, "duration",
                    NULL); /* [B1] null, never an empty string              */
    TEST_ASSERT_EQUAL_UINT32(strlen(want), pub_journal_read(text,
                                                            sizeof(text)));
    TEST_ASSERT_EQUAL_STRING(want, text);
    TEST_ASSERT_NOT_NULL(strstr(text, "\"start_utc\":null"));
}

void test_cat_append_rejects_bad_claims(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    unsigned snap[FFS_OP_COUNT];

    pub_up_root(&cat);
    pub_final_simple(&f, 1u, 0u, 5ull);
    ffs_counters_snapshot(snap);
    /* [B4] "bytes" MUST be payload + index — a wrapped or invented total
     * is an argument error with ZERO driver calls.                        */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_append(seg_sd(), &cat, &f, 1ull));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_append(seg_sd(), &cat, &f,
                                              f.payload_bytes +
                                                  f.index_bytes + 1ull));
    f.recovered = 1u; /* reconstruction is Stage 1.7 [B2]                  */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_append(seg_sd(), &cat, &f,
                                              f.payload_bytes +
                                                  f.index_bytes));
    f.recovered = 0u;
    strcpy(f.clip_id, "not-a-clip-id");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_append(seg_sd(), &cat, &f,
                                              f.payload_bytes +
                                                  f.index_bytes));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_append(NULL, &cat, &f, 1ull));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_append(seg_sd(), NULL, &f, 1ull));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_append(seg_sd(), &cat, NULL, 1ull));
}

/* [R1-4] A torn tail is NOT healed into a second record: it is DISCARDED
 * by truncating back to the last '\n' boundary BEFORE the append. A half
 * line is permanently untrusted, and healing it with a leading newline
 * leaves a residue that a later reader can re-join into a FAKE second copy
 * of a real record. The whole journal, rescanned, must therefore hold each
 * record exactly once.                                                    */
void test_cat_append_discards_torn_tail(void)
{
    vdog_catalog_t cat;
    char text[4096];
    char good[128];
    char torn[128];
    char *seen;
    uint64_t o = 99ull;
    uint32_t n;

    pub_up_root(NULL);
    reserve_line(good, 3ull);   /* a claim the writer WAS told about        */
    /* then the crash's residue: a PREFIX of a reserve line for order 9,
     * with NO terminating newline — the shape that used to be "healed"     */
    reserve_line(torn, 9ull);
    torn[30] = '\0';
    memset(text, 0, sizeof(text));
    strcat(text, good);
    strcat(text, torn);
    pub_seed_journal(text);

    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    /* the residue claims nothing: only the COMPLETE line seeds the cursor  */
    TEST_ASSERT_EQUAL_UINT8(1u, cat.have_order);
    TEST_ASSERT_EQUAL_UINT64(4ull, cat.next_order);

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(4ull, o);

    n = pub_journal_read(text, sizeof(text));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)strlen(text), n);
    TEST_ASSERT_EQUAL_UINT(2u, journal_lines());        /* good + ours      */
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.torn_lines);
    /* the residue is GONE, not healed: no line carries its order any more  */
    seen = strstr(text, "\"capture_order\":9");
    TEST_ASSERT_NULL(seen);
    /* and rescanning the WHOLE journal finds each claim exactly once       */
    {
        unsigned hits = 0u;
        char *p = text;

        while ((p = strstr(p, "\"capture_order\":4")) != NULL) {
            hits++;
            p++;
        }
        TEST_ASSERT_EQUAL_UINT(1u, hits);
    }
    /* a retry pass after the heal changes nothing: no duplicate, no growth */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(5ull, o);
    TEST_ASSERT_EQUAL_UINT(3u, journal_lines());
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT64(6ull, cat.next_order);
}

/* [R1-2] A size probe that cannot answer is NOT permission to truncate.
 * Before the fix, a failed vdog_sd_size left `pre` at 0 and the failure
 * rollback truncated the journal to ZERO bytes — erasing every durable
 * reservation and every published clip line. Nothing may be truncated
 * before the first WRITE.                                                 */
void test_cat_append_size_failure_never_zeroes_journal(void)
{
    vdog_catalog_t cat;
    char path[VDOG_SD_PATH_MAX + 8u];
    char text[4096];
    uint64_t o = 99ull;
    uint64_t before = 0ull;
    ffs_node_t *node;
    int rc;

    pub_up_root(&cat);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(0ull, o);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(1ull, o);
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    before = node->size;
    TEST_ASSERT_TRUE(before > 0ull); /* two durable lines are on the card   */
    TEST_ASSERT_EQUAL_UINT32(2u, pub_journal_read(text, sizeof(text)) == 0u
                                     ? 0u
                                     : journal_lines());

    /* the NEXT size call — the one cat_append_line makes for the new line —
     * cannot answer: a bounded refusal, the card stays QUALIFIED.          */
    FFS_fail_at[FFS_OP_SIZE] = (int)(ffs_call_count(FFS_OP_SIZE) + 1u);
    FFS_fail_rc[FFS_OP_SIZE] = VDOG_SD_DRV_DENIED;
    rc = vdog_catalog_reserve_order(&cat, &o);
    FFS_fail_at[FFS_OP_SIZE] = 0;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, rc);
    /* NOTHING was lost: the journal is byte-for-byte what it was           */
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_EQUAL_UINT64(before, node->size);
    TEST_ASSERT_EQUAL_UINT(2u, journal_lines());
    /* the refused order is REUSABLE (never handed out twice) and the next
     * append still works on the intact journal                             */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(2ull, o);
    TEST_ASSERT_EQUAL_UINT(3u, journal_lines());
    /* and a re-init seeds from the SURVIVING lines, not from zero          */
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT64(3ull, cat.next_order);
}

/* [R1-5] The blank-card shape: the catalog is initialised BEFORE the
 * writer has created anything, so the very first reservation meets a
 * missing parent tree. The journal is the catalog's OWN file, so creating
 * its root is its birth — through the sd core's configured-prefix primitive
 * and exactly one retry of the exclusive create. It is still never a
 * publication mkdir [M3]: no clip directory is ever created here.          */
void test_cat_reserve_creates_its_own_root(void)
{
    vdog_catalog_t cat;
    char path[VDOG_SD_PATH_MAX + 8u];
    uint64_t o = 99ull;
    unsigned snap[FFS_OP_COUNT];

    pub_up_root_bare(&cat);
    TEST_ASSERT_NULL(ffs_find("/vdog"));           /* NOTHING exists        */
    TEST_ASSERT_NULL(ffs_find("/vdog/v1"));
    TEST_ASSERT_NULL(ffs_find("/vdog/v1/clips"));
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(0ull, o);
    TEST_ASSERT_NOT_EQUAL(0, ffs_any_call_since(snap)); /* real birth       */
    /* the tree exists now, and the journal holds the claim                 */
    TEST_ASSERT_NOT_NULL(ffs_find("/vdog"));
    TEST_ASSERT_NOT_NULL(ffs_find("/vdog/v1"));
    pub_journal(path, sizeof(path));
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    TEST_ASSERT_EQUAL_UINT(1u, journal_lines());
    /* the next reservation needs no further mkdir at all                   */
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(1ull, o);
    TEST_ASSERT_EQUAL_UINT(0u, FFS_calls[FFS_OP_MKDIR] -
                                  snap[FFS_OP_MKDIR]);
    /* and the whole thing survives a re-init (the card was really built)   */
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT64(2ull, cat.next_order);
}

/* [R1-6] §4.3's second source: a live active.json is the writer's own
 * durable claim on a capture_order. With the journal gone (or that line
 * damaged) the order must STILL never be reissued.                        */
void test_cat_seed_honours_live_active_json(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    char path[VDOG_SD_PATH_MAX + 8u];
    ffs_node_t *node;
    uint64_t order = 99ull;

    pub_up_card(&cat);
    pub_capture(1u, 2u, 400u); /* one handoff: reserve line + active.json   */
    memset(&f, 0, sizeof(f));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &f));
    pub_path(path, sizeof(path), f.clip_dir, "active.json");
    TEST_ASSERT_NOT_NULL(ffs_find(path));  /* the writer's claim is LIVE    */

    /* the journal (with its reserve line) never made it: the [R1-6]
     * question is what survives when the JOURNAL cannot answer            */
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    if (node != NULL) {
        node->exists = 0u;
    }

    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    /* the order it carries is still claimed: the cursor sits ABOVE it       */
    TEST_ASSERT_EQUAL_UINT8(1u, cat.have_order);
    TEST_ASSERT_EQUAL_UINT64(f.capture_order + 1ull, cat.next_order);
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.active_seed_claims);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(f.capture_order + 1ull, order);

    /* with NO live claim either (the clip is gone too), the cursor
     * honestly starts at zero: the seed never INVENTS a claim.             */
    pub_path(path, sizeof(path), f.clip_dir, "active.json");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->exists = 0u; /* active.json gone with the clip                    */
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    if (node != NULL) {
        node->exists = 0u;
    }
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT8(1u, cat.have_order);
    TEST_ASSERT_EQUAL_UINT64(0ull, cat.next_order);
}

/* [R1-10] A scan that cannot CLOSE what it opened has not read the journal
 * truthfully: the close verdict propagates instead of being swallowed, on
 * both the journal handle and a manifest handle.                          */
void test_cat_page_propagates_close_failure(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[8];
    vdog_catalog_page_info_t pi;
    vdog_segment_final_t f;
    int rc;

    pub_up_root(&cat);
    pub_final_baseline(&f);
    publish_real(&cat, &f, NULL);

    /* the journal's OWN close (the first close of the scan) fails          */
    FFS_fail_at[FFS_OP_CLOSE] = (int)(ffs_call_count(FFS_OP_CLOSE) + 1u);
    FFS_fail_rc[FFS_OP_CLOSE] = VDOG_SD_DRV_DENIED;
    rc = vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u, &pi);
    FFS_fail_at[FFS_OP_CLOSE] = 0;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, rc);

    /* and a manifest that will not close propagates too                    */
    FFS_fail_at[FFS_OP_CLOSE] = (int)(ffs_call_count(FFS_OP_CLOSE) + 2u);
    FFS_fail_rc[FFS_OP_CLOSE] = VDOG_SD_DRV_DENIED;
    rc = vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u, &pi);
    FFS_fail_at[FFS_OP_CLOSE] = 0;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, rc);
    /* and a CLEAN page over a fresh world still leaves nothing open: the
     * fault injections above refused to close, they did not teach the
     * catalog to leak (the fake counts a refused close, the core cannot
     * close what the driver will not close).                              */
    pub_up_root(&cat);
    pub_final_baseline(&f);
    publish_real(&cat, &f, NULL);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(1u, pi.n);
    TEST_ASSERT_EQUAL_UINT(0u, pub_node_open_total()); /* no leaked handles */
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_dir_open_count(seg_sd()));
}

void test_cat_append_survives_power_loss_shape(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    uint64_t o = 0ull;

    /* The journal node is flushed as we go; a power loss after a flush
     * therefore keeps every reservation the writer was told about, and a
     * re-init never reissues one of them.                                 */
    pub_up_root(&cat);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(0ull, o);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(1ull, o);
    ffs_power_loss(); /* everything flushed survives                        */
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT64(2ull, cat.next_order);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    TEST_ASSERT_EQUAL_UINT64(2ull, o);
    pub_final_simple(&f, 8u, 0u, 2ull);
    (void)f;
}

/* ---- K — pages: manifest proof, ordering, cursor ----------------------- */


void test_cat_page_requires_manifest_proof(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[8];
    vdog_catalog_page_info_t pi;
    static const uint8_t proven[6] = { 1u, 0u, 1u, 0u, 0u, 0u };
    vdog_segment_final_t w;

    pub_up_root(&cat);
    build_card(&cat, 6u, proven);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    /* journaled-but-unproven clips are INVISIBLE: "incomplete clips never
     * appear" is a read-time rule [H2].                                   */
    TEST_ASSERT_EQUAL_UINT(2u, pi.n);
    TEST_ASSERT_EQUAL_UINT8(0u, pi.has_more);
    pub_final_simple(&w, 0u, 0u, 0ull);
    TEST_ASSERT_EQUAL_STRING(w.clip_id, e[0].clip_id);
    pub_final_simple(&w, 2u, 2u, 2ull);
    TEST_ASSERT_EQUAL_STRING(w.clip_id, e[1].clip_id);
    TEST_ASSERT_EQUAL_UINT8(0u, e[0].recovered);
    TEST_ASSERT_EQUAL_UINT8(0u, e[0].protected_); /* constant until 1.8    */
    /* [B4] bytes == payload + index, straight from the journal line       */
    TEST_ASSERT_EQUAL_UINT64(1000ull + 200ull, e[0].bytes);
    TEST_ASSERT_EQUAL_UINT64(1002ull + 200ull, e[1].bytes);
    TEST_ASSERT_EQUAL_UINT64(3ull, e[0].frame_count);
    TEST_ASSERT_EQUAL_STRING("2026-04-05T06:07:08.900Z", e[0].start_utc);
    /* [R1-3] every refusal is COUNTED, never silently dropped             */
    TEST_ASSERT_EQUAL_UINT64(4ull, cat.metrics.unproven_rows);
}

void test_cat_page_bytes_match_the_frozen_backend_fixture(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[4];
    vdog_catalog_page_info_t pi;
    vdog_segment_final_t f;

    /* contracts/fixtures/backend/valid/clips-page-response-200.json pins
     * bytes = 1997 = 1712 (video.mjpg) + 285 (frames.jsonl) [B4].         */
    pub_up_root(&cat);
    pub_final_baseline(&f);
    publish_real(&cat, &f, NULL);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 4u, e, 4u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(1u, pi.n);
    TEST_ASSERT_EQUAL_UINT64(1997ull, e[0].bytes);
    TEST_ASSERT_EQUAL_UINT64(266667ull, e[0].duration_us);
    TEST_ASSERT_EQUAL_UINT64(4ull, e[0].frame_count);
    TEST_ASSERT_EQUAL_UINT64(0ull, cat.metrics.unproven_rows);
}

void test_cat_page_manifest_size_window(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[8];
    vdog_catalog_page_info_t pi;
    vdog_segment_final_t f;
    uint8_t *body = cat_scratch_a;
    const size_t cap = sizeof(cat_scratch_a);

    /* A REAL publication pages (it sits inside the frozen window); a
     * foreign file of any other size does not, and neither does a
     * same-length one — that is the [R1-3] point: size NEVER substitutes
     * for the grammar, it only bounds the walk [H2].                      */
    memset(body, 'm', cap);
    pub_up_root(&cat);
    pub_final_baseline(&f);
    publish_real(&cat, &f, NULL);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(1u, pi.n);

    /* below 128 B is never a real manifest                                 */
    spoil_manifest(&f, body, VDOG_CATALOG_MANIFEST_MIN - 1u);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(0u, pi.n);

    /* above 16 384 B is not either                                         */
    spoil_manifest(&f, body, VDOG_CATALOG_MANIFEST_MAX + 1u);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(0u, pi.n);

    /* and the frozen window itself                                         */
    TEST_ASSERT_EQUAL_UINT32(128u, VDOG_CATALOG_MANIFEST_MIN);
    TEST_ASSERT_EQUAL_UINT32(16384u, VDOG_CATALOG_MANIFEST_MAX);
}

void test_cat_page_refuses_same_size_forgery(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[8];
    vdog_catalog_page_info_t pi;
    vdog_segment_final_t f;
    uint8_t *body = cat_scratch_a;
    uint8_t *orig = cat_scratch_b;
    const size_t cap = sizeof(cat_scratch_a);
    int n;

    /* THE [R1-3] regression (the Reviewer's page half): a byte-for-byte
     * SAME-LENGTH manifest whose identity is wrong must page ZERO rows.
     * Under the old size-window proof this file WAS a clip.               */
    pub_up_root(&cat);
    pub_final_baseline(&f);
    publish_real(&cat, &f, NULL);
    n = clip_read(&f, "manifest.json", body, cap);
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_EQUAL_CHAR('\n', body[n - 1u]); /* the canonical tail        */
    body[n] = '\0';
    memcpy(orig, body, (size_t)n);
    {
        static const char needle[] = "\"clip_id\":\"";
        char *p = strstr((char *)body, needle);

        TEST_ASSERT_NOT_NULL(p);
        /* ONE byte of the IDENTITY and nothing else: the same length, the
         * same grammar, a manifest that describes a DIFFERENT clip.        */
        p += sizeof(needle) - 1u + VDOG_SEG_ID_CHARS - 1u;
        *p = (*p == '0') ? '1' : '0';
    }
    spoil_manifest(&f, body, (uint32_t)n);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(0u, pi.n);
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.unproven_rows);
    /* ... and the SAME size with the identity intact pages again: the
     * refusal was the forgery, never the length.                          */
    spoil_manifest(&f, orig, (uint32_t)n);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(1u, pi.n);
}

/* ---- [R1-3b] a legal row SPLIT across the 512-byte window edge --------- */

static unsigned cat_digits_of(uint64_t v)
{
    unsigned k = 1u;

    while (v >= 10ull) {
        v /= 10ull;
        k++;
    }
    return k;
}

static uint64_t cat_pow10(unsigned k)
{
    uint64_t r = 1ull;

    while (k > 1u) {
        r *= 10ull;
        k--;
    }
    return r;
}

static uint64_t cat_shift(unsigned *left, uint64_t value, unsigned extra)
{
    unsigned take;

    if (*left == 0u || extra == 0u) {
        return value;
    }
    take = (*left > extra) ? extra : *left;
    *left -= take;
    return cat_pow10(cat_digits_of(value) + take);
}

/* The canonical walk gives a failed probe's bytes BACK so the next
 * candidate starts at the same offset. Inside the ONE 512-byte window that
 * is a decrement; AT the window edge those bytes live in the PREVIOUS
 * chunk, and a rollback that cannot cross the edge hands the matcher the
 * first byte of the new chunk instead of the last byte of the old one —
 * the row of a perfectly legal clip would then be refused because its
 * bytes happened to land on a boundary.
 *
 * This does not hope the case occurs. PASS 1 publishes a `settings` clip
 * and finds where its close_reason VALUE begins; the enum probe against
 * that value mis-compares "size" on the value's SECOND character, so a
 * value starting on the last byte of chunk 1 forces a two-byte rollback
 * across the edge. PASS 2 buys exactly that many extra digits on the
 * decimal fields BEFORE it (the composition is fixed-width elsewhere) and
 * ASSERTS the value straddles 511/512 before the page is asked to prove
 * the row.                                                              */
void test_cat_page_proves_a_row_split_across_the_chunk_edge(void)
{
    static const char needle[] = "\"close_reason\":\"";
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_catalog_entry_t e[4];
    vdog_catalog_page_info_t pi;
    uint8_t *body = cat_scratch_a;
    const size_t cap = sizeof(cat_scratch_a);
    unsigned i, need, left;
    int n;

    pub_up_root(&cat);
    /* PASS 1 — the canonical bytes as they come                            */
    pub_final_simple(&f, 5u, 0u, 1ull);
    f.close_reason = VDOG_SEG_CLOSE_SETTINGS;
    publish_real(&cat, &f, NULL);
    n = clip_read(&f, "manifest.json", body, cap);
    TEST_ASSERT_TRUE(n > 560);
    body[n] = '\0';
    {
        char *q = strstr((char *)body, needle);

        TEST_ASSERT_NOT_NULL(q);
        i = (unsigned)(q - (char *)body) + (unsigned)(sizeof(needle) - 1u);
    }
    TEST_ASSERT_EQUAL_CHAR('s', (char)body[i]); /* the "settings" value     */
    TEST_ASSERT_TRUE(i < 512u);
    TEST_ASSERT_TRUE(i >= 463u); /* inside the digit knobs' headroom        */
    need = 511u - i;             /* land the value's FIRST byte on byte 511 */

    /* PASS 2 — the same clip shape with `need` more decimal digits BEFORE
     * the value, which lands its first character on byte 511.              */
    pub_final_simple(&f, 6u, 1u, 2ull);
    f.close_reason = VDOG_SEG_CLOSE_SETTINGS;
    left = need;
    /* Every knob stays INSIDE the canonical range that field is proven
     * against (uint53, DIM_MAX, the 120 s measured close), so a refusal
     * can only ever come from the split itself, never from a value this
     * test pushed out of range.                                            */
    f.capture_order = cat_shift(&left, f.capture_order, 14u);
    f.dropped_frames = cat_shift(&left, f.dropped_frames, 14u);
    f.clock.uncertainty_ms = cat_shift(&left, f.clock.uncertainty_ms, 12u);
    f.start_boot_us = cat_shift(&left, f.start_boot_us, 8u);
    f.duration_us = cat_shift(&left, f.duration_us, 2u);
    f.width = (uint16_t)cat_shift(&left, f.width, 1u);
    f.height = (uint16_t)cat_shift(&left, f.height, 1u);
    TEST_ASSERT_EQUAL_UINT(0u, left); /* the fields had the headroom        */
    publish_real(&cat, &f, NULL);
    n = clip_read(&f, "manifest.json", body, cap);
    TEST_ASSERT_TRUE(n > 560);
    /* THE forced edge: the value's first byte is the LAST byte of chunk 1
     * and its second byte opens chunk 2, so the "size" probe gives back
     * one byte from each window.                                           */
    body[n] = '\0';
    TEST_ASSERT_EQUAL_CHAR('s', (char)body[511u]);
    TEST_ASSERT_EQUAL_CHAR('e', (char)body[512u]);
    /* and the split row is PROVEN, not silently refused                    */
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 4u, e, 4u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(2u, pi.n);
    TEST_ASSERT_EQUAL_UINT64(0ull, cat.metrics.unproven_rows);
    TEST_ASSERT_EQUAL_UINT64(0ull, cat.metrics.bad_lines);
    /* and both split rows page as the distinct clips they are              */
    TEST_ASSERT_TRUE(e[0].clip_id[0] != '\0');
    TEST_ASSERT_TRUE(e[1].clip_id[0] != '\0');
    TEST_ASSERT_TRUE(0 != strcmp(e[0].clip_id, e[1].clip_id));
    TEST_ASSERT_EQUAL_UINT(0u, pub_node_open_total()); /* nothing leaked    */
}

void test_cat_page_requires_both_media_at_declared_size(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[8];
    vdog_catalog_page_info_t pi;
    vdog_segment_final_t f;
    char path[VDOG_SD_PATH_MAX + 32u];
    ffs_node_t *node;

    /* [R1-3] The manifest's declared sizes are CHECKED against the volume:
     * a clip whose video.mjpg or frames.jsonl is missing (or the wrong
     * length) is journaled but NOT complete, so it stays invisible.       */
    pub_up_root(&cat);
    pub_final_baseline(&f);
    publish_real(&cat, &f, NULL);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(1u, pi.n);

    pub_path(path, sizeof(path), f.clip_dir, "video.mjpg");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->size = 1711ull; /* one byte short of the manifest's word         */
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(0u, pi.n);
    node->size = 1712ull;

    pub_path(path, sizeof(path), f.clip_dir, "frames.jsonl");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    node->exists = 0u; /* the index never made it                             */
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(0u, pi.n);
    node->exists = 1u;
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(1u, pi.n);
}

void test_cat_page_manifest_may_not_be_a_directory(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_catalog_entry_t e[4];
    vdog_catalog_page_info_t pi;
    char path[VDOG_SD_PATH_MAX + 32u];

    pub_up_root(&cat);
    pub_final_simple(&f, 9u, 0u, 0ull);
    append_ok(&cat, &f);
    pub_path(path, sizeof(path), f.clip_dir, "manifest.json");
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(path)); /* a DIR at that name    */
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 4u, e, 4u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(0u, pi.n);
}

void test_cat_page_paging_and_cursor(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[8];
    vdog_catalog_page_info_t pi;
    vdog_catalog_cursor_t cur;

    pub_up_root(&cat);
    build_card(&cat, 5u, NULL);
    /* page 1: two of five                                                  */
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 2u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(2u, pi.n);
    TEST_ASSERT_EQUAL_UINT8(1u, pi.has_more);
    TEST_ASSERT_EQUAL_UINT(41u, strlen(pi.next_cursor.clip_id));
    TEST_ASSERT_EQUAL_STRING(e[1].clip_id, pi.next_cursor.clip_id);
    /* page 2 continues EXACTLY where page 1 stopped                       */
    cur = pi.next_cursor;
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, &cur, 2u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(2u, pi.n);
    TEST_ASSERT_EQUAL_UINT8(1u, pi.has_more);
    /* page 3: the tail, and the cursor is ZEROED with has_more == 0 [H3]  */
    cur = pi.next_cursor;
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, &cur, 2u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(1u, pi.n);
    TEST_ASSERT_EQUAL_UINT8(0u, pi.has_more);
    TEST_ASSERT_EQUAL_UINT(0u, strlen(pi.next_cursor.clip_id));
    /* one big page yields all five, in APPEND order, all distinct         */
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(5u, pi.n);
    TEST_ASSERT_EQUAL_UINT8(0u, pi.has_more);
    {
        unsigned i;

        for (i = 1u; i < pi.n; ++i) {
            TEST_ASSERT_NOT_EQUAL(0, strcmp(e[i - 1u].clip_id, e[i].clip_id));
        }
    }
    /* the cursor after the LAST clip answers an empty page, not an error  */
    memset(&cur, 0, sizeof(cur));
    strcpy(cur.clip_id, e[4].clip_id);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, &cur, 2u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(0u, pi.n);
    TEST_ASSERT_EQUAL_UINT8(0u, pi.has_more);
}

void test_cat_page_arg_refusals_zero_io(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[4];
    vdog_catalog_page_info_t pi;
    vdog_catalog_cursor_t cur;
    unsigned snap[FFS_OP_COUNT];

    pub_up_root(&cat);
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 0u, e, 4u,
                                            &pi));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_page(seg_sd(), &cat, NULL,
                                            VDOG_CATALOG_PAGE_MAX + 1u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 4u, e, 3u,
                                            &pi)); /* cap < limit           */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 4u, NULL, 4u,
                                            &pi));
    memset(&cur, 0, sizeof(cur));
    strcpy(cur.clip_id, "ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ"); /* bad
                                                                          grammar */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_catalog_page(seg_sd(), &cat, &cur, 4u, e, 4u,
                                            &pi));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap)); /* ALL before I/O  */
    /* the frozen page bounds themselves                                    */
    TEST_ASSERT_EQUAL_UINT32(50u, VDOG_CATALOG_PAGE_DEFAULT);
    TEST_ASSERT_EQUAL_UINT32(100u, VDOG_CATALOG_PAGE_MAX);
#ifndef ESP_PLATFORM
    /* limit == PAGE_MAX with the matching cap is the accepted edge
     * (host-only: a 100-entry caller array is DRAM the embedded build
     * qualification has no budget for [M6])                               */
    {
        static vdog_catalog_entry_t big[VDOG_CATALOG_PAGE_MAX];

        memset(big, 0, sizeof(big));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_page(seg_sd(), &cat, NULL,
                                                VDOG_CATALOG_PAGE_MAX, big,
                                                VDOG_CATALOG_PAGE_MAX, &pi));
        TEST_ASSERT_EQUAL_UINT(0u, pi.n); /* the card is empty             */
    }
#endif
}

void test_cat_cursor_expired_is_distinct(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[4];
    vdog_catalog_page_info_t pi;
    vdog_catalog_cursor_t cur;
    vdog_segment_final_t f;

    pub_up_root(&cat);
    build_card(&cat, 2u, NULL);
    memset(&cur, 0, sizeof(cur));
    /* well-formed grammar, but no such line in THIS journal [H3]          */
    pub_final_simple(&f, 21u, 7u, 99ull);
    strcpy(cur.clip_id, f.clip_id);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAT_CURSOR_EXPIRED,
                          vdog_catalog_page(seg_sd(), &cat, &cur, 4u, e, 4u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.cursor_expired);
    /* an EMPTY card answers the same way: the token is stale, the card is
     * not simply empty                                                    */
    pub_up_root(&cat);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAT_CURSOR_EXPIRED,
                          vdog_catalog_page(seg_sd(), &cat, &cur, 4u, e, 4u,
                                            &pi));
    /* and a NULL cursor on an empty card is an ordinary EMPTY page        */
    memset(&pi, 0xFF, sizeof(pi));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 4u, e, 4u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(0u, pi.n);
    TEST_ASSERT_EQUAL_UINT8(0u, pi.has_more);
    TEST_ASSERT_EQUAL_UINT(0u, strlen(pi.next_cursor.clip_id));
}

void test_cat_page_survives_garbage_lines(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[8];
    vdog_catalog_page_info_t pi;
    vdog_segment_final_t f;
    char text[4096];
    char junk[600];

    pub_up_root(&cat);
    pub_final_simple(&f, 5u, 0u, 0ull);
    publish_real(&cat, &f, NULL); /* the one good row, published for real   */
    /* now poison the tail with hostile foreign content                     */
    (void)pub_journal_read(text, sizeof(text));
    memset(junk, 'x', sizeof(junk) - 1u);
    junk[sizeof(junk) - 1u] = '\0';
    strcat(text, junk); /* over-long line with no newline at all            */
    strcat(text, "\n");
    strcat(text, "{\"v\":1,\"op\":\"clip\",\"clip_id\":\"zzz\"}\n");
    strcat(text, "{\"v\":2,\"op\":\"clip\"}\n");
    strcat(text, "{\"v\":1,\"op\":\"clip\",\"clip_id\":\"0000000000000000"
                 "0000000000000000-00000000\",\"capture_order\":-1}\n");
    pub_seed_journal(text);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(1u, pi.n);   /* the one good line still stands   */
    TEST_ASSERT_EQUAL_UINT64(4ull, cat.metrics.bad_lines);
}

void test_cat_no_handle_or_dir_leaks(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[8];
    vdog_catalog_page_info_t pi;
    uint64_t o;

    pub_up_root(&cat);
    build_card(&cat, 3u, NULL);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o));
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(3u, pi.n);
    /* every scan closed what it opened [H6]: no node is left open and the
     * core's dir table is empty.                                          */
    TEST_ASSERT_EQUAL_UINT(0u, pub_node_open_total());
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_dir_open_count(seg_sd()));
    /* and the session still tears down cleanly                            */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(seg_sd()));
}

void test_cat_journal_path_and_names(void)
{
    vdog_catalog_t cat;
    char path[VDOG_SD_PATH_MAX + 1u];

    pub_up_root(&cat);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_journal_path(&cat, path, sizeof(path)));
    TEST_ASSERT_EQUAL_STRING("/vdog/v1/catalog.jsonl", path);
    /* a cap too small to hold it is refused, never truncated               */
    TEST_ASSERT_NOT_EQUAL(0, vdog_catalog_journal_path(&cat, path, 8u));
    /* the frozen layout names                                              */
    TEST_ASSERT_EQUAL_STRING("catalog.jsonl", VDOG_CATALOG_JOURNAL_NAME);
    TEST_ASSERT_EQUAL_STRING("clips", VDOG_CATALOG_CLIPS_DIR);
    TEST_ASSERT_EQUAL_STRING("manifest.json", VDOG_CATALOG_MANIFEST_NAME);
    TEST_ASSERT_EQUAL_STRING("active.json", VDOG_PUB_ACTIVE_NAME);
}


/* ---- C++ consumption smoke [L5] ----------------------------------------- */

extern int vdog_catalog_cpp_smoke(void);

void test_catalog_cpp_smoke(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_cpp_smoke());
}

/* ---- [R2] the seed scan and the page proof are PROOFS ------------------ */

static vdog_catalog_entry_t cat_page_e[4]; /* shared: the embedded image pays
                                            * DRAM per static [M6]            */

/* Replaces ONE occurrence of `find` in a published clip's manifest with
 * `want` (either spelling is legal JSON of its own): the way a page proof
 * gets to see a manifest that DISAGREES with its journal row rather than one
 * that is merely garbage. */
static void edit_manifest(const vdog_segment_final_t *f, const char *find,
                          const char *want)
{
    static uint8_t buf[1024];
    char *hit;
    uint32_t n;

    n = (uint32_t)clip_read(f, "manifest.json", buf, sizeof(buf) - 1u);
    TEST_ASSERT_TRUE((int)n > 0);
    buf[n] = '\0';
    hit = strstr((char *)buf, find);
    TEST_ASSERT_NOT_NULL_MESSAGE(hit, find);
    {
        static char rebuilt[1024];
        const uint32_t pre = (uint32_t)(hit - (char *)buf);
        size_t k;

        TEST_ASSERT_TRUE(pre + strlen(want) + (n - pre - strlen(find)) <
                         sizeof(rebuilt));
        for (k = 0u; k < pre; ++k) {
            rebuilt[k] = (char)buf[k];
        }
        strcpy(rebuilt + pre, want);
        strcat(rebuilt, (const char *)buf + pre + strlen(find));
        {
            char path[VDOG_SD_PATH_MAX + 32u];

            pub_path(path, sizeof(path), f->clip_dir, "manifest.json");
            TEST_ASSERT_EQUAL_INT(0, pub_write_file(
                                         path, (const uint8_t *)rebuilt,
                                         (uint32_t)strlen(rebuilt)));
        }
    }
}

static unsigned page_rows(vdog_catalog_t *cat, vdog_catalog_page_info_t *pi)
{
    memset(cat_page_e, 0, sizeof(cat_page_e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_page(seg_sd(), cat, NULL, 4u,
                                                     cat_page_e, 4u, pi));
    return (unsigned)pi->n;
}

/* [R2-3] The clips scan is a PROOF over EVERY entry the driver hands back,
 * and it may only commit a cursor after it has reached true EOF. A card that
 * will not be enumerated to the end proves nothing, so seeding REFUSES: the
 * reservation stays unseeded rather than reissuing an order that could still
 * be live under the unexamined tail. */
void test_cat_seed_scan_budget_fails_closed(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    uint64_t order = 99ull;

    pub_up_root(&cat);
    pub_final_simple(&f, 3u, 3u, 99ull);
    publish_real(&cat, &f, NULL); /* the journal claims 99                    */

    /* (a) the hostile card: more entries than the seed budget, and the claim
     * sits BEHIND the cut (a partial scan used to commit anyway).           */
    FFS_dir_extra = VDOG_CATALOG_ACTIVE_SCAN_MAX;
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAT_SCAN_INCOMPLETE,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.active_scan_incomplete);
    /* (a') the SAME card asked again through the reservation (init left the
     * cursor unseeded, so reserve re-scans): still no proof, still no
     * order. An unseeded cursor may never hand out a number.                */
    order = 777ull;
    FFS_dir_extra = VDOG_CATALOG_ACTIVE_SCAN_MAX;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAT_SCAN_INCOMPLETE,
                          vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(777ull, order); /* NOTHING was handed out       */

    /* (b) the same card, honestly enumerated: the claim IS adopted, so the
     * refusal above was about the incomplete proof, not about the card.     */
    FFS_dir_extra = 0u;
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    order = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(100ull, order);

    /* (c) an enumeration that ERRORS partway is the same face: bounded, and
     * it never becomes a zero claim.                                        */
    pub_up_root(&cat);
    pub_final_simple(&f, 4u, 4u, 12ull);
    publish_real(&cat, &f, NULL);
    /* the FIRST enumeration call refuses: the scan never even sees an entry,
     * so it certainly never reached EOF. Bounded rc (the card stays
     * QUALIFIED) — and still no zero claim.                                 */
    FFS_fail_at[FFS_OP_DIR_READ] =
        (int)(ffs_call_count(FFS_OP_DIR_READ) + 1u);
    FFS_fail_rc[FFS_OP_DIR_READ] = VDOG_SD_DRV_DENIED;
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_NOT_EQUAL(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT8(0u, cat.have_order);
    FFS_fail_at[FFS_OP_DIR_READ] = 0;
    FFS_fail_rc[FFS_OP_DIR_READ] = 0;
    /* every entry after the first also fails: a scan that stops mid-tree
     * may not commit a cursor either.                                       */
    FFS_fail_from[FFS_OP_DIR_READ] =
        (int)(ffs_call_count(FFS_OP_DIR_READ) + 2u);
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_NOT_EQUAL(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT8(0u, cat.have_order);
    FFS_fail_from[FFS_OP_DIR_READ] = 0;
    FFS_fail_at[FFS_OP_DIR_READ] = 0;
    FFS_fail_rc[FFS_OP_DIR_READ] = 0;
    /* a card the sd session had to retire comes back through the normal
     * bring-up, and the SAME tree then seeds honestly: the refusals above
     * were the incomplete proof, not a broken world.                        */
    pub_up_root(&cat);
    pub_final_simple(&f, 4u, 4u, 12ull);
    publish_real(&cat, &f, NULL);
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    order = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(13ull, order);
}

/* [R2-4] A live active.json is trusted only as a WHOLE STRUCTURAL record:
 * the clip_id must be the directory's own, capture_order must be canonical
 * decimal followed by a REAL delimiter, and the record must be COMPLETE. A
 * torn or foreign file claims nothing — it must never move the cursor.     */
void test_cat_seed_active_rejects_torn_or_foreign(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_segment_final_t other;
    char path[VDOG_SD_PATH_MAX + 32u];
    char line[192];
    uint64_t order = 999ull;

    pub_up_root(&cat);
    pub_final_simple(&f, 5u, 5u, 5ull);
    publish_real(&cat, &f, NULL); /* journal claims 5 -> next is 6            */
    pub_final_simple(&other, 6u, 6u, 6ull); /* a DIFFERENT clip_id            */

    pub_path(path, sizeof(path), f.clip_dir, "active.json");

    /* (i) torn: the digits run into EOF — no delimiter, no closing brace.   */
    sprintf(line, "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\",\"capture_order\":77", f.device_id, f.boot_id,
            f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    order = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(6ull, order); /* 77 was NEVER adopted            */

    /* (ii) foreign: a well-formed record naming ANOTHER clip's id.          */
    sprintf(line, "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\",\"capture_order\":88}\n", other.device_id, other.boot_id,
            other.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    order = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(7ull, order); /* 88 was NEVER adopted            */

    /* (iii) a leading zero is not canonical decimal.                        */
    sprintf(line, "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\",\"capture_order\":077}\n", f.device_id, f.boot_id,
            f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    order = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(8ull, order); /* the (ii) retry is durable */

    /* (iv) CONTROL: the same file, well formed, IS adopted — the refusals
     * above are the shape proof working, not the file being ignored.        */
    sprintf(line, "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\",\"capture_order\":77}\n", f.device_id, f.boot_id,
            f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    order = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(78ull, order);
    TEST_ASSERT_TRUE(cat.metrics.active_seed_claims >= 1ull);
}

/* [R2-1][R2-2] A row is proven only when the manifest agrees with the
 * journal: the bounded fields inside their range, the clock's nullity
 * PAIRING, and start_utc/duration_us EQUAL to the words the row carries.
 * A disagreement is not "unproven but harmless" — it never pages.          */
void test_cat_page_ties_manifest_to_journal_row(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_catalog_page_info_t pi;
    unsigned rows;

    /* the healthy control, incl. [R2-1]: jpeg_quality 0 is LEGAL (the frozen
     * schema assigns only non-negativity), so it must page.                 */
    pub_up_root(&cat);
    pub_final_simple(&f, 2u, 2u, 2ull);
    f.jpeg_quality = 0u;
    publish_real(&cat, &f, NULL);
    rows = page_rows(&cat, &pi);
    TEST_ASSERT_EQUAL_UINT(1u, rows);
    TEST_ASSERT_EQUAL_UINT8(0u, pi.has_more);
    TEST_ASSERT_EQUAL_STRING(f.clip_id, cat_page_e[0].clip_id);
    TEST_ASSERT_EQUAL_UINT64(300000ull, cat_page_e[0].duration_us);

    /* (a) the manifest's duration_us moved: the row no longer agrees.       */
    edit_manifest(&f, "\"duration_us\":300000", "\"duration_us\":300001");
    TEST_ASSERT_EQUAL_UINT(0u, page_rows(&cat, &pi));
    TEST_ASSERT_EQUAL_UINT8(0u, pi.has_more);

    /* (b) duration_us 0 is out of the matcher's range, whatever the row
     * claims: a zero-length clip is not media.                              */
    pub_up_root(&cat);
    pub_final_simple(&f, 2u, 2u, 2ull);
    publish_real(&cat, &f, NULL);
    edit_manifest(&f, "\"duration_us\":300000", "\"duration_us\":0");
    TEST_ASSERT_EQUAL_UINT(0u, page_rows(&cat, &pi));

    /* (c) past the hard bound (120 s) is out of range too.                  */
    pub_up_root(&cat);
    pub_final_simple(&f, 2u, 2u, 2ull);
    publish_real(&cat, &f, NULL);
    edit_manifest(&f, "\"duration_us\":300000",
                  "\"duration_us\":120000001");
    TEST_ASSERT_EQUAL_UINT(0u, page_rows(&cat, &pi));

    /* (d) [R2-2] the clock's nullity PAIRING: a source that is not "unknown"
     * must carry BOTH start_utc and uncertainty. "phone" + null utc is a
     * manifest the frozen schema allows and the proof does not.             */
    pub_up_root(&cat);
    pub_final_simple(&f, 2u, 2u, 2ull);
    publish_real(&cat, &f, NULL);
    edit_manifest(&f, "\"start_utc\":\"2026-04-05T06:07:08.900Z\"",
                  "\"start_utc\":null");
    TEST_ASSERT_EQUAL_UINT(0u, page_rows(&cat, &pi));

    /* (e) the same pairing the other way: an "unknown" clock may not carry
     * words (the journal row would have to answer for a time the record
     * itself disclaims).                                                    */
    pub_up_root(&cat);
    pub_final_simple(&f, 2u, 2u, 2ull);
    publish_real(&cat, &f, NULL);
    edit_manifest(&f, "\"source\":\"phone\"", "\"source\":\"unknown\"");
    TEST_ASSERT_EQUAL_UINT(0u, page_rows(&cat, &pi));

    /* (f) start_utc moved by ONE second: still a real RFC 3339 instant, but
     * no longer the instant the journal row carries.                        */
    pub_up_root(&cat);
    pub_final_simple(&f, 2u, 2u, 2ull);
    publish_real(&cat, &f, NULL);
    edit_manifest(&f, "T06:07:08.900Z", "T06:07:09.900Z");
    TEST_ASSERT_EQUAL_UINT(0u, page_rows(&cat, &pi));

    /* (g) CONTROL: an untouched pair of artifacts pages, so every refusal
     * above was the agreement proof, not an environment problem.            */
    pub_up_root(&cat);
    pub_final_simple(&f, 2u, 2u, 2ull);
    publish_real(&cat, &f, NULL);
    TEST_ASSERT_EQUAL_UINT(1u, page_rows(&cat, &pi));
}

/* The Reviewer's regression [R2-5]: a CRC-valid clip line whose ONLY defect
 * is the missing final LF. The append path's torn-tail probe must classify
 * that tail, and the retry of the SAME record must neither duplicate it nor
 * lose it: one line, one row.                                              */
void test_cat_append_repairs_line_missing_final_lf(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_catalog_page_info_t pi;
    static char text[PUB_TEXT_BUF];
    uint32_t n;

    pub_up_root(&cat);
    pub_final_simple(&f, 7u, 7u, 7ull);
    publish_real(&cat, &f, NULL); /* the real clip: artifacts + journal line */
    TEST_ASSERT_EQUAL_UINT(1u, journal_lines());
    /* the crash's residue: the SAME bytes the builder wrote, minus the LF   */
    n = pub_journal_read(text, sizeof(text));
    TEST_ASSERT_EQUAL_CHAR('\n', text[n - 1u]);
    text[n - 1u] = '\0';
    pub_seed_journal(text);

    /* the writer retries the SAME record through the real append            */
    TEST_ASSERT_EQUAL_INT(
        VDOG_OK, vdog_catalog_append(seg_sd(), &cat, &f,
                                     f.payload_bytes + f.index_bytes));
    n = pub_journal_read(text, sizeof(text));
    TEST_ASSERT_EQUAL_CHAR('\n', text[n - 1u]); /* the tail is terminated     */
    TEST_ASSERT_EQUAL_UINT(1u, journal_lines()); /* ONE line, never two       */
    TEST_ASSERT_EQUAL_UINT(1u, page_rows(&cat, &pi));
    TEST_ASSERT_EQUAL_STRING(f.clip_id, cat_page_e[0].clip_id);

    /* and a second retry still leaves exactly one row                       */
    TEST_ASSERT_EQUAL_INT(
        VDOG_OK, vdog_catalog_append(seg_sd(), &cat, &f,
                                     f.payload_bytes + f.index_bytes));
    TEST_ASSERT_EQUAL_UINT(1u, journal_lines());
    TEST_ASSERT_EQUAL_UINT(1u, page_rows(&cat, &pi));
}

/* The Reviewer's regression [R1-5][Q5]: the BLANK qualified card, wired the
 * way the product wires it — the writer's OWN reserve_order hook is the
 * catalog's durable reservation. Nothing under /vdog/v1 exists yet, so this
 * is the first byte the 1.6 stack ever writes, and both ends must tie: the
 * order the writer stamped into its record is the order the journal claims,
 * and the published clip is the row the page proves.                       */
void test_cat_blank_card_writer_reserves_durable_order(void)
{
    static vdog_segment_config_t wcfg; /* [M6] static: the embedded budget    */
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_catalog_page_info_t pi;
    static char text[PUB_TEXT_BUF];
    char jpath[VDOG_SD_PATH_MAX + 8u];
    uint32_t n;

    pub_up_root_bare(&cat); /* QUALIFIED, and NO /vdog, /vdog/v1 or clips/  */
    TEST_ASSERT_NULL(ffs_find("/vdog/v1"));
    pub_journal(jpath, sizeof(jpath));
    TEST_ASSERT_NULL(ffs_find(jpath));

    /* THE production wiring: the writer asks the catalog for its order.    */
    seg_default_cfg(&wcfg);
    wcfg.reserve_order = vdog_catalog_reserve_order;
    wcfg.reserve_ctx = &cat;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_init(seg_writer(), seg_sd(), &wcfg));

    pub_capture(1u, 2u, 300u); /* begin -> the durable reserve, then close   */
    n = pub_journal_read(text, sizeof(text));
    TEST_ASSERT_TRUE(n > 0u);
    TEST_ASSERT_NOT_NULL(strstr(text, "\"op\":\"reserve\""));
    TEST_ASSERT_NOT_NULL(strstr(text, "\"capture_order\":0"));
    TEST_ASSERT_EQUAL_UINT(1u, journal_lines()); /* ONLY the reserve line    */
    TEST_ASSERT_NOT_NULL(ffs_find("/vdog/v1")); /* the root the journal owns */
    TEST_ASSERT_EQUAL_UINT(0u, pub_node_open_total()); /* nothing left open  */

    /* the handoff finalizes, the drain publishes it, and the two halves of
     * the journal tell ONE story.                                           */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_drain(seg_writer(), seg_sd(), &cat,
                                             CAT_FW, CAT_HW, 0ull, 1u, 4u));
    TEST_ASSERT_EQUAL_UINT(1u, pub_queue_empty());
    n = pub_journal_read(text, sizeof(text));
    TEST_ASSERT_NOT_NULL(strstr(text, "\"op\":\"clip\""));
    TEST_ASSERT_EQUAL_UINT(2u, journal_lines()); /* reserve + clip [R2-9]   */

    /* and the row the page proves is THAT clip.                            */
    TEST_ASSERT_EQUAL_UINT(1u, page_rows(&cat, &pi));
    TEST_ASSERT_EQUAL_UINT(0u, pi.next_cursor.clip_id[0]);
    memset(&f, 0, sizeof(f));
    strcpy(f.clip_dir, PUB_CLIPS_PREFIX);
    strcat(f.clip_dir, cat_page_e[0].clip_id);
    TEST_ASSERT_TRUE(clip_read(&f, "manifest.json", (uint8_t *)text,
                               sizeof(text)) > 0);
    TEST_ASSERT_TRUE(clip_read(&f, "video.mjpg", (uint8_t *)text,
                               sizeof(text)) > 0);

    /* the cursor continues durably across a re-init: the next order is 1.  */
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    {
        uint64_t order = 99ull;

        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
        TEST_ASSERT_EQUAL_UINT64(1ull, order);
    }
}

/* [R3-1] The seed reader is bounded by the WRITER's own ceiling, not by a
 * smaller number: a clip whose release label sits at the media-v1 4,096-char
 * cap produces an active.json well past 4 KiB, and its reservation claim
 * must survive the journal being lost.                                      */
void test_cat_seed_adopts_long_label_active_json(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    char path[VDOG_SD_PATH_MAX + 8u];
    ffs_node_t *node;
    uint32_t size = 0u;
    uint64_t order = 99ull;

    pub_up_card_label(&cat); /* the writer emits a 4,096-char label          */
    pub_capture(1u, 2u, 400u);
    memset(&f, 0, sizeof(f));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &f));
    pub_path(path, sizeof(path), f.clip_dir, "active.json");
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node); /* the writer's claim is LIVE                 */
    size = node->size;
    TEST_ASSERT_TRUE(size > 4096u); /* THE face: past the old seed bound      */
    TEST_ASSERT_TRUE(size <= VDOG_SEG_ACTIVE_MAX); /* and still legal         */

    /* the journal (with its reserve line) never made it: [R1-6]'s question. */
    pub_journal(path, sizeof(path));
    node = ffs_find(path);
    if (node != NULL) {
        node->exists = 0u;
    }
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT8(1u, cat.have_order);
    TEST_ASSERT_EQUAL_UINT64(f.capture_order + 1ull, cat.next_order);
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.active_seed_claims);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(f.capture_order + 1ull, order);
}

/* [R3-2] The active.json proof is a JSON STRUCTURE, so a claim only counts at
 * the top level of a record that is about THIS directory. A claim buried in a
 * nested object, a trailing comma, an extra brace or garbage after the final
 * '}' all claim nothing — even though each of them ENDS in '}'.             */
void test_cat_seed_active_rejects_nested_or_trailing(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_segment_final_t other;
    char path[VDOG_SD_PATH_MAX + 32u];
    char line[512];
    uint64_t order = 999ull;

    pub_up_root(&cat);
    pub_final_simple(&f, 5u, 5u, 5ull);
    publish_real(&cat, &f, NULL); /* journal claims 5 -> next is 6            */
    pub_final_simple(&other, 6u, 6u, 6ull); /* a DIFFERENT clip_id            */
    pub_path(path, sizeof(path), f.clip_dir, "active.json");
#define RESEED(expected_next)                                                 \
    do {                                                                      \
        memset(&cat, 0, sizeof(cat));                                         \
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&cat, seg_sd(),      \
                                                        PUB_ROOT_PREFIX));    \
        order = 0ull;                                                         \
        TEST_ASSERT_EQUAL_INT(VDOG_OK,                                        \
                              vdog_catalog_reserve_order(&cat, &order));      \
        TEST_ASSERT_EQUAL_UINT64((expected_next), order);                     \
    } while (0)

    /* (a) the claim exists ONLY inside a nested object: the shape the writer
     * never produces, so a foreign structure cannot speak for this clip.    */
    sprintf(line,
            "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\","
            "\"extra\":{\"clip_id\":\"%s\",\"capture_order\":999}}\n",
            f.device_id, f.boot_id, f.clip_id, other.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED(6ull); /* 999 was NEVER adopted                                     */

    /* (a') the SAME nested claim with the directory's own id inside: still
     * nested, still nothing.                                                */
    sprintf(line,
            "{\"v\":1,\"extra\":{\"clip_id\":\"%s\",\"capture_order\":998}}\n",
            f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED(7ull);

    /* (b) an array element is not a member either.                          */
    sprintf(line,
            "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\","
            "\"orders\":[{\"capture_order\":997}]}\n",
            f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED(8ull);

    /* (c) malformed and ENDING IN '}': a second object after the record.    */
    sprintf(line,
            "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\","
            "\"capture_order\":77} {\"v\":1,\"capture_order\":1001}\n",
            f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED(9ull);

    /* (d) an unbalanced extra brace, and a second line: both end in '}' and
     * both are trailing garbage.                                            */
    sprintf(line,
            "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\","
            "\"capture_order\":77}}\n",
            f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED(10ull);
    sprintf(line,
            "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\","
            "\"capture_order\":77}\n}\n",
            f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED(11ull);

    /* (e) a trailing comma inside a NESTED object: legal-looking, ends in
     * '}', and no JSON parser accepts it. Substring matching never noticed. */
    sprintf(line,
            "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\","
            "\"profile\":{\"width\":64,},\"capture_order\":77}\n",
            f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED(12ull);

    /* (f) a non-canonical number in a skipped member is still a malformed
     * document: the whole record has to be well formed, not only the part
     * the catalog reads.                                                    */
    sprintf(line,
            "{\"v\":01,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\","
            "\"capture_order\":77}\n",
            f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED(13ull);

    /* (g) CONTROL — the same bytes with the nested claim MOVED TO THE TOP
     * LEVEL are adopted: every refusal above is the structure proof, not the
     * file being ignored.                                                   */
    sprintf(line,
            "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\","
            "\"capture_order\":77}\n",
            f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED(78ull);
    TEST_ASSERT_TRUE(cat.metrics.active_seed_claims >= 1ull);
#undef RESEED
}

/* [R3-3] The seed budget pays for RAW driver entries, not for the entries the
 * sd core chose to show: overlong / non-canonical names are filtered INSIDE
 * vdog_sd_dir_read, and a hostile card can bury a scan in them. Past the
 * budget the scan reports VDOG_ERR_CAT_SCAN_INCOMPLETE and commits nothing. */
/* vdog_sd.c's private VDOG_SD_DIR_SCAN_TOTAL: 2 x the 4,096-entry per-call
 * VDOG_SD_DIR_SCAN_GUARD. Literals on purpose — a silent change to either
 * bound in the core has to trip a test.                                    */
#define SD_DIR_SCAN_GUARD_PIN 4096u
#define SD_DIR_SCAN_TOTAL_PIN (2u * SD_DIR_SCAN_GUARD_PIN)

void test_cat_seed_raw_entry_budget_fails_closed(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_sd_stats_t s0;
    vdog_sd_stats_t s1;
    uint64_t order = 999ull;
    uint32_t raw;
    uint32_t bad;

    pub_up_root(&cat);
    pub_final_simple(&f, 3u, 3u, 99ull);
    publish_real(&cat, &f, NULL); /* the journal claims 99                    */
    TEST_ASSERT_EQUAL_UINT(SD_DIR_SCAN_TOTAL_PIN,
                           8192u); /* the bound this case prices             */

    /* (a) 3,000 entries the core refuses INTERNALLY (never handed to the
     * catalog) plus 2,000 it does see: the accepted count stays under the
     * budget, the WORK does not.                                            */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(seg_sd(), &s0));
    FFS_dir_bad = 3000u;
    FFS_dir_extra = 2000u;
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAT_SCAN_INCOMPLETE,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.active_scan_incomplete);
    TEST_ASSERT_EQUAL_UINT8(0u, cat.have_order); /* NO cursor was committed   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(seg_sd(), &s1));
    raw = s1.dir_entries - s0.dir_entries;   /* the work THAT scan did        */
    bad = s1.dir_bad_names - s0.dir_bad_names;
    TEST_ASSERT_TRUE(raw > VDOG_CATALOG_ACTIVE_SCAN_MAX); /* work was really done */
    TEST_ASSERT_TRUE(bad > 0u); /* the filtered names were COUNTED, not lost   */
    /* ... and it stayed bounded: ONE handle may not outlive the driver's own
     * total, VDOG_SD_DIR_SCAN_TOTAL in vdog_sd.c (2 x the 4,096-entry
     * per-call scan guard). Pinned literally: change either bound in the core
     * and this case trips.                                                  */
    TEST_ASSERT_TRUE(raw <= SD_DIR_SCAN_TOTAL_PIN);
    order = 777ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(seg_sd(), &s0));
    FFS_dir_bad = 3000u;
    FFS_dir_extra = 2000u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAT_SCAN_INCOMPLETE,
                          vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(777ull, order); /* nothing was handed out        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(seg_sd(), &s1));
    TEST_ASSERT_TRUE(s1.dir_entries - s0.dir_entries <= SD_DIR_SCAN_TOTAL_PIN);

    /* (b) the driver's OWN belt: a card that yields nothing but refused names
     * cannot spin the enumeration forever, and a spin is a bounded driver
     * error — never a hang, never the false EOF that would let the seed
     * commit a cursor.                                                      */
    FFS_dir_bad = SD_DIR_SCAN_TOTAL_PIN + 808u; /* beyond the driver's total  */
    FFS_dir_extra = 0u;
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_NOT_EQUAL(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT8(0u, cat.have_order);

    /* (c) CONTROL — the same tree without the hostile tail adopts the claim:
     * the refusals above were the proof, not a broken world.                */
    FFS_dir_bad = 0u;
    FFS_dir_extra = 0u;
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    order = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(100ull, order);
}

/* ---- [R4-1] the parser stops AT the writer's ceiling -------------------- */

/* One active.json = head + `fill`*pad_len + tail, assembled by the fake so a
 * 40 KiB face costs the test TU no .bss at all (the embedded test image pays
 * for every static byte, and these cases run on the host only).            */
static int act_emit(const char *path, const char *head, uint8_t fill,
                    uint32_t pad_len, const char *tail)
{
    return ffs_seed_tailed(path, (const uint8_t *)head,
                           (uint32_t)strlen(head), fill, pad_len,
                           (tail != NULL) ? (const uint8_t *)tail : NULL,
                           (tail != NULL) ? (uint32_t)strlen(tail) : 0u);
}

/* [R4-1] VDOG_SEG_ACTIVE_MAX is enforced on EVERY byte the parser takes, so
 * an oversized token stops the walk at the ceiling (priced in driver READs,
 * not in trust) and a document one byte too long is refused even when it
 * ends exactly "}" then "\n" — 16,384 B is a record, 16,385 B is not.     */
void test_cat_seed_active_stops_at_the_writers_ceiling(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    char path[VDOG_SD_PATH_MAX + 32u];
    char jp[VDOG_SD_PATH_MAX + 8u];
    char head[384];
    unsigned snap[FFS_OP_COUNT];
    unsigned after[FFS_OP_COUNT];
    ffs_node_t *node;
    uint32_t reads;
    uint32_t hl;
    uint64_t order;
    const uint32_t cap = VDOG_SEG_ACTIVE_MAX; /* the writer's own ceiling     */
    const uint32_t max_reads =
        (cap + 1u + VDOG_CATALOG_CHUNK - 1u) / VDOG_CATALOG_CHUNK;

    pub_up_root(&cat);
    pub_final_simple(&f, 5u, 5u, 5ull);
    publish_real(&cat, &f, NULL); /* the clip exists; the journal gets deleted */
    pub_path(path, sizeof(path), f.clip_dir, "active.json");
#define DROP_JOURNAL()                                                      \
    do {                                                                    \
        pub_journal(jp, sizeof(jp));                                        \
        node = ffs_find(jp);                                                \
        if (node != NULL) {                                                 \
            node->exists = 0u; /* seeding consults ONLY active.json        */\
        }                                                                   \
    } while (0)
#define SCAN()                                                              \
    do {                                                                    \
        ffs_counters_snapshot(snap);                                        \
        memset(&cat, 0, sizeof(cat));                                       \
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&cat, seg_sd(),    \
                                                        PUB_ROOT_PREFIX));  \
        ffs_counters_snapshot(after);                                       \
        reads = after[FFS_OP_READ] - snap[FFS_OP_READ];                     \
    } while (0)

    /* (1) an unterminated 40 KB string: the walk must STOP at the ceiling. */
    DROP_JOURNAL();
    hl = (uint32_t)sprintf(head,
                           "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\","
                           "\"clip_id\":\"%s\",\"capture_order\":77,"
                           "\"junk\":\"",
                           f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_TRUE(hl > 0u && hl < sizeof(head));
    TEST_ASSERT_EQUAL_INT(0, act_emit(path, head, (uint8_t)'a', 40000u, NULL));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_TRUE(node->size > 32768u); /* far past what may be scanned   */
    SCAN();
    TEST_ASSERT_TRUE(reads <= max_reads); /* bounded by the ceiling, the file
                                           * could have been any size        */
    TEST_ASSERT_TRUE(reads < 32768u / VDOG_CATALOG_CHUNK); /* NOT the file   */
    order = 9ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(0ull, order); /* 77 was never adopted            */

    /* (2) a 40 KB whitespace run before the object: the walk never left the
     * ceiling either — a token the loop head never regains control of.     */
    DROP_JOURNAL();
    TEST_ASSERT_EQUAL_INT(0, act_emit(path, "{", (uint8_t)' ', 40000u, NULL));
    SCAN();
    TEST_ASSERT_TRUE(reads <= max_reads);
    order = 9ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(0ull, order);

    /* (3) BOUNDARY, ACCEPTED: exactly 16,384 bytes, the '}' on byte 16,384. */
    DROP_JOURNAL();
    hl = (uint32_t)sprintf(head,
                           "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\","
                           "\"clip_id\":\"%s\",\"capture_order\":77,"
                           "\"pad\":\"",
                           f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_TRUE(hl + 3u < cap);
    TEST_ASSERT_EQUAL_INT(0, act_emit(path, head, (uint8_t)'x',
                                      cap - hl - 2u, "\"}"));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_EQUAL_UINT32(cap, node->size); /* '}' IS byte 16,384          */
    SCAN();
    TEST_ASSERT_TRUE(reads <= max_reads + 1u); /* + the chunk read that sees EOF */
    order = 9ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(78ull, order); /* the claim at the cap IS live   */

    /* (4) BOUNDARY, REFUSED: '}' on byte 16,384 and '\n' on byte 16,385.
     * One byte over the writer's ceiling is not a record it ever emitted.  */
    DROP_JOURNAL();
    TEST_ASSERT_EQUAL_INT(0, act_emit(path, head, (uint8_t)'x',
                                      cap - hl - 2u, "\"}\n"));
    node = ffs_find(path);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_EQUAL_UINT32(cap + 1u, node->size);
    SCAN();
    TEST_ASSERT_TRUE(reads <= max_reads + 1u);
    order = 9ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(0ull, order); /* 16,385 bytes claims nothing     */
#undef DROP_JOURNAL
#undef SCAN
}

/* ---- [R4-2] the EOF call pays for the names it filtered away ----------- */

/* [R4-2] The dir_read call that ANSWERS EOF may have spent its whole
 * internal scan on entries the sd core refuses. A scan that charges only
 * after a delivered entry lets that suffix through and commits a cursor on
 * an enumeration it never actually weighed — so the RAW delta is billed
 * BEFORE the EOF verdict, and the answer here is SCAN_INCOMPLETE.          */
void test_cat_seed_charges_the_filtered_suffix_before_eof(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_sd_stats_t s0;
    vdog_sd_stats_t s1;
    uint64_t order = 999ull;
    uint32_t raw;
    uint32_t bad;

    pub_up_root(&cat);
    pub_final_simple(&f, 3u, 3u, 99ull);
    publish_real(&cat, &f, NULL); /* the journal claims 99                    */

    /* 2,000 entries the catalog may see (comfortably under the accepted
     * budget), then 2,500 it never sees, then EOF: the RAW walk is ~4,500. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(seg_sd(), &s0));
    FFS_dir_extra = 2000u;
    FFS_dir_tail_bad = 2500u;
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAT_SCAN_INCOMPLETE,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.active_scan_incomplete);
    TEST_ASSERT_EQUAL_UINT8(0u, cat.have_order); /* NO cursor was committed   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(seg_sd(), &s1));
    raw = s1.dir_entries - s0.dir_entries;
    bad = s1.dir_bad_names - s0.dir_bad_names;
    TEST_ASSERT_TRUE(raw > VDOG_CATALOG_ACTIVE_SCAN_MAX); /* the suffix was
                                                           * really walked    */
    TEST_ASSERT_TRUE(bad >= 2500u); /* and accounted for, not swallowed      */
    order = 777ull;
    FFS_dir_extra = 2000u; /* the knobs are consumed as yielded: re-arm them
                            * so reserve_order faces the SAME card           */
    FFS_dir_tail_bad = 2500u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAT_SCAN_INCOMPLETE,
                          vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(777ull, order); /* nothing was handed out        */

    /* CONTROL — the same tree with the hostile suffix gone adopts the
     * claim: the refusal above was the proof, not a broken world.          */
    FFS_dir_extra = 0u;
    FFS_dir_tail_bad = 0u;
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    order = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &order));
    TEST_ASSERT_EQUAL_UINT64(100ull, order);
}

/* ---- [R4-3] a spent handle is dead until it is closed ------------------ */

/* [R4-3] The per-handle raw bound is LATCHED, and checked BEFORE the driver
 * is invoked: a caller that retries on the limit error makes ZERO further
 * driver calls, and an enumeration can never walk on past the bound into a
 * false EOF. The bound is per open handle, not per session: an honest scan
 * after a spent one still runs.                                            */
void test_sd_dir_scan_total_latches_the_handle(void)
{
    vdog_catalog_t cat;
    vdog_sd_dir_t d;
    vdog_sd_dirent_t e;
    uint8_t found;
    unsigned delivered = 0u;
    unsigned calls0;
    unsigned calls1;
    unsigned i;
    int rc;

    pub_up_root(&cat);
    TEST_ASSERT_EQUAL_UINT(SD_DIR_SCAN_TOTAL_PIN, 8192u); /* pinned literally */
    FFS_dir_extra = 40000u; /* far more entries than any handle may spend    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_open(seg_sd(), "/vdog/v1/clips", &d));
    calls0 = ffs_call_count(FFS_OP_DIR_READ);
    for (;;) {
        found = 99u;
        rc = vdog_sd_dir_read(seg_sd(), &d, &e, &found);
        if (rc != VDOG_OK) {
            break;
        }
        if (found == 0u) {
            TEST_FAIL_MESSAGE("a card of 40,000 entries may not answer EOF");
        }
        ++delivered;
        TEST_ASSERT_TRUE(delivered <= SD_DIR_SCAN_TOTAL_PIN);
        TEST_ASSERT_TRUE(delivered < 20000u); /* belt against a runaway loop  */
    }
    calls1 = ffs_call_count(FFS_OP_DIR_READ);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_DRIVER, rc);
    /* exactly the bound: every accepted entry was delivered once, and the
     * driver was touched no time more than that                            */
    TEST_ASSERT_EQUAL_UINT(SD_DIR_SCAN_TOTAL_PIN, delivered);
    TEST_ASSERT_EQUAL_UINT(SD_DIR_SCAN_TOTAL_PIN, calls1 - calls0);

    /* [R4-3] every retry: the SAME verdict with ZERO additional driver
     * calls — the latch is the point, and it holds across any number of
     * retries, so a persistent caller cannot grind the card to a false EOF. */
    for (i = 0u; i < 5u; ++i) {
        found = 99u;
        rc = vdog_sd_dir_read(seg_sd(), &d, &e, &found);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_DRIVER, rc);
    }
    TEST_ASSERT_EQUAL_UINT(calls1, ffs_call_count(FFS_OP_DIR_READ));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(seg_sd(), &d));

    /* A FRESH handle is armed again: the bound prices ONE enumeration, and
     * the next honest scan of the same session must still be able to run.  */
    FFS_dir_extra = 10u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_open(seg_sd(), "/vdog/v1/clips", &d));
    found = 99u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_read(seg_sd(), &d, &e, &found));
    TEST_ASSERT_EQUAL_UINT8(1u, found);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(seg_sd(), &d));
}

/* ---- [R5-1] the bound is checked before EVERY driver call, not entry --- */

/* [R5-1] If the entry that takes a handle to VDOG_SD_DIR_SCAN_TOTAL is one
 * the core FILTERS away, the same public call must fail with VDOG_ERR_DRIVER
 * on the spot - not touch the driver an extra time inside the loop, and
 * above all not answer EOF from an enumeration it never completed.        */
void test_sd_dir_scan_bound_stops_midcall(void)
{
    vdog_catalog_t cat;
    vdog_sd_dir_t d;
    vdog_sd_dirent_t e;
    uint8_t found;
    unsigned delivered = 0u;
    unsigned calls0;
    unsigned calls1;
    unsigned i;
    int rc;

    pub_up_root(&cat);
    /* 8,191 visible entries, then FILTERED ones: entry 8,192 is consumed
     * by the loop and refused - and the loop must not call the driver
     * again to find that out.                                              */
    FFS_dir_extra = SD_DIR_SCAN_TOTAL_PIN - 1u;
    FFS_dir_tail_bad = 3u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_open(seg_sd(), "/vdog/v1/clips", &d));
    calls0 = ffs_call_count(FFS_OP_DIR_READ);
    for (;;) {
        found = 99u;
        rc = vdog_sd_dir_read(seg_sd(), &d, &e, &found);
        if (rc != VDOG_OK) {
            break;
        }
        if (found == 0u) {
            TEST_FAIL_MESSAGE("a spent handle may not answer EOF midcall");
        }
        ++delivered;
        TEST_ASSERT_TRUE(delivered < SD_DIR_SCAN_TOTAL_PIN);
    }
    calls1 = ffs_call_count(FFS_OP_DIR_READ);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_DRIVER, rc);
    TEST_ASSERT_EQUAL_UINT8(0u, found); /* the failed call delivered nothing */
    /* 8,191 deliveries + the ONE call that consumed the filtered 8,192nd
     * entry and then stopped: exactly the bound in driver touches, ever.   */
    TEST_ASSERT_EQUAL_UINT(SD_DIR_SCAN_TOTAL_PIN - 1u, delivered);
    TEST_ASSERT_EQUAL_UINT(SD_DIR_SCAN_TOTAL_PIN, calls1 - calls0);

    /* retries after the midcall stop: the same verdict, ZERO driver calls */
    for (i = 0u; i < 5u; ++i) {
        found = 99u;
        rc = vdog_sd_dir_read(seg_sd(), &d, &e, &found);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_DRIVER, rc);
    }
    TEST_ASSERT_EQUAL_UINT(calls1, ffs_call_count(FFS_OP_DIR_READ));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(seg_sd(), &d));
    FFS_dir_tail_bad = 0u;
}

/* ---- [R4-4] an escaped top-level key is not a member ------------------- */

/* [R4-4] Media v1 keys are plain ASCII identifiers, so an ESCAPED top-level
 * key is not a member the writer ever emitted. Accepting one would let
 * "capture_\u006frder" sit beside the real "capture_order" as a second,
 * invisible claim — the bytes differ, so a compare-on-raw-bytes duplicate
 * check cannot see the collision.                                          */
void test_cat_seed_active_rejects_escaped_keys(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    char path[VDOG_SD_PATH_MAX + 32u];
    char line[512];
    uint64_t order;

    pub_up_root(&cat);
    pub_final_simple(&f, 5u, 5u, 5ull);
    publish_real(&cat, &f, NULL); /* journal claims 5 -> next is 6            */
    pub_path(path, sizeof(path), f.clip_dir, "active.json");
#define RESEED_ESC(expected_next)                                           \
    do {                                                                    \
        memset(&cat, 0, sizeof(cat));                                       \
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&cat, seg_sd(),    \
                                                        PUB_ROOT_PREFIX));  \
        order = 0ull;                                                       \
        TEST_ASSERT_EQUAL_INT(VDOG_OK,                                      \
                              vdog_catalog_reserve_order(&cat, &order));    \
        TEST_ASSERT_EQUAL_UINT64((expected_next), order);                   \
    } while (0)

    /* (a) the same captured key TWICE, plainly spelled: an ambiguity the
     * writer cannot produce, so it claims nothing (belt, already pinned). */
    sprintf(line,
            "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\","
            "\"capture_order\":77,\"capture_order\":999}\n",
            f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED_ESC(6ull); /* neither 77 nor 999 was adopted                       */

    /* (b) the same claim twice, the SECOND one spelled with an escape: the
     * raw-bytes duplicate check cannot see this one, so the escaped key is
     * refused outright — and the plain 77 beside it may not sneak through
     * either, because the document as a whole is not one the writer wrote. */
    sprintf(line,
            "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\","
            "\"capture_order\":77,\"capture_\\u006frder\":999}\n",
            f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED_ESC(7ull); /* "capture_\u006frder" is not a member: no 77 either   */

    /* (c) the identity member itself escaped: a claim about THIS directory
     * smuggled in a spelling the writer never uses claims nothing.          */
    sprintf(line,
            "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\","
            "\"clip_\\u0069d\":\"%s\",\"capture_order\":77}\n",
            f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED_ESC(8ull);

    /* (d) an escaped key on a SKIPPED member is still a top-level key the
     * writer never emitted: refused too, uniformly.                         */
    sprintf(line,
            "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\","
            "\"capture_order\":77,\"no\\u0074e\":1}\n",
            f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED_ESC(9ull);

    /* CONTROL — the plainly spelled claim at the same place IS adopted.    */
    sprintf(line,
            "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\","
            "\"capture_order\":77}\n",
            f.device_id, f.boot_id, f.clip_id);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)line,
                                            (uint32_t)strlen(line)));
    RESEED_ESC(78ull);
#undef RESEED_ESC
}

/* ---- [R4-5] strings are UTF-8, validated across chunk boundaries ------- */

/* [R4-5] media-format.md pins active.json text to UTF-8. The parser walks
 * the file a byte at a time through 512-byte chunks, so a multi-byte
 * sequence that straddles a chunk boundary must validate exactly like one
 * inside a chunk — which is only true if the validator carries its state
 * (bytes owed, next-byte bounds) across cj_get, not per chunk. A string
 * whose bytes are not strict RFC 3629 is not a record the writer wrote.  */
/* Build the ONE shape these cases need: a perfect record whose claim
 * (`claim`) the catalog would adopt, except for the raw BYTES sitting inside
 * the skipped "note" string — pad 'p' bytes before them so a sequence can
 * be placed to straddle a 512-byte chunk boundary exactly.  [R5-3] EVERY
 * case names its own claim: acceptance and refusal must land on DIFFERENT
 * next-orders, so no assertion can pass on the journal's back alone.     */
static uint32_t act_note(char *out, const vdog_segment_final_t *f,
                         const uint8_t *note, uint32_t nlen, uint32_t pad,
                         uint64_t claim)
{
    static const char HEAD[] = "{\"v\":1,\"note\":\"";
    const uint32_t hl = (uint32_t)(sizeof(HEAD) - 1u); /* pinned by the test  */
    char tailbuf[256];
    size_t L;
    int tl;

    L = 0u;
    memcpy(out + L, HEAD, hl);
    L += hl;
    memset(out + L, 'p', pad);
    L += pad;
    memcpy(out + L, note, nlen);
    L += nlen;
    tl = sprintf(tailbuf,
                 "\",\"device_id\":\"%s\",\"boot_id\":\"%s\",\"clip_id\":\"%s\","
                 "\"capture_order\":%llu}\n",
                 f->device_id, f->boot_id, f->clip_id,
                 (unsigned long long)claim);
    TEST_ASSERT_TRUE(tl > 0 && (size_t)tl < sizeof(tailbuf));
    memcpy(out + L, tailbuf, (size_t)tl);
    L += (size_t)tl;
    return (uint32_t)L;
}

void test_cat_seed_active_validates_utf8_strings(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    char path[VDOG_SD_PATH_MAX + 32u];
    char line[1200];
    uint32_t L;
    uint32_t pad;
    uint64_t order;
    unsigned k;
    /* every raw face lands INSIDE the "note" string of an otherwise
     * perfect record; the claim 77 is strictly above the untouched
     * journal (5), so each refusal (next 6..14) is the parser's doing    */
    static const uint8_t faces[][6] = {
        {0xFFu, 0u, 0u, 0u, 0u, 0u},                                /* 0xFF  */
        {0x80u, 0u, 0u, 0u, 0u, 0u},                          /* lone 0x80  */
        {0xC0u, 0x80u, 0u, 0u, 0u, 0u},                    /* overlong C0  */
        {0xE0u, 0x80u, 0x80u, 0u, 0u, 0u},          /* overlong E0 80 ..  */
        {0xEDu, 0xA0u, 0x80u, 0u, 0u, 0u},   /* UTF-16 surrogate ED A0.. */
        {0xE2u, 0x82u, 0u, 0u, 0u, 0u},     /* truncated by the quote     */
        {0xF5u, 0x80u, 0x80u, 0x80u, 0u, 0u},   /* lead past U+10FFFF     */
        {0xF4u, 0x90u, 0x80u, 0x80u, 0u, 0u},   /* F4 90.. past U+10FFFF  */
        {'\\', 'u', 'D', '8', '0', '0'}     /* lone high \uD800           */
    };
    static const uint8_t flen[] = {1u, 1u, 2u, 3u, 3u, 2u, 4u, 4u, 6u};
    static const uint8_t cafe[] = {0x63u, 0x61u, 0x66u, 0xC3u, 0xA9u};
    static const uint8_t emo[] = {0xF0u, 0x9Fu, 0x98u, 0x80u};
    /* [R5-2] the escape-side surrogate faces (ASCII bytes in the file)   */
    static const char lone_lo[] = "\\uDC00";             /* lone low       */
    static const char reversed[] = "\\uDC00\\uD800";     /* low before high*/
    static const char trunc[] = "\\uD83D\\uDE0";         /* cut second esc.*/
    static const char pair[] = "\\uD83D\\uDE00";         /* U+1F600        */

    pub_up_root(&cat);
    pub_final_simple(&f, 5u, 5u, 5ull);
    publish_real(&cat, &f, NULL); /* journal claims 5 -> next is 6            */
    pub_path(path, sizeof(path), f.clip_dir, "active.json");
#define RESEED_U8(expected_next)                                            \
    do {                                                                    \
        memset(&cat, 0, sizeof(cat));                                       \
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&cat, seg_sd(),    \
                                                        PUB_ROOT_PREFIX));  \
        order = 0ull;                                                       \
        TEST_ASSERT_EQUAL_INT(VDOG_OK,                                      \
                              vdog_catalog_reserve_order(&cat, &order));    \
        TEST_ASSERT_EQUAL_UINT64((expected_next), order);                   \
    } while (0)
#define PUT(note, nlen, padn, claim)                                        \
    do {                                                                    \
        L = act_note(line, &f, (const uint8_t *)(note), (uint32_t)(nlen),   \
                     (padn), (claim));                                      \
        TEST_ASSERT_EQUAL_INT(0,                                            \
                              pub_write_file(path, (const uint8_t *)line,   \
                                             L));                           \
    } while (0)

    /* (0..8) each raw/escape face claims nothing: the journal cursor keeps
     * walking 6, 7, 8 ... — so a refusal really means the 77 died.         */
    for (k = 0u; k < sizeof(flen) / sizeof(flen[0]); ++k) {
        PUT(faces[k], flen[k], 0u, 77ull);
        RESEED_U8(6ull + k);
    }

    /* CONTROL 1 — valid multi-byte UTF-8 (é) inside one chunk: adopted.    */
    PUT(cafe, sizeof(cafe), 0u, 77ull);
    RESEED_U8(78ull); /* max(journal 14, active 77) + 1                       */

    /* [R5-2] SURROGATE-ESCAPE FACES. Each claims 90 — strictly above the
     * journal (78/79/80) — so ACCEPTANCE would hand out 91 and only the
     * parser's refusal produces the asserted next-order.                    */
    PUT(lone_lo, sizeof(lone_lo) - 1u, 0u, 90ull);
    RESEED_U8(79ull); /* lone low \uDC00: no partner to complete it           */
    PUT(reversed, sizeof(reversed) - 1u, 0u, 90ull);
    RESEED_U8(80ull); /* \uDC00\uD800: a low may not lead the pair             */
    PUT(trunc, sizeof(trunc) - 1u, 0u, 90ull);
    RESEED_U8(81ull); /* \uD83D\uDE0: the second escape is one digit short     */

    /* CONTROL 2 — a raw 4-byte sequence STRADDLING a 512-byte chunk
     * boundary (lead pinned to the LAST byte of its chunk): adopted, and
     * the claim 90 lifts next to 91, which no refusal could produce.       */
    pad = (uint32_t)(VDOG_CATALOG_CHUNK - (15u % VDOG_CATALOG_CHUNK) - 1u) %
          VDOG_CATALOG_CHUNK;
    TEST_ASSERT_EQUAL_UINT((15u + pad) % VDOG_CATALOG_CHUNK,
                           VDOG_CATALOG_CHUNK - 1u); /* lead straddles        */
    PUT(emo, sizeof(emo), pad, 90ull);
    RESEED_U8(91ull);

    /* CONTROL 3 — an ORDERED pair \uD83D\uDE00 (U+1F600) whose 12 ASCII
     * bytes STRADDLE the boundary INSIDE the first escape: the look-ahead
     * for the partner escape crosses the chunk seam, and the claim 110 is
     * adopted: next 111, which refusal (92) could never produce.           */
    pad = (uint32_t)(VDOG_CATALOG_CHUNK - (15u % VDOG_CATALOG_CHUNK) - 5u) %
          VDOG_CATALOG_CHUNK;
    TEST_ASSERT_EQUAL_UINT((15u + pad) % VDOG_CATALOG_CHUNK,
                           VDOG_CATALOG_CHUNK - 5u); /* seam splits the pair  */
    TEST_ASSERT_TRUE(((15u + pad) % VDOG_CATALOG_CHUNK) + 12u >
                     VDOG_CATALOG_CHUNK);
    PUT(pair, sizeof(pair) - 1u, pad, 110ull);
    RESEED_U8(111ull);

    /* CONTROL 4 — the raw straddle BROKEN mid-sequence at that very
     * boundary (lead + 1 of 3 owed at the quote): refused, and next only
     * creeps 111 -> 112; acceptance of the claim 130 would have jumped
     * to 131.                                                              */
    pad = (uint32_t)(VDOG_CATALOG_CHUNK - (15u % VDOG_CATALOG_CHUNK) - 1u) %
          VDOG_CATALOG_CHUNK;
    PUT(emo, 2u, pad, 130ull);
    RESEED_U8(112ull);

    /* CONTROL 5 — the PAIR broken inside the partner escape, with the
     * truncation point itself past the chunk seam (the look-ahead reads
     * across the boundary and finds no hex digit): refused; acceptance
     * of the claim 150 would have jumped to 151, next only creeps to 113.  */
    PUT(trunc, sizeof(trunc) - 1u, pad, 150ull);
    RESEED_U8(113ull);
#undef PUT
#undef RESEED_U8
}

/* A-03: the clip-line builder must never write at out[cap] (one past the
 * last usable byte) once a capacity is exhausted, and must write nothing
 * at all when cap == 0. The byte immediately past cap is a canary. */
void test_cat_build_clip_line_never_writes_past_cap(void)
{
    vdog_segment_final_t f;
    char full[VDOG_CATALOG_LINE_MAX + 2u];
    char buf[VDOG_CATALOG_LINE_MAX + 8u];
    size_t len;
    size_t cap;

    pub_final_simple(&f, 3u, 5u, 4242ull);
    f.close_reason = VDOG_SEG_CLOSE_DURATION;
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_clip_line(
                               &f, 0u, f.payload_bytes + f.index_bytes, full,
                               sizeof(full)));
    len = strlen(full);

    /* cap == 0: no write at all. */
    {
        char guard[1] = { (char)0x5A };

        TEST_ASSERT_EQUAL_INT(-1, vdog_catalog_build_clip_line(
                               &f, 0u, f.payload_bytes + f.index_bytes, guard,
                               0u));
        TEST_ASSERT_EQUAL_INT(0x5A, (unsigned char)guard[0]);
    }
    /* Undersized caps: truncation is refused and the canary at out[cap]
     * is untouched, for caps that exhaust at a string append and at a
     * number append alike. */
    for (cap = 1u; cap <= len; ++cap) {
        memset(buf, 0xAA, sizeof(buf));
        buf[cap] = (char)0x5A;
        TEST_ASSERT_EQUAL_INT(-1, vdog_catalog_build_clip_line(
                               &f, 0u, f.payload_bytes + f.index_bytes, buf,
                               cap));
        TEST_ASSERT_EQUAL_INT_MESSAGE(0x5A, (unsigned char)buf[cap],
                                      "builder wrote past the supplied cap");
    }
    /* Exact fit (len bytes + NUL) succeeds and is byte-identical. */
    memset(buf, 0xAA, sizeof(buf));
    buf[len + 1u] = (char)0x5A;
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_build_clip_line(
                               &f, 0u, f.payload_bytes + f.index_bytes, buf,
                               len + 1u));
    TEST_ASSERT_EQUAL_STRING(full, buf);
    TEST_ASSERT_EQUAL_INT(0x5A, (unsigned char)buf[len + 1u]);

    /* The reserve builder shares the append helpers. */
    {
        char guard[1] = { (char)0x5A };

        TEST_ASSERT_EQUAL_INT(-1, vdog_catalog_build_reserve_line(4242ull,
                                                                  guard, 0u));
        TEST_ASSERT_EQUAL_INT(0x5A, (unsigned char)guard[0]);
    }
}
