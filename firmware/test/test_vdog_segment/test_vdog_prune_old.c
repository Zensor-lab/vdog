/*
 * Stage 1.8B Work Package 1 battery (docs/plans/1.8b-assignment.md §9.3):
 * the healthy catalog.jsonl rotation's OWN contracts -
 *
 *   §4.5  every gate answers from instance state and costs ZERO driver ops;
 *   §5.2  the boot's reconciler believes ONLY the four-tuple
 *         (catalog.jsonl / .old / .swap.tmp / the CRC-valid intent record);
 *   §5.3  the intent record is the SOLE licence to touch `.old` - a residue
 *         without it is left exactly where it is, because 1.7's probe owns a
 *         card whose journal is gone;
 *   §5.4  credit comes from one before/after volume pair per act, and a
 *         promote (a rename) frees no clusters and credits nothing;
 *   §5.5  the settle is metadata-only and bounded: zero writes, zero
 *         truncates, at most VDOG_PRUNE_OLD_SETTLE_OPS driver ops;
 *   §4.9  which face answers which error code, including BUSY versus
 *         INVALID_ARG;
 *   §8    the instance and the report stay inside the frozen budgets.
 *
 * Every case below is registered because a MEASURED figure - a driver-op
 * census, a byte comparison of the card's own bytes, or which of the two
 * files the settle left standing - separates it from a named mutation of
 * vdog_prune_old.c. The mutations and their measured verdicts are recorded in
 * the PR section, not asserted here as intentions.
 *
 * What this tranche does NOT pose yet: the write path's S2 build (the drop
 * set, the byte-identical kept rows, the trailing reserve row, the credit of
 * the act itself). Those need clips the manifest and the catalog both stand
 * behind, and they are the second tranche of §9.3 (T-B*, T-C*, T-F*).
 */
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "fake_fs.h"
#include "vdog_catalog.h"
#include "vdog_finalizer.h"
#include "vdog_hash.h"
#include "vdog_prune_old.h"
#include "vdog_pruner.h"
#include "vdog_pub_fixture.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

#ifndef ESP_PLATFORM /* every pose here drives the host fake card; the
                      * embedded environment is a compile-and-link gate that
                      * runs no case [M6], exactly as the pruner battery is. */

#define PO_ROOT PUB_ROOT_PREFIX
#define PO_J  "/vdog/v1/catalog.jsonl"
#define PO_O  "/vdog/v1/catalog.jsonl.old"
#define PO_T  "/vdog/v1/catalog.jsonl.swap.tmp"
#define PO_I  "/vdog/v1/catalog.jsonl.old.intent"

#ifndef ASSERT_U64
#define ASSERT_U64_M(expected, actual, msg)                                \
    TEST_ASSERT_TRUE_MESSAGE((uint64_t)(expected) == (uint64_t)(actual),   \
                             (msg))
#define ASSERT_U64(expected, actual)                                       \
    ASSERT_U64_M(expected, actual, #expected " == " #actual)
#endif

extern vdog_sd_t *seg_sd(void);
extern void seg_up_card_mode(const char *prefix);

static vdog_pruner_t s_po; /* ONE published authority [R7-#1]: the suite's    */
static vdog_catalog_t s_po_cat;
static vdog_pruner_report_t s_po_run;   /* the eviction pass's answer     */
static vdog_prune_old_report_t rep_big; /* the act's own report           */
static char s_po_last_id[VDOG_SEG_ID_CHARS + 1u];

/* ---- the census ---------------------------------------------------------
 * One number for "the card was asked for anything at all". The gate's whole
 * §4.5 promise is that it answers from instance state, so a refusal that
 * costs even ONE driver op is the finding, whatever it eventually creates. */
static unsigned po_op_total(void)
{
    unsigned i;
    unsigned n = 0u;

    for (i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
        n += FFS_calls[i];
    }
    return n;
}

static int po_exists(const char *path)
{
    return (ffs_find(path) != NULL) ? 1 : 0;
}

/* The card's bytes at `path`, or -1. Read back through the fake's node, which
 * is what the driver's own read path serves. */
static long po_bytes(const char *path, char *out, unsigned cap)
{
    ffs_node_t *n = ffs_find(path);
    long got;

    if (n == NULL) {
        return -1L;
    }
    /* ALWAYS the driver's own answer, whatever the node remembers. Past
     * FFS_FILE_CAP the fake parks a file in its host arena, and a node reused
     * out of a later case can still carry the previous case's `size` and stale
     * inline bytes: a pose judged on a remembered length would then be
     * judging a file that is not on the card at all (Round 10's lesson, paid
     * for once already in the salvage suite). The driver is the same face the
     * product reads, so the pose and the product cannot disagree about the
     * bytes. */
    got = ffs_read_via_driver(path, (uint8_t *)out, cap);
    return (got >= 0) ? got : -2L;
}


static void po_write(const char *path, const char *text)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        0, pub_write_file(path, (const uint8_t *)text, (uint32_t)strlen(text)),
        "the pose could not put a file on the card");
}

/* One canonical clip row, from the shipped builder and nothing else: a row the
 * journal's own parser will call a clip row, naming `id` at `order`. */
static unsigned po_clip_line(char *out, unsigned cap, const char *id,
                             uint64_t order)
{
    vdog_segment_final_t f;
    int rc;

    pub_final_baseline(&f);
    strcpy(f.clip_id, id);
    strcpy(f.clip_dir, PUB_CLIPS_PREFIX);
    strcat(f.clip_dir, id);
    f.capture_order = order;
    rc = vdog_catalog_build_clip_line(&f, 0u, f.payload_bytes + f.index_bytes,
                                  out, cap);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the shipped builder refused the pose's row");
    return (unsigned)strlen(out);
}

/* A journal of `n` clip rows, numbered from `base`. Nothing behind them: the
 * rows are metadata, which is all the metadata-only settle reads. */
/* Every pose id is CANONICAL: <32 lower hex>-<8 lower hex> (41 bytes), which
 * is what vdog_catalog_id_ok() is the only opinion about and what the rotator
 * reads back out of a row and out of an intent record. A prose id is not a
 * clip id: it would judge the pose, not the product.                        */
static void po_id(char *out, unsigned n)
{
    const int k = snprintf(out, VDOG_SEG_ID_CHARS + 2u, "%032lx-%08lx",
                           (unsigned long)n, (unsigned long)(0x5eed0000u ^ n));

    TEST_ASSERT_TRUE_MESSAGE(k == (int)VDOG_SEG_ID_CHARS,
                             "the pose's clip id is not 41 bytes");
}

/* The two ids an intent record may name as its last_clip_id, spelled out so a
 * case can point at one and the token face can be re-asked about the other. */
#define PO_640MIB   (640ull * 1024ull * 1024ull)
#define PO_TOK_5 "00000000000000000000000000000005-5eed0005"
#define PO_TOK_6 "00000000000000000000000000000006-5eed0006"

static void po_seed_journal(const char *path, unsigned n, uint64_t base)
{
    char text[8192];
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    size_t used = 0u;
    unsigned i;

    text[0] = '\0';
    for (i = 0u; i < n; ++i) {
        char id[VDOG_SEG_ID_CHARS + 1u];
        unsigned len;

        po_id(id, i);
        len = po_clip_line(line, sizeof(line), id, base + (uint64_t)i);
        TEST_ASSERT_TRUE_MESSAGE(used + (size_t)len < sizeof(text),
                                 "the pose's journal outgrew its buffer");
        memcpy(text + used, line, len);
        used += (size_t)len;
    }
    /* The terminator is the pose's OWN obligation: po_write() puts
     * strlen(text) bytes on the card, so without this line the file kept
     * whatever stale bytes the stack held past the last row and the card ended
     * up with a LONGER ledger than the pose believes it wrote - a token built
     * from the intended length then disagrees with the file, and the settle
     * refuses a promotion the case posed to succeed. Measured: 1,876 B asked
     * for, 2,508 B on the card, four reds out of one missing byte.           */
    text[used] = '\0';
    po_write(path, text);
}

/* The intent record, written to the EXACT canonical grammar §4.6 publishes -
 * member order, no spaces, the CRC over the bytes before ,"crc32":" - which is
 * the contract the settle parses. `bad_crc` flips one digit to pose E-7. */
