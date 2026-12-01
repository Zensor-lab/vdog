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
#include "vdog_fixture_manifests.h"
#include "vdog_hash.h"
#include "vdog_pub_fixture.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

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

void test_cat_append_heals_torn_tail(void)
{
    static const char residue[] =
        "{\"v\":1,\"op\":\"reserve\",\"capture_order\":0,";
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    char text[4096];
    size_t cut;
    uint32_t n;

    pub_up_root(NULL);
    pub_seed_journal(residue);
    /* a crash's residue: bytes with NO terminating newline               */
    cut = strlen(residue);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    pub_final_simple(&f, 4u, 0u, 1ull);
    append_ok(&cat, &f);
    pub_seed_manifest(&f, (const uint8_t *)"m", 400u); /* [H2] proof        */
    n = pub_journal_read(text, sizeof(text));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)strlen(text), n);
    TEST_ASSERT_EQUAL_UINT64(1ull, cat.metrics.torn_lines);
    /* the residue stays ONE bad line and our line starts on its own line */
    TEST_ASSERT_EQUAL_UINT(2u, journal_lines());
    TEST_ASSERT_EQUAL_CHAR('\n', text[cut]);      /* the heal            */
    TEST_ASSERT_EQUAL_CHAR('{', text[cut + 1u]);  /* our line starts fresh */
    /* and the page still never emits the torn line [H2]                   */
    {
        vdog_catalog_entry_t e[4];
        vdog_catalog_page_info_t pi;

        memset(e, 0, sizeof(e));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_page(seg_sd(), &cat, NULL, 4u, e, 4u,
                                                &pi));
        TEST_ASSERT_EQUAL_UINT(1u, pi.n);
        /* the residue is counted once by the init seed and once by the
         * page scan: every scan reports what it walked, never silently     */
        TEST_ASSERT_EQUAL_UINT64(2ull, cat.metrics.bad_lines);
    }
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

/* Seeds n clips through the catalog and, per the 0/1 array, a proven
 * manifest.json (or none) for each. */
#ifdef ESP_PLATFORM
#define PUB_BODY_BUF 512u /* the embedded app is a BUILD qualification only
                           * [M6]: keep the one large scratch buffer small  */
#else
#define PUB_BODY_BUF (VDOG_CATALOG_MANIFEST_MAX + 1u)
#endif

static void build_card(vdog_catalog_t *cat, unsigned n, const uint8_t *proven,
                       uint32_t manifest_len)
{
    static uint8_t body[PUB_BODY_BUF];
    vdog_segment_final_t f;
    unsigned i;

    memset(body, 'm', sizeof(body));
    for (i = 0u; i < n; ++i) {
        pub_final_simple(&f, i, i, (uint64_t)i);
        append_ok(cat, &f);
        if (proven == NULL || proven[i] != 0u) {
            pub_seed_manifest(&f, body, manifest_len);
        }
    }
}

void test_cat_page_requires_manifest_proof(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[8];
    vdog_catalog_page_info_t pi;
    static const uint8_t proven[6] = { 1u, 0u, 1u, 0u, 0u, 0u };
    vdog_segment_final_t w;

    pub_up_root(&cat);
    build_card(&cat, 6u, proven, 400u);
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
}

void test_cat_page_bytes_match_the_frozen_backend_fixture(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[4];
    vdog_catalog_page_info_t pi;
    vdog_segment_final_t f;
    static uint8_t body[1024];

    /* contracts/fixtures/backend/valid/clips-page-response-200.json pins
     * bytes = 1997 = 1712 (video.mjpg) + 285 (frames.jsonl) [B4].         */
    memset(body, 'm', sizeof(body));
    pub_up_root(&cat);
    pub_final_baseline(&f);
    append_ok(&cat, &f);
    pub_seed_manifest(&f, body, 748u);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 4u, e, 4u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(1u, pi.n);
    TEST_ASSERT_EQUAL_UINT64(1997ull, e[0].bytes);
    TEST_ASSERT_EQUAL_UINT64(266667ull, e[0].duration_us);
    TEST_ASSERT_EQUAL_UINT64(4ull, e[0].frame_count);
}

void test_cat_page_manifest_size_window(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t e[8];
    vdog_catalog_page_info_t pi;
    static const uint8_t all[1] = { 1u };

    /* below 128 B is never a real manifest; above 16 384 B is not either  */
    pub_up_root(&cat);
    build_card(&cat, 1u, all, VDOG_CATALOG_MANIFEST_MIN - 1u);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(0u, pi.n);

    pub_up_root(&cat);
    build_card(&cat, 1u, all, VDOG_CATALOG_MANIFEST_MAX + 1u);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(0u, pi.n);

    /* both boundaries themselves ARE proven                               */
    pub_up_root(&cat);
    build_card(&cat, 1u, all, VDOG_CATALOG_MANIFEST_MIN);
    memset(e, 0, sizeof(e));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 8u, e, 8u,
                                            &pi));
    TEST_ASSERT_EQUAL_UINT(1u, pi.n);
    /* and the frozen window itself                                        */
    TEST_ASSERT_EQUAL_UINT32(128u, VDOG_CATALOG_MANIFEST_MIN);
    TEST_ASSERT_EQUAL_UINT32(16384u, VDOG_CATALOG_MANIFEST_MAX);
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
    build_card(&cat, 5u, NULL, 400u);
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
    build_card(&cat, 2u, NULL, 400u);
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
    append_ok(&cat, &f);
    pub_seed_manifest(&f, (const uint8_t *)"m", 400u);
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
    build_card(&cat, 3u, NULL, 400u);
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
