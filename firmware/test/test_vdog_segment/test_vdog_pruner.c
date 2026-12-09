/*
 * Stage 1.8A Work Package 1 battery (docs/plans/1.8-assignment.md §8, T-1..T-8
 * + T-13/14/15 as WP-1 measures them): the storage-policy AUTHORITY's
 * accounting only — the 85 % pool identity, the two-bundle bar built from the
 * frozen bounds, the volume figure that is always re-read and never cached,
 * the resumable catalog walk, the oldest-K register and the status figures.
 *
 * What is deliberately NOT here yet: pins, leases, tombstones and any actual
 * deletion are Work Packages 2 and 3 (their entry points are not even
 * declared, so vdog_pruner_t reports protection_walk_complete == 0 for the
 * whole of this package and test_pru_no_protection_walk_has_run… pins that
 * nothing can be evicted). Every case below is registered because a MEASURED
 * figure separates it from a named mutation of vdog_pruner.c or vdog_sd.c —
 * the mutations and their measured verdicts are recorded in the PR section.
 *
 * The world is the real one: the fake card, the real vdog_sd qualification,
 * the real 1.5 writer handoff and the real 1.6 publisher, so a "clip" here is
 * a directory the catalog and the manifest both agree on — never a fixture
 * shaped like one.
 */
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "fake_fs.h"
#include "vdog_catalog.h"
#include "vdog_finalizer.h"
#include "vdog_fixture_manifests.h"
#include "vdog_pruner.h"
#include "vdog_pub_fixture.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

#define PRU_ROOT_PREFIX PUB_ROOT_PREFIX

/* The production bar at the fake card's (and the common card's) allocation
 * unit, spelled out so a dropped bundle term moves the case by exactly that
 * term [T-2]. plan §4.2 as amended by the Lead's WP-1 fold-in. */
#define PRU_BUNDLE_4KIB 271368192ull
#define PRU_NEED_4KIB   542736384ull
#define PRU_MARGIN      (1u * 1024u * 1024u)

/* The frozen bounds §4.2 may use, and the ONLY ones it may use.       */
#define PRU_T_PAYLOAD   ((uint64_t)VDOG_SEG_PAYLOAD_MAX)
#define PRU_T_INDEX     ((uint64_t)VDOG_SEG_INDEX_MAX)
#define PRU_T_MANIFEST  ((uint64_t)VDOG_PUB_MANIFEST_MAX)
#define PRU_T_ACTIVE    ((uint64_t)VDOG_SEG_ACTIVE_MAX)
#define PRU_T_ROWS      ((uint64_t)(2u * VDOG_CATALOG_LINE_MAX))

/* A published baseline clip's price at c = 4096: payload 1,712 + index 285 +
 * manifest 748 + manifest-proven active.json ABSENT = three clusters, plus
 * one cluster for the directory (§4.3 [H3]: a clip is a directory too). */
#define PRU_CLIP_PRICE  (4ull * 4096ull)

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


#define PRU_CARD_SECTORS (4u * 1024u * 1024u) /* 2 GiB, what the harness uses */
#define PRU_640MIB      (640ull * 1024ull * 1024ull)

/* ---- the independent 85 % identity (interfaces.md §3 / §5.1) -------------
 * Deliberately the 17q + floor(17r/20) shape and NOT total*85/100: this is
 * the identity the shipped primitive must reproduce, and the mutation that
 * swaps them is what makes this table a case instead of a tautology. */
static uint64_t pru_expected_pool(uint64_t total)
{
    return (17ull * (total / 20ull)) + ((17ull * (total % 20ull)) / 20ull);
}

static uint64_t pru_rounded(uint64_t x, uint64_t c)
{
    return ((x / c) + (((x % c) != 0ull) ? 1ull : 0ull)) * c;
}

/* ---- bring-up -----------------------------------------------------------
 * The card is mounted by the REAL vdog_sd qualification path, and the
 * allocation unit is posed BEFORE the boot record is written, so the geometry
 * the pruner reads back is the geometry the fake's BPB actually carries
 * (never a figure the test handed the pruner directly) [Q4]. */
static void pru_up_cfg(vdog_pruner_t *p, vdog_catalog_t *cat,
                       uint32_t sec_per_clus,
                       const vdog_pruner_cfg_t *cfg)
{
    vdog_pruner_cfg_t dflt;

    ffs_reset();
    FFS_sec_per_clus = sec_per_clus;
    seg_up_card_mode(PRU_ROOT_PREFIX); /* ffs_scenario_fat32 + real mount    */
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1/clips"));
    memset(cat, 0, sizeof(*cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(cat, seg_sd(), PRU_ROOT_PREFIX));
    if (cfg == NULL) {
        memset(&dflt, 0, sizeof(dflt));
        dflt.protected_max_bytes = 64ull * 1024ull * 1024ull;
        cfg = &dflt;
    }
    memset(p, 0, sizeof(*p));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_init(p, seg_sd(), cat, cfg));
}

static void pru_up(vdog_pruner_t *p, vdog_catalog_t *cat)
{
    pru_up_cfg(p, cat, 8u, NULL); /* BPB_SecPerClus 8 => c = 4096            */
}

/* The static volume pose (the fake's fs_capacity answers exactly this pair,
 * so the figure the pruner believes is the figure the case wrote). */
static void pru_pose_volume(uint64_t total, uint64_t freeb)
{
    FFS_capacity_model = 0u;
    FFS_capacity_lie = 0u;
    FFS_capacity_fail = 0;
    FFS_capacity_total = 0ull;
    FFS_base_used_bytes = 0ull;
    ffs_set_capacity(total, freeb);
}

/* Poses the card so the pruner's OWN headroom figure comes out `want`.
 * headroom = pool - allocated and allocated = total - free, so
 * free = (total - pool) + want. Stating the pose this way keeps the case
 * honest about which figure it is really pinning: the bar is compared
 * against the POOL, and the bytes the card holds back above the pool are
 * never part of the answer (T-4). */