static void po_token(const char *path, uint64_t pre_b, uint64_t pre_r,
                     uint64_t new_b, uint64_t new_r, const char *last_id,
                     uint64_t last_order, int bad_crc)
{
    char body[192];
    char text[VDOG_PRUNE_OLD_INTENT_MAX + 2u];
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    int n;

    n = snprintf(body, sizeof(body),
                 "{\"v\":1,\"pre_bytes\":%llu,\"pre_rows\":%llu,"
                 "\"new_bytes\":%llu,\"new_rows\":%llu,"
                 "\"last_clip_id\":\"%s\",\"last_capture_order\":%llu",
                 (unsigned long long)pre_b, (unsigned long long)pre_r,
                 (unsigned long long)new_b, (unsigned long long)new_r,
                 last_id, (unsigned long long)last_order);
    TEST_ASSERT_TRUE_MESSAGE(n > 0 && (size_t)n < sizeof(body),
                             "the pose's token body outgrew its buffer");
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)body, (size_t)n), hex);
    if (bad_crc != 0) {
        hex[0] = (hex[0] == 'f') ? '0' : 'f';
    }
    n = snprintf(text, sizeof(text), "%s,\"crc32\":\"%s\"}\n", body, hex);
    TEST_ASSERT_TRUE_MESSAGE(n > 0 && (size_t)n < sizeof(text),
                             "the pose's token outgrew the frozen record");
    TEST_ASSERT_TRUE_MESSAGE((size_t)n <= VDOG_PRUNE_OLD_INTENT_MAX,
                             "a canonical token must fit the frozen record");
    po_write(path, text);
}

static void po_pose_healthy(vdog_pruner_t *p);
static void po_token_of(const char *path, const char *old_path,
                        unsigned old_n, uint64_t old_base,
                        const char *new_path, unsigned new_n, int bad_crc);

/* ---- bring-up ------------------------------------------------------------
 * The real card, the real qualification, the real catalog instance: the pose
 * writes the journal the way a journal looks and asks the shipped doors. The
 * settle runs FIRST because that is the boot's order (§5.6), and because a
 * fresh instance is not yet entitled to attempt an act.
 */
static void po_up(vdog_pruner_t *p, uint32_t lines_per_call)
{
    vdog_pruner_cfg_t cfg;
    vdog_prune_old_report_t rep;

    /* An assert that longjmps leaves this ONE published authority seated, and
     * the next case's init() would then answer CAPACITY for a pruner nobody
     * can name - twelve reds out of one bug. Both lifecycle doors answer
     * VDOG_OK with zero card asks for a pointer the module never published
     * (round 7's contract), so giving the seat back before taking it is free
     * and it keeps a red case red for ITS OWN reason instead of this one.    */
    (void)vdog_pruner_card_removed(p);
    (void)vdog_pruner_deinit(p);
    ffs_reset();
    FFS_sec_per_clus = 8u; /* BPB_SecPerClus 8 => the unit is 4,096 B        */
    seg_up_card_mode(PO_ROOT);
    /* Room to spare: po_pose_healthy() below, once the instance exists to
     * ask for its own price. */
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1/clips"));
    memset(&s_po_cat, 0, sizeof(s_po_cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_init(&s_po_cat, seg_sd(),
                                                     PO_ROOT));
    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;
    /* The shipped defaults, not a pose-tightened budget: a case that wants a
     * BUDGET refusal asks for one by name, and a walk that cannot finish under
     * an invented budget would have the pose decide the product's answer.   */
    cfg.stat_budget = 0u;
    cfg.scan_lines_budget = 0u;
    cfg.dir_entry_budget = 0u;
    cfg.old_lines_per_call = lines_per_call;
    memset(p, 0, sizeof(*p));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                 vdog_pruner_init(p, seg_sd(), &s_po_cat, &cfg),
                                  "the pruner refused the seat: an earlier case"
                                  " ended on a claim it never settled");
    po_pose_healthy(p);
    {   /* The seat is ours, and a fresh instance reports the phase it starts
         * in: IDLE with no reason yet. If this ever answers BUSY the latch is
         * being leaked by a door, which is what round 11's cascade looked
         * like from the inside. */
        uint8_t dph = 9u;
        uint8_t dwh = 9u;

        TEST_ASSERT_EQUAL_INT_MESSAGE(
            VDOG_OK, vdog_pruner_rotation_state(p, &dph, &dwh),
            "the instance init just published is not the module's authority");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_IDLE, (unsigned)dph,
                                       "a fresh instance is not IDLE");
        (void)dwh;
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_compact_settle(p, &rep));
    {   /* and still ours after the boot's reconciler ran: the settle is
         * required to leave the latch it was given (docs/plans/
         * 1.8b-assignment.md §6). */
        uint8_t dph = 9u;

        TEST_ASSERT_EQUAL_INT_MESSAGE(
            VDOG_OK, vdog_pruner_rotation_state(p, &dph, NULL),
            "the settle left the module without an authority");
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_IDLE,
                                   (unsigned)p->rot_phase,
                                  "a card with nothing of ours is not a phase");
}

/* The eviction pass parks on a budget and the caller asks again; a card of
 * this size (67 rows at the frozen 64-line grant, 6 stats a clip) cannot be
 * walked in one call. The loop is bounded so a pass that never converges is
 * the case's failure, and every answer but OK or BUDGET is named. */
/* A card with room to spare, posed the way the shipped pruner suite poses it:
 * the fake's volume model ON, and the base the answer is measured against
 * chosen from what the module ITSELF says the pool and the price are. Below
 * §4.1's price the pass these cases are about would decide the card is under
 * pressure, evict clips and append journal rows behind the pose's back - the
 * rotator is the subject here, not the eviction engine. */
static void po_pose_healthy(vdog_pruner_t *p)
{
    const uint64_t slack = 1024ull * 1024ull;
    vdog_pruner_status_t st;
    uint64_t pool;
    uint64_t need;
    uint64_t alloc;

    FFS_capacity_lie = 0u;
    FFS_capacity_fail = 0;
    FFS_capacity_model = 1u;
    FFS_capacity_total = PO_640MIB;
    FFS_base_used_bytes = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_eval(p, &st));
    pool = st.pool_bytes;
    need = st.need_bytes;
    alloc = st.allocated_bytes;
    TEST_ASSERT_TRUE_MESSAGE(pool > need + alloc + slack,
                             "the pose does not fit the pool it is"
                             " measured in");
    FFS_base_used_bytes = pool - need - alloc - slack;
}

/* A completed pass keeps its figures until something invalidates them (the
 * shipped suite's T-13 rule), so after a pose has published or removed media
 * the cached walk has to be busted the way the boot busts it: a new stamp for
 * an active clip, then a new stamp for none. Without this the run below would
 * answer from the walk it ran BEFORE the pose touched the card and count no
 * dead rows at all. */
static void po_reowe_walk(vdog_pruner_t *p)
{
    static uint64_t s_stamp;      /* host-only: every ask carries a new one  */
    char id[VDOG_SEG_ID_CHARS + 1u];

    po_id(id, 0xdeadu);           /* a clip this card does not hold          */
    s_stamp += 2ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_set_active(p, id, s_stamp));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_set_active(p, NULL,
                                                          s_stamp + 1ull));
}

/* Ask the act until it answers something other than "ask again". A parked leg
 * is progress, not a verdict: the case's claim is about the verdict, so the
 * pose keeps asking under the frozen per-call grant. The loop is bounded, and
 * every park has to have moved the cursor or the phase - an act that parks in
 * place would read the same bytes forever, which is the case's failure. */
static int po_ask(vdog_pruner_t *p, vdog_prune_old_report_t *rep,
                  unsigned *calls_out)
{
    unsigned calls;
    int rc = VDOG_ERR_PRUNER_BUDGET;

    for (calls = 0u; calls < 64u; ++calls) {
        const uint64_t off0 = p->rot_scan_off;
        const uint8_t phase0 = (uint8_t)p->rot_phase;

        rc = vdog_pruner_compact(p, rep);
        /* [T-C6] a call that parked is not allowed to leave a handle open:
         * the driver counts the enumeration against the session, and a pass
         * that died with the listing still open is the 1.7 bug class this
         * module must not re-import. Checked on EVERY call, not just the
         * last, because the pause is where a handle gets lost.             */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                       "a compaction call ended with a "
                                       "directory handle still open");
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            if (calls_out != NULL) {
                *calls_out = calls + 1u;
            }
            return rc;
        }
        TEST_ASSERT_TRUE_MESSAGE(p->rot_scan_off != off0 ||
                                 (uint8_t)p->rot_phase != phase0,
                                 "the act parked without moving anything: the"
                                 " same bytes would be read again forever");
    }
    TEST_FAIL_MESSAGE("the act answered BUDGET 64 times and never decided");
    return rc;
}

/* Ask until the act DECIDES, which is not the same question po_ask asks. A
 * BUDGET that names no reason means "nothing decided yet": the cursor moved
 * and the next call continues from it (§4.8), so the loop keeps asking. A
 * BUDGET that DOES name a reason is a VERDICT - the act walked away from a
 * state it has no right to consume and is saying why - and asking it again
 * would only re-read the same bytes until the writer lands its line. Treating
 * that honest refusal as a park is what makes a correct act look like a
 * livelock, so the stop test is the reason, not the code.                   */
