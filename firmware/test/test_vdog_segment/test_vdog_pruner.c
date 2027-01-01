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
#include "vdog_hash.h"
#include "vdog_pruner.h"
#include "vdog_pub_fixture.h"
#include "vdog_salvage.h"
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
/* [R8-#3] Storage the module may still be pointing at. This module keeps ONE
 * live authority and it keeps it as a POINTER: a case that initialises an
 * instance and never retires it has taken the module's only seat, so the next
 * case cannot get one - not because anything is wrong with the card, but
 * because `A` from three cases ago is still the pruner. The module cannot
 * clean that up, and it must not try: the pointer it holds may name storage
 * whose lifetime already ended, and no word inside expired memory can say
 * "expired" [R7-#3]. So the SUITE owns the half of the caller's lifetime
 * contract it broke - and the honest way to own it is never to hand the module
 * a pointer that can die under it. Round 7 gave the instances back at
 * tearDown() through saved pointers into case STACK frames, which are gone by
 * then: the release door was reading storage whose lifetime had ended, and its
 * answer was thrown away. Now every instance this file hands to
 * vdog_pruner_init() comes from this pool, which outlives the module's word
 * about it, and the back-pass CHECKS the answer, because a seat left published
 * is a case that ended on a promise nobody has to keep.                    */
/* [R7-#2][R8-#3] Every instance this file hands to vdog_pruner_init() is
 * storage the funnel can still read after the case that borrowed it died
 * at an assert: the module PUBLISHES the pointer it is given, so a
 * stack instance was a seat nobody could give back. Three seats for the
 * poses (the widest borrows three) and one at the end reserved for the
 * reader thread's instance - a thread has no caller stack the module may
 * be pointed at, so its address has to outlive every case.
 *
 * [M6] The embedded environment is a COMPILE-AND-LINK gate: the app is
 * built, linked and never run (all thirteen suites answer SKIPPED), and
 * dram0_0_seg has no room for four instances - sizeof(vdog_pruner_t) is
 * ~3.5 KiB and the app already links within a few hundred bytes of the
 * region. A build that never calls pru_slot() needs no seat at all, so
 * the ESP side carries one; the host build, where the poses really run,
 * keeps the pool. This is the same two-tier storage rule the salvage and
 * catalog suites already ship for their scratch buffers.
 */
#ifdef ESP_PLATFORM
#define PRU_SLOTS 1u
#define PRU_CASE_SLOTS 1u
#else
#define PRU_SLOTS 4u
#define PRU_CASE_SLOTS 3u
#endif /* ESP_PLATFORM */
#ifndef ESP_PLATFORM
static vdog_pruner_t s_pru_store[PRU_SLOTS];
#else
/* [M6] The embedded environment is a COMPILE-AND-LINK gate: it builds
 * and links this file and never runs a case - all thirteen suites answer
 * SKIPPED - and dram0_0_seg has no room even for ONE instance:
 * sizeof(vdog_pruner_t) is 3,496 B and the test app links with about
 * 150 B to spare. A pose that is never executed needs no storage, so on
 * that target the seat the suite hands out is the null pointer: every
 * expression below still compiles and links (the code paths are
 * identical), and what the gate measures is exactly that. The host
 * build, where the poses really run, carries the real pool - including
 * the two named poses above, which alias it here.                      */
#define s_pru_store ((vdog_pruner_t *)0)
#endif /* ESP_PLATFORM */
static unsigned s_pru_store_used; /* borrowed by cases; the last slot is
                                   * the reader thread's [R7-#2]        */

/* The two poses that ask about a pointer this module has NEVER seen get
 * named storage of their own rather than a borrowed seat: the funnel has
 * touched every seat, and "never written by any bring-up" / "never
 * initialised by anyone" is the very fact those two cases ask about.
 *
 * [M6] Under the COMPILE-AND-LINK ESP gate both alias the single seat:
 * that build links this app and never runs a case, and dram0_0_seg has
 * no room for a third instance. The funnel below retires these two as
 * well, so no pose can leave the one published seat behind.
 */
#ifndef ESP_PLATFORM
static vdog_pruner_t s_pru_fresh; /* never written by any bring-up      */
static vdog_pruner_t s_pru_stranger; /* never initialised by anyone     */
#define PRU_FRESH    (&s_pru_fresh)
#define PRU_STRANGER (&s_pru_stranger)
/* the funnel walks the pool plus these two [R8-#3]                      */
#define PRU_EXTRA_SEATS 2u
#else
#define PRU_FRESH    (&s_pru_store[0])
#define PRU_STRANGER (&s_pru_store[0])
#define PRU_EXTRA_SEATS 0u /* they alias the one seat under [M6]         */
#endif /* ESP_PLATFORM */

static vdog_pruner_t *pru_slot(void)
{
    TEST_ASSERT_TRUE_MESSAGE(s_pru_store_used < PRU_CASE_SLOTS,
                             "this case borrowed more pruner instances than "
                             "the pool holds: raise PRU_SLOTS rather than put "
                             "one on the stack - the module publishes the "
                             "pointer it is given [R8-#3]");
    return &s_pru_store[s_pru_store_used++];
}

static void pru_track(vdog_pruner_t *p)
{
    /* [R8-#3] Nothing is left to remember: the pool IS the registry and all
     * of it outlives the module's authority. What is worth asserting instead
     * is the invariant that made the old list necessary - that every pointer
     * this file ever hands to vdog_pruner_init() is storage tearDown() can
     * still legally read.                                                   */
    TEST_ASSERT_TRUE_MESSAGE(p >= &s_pru_store[0] &&
                             p < &s_pru_store[PRU_SLOTS],
                             "a pruner outside the suite's own storage was "
                             "handed to vdog_pruner_init(): tearDown() must "
                             "never be left reading a frame that has already "
                             "died [R8-#3]");
}

/* [R8-#3] A pose that wants FRESH boots of a pruner - a fault posed at
 * each of five durability boundaries, the same grant spent on two cards
 * of different size - has to go through the seat, not around it: this
 * module publishes ONE live pruner [R7-#1], so a second vdog_pruner_init()
 * while the first is still published is a correct CAPACITY refusal, not a
 * fresh start. The seat therefore goes back to the module and is taken
 * again. A refusal is a fact the case answers for rather than a thing to
 * drop: it means the pass left a claim behind (a lease row or the
 * writer's active clip), which is exactly what the [R8-#1] guard exists
 * to refuse - so the caller's own honest door (card_removed(), firmware.md
 * §2: the card is gone and every lease with it, at zero card ops) is
 * asked once and the retirement retried. BOTH answers are CHECKED.
 */
static void
pru_seat_again(vdog_pruner_t *p)
{
    int rc;

    pru_track(p); /* the funnel may read this storage [R8-#3]            */
    rc = vdog_pruner_deinit(p);
    if (rc != VDOG_OK) {
        TEST_ASSERT_EQUAL_INT_MESSAGE(
            VDOG_OK, vdog_pruner_card_removed(p),
            "the card door refused to end the claims");
        rc = vdog_pruner_deinit(p);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_OK, rc,
        "the seat never came back: this pose ended on a claim it did not"
        " settle, and the next bring-up would inherit it [R8-#1][R8-#3]");
}

#ifndef ESP_PLATFORM /* [R7-#2] The reader thread's own quiesce words. A case
                      * that dies at an assert must never leave a thread alive
                      * that can still take the latch: it would win the race
                      * against the funnel's deinit, the module's authority
                      * would stay published, and every later bring-up in the
                      * suite would inherit a stuck latch. The funnel therefore
                      * stops the reader and waits for it - bounded, so a lost
                      * join costs spins and never the run.                  */
static volatile unsigned r7_stop;
static volatile unsigned r7_live;
#endif /* !ESP_PLATFORM */

void pru_case_teardown(void); /* declared for test_vdog_segment.c's tearDown  */

void pru_case_teardown(void)
{
    /* FIRST, before any assert below can longjmp out: a case that died at an
     * assert still owes the pool back, and a counter that leaked into the next
     * case would make an innocent pose answer "the pool is full".          */
    s_pru_store_used = 0u;

#ifndef ESP_PLATFORM
    {
        unsigned i;
        unsigned unsettled_seat = 0u;
        unsigned abandoned_listing = 0u;
        unsigned spin;

        /* [R9-#4][R10-#3] THE HOST FUNNEL ONLY. Under ESP_PLATFORM the pool
         * is not a pool: [M6] makes s_pru_store the null pointer, because
         * dram0_0_seg has no room for even one 3,496-byte instance and that
         * environment is a compile-and-link gate that runs no case - the very
         * reason the 95 instance-driving registrations became host-only in
         * round 9. Walking it here was the other half of that defect: the
         * embedded app's tearDown() ran on EVERY case, so the day anybody
         * runs that binary it hands vdog_pruner_deinit() a null pruner,
         * watches it answer anything but VDOG_OK, and then reads
         * p->pin_dir_open off the null base - a crash contributed by the
         * harness, not by the module, on a target where no pruner was ever
         * brought up and no seat was ever published. There is nothing to
         * retire there, so nothing is asked.                               */
        __atomic_store_n(&r7_stop, 1u, __ATOMIC_RELEASE);
        for (spin = 0u;
             spin < 8000000u &&
             __atomic_load_n(&r7_live, __ATOMIC_ACQUIRE) != 0u;
             ++spin) {
        }
        for (i = 0u; i < PRU_SLOTS + PRU_EXTRA_SEATS; ++i) {
            /* the pool plus the two named poses: a deinit of an instance
             * that was never published answers VDOG_OK and asks the card
             * for nothing [R7-#1].                                          */
            vdog_pruner_t *const p =
                (i < PRU_SLOTS) ? &s_pru_store[i]
                                : ((i == PRU_SLOTS) ? PRU_FRESH
                                                   : PRU_STRANGER);
            int rc = vdog_pruner_deinit(p);

            if (rc != VDOG_OK) {
                /* The case ended on a promise it never settled: [R8-#1]
                 * refuses a retirement while the mounted authority still
                 * names an active clip or holds a lease row, and it refuses
                 * CLEANLY. The suite's way out is the caller's own honest
                 * one - firmware.md §2, the card is gone and every lease
                 * with it, at zero card ops - asked once, and then the
                 * retirement is tried again. BOTH answers are RECORDED and
                 * asserted after the loop, never from inside it: a Unity
                 * assert longjmps, and a funnel that left one seat published
                 * because it was busy failing is how one sloppy case turned
                 * into forty red ones - the next case's bring-up answers
                 * CAPACITY for a pruner nobody can name.                    */
                /* card_removed() forgets a listing it cannot close, so a
                 * case that left BOTH a parked listing and an unsettled
                 * claim is this file's own bug: it fails below.          */
                if (p->pin_dir_open != 0u) {
                    abandoned_listing = 1u;
                }
                (void)vdog_pruner_card_removed(p);
                rc = vdog_pruner_deinit(p);
                if (rc != VDOG_OK) {
                    unsettled_seat = 1u;
                }
            }
        }
        /* CHECKED, not discarded [R8-#3]. A refusal that survives the honest
         * way out is a bug in this file's half of the contract.             */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)abandoned_listing,
                                       "a case left BOTH a parked listing and "
                                       "an unsettled claim: release the claim "
                                       "in the case itself [R8-#3]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)unsettled_seat,
                                       "teardown could not give a pruner back:"
                                       " a case ended on a lease or an active "
                                       "clip it never released [R8-#3]");
    }
#endif /* !ESP_PLATFORM */
}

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
    pru_track(p); /* [R7-#1] every seat this file takes is handed back        */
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

/* The MEASURED short pose. The fake answers capacity from its own model, so a
 * delete really moves the figure - which is what T4's credit depends on, and a
 * posed constant would let a pass "reclaim" bytes the card never gave back.
 * The filesystem's own bytes are then shifted until the pruner's OWN headroom
 * comes out at `want`: the pose names the figure it pins instead of assuming a
 * free number, and `want` below need_bytes is the whole point. */
static void pru_model_headroom(vdog_pruner_t *p, uint64_t want)
{
    vdog_pruner_status_t st;
    const uint64_t pool = pru_expected_pool(PRU_640MIB);

    pru_model_volume(PRU_640MIB, 0ull);
    pru_eval_ok(p, &st); /* allocated == the live nodes, base is 0          */
    TEST_ASSERT_TRUE_MESSAGE(pool > want + st.allocated_bytes,
                             "the pose fits inside the pool it is measured in");
    FFS_base_used_bytes = pool - want - st.allocated_bytes;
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
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    unsigned i;

    pru_up(p, &cat);
    for (i = 0u; i < sizeof(totals) / sizeof(totals[0]); ++i) {
        pru_pose_volume(totals[i], 0ull); /* nothing free: allocated = total  */
        pru_eval_ok(p, &st);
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
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_RANGE, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    TEST_ASSERT_NOT_EQUAL((int)VDOG_PRUNER_FAULT, (int)st.state);
}

/* ==========================================================================
 * T-2 — the two-bundle bar, built from frozen bounds only, at four units.
 * ========================================================================== */
void test_pru_need_is_two_full_bundles_at_the_cards_own_unit(void)
{
    static const uint32_t units[] = { 1u, 512u, 4096u, 65536u };
    vdog_pruner_t *const p = pru_slot();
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
    pru_up(p, &cat);
    pru_pose_volume(PRU_640MIB, 0ull);
    pru_eval_ok(p, &st);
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
    pru_up_cfg(p, &cat, 1u, NULL); /* BPB_SecPerClus 1 => c = 512           */
    pru_pose_volume(PRU_640MIB, 0ull);
    pru_eval_ok(p, &st);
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
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint8_t admit = 7u;
    uint64_t pool;

    pru_up(p, &cat);
    pru_pose_volume(PRU_640MIB, 0ull);
    pru_eval_ok(p, &st);
    pool = st.pool_bytes; /* floor(640 MiB*0.85): the usable range only       */
    ASSERT_U64(pru_expected_pool(PRU_640MIB), pool);

    /* one byte short of the bar: NO, and the pruner knows it is short. */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_admit_segment(p, &admit));
    TEST_ASSERT_EQUAL_UINT8(0u, admit);
    pru_eval_ok(p, &st);
    ASSERT_U64(PRU_NEED_4KIB - 1ull, st.headroom_bytes);
    /* RE-PINNED in WP-2 (the contract moved for a legitimate reason, and this
     * line is the whole of it): this card holds NO clips, WP-1's protection
     * walk has now COMPLETED, and the register is empty - which is exactly
     * "asked, and nothing may go". WP-1 could only ever say PRUNING because
     * the question could not be asked. The admission answer it exists to pin
     * (admit == 0) is unchanged, and the un-asked case still says PRUNING:
     * see test_pru_no_protection_walk_has_run_so_nothing_is_evictable.      */
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_FULL, (int)st.state);

    /* EXACTLY the bar: admitted, margin zero (firmware.md §5 has no slack). */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    admit = 7u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_admit_segment(p, &admit));
    TEST_ASSERT_EQUAL_UINT8(1u, admit);
    pru_eval_ok(p, &st);
    ASSERT_U64(PRU_NEED_4KIB, st.headroom_bytes);
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_IDLE, (int)st.state);

    /* one byte above: still yes. */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB + 1ull);
    admit = 7u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_admit_segment(p, &admit));
    TEST_ASSERT_EQUAL_UINT8(1u, admit);

    /* A pruner that cannot answer the volume question FAILS CLOSED: the
     * caller may not start a segment on an assumption [H5]. */
    FFS_capacity_fail = VDOG_SD_DRV_NO_CARD;
    admit = 7u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_CARD,
                          vdog_pruner_admit_segment(p, &admit));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, admit,
                                    "no answer must never mean admit");
}

/* ==========================================================================
 * T-4 — the 15 % above the pool is not usable space, ever.
 * ========================================================================== */
void test_pru_the_margin_above_the_pool_is_never_usable(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint8_t admit = 7u;
    const uint64_t total = 800ull * 1024ull * 1024ull;
    uint64_t pool;
    uint64_t declared_margin;

    pru_up(p, &cat);
    pru_pose_volume(total, 0ull);
    pru_eval_ok(p, &st);
    pool = st.pool_bytes;
    declared_margin = total - pool; /* the 15 % the card holds back           */

    /* Pose: the pool is completely full and the ONLY free bytes on the card
     * are that declared margin. A pruner that measured against total would
     * find room here; this one must not. */
    TEST_ASSERT_TRUE(declared_margin > 0ull);
    pru_pose_volume(total, declared_margin);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_admit_segment(p, &admit));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, admit,
                                    "the declared margin is not usable space");
    pru_eval_ok(p, &st);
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
    pru_eval_ok(p, &st);
    ASSERT_U64_M(
        pru_expected_pool(PRU_640MIB) - PRU_NEED_4KIB,
        st.applied_protected_limit_bytes, "pool - need caps the ceiling");
    TEST_ASSERT_TRUE(st.applied_protected_limit_bytes <
                     64ull * 1024ull * 1024ull);

    /* And a card whose whole pool sits BELOW the two-bundle bar can admit no
     * pin at all: the limit is zero, not a negative number and not the
     * configured figure the caller asked for. */
    pru_pose_volume(4ull * 1024ull * 1024ull, 0ull);
    pru_eval_ok(p, &st);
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
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    unsigned opens;
    unsigned caps;

    pru_up(p, &cat);
    pru_publish(&cat, 0u, 11ull);
    pru_pose_volume(PRU_640MIB, PRU_640MIB / 2ull);

    pru_eval_ok(p, &st);
    opens = ffs_call_count(FFS_OP_OPEN);
    caps = FFS_capacity_calls;

    /* The SAME question three more times: the volume is asked every time
     * (a cached free-space figure is how a pruner evicts against bytes that
     * are no longer free), and the journal is opened ZERO extra times. */
    (void)vdog_pruner_eval(p, &st);
    (void)vdog_pruner_eval(p, &st);
    (void)vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, ffs_call_count(FFS_OP_OPEN),
                                   "a complete pass re-walks nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(caps + 3u, FFS_capacity_calls,
                                   "every eval reads the volume exactly once");

    /* A new clip on the card must not be believed until a pass runs: the
     * writer's own lifecycle call is what busts the pass. */
    pru_publish(&cat, 1u, 12ull);
    opens = ffs_call_count(FFS_OP_OPEN); /* the world as the pass last saw it */
    (void)vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, ffs_call_count(FFS_OP_OPEN),
                                   "an un-invalidated pass does not re-walk");
    ASSERT_U64_M(PRU_CLIP_PRICE, st.rolling_bytes,
                 "the second clip is NOT yet believed");
    vdog_pruner_set_active(p, "39dba04fcee20cb62d55bb235c3392ec-00000000",
                           1ull);
    pru_eval_ok(p, &st);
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
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint64_t honest_total;

    pru_up(p, &cat);
    pru_pose_volume(PRU_640MIB, PRU_640MIB / 2ull);
    pru_eval_ok(p, &st);
    honest_total = st.total_bytes;

    FFS_capacity_lie = 1u; /* free := total + 1 */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_RANGE, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    TEST_ASSERT_NOT_EQUAL((int)VDOG_PRUNER_FAULT, (int)st.state);
    ASSERT_U64(honest_total, st.total_bytes);

    /* and it stays refused: a refused pair is never cached. */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_RANGE, vdog_pruner_eval(p, &st));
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
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint64_t honest_pool;

    pru_up(p, &cat);
    pru_pose_volume(PRU_640MIB, PRU_640MIB / 2ull);
    pru_eval_ok(p, &st);
    honest_pool = st.pool_bytes;

    FFS_capacity_fail = VDOG_SD_DRV_NO_CARD;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_CARD, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)VDOG_PRUNER_FAULT, (int)st.state,
                                  "a card that went is a FAULT, not a zero");
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    ASSERT_U64_M(honest_pool, st.pool_bytes,
                 "the last honest figure is REPORTED");

    /* terminal until the card is re-established: a FAULT never silently
     * resumes (§5.7's never-autoformat rule). */
    FFS_capacity_fail = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_FAULT, (int)st.state);
}

/* ==========================================================================
 * T-7/T-8 — a clip prices something only while the card agrees with the row.
 * ========================================================================== */
void test_pru_only_a_row_the_card_agrees_to_prices_anything(void)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    ffs_node_t *n;

    static const char *id3 = "39dba04fcee20cb62d55bb235c3392ec-00000003";
    static const char *id4 = "39dba04fcee20cb62d55bb235c3392ec-00000004";

    pru_up(p, &cat);
    pru_publish(&cat, 3u, 21ull);
    pru_pose_volume(PRU_640MIB, PRU_640MIB - (128ull * 1024ull));
    pru_eval_ok(p, &st);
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
    vdog_pruner_set_active(p, id3, 1ull);
    pru_eval_ok(p, &st);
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
    vdog_pruner_set_active(p, NULL, 2ull);
    pru_eval_ok(p, &st);
    ASSERT_U64_M(PRU_CLIP_PRICE, st.rolling_bytes,
                 "the intact clip is priced like the first");
    ASSERT_U64_M(1ull, st.dead_rows, "and it is still the only dead row");
    pru_clip_path(path, sizeof(path), id4, "video.mjpg");
    n = ffs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(n, "the published payload is on the card");
    n->size += 1u; /* one byte past the declared payload_bytes             */
    vdog_pruner_set_active(p, NULL, 3ull); /* and ask again, freshly        */
    pru_eval_ok(p, &st);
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
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    unsigned i;

    for (i = 0u; i < sizeof(junk); ++i) {
        junk[i] = (uint8_t)(i * 5u + 2u);
    }
    pru_up(p, &cat);
    pru_publish(&cat, 0u, 31ull);
    pru_pose_volume(PRU_640MIB, PRU_640MIB - (128ull * 1024ull));
    pru_eval_ok(p, &st);
    ASSERT_U64(PRU_CLIP_PRICE, st.rolling_bytes);

    pru_clip_path(path, sizeof(path), id0, "active.json");
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_file(path, junk, sizeof(junk)));
    vdog_pruner_set_active(p, NULL, 9ull); /* no writer clip: pure card      */
    pru_eval_ok(p, &st);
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
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint64_t free_before;
    uint64_t rolling_before;
    uint64_t total;

    pru_up(p, &cat);
    pru_publish(&cat, 0u, 41ull);
    pru_publish(&cat, 1u, 42ull);
    /* The card COMPUTES free from what its nodes hold, so a real delete
     * genuinely gives clusters back (a static fake cannot show this).      */
    pru_model_volume(PRU_640MIB, 32ull * 1024ull);
    pru_eval_ok(p, &st);
    total = st.total_bytes;
    free_before = st.free_bytes;
    rolling_before = st.rolling_bytes;
    ASSERT_U64(2ull * PRU_CLIP_PRICE, rolling_before);
    TEST_ASSERT_TRUE_MESSAGE(free_before < total, "the card is not empty");

    pru_clip_path(path, sizeof(path), id1, "video.mjpg");
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    pru_remove(path); /* the card gives one cluster back                     */

    /* the totals move with the volume alone: no re-walk needed         */
    pru_eval_ok(p, &st);
    ASSERT_U64(total, st.total_bytes);
    ASSERT_U64_M(free_before + 4096ull, st.free_bytes,
                 "free is the card's figure, not a total");
    ASSERT_U64_M(total - st.free_bytes,
                 st.allocated_bytes,
                 "allocated is total - free");

    /* and once the pass is re-run, the bucket the clip lived in shrinks by
     * exactly the same cluster, never a remembered figure.             */
    vdog_pruner_set_active(p, NULL, 3ull);
    pru_eval_ok(p, &st);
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
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;

    pru_up(p, &cat);
    pru_publish(&cat, 4u, 51ull);
    pru_publish(&cat, 5u, 52ull);

    /* The lie: the card claims the whole volume is free while two proven
     * clips are sitting on it. The books would put named bytes above the
     * card's own figure — that is a refusal, not a clamp to zero.          */
    pru_pose_volume(PRU_640MIB, PRU_640MIB);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_RANGE, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, st.accounting_overrun,
                                    "the over-commit is reported, not hidden");
    ASSERT_U64(2ull * PRU_CLIP_PRICE, st.rolling_bytes);
    TEST_ASSERT_NOT_EQUAL((int)VDOG_PRUNER_FAULT, (int)st.state);

    /* The honest pair one cluster-pair above the books: accepted, and the
     * residual is what the identity says it is.                            */
    pru_pose_volume(PRU_640MIB, PRU_640MIB - (64ull * 1024ull));
    pru_eval_ok(p, &st);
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
    vdog_pruner_t *const p = pru_slot();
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
    pru_up_cfg(p, &cat, 8u, &cfg);
    pru_publish(&cat, 0u, 61ull);
    pru_publish(&cat, 1u, 62ull);
    pru_publish(&cat, 2u, 63ull);
    pru_pose_volume(PRU_640MIB, PRU_640MIB - (128ull * 1024ull));

    for (i = 0; i < 40; ++i) {
        rc = vdog_pruner_eval(p, &st);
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

/* A-10: when the stat budget runs out inside pru_price_active() (after
 * the journal reached EOF), pru_pass() must park, not complete. The run
 * must answer a clean BUDGET park (resumed, accounting still invalid)
 * and must not enter Phase B against unpriced books. */
void test_pru_price_active_budget_parks_before_phase_b(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t r;
    vdog_pruner_cfg_t cfg;
    char path[VDOG_SD_PATH_MAX + 1u];
    int rc;

    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;
    /* A live clip costs 6 proof stats in the walk and a dead row (payload
     * taken away) costs 2 more; a budget of 10 (the init minimum) leaves
     * the walk complete but, once the walk's driver calls are billed to
     * the lease, starves the active clip's price. */
    cfg.stat_budget = 10u;
    pru_up_cfg(p, &cat, 8u, &cfg);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_path(path, sizeof(path),
                  "39dba04fcee20cb62d55bb235c3392ec-00000001",
                  VDOG_CATALOG_PAYLOAD_NAME);
    pru_remove(path); /* the second row is now dead */
    pru_pose_volume(PRU_640MIB, PRU_640MIB / 2ull); /* headroom < need */
    /* An active clip (never published) whose price needs three stats. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_set_active(
                               p, "39dba04fcee20cb62d55bb235c3392ec-00000099",
                               1ull));

    memset(&r, 0, sizeof(r));
    rc = vdog_pruner_run(p, &r);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "a budget starved in the active price is a"
                                  " park, not a verdict");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, r.resumed,
                                    "a parked run says call again");
    TEST_ASSERT_EQUAL_UINT8(0u, p->accounting_valid);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, p->scan_complete,
                                    "no completed scan may be claimed");
    TEST_ASSERT_EQUAL_UINT32(0u, r.clips_evicted);
    TEST_ASSERT_NOT_EQUAL(VDOG_PRUNER_FULL, (int)r.state);
    /* Phase B never ran: the published clip is still on the card. */
    pru_clip_path(path, sizeof(path),
                  "39dba04fcee20cb62d55bb235c3392ec-00000000",
                  VDOG_CATALOG_PAYLOAD_NAME);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "Phase B deleted before the active price");
}

/* ==========================================================================
 * §6.3 — the register is the oldest K, and the writer's clip is never in it.
 * ========================================================================== */
void test_pru_the_register_is_the_oldest_k_and_the_active_never(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint32_t i;

    pru_up(p, &cat);
    for (i = 0u; i < 10u; ++i) {
        pru_publish(&cat, i, (uint64_t)(100u + i));
    }
    pru_pose_volume(PRU_640MIB, (PRU_640MIB / 2ull));
    pru_eval_ok(p, &st);

    /* K of them, the OLDEST K by (capture_order, clip_id), each priced.    */
    TEST_ASSERT_EQUAL_UINT(8u, p->register_live);
    ASSERT_U64(10ull * PRU_CLIP_PRICE, st.rolling_bytes);
    for (i = 0u; i < 8u; ++i) {
        char want[VDOG_SEG_ID_CHARS + 1u];

        (void)snprintf(want, sizeof(want),
                       "39dba04fcee20cb62d55bb235c3392ec-%08lx",
                       (unsigned long)i);
        TEST_ASSERT_EQUAL_STRING_MESSAGE(want, p->candidates[i].clip_id,
                                         "the oldest-K, in ascending order");
        ASSERT_U64((uint64_t)(100u + i),
                   p->candidates[i].capture_order);
        ASSERT_U64(PRU_CLIP_PRICE, p->candidates[i].alloc_bytes);
        TEST_ASSERT_EQUAL_UINT8(1u, p->candidates[i].used);
    }

    /* The writer names its in-progress clip: it stays PRICED and leaves the
     * register, and the next-oldest takes its place (§5.3 source 1).       */
    vdog_pruner_set_active(p, "39dba04fcee20cb62d55bb235c3392ec-00000000",
                           1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT(8u, p->register_live);
    ASSERT_U64(10ull * PRU_CLIP_PRICE, st.rolling_bytes);
    for (i = 0u; i < 8u; ++i) {
        TEST_ASSERT_NOT_EQUAL(0, strcmp(p->candidates[i].clip_id,
                          "39dba04fcee20cb62d55bb235c3392ec-00000000"));
        TEST_ASSERT_EQUAL_UINT8(1u, p->candidates[i].used);
    }
    TEST_ASSERT_EQUAL_STRING("39dba04fcee20cb62d55bb235c3392ec-00000001",
                             p->candidates[0].clip_id);
    TEST_ASSERT_EQUAL_STRING("39dba04fcee20cb62d55bb235c3392ec-00000008",
                             p->candidates[7].clip_id);

    /* Clearing it lets the walk rebuild from the journal, so the writer's
     * clip is eligible again: a pass that has not seen the card keeps no old
     * answer. */
    vdog_pruner_set_active(p, NULL, 2ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT(8u, p->register_live);
    TEST_ASSERT_EQUAL_STRING("39dba04fcee20cb62d55bb235c3392ec-00000000",
                             p->candidates[0].clip_id);

    /* The same id at the same generation is a no-op, and naming a different
     * clip moves the exemption to that one. */
    vdog_pruner_set_active(p, "39dba04fcee20cb62d55bb235c3392ec-00000001",
                           5ull);
    vdog_pruner_set_active(p, "39dba04fcee20cb62d55bb235c3392ec-00000001",
                           5ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT(8u, p->register_live);
    TEST_ASSERT_EQUAL_STRING("39dba04fcee20cb62d55bb235c3392ec-00000000",
                             p->candidates[0].clip_id);
    for (i = 0u; i < 8u; ++i) {
        TEST_ASSERT_NOT_EQUAL(0, strcmp(p->candidates[i].clip_id,
                          "39dba04fcee20cb62d55bb235c3392ec-00000001"));
    }
}

/* ==========================================================================
 * WP-2 - protection. Everything below is registered because a MEASURED figure
 * separates it from a named mutation of vdog_pruner.c (the mutation ids are
 * M14.. and the measured verdicts are in the PR section): a pin that
 * double-counts a clip, a loader that believes bytes it did not write, a walk
 * that re-listes instead of parking, a refusal that leaves a file behind, a
 * lease that outlives its handle or its card.
 * ========================================================================== */

/* A canonical lowercase UUID of the frozen grammar. */
#define PRU_EVENT_A "0f8e6d3c-1b2a-4c5d-8e9f-0123456789ab"
#define PRU_EVENT_B "11a2b3c4-dd55-4e6f-8a7b-001122334455"
#define PRU_EVENT_C "22b3c4d5-ee66-4f70-9b8c-112233445566"

static void pru_clip_id(char *out, uint32_t seq)
{
    vdog_segment_final_t f;
    unsigned i;

    /* The SAME mapping pru_publish uses, so a case names the clip it really
     * published instead of trusting a literal that could drift from it. */
    pub_final_baseline(&f);
    for (i = 0u; i < 8u; ++i) {
        const unsigned d = (unsigned)((seq / (1u << (4u * i))) % 16u);

        f.clip_id[40u - i] = (char)((d < 10u) ? ('0' + d) : ('a' + (d - 10u)));
    }
    memcpy(out, f.clip_id, VDOG_SEG_ID_CHARS + 1u);
}
/* Makes this pruner owe a FRESH journal walk, through the module's own public
 * door: the writer named a clip active and then closed it, which is exactly
 * the world-change that clears the completed-scan claim. The pose above has
 * already read the card once, and a pruner that believes it has finished
 * walking would let run() skip Phase A - which would make every "nothing is
 * deleted from a partial scan" case silently vacuous [B3]. */
static void pru_reowe_walk(vdog_pruner_t *p)
{
    char id[VDOG_SEG_ID_CHARS + 1u];

    pru_clip_id(id, 9u); /* a clip that does not exist on this card         */
    vdog_pruner_set_active(p, id, 1ull);
    vdog_pruner_set_active(p, NULL, 2ull);
}

/* Arms ONE driver operation class on ONE path. The path ruler is armed
 * through ffs_path_arm because that is what clears its per-op counters:
 * setting FFS_fail_at_path by hand leaves the count a previous case left in
 * FFS_path_seen, and a refusal that never fires is the worst kind of green -
 * the case still passes, and says something the card never did.            */
static void pru_arm(int fail_op, const char *fail_sub, const char *count_sub)
{
    ffs_path_arm(fail_sub, 0, count_sub);
    if (fail_op >= 0) {
        FFS_fail_rc[fail_op] = VDOG_SD_DRV_DENIED;
#ifndef ESP_PLATFORM /* the per-path ordinal is host-only [link-clean ESP]  */
        FFS_fail_at_path[fail_op] = 1;
#endif
    }
}

/* The card's own bytes for one path, read back through the driver. Returns 0
 * when the path does not exist. A claim about what is ON the card is answered
 * by the card, never by a buffer a previous call left behind.              */
static int pru_read_text(const char *path, char *out, size_t cap)
{
    uint8_t bytes[512];
    vdog_sd_handle_t h;
    uint64_t size = 0ull;
    uint32_t got = 0u;
    int rc;

    rc = vdog_sd_open_recording(seg_sd(), path, 0u, 0u, &h);
    if (rc != VDOG_OK) {
        return 0;
    }
    rc = vdog_sd_size(seg_sd(), &h, &size);
    if (rc == VDOG_OK) {
        rc = vdog_sd_read(seg_sd(), &h, bytes,
                          (uint32_t)((size < sizeof(bytes)) ? size
                                                            : sizeof(bytes)),
                          &got);
    }
    (void)vdog_sd_close(seg_sd(), &h);
    if (rc != VDOG_OK) {
        return 0;
    }
    if ((size_t)got > cap - 1u) {
        got = (uint32_t)(cap - 1u);
    }
    memcpy(out, bytes, got);
    out[got] = '\0';
    return 1;
}

static void pru_arm_off(void)
{
    unsigned q;

    ffs_path_arm(NULL, 0, NULL);
    for (q = 0u; q < (unsigned)FFS_OP_COUNT; ++q) {
        FFS_fail_rc[q] = 0;
    }
}

/* Every ordinary file under <root>protection/events/. What a pin owes the card
 * is counted by TREE, not by a total node count: the two directories this
 * module owns come into existence with the first accepted claim, and a
 * card-wide number would let a stray file hide inside the arithmetic. */
static unsigned pru_pin_tree_files(const vdog_catalog_t *cat)
{
    char pre[VDOG_SD_PATH_MAX + 1u];
    size_t pl;
    unsigned n = 0u;
    unsigned i;

    if (vdog_catalog_rel_path(cat, "protection/events", pre,
                              sizeof(pre)) != 0) {
        return 0u;
    }
    pl = strlen(pre);
    for (i = 0u; i < (unsigned)FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists == 0u || FFS_nodes[i].is_dir != 0u) {
            continue;
        }
        if (strncmp(FFS_nodes[i].path, pre, pl) == 0 &&
            FFS_nodes[i].path[pl] == '/') {
            n++;
        }
    }
    return n;
}

static void pru_pin_path(char *out, size_t cap, const char *event_id)
{
    uint8_t raw[32];
    char hex[VDOG_SHA256_HEX_CHARS + 1u];

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_one_shot(
                                     (const uint8_t *)event_id, 36u, raw));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_to_hex(raw, hex));
    hex[VDOG_PRUNER_DIGEST_CHARS] = '\0'; /* the first half is the file name */
    TEST_ASSERT_TRUE(strlen(PUB_ROOT_PREFIX) + strlen("protection/events/")
                         + VDOG_PRUNER_DIGEST_CHARS + strlen(".json") + 1u
                         <= cap);
    strcpy(out, PUB_ROOT_PREFIX);
    strcat(out, "protection/events/");
    strcat(out, hex);
    strcat(out, ".json");
}

static void prune_up(vdog_pruner_t *p, vdog_catalog_t *cat,
                     const vdog_pruner_cfg_t *cfg)
{
    pru_up_cfg(p, cat, 8u, cfg);
}

/* The same bring-up with the two knobs these cases live on: the listing grant
 * the protection walk gets PER CALL, and the lease cap. 0 means the frozen
 * default in both. The ceiling is the same 6 MiB-class generous figure
 * pru_up_cfg's own default uses, so a case below refuses a claim only for the
 * reason it claims. */
static void prune_up_cfg(vdog_pruner_t *p, vdog_catalog_t *cat,
                         uint32_t dir_entries, uint32_t leases)
{
    vdog_pruner_cfg_t cfg;

    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;
    cfg.dir_entry_budget = dir_entries;
    cfg.max_clip_leases = leases;
    pru_up_cfg(p, cat, 8u, &cfg);
}

/* ==========================================================================
 * [M3] Until the protection walk COMPLETES, this module has no
 * honest accounting at all: the eligibility question has not been asked, so
 * there is no register, no FULL, and the writer is refused, never waved
 * through. WP-1 registered this as "no walk can ever exist"; WP-2 ships the
 * walk, so the claim is posed where it is still a fact — a walk PARKED on its
 * own listing grant, after a card re-seat dropped every cached answer.
 * Its counterpart is test_pru_short_without_a_walk_never_claims_full: a walk
 * that COMPLETED and found nothing eligible is the answer that may say NO.
 * ========================================================================== */
void test_pru_no_protection_walk_has_run_so_nothing_is_evictable(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 0ull;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_publish(&cat, 2u, 73ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);

    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    one[0] = b;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_B, one, 1u,
                                                   &prot));

    /* Re-seat the card and give the walk ONE listing entry per call: it
     * cannot finish, so the pass never runs and the register was never built.
     * Nothing here is stubbed - the grant is a cfg the caller may set. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_card_removed(p));
    p->cfg.dir_entry_budget = 1u;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, rc);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, st.protection_walk_complete,
                                    "a parked walk has not asked the question");
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->register_live,
                                   "no walk, no pass, NO register [M3]");
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)VDOG_PRUNER_PRUNING, (int)st.state,
                                  "an unasked question is never a NO [B1]");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_PRESSURE,
                          vdog_pruner_headroom_cb(p));

    /* Finish the walk and the SAME world answers differently: the two pinned
     * clips are priced and excluded, the one free clip is the whole register.
     * The figures come from the card, because the re-seat emptied everything.
     */
    p->cfg.dir_entry_budget = VDOG_PRUNER_DEFAULT_DIR_ENTRIES;
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_UINT8(1u, st.protection_walk_complete);
    TEST_ASSERT_EQUAL_UINT8(1u, st.accounting_valid);
    ASSERT_U64(2ull * PRU_CLIP_PRICE, st.protected_bytes);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->register_live,
                                   "a pinned clip is never a candidate [B4]");
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_PRUNING, (int)st.state);
}

/* ==========================================================================
 * §4.6 / §5.7 — FULL is the verdict that pruning CANNOT help, and it is
 * EARNED by a completed protection walk: short of the bar, asked, nothing
 * eligible. WP-1 could not complete a walk at all, so its version of this
 * case pinned the state at PRUNING everywhere; WP-2 ships the walk, and the
 * RE-PIN below is the contract moving for a legitimate reason — an
 * unasked question is still PRUNING (its counterpart case above), and an
 * asked-and-empty one is now FULL. The FULL/fault half of §5.7 is WP-3.
 * ========================================================================== */
void test_pru_short_without_a_walk_never_claims_full(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;

    /* (a) the card holds ONE clip and it is the writer's own: the walk
     * COMPLETED, the register is empty, and that combination is a NO.     */
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 81ull);
    vdog_pruner_set_active(p, "39dba04fcee20cb62d55bb235c3392ec-00000000",
                           1ull); /* the only clip is the writer's          */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull); /* one byte short  */
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT(0u, p->register_live);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, st.protection_walk_complete,
                                    "the walk asked, so the answer is earned");
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)VDOG_PRUNER_FULL, (int)st.state,
                                  "nothing may go, and the pruner knows it");
    TEST_ASSERT_EQUAL_STRING_MESSAGE(VDOG_PRUNER_FAULT_NO_EVICTABLE,
                                     st.fault_code,
                                     "and it names WHY [§5.7]");
    /* pressure never means "write", whatever the state says [B1].         */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_PRESSURE,
                          vdog_pruner_headroom_cb(p));

    /* (b) an EMPTY card short of the bar answers the same way — a card with
     * nothing on it has genuinely nothing to free. The reuse is EARNED first
     * [R8-#1]: the writer's word comes off through its own door, because a
     * re-init over a live active id would erase the only thing that protected
     * that clip from the next pass. set_active(NULL) asks no card at all.   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_set_active(p, NULL, 2ull));
    prune_up(p, &cat, NULL);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT(0u, p->register_live);
    TEST_ASSERT_EQUAL_UINT8(1u, st.protection_walk_complete);
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_FULL, (int)st.state);
    TEST_ASSERT_EQUAL_STRING(VDOG_PRUNER_FAULT_NO_EVICTABLE, st.fault_code);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_PRESSURE,
                          vdog_pruner_headroom_cb(p));

    /* (c) a card with room has no fault to name at all.                    */
    pru_pose_volume(PRU_640MIB, PRU_640MIB - (1ull * 1024ull * 1024ull));
    pru_eval_ok(p, &st);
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
    vdog_pruner_t *const p = pru_slot();
    vdog_pruner_cfg_t cfg;
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint8_t admit = 7u;

    /* The declared ceiling the plan signs for (§7.1: O(1) RAM, pinned once
     * here so a later field cannot grow the instance unnoticed).           */
    TEST_ASSERT_TRUE_MESSAGE(sizeof(vdog_pruner_t) <= 4096u,
                             "the instance must fit its 4 KiB ceiling");

    pru_up(p, &cat); /* the good world: init already passed once            */
    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;

    /* an instance the caller never initialised is not ours to trust        */
    memset(p, 0, sizeof(*p));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_admit_segment(p, &admit));
    TEST_ASSERT_EQUAL_UINT8(0u, admit);
    /* [R6-#3] DISCLOSED RE-PIN, and the reason THIS case is red at
     * ad89581d (measured there: "Expected -1 Was -140" at this line). The
     * case was green under the parent's -140, so it is NOT counted as one of
     * round 6's discriminators - the [R6-#3] teeth are
     * test_pru_a_copied_instance_is_refused_and_marks_nothing under the
     * r6doorpeek, r6nomember and r6noreadmember arms. What moved: the plan
     * calls this face
     * "a thin wrapper over vdog_pruner_admit_segment()" (plan §6.4), and
     * that callee has always answered a zeroed instance INVALID_ARG; the two
     * faces of one decision now answer it the same way. INVALID_ARG means
     * "that is not a pruner"; STATE now means only "a pruner, but not one I
     * published" or "a pass is already inside" - which is what the
     * parent's latch-first `admit_segment` answered for this same object.  */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_pruner_headroom_cb(p));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(NULL, seg_sd(), &cat, &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(p, NULL, &cat, &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(p, seg_sd(), NULL, &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(p, seg_sd(), &cat, NULL));

    /* A config this module cannot honour is refused at init, not discovered
     * mid-pass [L1]. */
    cfg.max_deletions = 65u; /* the accepted ceiling is 64                   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(p, seg_sd(), &cat, &cfg));
    cfg.max_deletions = 0u;
    cfg.default_lease_s = VDOG_PRUNER_LEASE_MAX_S + 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(p, seg_sd(), &cat, &cfg));
    cfg.default_lease_s = 0u;
    cfg.max_clip_leases = VDOG_PRUNER_LEASE_SLOTS + 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(p, seg_sd(), &cat, &cfg));
    cfg.max_clip_leases = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_init(p, seg_sd(), &cat, &cfg));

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
                          vdog_pruner_init(p, seg_sd(), &cat, &cfg));

    /* Leg 2: ONE byte past that boundary. The event record this module
     * writes would not fit, and init is where that must surface [L1].     */
    pru_root_of_len(root, sizeof(root), deepest + 1u);
    TEST_ASSERT_EQUAL_UINT((unsigned)(deepest + 1u), (unsigned)strlen(root));
    pru_up_at_root(&cat, root);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_init(p, seg_sd(), &cat, &cfg));
}

/* ---- C++ consumption smoke (cpp_smoke_pruner.cpp) ----------------------
 * The Stage 2 status route is C++; this is the case that keeps the header
 * consumable from it, exactly as 1.5/1.6/1.7 each carry their own.        */
extern int vdog_pruner_cpp_smoke(void);

/* ---- WP-2 teeth: the three claims a mutation could otherwise survive ---- */

/* A record is not a bag of clip ids: its NAME is the digest of the event id it
 * restates. Bytes lifted out of one record and dropped under another name are
 * a forgery, and a loader that believes them hands any clip to any caller. */
void test_pru_a_record_copied_under_another_name_binds_nothing(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char src[VDOG_SD_PATH_MAX + 1u];
    char dst[VDOG_SD_PATH_MAX + 1u];
    uint8_t bytes[768];
    uint64_t prot = 999ull;
    uint64_t size = 0ull;
    uint32_t got = 0u;
    vdog_sd_handle_t h;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(a, 0u);
    one[0] = a;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);
    pru_pin_path(src, sizeof(src), PRU_EVENT_A);
    pru_pin_path(dst, sizeof(dst), PRU_EVENT_B);
    TEST_ASSERT_TRUE_MESSAGE(strcmp(src, dst) != 0,
                            "the two names differ by construction");

    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_open_recording(seg_sd(), src, 0u, 0u, &h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(seg_sd(), &h, &size));
    TEST_ASSERT_TRUE(size < sizeof(bytes));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_read(seg_sd(), &h, bytes, (uint32_t)size,
                                       &got));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(seg_sd(), &h));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)size, got);
    /* The hand copy: EVENT_B's name, EVENT_A's bytes. The honest record is
     * then removed by its OWNER (a door the module publishes), so the forged
     * name is the only thing the walk can find and the figure below has
     * exactly one possible source. */
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(dst, bytes, got));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_unpin(p, PRU_EVENT_A, &prot));
    TEST_ASSERT_NULL_MESSAGE(ffs_find(src), "the honest record is gone");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, pru_pin_tree_files(&cat),
                                   "only the forgery is left");

    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_RANGE, rc,
                                  "a record whose name does not bind its bytes "
                                  "is not a record [M3]");
    TEST_ASSERT_EQUAL_UINT8(0u, st.protection_walk_complete);
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->register_live,
                                   "and the pass never runs over it");
    ASSERT_U64_M(0ull, st.protected_bytes,
                 "the forged name protects NOTHING [T-6]");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dst),
                                 "refusing it is not licence to delete it");
}

/* The publish is .tmp -> write -> flush -> close -> rename. A refused rename
 * must leave the tree exactly as it was: no record, no .tmp, no claim. A
 * half-written record that survives is a claim the caller never made. */
void test_pru_a_refused_record_write_leaves_nothing_behind(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char rec[VDOG_SD_PATH_MAX + 1u];
    char tmp[VDOG_SD_PATH_MAX + 1u];
    uint64_t prot = 999ull;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(a, 0u);
    one[0] = a;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    pru_pin_path(rec, sizeof(rec), PRU_EVENT_A);
    TEST_ASSERT_TRUE(strlen(rec) > 5u);
    memcpy(tmp, rec, strlen(rec) - 5u);
    memcpy(tmp + (strlen(rec) - 5u), ".json.tmp", 10u);

    FFS_fail_at[FFS_OP_RENAME] = (int)(ffs_call_count(FFS_OP_RENAME) + 1u);
    FFS_fail_rc[FFS_OP_RENAME] = VDOG_SD_DRV_DENIED;
    rc = vdog_pruner_pin(p, PRU_EVENT_A, one, 1u, &prot);
    FFS_fail_at[FFS_OP_RENAME] = 0;
    FFS_fail_rc[FFS_OP_RENAME] = 0;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_CARD, rc,
                                  "the rename is the publication point");
    ASSERT_U64_M(0ull, prot, "a refused publication claims nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, pru_pin_tree_files(&cat),
                                   "no record on the card");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(tmp), "and its .tmp went with it");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->pins_loaded,
                                   "and nothing was folded into the books");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->register_live,
                                   "and no clip was made evictable");

    /* The same claim afterwards, once the card stops refusing: so the failure
     * above is the refusal and not a door that never opens. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, pru_pin_tree_files(&cat),
                                   "exactly one record, at last");
    TEST_ASSERT_NULL(ffs_find(tmp));
}

/* A pin is judged against a ceiling and a lease against a bar. Neither figure
 * exists before the card has been measured, and a threshold nobody measured
 * answers nothing: the doors refuse, and they refuse WITHOUT touching the card
 * - a claim that writes a file before it can judge it is a claim that decides
 * first and reads afterwards. */
void test_pru_a_claim_before_the_card_is_measured_is_refused(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_lease_t hl;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 999ull;
    unsigned snap[FFS_OP_COUNT];
    unsigned total = 0u;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull); /* a second clip: a lease is refused when
                                   * NOTHING ELSE could be evicted, so the
                                   * "the same call goes through" half needs
                                   * something else on the card [B4]         */
    pru_clip_id(a, 0u);
    one[0] = a;

    ffs_counters_snapshot(snap);
    rc = vdog_pruner_pin(p, PRU_EVENT_A, one, 1u, &prot);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc,
                                  "no measurement, no claim [M2]");
    ASSERT_U64_M(999ull, prot, "and the refused call answered nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, pru_pin_tree_files(&cat),
                                   "the refusal wrote no record");
    rc = vdog_pruner_lease_grant(p, a, 60u, 1000ull, &hl);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc,
                                  "no capacity read, no bar to judge against "
                                  "[M2]: PRESSURE is a verdict about a "
                                  "card and this one has never been read");
    total = 0u;
    for (unsigned i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
        total += FFS_calls[i] - snap[i];
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, total,
                                   "a door that refuses asks the card nothing");

    /* Leg 2: the card HAS been mounted by an honest read and THEN starts
     * lying. The refused read takes the figures back while `mounted` stays
     * set from that honest read, so this exercises the other half of both
     * gates: a ceiling, or a bar, built from a volume the card has since
     * refused is not a threshold either [M2]. Same refusals, same zero cards
     * ops.                                                                  */
    pru_pose_volume(PRU_640MIB, PRU_640MIB / 2ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT8(1u, st.accounting_valid);
    FFS_capacity_lie = 1u; /* free := total + 1 */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_RANGE, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    ffs_counters_snapshot(snap);
    rc = vdog_pruner_pin(p, PRU_EVENT_A, one, 1u, &prot);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc,
                                  "figures the card no longer vouches for "
                                  "support no claim [M2]");
    ASSERT_U64_M(999ull, prot, "and that refusal answered nothing either");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, pru_pin_tree_files(&cat),
                                   "and wrote no record");
    rc = vdog_pruner_lease_grant(p, a, 60u, 1000ull, &hl);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc,
                                  "and no lease against a bar nobody holds");
    total = 0u;
    for (unsigned i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
        total += FFS_calls[i] - snap[i];
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, total,
                                   "again: a refusal that asks nothing");
    FFS_capacity_lie = 0u;

    /* Measure the card and the very same calls go through. */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, pru_pin_tree_files(&cat),
                                   "the claim is filed once a ceiling exists");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, a, 60u,
                                                           1000ull, &hl));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_check(p, hl, 1000ull));
}

/* A lease handle is a VALUE the caller keeps: the download that was given one
 * may come back late, after the card was re-seated, after its own lease
 * expired, or after its slot was handed to somebody else. A handle that is not
 * the one currently in the slot answers for nothing - not "live", and above all
 * not "release", which would strip protection from a download in flight. */
void test_pru_a_stale_lease_handle_answers_for_nothing(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_lease_t h1, h2, forged;
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    uint8_t is_prot = 9u;

    prune_up_cfg(p, &cat, 0u, 1u); /* one lease in the world: slot REUSE     */
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, a, 60u,
                                                           1000ull, &h1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_release(p, h1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, b, 60u,
                                                           1000ull, &h2));
    TEST_ASSERT_EQUAL_UINT16(h1.slot, h2.slot); /* the same slot, a new grant */

    /* The late download finally answers with the handle it was given. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_NOT_FOUND,
                                  vdog_pruner_lease_check(p, h1, 1000ull),
                                  "a spent handle is not a live lease [H2]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_NOT_FOUND,
                                  vdog_pruner_lease_release(p, h1),
                                  "nor may it release another lease");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, b, &is_prot));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, is_prot,
                                    "the live download kept its protection");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_check(p, h2, 1000ull));

    /* A handle assembled by hand is a stranger too. */
    forged = h2;
    forged.magic = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_NOT_FOUND,
                          vdog_pruner_lease_check(p, forged, 1000ull));
    forged = h2;
    forged.generation = (uint16_t)(h2.generation + 1u);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_NOT_FOUND,
                          vdog_pruner_lease_check(p, forged, 1000ull));
    forged = h2;
    forged.slot = (uint16_t)((h2.slot + 1u) %
                              (uint16_t)VDOG_PRUNER_LEASE_SLOTS);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_NOT_FOUND,
                          vdog_pruner_lease_check(p, forged, 1000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_check(p, h2, 1000ull));
}

/* Writes a protection record this module did NOT write: `body` is every byte
 * up to (but not including) the CRC field, and the CRC is computed over exactly
 * those bytes. The file therefore vouches for itself whatever `body` claims, so
 * a reader that believes bytes merely because their digest matches cannot hide
 * behind "the CRC was right". */
/* Writes a protection record whose CRC vouches for the bytes before it, so
 * the file is SELF-VOUCHED and the only question left is whether those bytes
 * are the canonical rendering of the claim they restate. Every byte is the
 * module's own grammar - comma, "crc32":"<8 lowercase hex>", quote, brace -
 * because a forgery the loader would refuse for a stray NUL or a missing
 * quote tests the reader's hygiene, not the identity binding this is about. */
static int pru_forge_selfvouched(const char *rec, const char *body)
{
    char buf[384]; /* a record is ~151 B: longer than any path, shorter than
                    * the fake's off-device file cap                        */
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    size_t len = strlen(body);
    size_t at;

    if (len + 12u + VDOG_CRC32_HEX_CHARS + 1u > sizeof(buf)) {
        return -1;
    }
    memcpy(buf, body, len);
    at = len;
    buf[at++] = ',';
    memcpy(buf + at, "\"crc32\":\"", 9u);
    at += 9u;
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)body, len), hex);
    memcpy(buf + at, hex, VDOG_CRC32_HEX_CHARS);
    at += VDOG_CRC32_HEX_CHARS;
    buf[at++] = '"';
    buf[at++] = '}';
    buf[at] = '\0';
    return pub_write_file(rec, (const uint8_t *)buf, (uint32_t)at);
}

/* A record is believed only when it IS the canonical rendering of the claim it
 * restates: sorted ids, one delimiter per pair, lowercase CRC, nothing
 * decorative. Bytes that vouch for themselves - an honest CRC over their own
 * prefix - but are not that rendering are a SECOND GRAMMAR for the same event.
 * Two files could then name one event, the idempotence check would compare two
 * renderings that never match so a "same set" stops meaning the same bytes, and
 * the next pin of the honest set would answer CONFLICT for a claim already
 * filed. */
void test_pru_a_record_that_is_not_the_canonical_rendering_is_refused(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *both[2];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    char rec[VDOG_SD_PATH_MAX + 1u];
    char buf[512];
    char swap[VDOG_SEG_ID_CHARS];
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    uint64_t prot = 999ull;
    uint64_t size = 0ull;
    uint32_t got = 0u;
    vdog_sd_handle_t h;
    char *ids_at;
    char *mark;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    both[0] = a;
    both[1] = b;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, both, 2u,
                                                   &prot));
    ASSERT_U64(2ull * PRU_CLIP_PRICE, prot);
    pru_pin_path(rec, sizeof(rec), PRU_EVENT_A);

    /* The same two clips in the OTHER order, with the CRC recomputed over the
     * tampered prefix: self-vouching, and still not the bytes this module
     * writes for this claim. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_open_recording(seg_sd(), rec, 0u, 0u, &h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(seg_sd(), &h, &size));
    TEST_ASSERT_TRUE(size + 1u < sizeof(buf));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(seg_sd(), &h, (uint8_t *)buf,
                                                (uint32_t)size, &got));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(seg_sd(), &h));
    buf[got] = '\0';
    ids_at = strstr(buf, "\"clip_ids\":[");
    TEST_ASSERT_NOT_NULL(ids_at);
    ids_at += strlen("\"clip_ids\":[");
    TEST_ASSERT_EQUAL_INT_MESSAGE('"', ids_at[0], "a quoted id opens the list");
    TEST_ASSERT_EQUAL_INT_MESSAGE(',', ids_at[VDOG_SEG_ID_CHARS + 2u],
                                  "one delimiter between the pair");
    TEST_ASSERT_EQUAL_INT_MESSAGE('"', ids_at[VDOG_SEG_ID_CHARS + 3u],
                                  "and the second id is quoted too");
    memcpy(swap, ids_at + 1u, VDOG_SEG_ID_CHARS);
    memcpy(ids_at + 1u, ids_at + (VDOG_SEG_ID_CHARS + 4u), VDOG_SEG_ID_CHARS);
    memcpy(ids_at + (VDOG_SEG_ID_CHARS + 4u), swap, VDOG_SEG_ID_CHARS);
    mark = strstr(buf, "],\"crc32\":\"");
    TEST_ASSERT_NOT_NULL_MESSAGE(mark, "the record carries its own CRC field");
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)buf,
                                     (size_t)(mark - buf)), hex);
    memcpy(mark + strlen("],\"crc32\":\""), hex, VDOG_CRC32_HEX_CHARS);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(rec, (const uint8_t *)buf, got));

    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_RANGE, rc,
                                  "not the canonical rendering of the claim "
                                  "of its own claim protects nothing [M3]");
    TEST_ASSERT_EQUAL_UINT8(0u, st.protection_walk_complete);
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->register_live,
                                   "and no register is built over it");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(rec),
                                 "refusing it is not licence to delete it");

    /* Face 2: an id whose CLOSING quote is GONE and one junk byte sits where
     * it belonged. A reader that skipped its own quote check steps over that
     * byte and finds `]` exactly where it wants a list end, so it accepts a
     * record this module could never render - a third grammar for one event,
     * self-vouched by construction. Only the quote check stands in the way. */
    {
        char body[256];

        TEST_ASSERT_TRUE_MESSAGE(
            (size_t)snprintf(body, sizeof(body),
                             "{\"v\":1,\"event_id\":\"%s\",\"clip_count\":1,"
                             "\"clip_ids\":[\"%sx]", PRU_EVENT_A, a) <
                sizeof(body), "the forged body fits");
        TEST_ASSERT_EQUAL_INT(0, pru_forge_selfvouched(rec, body));
    }
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_RANGE, rc,
                                  "an id without its closing quote is not a"
                                  " record, whatever its digest says [M3]");
    TEST_ASSERT_EQUAL_UINT8(0u, st.protection_walk_complete);
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->register_live,
                                   "and no register stands over it");
}

/* A pin is a promise to the caller that its download survives pruning. The
 * card is the only party that can say whether the clip it names EXISTS as the
 * manifest declares, so a claim naming a clip the card does not agree to -
 * absent, tombstone-owned, or media not at the declared sizes - is refused
 * whole with GONE, writes NOTHING, and asks the card for no writes on the way
 * out [T-11][H4]. */
void test_pru_a_claim_the_card_does_not_agree_to_is_refused(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    char file[VDOG_SD_PATH_MAX + 1u];
    char tomb[VDOG_SD_PATH_MAX + 1u];
    char filler[8];
    vdog_pruner_lease_t hl;
    uint64_t prot = 999ull;
    uint8_t is_prot = 9u;
    unsigned snap[FFS_OP_COUNT];
    unsigned writes;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_publish(&cat, 2u, 73ull); /* face 3's honest control, and face 2's
                                   * must stay untouched by face 1's damage  */
    pru_clip_id(a, 0u);
    one[0] = a;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);

    /* Face 1: the manifest still declares the old size, the media do not. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(0,
                                  vdog_catalog_clip_dir_path(&cat, a, dir,
                                                             sizeof(dir)),
                                  "the clip directory this catalog reads");
    TEST_ASSERT_TRUE(strlen(dir) + 16u < sizeof(file));
    strcpy(file, dir);
    strcat(file, "/");
    strcat(file, VDOG_CATALOG_PAYLOAD_NAME);
    memset(filler, 0x5a, sizeof(filler));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0,
                                  pub_write_file(file,
                                                 (const uint8_t *)filler,
                                                 sizeof(filler)),
                                  "the pose: media no longer at the size the "
                                  "manifest declares");

    ffs_counters_snapshot(snap);
    rc = vdog_pruner_pin(p, PRU_EVENT_A, one, 1u, &prot);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_GONE, rc,
                                  "media that are not what the manifest "
                                  "declares are not a clip [H4]");
    ASSERT_U64_M(0ull, prot, "and the refused claim moved nothing");
    writes = FFS_calls[FFS_OP_WRITE] - snap[FFS_OP_WRITE];
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, writes,
                                   "a refused claim writes NOTHING [T-11]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, pru_pin_tree_files(&cat),
                                   "no record, not even a partial one");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, a, &is_prot));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, is_prot,
                                    "and the clip is not protected by a claim "
                                    "that was refused");
    rc = vdog_pruner_lease_grant(p, a, 60u, 1000ull, &hl);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_GONE, rc,
                                  "the lease door asks the same question and "
                                  "gets the same answer [T-12]");

    /* Face 2: a deletion intent above it means it is already doomed. This
     * clip's media are HONEST, so the tombstone is the only difference
     * between this refusal and the acceptance two lines below it - which is
     * what makes the intent the cause rather than the clip.                */
    pru_clip_id(a, 1u);
    one[0] = a;
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_rel_path(&cat, "tombstones", tomb,
                                                   sizeof(tomb)));
    TEST_ASSERT_TRUE(strlen(tomb) + strlen(a) + 8u < sizeof(file));
    strcpy(file, tomb);
    strcat(file, "/");
    strcat(file, a);
    strcat(file, ".json");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_seed_dir(tomb),
                                  "the deletion-intent tree exists");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0,
                                  pub_write_file(file,
                                                 (const uint8_t *)filler,
                                                 sizeof(filler)),
                                  "one intent above this clip");
    ffs_counters_snapshot(snap);
    rc = vdog_pruner_pin(p, PRU_EVENT_A, one, 1u, &prot);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_GONE, rc,
                                  "a tombstone above a clip means it is "
                                  "already being taken [T-11]");
    ASSERT_U64_M(0ull, prot, "moved by zero");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_calls[FFS_OP_WRITE] -
                                       snap[FFS_OP_WRITE],
                                   "and again no write on the way out");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, pru_pin_tree_files(&cat),
                                   "and no record behind it");
    rc = vdog_pruner_lease_grant(p, a, 60u, 1000ull, &hl);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_GONE, rc,
                                  "no lease on a clip already being taken "
                                  "[T-12]");
    /* The counter-proof: take the intent away and the very same claim of the
     * very same clip is accepted, so face 2 refused the INTENT and not a clip
     * this module cannot price. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(seg_sd(), file));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_B, one, 1u,
                                                   &prot));
    ASSERT_U64_M(PRU_CLIP_PRICE, prot,
                 "with the intent gone the same clip is a clip again");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, pru_pin_tree_files(&cat),
                                   "exactly one record for that claim");

    /* Face 3: the same door, the same call, a clip the card DOES agree to. So
     * the refusals above are the card's answer and not a broken door. */
    pru_clip_id(a, 2u);
    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_C, one, 1u,
                                                   &prot));
    ASSERT_U64_M(2ull * PRU_CLIP_PRICE, prot,
                 "two accepted claims, each at the card's own price");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, pru_pin_tree_files(&cat),
                                   "one record per accepted claim, no more");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, a, &is_prot));
    TEST_ASSERT_EQUAL_UINT8(1u, is_prot);
}

/* ---- WORK PACKAGE 3: the pass (§5.2) and FULL (§5.7) ------------------- */

/* [B3] The catalog is an append-order journal: a walk that never reached the
 * end is not evidence that nothing older exists. So a Phase A that parks on
 * its line grant MUST delete nothing at all - the pass advances and comes
 * back, and the only way to take a file is after the end was seen. */
void test_pru_nothing_is_deleted_before_the_journal_has_been_fully_seen(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rep;
    char dir[VDOG_SD_PATH_MAX + 1u];
    char id[VDOG_SEG_ID_CHARS + 1u];
    unsigned snap[FFS_OP_COUNT];
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_publish(&cat, 2u, 73ull);
    pru_model_headroom(p, PRU_NEED_4KIB - PRU_CLIP_PRICE + 1ull);
    pru_reowe_walk(p);

    /* One line of grant against three rows: the walk cannot see the end. */
    p->cfg.scan_lines_budget = 1u;
    ffs_counters_snapshot(snap);
    rc = vdog_pruner_run(p, &rep);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "a parked scan is progress, not a verdict");
    TEST_ASSERT_EQUAL_UINT8(1u, rep.resumed);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.clips_evicted,
                                   "a partial scan deletes NOTHING [B3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.tombstones_written,
                                   "not even an intent is started");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   FFS_calls[FFS_OP_REMOVE] -
                                   snap[FFS_OP_REMOVE],
                                   "and the card was asked to remove nothing");
    TEST_ASSERT_TRUE_MESSAGE(rep.scan_offset > 0ull,
                             "the walk left its offset where it stopped");
    TEST_ASSERT_TRUE_MESSAGE(rep.scanned_lines >= 1u,
                             "and says how far it got");
    for (uint32_t i = 0u; i < 3u; ++i) {
        pru_clip_id(id, i);
        TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, id, dir,
                                                            sizeof(dir)));
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir), "every clip is still here");
    }

    /* The grant comes back and the same call sequence finishes the job. */
    p->cfg.scan_lines_budget = VDOG_PRUNER_DEFAULT_SCAN_LINES;
    rc = vdog_pruner_run(p, &rep);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the resumed pass reaches the bar");
    TEST_ASSERT_TRUE_MESSAGE(rep.clips_evicted >= 1u,
                             "and only now does anything go");
    TEST_ASSERT_TRUE_MESSAGE(rep.headroom_bytes >= rep.need_bytes,
                             "the bar is met");
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_IDLE, (int)rep.state);
}

/* [T-9][B3] The order eviction obeys is (capture_order, clip_id) from the
 * MANIFEST, and a genuine tie - two distinct proven clips sharing one number -
 * is the only thing order_collisions counts. */
void test_pru_the_oldest_clip_goes_first_and_a_tie_breaks_on_the_id(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rep;
    char dir[VDOG_SD_PATH_MAX + 1u];
    char id[VDOG_SEG_ID_CHARS + 1u];
    char first[VDOG_SEG_ID_CHARS + 1u];
    char second[VDOG_SEG_ID_CHARS + 1u];
    const char *low;
    const char *high;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 70ull);  /* the tied pair            */
    pru_publish(&cat, 1u, 70ull);
    pru_publish(&cat, 2u, 69ull);  /* the oldest: goes first   */
    pru_clip_id(first, 0u);
    pru_clip_id(second, 1u);
    low = (strcmp(second, first) < 0) ? second : first;
    high = (strcmp(second, first) < 0) ? first : second;
    pru_model_headroom(p, PRU_NEED_4KIB - (3ull * PRU_CLIP_PRICE) - 4096ull);
    p->cfg.max_deletions = 1u;
    pru_reowe_walk(p);

    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, vdog_pruner_run(p, &rep));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rep.clips_evicted,
                                   "one deletion per grant");
    pru_clip_id(id, 2u);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, id, dir,
                                                        sizeof(dir)));
    TEST_ASSERT_NULL_MESSAGE(ffs_find(dir),
                             "the oldest capture_order went first [T-9]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rep.order_collisions,
                                   "the one genuine tie, counted once [B3]");

    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, vdog_pruner_run(p, &rep));
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, low, dir,
                                                        sizeof(dir)));
    TEST_ASSERT_NULL_MESSAGE(ffs_find(dir),
                             "the tie broke on the smaller clip_id [T-9]");
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, high, dir,
                                                        sizeof(dir)));
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir),
                                 "and its partner is still here");
}

/* [T-10] The intent comes FIRST: if the card will not take the tombstone,
 * this module has no licence to touch a single file. */
void test_pru_a_refused_intent_deletes_nothing(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rep;
    char dir[VDOG_SD_PATH_MAX + 1u];
    char tomb[VDOG_SD_PATH_MAX + 24u];
    char id[VDOG_SEG_ID_CHARS + 1u];
    unsigned snap[FFS_OP_COUNT];
    unsigned hits0;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_publish(&cat, 2u, 73ull);
    pru_model_headroom(p, PRU_NEED_4KIB - PRU_CLIP_PRICE + 1ull);
    p->cfg.max_deletions = 4u;
    pru_reowe_walk(p);

    /* The card will not even open the intent for writing: the bytes never
     * get near it, so no rename can publish them. Path-scoped to the intent's
     * own tmp file, because a case that says "the card refused THIS write"
     * must name the path it refused - and armed so the ruler starts clean.  */
    pru_clip_id(id, 0u);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_rel_path(&cat, "tombstones", tomb,
                                                   sizeof(tomb)));
    strcat(tomb, "/");
    strcat(tomb, id);
    strcat(tomb, ".json.tmp");
    pru_arm(FFS_OP_OPEN, tomb, PUB_CLIPS_PREFIX); /* "did it take files?"   */
    ffs_counters_snapshot(snap);
    hits0 = FFS_count_hits[FFS_OP_REMOVE];
    rc = vdog_pruner_run(p, &rep);
    pru_arm_off();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_TOMBSTONE, rc,
                                  "the pass stops at the refused intent");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rep.tombstone_refused,
                                   "one intent refused, and the pass STOPPED "
                                   "rather than asking the same card again "
                                   "[T-10]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.tombstones_written,
                                   "no intent became durable");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.clips_evicted,
                                   "and NOTHING was deleted [T-10]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.prune_incomplete,
                                   "nothing half-taken either");
    /* The card was asked to remove NOTHING under clips/. The intent writer's
     * own .tmp housekeeping is allowed to move (it is the grammar's residue
     * sweep), so the ruler is scoped to the tree this module may delete.   */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   FFS_count_hits[FFS_OP_REMOVE] - hits0,
                                   "zero removals asked of the clips tree");
    for (uint32_t i = 0u; i < 3u; ++i) {
        pru_clip_id(id, i);
        TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, id, dir,
                                                            sizeof(dir)));
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir), "the tree is intact");
    }
}

/* [B4][T-13] A removal that did not finish keeps its intent: that is exactly
 * the state 1.7's boot replay converges on, so the card is left tellable. */
void test_pru_a_removal_that_did_not_finish_keeps_its_intent(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rep;
    char dir[VDOG_SD_PATH_MAX + 1u];
    char tomb[VDOG_SD_PATH_MAX + 1u];
    char part[VDOG_SD_PATH_MAX + 1u];
    char id[VDOG_SEG_ID_CHARS + 1u];
    const char *one[1];
    uint64_t prot = 0ull;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull); /* the oldest: the one taken */
    pru_publish(&cat, 1u, 72ull);
    pru_publish(&cat, 2u, 73ull);
    /* One candidate, one refusal, one protected skip: every figure pinned
     * below belongs to a named arm of the transaction. Clip 1 carries a
     * half-written frame file (the writer is still filling it: T1's own
     * guard, so it is registered and refused at the last moment); clip 2 is
     * pinned before the walk, so it never enters the register at all.      */
    pru_clip_id(id, 1u);
    pru_clip_path(part, sizeof(part), id, "video.mjpg.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(part, (const uint8_t *)"x", 1u));
    pru_model_headroom(p, PRU_NEED_4KIB - PRU_CLIP_PRICE + 1ull);
    p->cfg.max_deletions = 4u;
    pru_clip_id(id, 2u);
    one[0] = id;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    pru_reowe_walk(p);

    pru_clip_id(id, 0u);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, id, dir,
                                                        sizeof(dir)));
    /* The card refuses the FIRST removal it is asked for under this path,
     * so T3 stops at its first step: the tree is untouched, the intent is
     * durable, and the transaction is incomplete - exactly the state 1.7's
     * replay exists to converge.                                             */
    pru_arm(FFS_OP_REMOVE, dir, NULL);
    rc = vdog_pruner_run(p, &rep);
    pru_arm_off();

    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_NO_EVICTABLE, rc,
                                  "asked, and the only candidate is done with");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rep.tombstones_written,
                                   "the intent was durable [T-13]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.tombstones_retired,
                                   "and could not be retired");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rep.prune_incomplete,
                                   "the removal is incomplete [B4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rep.protected_skips,
                                   "the half-written clip was refused at T1 "
                                   "and counted there [M1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.clips_evicted,
                                   "no clip was reported as taken");
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_rel_path(&cat, "tombstones", tomb,
                                                   sizeof(tomb)));
    strcat(tomb, "/");
    strcat(tomb, id);
    strcat(tomb, ".json");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(tomb),
                                 "the intent STAYS for the boot replay [B4]");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir),
                                 "the directory the card kept is still there");
}

/* [§5.7] FULL is earned by asking, and its consequences are exactly three:
 * the fault code, the shed, and the request that the recorder close what it
 * has open. The pruner never calls into the writer. */
void test_pru_full_asks_for_the_safe_close_and_refuses_new_claims(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rep;
    vdog_pruner_status_t st;
    vdog_pruner_lease_t hl;
    uint8_t admit = 1u;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 0ull;
    unsigned snap[FFS_OP_COUNT];
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(a, 1u);
    one[0] = a;
    pru_eval_ok(p, &st);
    /* Both clips protected: one by a durable claim, one by a live lease. The
     * eligibility question is therefore ASKED and answered "nobody".        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, a, 60u,
                                                           1000ull, &hl));
    pru_clip_id(a, 0u);
    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_B, one, 1u,
                                                   &prot));

    pru_model_headroom(p, PRU_NEED_4KIB - 4096ull);
    rc = vdog_pruner_run(p, &rep);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_NO_EVICTABLE, rc,
                                  "asked, and nobody is eligible");
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_FULL, (int)rep.state);
    TEST_ASSERT_EQUAL_UINT8(1u, rep.shed_work);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, rep.close_active_requested,
                                    "the recorder is asked to close safely");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.clips_evicted,
                                   "and nothing was taken");
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_STRING(VDOG_PRUNER_FAULT_NO_EVICTABLE, st.fault_code);

    /* A FULL pruner takes on no new protection: that is the point of the
     * verdict, and refusing here is what lets the card ever recover.        */
    rc = vdog_pruner_pin(p, PRU_EVENT_C, one, 1u, &prot);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_QUOTA, rc,
                                  "no new claim while the card is FULL");
    rc = vdog_pruner_lease_grant(p, a, 60u, 1000ull, &hl);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_PRESSURE, rc,
                                  "and no new lease");

    /* And the writer's own door answers "no": FULL means the recorder must
     * close what it has open and start nothing new. The pruner ANSWERS this
     * question; it never calls into the writer (§5.7 [B1]).                 */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_admit_segment(p, &admit));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, admit,
                                    "admit_segment answers no while FULL");

    /* Resume is automatic and cheap: ONE capacity ask, no re-walk. */
    {
        const unsigned cap0 = FFS_capacity_calls;

        pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB + 1ull);
        ffs_counters_snapshot(snap);
        pru_eval_ok(p, &st);
        TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_IDLE, (int)st.state);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, FFS_capacity_calls - cap0,
                                       "§5.7: a FULL pruner answers 'not full "
                                       "any more' from ONE capacity ask");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_calls[FFS_OP_READ] -
                                           snap[FFS_OP_READ],
                                       "still full or not: one volume ask, "
                                       "never a re-walk to say so");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_calls[FFS_OP_DIR_OPEN] -
                                           snap[FFS_OP_DIR_OPEN],
                                       "the tree was not opened again");
    }
}

/* [§6.2][M4] The intent the pruner writes must be the bytes 1.7's replay
 * judges - one grammar, one implementation. Pinned byte for byte, including
 * the CRC over the bytes before the CRC field, and every validation face
 * refuses with ZERO driver calls. */
void test_pru_the_intent_the_pruner_writes_is_the_grammars_own_bytes(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    char tomb[VDOG_SD_PATH_MAX + 1u];
    char id[VDOG_SEG_ID_CHARS + 1u];
    char want[512];
    char got[512];
    uint64_t order = 71ull;
    unsigned snap[FFS_OP_COUNT];
    int seen;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_rel_path(&cat, "tombstones", tomb,
                                                   sizeof(tomb)));
    strcat(tomb, "/");
    strcat(tomb, id);
    strcat(tomb, ".json");

    /* The refusals first: nothing may reach the card. */
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_salvage_write_tombstone(seg_sd(), &cat, id,
                                                       "deleted", NULL,
                                                       &order));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_salvage_write_tombstone(seg_sd(), &cat, "../x",
                                                       VDOG_SALVAGE_R_PRUNED,
                                                       NULL, &order));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_salvage_write_tombstone(seg_sd(), &cat, id,
                                                       VDOG_SALVAGE_R_PRUNED,
                                                       "say \"hi\"", &order));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_salvage_write_tombstone(seg_sd(), &cat, id,
                                                       VDOG_SALVAGE_R_PRUNED,
                                                       NULL,
                                                       &(uint64_t){
                                                           VDOG_SEG_UINT53_MAX +
                                                           1ull}));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0u, ffs_any_call_since(snap),
                                  "a validation refusal asks the card nothing");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(tomb), "and writes nothing");

    /* The accepted write, byte for byte. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_salvage_write_tombstone(seg_sd(), &cat, id,
                                                       VDOG_SALVAGE_R_PRUNED,
                                                       NULL, &order));
    TEST_ASSERT_NOT_NULL(ffs_find(tomb));
    seen = pru_read_text(tomb, got, sizeof(got));
    TEST_ASSERT_TRUE_MESSAGE(seen != 0, "the intent is on the card");
    {
        char hex[VDOG_CRC32_HEX_CHARS + 1u];
        int n;

        n = snprintf(want, sizeof(want),
                     "{\"v\":1,\"clip_id\":\"%s\",\"capture_order\":%llu,"
                     "\"reason\":\"pruned\",\"detail\":null", id,
                     (unsigned long long)order);
        TEST_ASSERT_TRUE_MESSAGE((size_t)n < sizeof(want), "the face fits");
        vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)want,
                                         (size_t)n), hex);
        n += snprintf(want + n, sizeof(want) - (size_t)n,
                      ",\"crc32\":\"%s\"}\n", hex);
        TEST_ASSERT_TRUE_MESSAGE((size_t)n < sizeof(want), "the tail fits");
    }
    TEST_ASSERT_EQUAL_STRING_MESSAGE(want, got,
                                     "the pruner's intent IS the grammar the "
                                     "boot reads [M4]");

    /* A pre-existing intent is a documented NO-OP: the bytes on the CARD are
     * re-read after the second call, so this pin cannot be satisfied by a
     * buffer the first read left behind.                                    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_salvage_write_tombstone(seg_sd(), &cat, id,
                                                       VDOG_SALVAGE_R_PRUNED,
                                                       "again", &order));
    memset(got, 0, sizeof(got));
    seen = pru_read_text(tomb, got, sizeof(got));
    TEST_ASSERT_TRUE_MESSAGE(seen != 0, "and it is still there");
    TEST_ASSERT_EQUAL_STRING_MESSAGE(want, got,
                                     "a live intent is not overwritten [M4]");
}

/* The grant, not the card, sets the price: a run that could not finish keeps
 * its place (it stays in Phase B while candidates are registered) and asks
 * the journal nothing again. */
void test_pru_a_run_that_could_not_finish_keeps_its_place(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rep;
    unsigned snap[FFS_OP_COUNT];
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_publish(&cat, 2u, 73ull);
    pru_publish(&cat, 3u, 74ull);
    pru_model_headroom(p, PRU_NEED_4KIB - (4ull * PRU_CLIP_PRICE) - 4096ull);
    p->cfg.max_deletions = 1u;
    pru_reowe_walk(p);

    rc = vdog_pruner_run(p, &rep);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, rc);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rep.clips_evicted, "one per grant");
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_PRUNING, (int)rep.state);

    ffs_counters_snapshot(snap);
    rc = vdog_pruner_run(p, &rep);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, rc);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rep.clips_evicted,
                                   "the next grant takes one MORE");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_calls[FFS_OP_DIR_OPEN] -
                                       snap[FFS_OP_DIR_OPEN],
                                   "no re-open: still Phase B");
    TEST_ASSERT_TRUE_MESSAGE(rep.headroom_bytes < rep.need_bytes,
                             "and the bar is not met yet");
}

/* [T-9] The intent is the point of no return at EVERY boundary the card can
 * refuse it on: opening the tmp, writing it, syncing it, closing it, and
 * renaming it into place. Each face is posed on a fresh tree; each must end
 * with the pass stopped, the refusal counted, and not one file of the clips
 * tree removed. A pruner that deleted first and recorded afterwards would
 * pass four of these five faces and fail none.                              */
void test_pru_no_deletion_past_any_intent_boundary(void)
{
    static const int face[5] = { FFS_OP_OPEN, FFS_OP_WRITE, FFS_OP_SYNC,
                                 FFS_OP_CLOSE, FFS_OP_RENAME };
    static const char *const nm[5] = { "open", "write", "sync", "close",
                                       "rename" };
    char why[72];
    int f;

    /* [R8-#3] ONE seat for the five faces: the module publishes a single
     * live pruner, so each face gets it back and takes it again rather
     * than asking for a second instance beside the first.
     */
    vdog_pruner_t *const p = pru_slot();
    for (f = 0; f < 5; ++f) {
        vdog_catalog_t cat;
        vdog_pruner_report_t rep;
        char dir[VDOG_SD_PATH_MAX + 1u];
        char tomb[VDOG_SD_PATH_MAX + 24u];
        char id[VDOG_SEG_ID_CHARS + 1u];
        unsigned hits0;
        int rc;

        if (f != 0) {
            pru_seat_again(p); /* a boot ends, a fresh one starts        */
        }
        prune_up(p, &cat, NULL);
        pru_publish(&cat, 0u, 71ull);
        pru_publish(&cat, 1u, 72ull);
        pru_publish(&cat, 2u, 73ull);
        pru_model_headroom(p, PRU_NEED_4KIB - PRU_CLIP_PRICE + 1ull);
        p->cfg.max_deletions = 4u;
        pru_reowe_walk(p);

        /* The path the intent's OWN bytes travel on: opened, written,
         * synced and closed as <...>.json.tmp, then renamed out of it. The
         * guard above stats <...>.json, which is a different path, so the
         * refusal can only be met by the write itself.                      */
        pru_clip_id(id, 0u);
        TEST_ASSERT_EQUAL_INT(0, vdog_catalog_rel_path(&cat, "tombstones",
                                                       tomb, sizeof(tomb)));
        strcat(tomb, "/");
        strcat(tomb, id);
        strcat(tomb, ".json.tmp");
        pru_arm(face[f], tomb, PUB_CLIPS_PREFIX);
        hits0 = FFS_count_hits[FFS_OP_REMOVE];
        rc = vdog_pruner_run(p, &rep);
        pru_arm_off();

        (void)snprintf(why, sizeof(why),
                       "the intent was refused at the %s boundary", nm[f]);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_TOMBSTONE, rc, why);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rep.tombstone_refused,
                                       "and the refusal is counted [T-9]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.tombstones_written,
                                       "no intent became durable [T-9]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.clips_evicted,
                                       "NOTHING was deleted [T-9]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.prune_incomplete,
                                       "nothing was half-taken either");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                       FFS_count_hits[FFS_OP_REMOVE] - hits0,
                                       "zero removals of the clips tree");
        pru_clip_id(id, 0u);
        TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, id, dir,
                                                            sizeof(dir)));
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir), "the oldest clip stands");
        TEST_ASSERT_EQUAL_INT(0, vdog_catalog_rel_path(&cat, "tombstones",
                                                       tomb, sizeof(tomb)));
        strcat(tomb, "/");
        strcat(tomb, id);
        strcat(tomb, ".json");
        TEST_ASSERT_NULL_MESSAGE(ffs_find(tomb),
                                 "and no half-written intent is left behind");
    }
}

/* [T-10][B4] A prune that FINISHED leaves the card tellable: the boot replay
 * 1.7 owns must answer CLEAN with zero intents on the card, and the pass's
 * own figures must agree that every intent it wrote it also retired.
 * Teeth: never retire the tombstone and this pin fails (and a cluster leaks
 * for every pruned clip).                                                    */
void test_pru_a_pruned_card_boots_clean(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rep;
    vdog_catalog_t fresh;
    vdog_salvage_t sal;
    vdog_salvage_cfg_t cfg;
    vdog_salvage_report_t R;
    char dir[VDOG_SD_PATH_MAX + 1u];
    char id[VDOG_SEG_ID_CHARS + 1u];
    uint32_t evicted = 0u;
    uint32_t tw = 0u;
    uint32_t tr = 0u;
    int calls = 0;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_publish(&cat, 2u, 73ull);
    pru_publish(&cat, 3u, 74ull);
    pru_model_headroom(p, PRU_NEED_4KIB - (2ull * PRU_CLIP_PRICE) + 1ull);
    pru_reowe_walk(p);

    do {
        rc = vdog_pruner_run(p, &rep);
        evicted += rep.clips_evicted;
        tw += rep.tombstones_written;
        tr += rep.tombstones_retired;
        calls++;
    } while (rc == VDOG_ERR_PRUNER_BUDGET && calls < 16);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the pass reaches the bar");
    TEST_ASSERT_TRUE_MESSAGE(evicted >= 2u, "the short card needed work");
    /* It stopped the INSTANT the bar was met: the last clip's own price is
     * what crossed it, so a pass that deleted one more than it had to would
     * show a headroom at least a clip above the bar.                        */
    TEST_ASSERT_TRUE_MESSAGE(rep.headroom_bytes >= rep.need_bytes,
                             "the bar is met");
    TEST_ASSERT_TRUE_MESSAGE(rep.headroom_bytes < rep.need_bytes +
                              PRU_CLIP_PRICE,
                             "and it stopped at the first figure that met it");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(evicted, tw,
                                   "one intent per clip");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(evicted, tr,
                                   "and every one of them was retired [B4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.prune_incomplete,
                                   "no removal was left incomplete");

    /* The card's own answer, from the module that judges these bytes. */
    vdog_salvage_cfg_default(&cfg);
    cfg.storage_prefix = PRU_ROOT_PREFIX;
    memset(&R, 0, sizeof(R));
    vdog_salvage_init(&sal);
    memset(&fresh, 0, sizeof(fresh));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&fresh, seg_sd(),
                                                     PRU_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_salvage_boot(&sal, seg_sd(), &fresh,
                                                     &cfg, &R));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SALVAGE_VERDICT_CLEAN, (int)R.verdict,
                                  "a clean prune leaves a CLEAN card [B4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, R.tombstones_replayed,
                                   "there was no intent to replay");
    TEST_ASSERT_EQUAL_UINT8(1u, R.mount_allowed);
    {
        uint32_t standing = 0u;

        for (uint32_t i = 0u; i < 4u; ++i) {
            pru_clip_id(id, i);
            TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, id, dir,
                                                                sizeof(dir)));
            if (ffs_find(dir) != NULL) {
                standing++;
            }
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(4u - evicted, standing,
                                       "the card holds exactly what the pass "
                                       "did not take");
    }
}

/* [T-10][B4] A prune that was INTERRUPTED leaves exactly what 1.7's replay
 * converges on: the intent stays, the boot honours it (tombstones_replayed),
 * the half-taken directory does not come back, and the pruned clip's
 * capture_order is never handed out again.                                   */
void test_pru_an_interrupted_prune_converges_on_boot(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rep;
    vdog_catalog_t fresh;
    vdog_salvage_t sal;
    vdog_salvage_cfg_t cfg;
    vdog_salvage_report_t R;
    char dir[VDOG_SD_PATH_MAX + 1u];
    char id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t order = 0ull;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_model_headroom(p, PRU_NEED_4KIB - PRU_CLIP_PRICE + 1ull);
    p->cfg.max_deletions = 1u;
    pru_reowe_walk(p);

    pru_clip_id(id, 0u); /* the oldest: order 71 */
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, id, dir,
                                                        sizeof(dir)));
    pru_arm(FFS_OP_REMOVE, dir, NULL); /* nothing under it may go */
    rc = vdog_pruner_run(p, &rep);
    pru_arm_off();
    TEST_ASSERT_TRUE_MESSAGE(rc != VDOG_OK,
                             "an unfinished transaction never claims success");
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_PRUNING, (int)rep.state);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rep.prune_incomplete,
                                   "the removal did not finish [B4]");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir), "the directory the card kept");

    vdog_salvage_cfg_default(&cfg);
    cfg.storage_prefix = PRU_ROOT_PREFIX;
    memset(&R, 0, sizeof(R));
    vdog_salvage_init(&sal);
    memset(&fresh, 0, sizeof(fresh));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&fresh, seg_sd(),
                                                     PRU_ROOT_PREFIX));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_salvage_boot(&sal, seg_sd(), &fresh,
                                                     &cfg, &R));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, R.tombstones_replayed,
                                   "1.7's replay owns the intent [T-10]");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(dir),
                             "and it finishes what the pass could not");
    TEST_ASSERT_EQUAL_UINT32(0u, R.clips_recovered);

    /* The pruned order is burned: a fresh cursor sits STRICTLY above it. */
    {
        vdog_catalog_t later;

        memset(&later, 0, sizeof(later));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&later, seg_sd(),
                                                         PRU_ROOT_PREFIX));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_reserve_order(&later, &order));
        TEST_ASSERT_TRUE_MESSAGE(order > 71ull,
                                 "a pruned capture_order is never reused");
    }
}

/* [T-14] The grant, not the card, sets the price. The same line budget is
 * spent on a small card and on a card more than three times its size: the
 * driver calls of the parked call must be IDENTICAL per operation class (a
 * pass that re-scanned from byte 0 would pay for the whole card, and the
 * per-class figures are what show it - a total alone cannot [R17 lesson]).
 * And a parked pass must make progress: scan_offset advances call to call,
 * so an equal second call continues from where it stopped.                   */
void test_pru_the_grant_not_the_card_sets_the_price(void)
{
    static const uint32_t n_clips[2] = { 3u, 10u };
    static const int priced[5] = { FFS_OP_OPEN, FFS_OP_READ, FFS_OP_SIZE,
                                   FFS_OP_CLOSE, FFS_OP_STAT };
    unsigned used[2][FFS_OP_COUNT];
    uint32_t i;
    int k;
    int q;

    /* [R8-#3] as above: the two cards are priced through ONE seat,
     * handed back and taken again between them [R7-#1].
     */
    vdog_pruner_t *const p = pru_slot();
    for (k = 0; k < 2; ++k) {
        vdog_catalog_t cat;
        vdog_pruner_report_t rep;
        unsigned snap[FFS_OP_COUNT];
        int rc;

        if (k != 0) {
            pru_seat_again(p);
        }
        prune_up(p, &cat, NULL);
        for (i = 0u; i < n_clips[k]; ++i) {
            pru_publish(&cat, i, 70ull + (uint64_t)i);
        }
        pru_model_headroom(p, PRU_NEED_4KIB - (2ull * PRU_CLIP_PRICE) + 1ull);
        p->cfg.scan_lines_budget = 2u;
        pru_reowe_walk(p);

        ffs_counters_snapshot(snap);
        rc = vdog_pruner_run(p, &rep);
        for (q = 0; q < (int)FFS_OP_COUNT; ++q) {
            used[k][q] = FFS_calls[q] - snap[q];
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                      "two lines of grant cannot see the end");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.clips_evicted,
                                       "and a parked scan deletes NOTHING");
        TEST_ASSERT_TRUE_MESSAGE(rep.scan_offset > 0ull,
                                 "the walk leaves a place to come back to");
        TEST_ASSERT_TRUE_MESSAGE(rep.scanned_lines >= 2u,
                                 "and it says how far it got");

        if (n_clips[k] > 3u) { /* the card big enough to still be parked */
            const uint64_t first = rep.scan_offset;
            const unsigned first_reads = used[k][FFS_OP_READ];

            ffs_counters_snapshot(snap);
            rc = vdog_pruner_run(p, &rep);
            TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, rc);
            TEST_ASSERT_TRUE_MESSAGE(rep.scan_offset > first,
                                     "an equal call CONTINUES from the parked "
                                     "offset rather than starting over [T-14]");
            TEST_ASSERT_EQUAL_UINT_MESSAGE(first_reads,
                                           FFS_calls[FFS_OP_READ] -
                                           snap[FFS_OP_READ],
                                           "the same grant, the same price");
        }
    }
    for (q = 0; q < 5; ++q) {
        TEST_ASSERT_EQUAL_UINT_MESSAGE(used[0][priced[q]],
                                       used[1][priced[q]],
                                       "the walk costs the grant, not the "
                                       "card [T-14]");
    }
}

/* [H2] A deletion is credited ONLY by the volume's own next answer. The tree
 * really loses the files (the fake's removals are real), but the card keeps
 * reporting the bytes it reported before, so the pass may not project a
 * reclaim from the size of what it removed: zero bytes credited, one
 * "reclaim_unreported" per deletion, and no claim that the bar was met.
 * Teeth: crediting the candidate's own allocated figure reddens every pin.  */
void test_pru_a_delete_the_card_does_not_acknowledge_credits_nothing(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rep;
    uint64_t evicted = 0ull;
    uint64_t unreported = 0ull;
    uint64_t reclaimed = 0ull;
    uint64_t headroom = 0ull;
    uint8_t admit = 1u;
    int calls = 0;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 81ull);
    pru_publish(&cat, 1u, 82ull);
    pru_publish(&cat, 2u, 83ull);
    pru_model_headroom(p, PRU_NEED_4KIB - PRU_CLIP_PRICE + 1ull);
    p->cfg.max_deletions = 4u;
    pru_reowe_walk(p);
    /* One honest ask first, so what gets frozen is the figure the card gave
     * for the posed tree and not the helper's measurement pass.            */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_admit_segment(p, &admit));
    TEST_ASSERT_EQUAL_UINT8(0u, admit); /* the bar is NOT met: work is owed */

    FFS_capacity_frozen = 1u; /* the card stops answering the question      */
    do {
        rc = vdog_pruner_run(p, &rep);
        evicted += rep.clips_evicted;
        unreported += rep.reclaim_unreported;
        reclaimed += rep.bytes_reclaimed;
        headroom = rep.headroom_bytes;
        calls++;
    } while (rc == VDOG_ERR_PRUNER_BUDGET && calls < 8);
    FFS_capacity_frozen = 0u;

    TEST_ASSERT_TRUE_MESSAGE(evicted >= 1u,
                            "the removals themselves were not refused");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, reclaimed,
                                     "a delete the card does not acknowledge "
                                     "credits NOTHING [H2]");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(evicted, unreported,
                                     "and every one of them says so [H2]");
    TEST_ASSERT_TRUE_MESSAGE(headroom < rep.need_bytes,
                             "the pass never claims the bar it was not given");
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)VDOG_PRUNER_FULL, (int)rep.state,
                                  "asked, and the card never gave room back");
}

/* [B3] After a deletion the pass has NOT seen the card since, so it may not
 * declare the card hopeless from the register it evicted from: it drops the
 * stale view, answers BUDGET, and the NEXT call re-walks the journal before
 * any further verdict. Teeth: keeping the stale view reddens the BUDGET pin
 * (the pass gives up in one call), and re-walking when it need not reddens
 * the second call's cheapness.                                              */
void test_pru_after_a_deletion_the_pass_asks_the_journal_again(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rep;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    vdog_pruner_status_t st;
    uint64_t prot = 0ull;
    unsigned cap0;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 91ull); /* evictable                              */
    pru_publish(&cat, 1u, 92ull);
    pru_publish(&cat, 2u, 93ull);
    pru_eval_ok(p, &st); /* the claim door answers once the card is known  */
    pru_clip_id(a, 1u);
    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    pru_clip_id(a, 2u);
    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_B, one, 1u,
                                                   &prot));
    /* Far below the bar: taking one clip cannot possibly reach it. */
    pru_model_headroom(p, PRU_NEED_4KIB - (3ull * PRU_CLIP_PRICE) + 1ull);
    p->cfg.max_deletions = 4u;
    pru_reowe_walk(p);

    rc = vdog_pruner_run(p, &rep);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rep.clips_evicted,
                                   "the one eligible clip went");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "short after a deletion: the walk is OWED, "
                                  "not the give-up verdict [B3]");
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_PRUNING, (int)rep.state);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.prune_incomplete,
                                   "the removal that did happen finished");

    /* The next call asks the journal again and only then gives up. */
    cap0 = FFS_capacity_calls;
    rc = vdog_pruner_run(p, &rep);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_NO_EVICTABLE, rc,
                                  "a second look at the card earns FULL");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rep.clips_evicted,
                                   "nothing new was taken on the re-walk");
    TEST_ASSERT_TRUE_MESSAGE(FFS_capacity_calls > cap0,
                             "and it re-asked the card, not its own memory");
}

void test_pru_cpp_smoke(void)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, vdog_pruner_cpp_smoke(),
                                  "the pruner header must stay C++ safe");
}

/* ==========================================================================
 * T-6 - two events naming one clip protect it ONCE, and unpinning one of them
 * keeps the other's claim at exactly the same figure.
 * ========================================================================== */
void test_pru_two_events_naming_one_clip_protect_it_once(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *both[2];
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 12345ull;
    uint8_t is_prot = 9u;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    ASSERT_U64(0ull, st.protected_bytes); /* nothing claimed yet             */

    both[0] = a;
    both[1] = b;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, both, 2u,
                                                   &prot));
    ASSERT_U64_M(2ull * PRU_CLIP_PRICE, prot,
                 "a two-clip event prices both, once each [T-6]");
    /* A SECOND event naming the same two clips moves the figure by ZERO: the
     * refcount rises, the bytes are not added twice (firmware.md §8). */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_B, both, 2u,
                                                   &prot));
    ASSERT_U64_M(2ull * PRU_CLIP_PRICE, prot,
                 "overlapping events SHARE the count [T-6]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, a, &is_prot));
    TEST_ASSERT_EQUAL_UINT8(1u, is_prot);

    /* The figure belongs to the protection books, not to whichever pass
     * happens to be running. This one re-reads the volume and re-runs the row
     * walk (the writer has just named an active clip, which makes the scan
     * owed) while owing NO protection walk - and it reports the same protected
     * total. The bucket reset is a second candidate writer of that figure, and
     * a second writer is how a fully protected card comes to look empty to
     * the ceiling check in vdog_pruner_pin [one fact, one witness].        */
    vdog_pruner_set_active(p, a, 3ull);
    pru_eval_ok(p, &st);
    ASSERT_U64_M(2ull * PRU_CLIP_PRICE, st.protected_bytes,
                 "a pass that owed no walk did not spend the protection");
    TEST_ASSERT_EQUAL_UINT8(1u, st.accounting_valid);
    TEST_ASSERT_EQUAL_UINT8(1u, st.protection_walk_complete);
    vdog_pruner_set_active(p, NULL, 4ull);
    pru_eval_ok(p, &st);
    ASSERT_U64_M(2ull * PRU_CLIP_PRICE, st.protected_bytes,
                 "and the pass after it agrees, from the same records");

    /* Drop one event: the other still names both clips, at the SAME figure. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_unpin(p, PRU_EVENT_A, &prot));
    ASSERT_U64_M(2ull * PRU_CLIP_PRICE, prot,
                 "a clip another event names stays protected [T-6]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, b, &is_prot));
    TEST_ASSERT_EQUAL_UINT8(1u, is_prot);

    /* And the last claim going away leaves exactly what it brought. */
    one[0] = b;
    (void)one;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_unpin(p, PRU_EVENT_B, &prot));
    ASSERT_U64_M(0ull, prot, "leaving with what it brought [T-6]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, b, &is_prot));
    TEST_ASSERT_EQUAL_UINT8(0u, is_prot);

    /* The card now agrees: a completed walk re-folds the same two records and
     * comes to the same nothing. */
    pru_eval_ok(p, &st);
    ASSERT_U64(0ull, st.protected_bytes);
    TEST_ASSERT_EQUAL_UINT8(1u, st.protection_walk_complete);
}

/* ==========================================================================
 * §3 / [M3] - bytes on the card are a record only if the ONE grammar accepts
 * them: the CRC must vouch for the bytes, the bytes must be what the writer
 * would have produced, and the digest NAME must bind the id the file restates.
 * Anything else authorizes nothing and leaves the walk incomplete.
 * ========================================================================== */
void test_pru_a_record_that_is_not_a_record_protects_nothing(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char path[VDOG_SD_PATH_MAX + 1u];
    char foreign[VDOG_SD_PATH_MAX + 1u];
    uint64_t prot = 12345ull;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(a, 0u);
    one[0] = a;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);
    pru_pin_path(path, sizeof(path), PRU_EVENT_A);

    /* (a) the CRC no longer vouches for the bytes. */
    {
        uint8_t bytes[768];
        uint32_t got = 0u;
        vdog_sd_handle_t h;
        uint64_t size = 0ull;

        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_sd_open_recording(seg_sd(), path, 0u, 0u,
                                                     &h));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(seg_sd(), &h, &size));
        TEST_ASSERT_TRUE(size < sizeof(bytes));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_sd_read(seg_sd(), &h, bytes,
                                           (uint32_t)size, &got));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(seg_sd(), &h));
        TEST_ASSERT_EQUAL_UINT32((uint32_t)size, got);
        /* flip the last hex character of the crc field: same length, wrong
         * digest - the record no longer vouches for itself. */
        bytes[got - 2u] = (bytes[got - 2u] == '0') ? '1' : '0';
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, bytes, got));
    }
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_RANGE, rc);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, st.protection_walk_complete,
                                    "a record that does not vouch for itself "
                                    "leaves the walk incomplete [M3]");
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)VDOG_PRUNER_PRUNING, (int)st.state,
                                  "an incomplete walk is not a NO [B1]");
    ASSERT_U64_M(PRU_CLIP_PRICE, st.protected_bytes,
                 "the view stays the last COMPLETELY certified one: the "
                 "claim this event committed before the corruption remains "
                 "(over-protection is the safe direction), and the record "
                 "that does not vouch for itself folds NOTHING new - no "
                 "double credit, no fresh certification [R2-F1][M3]");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "and the walk deletes nothing it cannot read");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->register_live,
                                   "an incomplete walk builds no register");

    /* (b) restore the truth, then put a FOREIGN name in our tree: this module
     * does not delete what it did not write, and it does not walk past it. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    strcpy(foreign, PUB_ROOT_PREFIX);
    strcat(foreign, "protection/events/README.txt");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(foreign, (const uint8_t *)"hi",
                                            2u));
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_RANGE, rc);
    TEST_ASSERT_EQUAL_UINT8(0u, st.protection_walk_complete);
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_PRUNING, (int)st.state);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->register_live,
                                   "a refused walk builds no register [M3]");
    TEST_ASSERT_TRUE_MESSAGE(p->pins_refused >= 1u,
                             "and the refusal is counted, not swallowed");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(foreign),
                                 "a FOREIGN name is not ours to delete [M3]");
    /* The walk stopped at the foreign name, so what it had already folded
     * stays: an incomplete walk may only OVER-protect, never under-protect.
     * A partial figure with accounting_valid == 0 is a partial answer; the
     * dangerous direction would be a clip shown evictable that a record still
     * names, and that is what register_live == 0 refuses here. */
    TEST_ASSERT_TRUE_MESSAGE(st.protected_bytes <= PRU_CLIP_PRICE,
                             "at most the one record it managed to read");
}

/* A-09: a pin record truncated inside any of the MID/LST/END literals
 * must be refused by the protection walk (VDOG_ERR_PRUNER_RANGE, walk
 * incomplete), never read past its length from the uninitialised stack
 * buffer. The full record is re-pinned between cuts. */
void test_pru_truncated_pin_record_is_refused(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char path[VDOG_SD_PATH_MAX + 1u];
    uint8_t full[768];
    uint32_t got = 0u;
    uint64_t prot = 0ull;
    size_t pre_len, mid_len, lst_len, end_len;
    size_t cuts[4];
    unsigned ci;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(a, 0u);
    one[0] = a;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    pru_pin_path(path, sizeof(path), PRU_EVENT_A);
    {
        vdog_sd_handle_t h;
        uint64_t size = 0ull;

        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_sd_open_recording(seg_sd(), path, 0u, 0u,
                                                     &h));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(seg_sd(), &h, &size));
        TEST_ASSERT_TRUE(size < sizeof(full));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_sd_read(seg_sd(), &h, full,
                                           (uint32_t)size, &got));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(seg_sd(), &h));
        TEST_ASSERT_EQUAL_UINT32((uint32_t)size, got);
    }
    /* Literal lengths, from the grammar: PRE is 19 bytes, the event id
     * 36, MID 15, the count 1 digit, LST 13, one clip id quoted, END 11. */
    pre_len = 19u;
    mid_len = 15u;
    lst_len = 13u;
    end_len = 11u;
    TEST_ASSERT_EQUAL_UINT((unsigned)(pre_len + 36u + mid_len + 1u + lst_len +
                                      43u + end_len + 10u),
                           (unsigned)got);
    cuts[0] = pre_len + 36u + 1u;                 /* inside MID          */
    cuts[1] = pre_len + 36u + mid_len + 1u + 1u;  /* inside LST          */
    cuts[2] = pre_len + 36u + mid_len + 1u + lst_len + 43u + 1u; /* in END */
    cuts[3] = got - 2u;                           /* inside the CRC tail */
    for (ci = 0u; ci < 4u; ++ci) {
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, full, (uint32_t)cuts[ci]));
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_RANGE,
                                      vdog_pruner_eval(p, &st),
                                      "a truncated pin record is not a record");
        TEST_ASSERT_EQUAL_UINT8(0u, st.protection_walk_complete);
        TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->register_live,
                                       "a refused walk builds no register");
        /* Restore the full record for the next cut. */
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one,
                                                       1u, &prot));
    }
    pru_eval_ok(p, &st);
}

/* ==========================================================================
 * §5.6 [M3] - a walk that runs out of grant PARKS the open listing and keeps
 * its place. Resuming by entry COUNT would let a record that landed at a
 * skipped position go unseen while the walk still called itself finished, and
 * pruning against a partial view of protection is this stage's named failure.
 * The measurement is the driver's own listing counters: a walk that re-listed
 * from the top paid the whole listing TWICE.
 * ========================================================================== */
void test_pru_the_walk_parks_its_listing_and_keeps_its_place(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 12345ull;
    unsigned open0, read0, close0;
    int rc;

    /* One entry of grant per call: the walk is FORCED to park, which is the
     * shipped door (cfg.dir_entry_budget), not a fault injected around it. */
    prune_up_cfg(p, &cat, 1u, 0u);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);

    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    one[0] = b;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_B, one, 1u,
                                                   &prot));
    ASSERT_U64(2ull * PRU_CLIP_PRICE, prot);

    /* Re-seat the card: that is the production path that drops the whole
     * cached view (pru_protection_reset + every figure it was built from), so
     * the walk below MUST rebuild the protected total from the FILE. There is
     * no test-only reset door, and none is needed. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_card_removed(p));
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    open0 = FFS_calls[FFS_OP_DIR_OPEN];
    read0 = FFS_calls[FFS_OP_DIR_READ];
    close0 = FFS_calls[FFS_OP_DIR_CLOSE];
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "one grant cannot finish a two-record "
                                  "tree [M3]");
    TEST_ASSERT_EQUAL_UINT8(0u, st.protection_walk_complete);
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)VDOG_PRUNER_PRUNING, (int)st.state,
                                  "a parked walk never claims FULL [B1]");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, FFS_calls[FFS_OP_DIR_OPEN] - open0,
                                     "the handle is PARKED, not closed: a "
                                     "resume pays no re-open [M3]");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, FFS_calls[FFS_OP_DIR_READ] - read0,
                                     "and it paid for EXACTLY the entry it was "
                                     "granted, never more");

    /* The next call CONTINUES where it stopped: with the grant restored the
     * walk reaches EOF and both records are priced - from the file, not from
     * a remembered fold, because the map was emptied when this walk started. */
    /* the grant is back for the resumed call */
    p->cfg.dir_entry_budget = VDOG_PRUNER_DEFAULT_DIR_ENTRIES;
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, st.protection_walk_complete,
                                    "a resume that reaches EOF completes");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, FFS_calls[FFS_OP_DIR_OPEN] - open0,
                                     "a resumed walk opens the tree ONCE in "
                                     "total: the resume paid no reopen [M3]");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, FFS_calls[FFS_OP_DIR_CLOSE] - close0,
                                     "and closes it once, at EOF");
    ASSERT_U64(2ull * PRU_CLIP_PRICE, st.protected_bytes);
}

/* ==========================================================================
 * §5.4 - the ceiling is the pressure response for a pin, and a refusal leaves
 * NOTHING behind: zero files, zero protected bytes, the record it read still
 * on the card. Measured as the card's own file count before and after.
 * ========================================================================== */
void test_pru_a_claim_past_the_ceiling_leaves_no_record_behind(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_cfg_t cfg;
    const char *both[2];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 12345ull;
    char rec[VDOG_SD_PATH_MAX + 1u];
    unsigned files;

    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = PRU_CLIP_PRICE; /* one clip's worth, no more   */
    prune_up(p, &cat, &cfg);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    ASSERT_U64(PRU_CLIP_PRICE, st.applied_protected_limit_bytes);

    both[0] = a;
    both[1] = b;
    files = ffs_node_count();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_QUOTA,
                                  vdog_pruner_pin(p, PRU_EVENT_A, both, 2u,
                                                  &prot),
                                  "two clips over a one-clip ceiling is NO");
    ASSERT_U64_M(0ull, prot, "a refused claim moves protected_bytes by zero");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(files, ffs_node_count(),
                                   "and moves the card by nothing at all [M3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, pru_pin_tree_files(&cat),
                                   "the refused event owns no record");
    pru_pin_path(rec, sizeof(rec), PRU_EVENT_A);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(rec), "not under its own name");
    {
        char tmp[VDOG_SD_PATH_MAX + 1u];
        size_t rl = strlen(rec);

        TEST_ASSERT_TRUE(rl >= 5u);
        memcpy(tmp, rec, rl - 5u); /* strip ".json"                        */
        memcpy(tmp + (rl - 5u), ".json.tmp", 10u);
        TEST_ASSERT_NULL_MESSAGE(ffs_find(tmp),
                                 "and left no .tmp residue either");
    }

    /* The half that FITS still works, so the refusal above is the ceiling and
     * not a broken door. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, both, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, pru_pin_tree_files(&cat),
                                   "an accepted claim writes one record");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(rec), "that event's record");
}

/* ==========================================================================
 * §5.4 - same id + the same set is an idempotent no-op; the same id naming a
 * DIFFERENT set is the contract's 409. Because the record has ONE canonical
 * spelling, the caller's ORDER cannot change the answer.
 * ========================================================================== */
void test_pru_the_same_set_is_a_noop_and_another_set_conflicts(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *ab[2];
    const char *ba[2];
    const char *just_a[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 12345ull;
    unsigned files;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);

    ab[0] = a;
    ab[1] = b;
    ba[0] = b;
    ba[1] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, ab, 2u,
                                                   &prot));
    files = ffs_node_count();

    /* The same two clips handed over in the OTHER order: still the same set,
     * still a no-op, still one file. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_pruner_pin(p, PRU_EVENT_A, ba, 2u,
                                                  &prot),
                                  "a set has no order [T-6]");
    ASSERT_U64(2ull * PRU_CLIP_PRICE, prot);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(files, ffs_node_count(),
                                   "an idempotent pin writes nothing new");

    just_a[0] = a;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_CONFLICT,
                                  vdog_pruner_pin(p, PRU_EVENT_A, just_a, 1u,
                                                  &prot),
                                  "the same event naming ANOTHER set is a 409");
    ASSERT_U64(2ull * PRU_CLIP_PRICE, prot); /* the failed call moved nothing */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(files, ffs_node_count(),
                                   "a conflict writes nothing either");

    /* The CARD, not the cache, answered both of those: re-seat it and let a
     * walk rebuild the figure from the records. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_card_removed(p));
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    ASSERT_U64(2ull * PRU_CLIP_PRICE, st.protected_bytes);
}

/* ==========================================================================
 * §5.5 - a lease is a REFUSIBLE grant. The spec's sentence "the pruner refuses
 * a lease when granting it would make the two-bundle requirement
 * unreachable" is arithmetic here: with this clip held out of reach, what
 * Phase A could honestly free instead must still meet the bar. "What it could
 * free" excludes BOTH this clip and anything that has since become protected,
 * because T1 would refuse those - room nobody can reach is not room.
 * ========================================================================== */
void test_pru_a_lease_is_refused_when_nothing_else_is_freeable(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_lease_t ha, hb;
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    uint8_t is_prot = 9u;
    int rc;

    prune_up_cfg(p, &cat, 0u, 0u);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    /* Short of the bar: the card IS under pressure (the frozen predicate). */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT(2u, p->register_live); /* both are freeable now    */

    /* The first grant is honest: this clip out of reach still leaves the
     * OTHER proven candidate, whose price covers the one-byte shortfall. */
    rc = vdog_pruner_lease_grant(p, a, 60u, 1000ull, &ha);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "one candidate covers the shortfall");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, a, &is_prot));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, is_prot,
                                    "a live lease protects [T-11]");

    /* The second cannot be: the only remaining candidate is the clip already
     * leased, and Phase A will not take a leased clip at T1. Granting anyway
     * would strand the recording bar - the spec's refusal, measured. */
    rc = vdog_pruner_lease_grant(p, b, 60u, 1000ull, &hb);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_PRESSURE, rc,
                                  "a grant that strands the bar: refused");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, b, &is_prot));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, is_prot,
                                    "a refused grant protects nothing");

    /* Give the room back and the same grant lands: the answer tracks the
     * arithmetic, not a latch. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_release(p, ha));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, b, 60u,
                                                           1000ull, &hb));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, b, &is_prot));
    TEST_ASSERT_EQUAL_UINT8(1u, is_prot);
}

/* ==========================================================================
 * §5.5 - a lease protects only while it is LIVE, and a handle is good only for
 * the grant it was given: released, expired or reissued, it answers NOT_FOUND
 * rather than acting on a stranger's clip.
 * ========================================================================== */
void test_pru_a_lease_protects_only_while_it_is_live(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_lease_t h, again;
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    uint32_t freed = 99u;
    uint8_t is_prot = 9u;
    unsigned snap[FFS_OP_COUNT];
    unsigned total;
    int rc;

    prune_up_cfg(p, &cat, 0u, 1u); /* one handle at a time in this world    */
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB); /* at the bar, no pressure */
    pru_eval_ok(p, &st);

    /* The ceiling the contract freezes is not negotiable. */
    rc = vdog_pruner_lease_grant(p, a, VDOG_PRUNER_LEASE_MAX_S + 1u,
                                 1000ull, &h);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, rc);

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, a, 60u,
                                                           1000ull, &h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_check(p, h, 1000ull));

    /* Asking whether something is protected costs ZERO card ops: a page
     * emitter asks per row, and a per-row stat walk would make the page
     * unreadable on a slow card. */
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, a, &is_prot));
    TEST_ASSERT_EQUAL_UINT8(1u, is_prot);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, b, &is_prot));
    TEST_ASSERT_EQUAL_UINT8(0u, is_prot);
    total = 0u;
    for (unsigned i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
        total += FFS_calls[i] - snap[i];
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, total,
                                   "the three-source answer asks nothing");

    /* A second lease past the configured cap is refused, not queued. */
    rc = vdog_pruner_lease_grant(p, b, 60u, 1000ull, &again);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_LEASE_LIMIT, rc);

    /* Elapsed, it protects nothing - and says so with the code the contract
     * names, while the slot is still there to be swept. */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_LEASE_EXPIRED,
                          vdog_pruner_lease_check(p, h,
                                                  1000ull +
                                                      61ull * 1000000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_expire(p,
                                                            1000ull +
                                                                61ull *
                                                                1000000ull,
                                                            &freed));
    TEST_ASSERT_EQUAL_UINT32(1u, freed);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, a, &is_prot));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, is_prot,
                                    "an expired lease protects nothing [T-11]");

    /* A handle outlives nothing: released, then reissued onto the same slot,
     * the FIRST handle is dead and cannot touch the new grant's clip. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, a, 60u,
                                                           2000ull, &h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_release(p, h));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_NOT_FOUND,
                          vdog_pruner_lease_check(p, h, 2000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, b, 60u,
                                                           2000ull, &again));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_NOT_FOUND,
                                  vdog_pruner_lease_check(p, h, 2000ull),
                                  "a stale handle aliases nothing [H2]");
    rc = vdog_pruner_lease_release(p, h);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_NOT_FOUND, rc,
                                  "and cannot release one either");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, b, &is_prot));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, is_prot,
                                    "the live grant is untouched by that");
}

/* ==========================================================================
 * §5.3 - "protected" has ONE answer in this module: the page marks, the
 * status buckets and the door a caller asks all come from the same three
 * predicates, and the writer's own clip is never eligible [B4].
 * ========================================================================== */
void test_pru_page_marks_answer_all_three_sources(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_lease_t hl;
    const char *one[1];
    vdog_catalog_entry_t rows[4];
    char live[VDOG_SEG_ID_CHARS + 1u];
    char pin[VDOG_SEG_ID_CHARS + 1u];
    char lease[VDOG_SEG_ID_CHARS + 1u];
    char plain[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 0ull;
    uint8_t is_prot = 9u;
    uint32_t i;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull); /* the writer's in-progress clip           */
    pru_publish(&cat, 1u, 72ull);
    pru_publish(&cat, 2u, 73ull);
    pru_publish(&cat, 3u, 74ull);
    pru_clip_id(live, 0u);
    pru_clip_id(pin, 1u);
    pru_clip_id(lease, 2u);
    pru_clip_id(plain, 3u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);

    vdog_pruner_set_active(p, live, 3ull);
    one[0] = pin;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, lease, 60u,
                                                           1000ull, &hl));

    memset(rows, 0, sizeof(rows));
    strcpy(rows[0].clip_id, plain);
    strcpy(rows[1].clip_id, live);
    strcpy(rows[2].clip_id, pin);
    strcpy(rows[3].clip_id, lease);
    for (i = 0u; i < 4u; ++i) {
        rows[i].protected_ = 9u; /* poisoned: a mark nobody set stays visible */
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_mark_page(p, rows, 4u));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, rows[0].protected_,
                                    "an ordinary clip is evictable");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, rows[1].protected_,
                                    "the writer's active clip never is [B4]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, rows[2].protected_, "a pinned one is");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, rows[3].protected_, "a leased one is");

    /* And the door agrees with the marks, row for row, because it IS them. */
    for (i = 0u; i < 4u; ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p,
                                                             rows[i].clip_id,
                                                             &is_prot));
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(rows[i].protected_, is_prot,
                                        "one fact, one witness");
    }
    /* A nonsense id is not protected, and is not an error either: a page may
     * name a clip the card has never heard of. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, "nope", &is_prot));
    TEST_ASSERT_EQUAL_UINT8(0u, is_prot);
}

/* ==========================================================================
 * firmware.md §2 - the card goes, every lease dies with it, and so does every
 * claim that this module has seen the card. Zero driver calls: a removed card
 * answers nothing, and a pass that believed it would be the bug.
 * ========================================================================== */
void test_pru_a_removed_card_takes_every_lease_and_claim_with_it(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_lease_t hl;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 0ull;
    uint8_t is_prot = 9u;
    unsigned snap[FFS_OP_COUNT];
    unsigned total = 0u;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(a, 0u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, a, 60u,
                                                           1000ull, &hl));

    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_card_removed(p));
    for (unsigned i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
        total += FFS_calls[i] - snap[i];
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, total,
                                   "a removed card is not asked anything");

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, a, &is_prot));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, is_prot,
                                    "the lease died with the card");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_NOT_FOUND,
                          vdog_pruner_lease_check(p, hl, 1000ull));
    /* The record is DURABLE, and that is the point of WP-2: put the same card
     * back and a fresh walk restores exactly the claim it always held. A lease
     * is RAM and dies; a pin is on the card and comes back. */
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_UINT8(1u, st.protection_walk_complete);
    ASSERT_U64_M(PRU_CLIP_PRICE, st.protected_bytes,
                 "a re-seated card re-derives the durable claim [T-6]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, a, &is_prot));
    TEST_ASSERT_EQUAL_UINT8(1u, is_prot);
}

/* ==========================================================================
 * Round 1 closure (independent re-review of a4f55c79): one discriminating
 * case per finding, [R1-F1] .. [R1-F9]. Each is RED on the parent tree (or
 * on a named mutation, disclosed where so) and GREEN here.
 * ========================================================================== */

/* [R1-F1] The protection walk must not skip the record whose PRICING the
 * stat budget interrupted: the dir cursor has already passed that entry, so
 * a resume that only continues the listing reaches EOF with a durable record
 * un-answered and calls the walk complete - and the clip it protects becomes
 * evictable. Three one-clip events; a 10-stat grant pays two records and
 * meets the wall inside the third. */
void test_pru_a_walk_that_ran_out_mid_record_finishes_that_record(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    char c[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 0ull;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_publish(&cat, 2u, 73ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_clip_id(c, 2u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);

    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    one[0] = b;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_B, one, 1u,
                                                   &prot));
    one[0] = c;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_C, one, 1u,
                                                   &prot));
    ASSERT_U64(3ull * PRU_CLIP_PRICE, prot);

    /* Re-seat: the fold map dies with the card, and only the FILE can put
     * it back. One stat grant per call then forces the wall into the price
     * of ONE record (5 + 5 pays two; the third meets stats_left == 0). */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_card_removed(p));
    p->cfg.stat_budget = 10u;
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, rc);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, st.protection_walk_complete,
                                    "a parked walk has not asked everything");

    /* The resume must FINISH the interrupted record before the listing
     * moves on. The parent parks the handle but forgets WHICH record was
     * mid-priced: its resume reads the NEXT entry, finds EOF, completes -
     * and this figure comes out two clips short while the third clip's
     * bytes sit in the evictable register. */
    p->cfg.stat_budget = VDOG_PRUNER_DEFAULT_STAT_BUDGET;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT8(1u, st.protection_walk_complete);
    ASSERT_U64_M(3ull * PRU_CLIP_PRICE, st.protected_bytes,
                 "the record the budget interrupted is one the walk "
                 "may not forget [R1-F1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->register_live,
                                   "and its clip never becomes a candidate");
}

/* [R1-F2] A fresh instance whose §5.4 walk has never COMPLETED holds an
 * EMPTY CACHE, not an empty tree. admit_segment() measures the volume and
 * sets figures_derived, so the old door stood open on an unasked question:
 * one restart could re-fill the quota the card already holds. The pin's
 * idempotent no-op (its record read OK) and the release stay open. */
void test_pru_a_fresh_instance_files_no_claim_before_the_walk_ran(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 999ull;
    uint8_t admit = 9u;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(a, 0u);
    one[0] = a;

    /* The measured volume comes from admit alone - no eval, no walk. */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_admit_segment(p, &admit));
    TEST_ASSERT_EQUAL_UINT8(1u, admit);

    rc = vdog_pruner_pin(p, PRU_EVENT_A, one, 1u, &prot);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc,
                                  "a new claim moves the protected total "
                                  "against a tree nobody has read [R1-F2]");
    ASSERT_U64_M(0ull, prot, "the refusal moves the figure by nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, pru_pin_tree_files(&cat),
                                   "and writes no record");

    /* The completed walk opens the door: the same call now passes, so the
     * refusal above is the walk and nothing else. */
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT8(1u, st.protection_walk_complete);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);
    TEST_ASSERT_EQUAL_UINT(1u, pru_pin_tree_files(&cat));
}

/* [R1-F3] A completed deletion must leave the books at the SAME instant the
 * card gave the bytes back. The parent subtracted the clip from the rolling
 * bucket only AFTER re-reading the volume and re-deriving the identity, and
 * it returned EARLY from both of those steps - so on the very path where the
 * card takes the files and then refuses the credit read, the register kept
 * the entry and the bucket kept a clip the card no longer holds: a deleted
 * clip still in the books, forever, until some later pass happened to reach
 * T5. Two legs: (1) the ordinary two-clip payment (a lock - the parent also
 * passes it, and it keeps "refuse to credit" from becoming "refuse to let
 * go"); (2) THE FINDING: arm the fake so the first successful removal makes
 * the following fs_capacity refuse. The parent leaves rolling_bytes at one
 * clip's price and register_live at 1; the fix has already let both go
 * before it asks the card anything. */
void test_pru_the_books_let_go_of_every_clip_the_card_gave_back(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_report_t rp;
    char dir[VDOG_SD_PATH_MAX + 1u];
    char id[VDOG_SEG_ID_CHARS + 1u];
    const uint64_t pool_want = PRU_NEED_4KIB + 30000ull;
    /* Margin law for leg 1: the residue (journal + trees + FS) costs
     * ~20.5 KiB once both clips are gone, and ONE clip (16 KiB) must NOT be
     * enough - so the margin sits between: over the residue short so the
     * pass needs two clips, under residue+clip so two clips DO reach the
     * bar. Both figures are MEASURED here, never remembered.               */
    uint64_t pool = pool_want;
    uint64_t total;
    uint64_t short_by;
    uint64_t rolling_before;
    int rc;

    while ((pool % 17ull) != 0ull) {
        pool++;
    }
    total = (pool / 17ull) * 20ull; /* floor(total * 0.85) == pool exactly   */
    ASSERT_U64_M(pool, pru_expected_pool(total),
                 "the posed card holds the pool named");

    prune_up_cfg(p, &cat, 0u, 0u); /* default grants, no leases            */
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_model_volume(total, 0ull); /* free is the card's own live nodes      */
    pru_eval_ok(p, &st);

    /* Pose preconditions: short, but by less than the two clips can pay. */
    TEST_ASSERT_TRUE_MESSAGE(st.headroom_bytes < st.need_bytes,
                             "the posed card is short of the bar");
    short_by = st.need_bytes - st.headroom_bytes;
    TEST_ASSERT_TRUE_MESSAGE(short_by < 2ull * PRU_CLIP_PRICE,
                             "and the two clips CAN cover the shortfall");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, p->register_live,
                                   "both are proven candidates");

    rc = vdog_pruner_run(p, &rp);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "one grant pays BOTH clips and the bar "
                                  "comes back [R1-F3]");
    TEST_ASSERT_EQUAL_UINT(2u, rp.clips_evicted);

    /* The identity re-checks against what the card NOW holds. If either
     * deleted clip still sat in the rolling bucket this would be RANGE or
     * a lying non-zero figure, never zero. */
    pru_eval_ok(p, &st);
    ASSERT_U64_M(0ull, p->rolling_bytes,
                 "the books hold nothing the card no longer does [R1-F3]");
    ASSERT_U64(0ull, st.protected_bytes);

    /* ---- leg 2: THE FINDING. Fresh world; the credit read refuses right
     * after the card takes the tree. The parent runs T4/T5 AFTER the
     * removal and returns early from BOTH: the deleted clip stays booked. */
    prune_up_cfg(p, &cat, 0u, 0u);
    pru_publish(&cat, 0u, 81ull);
    pru_model_volume(total, 0ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->register_live,
                                   "one proven candidate in this world");
    TEST_ASSERT_TRUE_MESSAGE(st.headroom_bytes < st.need_bytes,
                             "and this card is still short");
    rolling_before = p->rolling_bytes;
    ASSERT_U64_M(PRU_CLIP_PRICE, rolling_before,
                 "the pose: the clip is booked before the pass");
    pru_clip_id(id, 0u);
    (void)pru_clip_path(dir, sizeof(dir), id, "");
    FFS_capacity_fail_after_remove = 1u; /* fs_capacity faults after a
                                          * removal succeeds [see fake_fs]  */
    rc = vdog_pruner_run(p, &rp);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_CARD, rc,
                                  "the card took the tree and then refused "
                                  "the credit read [R1-F3 pose]");
    TEST_ASSERT_EQUAL_UINT(1u, rp.clips_evicted);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(dir),
                             "the tree really did leave the card");
    TEST_ASSERT_EQUAL_UINT8(1u, p->state == VDOG_PRUNER_FAULT);
    /* THE PIN: at the instant the card gave the bytes back the books let go,
     * whatever the credit read then answered. The parent is red here: it is
     * still PRU_CLIP_PRICE, a clip the card no longer holds.               */
    ASSERT_U64_M(0ull, p->rolling_bytes,
                 "a deleted clip is not in the books, even when the credit "
                 "read faults behind it [R1-F3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->register_live,
                                   "and the answered-and-gone entry left the "
                                   "register with it [R1-F3]");
    /* No credit was taken for a read that refused [H2 stays true]. */
    ASSERT_U64(0ull, rp.bytes_reclaimed);
}

/* [R1-F4] Eight candidates the CARD refused (.part residue) must not be
 * mistaken for "the card is full". They are the oldest K, so they wall the
 * register at an answered batch while a clean ninth waits behind them. */
void test_pru_an_answered_batch_never_becomes_the_whole_card(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_report_t rp;
    char id[VDOG_SEG_ID_CHARS + 1u];
    char path[VDOG_SD_PATH_MAX + 1u];
    unsigned i;
    int rc;

    prune_up(p, &cat, NULL); /* the register is the frozen oldest-K        */
    for (i = 0u; i < 9u; ++i) {
        pru_publish(&cat, i, 71ull + (uint64_t)i);
    }
    for (i = 0u; i < 8u; ++i) { /* the eight OLDEST carry writer residue    */
        pru_clip_id(id, i);
        pru_clip_path(path, sizeof(path), id, "video.mjpg.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"x",
                                                1u));
    }
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT(8u, p->register_live); /* K answered, ninth unsee */

    rc = vdog_pruner_run(p, &rp);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "eight card-refused candidates are not a "
                                  "verdict: go and look again [R1-F4]");
    TEST_ASSERT_EQUAL_UINT(8u, rp.protected_skips);
    TEST_ASSERT_EQUAL_UINT(0u, rp.clips_evicted);

    /* The continuation scan skips what it already ASKED and reaches the
     * clean ninth. The parent re-registers the same eight forever and its
     * FIRST call above already answered FULL. */
    rc = vdog_pruner_run(p, &rp);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rp.clips_evicted,
                                   "the ninth clip BEHIND the answered batch "
                                   "becomes reachable [R1-F4]");
    pru_clip_id(id, 8u);
    pru_clip_path(path, sizeof(path), id, "video.mjpg");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path), "and it really left the card");
}

/* [R1-F5] The re-entrancy latch must BE the take, not a look-then-set. The
 * observable consequence: two PIN doors racing with a quota of exactly one
 * clip may BOTH pass the ceiling test while each is still inside the other's
 * proof, and the card ends up holding two durable records the quota says can
 * not coexist - while protected_bytes, the figure the writer judges FULL
 * against, lies. The pin door is the one with real work inside the latch (a
 * tmp+rename record write through the driver), so a check-then-set window is
 * long enough for the scheduler to fall into. Host-only: the embedded app is
 * build-only [M6]. */
#ifndef ESP_PLATFORM
#include <pthread.h>
#include <sched.h> /* sched_yield(): spins hand the quantum back [WP-2]      */

typedef struct {
    vdog_pruner_t *p;
    const char *id;
    const char *event;
    unsigned *violations;   /* shared: touched only through __atomic ops    */
} r1_race_t;

static void *r1_grant_worker(void *arg)
{
    r1_race_t *r = (r1_race_t *)arg;
    const char *ids[1];
    uint64_t prot;
    unsigned i;

    ids[0] = r->id;
    for (i = 0u; i < 4000u; ++i) {
        int pr = vdog_pruner_pin(r->p, r->event, ids, 1u, &prot);

        if (pr == VDOG_OK) { /* the DIRECT witness: the applied quota is one
                              * clip, so two live claims - visible in the
                              * figure the ceiling was supposed to bound -
                              * mean the latch was a look, not a take.
                              * [R2-F5] Both figures are read with an atomic
                              * load and the counter is bumped with an atomic
                              * add: the observation this case judges by has
                              * to be well-defined while the other door is
                              * writing underneath it.                      */
            const uint64_t seen = __atomic_load_n(&r->p->protected_bytes,
                                                  __ATOMIC_ACQUIRE);
            const uint64_t cap =
                __atomic_load_n(&r->p->applied_protected_limit_bytes,
                                __ATOMIC_ACQUIRE);

            if (seen > cap) {
                (void)__atomic_add_fetch(r->violations, 1u,
                                         __ATOMIC_RELAXED);
            }
            (void)vdog_pruner_unpin(r->p, r->event, &prot);
        }
    }
    return NULL;
}
#endif /* !ESP_PLATFORM */

void test_pru_two_pin_doors_never_stand_inside_the_pruner_together(void)
{
#ifndef ESP_PLATFORM
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_cfg_t cfg;
    r1_race_t ra, rb;
    static char ia[VDOG_SEG_ID_CHARS + 1u];
    static char ib[VDOG_SEG_ID_CHARS + 1u];
    static unsigned violations;
    pthread_t ta, tb;

    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = PRU_CLIP_PRICE; /* the quota is ONE clip       */
    pru_up_cfg(p, &cat, 8u, &cfg);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(ia, 0u);
    pru_clip_id(ib, 1u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st); /* the walk ran: new claims are admissible [F2]   */
    ASSERT_U64_M(PRU_CLIP_PRICE, p->applied_protected_limit_bytes,
                 "the posed quota admits exactly one clip");

    __atomic_store_n(&violations, 0u, __ATOMIC_RELAXED);
    ra.p = rb.p = p;
    ra.id = ia; rb.id = ib;
    ra.event = PRU_EVENT_A; rb.event = PRU_EVENT_B;
    ra.violations = rb.violations = &violations;

    TEST_ASSERT_EQUAL_INT(0, pthread_create(&ta, NULL, r1_grant_worker, &ra));
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&tb, NULL, r1_grant_worker, &rb));
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);

    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   __atomic_load_n(&violations,
                                                   __ATOMIC_ACQUIRE),
                                   "two doors never occupy the pruner at "
                                   "once: the take IS the check [R1-F5]");
#else
    /* Build-only target: no threads exist here to race. */
    TEST_ASSERT_EQUAL_INT(1, 1);
#endif /* !ESP_PLATFORM */
}

/* [R2-F5] round-2 finding 4 named the OTHER pair of doors: the pass (which
 * deletes) and the lease door (which refuses a deletion), at the FINAL GUARD.
 * Both take the latch and both ask the card - the pass through T1's guard,
 * the lease through pru_prove_clip() - so the only legal orders are "the
 * lease landed first and the pass refused that clip" and "the pass deleted
 * it first and the grant answered GONE". A grant that comes back OK for
 * bytes a pass of this same storm already deleted is a door that read the
 * pruner from outside the section: the lease was LIVE (granted, unreleased,
 * and run() cannot expire one - it takes no clock) while the card lost the
 * clip. Synchronized throughout as the finding asks: every shared figure is
 * touched with __atomic ops, and each witness is taken by the worker whose
 * own act it judges. Host-only: the embedded app is build-only [M6].      */
#ifndef ESP_PLATFORM
typedef struct {
    vdog_pruner_t *p;
    const char *clip_id;   /* the clip the lease door hammers             */
    const char *media;     /* that clip's payload on the card             */
    const char *dir;       /* that clip's directory on the card           */
    unsigned *violations;  /* shared: grants that vouched for dead bytes  */
    unsigned *illegal;     /* shared: pass verdicts no door may answer    */
    unsigned *granted;     /* shared: grants answered OK (non-vacuity)    */
    unsigned *evicted;     /* shared: clips a pass of this storm deleted  */
    unsigned *gone;        /* shared: the leased clip's bytes left the card*/
    unsigned iters;
    uint64_t now_us;
} r2_door_race_t;

static volatile int r2_illegal_rc; /* one pass verdict outside the legal set*/
static volatile unsigned long long r2_last_head; /* last pass's own figures  */
static volatile unsigned long long r2_last_need;
static volatile int r2_last_state;                /* for the failure message  */
static volatile unsigned r2_last_ev;
static volatile unsigned r2_tries; /* latch retries the pass had to pay     */
static volatile unsigned r2_both_ever; /* a grant and a deletion were true
                                        * at the same instant, each worker's
                                        * own observation of the other's flag */

/* The lease door. It touches NOTHING but the pruner's own latched doors and
 * two atomic flags: the card is read only by the PASS thread, which is the
 * only thread that mutates it, so this worker never inspects a node another
 * thread is writing - the finding's unsynchronised observation is not
 * reproduced by the very witness that judges it.                           */
static void *r2_lease_storm(void *arg)
{
    r2_door_race_t *r = (r2_door_race_t *)arg;
    unsigned i;

    for (i = 0u; i < r->iters; ++i) {
        vdog_pruner_lease_t lease;
        const int rc = vdog_pruner_lease_grant(r->p, r->clip_id, 60u,
                                               r->now_us, &lease);

        if (rc == VDOG_OK) {
            (void)__atomic_add_fetch(r->granted, 1u, __ATOMIC_RELAXED);
            if (__atomic_load_n(r->evicted, __ATOMIC_ACQUIRE) != 0u) {
                (void)__atomic_store_n(&r2_both_ever, 1u, __ATOMIC_RELEASE);
            }
            /* The witness: a grant vouches that this clip's bytes are safe
             * to keep. If the pass deleted them while this grant stood, the
             * two doors read the pruner apart.                              */
            if (__atomic_load_n(r->gone, __ATOMIC_ACQUIRE) != 0u) {
                (void)__atomic_add_fetch(r->violations, 1u,
                                         __ATOMIC_RELAXED);
            }
            (void)vdog_pruner_lease_release(r->p, lease);
        }
    }
    return NULL;
}

/* The pass. It is the thread that deletes, so it is also the only thread
 * allowed to look at the card: its own act, its own read, no writer running
 * underneath it. */
static void *r2_pass_storm(void *arg)
{
    r2_door_race_t *r = (r2_door_race_t *)arg;
    unsigned i;
    unsigned spins = 0u;

    /* Rendezvous: the lease door answers at least once before the first
     * byte is deleted, so the overlap below is arranged, not hoped for.    */
    while (__atomic_load_n(r->granted, __ATOMIC_ACQUIRE) == 0u &&
           ++spins < 2000000u) {
        /* spin */
    }
    for (i = 0u; i < r->iters; ++i) {
        vdog_pruner_report_t rp;
        int rc;

        unsigned tries = 0u;

        memset(&rp, 0, sizeof(rp)); /* a refusal may answer before filling  */
        do {
            rc = vdog_pruner_run(r->p, &rp);
        } while (rc == VDOG_ERR_PRUNER_STATE && ++tries < 400u);
        /* Retrying a held latch is what the route does; without it the lease
         * storm could starve the pass out of this case and the witness would
         * judge a storm that never overlapped.                              */
        (void)__atomic_add_fetch(&r2_tries, tries, __ATOMIC_RELAXED);

        /* Legal parked/finished answers only: OK, its grant ran out (BUDGET)
         * or the card has nothing left to free (NO_EVICTABLE), or the latch
         * was held (STATE) - which is THIS latch working. Anything else is
         * a verdict no door may answer, counted the same way.              */
        if (rc != VDOG_OK && rc != VDOG_ERR_PRUNER_BUDGET &&
            rc != VDOG_ERR_PRUNER_NO_EVICTABLE &&
            rc != VDOG_ERR_PRUNER_STATE) {
            (void)__atomic_add_fetch(r->illegal, 1u, __ATOMIC_RELAXED);
            (void)__atomic_store_n(&r2_illegal_rc, rc, __ATOMIC_RELAXED);
        }
        (void)__atomic_store_n(&r2_last_head, rp.headroom_bytes,
                               __ATOMIC_RELAXED);
        (void)__atomic_store_n(&r2_last_need, rp.need_bytes,
                               __ATOMIC_RELAXED);
        (void)__atomic_store_n(&r2_last_state, (int)rp.state,
                               __ATOMIC_RELAXED);
        (void)__atomic_store_n(&r2_last_ev, (unsigned)rp.clips_evicted,
                               __ATOMIC_RELAXED);
        if (rp.clips_evicted != 0u) {
            (void)__atomic_add_fetch(r->evicted, (unsigned)rp.clips_evicted,
                                     __ATOMIC_RELAXED);
            if (__atomic_load_n(r->granted, __ATOMIC_ACQUIRE) != 0u) {
                (void)__atomic_store_n(&r2_both_ever, 1u, __ATOMIC_RELEASE);
            }
        }
        if (ffs_find(r->media) == NULL) {
            (void)__atomic_store_n(r->gone, 1u, __ATOMIC_RELEASE);
        }
    }
    return NULL;
}
#endif /* !ESP_PLATFORM */

void test_pru_a_pass_and_the_lease_door_never_read_the_pruner_apart(void)
{
#ifndef ESP_PLATFORM
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_report_t rp;
    static unsigned violations;
    static unsigned illegal;
    static unsigned granted;
    static unsigned evicted;
    static unsigned gone;
    static char ic[VDOG_SEG_ID_CHARS + 1u];
    static char media[VDOG_SD_PATH_MAX + 1u];
    static char cdir[VDOG_SD_PATH_MAX + 1u];
    r2_door_race_t lr, pr;
    pthread_t tl, tp;
    unsigned calls;
    unsigned i;
    int rc;

    /* (a) The card CAN be made to delete, and this case can see it. A storm
     * that never evicted anything would leave the witness in (b) green no
     * matter what the latch did, so one funded pass is asked to complete a
     * real deletion first, with no thread in existence.                     */
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    calls = 0u;
    do {
        memset(&rp, 0, sizeof(rp));
        rc = vdog_pruner_run(p, &rp);
        calls++;
    } while (rp.clips_evicted == 0u && calls < 8u);
    {
        char am[160];

        snprintf(am, sizeof(am),
                 "rc=%d calls=%u ev=%u: a funded pass really does delete on "
                 "this card, and a storm that could evict nothing tested "
                 "nothing", rc, calls, (unsigned)rp.clips_evicted);
        TEST_ASSERT_TRUE_MESSAGE(rp.clips_evicted > 0u, am);
    }

    /* (b) The pair the finding named: vdog_pruner_run() against
     * vdog_pruner_lease_grant() at its final guard. Six clips, the leased
     * one the YOUNGEST, so the pass reaches it last and the two doors
     * overlap over the whole tail of the eviction order. Eviction is
     * judged by the CARD; a pass whose grant ran out inside the driver
     * parks with BUDGET, which is the honest answer, so no report figure
     * is demanded anywhere below.                                           */
    prune_up(p, &cat, NULL);
    for (i = 0u; i < 6u; ++i) {
        pru_publish(&cat, i, 71ull + (uint64_t)i);
    }
    pru_clip_id(ic, 5u);
    pru_clip_path(media, sizeof(media), ic, "video.mjpg");
    (void)snprintf(cdir, sizeof(cdir), "%s%s", PUB_CLIPS_PREFIX, ic);
    {
        char pm[192];

        snprintf(pm, sizeof(pm),
                 "the leased clip's payload is on the card at the name this "
                 "case asks about (%s)", media);
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(media), pm);
    }
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st); /* figures derived: the lease door may answer now  */
    /* Short by a byte in the COMPUTED pose, where free is what the card's
     * own live nodes add up to: that is the only shape in which a delete
     * moves the volume figure, so the pass stays honest about the identity
     * instead of calling its own bytes a lie (a fixed posed-free pose makes
     * the first deletion break the accounting and the pass then answers OK
     * with nothing to do - which is how this leg first went red). The grant
     * is the honest per-deletion floor, so one call completes one deletion
     * and parks: the overlap runs over many calls.                          */
    pru_model_headroom(p, PRU_NEED_4KIB - 1ull);
    p->cfg.stat_budget = VDOG_PRUNER_DELETE_MIN_STATS;

    __atomic_store_n(&violations, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&illegal, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&granted, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&evicted, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gone, 0u, __ATOMIC_RELAXED);
    r2_illegal_rc = 0;
    lr.p = pr.p = p;
    lr.clip_id = ic;
    lr.media = pr.media = media;
    lr.dir = pr.dir = cdir;
    lr.now_us = 500ull;
    lr.violations = pr.violations = &violations;
    lr.illegal = pr.illegal = &illegal;
    lr.granted = pr.granted = &granted;
    lr.evicted = pr.evicted = &evicted;
    lr.gone = pr.gone = &gone;
    lr.iters = 400u;
    pr.iters = 400u;
    r2_tries = 0u;

    /* The lease door starts first and the pass does not begin deleting
     * until it has answered once: the overlap is a rendezvous, not a
     * coincidence of scheduling.                                            */
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&tl, NULL, r2_lease_storm, &lr));
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&tp, NULL, r2_pass_storm, &pr));
    pthread_join(tl, NULL);
    pthread_join(tp, NULL);

    /* Both halves of non-vacuity, from the workers themselves: a storm that
     * granted nothing, and a storm in which nothing was ever deleted, could
     * each report zero violations with the latch doing nothing at all.      */
    {
        char nm[256];

        snprintf(nm, sizeof(nm),
                 "grants=%u evicted=%u gone=%u illegal=%u last_rc=%d "
                 "ev=%u head=%llu need=%llu state=%d tries=%u",
                 (unsigned)__atomic_load_n(&granted, __ATOMIC_ACQUIRE),
                 (unsigned)__atomic_load_n(&evicted, __ATOMIC_ACQUIRE),
                 (unsigned)__atomic_load_n(&gone, __ATOMIC_ACQUIRE),
                 (unsigned)__atomic_load_n(&illegal, __ATOMIC_ACQUIRE),
                 (int)r2_illegal_rc, (unsigned)r2_last_ev,
                 (unsigned long long)r2_last_head,
                 (unsigned long long)r2_last_need, (int)r2_last_state,
                 (unsigned)r2_tries);
        TEST_ASSERT_TRUE_MESSAGE(
            __atomic_load_n(&granted, __ATOMIC_ACQUIRE) > 0u, nm);
        TEST_ASSERT_TRUE_MESSAGE(
            __atomic_load_n(&evicted, __ATOMIC_ACQUIRE) > 0u, nm);
        /* And the two facts must have been simultaneously true at some
         * point: the pass deleted while the lease door was open.            */
        TEST_ASSERT_TRUE_MESSAGE(
            __atomic_load_n(&r2_both_ever, __ATOMIC_ACQUIRE) != 0u, nm);
    }
    {
        char vm[192];

        snprintf(vm, sizeof(vm),
                 "grants=%u evicted=%u gone=%u violations=%u illegal=%u "
                 "last_rc=%d",
                 (unsigned)__atomic_load_n(&granted, __ATOMIC_ACQUIRE),
                 (unsigned)__atomic_load_n(&evicted, __ATOMIC_ACQUIRE),
                 (unsigned)__atomic_load_n(&gone, __ATOMIC_ACQUIRE),
                 (unsigned)__atomic_load_n(&violations, __ATOMIC_ACQUIRE),
                 (unsigned)__atomic_load_n(&illegal, __ATOMIC_ACQUIRE),
                 (int)r2_illegal_rc);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(
            0u, __atomic_load_n(&violations, __ATOMIC_ACQUIRE), vm);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(
            0u, __atomic_load_n(&illegal, __ATOMIC_ACQUIRE), vm);
    }
#else
    /* Build-only target: no threads exist here to race. */
    TEST_ASSERT_EQUAL_INT(1, 1);
#endif /* !ESP_PLATFORM */
}

/* [R1-F6][R2-F6] A stat grant below what ONE deletion really costs is a
 * livelock configuration - and "what it really costs" is a fact about the
 * DRIVER, not about the asks this module happens to charge itself. T0's proof
 * is five pru_stat() asks PLUS the manifest stat vdog_catalog_manifest_probe()
 * asks on its own, T1's guard asks three more and the post-delete re-look
 * asks one: TEN, counted here with FFS_calls[FFS_OP_STAT]. Round 1 said
 * eight (it did not count the probe's stat), this round's first draft said
 * nine (it did not count the re-look) - the card's own counter settled it,
 * which is the whole point of counting it here. RE-PINNED, same case. */
void test_pru_init_refuses_a_grant_that_cannot_finish_a_deletion(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rp;
    vdog_pruner_cfg_t cfg;
    unsigned snap[FFS_OP_COUNT];
    unsigned asked;
    uint32_t bad;
    int rc;

    /* (a) the refused band: everything below ONE honest deletion. */
    prune_up(p, &cat, NULL);
    for (bad = 1u; bad < VDOG_PRUNER_DELETE_MIN_STATS; ++bad) {
        memset(&cfg, 0, sizeof(cfg));
        cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;
        cfg.stat_budget = bad;
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG,
                                      vdog_pruner_init(p, seg_sd(), &cat,
                                                       &cfg),
                                      "a grant that parks in T1 forever is a "
                                      "config, not a contract [R2-F6]");
    }
    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;
    cfg.stat_budget = VDOG_PRUNER_DELETE_MIN_STATS + 1u; /* [R2-F6]: one
        * above the MEASURED floor - the floor grew when the manifest-probe
        * stats became charged, and a pose that hard-codes the old figure
        * silently tests acceptance of a number the rule now refuses.      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_init(p, seg_sd(), &cat, &cfg));

    /* (b) the accepted floor carries one deletion, and the CALL never asks
     * the driver for more than the cap it was handed. */
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_model_headroom(p, PRU_NEED_4KIB - 1ull);
    /* the floor itself */
    p->cfg.stat_budget = VDOG_PRUNER_DELETE_MIN_STATS;
    ffs_counters_snapshot(snap);
    rc = vdog_pruner_run(p, &rp);
    asked = FFS_calls[FFS_OP_STAT] - snap[FFS_OP_STAT];
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rp.clips_evicted,
                                   "the accepted floor completes a deletion");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNER_DELETE_MIN_STATS, asked,
                                   "the honest floor counted on the driver, "
                                   "not on a flag this module could fudge "
                                   "[R2-F6]");
    /* The single clip the world holds IS gone and the card itself reported
     * the credit (T4), so the pass that re-measured the volume and derived
     * need-from-itself owes no further work: OK is the honest verdict. A
     * BUDGET here would claim a park over work that does not exist - and the
     * next call would answer the same OK anyway. The park-when-spent law is
     * pinned where a second candidate genuinely is on the menu
     * (test_pru_one_stat_grant_covers_the_whole_call) [R2-F6].            */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the grant earned the answer");
    TEST_ASSERT_EQUAL_INT((int)VDOG_PRUNER_IDLE, (int)rp.state);
}

/* [R2-F6] The grant is the CALL's. Phase B used to hand every candidate a
 * fresh cfg.stat_budget, so one run() with a cap of nine asked the driver
 * twice nine - the figure the caller configured was a per-candidate figure
 * wearing a per-call name. One grant now covers every candidate the pass
 * asks, and a spent grant parks the pass instead. */
void test_pru_one_stat_grant_covers_the_whole_call(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rp;
    char id[VDOG_SEG_ID_CHARS + 1u];
    char path[VDOG_SD_PATH_MAX + 1u];
    unsigned snap[FFS_OP_COUNT];
    unsigned asked;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    /* Short by BOTH clips' prices plus a byte: the bar cannot be met by one
     * deletion, so a second candidate is genuinely on the menu. */
    pru_model_headroom(p, PRU_NEED_4KIB - (2ull * PRU_CLIP_PRICE) + 1ull);
    /* ONE deletion's worth, not two */
    p->cfg.stat_budget = VDOG_PRUNER_DELETE_MIN_STATS;
    ffs_counters_snapshot(snap);
    rc = vdog_pruner_run(p, &rp);
    asked = FFS_calls[FFS_OP_STAT] - snap[FFS_OP_STAT];
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rp.clips_evicted,
                                   "one grant, one deletion [R2-F6]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNER_DELETE_MIN_STATS, asked,
                                   "the grant is the call's, not each "
                                   "candidate's [R2-F6]");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, rc);

    /* The survivor was only waiting for the grant: with funding the very
     * next call takes it, so the pin above is about the LEDGER, not about
     * the candidate having lost its eligibility on the way. */
    p->cfg.stat_budget = VDOG_PRUNER_DEFAULT_STAT_BUDGET;
    rc = vdog_pruner_run(p, &rp);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rp.clips_evicted,
                                   "the second clip was only grant-blocked");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, rc);

    /* (c) The finding's own shape: TWO candidates ASKED inside ONE call. The
     * oldest carries writer residue, so the pass pays for its whole proof and
     * T1's three guard asks and is then told the card itself refuses this one
     * - and the survivor is that same pass's next question. Under the bug the
     * finding named (a fresh cfg.stat_budget handed to every candidate) the
     * second candidate is funded from a NEW allowance, so one grant of ten
     * spends twenty driver stats and frees two clips; under the per-call
     * lease the survivor parks on the SPENT grant. Pinned by the driver's own
     * counter and by what actually left the card, never by a report figure. */
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(id, 0u);
    pru_clip_path(path, sizeof(path), id, "video.mjpg.part");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"x", 1u));
    /* short by BOTH prices plus a byte: one deletion cannot meet the bar, so
     * the pass reaches for the second candidate                              */
    pru_model_headroom(p, PRU_NEED_4KIB - (2ull * PRU_CLIP_PRICE) - 1ull);
    p->cfg.stat_budget = VDOG_PRUNER_DELETE_MIN_STATS;
    ffs_counters_snapshot(snap);
    rc = vdog_pruner_run(p, &rp);
    asked = FFS_calls[FFS_OP_STAT] - snap[FFS_OP_STAT];
    {
        char cm[256];

        snprintf(cm, sizeof(cm),
                 "rc=%d asked=%u ev=%u ps=%u sc=%u reg=%u head=%llu "
                 "need=%llu state=%d",
                 rc, asked, (unsigned)rp.clips_evicted,
                 (unsigned)rp.protected_skips,
                 (unsigned)rp.stale_candidates, (unsigned)p->register_live,
                 (unsigned long long)rp.headroom_bytes,
                 (unsigned long long)rp.need_bytes, (int)rp.state);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rp.protected_skips, cm);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rp.clips_evicted, cm);
        TEST_ASSERT_TRUE_MESSAGE(
            asked <= (unsigned)VDOG_PRUNER_DELETE_MIN_STATS, cm);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc, cm);
    }

    /* and it was only ever grant-blocked: funded, the very next call frees
     * it - which is what keeps the pin above from being "nothing works".   */
    p->cfg.stat_budget = VDOG_PRUNER_DEFAULT_STAT_BUDGET;
    rc = vdog_pruner_run(p, &rp);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rp.clips_evicted,
                                   "the survivor was grant-blocked, not "
                                   "ineligible [R2-F6]");
    pru_clip_id(id, 1u);
    pru_clip_path(path, sizeof(path), id, "video.mjpg");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path), "and it really left the card");
}

#ifndef ESP_PLATFORM /* host-only: these exist for the threaded [R2-F3]/[R2-F4]
                      * witnesses; the embedded app is build-only [M6], so an
                      * unreferenced static here would break -Werror.        */
static volatile unsigned r2_witness; /* 1 = the pass really completed       */
static volatile int r2_pass_rc; /* the worker pass's verdict, measured      */
static volatile unsigned r2_stats_seen; /* driver stats that pass paid      */
static volatile unsigned r2_diag_bits; /* instance state at pass exit       */
static pthread_t r2_worker_th; /* the worker's own id, set by the worker    */

static unsigned r2_is_worker(void)
{
    return pthread_equal(pthread_self(), r2_worker_th) ? 1u : 0u;
}

static void *r2_run_worker(void *arg)
{
    vdog_pruner_t *p = (vdog_pruner_t *)arg;
    vdog_pruner_report_t rp;
    int rc;

    r2_worker_th = pthread_self();
    {
        const unsigned before = FFS_calls[FFS_OP_STAT];
        rc = vdog_pruner_run(p, &rp);
        __atomic_store_n(&r2_stats_seen,
                         FFS_calls[FFS_OP_STAT] - before, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&r2_diag_bits,
                     (p->register_live > 0u ? 1u : 0u) |
                         (p->scan_complete != 0u ? 2u : 0u) |
                         (p->accounting_valid != 0u ? 4u : 0u) |
                         (p->protection_walk_complete != 0u ? 8u : 0u) |
                         (p->protection_dirty != 0u ? 16u : 0u) |
                         (p->headroom_bytes < p->need_bytes ? 32u : 0u) |
                         (p->pass_open != 0u ? 64u : 0u) |
                         (rp.resumed != 0u ? 128u : 0u) |
                         (rp.clips_evicted == 0u ? 256u : 0u) |
                         ((((rc == VDOG_ERR_PRUNER_NO_EVICTABLE) ==
                            (rp.state == VDOG_PRUNER_FULL)) &&
                           ((rc != VDOG_OK) ||
                            (rp.headroom_bytes >= rp.need_bytes)))
                              ? 512u : 0u),
                     __ATOMIC_RELEASE);
    __atomic_store_n(&r2_pass_rc, rc, __ATOMIC_RELEASE);
    if (rc == VDOG_OK || rc == VDOG_ERR_PRUNER_BUDGET) {
        __atomic_store_n(&r2_witness, 1u, __ATOMIC_RELEASE);
    }
    (void)rc;
    return NULL;
}

static void r2_gate_open(void)
{
    __atomic_store_n(&FFS_stat_gate_arm, 0u, __ATOMIC_RELEASE);
}
#endif /* !ESP_PLATFORM */

/* [R2-F1] A §5.4 REFRESH must never hand a door a partial cache. Round 1
 * cleared the protection map when a dirty re-read began, so for the length of
 * the walk protected_bytes was an UNDER-estimate - and the pin door judged its
 * ceiling against it. Two events at the ceiling here; the listing grant only
 * carries ONE name per call, and a third claim arrives while the refresh is
 * parked. If the refresh empties the map, the third claim reads a total that
 * is missing the record the walk has not reached, commits, and the card ends
 * up holding three clips under a ceiling of two: the clip that tipped it over
 * is one whose record the refresh never read, so the pass is free to delete
 * footage the card still says is protected.                                 */
void test_pru_a_refresh_folded_into_a_parked_walk_keeps_the_quota(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_report_t rp;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    char c[VDOG_SEG_ID_CHARS + 1u];
    uint8_t is_prot = 9u;
    uint64_t prot = 999ull;
    uint64_t ceiling = 2ull * PRU_CLIP_PRICE;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_publish(&cat, 2u, 73ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_clip_id(c, 2u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - (2ull * PRU_CLIP_PRICE));
    pru_eval_ok(p, &st);
    p->cfg.protected_max_bytes = ceiling;
    p->applied_protected_limit_bytes = ceiling;

    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);
    one[0] = b;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_B, one, 1u,
                                                   &prot));
    ASSERT_U64(2ull * PRU_CLIP_PRICE, prot);

    /* (a) the refresh is owed and one call cannot pay for the listing: the
     * walk folds a name and parks with its handle open. */
    p->cfg.dir_entry_budget = 1u; /* one driver entry per call                */
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "the refresh really parks mid-listing");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, st.protection_walk_complete,
                                    "and has answered nothing yet [M3]");

    /* (b) THE WINDOW THE FINDING LIVED IN. protected_bytes is still BOTH
     * records: a refresh folds into the map it holds and lets go of a record
     * only at EOF, once the listing has proved it gone. So the figure a door
     * judges the ceiling against is an OVER-estimate that only ever refuses
     * too much - never an under-estimate that deletes a pinned clip. The
     * third claim is refused, and the ledger stays inside its ceiling.     */
    one[0] = c;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_QUOTA,
                                  vdog_pruner_pin(p, "cafe0000-0000-4000-8000"
                                                     "-000000000003",
                                                  one, 1u, &prot),
                                  "a clip stays pinned behind a refresh that "
                                  "has not finished [R2-F1]");
    /* and nothing is evicted while that walk is owed [M3] */
    rc = vdog_pruner_run(p, &rp);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, rc);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rp.clips_evicted,
                                   "nothing is deleted on an unproven map");

    /* (c) the walk COMPLETES: the two records the listing named keep their
     * exact figures, and the third clip is evictable - because no record on
     * this card names it. A refresh that dropped claims it had never seen
     * would leave this clip protected forever, and one that kept claims the
     * card no longer holds would leave it evictable while pinned.          */
    p->cfg.dir_entry_budget = 64u;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - (2ull * PRU_CLIP_PRICE));
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, st.protection_walk_complete,
                                    "the refresh reached its EOF");
    ASSERT_U64_M(2ull * PRU_CLIP_PRICE, st.protected_bytes,
                 "both records survived the refresh, no more [R2-F1]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, c, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, is_prot,
                                   "a clip no record names is evictable once "
                                   "the walk has answered [T-6]");
}

/* [R2-F1] The other half of the refresh: a record the listing does NOT name
 * has to leave the books, exactly and by its own figures. The card is the
 * authority for what is protected, so a claim whose record is gone protects
 * nothing - and a clip no record names that stays protected is a clip nobody
 * can ever evict, on a card that is filling up. The drop happens at the
 * listing's EOF (never at its start, which is what made round 1's refresh an
 * under-estimate), and the figure that leaves is the figure that record's own
 * fold brought [T-6], so a shared clip priced once leaves once.             */
void test_pru_a_record_the_card_no_longer_holds_stops_protecting(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    char rec[VDOG_SD_PATH_MAX + 1u];
    uint8_t is_prot = 9u;
    uint64_t prot = 999ull;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);

    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, a, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, is_prot, "the record protects its clip");

    /* the record goes away on the CARD (another instance's release, a card-
     * side loss): nothing this instance did touches its own cache. */
    pru_pin_path(rec, sizeof(rec), PRU_EVENT_A);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(seg_sd(), rec));

    /* this instance's own next write owes a re-read; that refresh is where
     * the listing's answer replaces the cache. */
    one[0] = b;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_B, one, 1u,
                                                   &prot));
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, st.protection_walk_complete,
                                    "the refresh answered for the whole tree");
    ASSERT_U64_M(PRU_CLIP_PRICE, st.protected_bytes,
                 "only the record the listing named is still protected "
                 "[R2-F1]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, a, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, is_prot,
                                   "a clip no record names is evictable, not "
                                   "held on a dead record's word [R2-F1]");
    rc = vdog_pruner_admit_segment(p, &is_prot);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
}

/* [R2-F2] scan_overflow is the fact that lets a pass advance past an answered
 * batch instead of calling it a verdict [B4][T-13]. Round 1 marked it when a
 * proven candidate STOOD BEHIND the oldest-K set and never entered; the other
 * half of the same fact went unmarked - a candidate already IN the register
 * being DISPLACED out of it by an older arrival. Pose the rows out of order:
 * the clean clip is the newest and is read FIRST, so it enters; then eight
 * older ones carrying writer residue arrive, and the oldest-K set keeps them
 * and throws the clean one out. The walk saw it, proved it, priced it and
 * lost it - and then reports a scan that held everything, so eight card-
 * refused candidates become the whole card and a device with one genuinely
 * evictable clip is declared FULL. Marking the displacement is what makes
 * the next scan free to find the clip the register could not hold.          */
void test_pru_a_displaced_candidate_is_not_the_whole_card(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_report_t rp;
    char id[VDOG_SEG_ID_CHARS + 1u];
    char path[VDOG_SD_PATH_MAX + 1u];
    uint32_t evicted = 0u;
    unsigned i;
    int calls = 0;
    int rc;

    prune_up(p, &cat, NULL); /* the register is the frozen oldest-K        */
    pru_publish(&cat, 0u, 79ull); /* the CLEAN clip: newest, read FIRST     */
    for (i = 0u; i < VDOG_PRUNER_REGISTER_K; ++i) {
        pru_publish(&cat, 1u + i, 71ull + (uint64_t)i); /* eight older      */
    }
    for (i = 0u; i < VDOG_PRUNER_REGISTER_K; ++i) { /* all eight answered   */
        pru_clip_id(id, 1u + i);
        pru_clip_path(path, sizeof(path), id, "video.mjpg.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"x",
                                                1u));
    }
    pru_model_headroom(p, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->scan_overflow,
                                   "a register that DISPLACED a proven clip "
                                   "walled, exactly like one it could not "
                                   "enter [R2-F2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNER_REGISTER_K,
                                   p->register_live,
                                   "the register holds the eight answered "
                                   "candidates - not the clean clip");

    /* Eight card-refused candidates are not a verdict while the register has
     * THROWN AWAY a clip it proved: the pass goes and looks again, and the
     * displaced clip - behind the answered batch on the journal - becomes
     * evictable. Under the unmarked displacement this loop ends with nothing
     * evicted and a FULL verdict that the card never agreed to.             */
    do {
        rc = vdog_pruner_run(p, &rp);
        evicted += rp.clips_evicted;
        calls++;
    } while (rc == VDOG_ERR_PRUNER_BUDGET && calls < 6);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, evicted,
                                   "the clip the register DISPLACED becomes "
                                   "evictable [R2-F2]");
    pru_clip_id(id, 0u);
    pru_clip_path(path, sizeof(path), id, "video.mjpg");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "and it really left the card [R2-F2]");
    TEST_ASSERT_TRUE_MESSAGE(rc == VDOG_OK ||
                             rc == VDOG_ERR_PRUNER_BUDGET ||
                             rc == VDOG_ERR_PRUNER_NO_EVICTABLE,
                             "a legal verdict, with the eviction earned");
}

/* [R2-F3] The writer's door was the ONE face that did not ask the section
 * latch: it wrote have_active / active_clip_id while a pass held the instance
 * - and that pass prices active.json and the two .part files at the END of
 * its walk, from those very fields, before it publishes accounting_valid. A
 * boot that began a clip mid-pass therefore certified accounting that had
 * never priced the writer's own clip, and the pass could put that clip in the
 * candidate register, because candidacy is judged from the same two fields.
 * [R4-F1] RE-PINNED, and the mechanism it pins changed by Reviewer order.
 * Round 3 answered the hazard with a mailbox the next door applied - which
 * made "your word was taken" and "your word was never seen" ONE answer,
 * because the commit boundary released the mailbox lock before T2. The door
 * now stands or falls with the latch: it writes the witness outside a pass,
 * or it refuses having written nothing. So this case no longer asserts "the
 * held request landed later" (nothing is held); it asserts that a refused
 * door left NO trace, and that the same request made outside the pass IS
 * honoured by the next door - which is what keeps a blanket refusal from
 * passing it.                                                               */
void test_pru_set_active_does_not_write_through_a_running_pass(void)
{
#ifndef ESP_PLATFORM
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    uint8_t is_prot_a = 9u;
    uint8_t is_prot_b = 9u;
    int rc_prot_a;
    int rc_prot_b;
    int rc_admit;
    unsigned spin;
    char wid[VDOG_SEG_ID_CHARS + 1u]; /* the writer's mid-fill clip         */
    char act_before[VDOG_SEG_ID_CHARS + 1u]; /* the witness BEFORE the knock  */
    pthread_t th;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(wid, 7u); /* a name of the SAME family the writer itself
                           * publishes: vdog_catalog_id_ok is the gate every
                           * set_active/protected name must pass, and a
                           * hand-typed "6666..." UUID that the segment
                           * grammar never emits is silently refused - a
                           * refused name made this whole [R2-F3] pose
                           * assert about a clip that was never asked for. */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    /* short by a byte now: the worker's pass MUST go looking for a clip to
     * free, which is where the driver stat the gate is waiting on lives.
     * (A pass that found the card roomy would return before ever asking.)  */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    FFS_stat_gate_is_target = r2_is_worker;
    __atomic_store_n(&FFS_stat_gate_arm, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&FFS_stat_gate_hit, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_witness, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_pass_rc, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_stats_seen, 0u, __ATOMIC_RELEASE);

    TEST_ASSERT_EQUAL_INT(0, pthread_create(&th, NULL,
                                           r2_run_worker, p));
    for (spin = 0u; spin < 200000000u; spin++) {
        if (__atomic_load_n(&FFS_stat_gate_hit, __ATOMIC_ACQUIRE) != 0u) {
            break;
        }
    }
    /* Everything below runs while the pass is PROVABLY inside the driver.
     * Nothing asserts here: a failed assert longjmps out of the case, and a
     * thread parked on the gate would then hang the whole suite at join.
     * Verdicts are recorded and judged only once the gate is open and the
     * worker is back.                                                        */
    memcpy(act_before, p->active_clip_id, sizeof(act_before));
    vdog_pruner_set_active(p, wid, 7ull);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, vdog_catalog_id_ok(wid),
                                  "the writer's name is one this module may "
                                  "trust at all (a refused name is silently "
                                  "no set_active [R2-F3])");
    rc_prot_a = vdog_pruner_protected(p, wid, &is_prot_a);

    r2_gate_open();
    TEST_ASSERT_EQUAL_INT(0, pthread_join(th, NULL));

    /* The parked pass answers a legal verdict (its grant ran out inside the
     * driver: BUDGET is the honest parked answer, OK the finished one), and
     * once the gate released it the candidate it was working on is GONE -
     * whichever of the released pass or this follow-up run earned it. The
     * card is the witness, never a report figure.                           */
    TEST_ASSERT_TRUE_MESSAGE(r2_pass_rc == VDOG_OK ||
                             r2_pass_rc == VDOG_ERR_PRUNER_BUDGET,
                             "the parked pass answers BUDGET or OK");
    {
        vdog_pruner_report_t rp2;
        char id0[VDOG_SEG_ID_CHARS + 1u];
        char media[VDOG_SD_PATH_MAX + 1u];
        const int rc2 = vdog_pruner_run(p, &rp2);

        TEST_ASSERT_TRUE_MESSAGE(rc2 == VDOG_OK ||
                                 rc2 == VDOG_ERR_PRUNER_BUDGET ||
                                 rc2 == VDOG_ERR_PRUNER_NO_EVICTABLE,
                                 "a legal verdict after the release");
        pru_clip_id(id0, 0u);
        pru_clip_path(media, sizeof(media), id0, "video.mjpg");
        TEST_ASSERT_NULL_MESSAGE(ffs_find(media),
                                 "the clip the parked pass was working on "
                                 "left the card once the gate opened");
    }
    {
        char hm[160];
        snprintf(hm, sizeof(hm),
                 "the pass really reached the driver (bits=%u stat=%u rc=%d)",
                 __atomic_load_n(&r2_diag_bits, __ATOMIC_ACQUIRE),
                 __atomic_load_n(&r2_stats_seen, __ATOMIC_ACQUIRE),
                 (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE));
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                       __atomic_load_n(&FFS_stat_gate_hit,
                                                       __ATOMIC_ACQUIRE), hm);
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, r2_witness,
                                   "the pass really ran while the request was "
                                   "held back [R2-F3]");
    /* [R7-#2] RE-PINNED by the Lead's ruling, and the shipped half of
     * [R2-F3] survives it untouched: a door must not act on the caller's word
     * while a pass holds the section. What changed is that the READ-ONLY
     * protection door is a door too. Its answer is a verdict about what may be
     * DELETED, assembled from the pin map, the active witness and the lease
     * table - all of which a pass consults to make exactly that decision - so
     * an answer taken while another thread is inside is not an answer. It now
     * takes the same latch and says BUSY, and it writes NOTHING into the
     * caller's byte (9u is what the case put there). The prong BELOW, where
     * the same question outside the pass is answered VDOG_OK with a verdict,
     * is what keeps this from being a door that refuses everything.
     * TIER, MEASURED: RED at 9bdd59c0, which answered VDOG_OK with 0u here. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUSY, rc_prot_a,
                                  "a reader may not answer from the evidence a "
                                  "pass is consulting [R7-#2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(9u, is_prot_a,
                                   "and the refusal invented no answer: the "
                                   "caller's byte is exactly what it was");

    /* [R4-F1] Nothing is "not lost" here, because nothing was accepted: the
     * door that was refused wrote no word, so there is no deferred request
     * for a later door to apply - and the writer, told so, asks again.      */
    {
        char rm[192];

        snprintf(rm, sizeof(rm), "have=%u act=%.40s want=%.40s",
                 (unsigned)p->have_active, p->active_clip_id, wid);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)p->have_active,
                                       "a door refused inside a pass bound "
                                       "nothing [R4-F1]");
        /* The witness is byte-for-byte what it was BEFORE the knock: this is
         * the pin that separates "refused and silent" from "refused but
         * adopted anyway", and it is the half that is RED at the baseline,
         * whose door writes through the running pass.                       */
        TEST_ASSERT_EQUAL_INT_MESSAGE(0,
                                      memcmp(p->active_clip_id, act_before,
                                             sizeof(act_before)), rm);
    }
    /* The retry prong: the SAME request, made when no pass holds the section,
     * is taken - and the next door's answer prices it. Without this half a
     * door that refused everything would pass this case.                    */
    vdog_pruner_set_active(p, wid, 7ull);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    rc_prot_b = vdog_pruner_protected(p, wid, &is_prot_b);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc_prot_b);
    {
        char am[192];
        snprintf(am, sizeof(am),
                 "the word taken outside the pass is the word the next door "
                 "answers for [R4-F1] (have=%u act=%.40s ask=%.40s)",
                 (unsigned)p->have_active, p->active_clip_id, wid);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, is_prot_b, am);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)p->have_active, am);
    }
    rc_admit = vdog_pruner_admit_segment(p, &is_prot_b);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc_admit);
#else
    TEST_ASSERT_EQUAL_INT(1, 1);
#endif /* !ESP_PLATFORM */
}

/* [R1-F5][R2-F4] The re-entrancy latch has to BE the gate, and the measurement
 * of it has to be one. Round 1's case started a pass on a thread and asked the
 * doors "while it ran" - but the pass finished in nanoseconds, so the STATE
 * refusals it asserted had no witness and the case could not fail. Here the
 * pass is STOPPED INSIDE the driver: the first stat of its walk does not
 * return until this thread opens the gate, so every probe below provably
 * happens while the latch is held. Round 1's lease doors did not take the
 * latch at all, so they folded their caches and moved the books under a pass
 * that was pricing the very clips they touched.                             */
void test_pru_the_doors_refuse_while_a_pass_is_inside_the_driver(void)
{
#ifndef ESP_PLATFORM
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_lease_t lease;
    const char *one[1];
    char id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 999ull;
    unsigned pins_at_probe;
    unsigned lease_used_at_probe;
    unsigned active_at_probe;
    unsigned spin;
    int rc_grant;
    int rc_check;
    int rc_pin;
    int rc_unpin;
    pthread_t th;

    memset(&lease, 0, sizeof(lease));
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    one[0] = id;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    /* the pass must be hunting for something to free, or it never asks the
     * card and the gate below would wait on a pass that never came          */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);

    FFS_stat_gate_is_target = r2_is_worker;
    __atomic_store_n(&FFS_stat_gate_arm, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&FFS_stat_gate_hit, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_witness, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_pass_rc, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_stats_seen, 0u, __ATOMIC_RELEASE);

    TEST_ASSERT_EQUAL_INT(0, pthread_create(&th, NULL,
                                           r2_run_worker, p));
    for (spin = 0u; spin < 200000000u; spin++) {
        if (__atomic_load_n(&FFS_stat_gate_hit, __ATOMIC_ACQUIRE) != 0u) {
            break;
        }
    }
    /* Probe, never assert, while the worker sits inside the driver: see the
     * [R2-F3] case for why (a longjmp past the join would hang the suite). */
    rc_grant = vdog_pruner_lease_grant(p, id, 60u, 500ull, &lease);
    rc_check = vdog_pruner_lease_check(p, lease, 500ull);
    rc_pin = vdog_pruner_pin(p, PRU_EVENT_A, one, 1u, &prot);
    rc_unpin = vdog_pruner_unpin(p, PRU_EVENT_A, &prot);
    pins_at_probe = p->pins_loaded;
    lease_used_at_probe = p->lease[0].used;
    active_at_probe = p->have_active;

    r2_gate_open();
    TEST_ASSERT_EQUAL_INT(0, pthread_join(th, NULL));

    /* The parked pass answers a legal verdict (its grant ran out inside the
     * driver: BUDGET is the honest parked answer, OK the finished one), and
     * once the gate released it the candidate it was working on is GONE -
     * whichever of the released pass or this follow-up run earned it. The
     * card is the witness, never a report figure.                           */
    TEST_ASSERT_TRUE_MESSAGE(r2_pass_rc == VDOG_OK ||
                             r2_pass_rc == VDOG_ERR_PRUNER_BUDGET,
                             "the parked pass answers BUDGET or OK");
    {
        vdog_pruner_report_t rp2;
        char id0[VDOG_SEG_ID_CHARS + 1u];
        char media[VDOG_SD_PATH_MAX + 1u];
        const int rc2 = vdog_pruner_run(p, &rp2);

        TEST_ASSERT_TRUE_MESSAGE(rc2 == VDOG_OK ||
                                 rc2 == VDOG_ERR_PRUNER_BUDGET ||
                                 rc2 == VDOG_ERR_PRUNER_NO_EVICTABLE,
                                 "a legal verdict after the release");
        pru_clip_id(id0, 0u);
        pru_clip_path(media, sizeof(media), id0, "video.mjpg");
        TEST_ASSERT_NULL_MESSAGE(ffs_find(media),
                                 "the clip the parked pass was working on "
                                 "left the card once the gate opened");
    }
    {
        char hm[160];
        snprintf(hm, sizeof(hm),
                 "the pass really reached the driver (bits=%u stat=%u rc=%d)",
                 __atomic_load_n(&r2_diag_bits, __ATOMIC_ACQUIRE),
                 __atomic_load_n(&r2_stats_seen, __ATOMIC_ACQUIRE),
                 (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE));
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                       __atomic_load_n(&FFS_stat_gate_hit,
                                                       __ATOMIC_ACQUIRE), hm);
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, r2_witness,
                                   "the pass really ran while every door was "
                                   "refused [R2-F4]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc_grant,
                                  "a lease may not be granted while a pass "
                                  "holds the instance [R1-F5]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc_check,
                                  "and not even CHECKED: answering from the "
                                  "map an authoritative pass is consulting is "
                                  "not a read-only act [R2-F4]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc_pin,
                                  "pin asks the latch too [R1-F5]");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE, rc_unpin);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, lease_used_at_probe,
                                   "no lease slipped in behind the pass");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, pins_at_probe,
                                   "no claim folded in behind the pass");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, active_at_probe,
                                   "no active id was written behind it");

    /* and the very same doors answer the moment the pass is out: the refusals
     * are the latch, not a broken door. (The card is roomy again: the pass
     * may have taken the clip, and a FULL card would refuse the lease for a
     * different, honest reason - this leg is about the latch.)              */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    /* The pass really did its job - clip 0 left the card (the card-truth pin
     * above is the witness) - so this leg leases a clip the driver still
     * vouches for. A lease of a pruned clip is GONE, and that answer is
     * true but not what this leg is about.                                  */
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(id, 1u);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, id, 60u,
                                                           500ull, &lease));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_pruner_lease_check(p, lease, 500ull),
                                  "the door answers now the latch is free");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_release(p, lease));
#else
    TEST_ASSERT_EQUAL_INT(1, 1);
#endif /* !ESP_PLATFORM */
}

/* [R2-F7] The residue sweep DELETES files, and the driver refuses to remove
 * one under a directory this instance still has open for enumeration (the 1.7
 * live-ancestor rule), so the sweep goes with the listing DOWN. Round 1
 * (void)-ed the close's answer: a card that would not release the listing
 * still let the sweep delete - the walk reported residue it had not taken,
 * and the handle stayed open in the driver's ledger for the rest of the
 * mount, where every later remove under that directory is the driver's to
 * refuse. The close's verdict is part of the sweep now.                     */
void test_pru_evicting_a_file_the_card_denies_refuses_the_eviction(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rp;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char json[VDOG_SD_PATH_MAX + 1u];
    char tmp[VDOG_SD_PATH_MAX + 1u];
    uint64_t prot = 999ull;
    size_t jl;
    unsigned snap[FFS_OP_COUNT];
    int rc;

    prune_up(p, &cat, NULL);
    {
        char pm[128];
        snprintf(pm, sizeof(pm),
                 "the driver starts this case with nothing open (dirs=%u "
                 "state=%d)",
                 (unsigned)vdog_sd_dir_open_count(seg_sd()),
                 (int)vdog_sd_state(seg_sd()));
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                       pm);
    }
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(a, 0u);
    one[0] = a;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st); /* the §5.4 walk ran: new claims are admissible
                           * [F2] - a pin before the first completed walk is
                           * a claim about a tree nobody has read            */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    /* our own interrupted write: <digest>.json.tmp beside the record */
    pru_pin_path(json, sizeof(json), PRU_EVENT_A);
    jl = strlen(json);
    TEST_ASSERT_TRUE_MESSAGE(jl > 5u, "a record path carries its suffix");
    memcpy(tmp, json, jl - 5u);
    memcpy(tmp + (jl - 5u), ".json.tmp", 10u);
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(tmp, (const uint8_t *)"{}", 2u));
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(tmp), "the residue is on the card");

    /* the sweep's listing never comes down */
    FFS_fail_from[FFS_OP_DIR_CLOSE] = 1;
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = -1;
    ffs_counters_snapshot(snap);
    rc = vdog_pruner_run(p, &rp);
    FFS_fail_from[FFS_OP_DIR_CLOSE] = 0;
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   FFS_calls[FFS_OP_REMOVE] -
                                       snap[FFS_OP_REMOVE],
                                   "the module never asked the card to delete "
                                   "under a listing it still held: the close "
                                   "is checked BEFORE any remove [R2-F7]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->pins_refused,
                                   "and the refused close is recorded, not "
                                   "swallowed [R2-F7]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_CARD, rc,
                                  "a sweep whose listing the card will not "
                                  "release deletes nothing [R2-F7]");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(tmp),
                                 "the residue is STILL on the card");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rp.clips_evicted,
                                   "and no eviction was signed for it");
    FFS_fail_from[FFS_OP_DIR_CLOSE] = 0;
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = 0;
    /* [R2-F7] And the flag tells the truth: a close the card refused buys the
     * module no amnesia. The listing is still THIS instance's to put down, so
     * the next door re-asks the card instead of proceeding over a handle it
     * never released - which is what makes the [R2-lifecycle] re-init face
     * (it closes the parked listing and REFUSES while the card keeps it) the
     * same rule seen from the other side.                                    */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->pin_dir_open,
                                   "a refused close does not buy amnesia: the "
                                   "listing is still this instance's to answer "
                                   "for [R2-F7]");
    /* The card left, so the handle is moot - and putting it down is still an
     * ANSWERED act: card_removed closes the parked listing and clears the
     * flag only when the card released it. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_card_removed(p));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->pin_dir_open,
                                   "the instance no longer claims a listing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                   "and the driver's own ledger is back to "
                                   "zero");
    /* The leg this case CANNOT pose, disclosed rather than faked: with the
     * handle released, "ask the sweep again and the residue goes" is not
     * measurable on this card, because vdog_sd_dir_close() frees the core's
     * slot even when the driver refuses the close (firmware/core/vdog_sd.c,
     * "The slot ALWAYS frees"), so the driver keeps a handle nobody can close
     * again and its live-ancestor rule denies every later remove under that
     * directory for the rest of the mount. Disclosed to the Lead. The claim
     * that the sweep DOES complete when the close answers belongs to
     * test_pru_the_sweep_of_its_own_residue_asks_the_card_for_real, which
     * measures it on a card that answered every close.                      */
}

/* [R2-lifecycle] A pass that parked its listing inside the §5.4 walk owns a
 * driver handle. Zeroing the instance does NOT close it: the driver keeps the
 * open dir for the rest of the mount, and its live-ancestor rule then refuses
 * every remove under <root>/protection/events/ - a leak the NEW instance can
 * never reach, because it never opened the handle and so cannot name it.
 * Re-initialising therefore puts the listing down first.                     */
void test_pru_re_initialising_a_pruner_with_a_parked_walk_releases_it(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 999ull;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    one[0] = id;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);

    /* park the refresh mid-listing: one driver entry per call */
    p->cfg.dir_entry_budget = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->pin_dir_open,
                                   "the walk really parked a handle");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, vdog_sd_dir_open_count(seg_sd()),
                                   "and the DRIVER agrees it is open - the "
                                   "fact memset() would have orphaned");

    /* [L1] cfg may not be NULL (the budgets are the caller's policy, never a
     * defaulting guess), so a re-init hands back the policy this instance has
     * been running - the parked listing is what the case is about, not the
     * numbers. */
    {
        vdog_pruner_cfg_t cfg = p->cfg;

        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_pruner_init(p, seg_sd(), &cat, &cfg));
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->pin_dir_open,
                                   "the re-init put the listing down [R2-F7]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                   "in the DRIVER's ledger too, not just in "
                                   "the instance's flag");
    ASSERT_U64(0ull, p->protected_bytes); /* clean, not a belief              */

    /* and the same instance reads the card honestly again: had the handle
     * survived, the driver's own ancestor rule would poison every later
     * remove under the events directory for the rest of the mount.         */
    p->cfg.dir_entry_budget = 64u;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    ASSERT_U64_M(PRU_CLIP_PRICE, st.protected_bytes,
                 "the record is back, read from the card");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->pin_dir_open,
                                   "and no handle is left behind");
}

/* [R2-F9] Round-2 finding 8: the journal scanner has three ways to stop -
 * its grant ran out, it reached the end, and the DRIVER refused it - and only
 * the first is a pause. The line-count walk used to launder a refused close
 * into "parked, call again", and eval() fell through every other scan error
 * into the same BUDGET verdict at its tail: a card that refuses a seek, a
 * read or a close then looked like transient progress, the writer kept
 * retrying a refusal that never ends, and the FULL/pin/lease doors never saw
 * the fact. Posed BOTH ways, because a case that expects only one answer
 * cannot tell a verdict from a pause: (a) the same walk with its line grant
 * spent answers BUDGET - that is the pause shape, and this leg is what keeps
 * (b) from being vacuous; (b) the same walk with the driver refusing the read
 * answers the driver's verdict, and the accounting claim goes with it.      */
void test_pru_a_scanner_io_failure_is_a_verdict_not_a_pause(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);

    /* (a) the honest pause: one line per call cannot finish the journal, and
     * the answer is "progress made, call again". No driver is refused here,
     * so this is the shape a real budget breach wears.                      */
    p->cfg.scan_lines_budget = 1u;
    (void)vdog_pruner_set_active(p, NULL, 9ull); /* a public re-scan ask    */
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "a walk whose GRANT ran out really is a "
                                  "pause: the contrast that keeps (b) honest");

    /* (b) the same walk with the card refusing the read: a fact about the
     * card, and it travels unchanged.                                       */
    p->cfg.scan_lines_budget = VDOG_PRUNER_DEFAULT_SCAN_LINES; /* the default */
    (void)vdog_pruner_set_active(p, NULL, 10ull);
    FFS_fail_from[FFS_OP_READ] = 1u;
    FFS_fail_rc[FFS_OP_READ] = -1;
    rc = vdog_pruner_eval(p, &st);
    FFS_fail_from[FFS_OP_READ] = 0;
    FFS_fail_rc[FFS_OP_READ] = 0;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_DRIVER, rc,
                                  "a scan the driver refused answers with the "
                                  "driver's verdict, never with the shape of "
                                  "progress [R2-F9]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, st.accounting_valid,
                                   "and no accounting figure survives a read "
                                   "nobody answered for [R2-F9]");
}

/* [R1-F7] The walk sweeps its OWN residue (<digest>.json.tmp from an
 * interrupted write) - but the sd core refuses to remove a file under a
 * directory this handle has open for enumeration, and the parent (void)-ed
 * exactly that refusal: the tmp survived, the walk called itself complete,
 * and the next pin's exclusive-create found its name taken forever. */
void test_pru_the_sweep_of_its_own_residue_asks_the_card_for_real(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char json[VDOG_SD_PATH_MAX + 1u];
    char tmp[VDOG_SD_PATH_MAX + 1u];
    uint64_t prot = 999ull;
    size_t jl;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(a, 0u);

    /* The power cut: our own tmp stands in the events tree (seed the tree
     * the door owns, then leave the residue a real power cut would).       */
    pru_pin_path(json, sizeof(json), PRU_EVENT_C);
    jl = strlen(json);
    TEST_ASSERT_TRUE(jl >= 5u);
    memcpy(tmp, json, jl - 5u);
    memcpy(tmp + (jl - 5u), ".json.tmp", 10u);
    {
        char dir[VDOG_SD_PATH_MAX + 1u];
        char *slash;
        memcpy(dir, json, jl + 1u);
        slash = strrchr(dir, '/');
        TEST_ASSERT_NOT_NULL(slash);
        *slash = '\0';
        TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    }
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(tmp, (const uint8_t *)"x", 1u));

    /* The walk must actually CLEAR it - which means closing the listing
     * while the card is asked, checking the answer, and re-opening. */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    TEST_ASSERT_NULL_MESSAGE(ffs_find(tmp),
                             "the residue sweep is not a (void): the driver "
                             "refuses it behind an open listing [R1-F7]");

    /* The claim that tmp would have blocked forever is now fileable. */
    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_C, one, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(json), "under its own name");
}

/* [R1-F8] A lease handle is magic + slot + generation, and a re-initialised
 * instance restarts slot generations at 1: yesterday's handle then aliases
 * today's grant in the same slot and frees it. The handle must carry the
 * issuing instance's owner word. */
void test_pru_a_handle_from_a_previous_instance_frees_nothing(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_cfg_t cfg;
    vdog_pruner_lease_t ha, hb;
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    uint8_t is_prot = 9u;
    int rc;

    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;
    cfg.max_clip_leases = 2u;
    pru_up_cfg(p, &cat, 8u, &cfg);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, a, 60u,
                                                           1000ull, &ha));
    /* A boot on the same buffer: the slot ledger restarts at slot 0,
     * generation 1 - exactly what the handle above spells, while the
     * stamp ha carries names a pruner that no longer exists.            */
    /* [R8-#1] HOW the previous instance honestly ends. The module will
     * not let a lifecycle call wipe a live grant, and that is the point
     * of the guard - so the boot below is posed the way firmware.md §2
     * poses it: the card leaves, every lease dies with it at ZERO card
     * ops, and only then is the instance retired and booted again on the
     * same buffer. The hazard this case exists for is untouched: the
     * slot ledger really does restart at slot 0 and generation 1, so
     * only the instance stamp can tell the two grants apart.
     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_card_removed(p));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_init(p, seg_sd(), &cat,
                                                    &cfg));
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, b, 60u,
                                                           2000ull, &hb));
    TEST_ASSERT_EQUAL_UINT16(ha.slot, hb.slot);
    TEST_ASSERT_EQUAL_UINT32(ha.generation, hb.generation);

    rc = vdog_pruner_lease_release(p, ha);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_NOT_FOUND, rc,
                                  "an alien instance's handle frees nothing "
                                  "[R1-F8]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_check(p, hb, 2000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, b, &is_prot));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, is_prot,
                                    "and today's grant still protects");
}

/* [R1-F9] vdog_catalog_scan_lines_from() is the pruner's grant-respecting
 * face, but cat_line_next drains a too-long line to its newline - or to EOF
 * - UNBOUNDED: a damaged run costs the whole call and the pruner either
 * launders the refusal into "call again" or claims an eof it bought with an
 * unbounded read. A no-newline run past the grammar's own bound now refuses
 * inside a fixed budget (-114, zero mutation, offset left before it). */
static int r1_count_cb(void *arg, uint8_t trusted, uint8_t is_reserve,
                       uint64_t order, const vdog_catalog_entry_t *entry,
                       uint8_t *stop)
{
    (void)trusted; (void)is_reserve; (void)order; (void)entry;
    (*(uint32_t *)arg)++;
    *stop = 0u;
    return VDOG_OK;
}

void test_pru_a_line_that_never_ends_refuses_inside_its_grant(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    static const char good[] = "junkline\n";
    char journal[VDOG_SD_PATH_MAX + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    char big[9 + 40000u + 1u]; /* stack: the embedded app is build-only     */
    size_t good_len = strlen(good);
    size_t junk = 40000u; /* far past 2 * (VDOG_CATALOG_LINE_MAX + 1)       */
    uint8_t eof = 9u;
    uint32_t seen = 0u;
    uint64_t off = 0ull;
    int rc;

    pru_up(p, &cat);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_journal_path(&cat, journal,
                                                       sizeof(journal)));
    memcpy(dir, journal, strlen(journal) + 1u);
    dir[strrchr(dir, '/') - dir] = '\0';
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));

    TEST_ASSERT_TRUE(good_len + junk + 1u <= sizeof(big));
    memcpy(big, good, good_len);
    memset(big + good_len, 'x', junk); /* no newline, ever                   */

    TEST_ASSERT_EQUAL_INT(0, pub_write_file(journal, (const uint8_t *)big,
                                            (uint32_t)(good_len + junk)));

    /* The catalog face: refused, eof NOT claimed, the one real line kept,
     * the offset left at its boundary. The parent drains all 40 KiB and
     * answers "clean EOF" - the very lie the bound exists to refuse. */
    rc = vdog_catalog_scan_lines_from(seg_sd(), &cat, journal, &off, 64u,
                                      &eof, r1_count_cb, &seen);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_CAT_SCAN_INCOMPLETE, rc,
                                  "a no-newline run longer than the grammar "
                                  "is refused, not drained to forever "
                                  "[R1-F9]");
    TEST_ASSERT_EQUAL_UINT8(0u, eof);
    ASSERT_U64((uint64_t)good_len, off);
    TEST_ASSERT_EQUAL_UINT(1u, seen);

    /* And the pruner says WHAT refuses instead of laundering it into the
     * "progress made, call again" BUDGET. */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAT_SCAN_INCOMPLETE, rc);
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);
    TEST_ASSERT_NOT_EQUAL_MESSAGE((int)VDOG_PRUNER_FAULT, (int)st.state,
                                  "a damaged shape is not a storage fault");
}

/* ==========================================================================
 * Round 3 closure (independent re-review of 982d2719): one discriminating
 * case per finding, [R3-F1] .. [R3-F9]. Each is measured RED on the parent
 * tree, or is a named mutation's discriminator; where a half is green on both
 * sides it is disclosed as a lock in the case's own comment.
 * ========================================================================== */

/* Builds the body of a canonical protection record - every byte up to but NOT
 * including the CRC field - for a claim this module did not write. With
 * pru_forge_selfvouched() the file then vouches for itself, so the only thing
 * that can be wrong with it is that it is no longer the claim the pruner's
 * cache believes it is. */

/* [R3-F1] BLOCKER. A protection record's digest is sha256(event id): it names
 * the OWNER of the file, never the file's CONTENT. A repair that replaces a
 * damaged record's bytes with a claim over a DIFFERENT clip set therefore
 * arrives under a name the cache already knows, and a fold that treats the
 * matching digest as proof that nothing changed keeps charging the clips of
 * the record that is gone and prices none of the ones that now exist. The
 * refresh reads the new bytes, takes the same shortcut at the fold, and the
 * completed walk then authorises the eviction of a clip the card has just been
 * told is protected.
 *
 * Posed as the repair it is: event A claims a; the durable record is replaced
 * under the same name with a self-vouched claim over b; an unrelated claim
 * (event B over c) is withdrawn through the module's own door, which is what
 * makes the walk owed. Then the refresh, then a real eviction pass. */
void test_pru_a_repaired_record_reprices_the_clips_it_names(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_report_t rp;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    char c[VDOG_SEG_ID_CHARS + 1u];
    char rec[VDOG_SD_PATH_MAX + 1u];
    char truth[384];
    char real[384];
    char body[384];
    char media[VDOG_SD_PATH_MAX + 1u];
    uint8_t is_prot = 9u;
    uint64_t prot = 999ull;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_publish(&cat, 2u, 73ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_clip_id(c, 2u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the first pass must complete");
    TEST_ASSERT_EQUAL_UINT8(1u, st.accounting_valid);

    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);
    one[0] = c;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_B, one, 1u,
                                                   &prot));
    ASSERT_U64_M(2ull * PRU_CLIP_PRICE, prot,
                 "two records, two clips, priced once each [T-6]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, a, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, is_prot, "a is protected to begin with");

    /* c keeps a second owner of its own: withdrawing B below is what makes
     * the walk owed, and c must survive it - otherwise the pass that follows
     * has two eligible clips and the count says nothing about which.       */
    one[0] = c;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_C, one, 1u,
                                                   &prot));
    ASSERT_U64_M(2ull * PRU_CLIP_PRICE, prot,
                 "the second record naming c moves the total by zero [T-6]");

    /* THE REPAIR, in the module's OWN hand: the bytes that replace this
     * record are the ones vdog_pruner_pin() itself renders for the claim {b}
     * under THIS very event name, lifted off the card before any fold can
     * settle them. Nothing here hand-rolls the grammar, so the file passes
     * every hygiene gate - a valid CRC over its own bytes, the canonical
     * rendering, a name that binds its content - and the only thing wrong
     * with it is that it is no longer the claim the cache believes. The
     * digest in the name is sha256(event id): it names the record's OWNER,
     * never its content [R3-F1].                                            */
    pru_pin_path(rec, sizeof(rec), PRU_EVENT_A);
    one[0] = b;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_unpin(p, PRU_EVENT_A, &prot));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, pru_read_text(rec, truth, sizeof(truth)),
                                  "the module rendered the claim {b} under "
                                  "A's own name");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_unpin(p, PRU_EVENT_A, &prot));
    TEST_ASSERT_NULL_MESSAGE(ffs_find(rec),
                             "and the same door took it back off the card");
    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    ASSERT_U64_M(2ull * PRU_CLIP_PRICE, prot,
                 "the cache is back to believing A claims a");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, pru_read_text(rec, real, sizeof(real)),
                                  "and the card holds that record");
    TEST_ASSERT_TRUE_MESSAGE(strcmp(truth, real) != 0,
                             "the two claims name DIFFERENT clips: this "
                             "is a repair to a different set");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(rec, (const uint8_t *)truth,
                                            (uint32_t)strlen(truth)));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, pru_read_text(rec, body, sizeof(body)),
                                  "the repair landed");
    TEST_ASSERT_EQUAL_STRING_MESSAGE(truth, body,
                                     "byte for byte what the module itself "
                                     "would have written");

    /* Withdrawing the OTHER claim is what makes the walk owed: the tree moved,
     * so the pruner re-reads it - the moment the repair has to survive. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_unpin(p, PRU_EVENT_B, &prot));
    rc = vdog_pruner_eval(p, &st);
    {
        char em[192];

        snprintf(em, sizeof(em),
                 "refresh rc=%d prot=%llu recs=%u pins=%u refus=%u ovf=%u "
                 "walk=%u stale=%u dirty=%u mount=%u fig=%u acct=%u",
                 rc, (unsigned long long)st.protected_bytes,
                 (unsigned)pru_pin_tree_files(&cat), (unsigned)p->pins_loaded,
                 (unsigned)p->pins_refused, (unsigned)p->accounting_overrun,
                 (unsigned)p->protection_walk_complete,
                 (unsigned)p->protection_stale, (unsigned)p->protection_dirty,
                 (unsigned)p->mounted, (unsigned)p->figures_derived,
                 (unsigned)p->accounting_valid);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, em);
    }
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, st.protection_walk_complete,
                                    "the refresh reached its EOF");

    /* The reconciled books name the record that EXISTS: b charged at its own
     * price, a's contribution retired with the record that named it. */
    ASSERT_U64_M(2ull * PRU_CLIP_PRICE, st.protected_bytes,
                 "b at its own price plus c's own record: the repaired claim "
                 "is priced, a's contribution is retired with the record that "
                 "named it [R3-F1]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, c, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, is_prot,
                                   "the clip the second record still names "
                                   "keeps its protection");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, b, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, is_prot,
                                   "the clip the repaired record names is "
                                   "protected [R3-F1]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, a, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, is_prot,
                                   "and the clip no record names any more is "
                                   "evictable [T-6]");

    /* And the pass that follows is the finding's damage: the parent deletes b,
     * the clip the card had just been told is protected. */
    rc = vdog_pruner_run(p, &rp);
    TEST_ASSERT_TRUE_MESSAGE(rc == VDOG_OK || rc == VDOG_ERR_PRUNER_BUDGET,
                             "an honest verdict from the pass");
    pru_clip_path(media, sizeof(media), b, "video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(media),
                                 "the repaired record's clip is still on the "
                                 "card [R3-F1]");
    pru_clip_path(media, sizeof(media), a, "video.mjpg");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(media),
                             "and the clip nobody protects any more is the one "
                             "that left");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rp.clips_evicted,
                                   "exactly one eviction, the eligible one");
}

/* [R3-F2] HIGH. An error reset drops the protection cache WITHOUT removing the
 * durable records it came from, so the zero it leaves in protected_bytes is
 * not the card's answer of "nothing is protected" - it is nobody's answer. A
 * pin admitted against that zero is bytes the ceiling never granted: the claim
 * lands on the card, the walk that replaces the cache re-prices it, and in
 * between the eviction pass can take a clip the card still protects.
 *
 * Pose: a ceiling of exactly two clips, two durable claims filling it, then an
 * unpin whose READ of the record the card refuses - the finding's own site -
 * which discards the map and leaves the records standing. The third claim must
 * be refused with the caller's own figure unmoved. Unpin stays open throughout:
 * relief is never the direction that hurts. */
void test_pru_an_error_reset_shuts_the_quota_door_until_the_walk_answers(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_cfg_t cfg;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    char c[VDOG_SEG_ID_CHARS + 1u];
    char rec[VDOG_SD_PATH_MAX + 1u];
    uint64_t prot = 999ull;
    int rc;

    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 2ull * PRU_CLIP_PRICE; /* two clips, no more   */
    prune_up(p, &cat, &cfg);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_publish(&cat, 2u, 73ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_clip_id(c, 2u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);

    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    one[0] = b;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_B, one, 1u,
                                                   &prot));
    ASSERT_U64_M(2ull * PRU_CLIP_PRICE, prot, "the ceiling is exactly full");

    /* THE ERROR: the card refuses to open B's record, so the unpin cannot
     * learn what it is withdrawing. The map goes; the records stay.         */
    pru_pin_path(rec, sizeof(rec), PRU_EVENT_B);
    pru_arm(FFS_OP_OPEN, rec, NULL);
    rc = vdog_pruner_unpin(p, PRU_EVENT_B, &prot);
    pru_arm_off();
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "an unpin that cannot read the record "
                                  "claims nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->pins_loaded,
                                   "the cache really was discarded");
    ASSERT_U64_M(0ull, p->protected_bytes,
                 "and the total came down to nothing");

    /* The door the finding named: a claim that would MOVE that empty figure is
     * refused while the cache is stale, and the figure the caller is tracking
     * is left exactly as it was handed over. */
    one[0] = c;
    prot = 555ull;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_QUOTA,
                                  vdog_pruner_pin(p, PRU_EVENT_C, one, 1u,
                                                  &prot),
                                  "no claim is admitted against a cache nobody "
                                  "reloaded [R3-F2]");
    ASSERT_U64_M(0ull, p->protected_bytes, "the refused pin charged nothing");
    ASSERT_U64_M(0ull, prot, "and the caller's own figure was not invented");

    /* Relief is never refused: an unpin whose read the card ANSWERS still
     * works over a stale cache. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_unpin(p, PRU_EVENT_A, &prot));

    /* And the walk is the way out: once the listing has answered for the tree,
     * the surviving durable record is back on the books by its own figure -
     * which is what the refused pin was waiting for. */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, st.protection_walk_complete,
                                    "the walk answered for the tree");
    ASSERT_U64_M(PRU_CLIP_PRICE, st.protected_bytes,
                 "the surviving durable record is reloaded from the card");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->protection_stale,
                                   "and the door is open again [R3-F2]");
    one[0] = c;
    prot = 999ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_C, one, 1u,
                                                   &prot));
    ASSERT_U64_M(2ull * PRU_CLIP_PRICE, prot,
                 "the ceiling is measurable again, so a claim can be judged");
}

/* [R3-F5] HIGH. Eight candidates is the whole register (VDOG_PRUNER_REGISTER_K
 * ) and a clip the guards skipped while the listing ran - leased, or the
 * writer's own - is never registered at all, so it is neither a retirement nor
 * a displacement and leaves no overflow behind. When the registered candidates
 * are then all retired on CARD answers, the register is empty, "everything the
 * walk saw has been asked", and the parent publishes FULL over a card that
 * still holds a clean, provable clip nobody has ever asked about. The debt has
 * to survive the grant that incurred it and clear only where a walk reaches the
 * journal's end.
 *
 * Pose: nine clips; the two newest are leased before anything walks (so the
 * listing skips them); seven of the eight the register holds carry writer
 * residue, so the CARD itself refuses each in T1 and the batch is "answered"
 * while a clip exists that was never asked. Funded and released, the same
 * world evicts it. */
/* [R3-F5] HIGH. A budget-separated batch must keep the re-scan it owes.
 * The oldest-eight register walls at nine proven clips, and the flag that
 * says so is only consulted by a tail rescue that ALSO demands an advance in
 * the current call. So: one pass with room to spare builds the register (the
 * ninth is displaced - overflow set - and nothing is asked because nothing is
 * owed); a lease then lands on the newest entry the register holds, which is
 * a RAM-only fact no walk can ever re-discover; one grant retires the seven
 * candidates the CARD refuses (each pays its own way: T0's proof, then T1's
 * one stat for the writer's .part residue) and parks before the eighth's
 * proof; and the LAST call finds only the leased clip left. Its refusal
 * advances nothing - a lease ends, so the clip stays findable - so the
 * parent's rescue needs advances > 0, finds none, and the pass publishes
 * FULL with NO_EVICTABLE over a clean, provable ninth clip nobody ever
 * asked. The debt a card answered has to outlive the grant it was incurred
 * in: only a walk that reaches its EOF forgives it [B4].                    */
#define PRU_F5_CARD_BLOCK_STATS 7u /* T0's proof + T1's first .part stat     */

void test_pru_a_card_answered_batch_still_owes_the_unasked_clip(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rp;
    vdog_pruner_lease_t lease_last;
    char id[VDOG_SEG_ID_CHARS + 1u];
    char path[VDOG_SD_PATH_MAX + 1u];
    uint32_t seq;
    int rc;

    memset(&lease_last, 0, sizeof(lease_last));
    prune_up(p, &cat, NULL);
    for (seq = 0u; seq < 9u; ++seq) {
        pru_publish(&cat, seq, 71ull + (uint64_t)seq);
    }
    /* Writer residue over the seven oldest: each is a candidate the CARD
     * itself refuses, one stat into its T1.                                 */
    for (seq = 0u; seq < 7u; ++seq) {
        pru_clip_id(id, seq);
        pru_clip_path(path, sizeof(path), id, "video.mjpg.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"x",
                                                1u));
    }

    /* (1) A pass with room to spare: Phase A walks the journal to its EOF and
     * builds the oldest-eight register; the ninth proven clip is displaced,
     * which is the overflow the tail rescue is supposed to respect. Nothing
     * is asked, because nothing is owed.                                     */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_run(p, &rp));
    {
        char gm[192];

        snprintf(gm, sizeof(gm), "reg=%u ovf=%u scan=%u ev=%u",
                 (unsigned)p->register_live, (unsigned)p->scan_overflow,
                 (unsigned)p->scan_complete, (unsigned)rp.clips_evicted);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(8u, p->register_live, gm);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->scan_overflow, gm);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->scan_complete, gm);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rp.clips_evicted, gm);
    }

    /* (2) The lease arrives AFTER the register was built - the network
     * session that won it is holding exactly these bytes now, and a lease is
     * RAM-only: no later walk will ever contradict its deletion.            */
    pru_clip_id(id, 7u); /* the newest entry the register holds              */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, id, 60u,
                                                           1000ull,
                                                           &lease_last));

    /* (3) Pressure, and one grant that pays for EXACTLY the seven card
     * refusals: 7 candidates x (T0's PRU_PROVE_TOTAL proof + T1's one .part
     * stat). The eighth's own proof cannot start on an empty ledger, so the
     * pass parks with the leased clip still registered.                     */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    p->cfg.stat_budget = 7u * PRU_F5_CARD_BLOCK_STATS;
    rc = vdog_pruner_run(p, &rp);
    {
        char gm[192];

        snprintf(gm, sizeof(gm), "rc=%d reg=%u ev=%u", rc,
                 (unsigned)p->register_live, (unsigned)rp.clips_evicted);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc, gm);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->register_live, gm);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rp.clips_evicted, gm);
    }

    /* (4) The last call: its only candidate is the leased clip, its refusal
     * advances nothing, and the register is now empty. A pass that answers
     * FULL here is answering for a card whose clean ninth clip it never
     * asked - the debt the seven CARD refusals incurred is still outstanding.
     */
    p->cfg.stat_budget = VDOG_PRUNER_DEFAULT_STAT_BUDGET;
    rc = vdog_pruner_run(p, &rp);
    {
        char cm[224];

        snprintf(cm, sizeof(cm), "rc=%d state=%d ev=%u reg=%u scan=%u ovf=%u",
                 rc, (int)rp.state, (unsigned)rp.clips_evicted,
                 (unsigned)p->register_live, (unsigned)p->scan_complete,
                 (unsigned)p->scan_overflow);
        TEST_ASSERT_NOT_EQUAL_MESSAGE((int)VDOG_PRUNER_FULL, (int)rp.state,
                                      cm);
        TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_ERR_PRUNER_NO_EVICTABLE, rc, cm);
    }

    /* (5) And it was the un-asked clip all along: the re-scan the batch owed
     * finds it, proves it, and takes it.                                     */
    rc = vdog_pruner_run(p, &rp);
    {
        char cm[224];

        snprintf(cm, sizeof(cm),
                 "the clip the register never got to ask about goes once the "
                 "walk is owed again [R3-F5]: rc=%d ev=%u reg=%u",
                 rc, (unsigned)rp.clips_evicted, (unsigned)p->register_live);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rp.clips_evicted, cm);
    }
    pru_clip_id(id, 8u);
    pru_clip_path(path, sizeof(path), id, "video.mjpg");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path), "and it really left the card");

    /* [R3-F7] The DISPOSITION of the candidate the lease refused, which no
     * round-2 fixture asked for: the clip a grant covers is not deleted, it
     * is not advanced past either (the floor would hide it from every later
     * walk), and when the caller lets go the same pass family still finds
     * and takes it.                                                          */
    pru_clip_id(id, 7u);
    pru_clip_path(path, sizeof(path), id, "video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the clip the caller holds open is still on "
                                 "the card [R3-F7]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_release(p, lease_last));
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    rc = vdog_pruner_run(p, &rp);
    {
        char dm[192];

        snprintf(dm, sizeof(dm),
                 "the lease was a delay, not a floor: rc=%d ev=%u",
                 rc, (unsigned)rp.clips_evicted);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rp.clips_evicted, dm);
    }
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "and the clip the refused batch refused to "
                             "advance past goes as soon as the grant ends "
                             "[R3-F7]");
}

/* [R3-F6] MEDIUM. The deletion intent is written through 1.7's ONE tombstone
 * writer, and that writer asks the driver one stat of its own before it writes
 * (the destination probe, so a re-create stays a no-op). The intent sits on the
 * deletion's critical path, so that ask belongs to the CALL's ledger: a grant
 * that does not cover it must park the pass BEFORE the intent is attempted,
 * rather than let the driver answer for an ask this module never reserved.
 *
 * Self-measuring, because the honest figure is the driver's and not a
 * remembered constant: leg one pays for the whole deletion at the default
 * grant and counts what the driver really saw; leg two configures ONE stat
 * less and demands the driver never see more than that. Under the finding the
 * pass pays the missing stat anyway and deletes the clip. */
void test_pru_a_call_crossing_both_phases_pays_for_its_tombstone_stat(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rp;
    char id[VDOG_SEG_ID_CHARS + 1u];
    char path[VDOG_SD_PATH_MAX + 1u];
    unsigned snap[FFS_OP_COUNT];
    unsigned full = 0u;
    unsigned asked = 0u;
    int rc;

    /* leg one: the whole deletion, funded. One call walks AND deletes. */
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_model_headroom(p, PRU_NEED_4KIB - 1ull);
    pru_reowe_walk(p);
    p->cfg.stat_budget = VDOG_PRUNER_DEFAULT_STAT_BUDGET;
    ffs_counters_snapshot(snap);
    rc = vdog_pruner_run(p, &rp);
    full = FFS_calls[FFS_OP_STAT] - snap[FFS_OP_STAT];
    {
        char cm[192];

        snprintf(cm, sizeof(cm), "rc=%d ev=%u stats=%u reg=%u", rc,
                 (unsigned)rp.clips_evicted, full, (unsigned)p->register_live);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rp.clips_evicted, cm);
        TEST_ASSERT_TRUE_MESSAGE(full > 0u, cm);
    }

    /* leg two: the same world with ONE stat taken away from the grant. */
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_model_headroom(p, PRU_NEED_4KIB - 1ull);
    pru_reowe_walk(p);
    p->cfg.stat_budget = full - 1u;
    ffs_counters_snapshot(snap);
    rc = vdog_pruner_run(p, &rp);
    asked = FFS_calls[FFS_OP_STAT] - snap[FFS_OP_STAT];
    {
        char cm[224];

        snprintf(cm, sizeof(cm), "rc=%d ev=%u asked=%u budget=%u full=%u", rc,
                 (unsigned)rp.clips_evicted, asked, (unsigned)(full - 1u),
                 full);
        TEST_ASSERT_TRUE_MESSAGE(asked <= full - 1u,
                                 "the driver never sees a stat the grant did "
                                 "not cover [R3-F6]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rp.clips_evicted, cm);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc, cm);
    }
    pru_clip_id(id, 0u);
    pru_clip_path(path, sizeof(path), id, "video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "a pass that cannot pay for the intent "
                                 "deletes nothing");

    /* and it was the grant, not the world: funded, the same pass finishes. */
    p->cfg.stat_budget = VDOG_PRUNER_DEFAULT_STAT_BUDGET;
    rc = vdog_pruner_run(p, &rp);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rp.clips_evicted,
                                   "one more stat is all it was waiting for");
}

/* [R3-F9] MEDIUM. The bounded journal scanner has to tell three endings apart -
 * its grant ran out, it reached the end, the card refused it - and the line-cap
 * exit used to launder a refused close into VDOG_ERR_DRIVER, which the pruner
 * then read as "progress made, call again". Two boundary poses, both answered
 * by the card:
 *
 * (a) the exact line cap: the last complete line leaves the count at the cap,
 *     the reader comes down, and the close is refused - the answer is the
 *     close's own verdict, not an invented one;
 * (b) the same pose through the pruner's own door: a card fact is a FAULT with
 *     the figures dead, never the "parked, call again" BUDGET. */
void test_pru_a_scanner_at_its_line_cap_answers_what_the_card_said(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    static const char line[] = "junkline\n";
    char journal[VDOG_SD_PATH_MAX + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    char big[3u * 16u];
    size_t len = strlen(line);
    uint8_t eof = 9u;
    uint32_t seen = 0u;
    uint64_t off = 0ull;
    unsigned snap[FFS_OP_COUNT];
    int rc;

    pru_up(p, &cat);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_journal_path(&cat, journal,
                                                       sizeof(journal)));
    memcpy(dir, journal, strlen(journal) + 1u);
    dir[strrchr(dir, '/') - dir] = '\0';
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(dir));
    { /* three complete lines, written as one buffer so the size is exact   */
        uint32_t i;

        for (i = 0u; i < 3u; ++i) {
            memcpy(big + (i * (uint32_t)len), line, len);
        }
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(journal,
                                                (const uint8_t *)big,
                                                (uint32_t)(3u * len)));
    }

    /* (a) the exact line cap with the close refused: the close's own verdict,
     * never a laundered VDOG_ERR_DRIVER. */
    ffs_counters_snapshot(snap);
    FFS_fail_at[FFS_OP_CLOSE] = (int)(snap[FFS_OP_CLOSE] + 1u);
    FFS_fail_rc[FFS_OP_CLOSE] = VDOG_SD_DRV_DENIED;
    rc = vdog_catalog_scan_lines_from(seg_sd(), &cat, journal, &off, 3u, &eof,
                                      r1_count_cb, &seen);
    FFS_fail_at[FFS_OP_CLOSE] = 0;
    FFS_fail_rc[FFS_OP_CLOSE] = 0;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_DENIED, rc,
                                  "a close refused at the cap answers with the "
                                  "close's own verdict [R3-F9]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, eof, "and no EOF is claimed");

    /* (b) the same card fact through the pruner's door: a fault is a fault. The
     * line grant is one, so the walk reaches its cap on the first line and the
     * refused close is the whole answer. */
    p->cfg.scan_lines_budget = 1u;
    ffs_counters_snapshot(snap);
    FFS_fail_at[FFS_OP_CLOSE] = (int)(snap[FFS_OP_CLOSE] + 1u);
    FFS_fail_rc[FFS_OP_CLOSE] = VDOG_SD_DRV_DENIED;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    rc = vdog_pruner_eval(p, &st);
    FFS_fail_at[FFS_OP_CLOSE] = 0;
    FFS_fail_rc[FFS_OP_CLOSE] = 0;
    {
        char cm[192];

        snprintf(cm, sizeof(cm), "rc=%d state=%d valid=%u", rc, (int)st.state,
                 (unsigned)st.accounting_valid);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_DENIED, rc, cm);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, st.accounting_valid, cm);
        TEST_ASSERT_EQUAL_INT_MESSAGE((int)VDOG_PRUNER_FAULT, (int)st.state,
                                      "a card fact is a FAULT, never the "
                                      "call-again pause [R3-F9]");
    }

    /* (c) the RESUMED-seek boundary the finding also asked for. A scan handed
     * an offset the reader cannot represent must answer where it stopped and
     * never read a byte it did not seek: the walk refuses BEFORE the open, so
     * not one driver call is made and no EOF is claimed. (DISCLOSED: this is
     * the only resume refusal the shipped scanner can be posed with. The
     * offsets that reach cs_seek_to are exactly the ones vdog_sd_seek accepts
     * - the sd layer's own RANGE face needs an offset ABOVE 0xFFFFFFFF, which
     * the scanner has already refused here, and its NOT_QUALIFIED face needs
     * the session to change state between the open and the seek, which no
     * caller-side pose can arrange.)                                         */
    ffs_counters_snapshot(snap);
    off = 0x100000000ull; /* one past the reader's 32-bit window              */
    eof = 9u;
    seen = 0u;
    rc = vdog_catalog_scan_lines_from(seg_sd(), &cat, journal, &off, 3u, &eof,
                                      r1_count_cb, &seen);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG, rc,
                                  "a resume the reader cannot represent is "
                                  "refused by name, never laundered [R3-F9]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, eof, "and no EOF is claimed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, seen, "nothing was judged");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, ffs_any_call_since(snap),
                                  "and the card was not asked for a single "
                                  "byte it was never offered [R3-F9]");
}

/* [R3-F4] HIGH (with the Lead's ruling: the fix belongs in vdog_sd_dir_close).
 * A listing the driver would not put down is a listing the card STILL holds
 * open. The core used to answer OK and free its slot behind the driver's back:
 * the instance then believed it had no handle, the driver kept counting one,
 * and the next walk opened a SECOND handle on the same directory while the
 * first was still live - so the live-ancestor rule the fake (and a real FatFs)
 * enforces refuses every remove and create under it, forever.
 *
 * Pose: one protection walk whose DIR_CLOSE the card refuses. The pruner must
 * keep the handle as its own to retry, the driver must still count it, and a
 * retry must complete the walk and put the count back to ZERO - a handle the
 * card never released can never be forgotten. */
void test_pru_a_listing_the_card_keeps_is_not_forgotten(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 999ull;
    unsigned snap[FFS_OP_COUNT];
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(a, 0u);
    one[0] = a;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                   "a completed walk leaves no handle");

    /* the card refuses to put the listing down */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->protection_walk_complete,
                                   "the claim moved the tree, so the walk "
                                   "is owed");
    ffs_counters_snapshot(snap);
    FFS_fail_at[FFS_OP_DIR_CLOSE] = (int)(snap[FFS_OP_DIR_CLOSE] + 1u);
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = VDOG_SD_DRV_DENIED;
    rc = vdog_pruner_eval(p, &st);
    FFS_fail_at[FFS_OP_DIR_CLOSE] = 0;
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = 0;
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a walk whose listing the card kept open "
                                  "certifies nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->pin_dir_open,
                                   "the instance still claims the handle it "
                                   "opened [R3-F4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, vdog_sd_dir_open_count(seg_sd()),
                                   "and the DRIVER agrees one is open: the "
                                   "slot was not freed behind the card's back "
                                   "[R3-F4]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, st.protection_walk_complete,
                                    "no EOF is claimed over a listing nobody "
                                    "closed");

    /* the retry: the same instance, the same handle, the walk completes and
     * the driver's count comes back to zero. */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, st.protection_walk_complete,
                                    "the retry finished the walk");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                   "every handle this instance opened is now "
                                   "the card's again [R3-F4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->pin_dir_open,
                                   "and the instance says the same thing");
}

/* [R3-F7] MEDIUM. A refused listing close is a VERDICT, not a note to
 * itself. With [R3-F4] in place the handle stays open, which means the live-
 * ancestor rule refuses every remove and every create under that directory -
 * so a door that goes on asking spends the caller's grant, leaves a .tmp
 * behind, and reports the card as broken for a reason it already knows.
 *
 * Pose: an unpin whose walk-close the card refuses. The door answers with the
 * card's own code, the map KEEPS its claims (over-protecting is the safe
 * direction), and the driver is asked for no remove and no .tmp at all. */
void test_pru_a_refused_listing_close_is_answered_not_recorded(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char rec[VDOG_SD_PATH_MAX + 1u];
    uint64_t prot = 999ull;
    unsigned snap[FFS_OP_COUNT];
    unsigned removes0 = 0u;
    unsigned opens0 = 0u;
    unsigned removes = 99u;
    unsigned opens = 99u;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(a, 0u);
    one[0] = a;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);

    /* the door can only be refused a close it OWES: park the walk mid-listing
     * so the instance holds the handle the card will not take back           */
    p->cfg.dir_entry_budget = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->pin_dir_open,
                                   "the walk parked a handle");
    p->cfg.dir_entry_budget = 64u;

    ffs_counters_snapshot(snap);
    removes0 = FFS_count_hits[FFS_OP_REMOVE];
    opens0 = FFS_count_hits[FFS_OP_OPEN];
    FFS_fail_at[FFS_OP_DIR_CLOSE] = (int)(snap[FFS_OP_DIR_CLOSE] + 1u);
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = VDOG_SD_DRV_DENIED;
    rc = vdog_pruner_unpin(p, PRU_EVENT_A, &prot);
    FFS_fail_at[FFS_OP_DIR_CLOSE] = 0;
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = 0;
    removes = FFS_count_hits[FFS_OP_REMOVE] - removes0;
    opens = FFS_count_hits[FFS_OP_OPEN] - opens0;
    {
        char cm[192];

        snprintf(cm, sizeof(cm), "rc=%d removes=%u opens=%u", rc, removes,
                 opens);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_DENIED, rc,
                                      "the door says the card's own answer "
                                      "[R3-F7]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, removes, cm);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, opens,
                                       "a door that knows the create would be "
                                       "refused asks for nothing [R3-F7]");
    }
    ASSERT_U64_M(PRU_CLIP_PRICE, prot,
                 "the refused withdrawal claimed nothing");
    ASSERT_U64_M(PRU_CLIP_PRICE, p->protected_bytes,
                 "the map keeps its claim: over-protecting is the safe "
                 "direction while the listing is unproven");
    pru_pin_path(rec, sizeof(rec), PRU_EVENT_A);
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(rec),
                                 "and the record the card was not free to give "
                                 "back is still there");

    /* the retry answers with the truth: the record goes and the books follow */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_unpin(p, PRU_EVENT_A, &prot));
    ASSERT_U64_M(0ull, p->protected_bytes, "the claim is gone at last");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(rec), "and so is the record");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                   "with no handle left behind");
}

/* [R3-F4][R3-F8] The lifecycle doors.
 *
 * A listing the card would not take back is a fact about the card, not a
 * detail of this instance: neither init() nor deinit() may walk past it. And
 * vdog_pruner_init() is documented to take storage of ANY prior contents, so
 * with no live instance this module recorded it must not read a single byte
 * of the destination - poison is not a verdict.
 *
 * (a) a re-init over a parked listing answers with the card's own code and
 *     clears NOTHING: not the flag, not the magic, not the map. The parent
 *     asked the card nothing at all and memset the instance around a live
 *     handle - the orphan the driver then refused everything under;
 * (b) once the card lets go, the re-init settles the listing THROUGH THE
 *     CALLER'S driver argument and only then rebuilds;
 * (c) after a deinit the module owes no teardown, so init() memsets and
 *     reads nothing else: fresh storage with poison initialises;
 * (d) deinit over a parked listing answers the card's code and leaves a live
 *     instance behind - every door still answers for it - and the retry,
 *     unrefused, really ends it.                                             */
void test_pru_a_lifecycle_door_never_forgets_a_listing_the_card_kept(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_cfg_t cfg;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    unsigned snap[FFS_OP_COUNT];
    uint8_t is_prot = 9u;
    uint64_t prot = 999ull;
    int rc;

    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;
    prune_up(p, &cat, &cfg);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(a, 0u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);

    /* A claim on the card is what makes the listing worth walking at all. */
    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    ASSERT_U64(PRU_CLIP_PRICE, prot);

    /* Park a listing mid-way: the instance owns a handle the driver counts. */
    p->cfg.dir_entry_budget = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->pin_dir_open,
                                   "the walk really parked a handle");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, vdog_sd_dir_open_count(seg_sd()),
                                   "and the driver agrees it is open");
    p->cfg.dir_entry_budget = 64u; /* the walk itself could now finish       */

    /* (a) refused close: the card's answer, and nothing is cleared. */
    ffs_counters_snapshot(snap);
    FFS_fail_at[FFS_OP_DIR_CLOSE] = (int)(snap[FFS_OP_DIR_CLOSE] + 1u);
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = VDOG_SD_DRV_DENIED;
    rc = vdog_pruner_init(p, seg_sd(), &cat, &cfg);
    FFS_fail_at[FFS_OP_DIR_CLOSE] = 0;
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = 0;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_DENIED, rc,
                                  "the lifecycle door says the card's answer "
                                  "instead of starting over [R3-F8]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->pin_dir_open,
                                   "nothing was cleared over a listing the "
                                   "card kept [R3-F4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, vdog_sd_dir_open_count(seg_sd()),
                                   "the handle is still the card's and the "
                                   "instance's both");

    /* (b) unrefused: the settle puts the listing down, then rebuilds. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_init(p, seg_sd(), &cat, &cfg));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, p->pin_dir_open, "the settle closed it");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                   "and the driver no longer counts one");
    ASSERT_U64_M(0ull, p->protected_bytes,
                 "a re-initialised instance is clean");

    /* (c) after a deinit the module owes no teardown: poison is read by
     * nobody, because there is nothing to settle.                           */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
    memset(p, 0xA5, sizeof(*p));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_pruner_init(p, seg_sd(), &cat, &cfg),
                                  "a first init never judges the bytes it was "
                                  "handed [R3-F8]");
    ASSERT_U64_M(0ull, p->protected_bytes, "and it is a clean instance");
    TEST_ASSERT_EQUAL_UINT8(0u, p->pin_dir_open);

    /* (d) deinit over a listing the card keeps: the card's code, and the
     * instance stays alive on the module's word.                            */
    p->cfg.dir_entry_budget = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->pin_dir_open, "parked again");
    p->cfg.dir_entry_budget = 64u;
    ffs_counters_snapshot(snap);
    FFS_fail_at[FFS_OP_DIR_CLOSE] = (int)(snap[FFS_OP_DIR_CLOSE] + 1u);
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = VDOG_SD_DRV_DENIED;
    rc = vdog_pruner_deinit(p);
    FFS_fail_at[FFS_OP_DIR_CLOSE] = 0;
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = 0;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_DENIED, rc,
                                  "deinit refuses to forget a listing the "
                                  "card kept [R3-F4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->pin_dir_open,
                                   "the flag still stands");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, vdog_sd_dir_open_count(seg_sd()),
                                   "and the driver still counts the handle");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_pruner_protected(p, a,
                                                                 &is_prot),
                                  "a half-torn-down instance is still an "
                                  "instance: its doors answer");

    /* (e) and the retry, unrefused, really ends it. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                   "the handle went back to the card");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_protected(p, a, &is_prot));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_pruner_eval(p, &st));
    memset(p, 0x5A, sizeof(*p));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_init(p, seg_sd(), &cat, &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
}

/* [R3-F3] HIGH, RE-PINNED by Reviewer Round 4. The rule this case owns is
 * unchanged - a pass must not delete a clip the writer has named as its own.
 * What had to change is the half that posed the claim ARRIVING during a pass:
 * the door that handed it to a mailbox is the door [R4-F1] ordered
 * serialized, so it now REFUSES. Two prongs state the whole rule, and the
 * round's report names which side is red at e52ed16d:
 *   (1) a claim made WHILE a pass holds the section is refused having written
 *       nothing, and the pass finishes the decision it had already reached.
 *       That is the price of never letting "your word was taken" and "your
 *       word was never seen" mean the same thing. RED at the parent, where
 *       the mailbox let the claim land and the parked pass deleted the
 *       writer's bytes anyway, having already priced them as free.
 *   (2) a claim made BEFORE the pass stops that pass from deleting the clip
 *       at all, proven structurally: no deletion intent is ever created for
 *       it. GREEN at the parent - round 3 shipped the point-of-no-return
 *       active re-ask - so its teeth are the named mutation MUT-F3a, which
 *       removes that re-ask and lets this prong evict.
 */
void test_pru_a_active_update_just_before_the_delete_stops_the_pass(void)
{
#ifndef ESP_PLATFORM /* host-only: parks a pass inside the driver on a thread */
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_report_t rp;
    char id0[VDOG_SEG_ID_CHARS + 1u];
    char act_at_probe[VDOG_SEG_ID_CHARS + 1u];
    char media[VDOG_SD_PATH_MAX + 1u];
    unsigned spin;
    unsigned bits;
    unsigned have_at_probe;
    unsigned nodes_before;
    int rc;
    pthread_t th;

    /* ---- prong 1: the claim arrives while the pass holds the latch ------ */
    memset(&rp, 0, sizeof(rp));
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id0, 0u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);

    /* one byte short: the pass goes looking for bytes to free, and the ONE
     * candidate this card holds is clip 0                                    */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    FFS_stat_gate_is_target = r2_is_worker;
    __atomic_store_n(&FFS_stat_gate_arm, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&FFS_stat_gate_hit, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_witness, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_pass_rc, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_diag_bits, 0u, __ATOMIC_RELEASE);

    TEST_ASSERT_EQUAL_INT(0, pthread_create(&th, NULL, r2_run_worker, p));
    for (spin = 0u; spin < 200000000u; spin++) {
        if (__atomic_load_n(&FFS_stat_gate_hit, __ATOMIC_ACQUIRE) != 0u) {
            break;
        }
    }
    /* Everything below runs while the pass is PROVABLY inside the driver,
     * holding the latch. NO asserts here - a failed assert longjmps past the
     * join and hangs the suite - so the probe only records.                  */
    (void)vdog_pruner_set_active(p, id0, 7ull); /* statement form on purpose:
        * it compiles against a baseline whose door still returns void, so the
        * parent-overlay measurement can run this case at all                 */
    have_at_probe = (unsigned)p->have_active;
    memcpy(act_at_probe, p->active_clip_id, sizeof(act_at_probe));
    r2_gate_open();
    TEST_ASSERT_EQUAL_INT(0, pthread_join(th, NULL));

    bits = (unsigned)__atomic_load_n(&r2_diag_bits, __ATOMIC_ACQUIRE);
    {
        char dm[224];

        snprintf(dm, sizeof(dm), "hit=%u bits=%u rc=%d have=%u act=%.44s",
                 (unsigned)__atomic_load_n(&FFS_stat_gate_hit,
                                           __ATOMIC_ACQUIRE),
                 bits, (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE),
                 have_at_probe, act_at_probe);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                       __atomic_load_n(&FFS_stat_gate_hit,
                                                       __ATOMIC_ACQUIRE), dm);
        /* The refusal left NO trace: not one field of the witness moved.    */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, have_at_probe,
                                       "a door refused inside a pass bound "
                                       "nothing [R4-F1]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, act_at_probe[0] == '\0' ? 0u : 1u,
                                       "and wrote no name of its own "
                                       "[R4-F1]");
        TEST_ASSERT_TRUE_MESSAGE(
            (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE) == VDOG_OK ||
                (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE) ==
                    VDOG_ERR_PRUNER_BUDGET,
            "the parked pass answers a verdict the module publishes "
            "[R4-F1]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, bits & 256u,
                                       "and it finished the decision it had "
                                       "already reached: the writer was TOLD "
                                       "the pruner had not heard it [R4-F1]");
    }
    pru_clip_path(media, sizeof(media), id0, "video.mjpg");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(media),
                             "the pass that was never told deleted the clip "
                             "it had already priced [R4-F1]");

    /* ---- prong 2: the claim is there BEFORE the pass, so T2 is refused --- */
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id0, 0u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    (void)vdog_pruner_set_active(p, id0, 7ull); /* outside any pass: taken   */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)p->have_active,
                                   "a word made with the section free is "
                                   "taken [R4-F1]");
    TEST_ASSERT_EQUAL_STRING_MESSAGE(id0, p->active_clip_id,
                                     "and the witness names that clip");

    nodes_before = ffs_node_count();
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    memset(&rp, 0, sizeof(rp));
    rc = vdog_pruner_run(p, &rp);
    {
        char dm[192];

        snprintf(dm, sizeof(dm), "rc=%d state=%d ev=%u nodes=%u/%u", rc,
                 (int)rp.state, (unsigned)rp.clips_evicted,
                 ffs_node_count(), nodes_before);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rp.clips_evicted, dm);
        TEST_ASSERT_TRUE_MESSAGE(rc == VDOG_ERR_PRUNER_NO_EVICTABLE ||
                                     rc == VDOG_ERR_PRUNER_BUDGET,
                                 dm);
        /* Structural, not just "the clip is still there": a pass that never
         * reached the point of no return created NO deletion intent, while a
         * pass that reached it and lost the race left a tombstone behind.   */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(nodes_before, ffs_node_count(),
                                       "no deletion intent was ever created "
                                       "for the writer's clip [R3-F3]");
    }
    pru_clip_path(media, sizeof(media), id0, "video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(media),
                                 "and the writer's bytes are still there for "
                                 "the boot that is filling them [R3-F3]");
#else
    TEST_ASSERT_EQUAL_INT(1, 1);
#endif /* !ESP_PLATFORM */
}

/* ==========================================================================
 * [S1.8 R4] Reviewer Round 4 on PR #17 at e52ed16d. Each case below names the
 * finding it closes in its message, and the round's report says for every one
 * of them whether it is RED at e52ed16d or a DISCLOSED regression lock whose
 * teeth are a named mutation. Nothing here re-numbers a shipped claim.
 * ========================================================================== */

/* [R4-F1] BLOCKER. "The writer's word was taken" and "the word was lost" may
 * never share one answer. Round 3 handed the request to a mailbox that was
 * applied at the pass's commit boundary - and the boundary released the
 * mailbox lock BEFORE T2, so a request that arrived in that gap returned to
 * its caller as accepted and was never seen by the deletion below. The door
 * now stands or falls with the module latch: it either writes the witness
 * outside any pass, or it answers VDOG_ERR_PRUNER_BUSY having written
 * NOTHING. Pose: freeze the pass at T2's OWN destination stat (not T0's
 * first stat, which is what [R2-F4]'s gate did) and knock there.            *
 * The assertion that the refused door bound nothing is HEAD-only by
 * construction - the baseline's door returns void, so the shape cannot be
 * posed there at all. Its teeth are therefore the named mutation
 * MUT-F1a (vdog_pruner_set_active() takes no latch): the same probe then
 * writes the witness through the running pass and the BUSY assert reddens.
 * The mirror prong - a word that DID land before the pass stops the deletion
 * - is the re-pinned [R3-F3] case below.                                    */
void test_pru_a_writer_word_at_the_deletion_boundary_is_answered_not_lost(void)
{
#ifdef VDOG_PRUNER_HAS_BUSY /* the baseline has no serialized door to pose   */
#ifndef ESP_PLATFORM /* host-only: parks a pass inside the driver on a thread */
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    char id0[VDOG_SEG_ID_CHARS + 1u];
    char other[VDOG_SEG_ID_CHARS + 1u];
    char media[VDOG_SD_PATH_MAX + 1u];
    char tomb[VDOG_SD_PATH_MAX + 1u]; /* [R5-#6] the candidate's own intent  */
    unsigned spin;
    unsigned bits;
    unsigned have_at_probe;
    unsigned mkdirs_at_arm;
    unsigned mkdirs_at_park;
    uint64_t gen_at_probe;
    uint64_t bytes_at_probe;
    unsigned closes_at_probe;
    int rc_probe;
    int rc_cand;
    int rc_join;
    pthread_t th;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull); /* the one candidate this card holds      */
    pru_clip_id(id0, 0u);
    pru_clip_id(other, 1u); /* a DIFFERENT id: a write-through is then visible
                             * on the witness, not merely on a like-for-like  */
    (void)snprintf(tomb, sizeof(tomb), "%s.json", id0);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    p->have_active = 0u;
    p->active_clip_id[0] = '\0';
    p->active_generation = 424242ull; /* poison: a door that writes is seen   */
    p->active_clip_bytes = 424343ull;

    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull); /* go get bytes     */
    /* [R5-#6] WHICH stat is the boundary, and how the claim is PROVEN. T0's
     * proof, T1's guard and the intent writer all stat the very same name
     * (<root>tombstones/<clip>.json), so "the first stat whose path contains
     * tombstones/" - round 4's gate - stops at T0's probe, where a writer door
     * is not yet refused and a pass is nowhere near a deletion. The
     * candidate's own name pins WHICH clip, the ordinal pins WHICH ask (T0's
     * probe and T1's guard run free), and the writer's mkdir - the only
     * directory creation a pass performs, and the one thing neither T0 nor T1
     * ever does - is the independent witness that the park really is the
     * deletion's.                                                          */
    FFS_stat_gate_is_target = r2_is_worker;
    FFS_stat_gate_substr = tomb;
    FFS_stat_gate_skip = 2u;
    mkdirs_at_arm = FFS_calls[FFS_OP_MKDIR];
    __atomic_store_n(&FFS_stat_gate_seen, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&FFS_stat_gate_arm, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&FFS_stat_gate_hit, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_witness, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_pass_rc, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_diag_bits, 0u, __ATOMIC_RELEASE);
    rc_join = pthread_create(&th, NULL, r2_run_worker, p);
    TEST_ASSERT_EQUAL_INT(0, rc_join);
    for (spin = 0u; spin < 200000000u; spin++) {
        if (__atomic_load_n(&FFS_stat_gate_hit, __ATOMIC_ACQUIRE) != 0u) {
            break;
        }
    }
    /* Everything below runs with the pass PROVABLY inside T2 and the latch in
     * its hand. Probe only - a failed assert longjmps past the join.       */
    mkdirs_at_park = FFS_calls[FFS_OP_MKDIR]; /* the worker is parked in the
                                                * writer's own stat: what the
                                                * pass has created so far is a
                                                * stable, complete figure     */
    rc_probe = vdog_pruner_set_active(p, other, 7ull);
    rc_cand = vdog_pruner_set_active(p, id0, 8ull); /* [R5-#6] THE candidate */
    have_at_probe = (unsigned)p->have_active;
    gen_at_probe = p->active_generation;
    bytes_at_probe = p->active_clip_bytes;
    closes_at_probe = FFS_calls[FFS_OP_DIR_CLOSE];
    FFS_stat_gate_substr = NULL; /* the pass's remaining stats run free     */
    FFS_stat_gate_skip = 0u;
    r2_gate_open();
    TEST_ASSERT_EQUAL_INT(0, pthread_join(th, NULL));

    bits = (unsigned)__atomic_load_n(&r2_diag_bits, __ATOMIC_ACQUIRE);
    {
        char dm[224];

        snprintf(dm, sizeof(dm), "hit=%u bits=%u rc=%d probe=%d",
                 (unsigned)__atomic_load_n(&FFS_stat_gate_hit,
                                           __ATOMIC_ACQUIRE),
                 bits, (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE),
                 rc_probe);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                       __atomic_load_n(&FFS_stat_gate_hit,
                                                       __ATOMIC_ACQUIRE),
                                       dm); /* the pass really reached T2     */
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUSY, rc_probe, dm);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUSY, rc_cand,
                                      "and the same door knocked on THE EXACT "
                                      "clip being deleted answers BUSY too "
                                      "[R5-#6]");
        TEST_ASSERT_TRUE_MESSAGE(
            mkdirs_at_park == mkdirs_at_arm + 1u,
            "the parked stat is the intent writer's own probe, past its "
            "mkdir: the pass stood at the DELETION, not at T0's proof or "
            "T1's guard [R5-#6]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, have_at_probe,
                                       "a door that was refused bound no "
                                       "active clip [R4-F1]");
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(424242ull, gen_at_probe,
                                         "and wrote no figure of its own "
                                         "[R4-F1]");
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(424343ull, bytes_at_probe,
                                         "not one byte of the witness moved "
                                         "[R4-F1]");
        /* One candidate, one disposition: the pass was already inside its
         * deletion when the door knocked, so the eviction is the answer this
         * boot gives - and it is a legal one, because the writer was TOLD the
         * pruner had not heard it. The pair of asserts here pins exactly that
         * conjunction: refused, and the pass completed its decision.        */
        TEST_ASSERT_NOT_EQUAL_MESSAGE(0u, bits & 512u,
                                      "the parked pass still answers a legal "
                                      "verdict [R4-F1]");
        TEST_ASSERT_TRUE_MESSAGE(
            (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE) == VDOG_OK ||
                (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE) ==
                    VDOG_ERR_PRUNER_BUDGET,
            "and the verdict is one the module publishes [R4-F1]");
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes_at_probe, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "the refused door opened or closed nothing "
                                   "[R4-F1]");
    /* The refused word is NOT remembered either: the next door applies
     * nothing, so nothing can land between this pass and the next.          */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)p->have_active,
                                   "no deferred request survives the pass "
                                   "[R4-F1]");
    pru_clip_path(media, sizeof(media), id0, "video.mjpg");
    TEST_ASSERT_TRUE_MESSAGE(
        (p->have_active == 0u) || (ffs_find(media) != NULL),
        "never both: a clip the pruner believes is active is never the one it "
        "deleted [R4-F1]");
#else
    TEST_ASSERT_EQUAL_INT(1, 1); /* the parked-pass rig is host-only          */
#endif /* !ESP_PLATFORM */
#else
    TEST_ASSERT_EQUAL_INT(1, 1); /* baseline: no such door to pose     */
#endif /* VDOG_PRUNER_HAS_BUSY */
}

/* [R4-F1] BLOCKER, the pose BOTH trees answer. The sibling case above pins
 * the refusal CODE, which only a serialized door can answer; this one asks
 * the finding's own question with no feature marker and no return value in
 * it: with a pass provably standing inside T2 - past T0, T1 and both lease
 * asks, parked on the deletion's own destination stat - does a word handed
 * to vdog_pruner_set_active() reach the witness? Round 3's mailbox said yes
 * for the requests its boundary happened to drain and NO for the ones that
 * arrived in the window it released the mailbox lock, and the window was
 * exactly here, because the boundary ran BEFORE T2. So this case is RED at
 * e52ed16d on "the writer's word never reached the witness": the baseline
 * adopts the new active clip while the deletion of another one is already
 * in flight, which is the state the stage may never enter - a pruner that
 * believes X is active while it has just removed Y is not able to say what
 * it protected. HEAD answers the call, writes nothing, and the pass finishes
 * the disposition it had already chosen.                                 */
void test_pru_a_writer_word_at_the_deletion_boundary_is_never_adopted(void)
{
#ifndef ESP_PLATFORM /* host-only: parks a pass inside the driver on a thread */
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    char id0[VDOG_SEG_ID_CHARS + 1u];
    char other[VDOG_SEG_ID_CHARS + 1u];
    char media[VDOG_SD_PATH_MAX + 1u];
    char tomb[VDOG_SD_PATH_MAX + 1u]; /* [R5-#6] the candidate's own intent  */
    unsigned spin;
    unsigned bits;
    unsigned have_at_probe;
    unsigned mkdirs_at_arm;
    unsigned mkdirs_at_park;
    uint64_t gen_at_probe;
    uint64_t bytes_at_probe;
    unsigned closes_at_probe;
    int rc_join;
    pthread_t th;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull); /* the one candidate this card holds      */
    pru_clip_id(id0, 0u);
    pru_clip_id(other, 1u); /* a DIFFERENT id: a write-through is then visible
                             * on the witness, not merely on a like-for-like  */
    (void)snprintf(tomb, sizeof(tomb), "%s.json", id0);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    p->have_active = 0u;
    p->active_clip_id[0] = '\0';
    p->active_generation = 424242ull; /* poison: a door that writes is seen   */
    p->active_clip_bytes = 424343ull;

    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull); /* go get bytes     */
    /* [R5-#6] WHICH stat is the boundary, and how the claim is PROVEN. T0's
     * proof, T1's guard and the intent writer all stat the very same name
     * (<root>tombstones/<clip>.json), so "the first stat whose path contains
     * tombstones/" - round 4's gate - stops at T0's probe, where a writer door
     * is not yet refused and a pass is nowhere near a deletion. The
     * candidate's own name pins WHICH clip, the ordinal pins WHICH ask (T0's
     * probe and T1's guard run free), and the writer's mkdir - the only
     * directory creation a pass performs, and the one thing neither T0 nor T1
     * ever does - is the independent witness that the park really is the
     * deletion's.                                                          */
    FFS_stat_gate_is_target = r2_is_worker;
    FFS_stat_gate_substr = tomb;
    FFS_stat_gate_skip = 2u;
    mkdirs_at_arm = FFS_calls[FFS_OP_MKDIR];
    __atomic_store_n(&FFS_stat_gate_seen, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&FFS_stat_gate_arm, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&FFS_stat_gate_hit, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_witness, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_pass_rc, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_diag_bits, 0u, __ATOMIC_RELEASE);
    rc_join = pthread_create(&th, NULL, r2_run_worker, p);
    TEST_ASSERT_EQUAL_INT(0, rc_join);
    for (spin = 0u; spin < 200000000u; spin++) {
        if (__atomic_load_n(&FFS_stat_gate_hit, __ATOMIC_ACQUIRE) != 0u) {
            break;
        }
    }
    /* Everything below runs with the pass PROVABLY inside T2 and the latch in
     * its hand. Probe only - a failed assert longjmps past the join.       */
    /* Statement form on purpose: the baseline's door returns void, and
     * what this case pins is the EFFECT, which both trees must answer.
     * The return code itself is the sibling case's prong.             */
    mkdirs_at_park = FFS_calls[FFS_OP_MKDIR]; /* [R5-#6] snapshot at the park */
    (void)vdog_pruner_set_active(p, other, 7ull);
    /* [R5-#6] and on the very clip the pass is deleting: the effect a refused
     * door owes is the same whatever id the caller names.                  */
    (void)vdog_pruner_set_active(p, id0, 8ull);
    have_at_probe = (unsigned)p->have_active;
    gen_at_probe = p->active_generation;
    bytes_at_probe = p->active_clip_bytes;
    closes_at_probe = FFS_calls[FFS_OP_DIR_CLOSE];
    FFS_stat_gate_substr = NULL; /* the pass's remaining stats run free     */
    FFS_stat_gate_skip = 0u;
    r2_gate_open();
    TEST_ASSERT_EQUAL_INT(0, pthread_join(th, NULL));

    bits = (unsigned)__atomic_load_n(&r2_diag_bits, __ATOMIC_ACQUIRE);
    {
        char dm[224];

        snprintf(dm, sizeof(dm), "hit=%u bits=%u rc=%d",
                 (unsigned)__atomic_load_n(&FFS_stat_gate_hit,
                                           __ATOMIC_ACQUIRE),
                 bits, (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE));
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                       __atomic_load_n(&FFS_stat_gate_hit,
                                                       __ATOMIC_ACQUIRE),
                                       dm); /* the pass really reached T2     */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, have_at_probe,
                                       "the writer's word never reached the "
                                       "witness through a "
                                       "running pass [R4-F1]");
        TEST_ASSERT_TRUE_MESSAGE(
            mkdirs_at_park == mkdirs_at_arm + 1u,
            "the parked stat is the intent writer's own probe, past its "
            "mkdir: the pass stood at the DELETION, not at T0's proof or "
            "T1's guard [R5-#6]");

        TEST_ASSERT_EQUAL_UINT64_MESSAGE(424242ull, gen_at_probe,
                                         "and wrote no figure of its own "
                                         "[R4-F1]");
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(424343ull, bytes_at_probe,
                                         "not one byte of the witness moved "
                                         "[R4-F1]");
        /* One candidate, one disposition: the pass was already inside its
         * deletion when the door knocked, so the eviction is the answer this
         * boot gives - and it is a legal one, because the writer was TOLD the
         * pruner had not heard it. The pair of asserts here pins exactly that
         * conjunction: refused, and the pass completed its decision.        */
        TEST_ASSERT_NOT_EQUAL_MESSAGE(0u, bits & 512u,
                                      "the parked pass still answers a legal "
                                      "verdict [R4-F1]");
        TEST_ASSERT_TRUE_MESSAGE(
            (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE) == VDOG_OK ||
                (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE) ==
                    VDOG_ERR_PRUNER_BUDGET,
            "and the verdict is one the module publishes [R4-F1]");
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes_at_probe, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "the refused door opened or closed nothing "
                                   "[R4-F1]");
    /* The refused word is NOT remembered either: the next door applies
     * nothing, so nothing can land between this pass and the next.          */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)p->have_active,
                                   "no deferred request survives the pass "
                                   "[R4-F1]");
    pru_clip_path(media, sizeof(media), id0, "video.mjpg");
    TEST_ASSERT_TRUE_MESSAGE(
        (p->have_active == 0u) || (ffs_find(media) != NULL),
        "never both: a clip the pruner believes is active is never the one it "
        "deleted [R4-F1]");
#else
    TEST_ASSERT_EQUAL_INT(1, 1); /* the parked-pass rig is host-only          */
#endif /* !ESP_PLATFORM */
}

/* [R4-F2] HIGH. Which instance the module owes a teardown for is a FACT about
 * an instance, never a global bit. Pose: A live with a listing the card holds
 * open for it, and a B whose bytes were never written by anyone (0xA5 fill,
 * plus a real parked handle planted below). init(B) may read NOTHING of B -
 * the header's own contract allows the destination to be uninitialised
 * storage - so it neither closes a handle it was not told about nor believes
 * one it found by accident. Round 3 read p->pin_dir_open out of the fresh
 * bytes and tried to release whatever it found there.                       */
void test_pru_init_of_a_fresh_instance_reads_no_word_it_was_never_given(void)
{

#ifndef ESP_PLATFORM /* [R5-#8] the fixtures this case needs are
                     * file-scope BSS, and plan §8 forbids them in an
                     * embedded build (§12's stack-or-host rule); the
                     * embedded test app only links, so the case runs
                     * where it is posed.                            */
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_t *const fresh = PRU_FRESH; /* named storage above: the
     * module has never seen this pointer [R8-#3][M6]                   */
    vdog_sd_dir_t live_dir;
    vdog_pruner_cfg_t cfg;
    unsigned closes;
    int rc;

    prune_up(p, &cat, NULL);
    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;

    /* [R7-#1] The module publishes ONE live pruner, so the seat `prune_up`
     * just took has to be given back before this case can ask for a FIRST
     * init of `fresh`: a second pointer is now refused CAPACITY, which is the
     * right answer and a different question. The pose below - nothing live,
     * poisoned destination - is exactly what the case's own docstring asks
     * for ("with no live instance this module recorded it must not read a
     * single byte of the destination").                                    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));

    /* A handle that is REAL on this card, so a stray close of it is a driver
     * event the case can count rather than an error nobody notices.         */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_open(seg_sd(),
                                           PUB_ROOT_PREFIX "clips",
                                           &live_dir));
    memset(fresh, 0xA5, sizeof(*fresh));
    fresh->sd = seg_sd();
    fresh->pin_dir = live_dir;
    fresh->pin_dir_open = 1u; /* the junk a reader must not believe         */

    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    rc = vdog_pruner_init(fresh, seg_sd(), &cat, &cfg);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a fresh destination is initialised, not "
                                  "interrogated [R4-F2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "init closed nothing it was never asked to "
                                   "close [R4-F2]");
    /* The planted handle is still the opener's to retire, and the module's
     * record names the instance it actually owes.                           */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(seg_sd(), &live_dir));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(fresh));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
#else
    TEST_ASSERT_EQUAL_INT(1, 1); /* embedded: no fixture room [R5-#8] */
#endif /* !ESP_PLATFORM */
}

/* [R4-F2] HIGH, second face. Rebinding an instance to a DIFFERENT card must
 * retire what the OLD card is still owed. Round 3 pointed the close at the
 * INCOMING binding, so the old card kept the listing (and its live-ancestor
 * guard kept refusing every remove and rename under it) while the new one was
 * asked to close a handle it never opened.                                   */
void test_pru_a_rebind_to_a_new_card_closes_what_the_old_card_owed(void)
{

#ifndef ESP_PLATFORM /* [R5-#8] the fixtures this case needs are
                     * file-scope BSS, and plan §8 forbids them in an
                     * embedded build (§12's stack-or-host rule); the
                     * embedded test app only links, so the case runs
                     * where it is posed.                            */
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    static vdog_sd_t card_b;
    static vdog_catalog_t cat_b;
    static vdog_sd_config_t cfg_b;
    vdog_sd_dir_t live_dir;
    vdog_pruner_cfg_t cfg;
    unsigned closes;
    int rc;

    prune_up(p, &cat, NULL);
    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;

    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_open(seg_sd(),
                                           PUB_ROOT_PREFIX "clips",
                                           &live_dir));
    p->pin_dir = live_dir; /* pretend a walk parked this listing, as the walk
                           * does when its grant runs out inside the driver   */
    p->pin_dir_open = 1u;
    TEST_ASSERT_EQUAL_UINT8(1u, vdog_sd_dir_open_count(seg_sd()));

    /* A second, genuinely different sd_t over the same fake driver.         */
    memset(&card_b, 0, sizeof(card_b));
    memset(&cfg_b, 0, sizeof(cfg_b));
    cfg_b.pins = vdog_sd_reviewed_map;
    cfg_b.spi_hz = 40000000u;
    cfg_b.spi_mode = 0u;
    cfg_b.cs_pull_up = 1u;
    cfg_b.chunk_max = 512u;
    cfg_b.stall_timeout_us = 1000000u;
    cfg_b.record_prefix = PUB_ROOT_PREFIX;
    cfg_b.now_us = ffs_now_us;
    cfg_b.now_ctx = NULL;
    cfg_b.drv = fake_fs_driver();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&card_b, &cfg_b));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&card_b));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&card_b));
    /* The listing stays the OLD card's ledger entry: card B never opened it,
     * so a close driven through the INCOMING binding is refused by the card
     * that cannot answer for that handle, and only retiring through the
     * instance's own recorded sd puts it down. That is what the two asserts
     * below separate.                                                     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat_b, &card_b,
                                            PUB_ROOT_PREFIX));

    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    rc = vdog_pruner_init(p, &card_b, &cat_b, &cfg); /* the rebind   */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "rebinding to another card is a legal "
                                  "re-initialisation [R4-F2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes + 1u, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "the OLD card was asked for the close it is "
                                   "owed [R4-F2]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                    "the old card holds no listing this module "
                                    "forgot [R4-F2]");
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_dir_open_count(&card_b));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
    (void)vdog_sd_shutdown(&card_b);
#else
    TEST_ASSERT_EQUAL_INT(1, 1); /* embedded: no fixture room [R5-#8] */
#endif /* !ESP_PLATFORM */
}

/* [R4-F2] HIGH, third face, [R7-#1] RE-PINNED. What this case owns has not
 * moved - retiring one instance may never lose another's parked listing - but
 * the round-6 pose for it has. Under ONE live authority a second instance
 * never becomes live at all, so the claim is now carried by the REFUSAL: with
 * A holding the seat and owing the card a §5.4 listing, init(B) answers
 * VDOG_ERR_PRUNER_CAPACITY having asked the card NOTHING, A's listing is still
 * counted by the driver, deinit of a never-live B closes nothing of A's, and
 * the door that finally retires A is still the one that closes it. Round 6's
 * "init of a second instance is allowed" is gone by the Lead's ruling: a
 * second accepted pruner deletes with no knowledge of the first one's leases.
 *
 * The alias leg (a byte-for-byte copy of A) and the stranger leg (0xA5
 * storage the module never stamped) are [R4-F2]'s shipped contracts and are
 * unchanged: both answer VDOG_OK with zero driver asks, because a pointer this
 * module does not publish is read by NOTHING [R7-#3].                       */
void test_pru_retiring_one_instance_never_forgets_another_s_debt(void)
{

#ifndef ESP_PLATFORM /* [R5-#8] the fixtures this case needs are
                     * file-scope BSS, and plan §8 forbids them in an
                     * embedded build (§12's stack-or-host rule); the
                     * embedded test app only links, so the case runs
                     * where it is posed.                            */
    vdog_pruner_t *const a = pru_slot();
    vdog_pruner_t *const b = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_t *const stranger = PRU_STRANGER; /* named storage above:
     * nobody has ever initialised it [R8-#3][M6]                        */
    vdog_sd_dir_t live_dir;
    vdog_pruner_cfg_t cfg;
    unsigned closes;
    int rc;

    prune_up(a, &cat, NULL);
    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;

    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_open(seg_sd(),
                                           PUB_ROOT_PREFIX "clips",
                                           &live_dir));
    a->pin_dir = live_dir; /* A owes the card a close                         */
    a->pin_dir_open = 1u;
    TEST_ASSERT_EQUAL_UINT8(1u, vdog_sd_dir_open_count(seg_sd()));

    /* ---- the record survives a lifecycle call on an ALIAS.
     * pru_live() reads only the magic, so a caller that copied the published
     * struct by value hands the module storage that LOOKS live while the
     * module's own record still names the instance it published. Round 3's
     * single global bit made that call fatal to the published instance's
     * debt: the record went clear, no lifecycle door could name A's parked
     * listing again, and the card counted that dir for the rest of the mount
     * while the live-ancestor rule refused every remove under
     * <root>/protection/events/. deinit() of an alias retires the ALIAS; the
     * obligation the module recorded stays askable, and the door that proves
     * it is the one that reads the record: re-initialising A.              */
    memset(b, 0, sizeof(*b));
    memcpy(b, a, sizeof(*b)); /* the caller's duplicate                     */
    b->pin_dir_open = 0u;       /* it holds nothing of its own to give back   */
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(b));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "an alias that holds no listing closes "
                                   "nothing of its own [R4-F2]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, vdog_sd_dir_open_count(seg_sd()),
                                    "A's listing is still the card's, still "
                                    "the module's to ask about [R4-F2]");
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_init(a, seg_sd(), &cat, &cfg));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes + 1u, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "a lifecycle call on an alias may not make "
                                   "the published instance's parked listing "
                                   "unaskable [R4-F2]");
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_dir_open_count(seg_sd()));

    /* The legs below ask the doors that settle a parked listing, so A owes
     * one again.                                                            */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_open(seg_sd(),
                                           PUB_ROOT_PREFIX "clips",
                                           &live_dir));
    a->pin_dir = live_dir;
    a->pin_dir_open = 1u;
    TEST_ASSERT_EQUAL_UINT8(1u, vdog_sd_dir_open_count(seg_sd()));

    memset(b, 0, sizeof(*b));
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    /* [R7-#1] RE-PINNED from VDOG_OK: B cannot take the seat while A holds
     * it, and the refusal is the strongest form of "B never touched A's
     * debt" - it never became anything at all. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_PRUNER_CAPACITY,
        vdog_pruner_init(b, seg_sd(), &cat, &cfg),
        "a second instance is refused while the live one owes a listing "
        "[R7-#1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "the refusal asked the card for NOTHING");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        "A's listing survived an init it did not get [R7-#1]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(b));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "retiring B closed nothing of A's "
                                   "[R4-F2]");
    /* And A is still owed: its listing survives B's retirement, and the
     * next door that retires A is the one that closes it.                   */
    TEST_ASSERT_EQUAL_UINT8(1u, vdog_sd_dir_open_count(seg_sd()));
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(a));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes + 1u, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "A's listing is still the module's to "
                                   "release [R4-F2]");
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_dir_open_count(seg_sd()));

    memset(stranger, 0xA5, sizeof(*stranger));
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    rc = vdog_pruner_deinit(stranger);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "an instance the module never stamped is not "
                                  "this module's to refuse [R4-F2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "and it read nothing of it either: no "
                                   "driver ask [R4-F2]");
#else
    TEST_ASSERT_EQUAL_INT(1, 1); /* embedded: no fixture room [R5-#8] */
#endif /* !ESP_PLATFORM */
}

/* [R4-F4] HIGH, first face. The selection floor records what the card has
 * ALREADY refused, so the next scan may skip it. Round 3 kept the EARLIER of
 * (the floor, this candidate) - so a run of card-blocked candidates left the
 * floor parked on the FIRST one and every re-scan re-registered and re-asked
 * all the rest, paying their proof and their .part stat again, while the clean
 * clip behind them waited. The floor is a total order and it moves FORWARD. */
void test_pru_the_selection_floor_records_the_newest_refusal(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_report_t rp;
    char id[VDOG_SEG_ID_CHARS + 1u];
    char path[VDOG_SD_PATH_MAX + 1u];
    unsigned stats_before;
    unsigned stats_used;
    unsigned i;
    unsigned calls;
    int rc;

    prune_up(p, &cat, NULL);
    for (i = 0u; i < 5u; ++i) { /* five the card refuses: writer residue  */
        pru_publish(&cat, i, 20ull + (uint64_t)i);
    }
    for (i = 0u; i < 5u; ++i) {
        pru_clip_id(id, i);
        pru_clip_path(path, sizeof(path), id, "video.mjpg.part");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, (const uint8_t *)"x",
                                                1u));
    }
    pru_publish(&cat, 6u, 40ull); /* and the clean clip behind them       */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);

    stats_before = FFS_calls[FFS_OP_STAT];
    for (calls = 0u; calls < 12u; ++calls) {
        rc = vdog_pruner_run(p, &rp);
        pru_clip_id(id, 6u);
        pru_clip_path(path, sizeof(path), id, "video.mjpg");
        if (ffs_find(path) == NULL) {
            break; /* the clean clip is gone: the pass got there          */
        }
        TEST_ASSERT_TRUE_MESSAGE(rc == VDOG_ERR_PRUNER_BUDGET ||
                                     rc == VDOG_OK ||
                                     rc == VDOG_ERR_PRUNER_NO_EVICTABLE,
                                 "every interim verdict is one the module "
                                 "publishes [R4-F4]");
    }
    stats_used = FFS_calls[FFS_OP_STAT] - stats_before;

    {
        char dm[192];

        snprintf(dm, sizeof(dm), "beyond=%llu valid=%u stats=%u calls=%u",
                 (unsigned long long)p->beyond_order, (unsigned)p->beyond_valid,
                 stats_used, calls);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)p->beyond_valid, dm);
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(
            24ull, p->beyond_order,
            "the floor names the NEWEST refusal, not the first one [R4-F4]");
        /* The price half: with the floor on the newest refusal the re-scan
         * registers only the clean clip, so the run to that eviction costs
         * roughly one candidate's asks. A floor parked on the FIRST refusal
         * re-asks the other four every round - 4 x (T0's proof + T1's .part
         * stat) = 28 driver stats on top. The bound below is the figure the
         * round-4 report measures on BOTH trees; it is stated as measured
         * only after that measurement is in the report.                     */
        TEST_ASSERT_TRUE_MESSAGE(stats_used <= 60u, dm);
        TEST_ASSERT_TRUE_MESSAGE(calls <= 4u, dm);
    }
    pru_clip_id(id, 6u);
    pru_clip_path(path, sizeof(path), id, "video.mjpg");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "and the clean clip behind the answered run "
                             "reached its eviction [R4-F4]");
    for (i = 0u; i < 5u; ++i) {
        pru_clip_id(id, i);
        pru_clip_path(path, sizeof(path), id, "video.mjpg");
        TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                     "a candidate the card refused is still "
                                     "there [R4-F4]");
    }
}

/* [R4-F4] HIGH, second face. A row the pass could not prove - it aged out
 * between Phase A and the moment Phase B asked - is retired WITHOUT the card
 * ever being asked to delete anything. That retirement owes the re-scan debt
 * exactly as the card-block path does, and the shape that makes the debt
 * matter is the one [R1-F4] named: the register OVERFLOWS, so the oldest K
 * entries are all answered rows and the clean clip behind them is a fact no
 * walk has ever visited. Without the debt the pass reaches "asked, and
 * nothing eligible" and calls it FULL over a card that still holds a
 * provable clip - a false FULL, which is the one verdict this stage may
 * never invent. Pose: nine clips for a register of K, the K registered rows
 * all unprovable, the ninth clean. RED at e52ed16d on the last assert (the
 * clip is never found: round 3 owed the debt only to the card-block path).  */
void test_pru_a_row_that_aged_out_owes_the_rewalk_that_finds_a_clean_clip(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_report_t rp;
    char id[VDOG_SEG_ID_CHARS + 1u];
    char path[VDOG_SD_PATH_MAX + 1u];
    unsigned i;
    unsigned calls;
    unsigned stale_seen = 0u;
    unsigned rescan_seen = 0u;
    unsigned overflow_seen = 0u;
    int rc;

    prune_up(p, &cat, NULL);
    for (i = 0u; i < VDOG_PRUNER_REGISTER_K + 1u; ++i) { /* one past K     */
        pru_publish(&cat, i, 30ull + (uint64_t)i);
    }
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st); /* the first walk: it fills the register and
                           * overflows, which is what makes the last clip
                           * unreachable without a paid re-scan             */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNER_REGISTER_K,
                                   (unsigned)p->register_live,
                                   "the register is full of answered rows ");

    /* Every REGISTERED row ages out: the card no longer proves it, so Phase
     * B retires it unanswered and never bills the card a deletion.          */
    for (i = 0u; i < VDOG_PRUNER_REGISTER_K; ++i) {
        pru_clip_id(id, i);
        pru_clip_path(path, sizeof(path), id, "frames.jsonl");
        pru_remove(path);
    }
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);

    for (calls = 0u; calls < 16u; ++calls) {
        memset(&rp, 0, sizeof(rp));
        rc = vdog_pruner_run(p, &rp);
        if (rp.stale_candidates != 0u) {
            stale_seen = 1u;
        }
        if (p->rescan_owed != 0u) {
            rescan_seen = 1u;
        }
        if (p->scan_overflow != 0u) {
            overflow_seen = 1u; /* the pose's own precondition             */
        }
        pru_clip_id(id, VDOG_PRUNER_REGISTER_K);
        pru_clip_path(path, sizeof(path), id, "video.mjpg");
        if (ffs_find(path) == NULL) {
            break; /* the re-walk found the clip no scan had visited       */
        }
        TEST_ASSERT_TRUE_MESSAGE(rc == VDOG_ERR_PRUNER_BUDGET ||
                                     rc == VDOG_OK ||
                                     rc == VDOG_ERR_PRUNER_NO_EVICTABLE,
                                 "every interim verdict is one the module "
                                 "publishes [R4-F4]");
    }
    {
        char dm[192];

        snprintf(dm, sizeof(dm), "calls=%u stale=%u rescan=%u ev=%u", calls,
                 stale_seen, rescan_seen, (unsigned)rp.clips_evicted);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, stale_seen,
                                       "the rows that aged out were answered "
                                       "as stale, not as freed [R4-F4]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, rescan_seen,
                                       "and a retirement the card was never "
                                       "asked for owes a walk that has not "
                                       "been paid [R4-F4]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, overflow_seen,
                                       "and the register really did overflow "
                                       "over an unseen clip [R1-F4]");
    }
    pru_clip_id(id, VDOG_PRUNER_REGISTER_K);
    pru_clip_path(path, sizeof(path), id, "video.mjpg");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(path),
                             "the debt is what makes the next pass look "
                             "again: the clean clip behind an answered "
                             "register reached its eviction [R4-F4]");
}
/* [R4-F5] HIGH. The Reviewer's named regression: cache E1 -> A, E2 -> B;
 * E1's durable record then changes to name B. Unpinning E1 by the CURRENT
 * on-card list debits E2's reference to B and orphans A's charge: a clip
 * somebody else still holds protected becomes evictable, and bytes nobody
 * claims stay charged forever. The receipt is the only witness of what THIS
 * event was charged for, so the receipt is what gets released.               */
void test_pru_unpin_releases_the_receipt_not_the_cards_latest_word(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_report_t rp;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    char rec[VDOG_SD_PATH_MAX + 1u];
    char media[VDOG_SD_PATH_MAX + 1u];
    char text[384];
    char *at;
    char *cut;
    uint64_t prot = 0ull;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 10ull); /* A, the older clip                      */
    pru_publish(&cat, 1u, 11ull); /* B, the newer one                       */
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);

    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    one[0] = b;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_B, one, 1u,
                                                   &prot));
    TEST_ASSERT_EQUAL_UINT64((uint64_t)(2ull * (uint64_t)PRU_CLIP_PRICE),
                             p->protected_bytes);

    /* E1's durable record is rewritten to name B: the same grammar, its own
     * CRC vouching for the bytes, so the only thing left to believe is the
     * cached receipt this module holds for E1.                              */
    pru_pin_path(rec, sizeof(rec), PRU_EVENT_A);
    TEST_ASSERT_TRUE_MESSAGE(pru_read_text(rec, text, sizeof(text)) == 1,
                             "the record this module wrote is readable");
    at = strstr(text, a);
    TEST_ASSERT_NOT_NULL_MESSAGE(at, "and it names A");
    memcpy(at, b, strlen(b));
    cut = strstr(text, ",\"crc32\":\"");
    TEST_ASSERT_NOT_NULL_MESSAGE(cut, "and it carries its own proof");
    *cut = '\0';
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, pru_forge_selfvouched(rec, text),
                                  "the tampered record vouches for itself");

    rc = vdog_pruner_unpin(p, PRU_EVENT_A, &prot);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "giving a claim back never depends on what "
                                  "the card says its name holds [R4-F5]");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(
        (uint64_t)PRU_CLIP_PRICE, p->protected_bytes,
        "A's charge retired and B's claim untouched: a debit taken from the "
        "card's current list would have taken E2's B and left A's bytes "
        "charged [R4-F5]");

    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    (void)vdog_pruner_run(p, &rp);
    pru_clip_path(media, sizeof(media), b, "video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(media),
                                 "the clip the OTHER event still protects was "
                                 "not evicted [R4-F5]");
    pru_clip_path(media, sizeof(media), a, "video.mjpg");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(media),
                             "and the clip nobody protects any more is the one "
                             "that left [R4-F5]");
}

/* [R4-F6] HIGH. Bytes under one of our own protection names that do not
 * certify themselves stop the walk (the shipped [M3] rule: no eviction runs
 * over a claim nobody can read) - but they must not become a permanent lock on
 * protection itself. Round 3 refused to unpin such a record, so its owner
 * could neither re-file nor give the name back, protection_stale never
 * cleared, and every later pin() of that event was refused: a corrupted file
 * disabled protection forever. The repair door is unpin(): giving a name back
 * needs nothing from bytes that cannot vouch for themselves.                 */
void test_pru_a_damaged_record_can_still_give_its_name_back(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_sd_stat_t probe;
    vdog_pruner_cfg_t cfg;
    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    char c[VDOG_SEG_ID_CHARS + 1u];
    char rec[VDOG_SD_PATH_MAX + 1u];
    char text[384];
    uint64_t prot = 0ull;
    uint64_t prot_b = 0ull;
    uint64_t want = 0ull;
    unsigned asks;
    int rc;

    /* The ceiling is posed at exactly TWO claims' price, which is what makes
     * the repair a QUOTA question rather than a freebie: after the damaged
     * record gives its name back the re-file must land, and one claim more
     * than that must be refused [R5-#7].                                   */
    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 2ull * PRU_CLIP_PRICE;
    pru_up_cfg(p, &cat, 8u, &cfg);
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_publish(&cat, 2u, 73ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_clip_id(c, 2u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);

    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    one[0] = b;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_pruner_pin(p, PRU_EVENT_B, one, 1u,
                                                  &prot_b),
                                  "the second claim fits exactly at the posed "
                                  "ceiling [R5-#7]");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(2ull * PRU_CLIP_PRICE, p->protected_bytes,
                                     "and the ceiling really is where the case "
                                     "posed it [R5-#7]");

    pru_pin_path(rec, sizeof(rec), PRU_EVENT_A);
    TEST_ASSERT_TRUE_MESSAGE(pru_read_text(rec, text, sizeof(text)) == 1,
                             "the record is there to be damaged");
    { /* break the bytes WITHOUT touching the CRC field: the file no longer
       * certifies itself, which is the damage this finding is about        */
        char *first = strchr(text, '{');

        TEST_ASSERT_NOT_NULL_MESSAGE(first, "and it is a JSON record");
        first[1] = (first[1] == 'x') ? 'y' : 'x';
    }
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(rec, (const uint8_t *)text,
                                            (uint32_t)strlen(text)));

    pru_reowe_walk(p);
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_RANGE, rc,
                                  "bytes that are not a record are not an "
                                  "all-clear either [M3]");
    TEST_ASSERT_EQUAL_UINT8(0u, st.accounting_valid);

    rc = vdog_pruner_unpin(p, PRU_EVENT_A, &prot);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a damaged record can still give its name "
                                  "back: repair must not need the bytes that "
                                  "cannot vouch for themselves [R4-F6]");
    /* [R5-#7] The claim is that the NAME is gone, so it is checked the way a
     * name is checked: a real vdog_sd_stat_t and the card's own exists
     * verdict. Round 4 passed NULL, and vdog_sd_stat() refuses a null output
     * with VDOG_ERR_INVALID_ARG before it ever reaches the driver - the
     * assert was green for the wrong reason and would have stayed green with
     * the record still on the card.                                         */
    rc = vdog_sd_stat(seg_sd(), rec, &probe);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "asking the card about the name is itself a "
                                  "successful question [R5-#7]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, probe.exists,
                                    "and the damaged record really is gone "
                                    "from the card [R5-#7]");
    /* Proof the stat can answer "there" too, so "gone" above is not the shape
     * of a probe that never sees anything: the surviving sibling's record,
     * same door, same card, answers exists == 1.                           */
    pru_pin_path(rec, sizeof(rec), PRU_EVENT_B);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stat(seg_sd(), rec, &probe));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, probe.exists,
                                    "the sibling claim is still on the card, "
                                    "so the door sees records [R5-#7]");

    pru_reowe_walk(p);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st); /* the view completes once the damage is gone: the
                           * repair is what was holding it open             */
    TEST_ASSERT_EQUAL_UINT8(1u, st.accounting_valid);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, p->pins_loaded,
                                   "and exactly the one claim that was never "
                                   "damaged is folded [R5-#7]");

    /* ---- the repair re-FILES, and the ceiling still means it ------------ */
    one[0] = a;
    rc = vdog_pruner_pin(p, PRU_EVENT_A, one, 1u, &prot);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the name the damaged record gave back is "
                                  "re-filable, and at the posed ceiling that "
                                  "is the room the repair needed [R5-#7]");
    TEST_ASSERT_EQUAL_UINT64(2ull * PRU_CLIP_PRICE, p->protected_bytes);
    pru_pin_path(rec, sizeof(rec), PRU_EVENT_A);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stat(seg_sd(), rec, &probe));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, probe.exists,
                                    "re-filed on the card, not just in the "
                                    "cache [R5-#7]");

    /* One claim more than the ceiling: refused, and a refusal that moves
     * nothing - no bytes, no record. That is the half round 4 never asked.  */
    asks = FFS_calls[FFS_OP_WRITE];
    one[0] = c;
    rc = vdog_pruner_pin(p, PRU_EVENT_C, one, 1u, &want);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_QUOTA, rc,
                                  "over the ceiling the door refuses - the "
                                  "repair did not spend the ceiling open "
                                  "[R5-#7]");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(2ull * PRU_CLIP_PRICE, p->protected_bytes,
                                     "a refusal moves the protected total by "
                                     "zero [M3]");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(2ull * PRU_CLIP_PRICE, want,
                                     "and it answers the caller's figure "
                                     "unmoved [M3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(asks, FFS_calls[FFS_OP_WRITE],
                                   "a refused claim writes no record to the "
                                   "card [R5-#7]");
    pru_pin_path(rec, sizeof(rec), PRU_EVENT_C);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stat(seg_sd(), rec, &probe));
    TEST_ASSERT_EQUAL_UINT8(0u, probe.exists);
}

/* [R4-F7] MEDIUM. The lease question must be asked, and answered, at the
 * point of no return - T2, the deletion intent - not only at T0. Two prongs,
 * because "mutually exclusive" needs both directions:
 *   (1) while the pass is PROVABLY inside T2's destination stat, a lease for
 *       that very candidate cannot be taken: the latch is the pass's, so the
 *       grant is refused and the eviction stands. One candidate, one
 *       disposition.
 *   (2) a lease that was already there when the pass started stops the
 *       eviction BEFORE T2 - pinned here by the T2 stat never being reached
 *       at all, which is a structural claim a "the clip survived" assert
 *       alone cannot make (a pass that never got that far also leaves the
 *       clip alone).
 * How this is MEASURED, and what each half of the pair is worth:
 * TIER, MEASURED: this case is GREEN on a pristine e52ed16d overlay. It has
 * to be - the finding is a TEST finding ("the lease test still misses the T2
 * final-guard contention point; plan T-12 requires an overlapping
 * lease_grant() attempt AT T2 on that exact candidate, verifying mutually
 * exclusive disposition"), and the pair that makes the answer true was
 * already shipped in round 3. Its teeth are therefore the named mutations,
 * each applied to its own copy of this tree:
 *   MUT-F7a (the lease door takes no latch) and MUT-F7c (no latch AND no
 *       point-of-no-return re-ask) both redden prong (1), and they redden it
 *       on the HAZARD first: a grant lands, and the pass deletes the very
 *       clip a caller has open. Prong (1) is posed with TWO candidates, which
 *       is what makes the knock legal at all - the door's own rule refuses a
 *       grant whose clip is the only freeable thing left (headroom +
 *       evictable_excluding(candidate) < need), so with one candidate the
 *       refusal answers a different question and the latch is never asked.
 *   MUT-F7b (the re-ask at the edge removed, the latch kept) is INERT here,
 *       disclosed rather than claimed away: no card operation exists between
 *       T1's answer and the re-ask, so while the latch holds, nothing can
 *       move into that gap and no pose can fill it. The half is kept because
 *       it is what makes the OTHER half non-load-bearing - remove both and
 *       the hazard above is what a caller gets.
 *   prong (2) is the shipped [R3-F5] rule and a DISCLOSED lock; it is also
 *       prong (1)'s non-vacuity control, because it is the same door answering
 *       VDOG_OK the moment no pass is inside.
 *   prong (2) is the shipped [R3-F5] rule and a DISCLOSED lock: it is also
 *       prong (1)'s non-vacuity control, because it is the SAME door answering
 *       VDOG_OK the moment no pass is inside.                              */
void test_pru_a_lease_and_a_deletion_never_both_happen_to_one_clip(void)
{
#ifndef ESP_PLATFORM /* host-only: parks a pass inside T2 on a thread        */
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_lease_t lease;
    char id[VDOG_SEG_ID_CHARS + 1u];
    char tomb[VDOG_SD_PATH_MAX + 1u]; /* [R5-#6] the candidate's own intent  */
    char media[VDOG_SD_PATH_MAX + 1u];
    vdog_pruner_report_t rp;
    pthread_t th;
    unsigned spin;
    unsigned hit_prong1;
    unsigned mkdirs_at_arm;
    unsigned mkdirs_at_park;
    unsigned nodes_before;
    int rc_grant;
    int rc_lease;
    int rc;

    /* ---- prong 1: the pass holds T2, the lease knocks ------------------ */
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    /* The second candidate is the pose's whole point: it is what makes the
     * grant LEGAL but for the latch. Excluding the clip under deletion, the
     * card still has these bytes to free, so the door's own "a grant may not
     * strand the bar" rule (headroom + evictable_excluding < need) answers
     * yes here and can no longer be what refuses the knock.               */
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(id, 0u);
    (void)snprintf(tomb, sizeof(tomb), "%s.json", id);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);

    /* [R5-#6] Same proof as the writer-door pair above: T0's probe, T1's
     * guard and the intent writer stat ONE AND THE SAME name, so only the
     * candidate's own path plus the ordinal says WHICH ask was parked - and
     * the writer's mkdir (which neither T0 nor T1 performs, and which no other
     * step of a pass does either) witnesses independently that this really is
     * the deletion the pass committed to.                                  */
    FFS_stat_gate_is_target = r2_is_worker;
    FFS_stat_gate_substr = tomb;
    FFS_stat_gate_skip = 2u;
    mkdirs_at_arm = FFS_calls[FFS_OP_MKDIR];
    __atomic_store_n(&FFS_stat_gate_seen, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&FFS_stat_gate_arm, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&FFS_stat_gate_hit, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_witness, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_pass_rc, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_diag_bits, 0u, __ATOMIC_RELEASE);
    rc = pthread_create(&th, NULL, r2_run_worker, p);
    TEST_ASSERT_EQUAL_INT(0, rc);
    for (spin = 0u; spin < 200000000u; spin++) {
        if (__atomic_load_n(&FFS_stat_gate_hit, __ATOMIC_ACQUIRE) != 0u) {
            break;
        }
    }
    hit_prong1 = (unsigned)__atomic_load_n(&FFS_stat_gate_hit,
                                           __ATOMIC_ACQUIRE);
    mkdirs_at_park = FFS_calls[FFS_OP_MKDIR]; /* [R5-#6] snapshot at the park:
                                               * the pass goes on to delete a
                                               * SECOND candidate afterwards,
                                               * so the figure is only honest
                                               * taken while it stands still */
    rc_grant = vdog_pruner_lease_grant(p, id, 60u, 500ull, &lease);
    rc_lease = vdog_pruner_lease_check(p, lease, 500ull);
    FFS_stat_gate_substr = NULL;
    FFS_stat_gate_skip = 0u;
    r2_gate_open();
    TEST_ASSERT_EQUAL_INT(0, pthread_join(th, NULL));

    {
        char dm[208];

        snprintf(dm, sizeof(dm), "hit=%u grant=%d check=%d rc=%d",
                 hit_prong1, rc_grant, rc_lease,
                 (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE));
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, hit_prong1,
                                       "the pass really stood at T2's own "
                                       "destination stat [R4-F7]");
        TEST_ASSERT_TRUE_MESSAGE(
            mkdirs_at_park == mkdirs_at_arm + 1u,
            "the parked stat is the intent writer's own probe, past its "
            "mkdir: the pass stood at the DELETION, not at T0's proof or "
            "T1's guard [R5-#6]");
        if (rc_grant == VDOG_OK) {
            /* The hazard itself, and the reason the pair is one contract: a
             * tree that let this grant through has a clip a caller holds
             * open, and the pass that deleted it is what stands trial. It
             * has a subject only when a guard is missing - on the shipped
             * module the grant above is refused - and MUT-F7a/MUT-F7c are
             * what put one in front of it.                                  */
            char hm[160];

            (void)snprintf(hm, sizeof(hm), "ev0=%u pass_rc=%d bits=%u",
                           ((__atomic_load_n(&r2_diag_bits,
                                             __ATOMIC_ACQUIRE) &
                             256u) != 0u)
                               ? 0u
                               : 1u,
                           (int)__atomic_load_n(&r2_pass_rc,
                                                __ATOMIC_ACQUIRE),
                           __atomic_load_n(&r2_diag_bits, __ATOMIC_ACQUIRE));
            TEST_ASSERT_EQUAL_UINT_MESSAGE(
                256u,
                __atomic_load_n(&r2_diag_bits, __ATOMIC_ACQUIRE) & 256u,
                "a lease was taken while the pass held this candidate's "
                "deletion and the pass deleted it anyway [R4-F7]");
            pru_clip_path(media, sizeof(media), id, "video.mjpg");
            TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(media), hm);
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc_grant,
                                      "and the door that took NO lease "
                                      "answered that a pass is inside, which "
                                      "is the only reason left to refuse "
                                      "[R4-F7]");
        TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc_lease,
                                      "the handle it was handed answers for "
                                      "nothing [R4-F7]");
        TEST_ASSERT_TRUE_MESSAGE(
            (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE) == VDOG_OK ||
                (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE) ==
                    VDOG_ERR_PRUNER_BUDGET,
            "the pass still answers a verdict it publishes [R4-F7]");
    }

    /* ---- prong 2: the lease is there first, so T2 is never reached ----- */
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_pruner_lease_grant(p, id, 60u, 500ull,
                                                  &lease));
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    /* No gate here: arming it from the main thread would spin forever if the
     * pass ever reached T2, hanging the suite instead of reddening it. The
     * card answers the same question structurally - a pass that refused at
     * the lease re-ask created NO node, where a pass that walked into T2
     * leaves a deletion intent behind.                                      */
    nodes_before = ffs_node_count();
    memset(&rp, 0, sizeof(rp));
    rc = vdog_pruner_run(p, &rp);
    {
        char dm[176];

        snprintf(dm, sizeof(dm), "rc=%d ev=%u nodes=%u/%u", rc,
                 (unsigned)rp.clips_evicted, ffs_node_count(), nodes_before);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rp.clips_evicted,
                                       "a leased clip is never evicted "
                                       "[R4-F7]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(nodes_before, ffs_node_count(),
                                       "and the pass was refused BEFORE the "
                                       "point of no return: no deletion "
                                       "intent exists for a leased clip "
                                       "[R4-F7]");
        TEST_ASSERT_TRUE_MESSAGE(rc == VDOG_ERR_PRUNER_NO_EVICTABLE ||
                                     rc == VDOG_ERR_PRUNER_BUDGET ||
                                     rc == VDOG_OK,
                                 dm);
    }
    pru_clip_path(media, sizeof(media), id, "video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(media),
                                 "and the leased bytes are still on the card "
                                 "for the session that holds them [R4-F7]");
#else
    TEST_ASSERT_EQUAL_INT(1, 1); /* the parked-pass rig is host-only          */
#endif /* !ESP_PLATFORM */
}

/* [R4-F8] MEDIUM. The protection walk's grant buys DRIVER work, and the card
 * charges for every raw entry it examined - including the names its own
 * filters never hand to the caller. Asking the unbounded listing made one
 * logical read buy an unbilled sweep of hostile names, and the completion
 * claim at the end of that loop rested on all of it. The walk now asks the
 * bounded face and charges itself from the card's own counter.               */
void test_pru_a_hostile_listing_pays_for_what_the_card_examined(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_sd_stats_t s0;
    vdog_sd_stats_t s1;
    uint32_t spent;
    unsigned calls;
    int rc;

    const char *one[1];
    char a[VDOG_SEG_ID_CHARS + 1u];
    char b[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 0ull;

    prune_up_cfg(p, &cat, 3u, 0u); /* THREE entries of listing per call
                                    */
    pru_publish(&cat, 0u, 71ull);
    pru_publish(&cat, 1u, 72ull);
    pru_clip_id(a, 0u);
    pru_clip_id(b, 1u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    one[0] = a;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one,
                                                   1u, &prot));
    one[0] = b;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_B, one,
                                                   1u, &prot));
    pru_reowe_walk(p); /* the next walk must really re-enumerate      */
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(seg_sd(), &s0));
    FFS_dir_bad = 9u; /* nine names the driver filters inside itself, in
                       * front of the one record the walk is looking for    */
    rc = vdog_pruner_eval(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(seg_sd(), &s1));
    spent = (s1.dir_entries > s0.dir_entries)
                ? (uint32_t)(s1.dir_entries - s0.dir_entries)
                : 0u;

    {
        char dm[208];

        snprintf(dm, sizeof(dm), "rc=%d raw=%u parked=%u complete=%u", rc,
                 (unsigned)spent, (unsigned)p->pin_dir_open,
                 (unsigned)p->protection_walk_complete);
        TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                      "a grant of three cannot answer for a "
                                      "listing of ten [R4-F8]");
        TEST_ASSERT_TRUE_MESSAGE(spent <= 4u,
                                 "the card examined no more raw entries than "
                                 "the grant bought [R4-F8]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)p->pin_dir_open,
                                       "the handle is PARKED, not abandoned: "
                                       "a bound is a bill, not an EOF [R4-F8]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                       (unsigned)p->protection_walk_complete,
                                       dm);
    }

    /* And the pause is not a wall: with its own grant every further call
     * advances, and the walk finishes on the card's own EOF.                */
    for (calls = 0u; calls < 24u; ++calls) {
        rc = vdog_pruner_eval(p, &st);
        if (rc == VDOG_OK) {
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "resumed on its parked handle, the walk "
                                  "still completes [R4-F8]");
    TEST_ASSERT_EQUAL_UINT8(1u, st.accounting_valid);
    TEST_ASSERT_EQUAL_UINT8(0u, p->pin_dir_open); /* closed at the true EOF   */
}

/* ==========================================================================
 * [S1.8 R5] Reviewer Round 5 on PR #17 at 12e3de2b (8 findings: 5 HIGH,
 * 3 MEDIUM). Each case below names the finding it closes in its message and
 * says, in its own comment, whether it is RED at 12e3de2b or a DISCLOSED
 * regression lock whose teeth are a named mutation. Nothing here re-numbers a
 * shipped claim and no shipped case is deleted.
 * ========================================================================== */

/* [R5-#1] HIGH. Which instances the module owes a teardown for is a SET, never
 * a newest-wins pointer. The Reviewer named the sequence the round-4
 * multiple-instance case did not pose: init A, park A's listing, init B, then
 * RE-INIT A. The single recorded pointer had been overwritten by B, so the
 * re-init reached its memset without closing A's listing - and a listing the
 * driver still counts under <root> is a live ancestor, so the live-ancestor
 * rule refused every protection remove and rename for the rest of that mount.
 * Round 4's case retired A AFTER B; this one brings A BACK.
 *
 * TIER, MEASURED: RED at 12e3de2b (both asserts below fire; the first one to
 * fire is named in the report).                                   */
void test_pru_reinitialising_an_older_live_instance_closes_what_it_owed(void)
{
    vdog_pruner_t *const a = pru_slot();
    vdog_pruner_t *const b = pru_slot();
    vdog_catalog_t cat;
    vdog_sd_dir_t live_dir;
    vdog_pruner_cfg_t cfg;
    unsigned closes;
    int rc;

    prune_up(a, &cat, NULL); /* A: the instance this module published       */
    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;

    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_open(seg_sd(),
                                           PUB_ROOT_PREFIX "clips",
                                           &live_dir));
    a->pin_dir = live_dir; /* as the §5.4 walk leaves it when its grant runs
                           * out inside the driver - [R4-F8]'s own pose       */
    a->pin_dir_open = 1u;
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "the card holds the listing A parked");

    /* [R7-#1] RE-PINNED from VDOG_OK. B on top of A is no longer legal at
     * all - one instance is the module's whole capacity - and that makes the
     * finding's harm unreachable by construction: the refused init reads
     * nothing, publishes nothing and asks the card nothing, so A's parked
     * listing cannot be made invisible by a lifecycle call on anybody else.
     * A then comes back exactly as round 5 demanded.                        */
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    memset(b, 0xA5, sizeof(*b)); /* a destination the module must not read   */
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_PRUNER_CAPACITY,
        vdog_pruner_init(b, seg_sd(), &cat, &cfg),
        "a second live instance is refused while the live one owes a listing "
        "[R7-#1]");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_PRUNER_MAGIC, b->magic,
                                  "and the refusal read NOTHING of it");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "B's refused init closes nothing it "
                                   "never opened");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        1u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        "and A's listing is still this module's debt while A lives [R5-#1]");

    /* Round 5's shape: A comes back.                                        */
    rc = vdog_pruner_init(a, seg_sd(), &cat, &cfg);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "re-initialising an instance this module "
                                  "published is a legal reuse");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes + 1u, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "the re-init closes the listing A still "
                                   "owed [R5-#1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        "and leaves no ancestor the driver still counts [R5-#1]");
    TEST_ASSERT_EQUAL_UINT8(0u, a->pin_dir_open);

    /* Neither instance was lost on the way: both give back cleanly.         */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(b));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(a));
}

/* [R5-#2] HIGH. A lifecycle call is a door: the latch comes FIRST and every
 * read of the caller's object happens inside it. Round 4 tested the magic (and
 * so decided "there is nothing to retire") BEFORE the take in deinit(), and
 * pru_enter() used the instance without re-checking it, so a thread could be
 * told "live", lose its thread while another retirement completed, and walk
 * into the section on an object that had already been given back.
 *
 * What is poseable, and what is not: the interleaving itself (magic read,
 * deschedule, another thread's deinit) needs a production seam this stage does
 * not have - nothing between the check and the exchange can be held - so the
 * re-check inside pru_enter() is DISCLOSED as code-without-teeth. What IS
 * observable, and what this case measures: while a pass PROVABLY holds the
 * section (parked inside the driver at the deletion intent's own stat, pinned
 * by ordinal and by the writer's mkdir), a lifecycle call reads nothing,
 * clears nothing and asks the card nothing, and the pass that owns the section
 * finishes its own decision.
 *
 * TIER, MEASURED: GREEN at 12e3de2b - round 4's init also takes the latch
 * before it settles, so its answers here match. It is a DISCLOSED lock; its
 * teeth are MUT-R5-2a (init/deinit sample the destination and settle or clear
 * BEFORE taking the latch, which is what deinit() did at the parent for the
 * magic): with the pass parked inside the deletion, its instance is then
 * memset/retired under it and BOTH the "no word cleared" asserts and "the pass
 * finishes its own decision" redden.                                       */
void test_pru_a_lifecycle_door_while_a_pass_runs_changes_nothing(
    void)
{
#ifndef ESP_PLATFORM /* host-only: parks a pass inside the driver on a thread */
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_cfg_t cfg;
    char tomb[VDOG_SD_PATH_MAX + 1u];
    char id[VDOG_SEG_ID_CHARS + 1u];
    char media[VDOG_SD_PATH_MAX + 1u];
    unsigned closes;
    unsigned mkdirs;
    unsigned mkdirs_at_park;
    unsigned spins;
    unsigned hit;
    uint32_t magic_after_init;
    uint32_t magic_after_deinit;
    int rc_init;
    int rc_deinit;
    int rc_pass;
    pthread_t th;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull); /* the one candidate this card holds      */
    pru_clip_id(id, 0u);
    (void)snprintf(tomb, sizeof(tomb), "%s.json", id);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;

    mkdirs = FFS_calls[FFS_OP_MKDIR];
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    /* T0's proof, T1's guard and the intent writer all stat the SAME name
     * (<root>tombstones/<clip>.json), so the candidate's own name plus the
     * ordinal is what makes "provably at the deletion" a measurement, and the
     * writer's mkdir - the only directory creation a pass performs - is what
     * proves the ordinal means what it says [R5-#6].                       */
    FFS_stat_gate_is_target = r2_is_worker;
    FFS_stat_gate_substr = tomb;
    FFS_stat_gate_skip = 2u; /* T0's probe, then T1's guard                  */
    __atomic_store_n(&FFS_stat_gate_seen, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&FFS_stat_gate_arm, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&FFS_stat_gate_hit, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_pass_rc, 0, __ATOMIC_RELEASE);
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&th, NULL, r2_run_worker, p));
    for (spins = 0u; spins < 200000000u; spins++) {
        if (__atomic_load_n(&FFS_stat_gate_hit, __ATOMIC_ACQUIRE) != 0u) {
            break;
        }
    }
    hit = (unsigned)__atomic_load_n(&FFS_stat_gate_hit, __ATOMIC_ACQUIRE);
    mkdirs_at_park = FFS_calls[FFS_OP_MKDIR]; /* [R5-#6] snapshot at the park */
    /* Every call below runs with the pass holding the module latch.        */
    rc_init = vdog_pruner_init(p, seg_sd(), &cat, &cfg);
    magic_after_init = p->magic;
    rc_deinit = vdog_pruner_deinit(p);
    magic_after_deinit = p->magic;
    FFS_stat_gate_substr = NULL;
    FFS_stat_gate_skip = 0u;
    r2_gate_open();
    TEST_ASSERT_EQUAL_INT(0, pthread_join(th, NULL));
    rc_pass = (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE);

    {
        char dm[224];

        (void)snprintf(dm, sizeof(dm),
                       "hit=%u init=%d deinit=%d m1=%u m2=%u rc=%d", hit,
                       rc_init, rc_deinit, magic_after_init,
                       magic_after_deinit, rc_pass);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, hit, dm);
        TEST_ASSERT_TRUE_MESSAGE(
            mkdirs_at_park == mkdirs + 1u,
            "the parked stat is the intent writer's own probe, past its "
            "mkdir: the pass stood at the DELETION, not at T0's proof or "
            "T1's guard [R5-#6]");
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc_init, dm);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc_deinit, dm);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNER_MAGIC, magic_after_init,
                                       "a refused init cleared no word of the "
                                       "instance a pass is using [R5-#2]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNER_MAGIC, magic_after_deinit,
                                       "and a refused deinit retired nothing "
                                       "another thread owns [R5-#2]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                       "neither door opened or closed a "
                                       "listing [R5-#2]");
        TEST_ASSERT_TRUE_MESSAGE(rc_pass == VDOG_OK ||
                                     rc_pass == VDOG_ERR_PRUNER_BUDGET,
                                 "the pass that held the section finishes its "
                                 "own decision [R5-#2]");
    }
    pru_clip_path(media, sizeof(media), id, "video.mjpg");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(media),
                             "and nothing interrupted the deletion it had "
                             "committed to [R5-#2]");
#else
    TEST_ASSERT_EQUAL_INT(1, 1); /* the parked-pass rig is host-only          */
#endif /* !ESP_PLATFORM */
}

/* [R5-#4] HIGH. Not every refused close means "ask me again", and no holder may
 * invent its own rule: vdog_sd_close_is_retryable() is the core's answer, asked
 * through ONE face by the pruner, the salvage pass and the IDF adapter.
 *   A BOUNDED refusal (the card kept the enumeration) is the retry the module
 *   must keep reachable - the shipped [R3-F4] contract, restated here as this
 *   pair's control half.
 *   A NON-retryable one is different in kind: every fatal driver verdict runs
 *   teardown_resources(), which invalidates every ledger slot, so the claim
 *   names a handle NO call can ever close, and after a remount that slot number
 *   may belong to somebody else. Round 4 returned the refusal and kept the
 *   claim, which made the instance permanently unrecoverable - neither deinit()
 *   nor init() could ever finish - and the module kept refusing protection
 *   mutations for a listing that no longer existed.
 *
 * TIER, MEASURED: RED at 12e3de2b on the fatal leg ("a close the session can
 * never honour is forgotten, not owed for ever").                            */
void test_pru_a_lifecycle_close_the_session_cannot_honour_is_not_kept(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_sd_dir_t live_dir;
    vdog_pruner_status_t st;
    const char *one[1];
    char id[VDOG_SEG_ID_CHARS + 1u];
    char edir[VDOG_SD_PATH_MAX + 1u];
    uint64_t prot = 0ull;
    unsigned closes;
    unsigned refusals_at;
    int rc;

    /* ---- leg 1: the BOUNDED refusal keeps everything (the control) ------ */
    prune_up(p, &cat, NULL);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_open(seg_sd(),
                                           PUB_ROOT_PREFIX "clips",
                                           &live_dir));
    p->pin_dir = live_dir;
    p->pin_dir_open = 1u;
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "the card holds the listing");
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = VDOG_SD_DRV_DENIED; /* bounded          */
    FFS_fail_at[FFS_OP_DIR_CLOSE] = (int)(FFS_calls[FFS_OP_DIR_CLOSE] + 1u);
    rc = vdog_pruner_deinit(p);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a bounded refusal is the card's own answer, "
                                  "verbatim [R5-#4]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, p->pin_dir_open,
                                    "and the claim stays: the retry is an "
                                    "instruction with an effect [R5-#4]");
    TEST_ASSERT_EQUAL_UINT8(VDOG_PRUNER_MAGIC, p->magic);
    FFS_fail_at[FFS_OP_DIR_CLOSE] = 0;
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
    TEST_ASSERT_EQUAL_UINT8(0u, p->pin_dir_open);

    /* ---- leg 2: the FATAL refusal (the finding) ------------------------- */
    prune_up(p, &cat, NULL);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_open(seg_sd(),
                                           PUB_ROOT_PREFIX "clips",
                                           &live_dir));
    p->pin_dir = live_dir;
    p->pin_dir_open = 1u;
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = VDOG_SD_DRV_IO; /* fatal: the session is
                                                     * torn down by it       */
    FFS_fail_at[FFS_OP_DIR_CLOSE] = (int)(FFS_calls[FFS_OP_DIR_CLOSE] + 1u);
    rc = vdog_pruner_deinit(p);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a close the session can never honour is "
                                  "forgotten, not owed for ever [R5-#4]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, p->pin_dir_open,
                                    "the claim goes with the session that "
                                    "owned it [R5-#4]");
    TEST_ASSERT_EQUAL_UINT8(0u, p->magic); /* retired, as deinit() promised   */
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "and a retired instance asks the card "
                                   "nothing further [R5-#4]");
    FFS_fail_at[FFS_OP_DIR_CLOSE] = 0;
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = 0;

    /* ---- leg 3: the OTHER holder, asked the same face ------------------
     * The pin door puts a parked section 5.4 listing down before it writes,
     * because a live enumeration under <root>protection/events/ makes the
     * driver's live-ancestor rule refuse the create it is about to make.
     * Round 4 kept a refused close as that door's debt, so ONE fatal close
     * - whose own driver verdict had already torn every ledger slot down -
     * wedged it for the rest of the mount: every later claim was refused
     * over a handle no call could ever close, and after a remount that slot
     * number is somebody else's.
     * TIER, MEASURED: these two pins are MUT-R5-4W (pru_pin_dir_close keeps
     * a non-retryable refusal): with it the claim stays set and pins_refused
     * rises, and they are the only thing in the suite that asks the door.  */
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB); /* not FULL: the pin door
                                                    * is open to be asked    */
    pru_eval_ok(p, &st);
    one[0] = id;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, p->pin_dir_open,
                                    "the pose's own precondition: a door that "
                                    "finished owes the card no listing");
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_rel_path(&cat, "protection/events",
                                                   edir, sizeof(edir)));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_dir_open(seg_sd(), edir, &live_dir));
    p->pin_dir = live_dir;
    p->pin_dir_open = 1u; /* the state a budget-parked walk really leaves    */
    refusals_at = (unsigned)p->pins_refused;
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = VDOG_SD_DRV_IO; /* fatal: the session is
                                                     * torn down by it       */
    FFS_fail_at[FFS_OP_DIR_CLOSE] = (int)(FFS_calls[FFS_OP_DIR_CLOSE] + 1u);
    one[0] = id;
    (void)vdog_pruner_pin(p, PRU_EVENT_B, one, 1u, &prot);
    FFS_fail_at[FFS_OP_DIR_CLOSE] = 0;
    FFS_fail_rc[FFS_OP_DIR_CLOSE] = 0;
    TEST_ASSERT_TRUE_MESSAGE(
        (unsigned)FFS_calls[FFS_OP_DIR_CLOSE] > closes,
        "the door asked the card and did not invent the answer [R5-#4]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, p->pin_dir_open,
                                    "a close the session can never honour is "
                                    "not the pin door's debt either [R5-#4]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, p->pin_walk_restart,
                                    "the walk that follows re-reads every "
                                    "name from the first [R5-#4]");
    /* The card's verdict still travels: a torn-down session is a card fact,
     * so the door reports the refusal and counts it - what it may NOT do is
     * keep the debt of a handle nobody holds, which is what the pin above
     * separates (MUT-R5-4W leaves pin_dir_open set).                       */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(refusals_at + 1u,
                                   (unsigned)p->pins_refused,
                                   "the card's own refusal is still told "
                                   "[R5-#4]");
    /* And the door is not wedged: with the listing gone, the next deinit has
     * nothing left to ask the card for this instance.                      */
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "no second close for a claim already "
                                   "given back [R5-#4]");
}

/* [R5-#5] HIGH. deletions is a CALL's figure; the debt a FULL verdict must be
 * checked against belongs to the BATCH. The Reviewer's shape: nine proven
 * clips, one deletion per grant, and a byte-short bar that is never met. The
 * register holds K of the nine, so the ninth is exactly the clip no walk has
 * visited; grants 1..7 bring one clip's bytes back each; the eighth is leased
 * AFTER Phase A (legal - excluding it, the card still holds the ninth's bytes
 * to free), so the eighth grant finds nothing left to delete with the register
 * empty. The parent's guard then sees zero deletions and zero rescan debt and
 * publishes FULL - NO_EVICTABLE_SPACE, which shuts the pin door and refuses
 * the writer - over a clean clip the card still holds.
 *
 * TIER, MEASURED: RED at 12e3de2b on the eighth grant's verdict. The debt is
 * the batch's and clears at ONE place only (a walk that reaches EOF), so this
 * cannot rescan for ever [B4][T-13]: MUT-R5-5 (clear deleted_since_scan with
 * the call-local deletions) reproduces the parent's answer.                  */
void test_pru_a_batch_that_freed_bytes_owes_a_walk_before_it_gives_up(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_report_t rp;
    vdog_pruner_lease_t lease;
    char id[VDOG_SEG_ID_CHARS + 1u];
    char ninth_id[VDOG_SEG_ID_CHARS + 1u];
    char media[VDOG_SD_PATH_MAX + 1u];
    char ninth[VDOG_SD_PATH_MAX + 1u];
    unsigned i;
    unsigned evicted = 0u;
    unsigned gave_up = 0u;
    unsigned ninth_live = 0u;
    int rc = VDOG_OK;

    prune_up(p, &cat, NULL);
    for (i = 0u; i < VDOG_PRUNER_REGISTER_K + 1u; ++i) { /* nine clips     */
        pru_publish(&cat, i, 100ull + (uint64_t)i);
    }
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNER_REGISTER_K,
                                   (unsigned)p->register_live,
                                   "the pose's own precondition: the register "
                                   "is full of proven rows");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, p->scan_overflow,
                                    "and the ninth clip is the one the "
                                    "register could not hold [R5-#5]");

    /* The lease lands AFTER that walk, on the eighth clip - the last row the
     * register kept. It is legal: excluding it the register still holds seven
     * proven clips' bytes to free, and the bar is one byte short. The volume
     * pose is the STATIC one, so a delete never moves the card's figure and
     * the bar stays short for the whole batch - the shape the finding names.
     * Nothing invalidates the scan between the calls, so the ninth is never
     * re-registered: the batch runs down the rows it has and stops.        */
    pru_clip_id(id, VDOG_PRUNER_REGISTER_K - 1u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_grant(p, id, 60u,
                                                           1000ull, &lease));
    pru_clip_id(ninth_id, VDOG_PRUNER_REGISTER_K);
    pru_clip_path(ninth, sizeof(ninth), ninth_id, "video.mjpg");
    pru_clip_path(media, sizeof(media), id, "video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(ninth),
                                 "the clean ninth is on the card, unseen by "
                                 "the walk that walled");
    p->cfg.max_deletions = 1u;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull); /* never met      */

    /* Grants 1..7 each bring one clip's bytes back; the eighth retires the
     * leased row and finds the register empty. That last call deletes NOTHING
     * and it is the one that must not give up: the batch really did free
     * bytes, and a clip nobody has asked for since is still on the card.   */
    for (i = 0u; i < VDOG_PRUNER_REGISTER_K + 2u; ++i) {
        memset(&rp, 0, sizeof(rp));
        rc = vdog_pruner_run(p, &rp);
        evicted += rp.clips_evicted;
        if (rc == VDOG_ERR_PRUNER_NO_EVICTABLE ||
            rp.state == VDOG_PRUNER_FULL) {
            gave_up = 1u;
            ninth_live = (ffs_find(ninth) != NULL) ? 1u : 0u;
            break;
        }
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            break; /* any other answer is its own verdict: pin it below     */
        }
    }
    {
        char dm[192];

        (void)snprintf(dm, sizeof(dm), "calls=%u rc=%d ev_total=%u gave_up=%u"
                       " ninth_live=%u", i, rc, evicted, gave_up, ninth_live);
        TEST_ASSERT_TRUE_MESSAGE(evicted >= (VDOG_PRUNER_REGISTER_K - 1u),
                                 dm); /* the batch really did work          */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, gave_up & ninth_live,
                                       "a batch that really freed bytes owes a "
                                       "walk before it says nobody is "
                                       "evictable [R5-#5]");
    }
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(media),
                                 "the leased clip is still there, as a lease "
                                 "promises");

    /* The debt is not a wall: with the lease given back the owed walk runs
     * and reaches the clip the give-up answer would have buried. This leg is
     * GREEN at 12e3de2b as well (a later call re-walks there too): it is here
     * to pin that OWING the re-walk costs convergence, which is what [B4]'s
     * "a batch that answered everything cannot rescan for ever" is worth.  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_release(p, lease));
    for (i = 0u; i < 30u; ++i) {
        (void)vdog_pruner_run(p, &rp);
        if (ffs_find(ninth) == NULL) {
            break;
        }
    }
    TEST_ASSERT_NULL_MESSAGE(ffs_find(ninth),
                             "the owed walk reaches the clip the false FULL "
                             "gave up on [R5-#5]");
}

/* ==========================================================================
 * [S1.8 R6] Reviewer Round 6 on PR #17 at ad89581d: the pruner halves of
 * findings 2, 3 and 6. Each case says in its own comment whether it is RED at
 * ad89581d or a DISCLOSED lock.
 * ========================================================================== */

/* [R6-#2] BLOCKER, RE-POSED at Round 7 by the Lead's architectural ruling
 * ([R7-#1]). What the finding owned has not moved: a module that publishes a
 * second pruner while the first one is live loses a teardown it owes. Round 6
 * answered that by making the SECOND publication safe to accept - tracking
 * whose §5.4 listing each record owed, and refusing a third when none was
 * spare. Round 7 named why accepting the second at all was the defect: a
 * lease lives in ONE instance's RAM, so with A and B both live on one SD
 * session and one catalog, a grant taken on A is invisible to B and B's pass
 * deletes the clip A leased. That is §5.5's "pruning and grants are
 * serialized" and firmware.md §5's "nothing a consumer holds gets evicted",
 * gone - and no ledger of published pointers recovers a promise the deleting
 * instance never had.
 *
 * So the module now keeps ONE authority pointer, and the Reviewer's A/B/C
 * shape collapses to A/B: A parks a §5.4 listing, B is 0xA5-poisoned storage
 * whose init is refused VDOG_ERR_PRUNER_CAPACITY having read NOTHING of the
 * destination and asked the card NOTHING. The parent's harm - deinit(A)
 * answering VDOG_OK without ever asking the card, then A's re-init memset-ting
 * the only handle that could release the enumeration, while the driver's
 * live-ancestor rule refused every remove under <root> for the rest of the
 * mount - is unreachable by construction: the module can name exactly one
 * instance, and its teardown is never somebody else's to lose.
 *
 * TIER, MEASURED: RED at 9bdd59c0 on the refusal itself - the parent accepts
 * the second instance (VDOG_OK, magic written into it) because one of its two
 * records is spare - so every assert after the CAPACITY pin is a second red at
 * the parent, and the report names the first one to fire. Teeth: the authority
 * gate gone (r7noauthority) reddens this case's own pins.
 */
void test_pru_a_second_live_instance_is_refused_and_owes_nothing(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_pruner_t *const q = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_cfg_t cfg;
    const char *one[1];
    char id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t prot = 999ull;
    uint8_t is_prot = 9u;
    char m[224];
    unsigned closes;
    unsigned opens;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    one[0] = id;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    p->cfg.dir_entry_budget = 1u; /* one driver entry per call: it parks     */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, p->pin_dir_open,
                                    "the pose's own precondition: A really "
                                    "parked a §5.4 listing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "and the DRIVER agrees it is open");

    /* B is storage this module has never written. The refusal must not read a
     * byte of it and must not move the module's books: the only fact the gate
     * consults is the module's own pointer [R7-#1][R7-#3].                 */
    cfg = p->cfg;
    memset(q, 0xA5, sizeof(*q));
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    opens = FFS_calls[FFS_OP_DIR_OPEN];
    rc = vdog_pruner_init(q, seg_sd(), &cat, &cfg);
    (void)snprintf(m, sizeof(m), "rc=%d closes=%u opens=%u", rc,
                   (unsigned)(FFS_calls[FFS_OP_DIR_CLOSE] - closes),
                   (unsigned)(FFS_calls[FFS_OP_DIR_OPEN] - opens));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_CAPACITY, rc,
                                  "a second live instance is refused while one "
                                  "is published, and the verdict is not BUSY: "
                                  "BUSY promises the same call will work a "
                                  "moment on, and this one never will until a "
                                  "live pruner is given back [R7-#1]");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_PRUNER_MAGIC, q->magic,
                                  "the refusal read NOTHING of the "
                                  "destination it refused to publish");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE], m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, FFS_calls[FFS_OP_DIR_OPEN], m);

    /* A still owns what A parked - that is the whole finding.              */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, p->pin_dir_open,
                                    "the live instance keeps its listing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "and the driver still counts it");

    /* Every door aimed at the refused pointer is closed: refused having read
     * nothing, and deinit() is a no-op rather than somebody's retirement.   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_pruner_eval(q, &st));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_protected(q, id, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(9u, is_prot,
                                   "a refusal that read the caller's bytes "
                                   "would have written a verdict here");
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(q));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "forgetting a stranger asks the card for "
                                   "NOTHING [R7-#3]");

    /* And the seat is still A's: giving A back really does ask the card -
     * once - and the ancestor the driver counted is gone. At the parent this
     * is the leg the finding named: OK without a single ask.                */
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes + 1u, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "the live instance's teardown asks the card "
                                   "exactly once [R7-#1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "and leaves no live ancestor behind");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes + 1u, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "the second deinit is idempotent: no second "
                                   "ask, no phantom debt [R7-#6]");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_protected(p, id, &is_prot));

    /* The seat is free now, and only now: a second pruner exists once the
     * first one is gone. Without this leg a module that refused everything
     * would pass.                                                            */
    memset(q, 0xA5, sizeof(*q));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_init(q, seg_sd(), &cat, &cfg));
    pru_track(q);
}

/* [R6-#3] HIGH. One observation of the caller's object, inside the section.
 * Round 5 checked p->magic in the DOOR and again inside pru_enter(), and
 * answered the two protection doors from the pin cache with NO section at all.
 * A byte-for-byte copy of a live instance therefore carried the magic a door
 * trusted: it ran a real pass, and the protection answer it handed out came
 * from the very map the pass that owns deletions is reading to decide what it
 * may delete. A copy is not a live instance, and a verdict read out of the
 * evidence while the evidence is being moved is a verdict.
 *
 * POSE. q is a copy of the live, published p: same bytes, same magic, NOT one
 * of the two records this module published. Every door refuses it, the mark
 * door writes NOTHING into the caller's page, and the card sees no driver op.
 * Then p is asked the SAME two questions and answers them - which is what
 * keeps "refuse everything" from passing.
 * TIER, MEASURED: RED at ad89581d on the copy's answers and on the untouched
 * page. What carries the teeth is WHERE the questions are asked - one
 * observation, with the section ours - and the copy dies on the published
 * set. Which of the two questions is asked FIRST carries none: this case
 * pins both answers (a pruner-shaped stranger is STATE, storage that is not
 * a pruner at all keeps the parent's INVALID_ARG) but it cannot tell a
 * reader which order the module used, and no behaviour depends on it.
 */
void test_pru_a_copied_instance_is_refused_and_marks_nothing(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_pruner_t *const q = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_catalog_entry_t ents[2];
    uint8_t is_prot = 99u;
    unsigned i;
    unsigned closes;
    unsigned writes;
    unsigned opens;
    int rc;

    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    pru_eval_ok(p, &st);

    memcpy(q, p, sizeof(*q)); /* the copy: valid magic, valid fields, never
                               * published. [R8-#3] The pool gives q its own
                               * storage, so the copy is made by bytes now -
                               * what the pose has always meant.            */
    for (i = 0u; i < 2u; ++i) {
        (void)memset(&ents[i], 0, sizeof(ents[i]));
        pru_clip_id(ents[i].clip_id, i);
        ents[i].protected_ = 7u; /* poison: a refusal must leave this      */
    }
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    writes = FFS_calls[FFS_OP_WRITE];
    opens = FFS_calls[FFS_OP_DIR_OPEN];

    rc = vdog_pruner_protected(q, ents[0].clip_id, &is_prot);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG, rc,
                                  "a copy of a live instance is not a live "
                                  "instance [R6-#3][R7-#3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(99u, is_prot,
                                   "and the refusal invented no answer");
    rc = vdog_pruner_mark_page(q, ents, 2u);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG, rc,
                                  "the mark door asks for the section too: a "
                                  "protection verdict taken while the pass is "
                                  "consulting its evidence is a verdict "
                                  "[R6-#3][R7-#3]");
    for (i = 0u; i < 2u; ++i) {
        TEST_ASSERT_EQUAL_UINT_MESSAGE(7u, ents[i].protected_,
                                       "and it wrote NOTHING into the page");
    }
    rc = vdog_pruner_eval(q, &st);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG, rc,
                                  "a copy runs no pass [R6-#3][R7-#3]");

    /* [R7-#1][R7-#3] RE-PINNED from VDOG_ERR_PRUNER_STATE. Round 6 could tell
     * "pruner-shaped but not published" (STATE) from "not a pruner at all"
     * (INVALID_ARG) only by READING the stranger's bytes - magic first, the
     * published set second. With one authority the module asks its own
     * pointer FIRST, so it never learns whether a refused pointer was
     * pruner-shaped, and both refusals are honestly about the ARGUMENT. What
     * the caller can still tell apart is the pair that matters: the instance
     * this module published answers (the contrast below), everything else is
     * refused having been read by nothing.                                  */
    memset(q, 0, sizeof(*q));
    is_prot = 99u;
    rc = vdog_pruner_protected(q, ents[0].clip_id, &is_prot);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG, rc,
                                  "zeroed storage is not a pruner at all: the "
                                  "refusal is about the argument [R6-#3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(99u, is_prot,
                                   "and it still invented no answer");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(q));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "forgetting a stranger asks the card for "
                                   "NOTHING [R6-#3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(writes, FFS_calls[FFS_OP_WRITE],
                                   "no write either");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, FFS_calls[FFS_OP_DIR_OPEN],
                                   "and no listing");

    /* the contrast that keeps the refusals honest: the REAL instance, the
     * same two questions, answers.                                        */
    is_prot = 99u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, ents[0].clip_id,
                                                         &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, is_prot,
                                   "nobody protects that clip, and the door "
                                   "says so for the instance that is real");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_mark_page(p, ents, 2u));
    for (i = 0u; i < 2u; ++i) {
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, ents[i].protected_,
                                       "and the marks land [R6-#3]");
    }
}

/* [R6-#6] LOW. A T3 refusal after the intent is durable leaves the tree
 * partly down, the intent still owed to the boot replay, and a register entry
 * retired. Round 5 retired it WITHOUT the scan debt, and with the oldest-K
 * register OVERFLOWED - the pose below, nine proven clips for a register of
 * K - the ninth clip never entered the register, `advances` stayed 0,
 * `deleted_since_scan` stayed 0, and the gate below called "nobody is
 * evictable" over a clip no walk has visited since: FULL, NO_EVICTABLE_SPACE,
 * which shuts the pin door, refuses the writer and asks for the safe close, on
 * a card that still holds a provable clip.
 *
 * POSE. Nine proven clips (K of them registered, the ninth overflowed), a bar
 * that is never met, and the card refusing EVERY remove it is asked for - so
 * nothing is ever deleted, no row is answered as stale, and the only fact the
 * batch leaves behind is its own refusals.
 * TIER, MEASURED: RED at ad89581d on BOTH pins below - (a) the batch that
 * answered every row with a refusal leaves no scan debt behind, and (b) the
 * call that first gives up does so while the last walk still had a clip it
 * could not hold. MUT-R6-6 (delete the rescan_owed set) reproduces the parent.
 */
void test_pru_a_refused_dir_remove_owes_the_walk_the_batch_answered(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_report_t rp;
    char ninth_id[VDOG_SEG_ID_CHARS + 1u];
    char ninth[VDOG_SD_PATH_MAX + 1u];
    char m[224];
    unsigned i;
    unsigned gave_up = 0u;
    unsigned full_saw_overflow = 9u;
    unsigned incomplete = 0u;
    int rc = VDOG_OK;

    prune_up(p, &cat, NULL);
    for (i = 0u; i < VDOG_PRUNER_REGISTER_K + 1u; ++i) { /* nine clips     */
        pru_publish(&cat, i, 100ull + (uint64_t)i);
    }
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB);
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNER_REGISTER_K,
                                   (unsigned)p->register_live,
                                   "the pose's own precondition: the register "
                                   "is full of proven rows");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, p->scan_overflow,
                                    "and the ninth clip is the one the "
                                    "register could not hold");
    pru_clip_id(ninth_id, VDOG_PRUNER_REGISTER_K);
    pru_clip_path(ninth, sizeof(ninth), ninth_id, "video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(ninth),
                                 "the clean ninth is on the card, unseen by "
                                 "the walk that walled");

    /* every remove the card is asked for comes back refused, and the bar is
     * one byte short for the whole batch (the volume pose is the static one,
     * so a refusal never moves the card's figure).                        */
    p->cfg.max_deletions = 1u;
    pru_pose_headroom(PRU_640MIB, PRU_NEED_4KIB - 1ull);
    /* EVERY remove of a clip's tree comes back refused - and ONLY those:
     * the deletion intent under <root>tombstones/ must still LAND, because
     * the finding is about the state a pass is left in when the tree outlives
     * an intent it durably wrote. A global FFS_fail_from[REMOVE] would refuse
     * the intent writer's own remove too, and the pass would stop at T2
     * without ever reaching the step under test.                           */
    ffs_path_arm("clips/", 0, NULL);
#ifndef ESP_PLATFORM /* the per-path ruler is host-only [link-clean ESP]     */
    FFS_fail_at_path[FFS_OP_REMOVE] = FFS_PATH_FAIL_ALL;
#endif
    FFS_fail_rc[FFS_OP_REMOVE] = 0; /* the driver's own I/O answer          */
    for (i = 0u; i < (VDOG_PRUNER_REGISTER_K + 4u); ++i) {
        memset(&rp, 0, sizeof(rp));
        rc = vdog_pruner_run(p, &rp);
        incomplete += rp.prune_incomplete;
        if (rp.prune_incomplete != 0u) {
            /* (a) THE FIX: a row answered by a card refusal is a fact about
             * the card, and the books the next verdict reads are stale from
             * that moment. The debt is the BATCH's, so it lives in the field
             * that survives the call.                                      */
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, p->rescan_owed,
                                            "a T3 refusal owes the walk the "
                                            "batch answered [R6-#6]");
        }
        if (rc == VDOG_ERR_PRUNER_NO_EVICTABLE ||
            rp.state == VDOG_PRUNER_FULL) {
            /* (b) FULL may only mean ASKED and found nobody: a walk that
             * overflowed never asked what it could not hold.               */
            gave_up = 1u;
            full_saw_overflow = (unsigned)p->scan_overflow;
            break;
        }
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m), "calls=%u rc=%d incomplete=%u gave_up=%u "
                   "overflow_at_full=%u ninth=%u", i, rc, incomplete, gave_up,
                   full_saw_overflow, (ffs_find(ninth) != NULL) ? 1u : 0u);
    TEST_ASSERT_TRUE_MESSAGE(gave_up != 0u, m);
    TEST_ASSERT_TRUE_MESSAGE(incomplete >= VDOG_PRUNER_REGISTER_K,
                             m); /* the pose really was refused K+ removes */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, full_saw_overflow,
                                   "the walk that gave up had seen every clip "
                                   "the card holds: an overflowed register is "
                                   "not an answer [R6-#6]");

    /* The debt is not a wall: once the card answers again the pruner reaches
     * a terminal verdict in bounded calls. [B4]'s "a batch that answered
     * everything cannot rescan for ever" is what this leg is worth; it is
     * GREEN at ad89581d as well and is DISCLOSED as a lock.               */
    ffs_path_arm(NULL, 0, NULL); /* the card relents: nothing is refused   */
    FFS_fail_rc[FFS_OP_REMOVE] = 0;
    gave_up = 0u;
    for (i = 0u; i < (VDOG_PRUNER_REGISTER_K + 4u); ++i) {
        memset(&rp, 0, sizeof(rp));
        rc = vdog_pruner_run(p, &rp);
        if (rc == VDOG_ERR_PRUNER_NO_EVICTABLE ||
            rp.state == VDOG_PRUNER_FULL) {
            gave_up = 1u;
            break;
        }
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m), "calls=%u rc=%d gave_up=%u", i, rc, gave_up);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, gave_up,
                                   m); /* owing a walk costs convergence, not
                                        * a livelock [B4][T-13]              */
}

/* ==========================================================================
 * [S1.8 R7] Reviewer Round 7 on PR #17 at 9bdd59c0 (6 findings: 1 BLOCKER,
 * 4 HIGH, 1 MEDIUM) plus the Lead's architectural ruling - two live pruners
 * is not a condition to track, it is a condition to refuse. Each case below
 * names the finding it closes and says in its own comment whether it is RED
 * at 9bdd59c0 or a DISCLOSED lock with a named mutation. No shipped case is
 * deleted and no shipped claim is re-numbered; the cases the ruling re-posed
 * keep their names' meaning and say so where their pins moved.
 * ========================================================================== */

/* [R7-#1] BLOCKER, and the harm the finding named in one pose. A lease is a
 * word in ONE instance's RAM. With two live pruners over one SD session and
 * one catalog - which is what round 6 allowed, and tracked - a grant taken on
 * A simply does not exist for B, so B's pass deletes the clip A leased. §5.5's
 * "pruning and grants are serialized" and firmware.md §5's "nothing a consumer
 * holds gets evicted" are both gone, and no ledger of published pointers can
 * recover a promise the deleting instance never had.
 *
 * POSE. Four clips on the card, the pool one clip short of two deletions'
 * worth, and A - the pruner this module published - holding a lease on the
 * SECOND-OLDEST clip (a grant the shipped bar admits: excluding that clip the
 * card still has three clips' bytes to free, so it is the latch and the lease,
 * never "the bar cannot be met", that can refuse the knock). Then the very
 * same clip is aimed at by a second pruner B: its init is refused
 * VDOG_ERR_PRUNER_CAPACITY, and every door on B - run, protected, mark_page,
 * lease_grant - is refused VDOG_ERR_INVALID_ARG having read NOTHING of B and
 * asked the card NOTHING. A's own passes then run to a terminal verdict: two
 * clips are evicted (so the pass was wanted and paid for) and the leased clip
 * is still on the card. CONTRAST, which is what keeps the survival from being
 * "nothing ever deletes": hand the lease back, re-pose the same shortfall, and
 * THIS card does take that clip.
 * TIER, MEASURED: RED at 9bdd59c0 on the CAPACITY refusal (the parent accepts
 * the second publication because one of its two records is spare); with that
 * assert neutralised on the same overlay the case is RED again at
 * vdog_pruner_run(&b) - the parent runs a REAL pass on B, which is the very
 * deletion the finding describes.                                          */
void test_pru_a_second_pruner_never_deletes_what_the_live_one_leased(void)
{
    vdog_pruner_t *const a = pru_slot();
    vdog_pruner_t *const b = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_report_t rp;
    vdog_pruner_lease_t h, hb;
    vdog_pruner_cfg_t cfg;
    vdog_catalog_entry_t ents[1];
    char id1[VDOG_SEG_ID_CHARS + 1u];
    char dir0[VDOG_SD_PATH_MAX + 1u];
    char dir1[VDOG_SD_PATH_MAX + 1u];
    char dir2[VDOG_SD_PATH_MAX + 1u];
    char dir3[VDOG_SD_PATH_MAX + 1u];
    char id[VDOG_SEG_ID_CHARS + 1u];
    char m[224];
    uint8_t is_prot = 9u;
    unsigned opens;
    unsigned closes;
    unsigned removes;
    unsigned writes;
    unsigned stats;
    unsigned i;
    int rc;

    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;
    prune_up(a, &cat, NULL);
    pru_publish(&cat, 0u, 71ull); /* the oldest: the pass's first pick       */
    pru_publish(&cat, 1u, 72ull); /* the leased one: the point of the case   */
    pru_publish(&cat, 2u, 73ull);
    pru_publish(&cat, 3u, 74ull);
    pru_clip_id(id, 0u);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, id, dir0,
                                                        sizeof(dir0)));
    pru_clip_id(id, 1u);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, id, dir1,
                                                        sizeof(dir1)));
    (void)strcpy(id1, id);
    pru_clip_id(id, 2u);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, id, dir2,
                                                        sizeof(dir2)));
    pru_clip_id(id, 3u);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, id, dir3,
                                                        sizeof(dir3)));
    pru_model_headroom(a, PRU_NEED_4KIB - (2ull * PRU_CLIP_PRICE));
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir1),
                                 "the pose starts with the leased clip ON the "
                                 "card");

    /* The consumer's claim, on the pruner this module published.            */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_pruner_lease_grant(a, id1, 60u, 1000ull, &h));
    is_prot = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(a, id1, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, is_prot,
                                   "the live pruner answers for its own lease");

    /* [R7-#1] The second pruner, aimed at the very clip A leased.           */
    memset(b, 0xA5, sizeof(*b));
    rc = vdog_pruner_init(b, seg_sd(), &cat, &cfg);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_CAPACITY, rc,
                                  "a second pruner is refused while one is "
                                  "live: a lease it cannot see is not a "
                                  "protection, it is a deletion waiting to "
                                  "happen [R7-#1]");

    opens = FFS_calls[FFS_OP_DIR_OPEN];
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    removes = FFS_calls[FFS_OP_REMOVE];
    writes = FFS_calls[FFS_OP_WRITE];
    stats = FFS_calls[FFS_OP_STAT];
    (void)memset(&rp, 0, sizeof(rp));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_pruner_run(b, &rp));
    is_prot = 9u; /* the sentinel: the answer A gave above is not this ask's */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_protected(b, id1, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(9u, is_prot,
                                   "the refused reader invented no verdict");
    (void)memset(&ents[0], 0, sizeof(ents[0]));
    pru_clip_id(ents[0].clip_id, 1u);
    ents[0].protected_ = 7u; /* poison: a refusal writes no marks           */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_mark_page(b, ents, 1u));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(7u, ents[0].protected_,
                                   "and left the caller's page alone");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_lease_grant(b, id1, 60u, 1000ull, &hb));
    (void)snprintf(m, sizeof(m), "opens=%u closes=%u removes=%u writes=%u"
                   " stats=%u",
                   (unsigned)(FFS_calls[FFS_OP_DIR_OPEN] - opens),
                   (unsigned)(FFS_calls[FFS_OP_DIR_CLOSE] - closes),
                   (unsigned)(FFS_calls[FFS_OP_REMOVE] - removes),
                   (unsigned)(FFS_calls[FFS_OP_WRITE] - writes),
                   (unsigned)(FFS_calls[FFS_OP_STAT] - stats));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, FFS_calls[FFS_OP_DIR_OPEN], m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE], m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes, FFS_calls[FFS_OP_REMOVE], m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(writes, FFS_calls[FFS_OP_WRITE], m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(stats, FFS_calls[FFS_OP_STAT],
                                   "a door on a pointer this module never "
                                   "published asks the card for NOTHING");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir1),
                                 "the second pruner deleted nothing: the clip "
                                 "the live one leased is still on the card "
                                 "[R7-#1]");

    /* A's own passes honour the same lease, and they are not idle passes:
     * the pool is short, so the walk runs, the register fills and two clips
     * go. The leased one is the clip the ascending order picked FIRST had it
     * not been leased (its capture_order is the smaller of the two it beat),
     * which is what makes its survival an answer rather than a nothing.    */
    for (i = 0u; i < 40u; ++i) {
        (void)memset(&rp, 0, sizeof(rp));
        rc = vdog_pruner_run(a, &rp);
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            break;
        }
    }
    (void)snprintf(m, sizeof(m), "rc=%d calls=%u evicted=%u state=%u", rc, i,
                   (unsigned)rp.clips_evicted, (unsigned)rp.state);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, rp.clips_evicted,
                                   "the pass was wanted, it ran, and it took "
                                   "EVERY clip it was allowed to take: three "
                                   "were eligible and three went [R7-#1]");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(dir0), "the oldest went first");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(dir2), "and the next eligible one");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(dir3), "and the youngest too - the "
                             "register drained, so the survival below cannot "
                             "be an empty walk");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir1),
                                 "and the ONE clip a consumer holds a lease on "
                                 "is still here [R7-#1]");

    /* CONTRAST. The same world, the same pruner, the lease given back: this
     * card does take that clip, so every assert above was the lease and the
     * refusal talking and not an empty card.                                */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_release(a, h));
    pru_model_headroom(a, PRU_NEED_4KIB - PRU_CLIP_PRICE);
    pru_reowe_walk(a);
    for (i = 0u; i < 40u; ++i) {
        (void)memset(&rp, 0, sizeof(rp));
        (void)vdog_pruner_run(a, &rp);
        if (ffs_find(dir1) == NULL) {
            break;
        }
    }
    TEST_ASSERT_NULL_MESSAGE(ffs_find(dir1),
                             "with the lease gone the same pass evicts the "
                             "same clip: the lease was the only thing standing "
                             "between it and a deletion [R7-#1]");
}

#ifndef ESP_PLATFORM /* host-only: the reader thread's own world. The instance
                      * is file-scope because a thread has no caller stack to
                      * reach, and every word it reads is file-scope for the
                      * same reason [R7-#2].                                 */
static vdog_pruner_t *const r7_inst = &s_pru_store[PRU_SLOTS - 1u];
static char r7_read_id[VDOG_SEG_ID_CHARS + 1u];
static volatile unsigned r7_retired;
static volatile const vdog_pruner_t *r7_read_target;
static volatile unsigned r7_ok_before;
static volatile unsigned r7_busy_before;
static volatile unsigned r7_invalid_before;
static volatile unsigned r7_illegal;    /* an answer outside the legal set    */
static volatile unsigned r7_wrong_row;  /* "not protected" for a pinned clip  */
static volatile unsigned r7_ok_after;   /* OK after the retirement: never     */
static volatile unsigned r7_answers_after;
static volatile unsigned r7_parked;     /* phase 1 done: waiting to observe   */
static volatile unsigned r7_phase1;     /* phase-1 asks: names WHICH starvation
                                         * a failed non-vacuity guard came from
                                         * [WP-2, reported never asserted]    */

#define R7_READER_MAX 20000u /* bounded by construction: a lost join costs
                             * spins, never the run                         */
#define R7_PARK_SPINS 20000000u /* the reader WAITS for the retirement in a
                                 * bounded spin: a section the core never
                                 * hands back shows up as answers_after == 0,
                                 * never as a hung run                       */

/* One verdict, classified. Shared by the racing phase and the post-retirement
 * phase so the two ask the IDENTICAL question and only the flag differs.
 * It RETURNS the verdict [WP-2] because the caller has to know whether it was
 * refused by the latch: burning a 20,000-attempt bound on VDOG_ERR_PRUNER_BUSY
 * inside one preempted driver call is what made this rig flaky, and only the
 * thread that is being refused can hand the quantum back.                    */
static int r7_reader_ask(unsigned retired)
{
    uint8_t bit;
    int rc;

    bit = 9u;
    rc = vdog_pruner_protected((vdog_pruner_t *)r7_read_target, r7_read_id,
                               &bit);
    if (retired != 0u) {
        __atomic_add_fetch(&r7_answers_after, 1u, __ATOMIC_RELAXED);
        if (rc == VDOG_OK) {
            __atomic_add_fetch(&r7_ok_after, 1u, __ATOMIC_RELAXED);
        }
    }
    if (rc == VDOG_OK) {
        __atomic_add_fetch(&r7_ok_before, 1u, __ATOMIC_RELAXED);
        if (bit != 1u) {
            __atomic_add_fetch(&r7_wrong_row, 1u, __ATOMIC_RELAXED);
        }
    } else if (rc == VDOG_ERR_PRUNER_BUSY) {
        __atomic_add_fetch(&r7_busy_before, 1u, __ATOMIC_RELAXED);
    } else if (rc == VDOG_ERR_INVALID_ARG) {
        __atomic_add_fetch(&r7_invalid_before, 1u, __ATOMIC_RELAXED);
    } else {
        __atomic_add_fetch(&r7_illegal, 1u, __ATOMIC_RELAXED);
    }
    return rc;
}

static void *r7_reader_worker(void *arg)
{
    unsigned n;
    unsigned spins;

    (void)arg;
    __atomic_store_n(&r7_live, 1u, __ATOMIC_RELEASE);
    /* Phase 1 - race the update: as many verdicts as the bound allows.
     * [WP-2] A BUSY answer means main holds the latch inside one of its own
     * latched doors; this loop has no other way to wait, and a driver call
     * under the latch is shorter than a scheduling quantum, so without the
     * yield all 20,000 attempts can burn on BUSY inside the single preempted
     * call (the measured ok=0 busy=20000 flake). Yielding on the refusal -
     * and only on it - hands the quantum over, the door comes back, and a
     * later attempt answers VDOG_OK. The bound and the guard are unchanged:
     * this waits for a real answer, never for a clock.                       */
    for (n = 0u; n < R7_READER_MAX &&
                __atomic_load_n(&r7_stop, __ATOMIC_ACQUIRE) == 0u;
         ++n) {
        const int rc_ = r7_reader_ask(__atomic_load_n(&r7_retired,
                                                       __ATOMIC_ACQUIRE));
        __atomic_add_fetch(&r7_phase1, 1u, __ATOMIC_RELAXED);
        if (rc_ == VDOG_ERR_PRUNER_BUSY) {
            sched_yield();
        }
    }
    /* Phase 2 - PARK on the retirement instead of exiting. The answer this
     * thread gives AFTER the instance is given back is the point of the
     * whole rig, and a call bound that expires first measures nothing: the
     * witness has to still be asking when the pruner goes away.             */
    __atomic_store_n(&r7_parked, 1u, __ATOMIC_RELEASE);
    for (spins = 0u;
         spins < R7_PARK_SPINS &&
         __atomic_load_n(&r7_stop, __ATOMIC_ACQUIRE) == 0u &&
         __atomic_load_n(&r7_retired, __ATOMIC_ACQUIRE) == 0u;
         ++spins) {
    }
    /* Phase 3 - ask the RETIRED pruner, and only then: a phase entered
     * before the retirement would count ordinary answers as post-retirement
     * ones and convict a product that never answered.                       */
    if (__atomic_load_n(&r7_retired, __ATOMIC_ACQUIRE) != 0u) {
        for (n = 0u; n < R7_READER_MAX &&
                    __atomic_load_n(&r7_stop, __ATOMIC_ACQUIRE) == 0u;
             ++n) {
            (void)r7_reader_ask(1u);
        }
    }
    __atomic_store_n(&r7_live, 0u, __ATOMIC_RELEASE);
    return NULL;
}
#endif /* !ESP_PLATFORM */

/* [R7-#2] HIGH. A protection answer is not a read of a table, it is a VERDICT
 * about what may be DELETED - assembled field by field from the pin map, the
 * writer's active witness and the lease rows, which is exactly the evidence a
 * pass consults to make its own deletion decision, inside the section. Round 6
 * serialized every MUTATING door on the re-entrancy latch and left these two
 * READ doors answering straight from that evidence with no section at all.
 *
 * (a) DETERMINISTIC HALF, on the [R2-F3]/[R5-#6] rig: the pass is parked on
 * the ONE stat its own intent writer probes - the deletion of clip 0, which
 * its mkdir independently witnesses - and while it stands there both read
 * doors are asked about a DIFFERENT clip, one that is PINNED, so the answer an
 * unlatched door gives is a real one and the difference between "a verdict
 * taken mid-pass" and "no verdict" is observable. Both must answer
 * VDOG_ERR_PRUNER_BUSY and write NOTHING: the caller's byte stays 9u, the page
 * entry stays 7u, and not one card ask is spent. Then the gate opens, the pass
 * finishes its deletion, and the SAME two questions outside the pass are
 * answered VDOG_OK with the truth (1u) - which is what keeps this from being a
 * door that refuses everything.
 * TIER, MEASURED: RED at 9bdd59c0 on rc_prot == VDOG_ERR_PRUNER_BUSY, and RED
 * again on rc_mark: the parent answered both VDOG_OK with 1u.
 *
 * (b) THREADED HALF, against a protection UPDATE and then against a LIFECYCLE
 * TRANSITION. A reader thread asks about the pinned clip while this thread
 * churns pins on two others (rewriting the map, the names and the running
 * total under it) and then retires the instance. Two invariants, both
 * judgeable: the untouched clip's answer is ALWAYS 1u - a reader walking a map
 * another thread is rewriting can answer for the wrong row - and once
 * deinit() has RETURNED (the flag is set BEFORE the answers are counted, so no
 * window is claimed) the door never answers VDOG_OK again, because the module's
 * authority is empty and nothing in this case republishes it. Between the
 * thread's creation and its join this half contains NO assert, and the thread
 * is bounded by construction, so no case boundary can strand a latch.
 * TIER: DISCLOSED LOCK with a measured mutation. These are invariants over a
 * race, not a schedule, so neither is a parent discriminator. Two named arms
 * convict them: r7noreadlatch (pru_read_enter() reports "no section held"
 * without probing the latch) reddens half (a), and r7noauthorityclear (a
 * retirement that retires nothing - neither the caller's stamp nor the
 * published pointer is given back) reddens half (b) at "a retired pruner
 * answers nobody" with ok_after == 2. Half (b) also carries its own guard
 * against being vacuous: the reader parks on the retirement instead of
 * exiting on its call bound, so an answer that never arrives fails the case.  */
void test_pru_a_reader_never_answers_while_a_pass_is_inside(void)
{
#ifndef ESP_PLATFORM
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_report_t rp;
    const char *one[1];
    vdog_catalog_entry_t ents[1];
    char id0[VDOG_SEG_ID_CHARS + 1u];
    char dir0[VDOG_SD_PATH_MAX + 1u];
    char dir1[VDOG_SD_PATH_MAX + 1u];
    char tomb[VDOG_SD_PATH_MAX + 8u];
    char churn[VDOG_SEG_ID_CHARS + 1u];
    char rm[320];
    uint64_t prot = 999ull;
    uint8_t is_prot = 9u;
    unsigned spins;
    unsigned opens;
    unsigned closes;
    unsigned pins_refused = 0u;
    unsigned probe_open = 0u;   /* latch-free probe before the thread        */
    unsigned probe_churn = 0u;  /* ... and after the churn                   */
    unsigned deinit_spins = 0u; /* a retirement retried past a reader        */
    unsigned park_spins = 0u;   /* waiting for the reader to reach its park  */
    unsigned after_spins = 0u;  /* waiting for the post-retirement answer    */
    int rc_prot;
    int rc_mark;
    int rc_deinit = VDOG_OK;
    int rc;
    pthread_t th;

    prune_up(r7_inst, &cat, NULL);
    pru_publish(&cat, 0u, 71ull); /* what the parked pass is about to delete */
    pru_publish(&cat, 1u, 72ull); /* pinned: the answer a reader owes        */
    pru_publish(&cat, 2u, 73ull); /* the churn                               */
    pru_publish(&cat, 3u, 74ull); /* the churn                               */
    pru_clip_id(id0, 0u);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, id0, dir0,
                                                        sizeof(dir0)));
    pru_clip_id(r7_read_id, 1u);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, r7_read_id,
                                                        dir1, sizeof(dir1)));
    one[0] = r7_read_id;
    pru_eval_ok(r7_inst, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(r7_inst, PRU_EVENT_A, one,
                                                   1u, &prot));
    is_prot = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(r7_inst, r7_read_id,
                                                         &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, is_prot,
                                   "the pose's own precondition: the pin is "
                                   "in the books before anybody reads");

    /* ---- (a) both doors, while a pass is provably inside the driver.     */
    pru_model_headroom(r7_inst, PRU_NEED_4KIB - 1ull);
    (void)snprintf(tomb, sizeof(tomb), "%s.json", id0);
    FFS_stat_gate_is_target = r2_is_worker;
    FFS_stat_gate_substr = tomb;
    FFS_stat_gate_skip = 2u;
    __atomic_store_n(&FFS_stat_gate_seen, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&FFS_stat_gate_arm, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&FFS_stat_gate_hit, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_witness, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r2_pass_rc, 0, __ATOMIC_RELEASE);
    rc = pthread_create(&th, NULL, r2_run_worker, r7_inst);
    TEST_ASSERT_EQUAL_INT(0, rc);
    for (spins = 0u; spins < 200000000u; spins++) {
        if (__atomic_load_n(&FFS_stat_gate_hit, __ATOMIC_ACQUIRE) != 0u) {
            break;
        }
    }
    opens = FFS_calls[FFS_OP_DIR_OPEN];
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    is_prot = 9u; /* the sentinel a written verdict would overwrite          */
    rc_prot = vdog_pruner_protected(r7_inst, r7_read_id, &is_prot);
    (void)memset(&ents[0], 0, sizeof(ents[0]));
    pru_clip_id(ents[0].clip_id, 1u);
    ents[0].protected_ = 7u; /* likewise: a mark door that ran would fill it */
    rc_mark = vdog_pruner_mark_page(r7_inst, ents, 1u);
    FFS_stat_gate_substr = NULL;
    FFS_stat_gate_skip = 0u;
    r2_gate_open();
    TEST_ASSERT_EQUAL_INT(0, pthread_join(th, NULL));

    {
        char dm[192];

        (void)snprintf(dm, sizeof(dm), "hit=%u pass_rc=%d prot=%d mark=%d",
                       (unsigned)__atomic_load_n(&FFS_stat_gate_hit,
                                                 __ATOMIC_ACQUIRE),
                       (int)__atomic_load_n(&r2_pass_rc, __ATOMIC_ACQUIRE),
                       rc_prot, rc_mark);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                       __atomic_load_n(&FFS_stat_gate_hit,
                                                       __ATOMIC_ACQUIRE), dm);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                       __atomic_load_n(&r2_witness,
                                                       __ATOMIC_ACQUIRE), dm);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUSY, rc_prot,
                                      "a reader takes the same section a pass "
                                      "takes [R7-#2]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(9u, is_prot,
                                       "and invented no answer in the "
                                       "caller's byte");
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUSY, rc_mark,
                                      "the page marks are the same kind of "
                                      "verdict [R7-#2]");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(7u, ents[0].protected_,
                                       "and wrote no mark into the caller's "
                                       "page");
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, FFS_calls[FFS_OP_DIR_OPEN],
                                   "a read door still asks the card nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "not even a listing");

    /* CONTRAST: the same two questions with nobody inside are answered, and
     * the parked pass really did finish its own deletion.                   */
    is_prot = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(r7_inst, r7_read_id,
                                                         &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, is_prot,
                                   "the pinned clip is protected, and the "
                                   "door says so when it may");
    (void)memset(&ents[0], 0, sizeof(ents[0]));
    pru_clip_id(ents[0].clip_id, 1u);
    ents[0].protected_ = 7u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_mark_page(r7_inst, ents, 1u));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, ents[0].protected_,
                                   "and the mark lands [R7-#2]");
    TEST_ASSERT_NULL_MESSAGE(ffs_find(dir0),
                             "the pass the doors were refused against really "
                             "deleted its candidate");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir1),
                                 "and the pinned clip it read about is here");

    /* ---- (b) a reader thread against a protection update, then against a
     * lifecycle transition. NO assert between the creation and the join: a
     * strand here IS the bug, so the case must never create one.           */
    /* The latch is free going in - the pass above has been joined, and a
     * door that answers is the only witness this host has. Bounded, and the
     * count is REPORTED so a starvation shows up as a figure, not a hang.  */
    for (probe_open = 0u; probe_open < 300000u; ++probe_open) {
        is_prot = 9u;
        if (vdog_pruner_protected(r7_inst, r7_read_id, &is_prot) == VDOG_OK) {
            break;
        }
    }
    __atomic_store_n(&r7_stop, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r7_retired, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r7_ok_before, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&r7_busy_before, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&r7_invalid_before, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&r7_illegal, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&r7_wrong_row, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&r7_ok_after, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&r7_answers_after, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&r7_parked, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r7_phase1, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&r7_read_target, (const vdog_pruner_t *)r7_inst,
                     __ATOMIC_RELEASE);
    rc = pthread_create(&th, NULL, r7_reader_worker, NULL);
    if (rc != 0) {
        r2_gate_open(); /* nothing is armed: this only clears the latch       */
        TEST_ASSERT_EQUAL_INT(0, rc);
    }

    /* The update: pins come and go on two OTHER clips - rows, names and the
     * running total rewritten under a reader this round puts inside the same
     * section. Refusals are COUNTED, not asserted: an assert here would
     * strand the thread, and a stranded thread is the bug this half is
     * written not to have.                                                  */
    for (spins = 0u; spins < 12u; ++spins) {
        unsigned k;

        for (k = 2u; k < 4u; ++k) {
            pru_clip_id(churn, k);
            one[0] = churn;
            if (vdog_pruner_pin(r7_inst, PRU_EVENT_B, one, 1u, &prot) !=
                VDOG_OK) {
                pins_refused++;
            }
            if (vdog_pruner_unpin(r7_inst, PRU_EVENT_B, &prot) != VDOG_OK) {
                pins_refused++;
            }
        }
    }
    /* Between the churn and the retirement, the SAME latch the reader is
     * being refused must be reachable again: an answer here says no door took
     * the section and forgot to give it back, which is the only way the
     * retirement below could be refused forever for a reason that is not the
     * reader. Bounded, and the count travels in the message.               */
    for (probe_churn = 0u; probe_churn < 300000u; ++probe_churn) {
        is_prot = 9u;
        if (vdog_pruner_protected(r7_inst, r7_read_id, &is_prot) == VDOG_OK) {
            break;
        }
        if ((probe_churn & 4095u) == 0u) { /* [WP-2] a spin this long is a
                                            * starvation risk, not a wait     */
            sched_yield();
        }
    }
    /* The transition: retire the instance the reader is asking. A deinit
     * that meets the reader inside the section answers BUSY or STATE - the
     * shipped contract for a door that found the latch taken (round 6 froze
     * init/deinit mid-pass at PRUNER_STATE) - and RETRYING it is the caller's
     * instruction with an effect, so the retry IS the pose: the reader is
     * bounded by construction, so the retirement must land. The retired flag
     * goes up only once the instance is really gone: an answer counted
     * "after" is then an answer taken from a retired pruner.               */
    /* The witness must be ALIVE and waiting before the retirement: phase 1
     * of the reader is bounded, so the main thread hands the retirement only
     * once the thread has reached its park. Bounded, and the count travels.  */
    for (park_spins = 0u; park_spins < 20000000u; ++park_spins) {
        if (__atomic_load_n(&r7_parked, __ATOMIC_ACQUIRE) != 0u) {
            break;
        }
        /* [WP-2] let the reader RUN to its park: a quantum spent here
         * spinning buys the reader no CPU. */
        if ((park_spins & 4095u) == 0u) {
            sched_yield();
        }
    }
    for (deinit_spins = 0u; deinit_spins < 300000u; ++deinit_spins) {
        rc_deinit = vdog_pruner_deinit(r7_inst);
        if (rc_deinit != VDOG_ERR_PRUNER_BUSY &&
            rc_deinit != VDOG_ERR_PRUNER_STATE) {
            break;
        }
    }
    __atomic_store_n(&r7_retired, 1u, __ATOMIC_RELEASE);
    for (after_spins = 0u; after_spins < 20000000u; after_spins++) {
        if (__atomic_load_n(&r7_answers_after, __ATOMIC_RELAXED) > 0u) {
            break;
        }
        if ((after_spins & 4095u) == 0u) { /* [WP-2] same reason [R7-#2](b)   */
            sched_yield();
        }
    }
    __atomic_store_n(&r7_stop, 1u, __ATOMIC_RELEASE);
    TEST_ASSERT_EQUAL_INT(0, pthread_join(th, NULL));

    (void)snprintf(rm, sizeof(rm),
                   "deinit=%d ok=%u busy=%u invalid=%u after=%u ok_after=%u"
                   " wrong=%u illegal=%u pins=%u free=%u churn=%u dspin=%u"
                   " park=%u apin=%u phase1=%u",
                   rc_deinit,
                   (unsigned)__atomic_load_n(&r7_ok_before, __ATOMIC_RELAXED),
                   (unsigned)__atomic_load_n(&r7_busy_before,
                                             __ATOMIC_RELAXED),
                   (unsigned)__atomic_load_n(&r7_invalid_before,
                                             __ATOMIC_RELAXED),
                   (unsigned)__atomic_load_n(&r7_answers_after,
                                             __ATOMIC_RELAXED),
                   (unsigned)__atomic_load_n(&r7_ok_after, __ATOMIC_RELAXED),
                   (unsigned)__atomic_load_n(&r7_wrong_row, __ATOMIC_RELAXED),
                   (unsigned)__atomic_load_n(&r7_illegal, __ATOMIC_RELAXED),
                   (unsigned)pins_refused, probe_open, probe_churn,
                   deinit_spins, park_spins, after_spins,
                   (unsigned)__atomic_load_n(&r7_phase1,
                                             __ATOMIC_RELAXED));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc_deinit, rm);
    TEST_ASSERT_TRUE_MESSAGE(
        __atomic_load_n(&r7_answers_after, __ATOMIC_RELAXED) > 0u, rm);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, __atomic_load_n(&r7_ok_after,
                                                        __ATOMIC_RELAXED),
                                   "a retired pruner answers nobody: the "
                                   "module's own pointer is the witness "
                                   "[R7-#3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, __atomic_load_n(&r7_wrong_row,
                                                        __ATOMIC_RELAXED), rm);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, __atomic_load_n(&r7_illegal,
                                                        __ATOMIC_RELAXED), rm);
    TEST_ASSERT_TRUE_MESSAGE(
        __atomic_load_n(&r7_ok_before, __ATOMIC_RELAXED) > 0u, rm);

    /* Quiescent truth after the join: the churn is unpinned and the door,
     * asked of a retired instance, refuses and writes nothing.              */
    is_prot = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_protected(r7_inst, r7_read_id,
                                                &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(9u, is_prot,
                                   "and the refusal wrote nothing either");
    (void)memset(&rp, 0, sizeof(rp));
#else
    TEST_ASSERT_EQUAL_INT(1, 1); /* the threaded rig is host-only [M6]       */
#endif /* !ESP_PLATFORM */
}

/* [R7-#6] MEDIUM, and the case-boundary half of the same ruling. A parked
 * §5.4 listing is a real enumeration the driver is holding, and the instance
 * that owns it is the only thing that names it. Round 6 could lose that
 * naming - a lifecycle call on ANOTHER instance made the live one's listing
 * unaskable - which is why the module now keeps one pointer. That makes the
 * re-init path the only one that ever settles a listing, so it is the path
 * this case audits, in the three shapes that matter:
 *
 *  (a0) [R8-#1] while a lease is LIVE the same-pointer reuse is refused with
 *      VDOG_ERR_PRUNER_STATE, and the refusal is clean: no close, no open, no
 *      delete, the listing still parked, the stamp unmoved, the grant still
 *      protecting its clip;
 *  (a1) once the caller has given the lease back, re-initialising THE live
 *      instance puts its listing down through the binding that instance was
 *      published with - exactly one card ask, no live ancestor left - and the
 *      stamp moves, so a lease handle taken before the re-init frees nothing
 *      even when a fresh grant has since taken the same slot;
 *  (b) the listing survives until a door settles it, and the suite's own
 *      hand-back (pru_case_teardown(), [R7-#1]) does exactly that at the case
 *      boundary: no enumeration may turn the NEXT case's bring-up into a
 *      CAPACITY refusal;
 *  (c) nothing is owed twice: once the listing is down, retiring the same
 *      instance again asks the card NOTHING - a phantom debt is what makes a
 *      module close a handle it no longer has.
 *
 * "Nothing is deleted before the protection walk completes" is not re-pinned
 * here: test_pru_nothing_is_deleted_before_the_journal_has_been_fully_seen
 * owns it, and this case keeps its hands off the card's clips on purpose.
 * TIER, MEASURED: leg (a0) is the DISCRIMINATOR - RED at 1fad33cd, where
 * the same-pointer re-init answers VDOG_OK over a live lease, so the
 * first assert dies naming [R8-#1]. The case dies THERE at the parent,
 * so (a1), (b) and (c) are the pose holding itself up on THIS tree and
 * are stated as locks on the round-6 contract, not as observations of
 * the parent; (b) is what pru_case_teardown() exists for. Teeth,
 * MEASURED on this tree: r8guard (the guard in pru_lifecycle_retire()
 * removed) reddens (a0), and r7noretire (init() drops the settle that
 * runs before its memset) reddens the case as well - both die on the
 * (a0) assert, which is where the one live claim is decided.         */
void test_pru_a_reinit_after_a_parked_listing_owes_no_phantom_debt(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_pruner_t *const q = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_lease_t h;
    vdog_pruner_cfg_t cfg;
    const char *one[1];
    char id[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    char m[192];
    uint64_t prot = 999ull;
    uint8_t is_prot = 9u;
    unsigned closes;
    unsigned opens;
    unsigned removes;
    uint32_t stamp_before;

    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, id, dir,
                                                        sizeof(dir)));
    one[0] = id;
    pru_eval_ok(p, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_pin(p, PRU_EVENT_A, one, 1u,
                                                   &prot));
    /* A lease too, so the re-init's stamp claim has something to judge.     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_pruner_lease_grant(p, id, 60u, 1000ull, &h));
    stamp_before = p->stamp;
    p->cfg.dir_entry_budget = 1u; /* the walk parks after one driver entry    */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, p->pin_dir_open,
                                    "the pose's own precondition: a §5.4 "
                                    "listing is really parked");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "and the driver agrees it is open");

    /* ---- (a0) [R8-#1] The same-pointer reuse is REFUSED while the instance
     * still owes a claim the card cannot re-derive, and a refusal changes
     * NOTHING: the parked listing stays parked (the module's own binding and
     * the driver's ledger both), the stamp does not move, the grant still
     * protects its clip, and the card is asked for no close. Round 7 reached
     * the memset over exactly this lease and then answered "the RAM-only
     * lease went with the memset" as if that were the design; a pass on the
     * fresh instance would have re-derived protected_bytes from an EMPTY
     * register and deleted a clip a consumer was downloading. STATE, not
     * BUSY: this module owns no clock, so nothing that happens on its own
     * ends a lease - the caller has to use its own door.                    */
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    opens = FFS_calls[FFS_OP_DIR_OPEN];
    removes = FFS_calls[FFS_OP_REMOVE];
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE,
                                  vdog_pruner_init(p, seg_sd(), &cat, &cfg),
                                  "a re-init over a live lease is refused, and "
                                  "it is STATE because no clock of its own "
                                  "will ever end the lease [R8-#1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "a refusal closes NOTHING");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, FFS_calls[FFS_OP_DIR_OPEN],
                                   "and opens nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes, FFS_calls[FFS_OP_REMOVE],
                                   "and deletes nothing");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, p->pin_dir_open,
                                    "the listing is still parked - the refusal "
                                    "did not even try to settle it");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "and the driver still counts it");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(stamp_before, p->stamp,
                                   "the stamp did not move: nothing was "
                                   "re-published");
    /* The grant is still in the book. This is the LEASE-specific witness: the
     * pose also holds a durable pin over the same clip, so "protected" alone
     * could not tell the two claims apart.                                  */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_pruner_lease_check(p, h,
                                                                   1000ull),
                                  "and the grant this instance handed out is "
                                  "still its own [R8-#1]");

    /* ---- (a1) the legal reuse, asked the honest way: the caller gives the
     * lease back through the lease door first. Same pointer, so the module
     * may settle the listing it still holds the binding for.                */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_release(p, h));
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_init(p, seg_sd(), &cat, &cfg));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes + 1u, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "the re-init put the listing down, through "
                                   "the binding THIS instance was published "
                                   "with [R7-#6]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "and left no live ancestor the driver "
                                   "still counts");
    TEST_ASSERT_EQUAL_UINT8(0u, p->pin_dir_open);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(stamp_before, p->stamp,
                                  "the stamp moved, so a handle from before "
                                  "the re-init is not this instance's grant "
                                  "[R1-F8][R7-#6]");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_NOT_FOUND,
                          vdog_pruner_lease_release(p, h));
    /* The fresh instance has read nothing yet, and it must not have: the
     * card's clips are still there, and a pass handed this instance owes its
     * own walk before it decides anything.                                   */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, p->protection_walk_complete,
                                    "the fresh instance has not read the "
                                    "card's protection records yet");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(dir),
                                 "and the clip is still on the card: a fresh "
                                 "instance owes the walk before it decides");
    /* The FRESH grant in the vacated slot, and the stale handle that must not
     * free it, is pinned by leg (d) of
     * test_pru_a_lifecycle_call_never_forgets_a_live_lease_or_active_clip:
     * asking it HERE would need this instance's protection walk to have
     * COMPLETED (a grant against unmeasured figures is refused), and the walk
     * completing is exactly what leg (b) below must not have happen - the
     * pose has to still owe the §5.4 listing to show the hand-back settling
     * it. One instance, one world.                                           */

    /* ---- (b) park again, then hand the seat back the way the suite does.  */
    pru_reowe_walk(p);
    p->cfg.dir_entry_budget = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET,
                          vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, p->pin_dir_open,
                                    "parked a second time");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   "with the driver holding it");
    pru_case_teardown(); /* [R7-#1] the boundary every case pays             */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, (unsigned)vdog_sd_dir_open_count(seg_sd()),
        "the hand-back settled the listing the module could not reach on its "
        "own: no enumeration crosses a case boundary [R7-#1][R7-#6]");
    memset(q, 0xA5, sizeof(*q));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_pruner_init(q, seg_sd(),
                                                            &cat, &cfg),
                                  "and the seat is free for the next case's "
                                  "pruner");
    pru_track(q);
    is_prot = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_protected(p, id, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(9u, is_prot, "the retired one answers "
                                   "nobody: the authority names q now");

    /* ---- (c) nothing is owed twice.                                      */
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    opens = FFS_calls[FFS_OP_DIR_OPEN];
    removes = FFS_calls[FFS_OP_REMOVE];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(q));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(q));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
    (void)snprintf(m, sizeof(m), "closes=%u opens=%u removes=%u",
                   (unsigned)(FFS_calls[FFS_OP_DIR_CLOSE] - closes),
                   (unsigned)(FFS_calls[FFS_OP_DIR_OPEN] - opens),
                   (unsigned)(FFS_calls[FFS_OP_REMOVE] - removes));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE], m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, FFS_calls[FFS_OP_DIR_OPEN], m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes, FFS_calls[FFS_OP_REMOVE], m);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                   (unsigned)vdog_sd_dir_open_count(seg_sd()),
                                   m); /* no handle left, and none asked for
                                        * twice [R7-#6]                       */
}

/* ==========================================================================
 * [R8-#1] HIGH. A lifecycle call is not a licence to forget what the card is
 * still being asked to protect. init() on the live pointer and deinit() both
 * end in pru_lifecycle_retire(), and until this round both reached the memset
 * and the authority clear over the two claims that live ONLY in this
 * instance's RAM: the writer's active clip and the §5.5 download leases. A
 * pin is different in kind - it is a durable record the card holds, and a
 * refused retirement re-asks for it - so this guard asks about the RAM ones,
 * and it asks BEFORE the parked listing is put down, so a refusal changes
 * nothing at all.
 *
 * The verdict is VDOG_ERR_PRUNER_STATE, not VDOG_ERR_PRUNER_BUSY. BUSY is the
 * module's "ask again, it will clear itself" answer - it is what set_active()
 * says when a pass is inside the pruner, and a retry really does succeed a
 * moment later. Nothing like that is true here: this module owns NO clock
 * (run(), eval() and every lease door take now_us as an ARGUMENT, T-9), so an
 * expired-but-unreaped lease row stays a claim until a clock-armed face
 * renders the verdict, and only the caller's own door moves it. Promising a
 * self-clearing retry would be the lie; STATE is the truth - "this instance
 * is not in a state to be retired, and it will not change by itself".
 *
 * FOUR LEGS, one per claim and one per way out:
 *  (a) a LEASE whose ttl has elapsed but which nobody has reaped still
 *      holds the seat - the module's own check door calls it EXPIRED at
 *      that clock, and deinit() still refuses, because rendering that
 *      verdict is not deinit()'s job. The refusal costs the driver
 *      NOTHING and leaves the instance answering; the reaper door
 *      (lease_expire) is the way out, and after it the retirement
 *      completes. Then a fresh instance calls the same clip
 *      UNPROTECTED, which is the hazard named: nothing on the card ever
 *      said a word about that grant, so a wipe over it is a silent one.
 *  (b) the WRITER'S ACTIVE CLIP holds the seat the same way, and the
 *      writer's own door (set_active(p, NULL, gen)) is the way out;
 *  (c) the CARD'S way out is card_removed() - firmware.md §2 kills every
 *      lease with the card at zero card ops, so the claims that shut the
 *      guard are gone and the seat is givable back;
 *  (d) the handle leg (c) let go of must not be a key to a LATER
 *      instance's grant: slot and generation are REUSED, and only the
 *      stamp tells them apart.
 *
 * TIER, MEASURED (isolated per case at 1fad33cd): (a) IS the
 * discriminator - the parent answers VDOG_OK to the retirement over the
 * live lease, so the case dies there on its own [R8-#1] message, and (b)
 * is the same pose on the writer's claim. (c) and (d) cannot be REACHED
 * at the parent while (a) is red, so their evidence is the two named arms
 * measured on THIS tree: r8cardclear (card_removed() skips the lease
 * clear) reddens (c), and r1f8stamp (pru_lease_slot() ignores p->stamp)
 * reddens (d) - the stale handle frees the fresh grant in the reused
 * slot. The arm r8guard (the guard in pru_lifecycle_retire() removed)
 * reddens (a), (b) and the re-init half of
 * test_pru_a_reinit_after_a_parked_listing_owes_no_phantom_debt.    */
void test_pru_a_lifecycle_call_never_forgets_a_live_lease_or_active_clip(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_pruner_t *const q = pru_slot();
    vdog_pruner_t *const r = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_status_t st;
    vdog_pruner_lease_t h;
    vdog_pruner_lease_t h2;
    uint32_t expired = 9u;
    char id[VDOG_SEG_ID_CHARS + 1u];
    uint8_t is_prot = 9u;
    unsigned closes;
    unsigned opens;
    unsigned removes;
    unsigned stats;

    /* ---- (a) the elapsed-but-unreaped lease. ----------------------------- */
    prune_up(p, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    pru_eval_ok(p, &st); /* mounted + figures derived: the door may be asked */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_pruner_lease_grant(p, id, 1u, 1000ull, &h));
    /* The module's own clock-armed door calls this row expired: the claim is
     * over BY ARITHMETIC and still a claim in the book. That is exactly the
     * pair this leg is about.                                               */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_LEASE_EXPIRED,
                                  vdog_pruner_lease_check(p, h,
                                                          10ull * 1000ull *
                                                          1000ull),
                                  "the pose's own precondition: the ttl has "
                                  "elapsed for the door that owns a clock");
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    opens = FFS_calls[FFS_OP_DIR_OPEN];
    removes = FFS_calls[FFS_OP_REMOVE];
    stats = FFS_calls[FFS_OP_STAT];
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE,
                                  vdog_pruner_deinit(p),
                                  "deinit() over a lease row still marked used "
                                  "is refused - and STATE, not BUSY, because "
                                  "no clock of its own will end it [R8-#1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "the refusal closed nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, FFS_calls[FFS_OP_DIR_OPEN],
                                   "opened nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes, FFS_calls[FFS_OP_REMOVE],
                                   "deleted nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(stats, FFS_calls[FFS_OP_STAT],
                                   "and asked the card for no verdict");
    is_prot = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, id, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, is_prot,
                                   "the instance is intact and the grant still "
                                   "protects the clip it was granted for");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_eval(p, &st));
    /* The way out the caller already owns: the reaper, which is the face that
     * is handed a clock. It asks the card nothing either.                   */
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_expire(p,
                                                            10ull * 1000ull *
                                                            1000ull,
                                                            &expired));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, expired, "the reaper found the row");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "and reaping is not a card op");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
    /* And now the hazard the guard stands in front of, stated as a fact about
     * the card rather than argued: a fresh instance over the SAME card calls
     * that clip unprotected, because no protection record of it exists - the
     * grant lived only in the RAM the retirement would have erased. A pass
     * that had been handed this instance would have priced the clip free.   */
    prune_up(p, &cat, NULL);
    pru_eval_ok(p, &st);
    is_prot = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, id, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, is_prot,
                                   "the card never held that grant: this is "
                                   "what a wipe over a live lease leaves "
                                    "behind [R8-#1]");
    /* (a) is over, and its seat goes back BEFORE (b) asks for another:
     * the module publishes ONE instance, so a pose that kept this one
     * published would make the next bring-up answer CAPACITY for a
     * pruner nobody can name - which the funnel would catch, but not as
     * this case's own failure.                                        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));

    /* ---- (b) the writer's active clip. ----------------------------------- */
    prune_up(q, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_set_active(q, id, 3ull));
    pru_eval_ok(q, &st);
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    opens = FFS_calls[FFS_OP_DIR_OPEN];
    removes = FFS_calls[FFS_OP_REMOVE];
    stats = FFS_calls[FFS_OP_STAT];
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE,
                                  vdog_pruner_deinit(q),
                                  "an instance the writer is still recording "
                                  "into cannot be given back [R8-#1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "cleanly: no close,");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, FFS_calls[FFS_OP_DIR_OPEN],
                                   "no open,");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes, FFS_calls[FFS_OP_REMOVE],
                                   "no delete,");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(stats, FFS_calls[FFS_OP_STAT],
                                   "no ask");
    is_prot = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(q, id, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, is_prot,
                                   "and the active clip is still priced in");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_set_active(q, NULL, 4ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(q));

    /* ---- (c) the CARD's way out, and the price of taking it: every lease
     * dies with the card (firmware.md section 2) at ZERO card ops. The
     * instance is NOT retired here - this is the pose where a FRESH grant has
     * to survive the handle the previous instance was handed, and a grant is
     * only honest for a pruner whose own walk has COMPLETED. So (c) hands its
     * seat to (d), and pru_case_teardown() is what proves nobody kept one.  */
    prune_up(r, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_set_active(r, id, 5ull));
    pru_eval_ok(r, &st);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_pruner_lease_grant(r, id, 60u, 1000ull, &h));
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    opens = FFS_calls[FFS_OP_DIR_OPEN];
    removes = FFS_calls[FFS_OP_REMOVE];
    stats = FFS_calls[FFS_OP_STAT];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_card_removed(r));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "saying the card is gone asks it for "
                                   "nothing [firmware.md section 2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, FFS_calls[FFS_OP_DIR_OPEN],
                                   "no open,");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes, FFS_calls[FFS_OP_REMOVE],
                                   "no delete,");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(stats, FFS_calls[FFS_OP_STAT], "no ask");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, r->mounted,
                                    "and the instance no longer claims a "
                                    "card");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_NOT_FOUND,
                                  vdog_pruner_lease_check(r, h, 1000ull),
                                  "every lease died with the card, so "
                                  "nothing is left to hold the seat [R8-#1]");

    /* ---- (d) a handle a retirement let go of must never be a key to a LATER
     * instance's grant: slot + generation are REUSED, and only the stamp
     * tells them apart. This is the one pose in this file that asks that
     * pair, and it needs a completed walk on both sides - which is why it is
     * here and not inside the re-init case, whose whole point is that the
     * instance still owes its walk.                                         */
    prune_up(r, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    pru_eval_ok(r, &st); /* earns the measured figures a grant must justify
                          * itself against [R5-#1]                            */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_pruner_lease_grant(r, id, 60u, 1000ull, &h2));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_NOT_FOUND,
                          vdog_pruner_lease_release(r, h));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_pruner_lease_check(r, h2,
                                                                   1000ull),
                                  "the stale handle freed nothing: this "
                                  "instance's own grant is still alive "
                                  "[R1-F8]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_lease_release(r, h2));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_NOT_FOUND,
                                  vdog_pruner_lease_check(r, h2, 1000ull),
                                  "and the released one protects nothing - "
                                  "which is why nothing may be deleted before "
                                  "a completed walk");
}

/* [R9-#1] The claim is made BEFORE this module has ever read the card.
 *
 * Round 8 shipped its guard on the mounted authority: "ask pru_holds_claims()
 * while the card is mounted". The premise was wrong in a way that made the
 * guard exactly the hole it was written to close. vdog_pruner_set_active()
 * takes the writer's id and stores it asking the card for NOTHING - no stat,
 * no capacity, no listing - while `mounted` turns 1 only inside
 * pru_ask_volume(), after a capacity read has ANSWERED. So the ordinary
 * bring-up shape - init the pruner, tell it what the writer is recording, and
 * then have the caller retire it before the first pass - walked past the
 * guard into the memset, and the next pass derived protected_bytes from an
 * EMPTY register. That is round 8's finding, unchanged, on the one sequence
 * the writer actually uses at boot.
 *
 * Both retirement doors are therefore asked with NO eval() and NO capacity
 * read in between: the answer is VDOG_ERR_PRUNER_STATE from each, the claim
 * stands, and the card is asked for nothing. And because the guard no longer
 * lets a quiet card excuse it, the exit has to be real: firmware.md section 2
 * is what retires these claims, so vdog_pruner_card_removed() clears the
 * active clip exactly as it has always cleared every lease - which is the
 * third leg here, and the leg that was FALSE at the parent.
 *
 * TIER, MEASURED (isolated at the parent 8a71511e, THIS test tree on the
 * parent core): DISCRIMINATOR. The case dies at the parent on its first
 * claim-pin - `Expected -140 Was 0. an active clip the writer is still
 * recording into refuses a retirement before the first capacity read too
 * [R9-#1]` - which is the finding itself. Legs (b) and (c) are never reached
 * there, so they are the pose's own claims at this commit, pinned honestly:
 * (c) in particular records a fact the parent never had (`card_removed()` did
 * not clear the active clip), and the shipped tree keeps it true.
 *
 * TEETH, MEASURED on THIS tree (clean copies, one weakening each):
 * `r9guard` restores round 8's `mounted &&` gate and reddens leg (a) with the
 * parent's message (`Expected -140 Was 0`); `r9noclear` keeps the active claim
 * in `vdog_pruner_card_removed()` and reddens leg (c)
 * (`Expected 0 Was 1. the claim named a clip on THAT card, so it left with
 * it`) - and as a collateral every salvage case in the same binary then dies
 * on the fixture's own [R8-#3] teardown guard, which is that guard doing its
 * job: a case that ends on an active clip may not hand its pruner back.     */
void test_pru_a_claim_made_before_the_first_capacity_read_refuses_both(void)
{
    vdog_pruner_t *const p = pru_slot();
    vdog_pruner_t *const q = pru_slot();
    vdog_pruner_t *const r = pru_slot();
    vdog_catalog_t cat;
    vdog_pruner_cfg_t cfg;
    char id[VDOG_SEG_ID_CHARS + 1u];
    uint8_t is_prot = 9u;
    unsigned closes;
    unsigned opens;
    unsigned removes;
    unsigned stats;

    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;

    /* ---- (a) vdog_pruner_deinit() over an un-mounted claim. -------------- */
    prune_up(p, &cat, NULL); /* init only: this instance has read NO size    */
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, p->mounted,
                                    "the pose's own premise: no capacity read "
                                    "has ever answered for this instance");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_set_active(p, id, 1ull));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, p->mounted,
                                    "and the claim this case just made asked "
                                    "the card for nothing");
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    opens = FFS_calls[FFS_OP_DIR_OPEN];
    removes = FFS_calls[FFS_OP_REMOVE];
    stats = FFS_calls[FFS_OP_STAT];
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE,
                                  vdog_pruner_deinit(p),
                                  "an active clip the writer is still "
                                  "recording into refuses a retirement before "
                                  "the first capacity read too [R9-#1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "a refusal closes NOTHING");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, FFS_calls[FFS_OP_DIR_OPEN],
                                   "and opens nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes, FFS_calls[FFS_OP_REMOVE],
                                   "and deletes nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(stats, FFS_calls[FFS_OP_STAT],
                                   "and asks the card for nothing");
    is_prot = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(p, id, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, is_prot,
                                   "the claim survived the refusal: this clip "
                                   "is still protected");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, p->have_active,
                                    "in the book, not just in the answer");
    /* the caller's own door, and the retirement goes through [R8-#1].       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_set_active(p, NULL, 2ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));

    /* ---- (b) the same-pointer reuse over the very same claim. ------------ */
    prune_up(q, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_set_active(q, id, 3ull));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, q->mounted,
                                    "no capacity read here either: the reuse "
                                    "sees the claim, not the card");
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    opens = FFS_calls[FFS_OP_DIR_OPEN];
    removes = FFS_calls[FFS_OP_REMOVE];
    stats = FFS_calls[FFS_OP_STAT];
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE,
                                  vdog_pruner_init(q, seg_sd(), &cat, &cfg),
                                  "a re-init over a claim made before any "
                                  "capacity read is refused too [R9-#1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "it closes NOTHING");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, FFS_calls[FFS_OP_DIR_OPEN],
                                   "opens nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes, FFS_calls[FFS_OP_REMOVE],
                                   "deletes nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(stats, FFS_calls[FFS_OP_STAT],
                                   "and reads nothing");
    is_prot = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(q, id, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, is_prot,
                                   "the memset did not happen: the reuse "
                                   "changed nothing at all");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_set_active(q, NULL, 4ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_init(q, seg_sd(), &cat, &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(q));

    /* ---- (c) the card's way out clears THIS claim as well. --------------- */
    prune_up(r, &cat, NULL);
    pru_publish(&cat, 0u, 71ull);
    pru_clip_id(id, 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_set_active(r, id, 5ull));
    closes = FFS_calls[FFS_OP_DIR_CLOSE];
    opens = FFS_calls[FFS_OP_DIR_OPEN];
    removes = FFS_calls[FFS_OP_REMOVE];
    stats = FFS_calls[FFS_OP_STAT];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_card_removed(r));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes, FFS_calls[FFS_OP_DIR_CLOSE],
                                   "saying the card is gone asks it for "
                                   "nothing [firmware.md section 2]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(opens, FFS_calls[FFS_OP_DIR_OPEN],
                                   "no open,");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes, FFS_calls[FFS_OP_REMOVE],
                                   "no delete,");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(stats, FFS_calls[FFS_OP_STAT], "no ask");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, r->have_active,
                                    "the claim named a clip on THAT card, so "
                                    "it left with it [R9-#1]");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE((uint8_t)'\0',
                                    (uint8_t)r->active_clip_id[0],
                                    "and its id is gone with it, not left "
                                    "behind to protect nothing");
    is_prot = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_protected(r, id, &is_prot));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, is_prot,
                                   "so a pass on the next card cannot price it "
                                   "as protected");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_pruner_deinit(r),
                                  "which is what makes the unconditional guard "
                                  "an exit and not a dead end [R9-#1]");
}