static void pru_pose_headroom(uint64_t total, uint64_t want)
{
    const uint64_t above = total - pru_expected_pool(total);

    TEST_ASSERT_TRUE_MESSAGE(want <= total - above,
                             "the pose asks for more than the pool holds");
    pru_pose_volume(total, above + want);
}

/* The COMPUTED pose: free is what the card's own live nodes add up to, which
 * is the only shape in which a delete can move the volume figure at all. */
static void pru_model_volume(uint64_t total, uint64_t fs_self_bytes)
{
    FFS_capacity_lie = 0u;
    FFS_capacity_fail = 0;
    FFS_capacity_model = 1u;
    FFS_capacity_total = total;
    FFS_base_used_bytes = fs_self_bytes;
}

/* Builds a canonical storage root of EXACTLY `len` characters ("/aaa.../",
 * trailing '/' included) so the path-fit boundary can be posed at the byte
 * instead of being remembered from a hard-coded string. */
static void pru_root_of_len(char *out, size_t cap, size_t len)
{
    static const char base[] = "/vdog/v1/"; /* the prefix the writer owns   */
    size_t i;

    /* The root has to be a tree the SHIPPED stack can actually hold: the
     * frozen 1.5 writer accepts only "/vdog/v1/" as its record prefix
     * (VDOG_ERR_SEG_CONFIG otherwise) and the sd core refuses a recording
     * open outside it, so the padding lives UNDER that prefix. Elements
     * stay 8 characters (canonical) with one '/' per element, and only the
     * LAST one is shortened, so the pose lands on the boundary BYTE.      */
    TEST_ASSERT_TRUE_MESSAGE(len >= (sizeof(base) - 1u) + 2u && len < cap,
                             "root length pose");
    memcpy(out, base, sizeof(base) - 1u);
    /* Every element stays 8 characters (a canonical name the sd core will
     * accept) with exactly one '/' per element; only the LAST element is
     * shortened, so the builder still lands on the boundary BYTE.         */
    i = sizeof(base) - 1u;
    while (i + 9u < len) { /* a whole "aaaaaaaa/" still fits before the tail  */
        memset(out + i, 'a', 8u);
        out[i + 8u] = '/';
        i += 9u;
    }
    if (i == len - 1u) { /* the tail element would be empty: shorten the
                          * previous one to 7 and give the tail its byte    */
        out[len - 3u] = '/';
        i = len - 2u;
    }
    while (i < len - 1u) {
        out[i++] = 'a';
    }
    out[len - 1u] = '/';
    out[len] = '\0';
    TEST_ASSERT_TRUE_MESSAGE(strstr(out, "//") == NULL &&
                             strstr(out, "..") == NULL,
                             "the posed root must stay canonical");
}

/* Brings the card up in storage-root mode AT `root`. The sd handle owns
 * exactly the record prefix it was mounted with, so a catalog may only
 * open its journal under THAT; seeding the ancestor chain is what the
 * writer would have done on the way to its first clip.                   */