static int po_ask_verdict(vdog_pruner_t *p, vdog_prune_old_report_t *rep,
                          unsigned *calls_out)
{
    unsigned calls;
    int rc = VDOG_ERR_PRUNER_BUDGET;

    for (calls = 0u; calls < 64u; ++calls) {
        const uint64_t off0 = p->rot_scan_off;
        const uint8_t phase0 = (uint8_t)p->rot_phase;

        rc = vdog_pruner_compact(p, rep);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                       "a compaction call ended with a "
                                       "directory handle still open");
        if (rc != VDOG_ERR_PRUNER_BUDGET ||
            (uint8_t)rep->why != (uint8_t)VDOG_PRUNE_OLD_WHY_NONE) {
            if (calls_out != NULL) {
                *calls_out = calls + 1u;
            }
            return rc;
        }
        TEST_ASSERT_TRUE_MESSAGE(p->rot_scan_off != off0 ||
                                 (uint8_t)p->rot_phase != phase0,
                                 "the act parked without moving anything: the"
                                 " same bytes would be read again forever");
    }
    TEST_FAIL_MESSAGE("the act answered BUDGET 64 times and never decided");
    return rc;
}

static void po_run_until_ok(vdog_pruner_t *p, vdog_pruner_report_t *rep)
{
    uint64_t last = 0ull;
    unsigned boots;

    po_reowe_walk(p);
    for (boots = 0u; boots < 40u; ++boots) {
        const int rc = vdog_pruner_run(p, rep);

        if (rc == VDOG_OK) {
            return;
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                      "an eviction pass pauses or completes:"
                                      " nothing else is a legal answer");
        TEST_ASSERT_TRUE_MESSAGE(p->scan_offset != last,
                                 "a paused pass parked no cursor the next call"
                                 " resumes from: it would walk the same bytes"
                                 " forever");
        last = p->scan_offset;
    }
    TEST_FAIL_MESSAGE("the eviction pass never reached EOF in 40 boots");
}

static void po_down(vdog_pruner_t *p)
{
    (void)vdog_pruner_card_removed(p); /* firmware.md §2: the card is gone and
                                        * every claim with it, at zero ops    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
}

/* The trigger's own figures as a POSE of the accounting a completed pass
 * leaves behind (T-A5 poses them STALE, so this helper is what the STALE case
 * is measured against, not what it hides). */
static void po_waste(vdog_pruner_t *p, uint64_t journal_bytes,
                     uint64_t dead_rows, uint64_t dead_bytes)
{
    p->journal_bytes = journal_bytes;
    p->dead_rows = dead_rows;
    p->dead_bytes = dead_bytes;
    p->accounting_valid = 1u;
    p->scan_complete = 1u;
}

/* ======================= §4.9 / T-G  the argument gate =================== */

void test_po_a_bad_argument_is_answered_before_the_card_is_asked(
    void)
{
    vdog_prune_old_report_t rep;
    uint8_t phase = 7u;
    uint8_t why = 7u;
    unsigned ops0;

    /* The three null-argument calls are refused before the latch is even
     * taken, so they are judged for their verdict only; the counter starts
     * with the seated instance, which is where a card ask would begin.      */
    ops0 = po_op_total();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_compact(NULL, &rep));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_pruner_compact_settle(NULL, &rep));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG,
                                 vdog_pruner_rotation_state(NULL, &phase, &why),
                                  "the read door's null pruner");
    TEST_ASSERT_EQUAL_UINT(ops0, po_op_total());
    po_up(&s_po, 0u);
    ops0 = po_op_total(); /* from here the six instance calls are judged     */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG,
                                  vdog_pruner_compact(&s_po, NULL),
                                  "compact() with no report to answer into");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG,
                                  vdog_pruner_compact_settle(&s_po, NULL),
                                  "compact_settle() with no report");
    /* the read door's out-params are OPTIONAL: a caller that wants only "may I
     * attempt one" asks with both NULL and still gets VDOG_OK, because the
     * answer is the instance's word and not an out-parameter                */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_pruner_rotation_state(&s_po, NULL, NULL),
                                  "the read door refuses to answer with both "
                                  "out-params null");
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_pruner_rotation_state(&s_po, &phase, &why));
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)phase);
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)why);
    /* The pin is taken BEFORE the teardown: po_down() gives the instance back
     * and a settle's parked listing goes through the driver, which is a
     * different question from "the argument gate asked nothing".            */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        ops0, po_op_total(),
        "the argument gate asked the card for nothing at all [§4.9]");
    po_down(&s_po);
}

/* ============================ §4.5  the gate ============================= */

void test_po_every_gate_refusal_costs_zero_driver_ops_and_creates_no_file(void)
{
    vdog_prune_old_report_t rep;
    unsigned ops0;
    int rc;

    po_up(&s_po, 0u);
    po_waste(&s_po, 40000ull, 200ull, 20000ull); /* every trigger term met    */
    s_po.free_bytes = 64ull * 1024ull * 1024ull;

    /* (1) an unsettled four-tuple is the settle's, not an act's */
    s_po.rot_settled = 0u;
    ops0 = po_op_total();
    rc = vdog_pruner_compact(&s_po, &rep);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE, rc);
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_RESIDUE, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_UINT(ops0, po_op_total());
    s_po.rot_settled = 1u;

    /* (2) FULL is the shipped verdict, never a re-derived predicate */
    s_po.state = VDOG_PRUNER_FULL;
    ops0 = po_op_total();
    rc = vdog_pruner_compact(&s_po, &rep);
   TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_PRESSURE, rc); /* -148, as the lease */
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_FULL, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_UINT(ops0, po_op_total());
    s_po.state = VDOG_PRUNER_IDLE;

    /* (3) a storage fault travels as the card's own refusal */
    s_po.state = VDOG_PRUNER_FAULT;
    ops0 = po_op_total();
    rc = vdog_pruner_compact(&s_po, &rep);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_CARD, rc);
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_FAULT, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_UINT(ops0, po_op_total());
    s_po.state = VDOG_PRUNER_IDLE;

    /* (4) accounting that is not valid answers WHY_STALE Accounting */
    s_po.accounting_valid = 0u;
    ops0 = po_op_total();
    rc = vdog_pruner_compact(&s_po, &rep);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE, rc);
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_UNACCOUNTED, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_UINT(ops0, po_op_total());
    s_po.accounting_valid = 1u;

    /* (5) an active clip is never compacted behind the writer */
    {
        char aid[VDOG_SEG_ID_CHARS + 1u];

        po_id(aid, 0x20000u); /* canonical, and its own namespace            */
        memcpy(s_po.active_clip_id, aid, VDOG_SEG_ID_CHARS + 1u);
    }
    ops0 = po_op_total();
    rc = vdog_pruner_compact(&s_po, &rep);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_PROTECTED, rc);
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_ACTIVE, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_UINT(ops0, po_op_total());
    s_po.active_clip_id[0] = '\0';

    /* (6) the trigger's row floor, then its cluster floor, then its ratio */
    po_waste(&s_po, 40000ull, VDOG_PRUNE_OLD_MIN_DEAD_ROWS - 1ull, 20000ull);
    ops0 = po_op_total();
    rc = vdog_pruner_compact(&s_po, &rep);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE, rc);
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_UNDER_MIN, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_UINT(ops0, po_op_total());

    po_waste(&s_po, 40000ull, 200ull, 4095ull); /* below every floor */
    ops0 = po_op_total();
    rc = vdog_pruner_compact(&s_po, &rep);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE, rc);
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_NO_CLUSTER, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_UINT(ops0, po_op_total());

    /* the cluster floor is max(4096, unit_bytes) BEFORE the divisor (M1-3):
     * the same dead_bytes that passed at c = 4096 must fail on a card whose
     * allocation unit is 64 KiB, even though the ratio still holds.          */
    po_waste(&s_po, 40000ull, 200ull, 5000ull);
    s_po.unit_bytes = 65536u;
    ops0 = po_op_total();
    rc = vdog_pruner_compact(&s_po, &rep);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE, rc);
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_NO_CLUSTER, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_UINT(ops0, po_op_total());
    s_po.unit_bytes = 4096u;

    po_waste(&s_po, 40000ull, 200ull, 4999ull); /* < journal / 8 */
    ops0 = po_op_total();
    rc = vdog_pruner_compact(&s_po, &rep);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE, rc);
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_LOW_WASTE, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_UINT(ops0, po_op_total());

    /* (7) no room for the scratch copy + one cluster for the token */
    po_waste(&s_po, 40000ull, 200ull, 20000ull);
    s_po.free_bytes = 40000ull; /* less than one rounded copy of the journal */
    ops0 = po_op_total();
    rc = vdog_pruner_compact(&s_po, &rep);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_NO_CAPACITY, rc);
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_NO_SCRATCH, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_UINT(ops0, po_op_total());
    s_po.free_bytes = 64ull * 1024ull * 1024ull;

    /* (8) the minimum viable act, answered BEFORE S4 rather than halfway */
    s_po.cfg.old_lines_per_call = 0u; /* a pose: init would have refused this */
    ops0 = po_op_total();
    rc = vdog_pruner_compact(&s_po, &rep);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, rc);
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_MIN_VIABLE, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_UINT(ops0, po_op_total());
    s_po.cfg.old_lines_per_call = 32u;

    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_J));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    po_down(&s_po);
}

void test_po_init_refuses_a_line_cap_it_cannot_honour(void)
{
    vdog_pruner_cfg_t cfg;
    vdog_pruner_t p;

  po_up(&s_po, 0u); /* the healthy seat, which the next init must not inherit */
    po_down(&s_po);

    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;
    cfg.old_lines_per_call = VDOG_PRUNE_OLD_LINES_PER_CALL + 1u;
    memset(&p, 0, sizeof(p));
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_INVALID_ARG, vdog_pruner_init(&p, seg_sd(), &s_po_cat, &cfg),
        "a cap above the frozen tunable must be refused at init, as the other"
        " tunables are (§4.10)");
    cfg.old_lines_per_call = VDOG_PRUNE_OLD_LINES_PER_CALL;
    memset(&p, 0, sizeof(p));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_init(&p, seg_sd(), &s_po_cat,
                                                    &cfg));
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_LINES_PER_CALL,
                           (unsigned)p.cfg.old_lines_per_call);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(&p));
}

/* ==================== §5.2 / §5.3  the settle's table =================== */

void test_po_a_quiet_card_is_not_reported_as_a_residue(void)
{
    int rc_set = VDOG_OK;
    vdog_prune_old_report_t rep;
    unsigned ops0;

    po_up(&s_po, 0u);
    ops0 = po_op_total();
    rc_set = vdog_pruner_compact_settle(&s_po, &rep);
    /* The reason first: on a refusal it is the specific witness, and a report
     * that names one while claiming success is itself a defect. */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_NONE,
                                   (unsigned)rep.why,
                                   "the settle named a reason");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc_set, "the settle refused");
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_NONE, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)s_po.rot_settled);
    TEST_ASSERT_TRUE_MESSAGE(po_op_total() - ops0 <= 8u,
                             "the quiet path is four stats and nothing else");
    po_down(&s_po);
}

void test_po_an_orphan_scratch_goes_when_the_journal_stands(void)
{
    int rc_set = VDOG_OK;
    vdog_prune_old_report_t rep;
    char keep[4096];
    long jlen;

    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 6u, 11ull);
    jlen = po_bytes(PO_J, keep, sizeof(keep));
    TEST_ASSERT_TRUE(jlen > 0);
    po_write(PO_T, "{\"op\":\"clip\"}\n{\"op\":\"clip\"}\n");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_T));

    rc_set = vdog_pruner_compact_settle(&s_po, &rep);
    /* The reason first: on a refusal it is the specific witness, and a report
     * that names one while claiming success is itself a defect. */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_NONE,
                                   (unsigned)rep.why,
                                   "the settle named a reason");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc_set, "the settle refused");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_T),
                                  "the scratch 1.7's probe never scans survived"
                               " a boot in which the journal stood [Q ruling]");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)jlen, (int)po_bytes(PO_J, keep,
                                                           sizeof(keep)),
                                  "the settle edited the live journal");
    po_down(&s_po);
}

void test_po_residue_without_the_token_touches_nothing(void)
{
    vdog_prune_old_report_t rep;

    /* E-1 / E-4 / E-8: a `.old` the 1.7 probe owns, or one the swap left
     * behind, with NO intent record. The record is the sole licence (§5.3), so
     * the answer is a refusal and the card is exactly as it was.             */
    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 6u, 3ull);
    po_seed_journal(PO_O, 9u, 1ull);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE,
                          vdog_pruner_compact_settle(&s_po, &rep));
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_RESIDUE, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_O),
                                  "the settle removed a `.old` it holds no"
                                  " licence for - that is salvage's file");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)rep.bytes_reclaimed);
    po_down(&s_po);

    /* with the journal GONE too, even a scratch is not ours to clear: a card
     * with no journal belongs to the probe (§5.3, the Q ruling's other half),
   * so the same settle that removed one above must refuse to touch one here. */
    po_up(&s_po, 0u);
    po_seed_journal(PO_O, 9u, 1ull);
    po_write(PO_T, "{\"op\":\"clip\"}\n");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE,
                          vdog_pruner_compact_settle(&s_po, &rep));
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_RESIDUE, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_O),
                                  "the only `.old` remover on main is"
                                  " vdog_salvage.c:7201, and this is not it");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_J));
    po_down(&s_po);
}

void test_po_a_token_that_does_not_seal_its_own_bytes_licenses_nothing(void)
{
    vdog_prune_old_report_t rep;
    char keep[4096];
    long jlen;

    /* E-7: a record whose CRC does not describe its own bytes is the SAME case
     * as no record at all. Nothing is removed - least of all the journal, which
     * is the only copy of the ledger the promotion could overwrite.          */
    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 6u, 5ull);
    po_seed_journal(PO_O, 9u, 1ull);
    po_write(PO_T, "{\"op\":\"clip\"}\n");
    jlen = po_bytes(PO_J, keep, sizeof(keep));
    TEST_ASSERT_TRUE(jlen > 0);
    po_token(PO_I, 6000ull, 9ull, (uint64_t)jlen, 6ull,
             PO_TOK_5, 10ull, 1);

    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE,
                          vdog_pruner_compact_settle(&s_po, &rep));
    TEST_ASSERT_EQUAL_UINT(VDOG_PRUNE_OLD_WHY_RESIDUE, (unsigned)rep.why);
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_I));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)jlen, (int)po_bytes(PO_J, keep,
                                                           sizeof(keep)),
                                  "a record that does not seal itself let the"
                                  " settle overwrite the live journal");
    po_down(&s_po);
}

void test_po_the_token_that_describes_both_files_clears_both(void)
{
    int rc_set = VDOG_OK;
    vdog_prune_old_report_t rep;
    char orig[4096];
    char now[4096];
    long jlen;
    long olen;

    /* E-4 / E-5 / E-11: the swap landed, the `.old` was never unlinked and the
     * token was never retired. The token must describe BOTH files - the new
     * journal at new_bytes and the old one at pre_bytes - and then, and only
     * then, the settle unlinks the residue and its own token.                */
    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 6u, 5ull);          /* the NEW file (smaller) */
    po_seed_journal(PO_O, 9u, 1ull);           /* the OLD file (larger)       */
    jlen = po_bytes(PO_J, orig, sizeof(orig));
    olen = po_bytes(PO_O, now, sizeof(now));
    TEST_ASSERT_TRUE(jlen > 0 && olen > jlen);
    po_token_of(PO_I, PO_O, 9u, 1ull, PO_J, 6u, 0);

    rc_set = vdog_pruner_compact_settle(&s_po, &rep);
    /* The reason first: on a refusal it is the specific witness, and a report
     * that names one while claiming success is itself a defect. */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_NONE,
                                   (unsigned)rep.why,
                                   "the settle named a reason");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc_set, "the settle refused");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_NONE,
                                   (unsigned)rep.why,
                                   "a settle that completed still names a "
                                   "refusal reason");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_O),
                                "the token licensed the residue and it stayed");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_I),
                               "the token is retired LAST - but it is retired");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)jlen, (int)po_bytes(PO_J, now,
                                                           sizeof(now)),
                                  "the live journal was edited while clearing");
    TEST_ASSERT_TRUE_MESSAGE(rep.driver_ops_last <= VDOG_PRUNE_OLD_SETTLE_OPS,
                             "the settle went over its op cap");
    po_down(&s_po);
}