static void pru_up_at_root(vdog_catalog_t *cat, const char *root)
{
    char dir[VDOG_SD_PATH_MAX + 1u];
    size_t i;

    ffs_reset();
    FFS_sec_per_clus = 8u; /* 4 KiB allocation unit, as every pose here uses */
    seg_up_card_mode(PRU_ROOT_PREFIX); /* the writer owns this prefix only  */
    for (i = 1u; root[i] != '\0'; ++i) {
        if (root[i] == '/') {
            memcpy(dir, root, i);
            dir[i] = '\0';
            TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
        }
    }
    memset(cat, 0, sizeof(*cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(cat, seg_sd(), root));
}

/* ---- publishing real clips ----------------------------------------------
 * vdog_publish_clip's own 7-step pipeline produces each clip: handoff (.part
 * files) seeded, then published, so the manifest, the two media files, their
 * sizes and the catalog row agree by construction — the only way a clip can
 * become PROVEN to the pruner (§5.2). */
static void pru_publish(vdog_catalog_t *cat, uint32_t seq, uint64_t order)
{
    vdog_segment_final_t f;
    vdog_publish_job_t job;
    vdog_publish_result_t res;
    unsigned i;

    pub_final_baseline(&f);
    f.capture_order = order;
    for (i = 0u; i < 8u; ++i) {
        const unsigned d = (unsigned)((seq / (1u << (4u * i))) % 16u);

        f.clip_id[40u - i] = (char)((d < 10u) ? ('0' + d) : ('a' + (d - 10u)));
    }
    strcpy(f.clip_dir, PUB_CLIPS_PREFIX);
    strcat(f.clip_dir, f.clip_id);
    pub_seed_handoff(&f, 1);
    memset(&job, 0, sizeof(job));
    job.final = &f;
    job.firmware_version = "0.1.0";
    job.hardware_revision = "xiao-esp32s3-sense-proto-a";
    job.dropped_frames_total = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_publish_clip(seg_sd(), cat, &job,
                                          &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    TEST_ASSERT_EQUAL_UINT32(VDOG_PUB_STEP_ALL, res.steps);
}

/* ---- eval helpers ------------------------------------------------------- */

static void pru_eval_ok(vdog_pruner_t *p, vdog_pruner_status_t *st)
{
    int rc = vdog_pruner_eval(p, st);

    /* A parked pass is a real answer but never a passing case here: the
     * battery's worlds fit inside the default grants. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "eval must complete a pass");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, st->accounting_valid,
                                    "a completed pass is what makes the books");
}

/* Removes one of a published clip's files THROUGH THE DRIVER, so the card's
 * own free-space figure moves the way a real delete moves it. */
static void pru_remove(const char *path)
{
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(seg_sd(), path));
}

static void pru_clip_path(char *out, size_t cap, const char *clip_id,
                          const char *name)
{
    TEST_ASSERT_TRUE(strlen(PUB_CLIPS_PREFIX) + strlen(clip_id) + 1u
                         + strlen(name) + 1u <= cap);
    strcpy(out, PUB_CLIPS_PREFIX);
    strcat(out, clip_id);
    strcat(out, "/");
    strcat(out, name);
}

/* ==========================================================================
 * T-1 — the 85 % pool, table-driven, through the shipped primitive.
 * ========================================================================== */
void test_pru_pool_is_the_frozen_85_percent_floor(void)
{
    static const uint64_t totals[] = {
        1ull, 19ull, 20ull, 21ull, 4095ull, 4096ull, 4097ull,
        PRU_640MIB, (32ull * 1024ull * 1024ull * 1024ull), UINT64_MAX
    };
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    unsigned i;

    pru_up(&p, &cat);
    for (i = 0u; i < sizeof(totals) / sizeof(totals[0]); ++i) {
        pru_pose_volume(totals[i], 0ull); /* nothing free: allocated = total  */
        pru_eval_ok(&p, &st);
        ASSERT_U64_M(pru_expected_pool(totals[i]),
                     st.pool_bytes,
                     "pool must be floor(total * 0.85)");
        ASSERT_U64_M(totals[i], st.allocated_bytes,
                     "allocated is total - free");
        ASSERT_U64_M(0ull, st.headroom_bytes,
                     "a full pool has no headroom");
    }

    /* total == 0 is a capacity LIE the core refuses before the pruner sees a
     * figure (§4.5): refused, NOT a card fault: the card still answers. */
    pru_pose_volume(0ull, 0ull);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_RANGE, vdog_pruner_eval(&p, &st));
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    TEST_ASSERT_NOT_EQUAL((int)VDOG_PRUNER_FAULT, (int)st.state);
}

/* ==========================================================================
 * T-2 — the two-bundle bar, built from frozen bounds only, at four units.
 * ========================================================================== */
void test_pru_need_is_two_full_bundles_at_the_cards_own_unit(void)
{
    static const uint32_t units[] = { 1u, 512u, 4096u, 65536u };
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    unsigned i;

    /* The compile-time claim, run-time twin: two payloads ALONE are 512 MiB,
     * so the bar must sit ABOVE that or it is the old insufficient one. */
    TEST_ASSERT_TRUE_MESSAGE(2ull * PRU_BUNDLE_4KIB
                             > (512ull * 1024ull * 1024ull),
                             "the bar must exceed two maximum payloads");
    /* no allocation unit means no bundle: the caller refuses (§4.2).        */
    ASSERT_U64(0ull, vdog_pruner_bundle_max_bytes(0u));

    /* The pure face at four units — including the c == 1 input the plan
     * allows ONLY here [L1] — every §4.2 term present, each one re-summed
     * here from the frozen constants. Drop a term from the shipped bundle
     * (or swap round_up for a truncate) and its own unit reddens.          */
    for (i = 0u; i < 4u; ++i) {
        const uint64_t c = (uint64_t)units[i];
        const uint64_t want = pru_rounded(PRU_T_PAYLOAD, c)
                            + pru_rounded(PRU_T_INDEX, c)
                            + pru_rounded(PRU_T_MANIFEST, c)
                            + pru_rounded(PRU_T_ACTIVE, c)
                            + pru_rounded(PRU_T_ROWS, c)
                            + c                    /* the clip DIRECTORY      */
                            + (uint64_t)PRU_MARGIN;

        ASSERT_U64_M(want,
                     vdog_pruner_bundle_max_bytes(units[i]),
                     "need_bytes is TWO full bundles");
    }

    /* The mounted figure is the CARD's: on the fake's 4 KiB unit this is the
     * production bar §8's poses are measured against, never a rounded 512 MiB,
     * and the 640 MiB card is short of it by the pinned margin.             */
    pru_up(&p, &cat);
    pru_pose_volume(PRU_640MIB, 0ull);
    pru_eval_ok(&p, &st);
    ASSERT_U64(PRU_BUNDLE_4KIB,
               vdog_pruner_bundle_max_bytes(4096u));
    ASSERT_U64(PRU_NEED_4KIB, st.need_bytes);
    ASSERT_U64_M(2ull * PRU_BUNDLE_4KIB, st.need_bytes,
                 "need_bytes is two bundles of unit");
    ASSERT_U64_M(pru_expected_pool(PRU_640MIB),
                 st.pool_bytes, "the 640 MiB pool");
    ASSERT_U64_M(27688960ull, st.pool_bytes - st.need_bytes,
                 "the slack 1.8B rotation respects");

    /* And it MOVES with the card: a 512-byte allocation unit is a different
     * bar, read off the boot record, never assumed [Q4]. */
    pru_up_cfg(&p, &cat, 1u, NULL); /* BPB_SecPerClus 1 => c = 512           */
    pru_pose_volume(PRU_640MIB, 0ull);
    pru_eval_ok(&p, &st);
    TEST_ASSERT_NOT_EQUAL(PRU_NEED_4KIB, st.need_bytes);
    ASSERT_U64_M(
        2ull * vdog_pruner_bundle_max_bytes(512u), st.need_bytes,
        "the bar follows the card's own allocation unit");
    /* DISCLOSED, not asserted: the pruner's own pru_unit_is_legal() refusal
     * is unreachable through a mounted card — vdog_sd's BPB classifier
     * already refuses a non-power-of-two or out-of-range BPB_SecPerClus
     * before qualification, which its own battery pins. The pruner's gate is
     * the second check, so a caller can never hand it a 1,536-byte unit.   */
}

/* ==========================================================================
 * T-3 — admission is headroom >= need, at the edge, and only that.
 * ========================================================================== */
void test_pru_admission_is_headroom_against_the_two_bundles(void)
{
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint8_t admit = 7u;
    uint64_t pool;

    pru_up(&p, &cat);
    pru_pose_volume(PRU_640MIB, 0ull);
    pru_eval_ok(&p, &st);
    pool = st.pool_bytes; /* floor(640 MiB*0.85): the usable range only       */
    ASSERT_U64(pru_expected_pool(PRU_640MIB), pool);

    /* one byte short of the bar: NO, and the pruner knows it is short. */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_admit_segment(&p, &admit));
    TEST_ASSERT_EQUAL_UINT8(0u, admit);
    pru_eval_ok(&p, &st);
    ASSERT_U64(PRU_NEED_4KIB - 1ull, st.headroom_bytes);
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_PRUNING, (int)st.state);

    /* EXACTLY the bar: admitted, margin zero (firmware.md §5 has no slack). */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    admit = 7u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_admit_segment(&p, &admit));
    TEST_ASSERT_EQUAL_UINT8(1u, admit);
    pru_eval_ok(&p, &st);
    ASSERT_U64(PRU_NEED_4KIB, st.headroom_bytes);
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_IDLE, (int)st.state);

    /* one byte above: still yes. */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB + 1ull);
    admit = 7u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_admit_segment(&p, &admit));
    TEST_ASSERT_EQUAL_UINT8(1u, admit);

    /* A pruner that cannot answer the volume question FAILS CLOSED: the
     * caller may not start a segment on an assumption [H5]. */
    FFS_capacity_fail = VDOG_SD_DRV_NO_CARD;
    admit = 7u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_CARD,
                          vdog_pruner_admit_segment(&p, &admit));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, admit,
                                    "no answer must never mean admit");
}

/* ==========================================================================
 * T-4 — the 15 % above the pool is not usable space, ever.
 * ========================================================================== */
void test_pru_the_margin_above_the_pool_is_never_usable(void)
{
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint8_t admit = 7u;
    const uint64_t total = 800ull * 1024ull * 1024ull;
    uint64_t pool;
    uint64_t declared_margin;

    pru_up(&p, &cat);
    pru_pose_volume(total, 0ull);
    pru_eval_ok(&p, &st);
    pool = st.pool_bytes;
    declared_margin = total - pool; /* the 15 % the card holds back           */

    /* Pose: the pool is completely full and the ONLY free bytes on the card
     * are that declared margin. A pruner that measured against total would
     * find room here; this one must not. */
    TEST_ASSERT_TRUE(declared_margin > 0ull);
    pru_pose_volume(total, declared_margin);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_admit_segment(&p, &admit));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, admit,
                                    "the declared margin is not usable space");
    pru_eval_ok(&p, &st);
    ASSERT_U64(0ull, st.headroom_bytes);
    /* The applied ceiling is min(hard ceiling, configured, pool - need).
     * Here the CONFIG binds, and the pruner says so with the number it
     * applied rather than the one it was handed [B2]. */
    ASSERT_U64_M(64ull * 1024ull * 1024ull,
                 st.applied_protected_limit_bytes,
                 "the configured ceiling binds");

    /* A config bigger than what the card has left after need_bytes cannot
     * out-run the card: that residual is ALL a pin may ever use [B2]. */
    pru_pose_volume(PRU_640MIB, 0ull);
    pru_eval_ok(&p, &st);
    ASSERT_U64_M(
        pru_expected_pool(PRU_640MIB) - PRU_NEED_4KIB,
        st.applied_protected_limit_bytes, "pool - need caps the ceiling");
    TEST_ASSERT_TRUE(st.applied_protected_limit_bytes <
                     64ull * 1024ull * 1024ull);

    /* And a card whose whole pool sits BELOW the two-bundle bar can admit no
     * pin at all: the limit is zero, not a negative number and not the
     * configured figure the caller asked for. */
    pru_pose_volume(4ull * 1024ull * 1024ull, 0ull);
    pru_eval_ok(&p, &st);
    TEST_ASSERT_TRUE(pru_expected_pool(4ull * 1024ull * 1024ull) <
                     PRU_NEED_4KIB);
    ASSERT_U64_M(0ull, st.applied_protected_limit_bytes,
                 "no room above the bar: no pin at all");
    ASSERT_U64(0ull, st.headroom_bytes);
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_overrun);
    (void)pool;
}

/* ==========================================================================
 * T-13 — one capacity read per question; the walk only when it is owed.
 * ========================================================================== */
void test_pru_the_volume_is_always_reread_and_the_walk_only_when_owed(void)
{
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    unsigned opens;
    unsigned caps;

    pru_up(&p, &cat);
    pru_publish(&cat, 0u, 11ull);
    pru_pose_volume(PRU_640MIB, PRU_640MIB / 2ull);

    pru_eval_ok(&p, &st);
    opens = ffs_call_count(FFS_OP_OPEN);
    caps = FFS_capacity_calls;

    /* The SAME question three more times: the volume is asked every time
     * (a cached free-space figure is how a pruner evicts against bytes that
     * are no longer free), and the journal is opened ZERO extra times. */
    (void)vdog_pruner_eval(&p, &st);
    (void)vdog_pruner_eval(&p, &st);
    (void)vdog_pruner_eval(&p, &st);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, ffs_call_count(FFS_OP_OPEN),
                                   "a complete pass re-walks nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(caps + 3u, FFS_capacity_calls,
                                   "every eval reads the volume exactly once");

    /* A new clip on the card must not be believed until a pass runs: the
     * writer's own lifecycle call is what busts the pass. */
    pru_publish(&cat, 1u, 12ull);
    opens = ffs_call_count(FFS_OP_OPEN); /* the world as the pass last saw it */
    (void)vdog_pruner_eval(&p, &st);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, ffs_call_count(FFS_OP_OPEN),
                                   "an un-invalidated pass does not re-walk");
    ASSERT_U64_M(PRU_CLIP_PRICE, st.rolling_bytes,
                 "the second clip is NOT yet believed");
    vdog_pruner_set_active(&p, "39dba04fcee20cb62d55bb235c3392ec-00000000",
                           1ull);
    pru_eval_ok(&p, &st);
    TEST_ASSERT_TRUE_MESSAGE(ffs_call_count(FFS_OP_OPEN) > opens,
                             "invalidating facts must re-walk the journal");
    ASSERT_U64(2ull * PRU_CLIP_PRICE, st.rolling_bytes);
}

/* ==========================================================================
 * T-15 — a card that claims more free than it has bytes is refused, and the
 * refusal is not remembered as a figure.
 * ========================================================================== */