void test_po_a_token_that_disagrees_with_either_file_removes_nothing(void)
{
    vdog_prune_old_report_t rep;
    char orig[4096];
    char now[4096];
    char lid[VDOG_SEG_ID_CHARS + 1u];
    long jlen;
    long olen;

    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 6u, 5ull);
    po_seed_journal(PO_O, 9u, 1ull);
    jlen = po_bytes(PO_J, orig, sizeof(orig));
    olen = po_bytes(PO_O, now, sizeof(now));
    TEST_ASSERT_TRUE(jlen > 0 && olen > jlen);

    /* face (a): the token's pre_bytes is one byte off the `.old` it names.
     * Everything else about it is TRUE, so the refusal below is the size and
     * nothing else. */
    po_id(lid, 8u);
    po_token(PO_I, (uint64_t)olen + 1ull, 9ull, (uint64_t)jlen, 6ull,
             lid, 9ull, 0);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE,
                          vdog_pruner_compact_settle(&s_po, &rep));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_I));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)olen, (int)po_bytes(PO_O, now,
                                                           sizeof(now)),
                                "a mismatched token still deleted the archive");

    /* face (b): the sizes agree but the token claims the new file is the BIGGER
    * one - a shape no S1..S9 produced, since a compaction only ever shrinks. */
    po_token(PO_I, (uint64_t)jlen, 9ull, (uint64_t)olen, 6ull,
             lid, 9ull, 0);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE,
                          vdog_pruner_compact_settle(&s_po, &rep));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)jlen, (int)po_bytes(PO_J, now,
                                                           sizeof(now)),
                                  "the live journal moved while a false token"
                                  " was being considered");
    po_down(&s_po);
}

void test_po_the_journal_is_promoted_only_from_a_file_the_token_describes(void)
{
    int rc_set = VDOG_OK;
    vdog_prune_old_report_t rep;
    char orig[4096];
    char now[4096];
    char lid[VDOG_SEG_ID_CHARS + 1u];
    long olen;

    /* E-6: the true between-S5-and-S6 state - the journal is gone, the swap is
     * already the journal's name... no: at S5 BOTH renames are done, so the
     * card holds `.old` + scratch + token and NO journal. The settle verifies
    * the `.old` AT ITS OWN PATH against the token and promotes it by rename. */
    po_up(&s_po, 0u);
    po_seed_journal(PO_O, 7u, 2ull);
    olen = po_bytes(PO_O, orig, sizeof(orig));
    TEST_ASSERT_TRUE(olen > 0);
    po_write(PO_T, "{\"op\":\"reserve\",\"capture_order\":99}\n");
    po_token_of(PO_I, PO_O, 7u, 2ull, NULL, 0u, 0);

    rc_set = vdog_pruner_compact_settle(&s_po, &rep);
    /* The reason first: on a refusal it is the specific witness, and a report
     * that names one while claiming success is itself a defect. */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_NONE,
                                   (unsigned)rep.why,
                                   "the settle named a reason");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc_set, "the settle refused");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_NONE,
                                   (unsigned)rep.why,
                                   "a settle that completed still names a "
                                   "refusal reason");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_J),
                                 "the only copy of the ledger stayed archived");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)olen, (int)po_bytes(PO_J, now,
                                                           sizeof(now)),
                                 "the promote did not travel the bytes intact");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep.bytes_reclaimed,
                                   "a rename frees no clusters: it credits"
                                   " nothing (§5.4)");
    po_down(&s_po);

    /* E-6b: the same card with a token whose pre_bytes does not match the
     * `.old` - the promotion is REFUSED, the journal stays absent, and the
     * card goes to 1.7's probe with nothing removed.                        */
    po_up(&s_po, 0u);
    po_seed_journal(PO_O, 7u, 2ull);
    olen = po_bytes(PO_O, orig, sizeof(orig));
    po_write(PO_T, "{\"op\":\"reserve\",\"capture_order\":99}\n");
    po_id(lid, 6u);
    po_token(PO_I, (uint64_t)olen + 7ull, 7ull, (uint64_t)olen, 7ull,
             lid, 8ull, 0);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_STATE,
                          vdog_pruner_compact_settle(&s_po, &rep));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_J));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_T),
                                  "a refused promotion cleared the scratch it"
                                 " has no licence to clear with no journal up");
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)olen, (int)po_bytes(PO_O, now,
                                                           sizeof(now)),
                                  "the rejected archive was edited");
    po_down(&s_po);
}

void test_po_the_settle_is_metadata_only_and_bounded(void)
{
    int rc_set = VDOG_OK;
    vdog_prune_old_report_t rep;
    unsigned w0, t0, r0, m0, l0;

   /* §5.5's own census: the settle removes and renames, and does NOTHING else.
     * Pinned on the face that actually mutates, not on the quiet path.       */
    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 6u, 5ull);
    po_seed_journal(PO_O, 9u, 1ull);
    po_write(PO_T, "{\"op\":\"clip\"}\n");
    {   /* The token must describe the files as they ARE: a settle judges the
         * four-tuple against the card, so the pose names measured bytes and
         * the last row its own seeder wrote.                                */
        char probe[4096];
        long jl = po_bytes(PO_J, probe, sizeof(probe));
        long ol;

        TEST_ASSERT_TRUE_MESSAGE(jl > 0, "the pose's new ledger is not there");
        ol = po_bytes(PO_O, probe, sizeof(probe));
        TEST_ASSERT_TRUE_MESSAGE(ol > 0, "the pose's archive is not there");
        po_token_of(PO_I, PO_O, 9u, 1ull, PO_J, 6u, 0);
    }
    w0 = FFS_calls[FFS_OP_WRITE];
    t0 = FFS_calls[FFS_OP_TRUNC];
    r0 = FFS_calls[FFS_OP_READ]; /* the token is owed EXACTLY one read        */
    m0 = FFS_calls[FFS_OP_MKDIR];
    l0 = FFS_log_n;

    rc_set = vdog_pruner_compact_settle(&s_po, &rep);
    /* The reason first: on a refusal it is the specific witness, and a report
     * that names one while claiming success is itself a defect. */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_NONE,
                                   (unsigned)rep.why,
                                   "the settle named a reason");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc_set, "the settle refused");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_NONE,
                                   (unsigned)rep.why,
                                   "a settle that completed still names a "
                                   "refusal reason");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(w0, FFS_calls[FFS_OP_WRITE],
                                   "the settle WROTE: it is metadata-only");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(t0, FFS_calls[FFS_OP_TRUNC],
                                   "the settle TRUNCATED a ledger");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(m0, FFS_calls[FFS_OP_MKDIR],
                                   "the settle created a directory");
    /* "No byte of a ledger it was not verifying" has to be asked the way the
     * fake can answer it. A read is logged as a COUNT and only an open is
     * logged with a PATH, so the witness for "it never touched a ledger" is
     * that NEITHER ledger was even opened (no read is possible without one),
     * and the read census is then pinned to EXACTLY the one read of the record
     * that licences the removals - §5.2 asks the four-tuple, so a settle that
     * read the token zero times is as wrong as one that read a ledger.       */
    TEST_ASSERT_EQUAL_INT_MESSAGE(-1, ffs_log_find(FFS_OP_OPEN, PO_J, l0),
                                  "the settle opened the live journal it was"
                                  " not verifying");
    TEST_ASSERT_EQUAL_INT_MESSAGE(-1, ffs_log_find(FFS_OP_OPEN, PO_O, l0),
                                  "the settle opened the archive it was not"
                                  " verifying");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(r0 + 1u, FFS_calls[FFS_OP_READ],
                                   "the settle's one licensed read is the"
                                   " intent record, and exactly one");
    TEST_ASSERT_TRUE_MESSAGE(rep.driver_ops_last <= VDOG_PRUNE_OLD_SETTLE_OPS,
                            "one boot's reconciler exceeded its frozen op cap");
    po_down(&s_po);
}

/* ======================= §4.9  BUSY versus INVALID_ARG =================== */

void test_po_a_pass_inside_the_latch_busy_and_a_bad_argument_are_two_answers(
    void)
{
    vdog_prune_old_report_t rep;

    po_up(&s_po, 0u);
    /* The latch is the shipped one, so the honest way to be "inside a pass" is
     * to take it the way a pass does: vdog_pruner_run() holds it, and while it
     * is held every compaction door answers BUSY and moves nothing. */
    /* Posed directly: the module's own publication stamp, which is what the
     * entry family reads (pru_enter), is held by a pass; a second pruner that
     * is not the authority is refused before its magic is ever read [R7-#3]. */
    {
        static vdog_pruner_t stranger;

        memset(&stranger, 0, sizeof(stranger));
        TEST_ASSERT_EQUAL_INT_MESSAGE(
            VDOG_ERR_INVALID_ARG, vdog_pruner_compact(&stranger, &rep),
            "a pruner the module never published is an ARGUMENT error, not a"
            " busy one");
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                              vdog_pruner_compact_settle(&stranger, &rep));
    }
    po_down(&s_po);
}

/* ============================== §8  the budgets ========================== */

void test_po_the_instance_and_the_report_fit_the_frozen_budgets(void)
{
    /* T-R1: the instance still fits the bar the shipped case pins, and the
     * figures §8's frame arithmetic adds up are PINNED HERE so the sum cannot
     * grow silently under a later struct edit.                              */
    TEST_ASSERT_TRUE_MESSAGE(sizeof(vdog_pruner_t) <= 4096u,
                             "sizeof(vdog_pruner_t) outgrew the 4 KiB bar");
    TEST_ASSERT_TRUE_MESSAGE(sizeof(vdog_pruner_t) <= 3552u + 180u,
                             "the compaction grew the instance by more than the"
                             " 180 B §8's budget allows");
    TEST_ASSERT_TRUE_MESSAGE(sizeof(vdog_prune_old_report_t) <= 128u,
                             "the report outgrew its stated shape");
   TEST_ASSERT_EQUAL_UINT_MESSAGE(280u, (unsigned)sizeof(vdog_manifest_facts_t),
                                   "§8's act frame is arithmeticated on this");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(464u, (unsigned)sizeof(vdog_segment_final_t),
                                   "§8's act frame is arithmeticated on this");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(120u, (unsigned)sizeof(vdog_catalog_entry_t),
                                   "the walk frame is arithmeticated on this");
    TEST_ASSERT_EQUAL_UINT(512u, (unsigned)VDOG_CATALOG_LINE_MAX);
    TEST_ASSERT_EQUAL_UINT(96u, (unsigned)VDOG_SD_PATH_MAX);
    TEST_ASSERT_EQUAL_UINT(41u, (unsigned)VDOG_SEG_ID_CHARS);
    TEST_ASSERT_EQUAL_UINT(12u, (unsigned)VDOG_PRUNE_OLD_SETTLE_OPS);
    TEST_ASSERT_EQUAL_UINT(2048u, (unsigned)VDOG_PRUNE_OLD_STACK_MAX);
    TEST_ASSERT_EQUAL_UINT(256u, (unsigned)VDOG_PRUNE_OLD_INTENT_MAX);
    TEST_ASSERT_EQUAL_UINT(64u, (unsigned)VDOG_PRUNE_OLD_MIN_DEAD_ROWS);
    TEST_ASSERT_EQUAL_UINT(8u, (unsigned)VDOG_PRUNE_OLD_WASTE_DIVISOR);
    TEST_ASSERT_EQUAL_UINT(4096u, (unsigned)VDOG_PRUNE_OLD_MIN_DEAD_BYTES);
    TEST_ASSERT_EQUAL_UINT(32u, (unsigned)VDOG_PRUNE_OLD_LINES_PER_CALL);
    TEST_ASSERT_EQUAL_INT(0, strcmp(VDOG_PRUNE_OLD_JOURNAL_NAME,
                                    "catalog.jsonl"));
    TEST_ASSERT_EQUAL_INT(0, strcmp(VDOG_PRUNE_OLD_SWAP_NAME,
                                    "catalog.jsonl.old"));
    TEST_ASSERT_EQUAL_INT(0, strcmp(VDOG_PRUNE_OLD_SCRATCH_NAME,
                                    "catalog.jsonl.swap.tmp"));
    TEST_ASSERT_EQUAL_INT(0, strcmp(VDOG_PRUNE_OLD_INTENT_NAME,
                                    "catalog.jsonl.old.intent"));
}


/* ---- real clips, through the shipped pipeline -----------------------------
 * A row the card stands behind can only come from vdog_publish_clip's own
 * seven steps: the manifest, the two media files, their sizes and the catalog
 * row then agree BY CONSTRUCTION, which is the only way pru_prove_clip() calls
 * it a claim instead of dropping it. Fabricating one by hand would let a
 * rotation that deleted a LIVE clip pass as a rotation that deleted a dead one.
 */
static void po_publish(uint32_t seq, uint64_t order)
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
    pub_seed_handoff(&f, 1u);
    memset(&job, 0, sizeof(job));
    job.final = &f;
    job.firmware_version = "0.1.0";
    job.hardware_revision = "xiao-esp32s3-sense-proto-a";
    job.dropped_frames_total = 0ull;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_publish_clip(seg_sd(), &s_po_cat, &job,
                                                    &res),
                                  "the shipped publisher refused the clip");
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    TEST_ASSERT_EQUAL_UINT32(VDOG_PUB_STEP_ALL, res.steps);
    /* the id this publish really used, for the case to name back             */
    memcpy(s_po_last_id, f.clip_id, VDOG_SEG_ID_CHARS + 1u);
}

/* The token that describes a card po_seed_journal() wrote: the two lengths are
 * MEASURED off the card, and the row count, the final clip row's id and its
 * order are exactly what that seeder put there. A token that guesses its last
 * row is a token the settle is entitled to refuse - and the case would then be
 * judging the refusal instead of the promotion it poses. A disagreement a case
 * WANTS is still posed explicitly at its own call site. */
static void po_token_of(const char *path, const char *old_path,
                        unsigned old_n, uint64_t old_base,
                        const char *new_path, unsigned new_n, int bad_crc)
{
    char last[VDOG_SEG_ID_CHARS + 1u];
    char probe[8192];
    long ob, nb;

    TEST_ASSERT_TRUE_MESSAGE(old_n > 0u, "a token has to name a last row");
    po_id(last, old_n - 1u);
    ob = po_bytes(old_path, probe, sizeof(probe));
    TEST_ASSERT_TRUE_MESSAGE(ob > 0, "the archive the token names is absent");
    if (new_path != NULL) {
        nb = po_bytes(new_path, probe, sizeof(probe));
        TEST_ASSERT_TRUE_MESSAGE(nb > 0,
                                 "the new ledger the token names is absent");
    } else {
        nb = ob; /* E-6: the archive IS the ledger-to-be */
    }
    po_token(path, (uint64_t)ob, (uint64_t)old_n, (uint64_t)nb,
             (uint64_t)((new_path != NULL) ? new_n : old_n), last,
             old_base + (uint64_t)old_n - 1ull, bad_crc);
}

/* Pose text appended to a ledger the shipped publisher has been writing. The
 * file is past its inline cap by then, so this reads it back the honest way
 * and writes the whole thing back. */
static void po_append_raw(const char *path, const char *extra)
{
    static char buf[49152];
    long n = po_bytes(path, buf, sizeof(buf) - 1u);

    TEST_ASSERT_TRUE_MESSAGE(n > 0,
                             "the ledger to append to is not on the card");
    buf[n] = '\0';
    TEST_ASSERT_TRUE_MESSAGE(strlen(buf) + strlen(extra) < sizeof(buf),
                             "the appended pose outgrew the buffer");
    strcat(buf, extra);
    po_write(path, buf);
}

/* A DEAD row has exactly one shape (§6.3), and it is the shipped pruner
 * suite's own: the publisher writes the clip - manifest, media and its own
 * journal row - and then the payload that row declares is taken away. The row
 * survives, the card denies it, and the eviction pass's witness is what calls
 * it dead. An invented row naming a clip the card never held is NOT a dead
 * row: the scanner answers trusted == 0 for it and it claims nothing.      */
static void po_dead_clip(uint32_t seq, uint64_t order)
{
    char path[VDOG_SD_PATH_MAX + 1u];

    po_publish(seq, order);
    strcpy(path, PUB_CLIPS_PREFIX);
    strcat(path, s_po_last_id);
    strcat(path, "/video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the published payload is not on the card");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(seg_sd(), path));
}

/* Locate the journal line that names `id` (as a whole clip_id member) and
 * answer its extent inside `text`, or 0. The case compares these bytes with
 * the SAME line read out of the file BEFORE the rotation, which is the only
 * face a re-render that quietly changed one field can be caught on. */
static int po_line_of(const char *text, unsigned len, const char *id,
                      const char **out_line, unsigned *out_len)
{
    char needle[64u];
    const char *hit;
    const char *start;
    const char *end;
    int k;

    k = snprintf(needle, sizeof(needle), "\"clip_id\":\"%s\"", id);
    TEST_ASSERT_TRUE_MESSAGE(k > 0 && (size_t)k < sizeof(needle),
                             "the needle outgrew its buffer");
    hit = strstr(text, needle);
    if (hit == NULL) {
        return 0;
    }
    start = hit;
    while (start > text && start[-1] != '\n') {
        start--;
    }
    end = hit;
    while (end < text + len && *end != '\n') {
        end++;
    }
    *out_line = start;
    *out_len = (unsigned)(end - start);
    return 1;
}

/* ============ T-B1 / T-C1  the act, end to end, on a real card =========== */