void test_pru_a_capacity_lie_is_refused_and_never_believed(void)
{
    vdog_sd_capacity_t cap;
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint64_t honest_total;

    pru_up(&p, &cat);
    pru_pose_volume(PRU_640MIB, PRU_640MIB / 2ull);
    pru_eval_ok(&p, &st);
    honest_total = st.total_bytes;

    FFS_capacity_lie = 1u; /* free := total + 1 */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_RANGE, vdog_pruner_eval(&p, &st));
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    TEST_ASSERT_NOT_EQUAL((int)VDOG_PRUNER_FAULT, (int)st.state);
    ASSERT_U64(honest_total, st.total_bytes);

    /* and it stays refused: a refused pair is never cached. */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_RANGE, vdog_pruner_eval(&p, &st));
    ASSERT_U64(honest_total, st.total_bytes);

    /* the sd snapshot itself must be exactly what the honest read left: the
     * core refuses a lie BEFORE writing it (plan §6.1). */
    FFS_capacity_lie = 0u;
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(seg_sd(), &cap));
    ASSERT_U64(honest_total, cap.total_bytes);
}

/* ==========================================================================
 * T-14 — a driver that refuses the re-read faults the accounting: never a
 * remembered figure, and never an autoformat-shaped retry.
 * ========================================================================== */
void test_pru_a_driver_refusal_faults_the_pass_and_stays_faulted(void)
{
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint64_t honest_pool;

    pru_up(&p, &cat);
    pru_pose_volume(PRU_640MIB, PRU_640MIB / 2ull);
    pru_eval_ok(&p, &st);
    honest_pool = st.pool_bytes;

    FFS_capacity_fail = VDOG_SD_DRV_NO_CARD;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_CARD, vdog_pruner_eval(&p, &st));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)VDOG_PRUNER_FAULT, (int)st.state,
                                  "a card that went is a FAULT, not a zero");
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    ASSERT_U64_M(honest_pool, st.pool_bytes,
                 "the last honest figure is REPORTED");

    /* terminal until the card is re-established: a FAULT never silently
     * resumes (§5.7's never-autoformat rule). */
    FFS_capacity_fail = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE, vdog_pruner_eval(&p, &st));
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_FAULT, (int)st.state);
}

/* ==========================================================================
 * T-7/T-8 — a clip prices something only while the card agrees with the row.
 * ========================================================================== */
void test_pru_only_a_row_the_card_agrees_to_prices_anything(void)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    ffs_node_t *n;

    static const char *id3 = "39dba04fcee20cb62d55bb235c3392ec-00000003";
    static const char *id4 = "39dba04fcee20cb62d55bb235c3392ec-00000004";

    pru_up(&p, &cat);
    pru_publish(&cat, 3u, 21ull);
    pru_pose_volume(PRU_640MIB, PRU_640MIB - (128ull * 1024ull));
    pru_eval_ok(&p, &st);
    ASSERT_U64_M(PRU_CLIP_PRICE, st.rolling_bytes,
                 "a proven clip is priced, dir included");
    ASSERT_U64(0ull, st.dead_rows);
    TEST_ASSERT_EQUAL_UINT8(0u, st.compaction_needed);
    ASSERT_U64(0ull, st.retained_duration_s); /* 0.266 s => 0 s */

    /* The row still claims the clip; the CARD no longer agrees (the payload
     * the manifest and the row both name is gone). It prices NOTHING and is
     * counted, so a later healthy rotation knows to compact [B3]. */
    pru_clip_path(path, sizeof(path), id3, "video.mjpg");
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    pru_remove(path);
    /* A completed pass keeps its figures until something invalidates it
     * (T-13's rule), so bust it the way the boot does and ask again.       */
    vdog_pruner_set_active(&p, id3, 1ull);
    pru_eval_ok(&p, &st);
    ASSERT_U64(0ull, st.rolling_bytes);
    ASSERT_U64(0ull, st.rolling_bytes);
    ASSERT_U64_M(1ull, st.dead_rows,
                 "a row the card denies is counted");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, st.compaction_needed,
                                    "dead rows say: rotate the journal");

    /* Denial by SIZE, not by absence. A second clip is published intact and
     * priced; then its payload grows ONE byte past what the row and the
     * manifest both declare. The row is still on the journal and still
     * claims the clip — the card simply no longer agrees, and a claim is not
     * a measurement. It prices nothing and joins the dead rows.            */
    pru_publish(&cat, 4u, 22ull);
    /* A completed pass keeps its figures until something invalidates them,
     * so ask the way the boot does: a new generation for no active clip.  */
    vdog_pruner_set_active(&p, NULL, 2ull);
    pru_eval_ok(&p, &st);
    ASSERT_U64_M(PRU_CLIP_PRICE, st.rolling_bytes,
                 "the intact clip is priced like the first");
    ASSERT_U64_M(1ull, st.dead_rows, "and it is still the only dead row");
    pru_clip_path(path, sizeof(path), id4, "video.mjpg");
    n = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(n, "the published payload is on the card");
    n->size += 1u; /* one byte past the declared payload_bytes             */
    vdog_pruner_set_active(&p, NULL, 3ull); /* and ask again, freshly        */
    pru_eval_ok(&p, &st);
    ASSERT_U64_M(0ull, st.rolling_bytes,
                 "a payload the card denies prices nothing");
    ASSERT_U64_M(2ull, st.dead_rows,
                 "and it is counted as a row the card denied");
}

/* ==========================================================================
 * §4.3 [H3] — a live active.json above a finalized clip is priced too, so a
 * later eviction must be allowed TWO bundles before it may touch that clip
 * (the M1 horn: the 1.6 non-fatal step 7 left the record behind).
 * ========================================================================== */
void test_pru_a_stray_active_record_is_priced_too(void)
{
    static const char *id0 = "39dba04fcee20cb62d55bb235c3392ec-00000000";
    static uint8_t junk[64];
    char path[VDOG_SD_PATH_MAX + 1u];
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    unsigned i;

    for (i = 0u; i < sizeof(junk); ++i) {
        junk[i] = (uint8_t)(i * 5u + 2u);
    }
    pru_up(&p, &cat);
    pru_publish(&cat, 0u, 31ull);
    pru_pose_volume(PRU_640MIB, PRU_640MIB - (128ull * 1024ull));
    pru_eval_ok(&p, &st);
    ASSERT_U64(PRU_CLIP_PRICE, st.rolling_bytes);

    pru_clip_path(path, sizeof(path), id0, "active.json");
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_file(path, junk, sizeof(junk)));
    vdog_pruner_set_active(&p, NULL, 9ull); /* no writer clip: pure card      */
    pru_eval_ok(&p, &st);
    ASSERT_U64_M(PRU_CLIP_PRICE + 4096ull,
                 st.rolling_bytes,
                 "the leftover record costs a cluster");
}