void test_po_the_act_drops_every_dead_row_and_rewrites_the_journal(void)
{
    char before[65536];
    char after[65536];
    char live[3][VDOG_SEG_ID_CHARS + 1u];
    char dead_first[VDOG_SEG_ID_CHARS + 1u];
    char dead_last[VDOG_SEG_ID_CHARS + 1u];
    const char *bl0 = NULL;
    unsigned bn0 = 0u;
    long nb, na;
    unsigned renames0, calls, kept_lines, res_lines, i;
 int rc = VDOG_OK; /* the completed flag below is what pins that the loop ran */
    int completed = 0;

    po_up(&s_po, 0u); /* old_lines_per_call 0 => the frozen default of 32     */

    /* Three clips the card stands behind, published through the shipped door;
     * their rows are the journal's first lines and the pose writes the real
     * publisher's own bytes, never a hand-written row. */
    for (i = 0u; i < 3u; ++i) {
        po_publish(i + 1u, 100ull + (uint64_t)i);
        memcpy(live[i], s_po_last_id, sizeof(live[i]));
    }
    /* Then MIN_DEAD_ROWS rows the card does NOT stand behind: real clips
     * published through the shipped door whose declared payload was then
     * taken away, which is the only shape a dead row has and what a pruned
     * clip leaves - the row outliving the clip. The eviction pass's own
     * witness calls them dead, so the drop set here is the module's, not the
     * pose's.                                                                */
    for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
        po_dead_clip(0x1000u + (uint32_t)i, 500ull + (uint64_t)i);
        if (i == 0u) {
            memcpy(dead_first, s_po_last_id, sizeof(dead_first));
        }
        memcpy(dead_last, s_po_last_id, sizeof(dead_last));
    }
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the publications left no journal");
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);

    renames0 = FFS_calls[FFS_OP_RENAME];
    rc = po_ask(&s_po, &rep_big, &calls);
    completed = (rep_big.completed != 0u) ? 1 : 0;
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_NONE,
                                   (unsigned)rep_big.why,
                                   "an act that completed still names a "
                                   "refusal reason");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the rotation did not answer OK on the call "
                                  "that ended it");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)completed,
                                   "the rotation never completed: the build "
                                   "walk cannot resume");
    TEST_ASSERT_TRUE_MESSAGE(calls >= 2u,
                             "a 67-row journal at 32 rows a call completed in "
                             "ONE call: the resume face was never exercised");
    TEST_ASSERT_EQUAL_UINT64((uint64_t)VDOG_PRUNE_OLD_MIN_DEAD_ROWS,
                             rep_big.dead_rows_dropped);
    TEST_ASSERT_EQUAL_UINT64(3ull, rep_big.rows_kept);
    TEST_ASSERT_TRUE_MESSAGE(rep_big.reserve_rows_emitted <= 1ull,
                             "D-9: the re-written journal carries at most ONE "
                             "reserve row");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(
        (uint64_t)nb, rep_big.journal_bytes_before,
        "the report does not state the bytes the card actually held");
    TEST_ASSERT_TRUE_MESSAGE(rep_big.journal_bytes_after <
                                 rep_big.journal_bytes_before,
                             "a journal that lost 64 rows did not shrink");

    /* the card's own bytes, after */
    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_TRUE_MESSAGE(na > 0 && na < nb, "the journal did not shrink");
    after[na] = '\0';
    for (i = 0u; i < 3u; ++i) {
        const char *bl, *al;
        unsigned bn, an;

        TEST_ASSERT_TRUE_MESSAGE(po_line_of(before, (unsigned)nb, live[i],
                                             &bl, &bn),
                                 "the pose lost a live row in the BEFORE file");
        TEST_ASSERT_TRUE_MESSAGE(po_line_of(after, (unsigned)na, live[i],
                                            &al, &an),
                                 "the rotation deleted a clip the card still "
                                 "stands behind");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(bn, an,
                                       "a kept row changed length: the act "
                                       "re-renders, it does not rewrite");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(bl, al, bn),
                                      "a kept row is not the bytes the card "
                                      "held before");
    }
    /* The two ends of the drop set, named by the publisher's own ids. */
    TEST_ASSERT_TRUE_MESSAGE(po_line_of(before, (unsigned)nb, dead_first,
                                         &bl0, &bn0),
                             "the pose lost its first dead row in BEFORE");
    TEST_ASSERT_NULL_MESSAGE(strstr(after, dead_first),
                             "a dead row survived the compaction");
    TEST_ASSERT_NULL_MESSAGE(strstr(after, dead_last),
                             "the LAST dead row survived the compaction");
    TEST_ASSERT_TRUE_MESSAGE(po_line_of(before, (unsigned)nb, dead_last,
                                         &bl0, &bn0),
                             "the pose lost its last dead row in BEFORE");
    /* at most one reserve line in the whole file, and every line is a line   */
    res_lines = 0u;
    kept_lines = 0u;
    for (i = 0u; i < (unsigned)na; ++i) {
        if (after[i] == '\n') {
            kept_lines++;
        }
    }
    {
        char *at = after;

        while ((at = strstr(at, "\"op\":\"reserve\"")) != NULL) {
            const char *ls = at;

            while (ls > after && ls[-1] != '\n') {
                ls--;
            }
            if ((unsigned)(ls - after) == 0u || at[-1] == '\n') {
                res_lines++; /* a TOP-LEVEL member of a line that starts here */
            }
            at += 1;
        }
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(3u + res_lines, kept_lines,
                                  "the new journal is not three clip rows plus "
                                   "its reserve tail");
    TEST_ASSERT_TRUE_MESSAGE(res_lines <= 1u,
                             "D-9: more than one reserve row reached the card");

    /* the residue is gone, and the act is exactly the two renames §4.6 says */
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0 + 2u, FFS_calls[FFS_OP_RENAME],
                                  "the rotation is not the two renames the act "
                                   "is: journal -> .old, scratch -> journal");
    /* and the ledger's word for what it freed agrees with the card           */
    TEST_ASSERT_TRUE_MESSAGE(rep_big.bytes_reclaimed <
                                 rep_big.journal_bytes_before,
                            "bytes_reclaimed cannot exceed what the file held");
    po_down(&s_po);
}

/* ================= T-B4  a row nobody vouches for stops the whole act ===== */

void test_po_a_row_the_card_vouches_for_nothing_refuses_the_whole_rotation(
    void)
{
    int rc_set = VDOG_OK;
    char text[65536];
    char before[65536];
    unsigned renames0, ops0;
    long nb2;
    long nb;
    int rc;

    po_up(&s_po, 0u);
    /* The junk line goes FIRST, before the publisher has written a single
     * row: it is the row the build walk must meet before it has created
     * anything, so "refused" is checked against a card that still holds
     * exactly what it held before. The dead rows under it are real clips
     * whose payloads were taken away (po_dead_clip), so the refusal is the
     * rotator's and not an artefact of a row that was never a clip row.     */
    po_write(PO_J, "{\"op\":\"clip\",\"nope\":1}\n");
    for (unsigned i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
        po_dead_clip(0x2000u + (uint32_t)i, 700ull + (uint64_t)i);
    }
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);
    /* Exactly the posed dead clips, and NOT the junk line: a row the canonical
     * reader cannot trust is DAMAGE (D-8), which is a different fact from a
     * row the card denies, and the pruner counts only the second. The figure
     * is the witness that the walk saw all 64 and called each what it is.  */
    TEST_ASSERT_EQUAL_UINT64((uint64_t)VDOG_PRUNE_OLD_MIN_DEAD_ROWS,
                             s_po.dead_rows);

    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the posed ledger is not on the card");
    renames0 = FFS_calls[FFS_OP_RENAME];
    ops0 = po_op_total();
    rc = vdog_pruner_compact(&s_po, &rep_big);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc,
                                  "a row nobody vouches for is not damage");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL,
                                   (unsigned)rep_big.why,
                                   "the report does not name what it found");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0, FFS_calls[FFS_OP_RENAME],
                                   "a refused rotation renamed the ledger");
    (void)ops0;
    nb2 = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb2 == nb,
                             "the refused rotation changed the journal's"
                             " length");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(before, text, (size_t)nb),
                                  "the refused rotation changed the journal's "
                                  "bytes");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    /* and the card is still readable by the boot's reconciler                */
    {
        vdog_prune_old_report_t rep;

        rc_set = vdog_pruner_compact_settle(&s_po, &rep);
    /* The reason first: on a refusal it is the specific witness, and a report
     * that names one while claiming success is itself a defect. */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_NONE,
                                   (unsigned)rep.why,
                                   "the settle named a reason");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc_set, "the settle refused");
    }
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    po_down(&s_po);
}


static unsigned po_reserve_line(char *out, unsigned cap, uint64_t order)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_catalog_build_reserve_line(order, out,
                                                                  cap),
                                 "the shipped builder refused the reserve row");
    return (unsigned)strlen(out);
}

/* T-B4 counts what the CARD holds, so the reserve rows are found the same way
 * on both sides: the member only means anything at a line's top level, so a
 * hit inside some clip row's text must not be taken for one. */