/* ==========================================================================
 * T-5 — a rollback is priced against FREE, not against the volume size: a
 * delete moves the volume figure, and the books follow the card.
 * ========================================================================== */
void test_pru_a_rollback_is_priced_against_free_not_total(void)
{
    static const char *id1 = "39dba04fcee20cb62d55bb235c3392ec-00000001";
    char path[VDOG_SD_PATH_MAX + 1u];
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint64_t free_before;
    uint64_t rolling_before;
    uint64_t total;

    pru_up(&p, &cat);
    pru_publish(&cat, 0u, 41ull);
    pru_publish(&cat, 1u, 42ull);
    /* The card COMPUTES free from what its nodes hold, so a real delete
     * genuinely gives clusters back (a static fake cannot show this).      */
    pru_model_volume(PRU_640MIB, 32ull * 1024ull);
    pru_eval_ok(&p, &st);
    total = st.total_bytes;
    free_before = st.free_bytes;
    rolling_before = st.rolling_bytes;
    ASSERT_U64(2ull * PRU_CLIP_PRICE, rolling_before);
    TEST_ASSERT_TRUE_MESSAGE(free_before < total, "the card is not empty");

    pru_clip_path(path, sizeof(path), id1, "video.mjpg");
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    pru_remove(path); /* the card gives one cluster back                     */

    /* the totals move with the volume alone: no re-walk needed         */
    pru_eval_ok(&p, &st);
    ASSERT_U64(total, st.total_bytes);
    ASSERT_U64_M(free_before + 4096ull, st.free_bytes,
                 "free is the card's figure, not a total");
    ASSERT_U64_M(total - st.free_bytes,
                 st.allocated_bytes,
                 "allocated is total - free");

    /* and once the pass is re-run, the bucket the clip lived in shrinks by
     * exactly the same cluster, never a remembered figure.             */
    vdog_pruner_set_active(&p, NULL, 3ull);
    pru_eval_ok(&p, &st);
    /* Removing the payload leaves that row unproven, so the WHOLE clip
     * leaves the bucket — the books follow the card, never a remembered
     * figure [T-5]. */
    ASSERT_U64_M(rolling_before - PRU_CLIP_PRICE,
                 st.rolling_bytes,
                 "the books follow the card [T-5]");
    ASSERT_U64(1ull, st.dead_rows);
}

/* ==========================================================================
 * §4.3 [H3] — an over-committed book is NAMED and refused, never clamped.
 * ========================================================================== */
void test_pru_an_over_committed_book_is_named_not_clamped(void)
{
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;

    pru_up(&p, &cat);
    pru_publish(&cat, 4u, 51ull);
    pru_publish(&cat, 5u, 52ull);

    /* The lie: the card claims the whole volume is free while two proven
     * clips are sitting on it. The books would put named bytes above the
     * card's own figure — that is a refusal, not a clamp to zero.          */
    pru_pose_volume(PRU_640MIB, PRU_640MIB);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_RANGE, vdog_pruner_eval(&p, &st));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, st.accounting_overrun,
                                    "the over-commit is reported, not hidden");
    ASSERT_U64(2ull * PRU_CLIP_PRICE, st.rolling_bytes);
    TEST_ASSERT_NOT_EQUAL((int)VDOG_PRUNER_FAULT, (int)st.state);

    /* The honest pair one cluster-pair above the books: accepted, and the
     * residual is what the identity says it is.                            */
    pru_pose_volume(PRU_640MIB, PRU_640MIB - (64ull * 1024ull));
    pru_eval_ok(&p, &st);
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_overrun);
    ASSERT_U64(2ull * PRU_CLIP_PRICE, st.rolling_bytes);
    ASSERT_U64((64ull * 1024ull) - (2ull * PRU_CLIP_PRICE),
               st.overhead_bytes);
}

/* ==========================================================================
 * §5.2 / §6.3 — a grant that runs out PARKS the pass, and the resumed pass
 * prices each clip exactly once.
 * ========================================================================== */
void test_pru_a_grant_parks_and_the_resumed_pass_prices_once(void)
{
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_cfg_t cfg;
    uint64_t prev_offset = 0ull;
    int rc = VDOG_ERR_PRUNER_BUDGET;
    int i;

    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;
    /* one journal line per call: the pass is sure to park            */
    cfg.scan_lines_budget = 1u;
    pru_up_cfg(&p, &cat, 8u, &cfg);
    pru_publish(&cat, 0u, 61ull);
    pru_publish(&cat, 1u, 62ull);
    pru_publish(&cat, 2u, 63ull);
    pru_pose_volume(PRU_640MIB, PRU_640MIB - (128ull * 1024ull));

    for (i = 0; i < 40; ++i) {
        rc = vdog_pruner_eval(&p, &st);
        if (rc == VDOG_OK) {
            break;
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                     "a parked pass reports progress");
        TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
        TEST_ASSERT_TRUE_MESSAGE(st.scan_offset >= prev_offset ||
                                 st.scan_offset == 0ull,
                                 "the parked offset only ever moves forward");
        prev_offset = st.scan_offset;
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the pass must finish");
    TEST_ASSERT_EQUAL_UINT8(1u, st.accounting_valid);
    ASSERT_U64_M(3ull * PRU_CLIP_PRICE, st.rolling_bytes,
                 "a resumed pass prices each clip ONCE");
    /* one clip row per published clip here: the reserve row is the writer's
     * begin() act, which the cutover battery pins separately.               */
    TEST_ASSERT_TRUE(st.scanned_lines >= 3u);
    /* a closed pass leaves no parked offset behind                     */
    ASSERT_U64(0ull, st.scan_offset);
}

/* ==========================================================================
 * §6.3 — the register is the oldest K, and the writer's clip is never in it.
 * ========================================================================== */
void test_pru_the_register_is_the_oldest_k_and_the_active_never(void)
{
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint32_t i;

    pru_up(&p, &cat);
    for (i = 0u; i < 10u; ++i) {
        pru_publish(&cat, i, (uint64_t)(100u + i));
    }
    pru_pose_volume(PRU_640MIB, (PRU_640MIB / 2ull));
    pru_eval_ok(&p, &st);

    /* K of them, the OLDEST K by (capture_order, clip_id), each priced.    */
    TEST_ASSERT_EQUAL_UINT(8u, p.register_live);
    ASSERT_U64(10ull * PRU_CLIP_PRICE, st.rolling_bytes);
    for (i = 0u; i < 8u; ++i) {
        char want[VDOG_SEG_ID_CHARS + 1u];

        (void)snprintf(want, sizeof(want),
                       "39dba04fcee20cb62d55bb235c3392ec-%08lx",
                       (unsigned long)i);
        TEST_ASSERT_EQUAL_STRING_MESSAGE(want, p.candidates[i].clip_id,
                                         "the oldest-K, in ascending order");
        ASSERT_U64((uint64_t)(100u + i),
                   p.candidates[i].capture_order);
        ASSERT_U64(PRU_CLIP_PRICE, p.candidates[i].alloc_bytes);
        TEST_ASSERT_EQUAL_UINT8(1u, p.candidates[i].used);
    }

    /* The writer names its in-progress clip: it stays PRICED and leaves the
     * register, and the next-oldest takes its place (§5.3 source 1).       */
    vdog_pruner_set_active(&p, "39dba04fcee20cb62d55bb235c3392ec-00000000",
                           1ull);
    pru_eval_ok(&p, &st);
    TEST_ASSERT_EQUAL_UINT(8u, p.register_live);
    ASSERT_U64(10ull * PRU_CLIP_PRICE, st.rolling_bytes);
    for (i = 0u; i < 8u; ++i) {
        TEST_ASSERT_NOT_EQUAL(0, strcmp(p.candidates[i].clip_id,
                          "39dba04fcee20cb62d55bb235c3392ec-00000000"));
        TEST_ASSERT_EQUAL_UINT8(1u, p.candidates[i].used);
    }
    TEST_ASSERT_EQUAL_STRING("39dba04fcee20cb62d55bb235c3392ec-00000001",
                             p.candidates[0].clip_id);
    TEST_ASSERT_EQUAL_STRING("39dba04fcee20cb62d55bb235c3392ec-00000008",
                             p.candidates[7].clip_id);

    /* Clearing it lets the walk rebuild from the journal, so the writer's
     * clip is eligible again: a pass that has not seen the card keeps no old
     * answer. */
    vdog_pruner_set_active(&p, NULL, 2ull);
    pru_eval_ok(&p, &st);
    TEST_ASSERT_EQUAL_UINT(8u, p.register_live);
    TEST_ASSERT_EQUAL_STRING("39dba04fcee20cb62d55bb235c3392ec-00000000",
                             p.candidates[0].clip_id);

    /* The same id at the same generation is a no-op, and naming a different
     * clip moves the exemption to that one. */
    vdog_pruner_set_active(&p, "39dba04fcee20cb62d55bb235c3392ec-00000001",
                           5ull);
    vdog_pruner_set_active(&p, "39dba04fcee20cb62d55bb235c3392ec-00000001",
                           5ull);
    pru_eval_ok(&p, &st);
    TEST_ASSERT_EQUAL_UINT(8u, p.register_live);
    TEST_ASSERT_EQUAL_STRING("39dba04fcee20cb62d55bb235c3392ec-00000000",
                             p.candidates[0].clip_id);
    for (i = 0u; i < 8u; ++i) {
        TEST_ASSERT_NOT_EQUAL(0, strcmp(p.candidates[i].clip_id,
                          "39dba04fcee20cb62d55bb235c3392ec-00000001"));
    }
}

/* ==========================================================================
 * §5.6 / §6.4 — WP-1 ships no eviction door: with no protection walk ever
 * run, nothing is evictable, and the writer is denied, never waved through.
 * ========================================================================== */
void test_pru_no_protection_walk_has_run_so_nothing_is_evictable(void)
{
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;

    pru_up(&p, &cat);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    /* short of the bar by one byte: the pressure state, candidates waiting  */
    pru_pose_volume(PRU_640MIB,
                    pru_expected_pool(PRU_640MIB) - PRU_NEED_4KIB - 1ull);
    pru_eval_ok(&p, &st);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, st.protection_walk_complete,
                                    "WP-1 has no pin walk: nothing evictable");
    TEST_ASSERT_EQUAL_UINT(2u, p.register_live); /* priced, but unremovable  */
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_PRUNING, (int)st.state);
    /* and the writer's own door is shut: pressure never means "write" [B1] */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_PRESSURE,
                          vdog_pruner_headroom_cb(&p));
}

/* ==========================================================================
 * §4.6 / §5.7 — FULL is the verdict that pruning CANNOT help. A pruner
 * that never asked the eligibility question has no right to it: the honest
 * answer is "pruning is owed" (PRUNING) and the writer is refused either
 * way. The FULL/fault half is a WP-3 case, because WP-1 can reach no
 * completed protection walk — an empty register here means "never asked",
 * never "nothing may go".
 * ========================================================================== */