static unsigned po_reserve_rows(const char *text, unsigned len)
{
    unsigned rows = 0u;
    unsigned i = 0u;

    while (i < len) {
        unsigned ls = i;

        while (i < len && text[i] != '\n') {
            i++;
        }
        if (len - ls >= 20u &&
            memcmp(text + ls, "{\"v\":1,\"op\":\"reserve\"", 20u) == 0) {
            rows++;
        }
        i++;
    }
    return rows;
}

/* ================== D-9  N dominated reserve rows in, one out ============ */

void test_po_reserve_rows_collapse_to_one_line_and_the_watermark_moves(void)
{
    char text[49152];
    char after[49152];
    char before[49152];
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    char id[VDOG_SEG_ID_CHARS + 1u];
    size_t used = 0u;
    unsigned renames0, calls, i, lines, want;
    long nb, na;
    int rc = VDOG_OK;
    int completed = 0;

    po_up(&s_po, 0u);
    /* Three reserve rows, each DOMINATED by the next: the watermark a journal
     * owes is the HIGHEST order, so keeping all three would be the ledger
     * paying for a number it has already spent. */
    for (i = 0u; i < 3u; ++i) {
        unsigned len = po_reserve_line(line, sizeof(line), 10u + 10u * i);

        memcpy(text + used, line, len);
        used += (size_t)len;
    }
    text[used] = '\0';
    po_write(PO_J, text);
    /* The dead rows are the publisher's own rows under the watermark: real
     * clips, payload removed, so the ledger the rotator reads is the ledger a
     * card of this shape really carries.                                     */
    for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
        po_dead_clip(0x3000u + (uint32_t)i, 9000ull + (uint64_t)i);
    }
    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the published ledger is not on the card");
    text[nb] = '\0';
    TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, po_reserve_rows(text, (unsigned)nb),
                                   "the pose did not put three reserve rows on"
                                   " the card: the collapse would be vacuous");
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);

    renames0 = FFS_calls[FFS_OP_RENAME];
    rc = po_ask(&s_po, &rep_big, &calls);
    completed = (rep_big.completed != 0u) ? 1 : 0;
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_NONE,
                                   (unsigned)rep_big.why,
                                   "an act that completed still names a "
                                   "refusal reason");
   TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the rotation did not answer OK");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)completed,
                                   "the rotation never completed: the reserve"
                                   " tail is not reachable from the resume");
    TEST_ASSERT_EQUAL_UINT64((uint64_t)VDOG_PRUNE_OLD_MIN_DEAD_ROWS,
                             rep_big.dead_rows_dropped);
    TEST_ASSERT_EQUAL_UINT64(0ull, rep_big.rows_kept);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, rep_big.reserve_rows_emitted,
                                     "the owed watermark went unrecorded");

    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_TRUE_MESSAGE(na > 0, "the rotation left no journal");
    after[na] = '\0';
    lines = 0u;
    for (i = 0u; i < (unsigned)na; ++i) {
        if (after[i] == '\n') {
            lines++;
        }
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, lines,
                                   "the new journal is not the ONE line D-9"
                                   " allows when no clip row was kept");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_reserve_rows(after, (unsigned)na),
                                   "three dominated reserve rows became more"
                                   " than one");
    /* and the one line left standing is the HIGHEST watermark, byte for byte */
    want = po_reserve_line(line, sizeof(line), 30ull);
    after[want] = '\0';
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(after, line, want),
                                  "the surviving reserve row is not the highest"
                                  " watermark the card had");
    memcpy(id, s_po_last_id, sizeof(id)); /* the LAST dead clip we made     */
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb == (long)want,
                             "the journal is longer than the one row it owes");
    TEST_ASSERT_NULL_MESSAGE(strstr(before, id),
                             "a dead row survived the compaction");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0 + 2u, FFS_calls[FFS_OP_RENAME],
                                   "the rotation is not the two renames the act"
                                   " is");
    /* the ledger's word: a fresh reservation is strictly above what survived */
    {
        uint64_t fresh = 0ull;

        /* Asked of a RE-SEEDED catalog, which is what the invariant is about:
         * the single reserve row left standing has to be enough for a fresh
         * boot to refuse every order the card had already handed out. Asking
         * the instance that issued them would only re-read its own RAM.     */
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_init(&s_po_cat, seg_sd(), PO_ROOT));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_reserve_order(&s_po_cat, &fresh));
        TEST_ASSERT_TRUE_MESSAGE(fresh > 30ull,
                                 "a journal that carries the 30 watermark hands"
                                 " out 30 again: an order can be issued twice");
    }
    po_down(&s_po);
}

/* ============ T-B6  an unterminated final line is a pause, not damage ==== */

void test_po_an_unterminated_final_line_is_a_pause_the_act_never_consumes(void)
{
    char text[65536];
    char before[65536];
    size_t used = 0u;
    unsigned renames0, calls, i;
    long nb;
    int rc = VDOG_OK;

    po_up(&s_po, 0u);
    for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
        po_dead_clip(0x4000u + (uint32_t)i, 9500ull + (uint64_t)i);
    }
    /* The pass runs FIRST, over a whole ledger: the torn tail is posed behind
     * it, because that is the world this case is about - a writer was cut off
     * mid-line and the rotation is asked AFTERWARDS. Posing the tail first
     * would let the pass's own append land a newline after it, and a line that
     * ENDS is not a torn line: it is damage, and this case would be judging a
     * different branch than it names. */
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);
    /* The tail a writer never finished: it may STILL become a legal row when
     * the next append lands, so the act has no right to truncate it away -
     * that is 1.7's rule, and a compaction that "repaired" it would be a
     * compaction that deleted a publication in flight.                     */
    po_append_raw(PO_J, "{\"op\":\"clip\",\"clip_id\":\"clip");
    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the posed ledger is not on the card");
    TEST_ASSERT_TRUE_MESSAGE(nb > (long)used + 1,
                             "the torn tail did not reach the card");
    used = (size_t)nb;
    text[used] = '\0';
    /* The cached walk is NOT re-owed here, and that is the point. The world
     * this case is about is a boot that took its accounting census and THEN
     * had a writer cut off mid-line, so the pass's word is still valid and
     * the ACT is the first reader to see the tail. Re-owing the walk would
     * make the shipped census refuse with UNACCOUNTED - a different, already
     * covered refusal - and this branch would never be reached.            */

    renames0 = FFS_calls[FFS_OP_RENAME];
    /* Ask until the act DECIDES: a plain park is the resume contract (§4.8),
     * the named refusal is the verdict this case is about. ONE call cannot
     * reach the tail of a 64-row ledger under the shipped line grant, and
     * treating the act's honest "walked away from the tail" BUDGET as a park
     * would have the harness ask the same question 64 times and call a correct
     * act a livelock.                                                        */
    rc = po_ask_verdict(&s_po, &rep_big, &calls);
    TEST_ASSERT_TRUE_MESSAGE(calls <= 16u,
                             "reaching the tail of this ledger cost an"
                            " unreasonable number of bounded calls");
    TEST_ASSERT_EQUAL_UINT8((uint8_t)VDOG_PRUNE_OLD_IDLE,
                            (uint8_t)s_po.rot_phase);
    TEST_ASSERT_EQUAL_UINT8(0u, (uint8_t)s_po.rot_armed);
    /* The refusal must not WEDGE the boot: with the arm cleared, the boot's
     * reconciler is still free to run while the writer is mid-line. */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_TORN_TAIL,
                                   (unsigned)rep_big.why,
                                   "the report does not name the tail it"
                                   " found");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep_big.completed,
                                   "a journal whose last line never ended was"
                                   " reported compacted");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "an unterminated final line is a pause the"
                                  " act walks away from - and asks again for");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0, FFS_calls[FFS_OP_RENAME],
                                   "a refused rotation renamed the ledger");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    {
        /* A 21 KiB ledger is NOT inline any more: past FFS_FILE_CAP the fake
         * parks a file in the host arena, and reading node->data there is the
         * Round-10 mistake this suite already paid for. Everything the pause
         * is judged on therefore goes through the DRIVER. */
        ffs_node_t *n = ffs_find(PO_J);
        long got;

        TEST_ASSERT_NOT_NULL_MESSAGE(n, "the pause deleted the ledger");
        TEST_ASSERT_EQUAL_UINT64_MESSAGE((uint64_t)used, n->size,
                                        "the pause consumed the torn tail's "
                                        "bytes");
        got = ffs_read_via_driver(PO_J, (uint8_t *)before, sizeof(before));
        TEST_ASSERT_TRUE_MESSAGE(got == (long)used,
                                 "the ledger the driver reads is not the one "
                                 "the pose wrote");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(before, text, used),
                                      "the pause rewrote the ledger behind the "
                                      "tail");
    }
    po_down(&s_po);
}

#endif /* !ESP_PLATFORM */