void test_pru_short_without_a_walk_never_claims_full(void)
{
    vdog_pruner_t p;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;

    /* (a) the card holds ONE clip and it is the writer's own: the register
     * is empty, but no walk ever answered what may go.                    */
    pru_up(&p, &cat);
    pru_publish(&cat, 0u, 81ull);
    vdog_pruner_set_active(&p, "39dba04fcee20cb62d55bb235c3392ec-00000000",
                           1ull); /* the only clip is the writer's          */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull); /* one byte short  */
    pru_eval_ok(&p, &st);
    TEST_ASSERT_EQUAL_UINT(0u, p.register_live);
    TEST_ASSERT_EQUAL_UINT8(0u, st.protection_walk_complete);
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)VDOG_PRUNER_PRUNING, (int)st.state,
                                  "an unasked question is not a NO");
    TEST_ASSERT_NULL(st.fault_code);
    /* pressure never means "write", whatever the state says [B1].         */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_PRESSURE,
                          vdog_pruner_headroom_cb(&p));

    /* (b) an EMPTY card short of the bar answers the same way.             */
    pru_up(&p, &cat);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(&p, &st);
    TEST_ASSERT_EQUAL_UINT(0u, p.register_live);
    TEST_ASSERT_EQUAL_UINT8(0u, st.protection_walk_complete);
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_PRUNING, (int)st.state);
    TEST_ASSERT_NULL(st.fault_code);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_PRESSURE,
                          vdog_pruner_headroom_cb(&p));

    /* (c) a card with room has no fault to name at all.                    */
    pru_pose_volume(PRU_640MIB, PRU_640MIB - (1ull * 1024ull * 1024ull));
    pru_eval_ok(&p, &st);
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_IDLE, (int)st.state);
    TEST_ASSERT_NULL(st.fault_code);
}

/* ==========================================================================
 * §7.1 [L1] — init refuses what it cannot honour; a struct that was never
 * initialised is refused rather than trusted.
 * ========================================================================== */
void test_pru_init_refuses_what_it_cannot_honour(void)
{
    char root[VDOG_SD_PATH_MAX + 1u];
    size_t deepest;
    vdog_pruner_t p;
    vdog_pruner_cfg_t cfg;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint8_t admit = 7u;

    /* The declared ceiling the plan signs for (§7.1: O(1) RAM, pinned once
     * here so a later field cannot grow the instance unnoticed).           */
    TEST_ASSERT_TRUE_MESSAGE(sizeof(vdog_pruner_t) <= 4096u,
                             "the instance must fit its 4 KiB ceiling");

    pru_up(&p, &cat); /* the good world: init already passed once            */
    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;

    /* an instance the caller never initialised is not ours to trust        */
    memset(&p, 0, sizeof(p));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_pruner_eval(&p, &st));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_admit_segment(&p, &admit));
    TEST_ASSERT_EQUAL_UINT8(0u, admit);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE, vdog_pruner_headroom_cb(&p));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(NULL, seg_sd(), &cat, &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(&p, NULL, &cat, &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(&p, seg_sd(), NULL, &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(&p, seg_sd(), &cat, NULL));

    /* A config this module cannot honour is refused at init, not discovered
     * mid-pass [L1]. */
    cfg.max_deletions = 65u; /* the accepted ceiling is 64                   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(&p, seg_sd(), &cat, &cfg));
    cfg.max_deletions = 0u;
    cfg.default_lease_s = VDOG_PRUNER_LEASE_MAX_S + 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(&p, seg_sd(), &cat, &cfg));
    cfg.default_lease_s = 0u;
    cfg.max_clip_leases = VDOG_PRUNER_LEASE_SLOTS + 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(&p, seg_sd(), &cat, &cfg));
    cfg.max_clip_leases = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_init(&p, seg_sd(), &cat, &cfg));

    /* [L1] The deepest names this module derives are its own durable
     * records: <root>protection/events/<uuid>.json.tmp and
     * <root>tombstones/<uuid>-<8hex>.json.tmp. The BINDING limit is the
     * LONGER of the two, so the boundary is DERIVED from both tails as the
     * shipped probes spell them (mirroring the spelling is deliberate:
     * WP-3's writers emit exactly these, and a drift reddens the
     * accepted-side leg) and pinned from BOTH sides — the deepest root that
     * still fits is accepted, one byte past it is refused. A refusal here
     * at init is the whole point: the alternative is discovering it while a
     * tombstone is being written under pressure.                            */
    static const char ev_tail[] = "protection/events/"
        "01234567-89ab-cdef-0123-456789abcdef.json.tmp";
    static const char tb_tail[] = "tombstones/"
        "01234567-89ab-cdef-0123-456789abcdef-01234567.json.tmp";
    const size_t ev_len = (sizeof(ev_tail) - 1u);
    const size_t tb_len = (sizeof(tb_tail) - 1u);

    TEST_ASSERT_EQUAL_UINT((unsigned)VDOG_PRUNER_EVENT_ID_CHARS + 27u,
                           (unsigned)ev_len); /* 18 + 36 + 9                  */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        65u, (unsigned)tb_len,
        "11 + 36 + 1 + 8 + 9 as the probe spells it");
    TEST_ASSERT_TRUE_MESSAGE(tb_len > ev_len,
                             "the tombstone name is the binding one");
    deepest = (size_t)VDOG_SD_PATH_MAX + 1u
            - (tb_len > ev_len ? tb_len : ev_len) - 1u;

    /* Leg 1: the deepest root whose event record STILL fits is accepted —
     * and the length is pinned so the pose cannot drift with the header.  */
    pru_root_of_len(root, sizeof(root), deepest);
    TEST_ASSERT_EQUAL_UINT((unsigned)deepest, (unsigned)strlen(root));
    pru_up_at_root(&cat, root);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_pruner_init(&p, seg_sd(), &cat, &cfg));

    /* Leg 2: ONE byte past that boundary. The event record this module
     * writes would not fit, and init is where that must surface [L1].     */
    pru_root_of_len(root, sizeof(root), deepest + 1u);
    TEST_ASSERT_EQUAL_UINT((unsigned)(deepest + 1u), (unsigned)strlen(root));
    pru_up_at_root(&cat, root);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(&p, seg_sd(), &cat, &cfg));
}

/* ---- C++ consumption smoke (cpp_smoke_pruner.cpp) ----------------------
 * The Stage 2 status route is C++; this is the case that keeps the header
 * consumable from it, exactly as 1.5/1.6/1.7 each carry their own.        */
extern int vdog_pruner_cpp_smoke(void);

void test_pru_cpp_smoke(void)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, vdog_pruner_cpp_smoke(),
                                  "the pruner header must stay C++ safe");
}
