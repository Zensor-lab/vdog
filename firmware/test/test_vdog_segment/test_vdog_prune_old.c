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
#include "vdog_salvage.h" /* [R1-#10 / T-H1,H2] the boot order §6 pins     */

#ifndef ESP_PLATFORM /* every pose here drives the host fake card; the
                      * embedded environment is a compile-and-link gate that
                      * runs no case [M6], exactly as the pruner battery is. */

#include <pthread.h> /* [R2-#8] T-G1: the latch is raced, not
 *                   * imitated                                    */
#include <sched.h>   /* [R3-#6] sched_yield(): bounded spins hand the
                      *          quantum back, never clock-wait      */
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
static void po_publish_recovered(uint32_t seq, uint64_t order);
static void po_reseal_line(char *line);
static void po_lease_rotator(uint32_t grant);
static void po_token_of(const char *path, const char *old_path,
                        unsigned old_n, uint64_t old_base,
                        const char *new_path, unsigned new_n, int bad_crc);
static unsigned po_reserve_rows(const char *text, unsigned len);
static unsigned po_reserve_line(char *out, unsigned cap, uint64_t order);

/* How many times since log mark `from` did the driver see `op` on `path`?
 * ffs_log_find answers "was it ever"; a settle that runs ONE scan pass per
 * call owes the sharper question, and the log is the only witness that can
 * answer it (a read is counted, never attributed, so counting opens is the
 * honest way to pin "it read what it licensed, once"). */
static unsigned po_log_count(ffs_op_t op, const char *path, unsigned from)
{
    unsigned i;
    unsigned n = 0u;

    for (i = from; i < FFS_log_n; ++i) {
        if (FFS_log[i].op == op && strcmp(FFS_log[i].path, path) == 0) {
            n++;
        }
    }
    return n;
}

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
                                 (uint8_t)p->rot_phase != phase0 ||
                                 (uint8_t)rep->why !=
                                     (uint8_t)VDOG_PRUNE_OLD_WHY_NONE ||
                                 ((uint8_t)p->rot_phase ==
                                      (uint8_t)VDOG_PRUNE_OLD_COMMIT &&
                                  (uint8_t)rep->why ==
                                      (uint8_t)VDOG_PRUNE_OLD_WHY_NONE),
                                 "the act parked without moving anything: the"
                                 " same bytes would be read again forever");
    }
    {
        char df[160];

        (void)snprintf(df, sizeof(df),
                       "the act answered BUDGET 64 times and never decided:"
                       " phase=%u why=%u off=%llu",
                       (unsigned)rep->phase_last, (unsigned)rep->why,
                       (unsigned long long)p->rot_scan_off);
        TEST_FAIL_MESSAGE(df);
    }
    return rc;
}

/* Ask until the act DECIDES, which is not the same question po_ask asks. A
 * BUDGET that names no reason means "nothing decided yet": the cursor moved
 * and the next call continues from it (§4.8), so the loop keeps asking. A
 * BUDGET that DOES name a reason is a VERDICT - the act walked away from a
 * state it has no right to consume and is saying why - and asking it again
 * would only re-read the same bytes until the writer lands its line. Treating
 * that honest refusal as a park is what makes a correct act look like a
 * livelock, so the stop test is the reason - with ONE exception the code
 * now makes honest: WHY_BUDGET names the face the LEDGER refused, where
 * the card was asked nothing at all, so the next call answers that very
 * question on a fresh grant. A park with a name, not a verdict.          */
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
            ((uint8_t)rep->why != (uint8_t)VDOG_PRUNE_OLD_WHY_NONE &&
             (uint8_t)rep->why != (uint8_t)VDOG_PRUNE_OLD_WHY_BUDGET)) {
            if (calls_out != NULL) {
                *calls_out = calls + 1u;
            }
            return rc;
        }
        TEST_ASSERT_TRUE_MESSAGE(p->rot_scan_off != off0 ||
                                 (uint8_t)p->rot_phase != phase0 ||
                                 (uint8_t)rep->why !=
                                     (uint8_t)VDOG_PRUNE_OLD_WHY_NONE ||
                                 ((uint8_t)p->rot_phase ==
                                      (uint8_t)VDOG_PRUNE_OLD_COMMIT &&
                                  (uint8_t)rep->why ==
                                      (uint8_t)VDOG_PRUNE_OLD_WHY_NONE),
                                 "the act parked without moving anything: the"
                                 " same bytes would be read again forever");
    }
    {
        char df[160];

        (void)snprintf(df, sizeof(df),
                       "the act answered BUDGET 64 times and never decided:"
                       " phase=%u why=%u off=%llu",
                       (unsigned)rep->phase_last, (unsigned)rep->why,
                       (unsigned long long)p->rot_scan_off);
        TEST_FAIL_MESSAGE(df);
    }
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
    /* [R3-#2 re-pin, disclosed] The promote itself still credits nothing -
     * a rename frees no clusters - but THIS settle did remove one file whose
     * clusters the card counts: the scratch T, one allocation at the posed
     * 4,096-byte unit, removed between the promote and the token. The old
     * zero pin only ever held because the "before" side was a stale cached
     * answer taken before the pose wrote its own files: drift, not truth.
     * Under the round-3 rule (always sample before the first unlink) the
     * credit is EXACTLY the ONE cluster T held, and the token's retirement
     * (plain po_remove, no window by design) still adds nothing. The zero
     * the old message meant is pinned honestly next door, in E-6b, where
     * the verification refuses and NOTHING is removed.                      */
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)(FFS_sec_per_clus * 512u),
                                   (unsigned)rep.bytes_reclaimed,
                                   "the settle credits exactly the ONE cluster"
                                   " its unlink freed - the scratch - and"
                                   " nothing for the rename (§5.4)");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep.reclaim_unreported,
                                   "E-6: the unlink's window was witnessed");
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
    /* [R3-#2] The honest form of "a promote credits nothing": verification
     * refused, NOTHING moved, so both figures of the account are the card's
     * own answer of zero - no credit AND no carried debt. The first leg's
     * cluster pin above and this zero together say the window is the REMOVE,
     * never the rename.                                                     */
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, rep.bytes_reclaimed,
                                     "E-6b: a refused promotion credited a"
                                     " reclamation it never performed");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, rep.reclaim_unreported,
                                     "E-6b: a settle that removed nothing"
                                     " carried an unwitnessed unlink forward");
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
    /* [R1-#6] "Metadata-only" never meant "it may license a removal over a
     * file it never read". This state is E-4 - the journal stands, so the
     * archive is NOT being promoted, and the ONLY thing that can authorise
     * removing it is the record's word verified AGAINST the archive itself:
     * rows, final clip identity, complete byte consumption, judged at the
     * `.old` path (verdict V2-B1-1). So v1's pin was the wrong way round:
     * the archive MUST be opened, EXACTLY once (one settle call runs exactly
     * one scan pass, [R1-#2]), while the incumbent journal - which nothing
     * put on trial - is never opened at all. "Metadata-only" still means
     * what it always meant on the faces that mutate: no write, no truncate,
     * no directory, and the frozen op cap.                                   */
    TEST_ASSERT_EQUAL_INT_MESSAGE(-1, ffs_log_find(FFS_OP_OPEN, PO_J, l0),
                                  "the settle opened the live journal nothing"
                                  " put on trial");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_log_count(FFS_OP_OPEN, PO_O, l0),
                                  "the archive owed exactly one verification"
                                  " scan pass this call");
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_READ] > r0,
                             "neither the token nor the archive was read");
    /* [R2-#3] §4.7 freezes VDOG_PRUNE_OLD_SETTLE_OPS over the settle's
     * METADATA faces - the stats, the removals, the renames, the visits it
     * pays as one unit - and the verification this state owes (E-4) is a
     * SCAN, which the same table budgets against cfg.scan_lines_budget.
     * v1 asked the frozen cap of the wrong ruler, so a settle that read the
     * archive it was licensed to judge was convicted for reading it. The cap
     * is asked of the face it bounds.                                      */
    TEST_ASSERT_TRUE_MESSAGE(rep.meta_ops_last <= VDOG_PRUNE_OLD_SETTLE_OPS,
                             "one boot's reconciler exceeded its frozen"
                             " metadata cap");
    /* [R2-#7] and the walk's price is pinned where the finding said it was
     * missing: the report now publishes the card's billing, not a
     * recollection of it. MEASURED at this head: seven metadata faces (the
     * two four-tuple stats, the token visit, the journal re-ask, the two
     * removals and the rename this state owes) plus the EIGHT card calls the
     * archive's ONE scan pass paid - its open, three 512-byte chunk reads
     * with their two re-seeks, and its close. Under the parent the figure
     * was seven: the walk was free, which is exactly the hole [R2-#7]
     * named. The bound below keeps it a BOUNDED pass, not an open cheque:
     * the metadata cap plus one pass over a nine-row archive.             */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(15u, (unsigned)rep.driver_ops_last,
                                   "the settle's published price is not the"
                                   " card's billing: its metadata faces plus"
                                   " the one bounded scan pass it owed");
    TEST_ASSERT_TRUE_MESSAGE(
        rep.driver_ops_last <= VDOG_PRUNE_OLD_SETTLE_OPS + 8u,
        "the settle's walk outgrew one bounded pass beside its metadata cap");
    po_down(&s_po);
}

/* ======================= §4.9  BUSY versus INVALID_ARG =================== */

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
    /* [R1-#1] The trailing reserve row is OWED here, not optional. The sixty-
     * four dead rows carried capture_order 500..563 and the three survivors
     * top out at 102, so a fresh boot reading this journal would hand out a
     * BURNED order again unless the watermark above the whole pre-compaction
     * history survived the drop: an order is spent when it is issued, not
     * when the clip that carried it survives. D-9 therefore pins the OPPOSITE
     * of v1's "maybe zero": exactly one reserve line, and byte-for-byte the
     * shipped builder's own bytes for the highest order the card had.       */
    res_lines = po_reserve_rows(after, (unsigned)na);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, res_lines,
                                   "the owed watermark did not reach the card:"
                                   " the dropped rows' orders are still"
                                    "burned");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(4u, kept_lines,
                                   "the new journal is not three clip rows plus"
                                    ""
                                   "its one reserve tail");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, rep_big.reserve_rows_emitted,
                                     "the report denies the tail it emitted");
    {
        char tail[VDOG_CATALOG_LINE_MAX + 2u];
        unsigned tl = po_reserve_line(tail, sizeof(tail), 563ull);

        tail[tl] = '\0';
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(after, tail),
                                     "the surviving reserve row is not the"
                                     " highest order the card ever held (563)");
    }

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

/* A-06: a healthy journal holding a salvaged (recovered) clip must
 * compact. po_reason_enum() must map "recovery" so the recovered-pair
 * check is reachable; a recovered row whose reason is edited to a
 * non-recovery spelling still fails the rotation. */
void test_po_compaction_keeps_a_recovered_clip(void)
{
    char before[65536];
    char after[65536];
    char rec_id[VDOG_SEG_ID_CHARS + 1u];
    long nb, na;
    unsigned calls, i;
    int rc;

    po_up(&s_po, 0u);
    po_publish_recovered(1u, 100ull);
    memcpy(rec_id, s_po_last_id, sizeof(rec_id));
    for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
        po_dead_clip(0x1000u + (uint32_t)i, 500ull + (uint64_t)i);
    }
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the pose left no journal");
    before[nb] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(before, "\"close_reason\":\"recovery\""),
                                 "the pose's recovered row is missing");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(before, "\"recovered\":true"),
                                 "the pose's recovered flag is missing");
    po_run_until_ok(&s_po, &s_po_run);
    rc = po_ask(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "compaction refused a healthy journal with a"
                                  " recovered clip");
    TEST_ASSERT_EQUAL_UINT8(1u, rep_big.completed);
    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_TRUE(na > 0);
    after[na] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(after, rec_id),
                                 "the recovered clip's row was dropped");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(after, "\"close_reason\":\"recovery\""),
                                 "the recovered row was re-rendered wrongly");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(after, "\"recovered\":true"),
                                 "the recovered flag was lost");
    po_down(&s_po);

    /* Mismatch still fails: edit the recovered row to a non-recovery
     * spelling (same length, re-sealed) so the row and its manifest
     * disagree on the close reason. */
    po_up(&s_po, 0u);
    po_publish_recovered(1u, 100ull);
    memcpy(rec_id, s_po_last_id, sizeof(rec_id));
    for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
        po_dead_clip(0x1000u + (uint32_t)i, 500ull + (uint64_t)i);
    }
    {
        char text[65536];
        char *hit;
        long n = po_bytes(PO_J, text, sizeof(text));

        TEST_ASSERT_TRUE(n > 0);
        text[n] = '\0';
        hit = strstr(text, "\"close_reason\":\"recovery\"");
        TEST_ASSERT_NOT_NULL(hit);
        memcpy(hit + strlen("\"close_reason\":\""), "duration", 8u);
        /* Re-seal the whole line. */
        {
            char *line_start = hit;
            char *line_end;

            while (line_start > text && line_start[-1] != '\n') {
                line_start--;
            }
            line_end = strchr(line_start, '\n');
            TEST_ASSERT_NOT_NULL(line_end);
            {
                char one[VDOG_CATALOG_LINE_MAX + 2u];
                size_t ll = (size_t)(line_end - line_start);

                TEST_ASSERT_TRUE(ll < sizeof(one));
                memcpy(one, line_start, ll);
                one[ll] = '\0';
                po_reseal_line(one);
                memcpy(line_start, one, ll);
            }
        }
        po_write(PO_J, text);
    }
    po_run_until_ok(&s_po, &s_po_run);
    rc = po_ask(&s_po, &rep_big, &calls);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "a recovered flag with a non-recovery"
                                  " reason must not compact");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL,
                                    (unsigned)rep_big.why,
                                    "the mismatch is named as damage");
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
    /* and the one line left standing is the HIGHEST watermark, byte for byte.
     * [R1-#1] The highest the CARD held, which is not the highest RESERVE row
     * it held: the sixty-four dead clips ran 9000..9063, and a dropped clip's
     * order stays burned - 1.7 seeds its reservations from the journal and the
     * pruned clip's own intent carried its number. The three 10/20/30 rows
     * collapse; the row that replaces them owes 9063.                        */
    want = po_reserve_line(line, sizeof(line), 9063ull);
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
        TEST_ASSERT_TRUE_MESSAGE(fresh > 9063ull,
                                 "a journal that carries the 9063 watermark"
                                 " hands out 9063 again: an order can be issued"
                                 " twice");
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





















































/* ================= [R1-#10] the §9.2 rows the first cut did not pose ======
 * Every case below is one row of docs/plans/1.8b-assignment.md §9.2 named by
 * the Round-1 audit. Each names its row, and each pins the FACE that row
 * promises, not merely that a call returned something.                     */

/* A pin is keyed by its event: this is the pose's, and no other case's. */
#define PO_EVENT "0f8e6d3c-1b2a-4c5d-8e9f-0123456789ab"

/* Ask the settle until it DECIDES. A cold verification is ONE scan pass per
 * call ([R1-#2]), so a candidate holding more lines than the per-call grant
 * parks - and a park that names no reason means "ask again" (§4.8), with the
 * cursor and the tally kept on the instance. A refusal that DOES name a reason
 * is a verdict: asking again only re-buys the same answer. The handle pin is
 * the one po_ask pays too: a pause is where a driver handle gets lost.     */
static int po_settle_ask(vdog_pruner_t *p, vdog_prune_old_report_t *rep,
                         unsigned *calls_out)
{
    unsigned calls;
    int rc = VDOG_ERR_PRUNER_BUDGET;

    for (calls = 0u; calls < 64u; ++calls) {
        const uint64_t off0 = p->rot_scan_off;

        rc = vdog_pruner_compact_settle(p, rep);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                       "a settle call ended with a directory"
                                       " handle still open");
        if (rc != VDOG_ERR_PRUNER_BUDGET ||
            (uint8_t)rep->why != (uint8_t)VDOG_PRUNE_OLD_WHY_NONE) {
            if (calls_out != NULL) {
                *calls_out = calls + 1u;
            }
            return rc;
        }
        TEST_ASSERT_TRUE_MESSAGE(p->rot_scan_off != off0,
                                 "the cold scan parked without moving its"
                                 " cursor: it would read the same bytes"
                                  "forever");
    }
    TEST_FAIL_MESSAGE("the settle answered BUDGET 64 times and never decided");
    return rc;
}

/* Re-measure the figures WITHOUT the re-owe walk: po_run_until_ok deliberately
 * publishes an active clip and takes it back again (that is what the re-owe
 * batch case needs), and a claim leg must not have its claim swept away under
 * it. This is the same shipped pass, called the same way.                  */
static void po_run_pass(vdog_pruner_t *p, vdog_pruner_report_t *rep)
{
    unsigned boots;

    for (boots = 0u; boots < 40u; ++boots) {
        const int rc = vdog_pruner_run(p, rep);

        if (rc == VDOG_OK) {
            return;
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                      "a pass has one legal pause and one legal"
                                      " completion");
    }
    TEST_FAIL_MESSAGE("the eviction pass never completed in 40 boots");
}

/* T-D4 (verdict V2-B1-1) + the E-6 / E-6a / E-6b crash rows. */
void test_po_the_archive_is_verified_at_the_old_path_before_any_rename(void)
{
    char good[8192];
    char bad[8192];
    char now[8192];
    long gb;
    long nb;
    unsigned l0;
    unsigned renames0;
    unsigned removes0;
    unsigned calls;
    int rc;

    /* E-6a: S5 landed - the journal is gone and the promoted ledger waits at
     * catalog.jsonl.old - and the boot died before S6 consumed the scratch.
     * Promoting that file IS publishing it, so the record is owed its whole
     * verification AT THE `.old` PATH, through the same canonical scan the
     * build used, before a single rename. v2 renamed first and judged the
     * bytes after they had become the live journal: verdict V2-B1-1 killed
     * that order, and this case is its teeth.                              */
    po_up(&s_po, 0u);
    po_seed_journal(PO_O, 5u, 100ull);
    gb = po_bytes(PO_O, good, sizeof(good));
    TEST_ASSERT_TRUE_MESSAGE(gb > 0, "the posed archive is not on the card");
    good[gb] = '\0';
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_J));
    po_token_of(PO_I, PO_O, 5u, 100ull, NULL, 0u, 0);

    /* (a) the last row corrupted PAST every check the record makes: one byte
     * inside the final row's JSON, so the file keeps EXACTLY the length the
     * record signed. A licence made of two lengths - the defect this finding
     * named - still matches here; only reading the rows can see it.        */
    memcpy(bad, good, (size_t)gb);
    bad[gb] = '\0';
    {
        long k;
        long q = gb - 2; /* the byte before the file's final newline          */

        while (q > 0 && good[q - 1] != '\n') {
            q--;
        }
        for (k = q; k < gb; ++k) {
            if (bad[k] == ':') {
                bad[k] = '!';
                break;
            }
        }
        TEST_ASSERT_TRUE_MESSAGE(memcmp(bad, good, (size_t)gb) != 0,
                                 "the pose broke nothing");
    }
    po_write(PO_O, bad);
    l0 = FFS_log_n;
    renames0 = FFS_calls[FFS_OP_RENAME];
    removes0 = FFS_calls[FFS_OP_REMOVE];
    rc = po_settle_ask(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc,
                                  "a corrupted archive was treated as a"
                                   "promote");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL,
                                   (unsigned)rep_big.why,
                                   "the settle did not report what its own scan"
                                   " saw at the .old path");
    /* The censuses come FIRST: reading the card back to compare bytes is
     * itself a driver open, and a pin on "read exactly once" has to be asked
     * before the pose pays for its own look.                               */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0, FFS_calls[FFS_OP_RENAME],
                                   "v2's order came back: the rename came"
                                    "before"
                                   " the verification");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes0, FFS_calls[FFS_OP_REMOVE],
                                   "E-6b removes nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_log_count(FFS_OP_OPEN, PO_O, l0),
                                   "the archive was not read at its own path,"
                                   " exactly once");
    TEST_ASSERT_EQUAL_INT_MESSAGE(-1, ffs_log_find(FFS_OP_OPEN, PO_J, l0),
                                  "the settle opened a journal this state has"
                                  " never had");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_J));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_O),
                                  "the archive was removed without a licence");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_I),
                                  "the token was retired over a file it does"
                                   "not"
                                  " describe");
    nb = po_bytes(PO_O, now, sizeof(now));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)gb, (int)nb, "the archive was edited");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(now, bad, (size_t)gb),
                                  "the bytes on the card are not the bytes the"
                                  " case wrote");

    /* (b) the same card with the tail unterminated but the SAME length: the
     * scanner reaches EOF behind the stat'd size, so the file was never
     * wholly consumed (verdict V2-B1-3). Same answer, same restraint.      */
    {
        char *nl = strrchr(bad, '\n');

        TEST_ASSERT_NOT_NULL_MESSAGE(nl, "the posed ledger has no newline");
        *nl = 'x';
    }
    po_write(PO_O, bad);
    l0 = FFS_log_n;
    rc = po_settle_ask(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc,
                                  "a part-read file certified a promote");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_TORN_TAIL,
                                   (unsigned)rep_big.why,
                                   "the settle did not name the tail it could"
                                   " not consume");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0, FFS_calls[FFS_OP_RENAME],
                                   "an unconsumed archive was renamed anyway");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_log_count(FFS_OP_OPEN, PO_O, l0),
                                   "the torn candidate was not re-read from"
                                    "byte"
                                   " 0 as a fresh question");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_I));

    /* (c) the same card with the archive WHOLE: the verification passes and
     * the promote is exactly one rename plus the token's retirement, and the
     * ledger that lands is byte-for-byte the file that was judged.         */
    po_write(PO_O, good);
    rc = po_settle_ask(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "a whole archive did not"
                                                "promote");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0 + 1u, FFS_calls[FFS_OP_RENAME],
                                   "the promote is not the one rename it is");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_I),
                                  "the token outlived the swap it describes");
    nb = po_bytes(PO_J, now, sizeof(now));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)gb, (int)nb,
                                  "the promoted ledger changed length");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(now, good, (size_t)gb),
                                  "the ledger that landed is not the file the"
                                  " verification read");
    po_down(&s_po);
}


/* E-3 (died after S4, before S5) - and its identity-mismatch pair. */
void test_po_an_incumbent_journal_is_verified_at_its_own_path(void)
{
    char before[8192];
    char now[8192];
    char other[VDOG_SEG_ID_CHARS + 1u];
    char needle[64u];
    long jb;
    long nb;
    unsigned l0;
    int v_read;   /* the verification's read of J, in driver-log order       */
    int a_first;  /* the first thing the settle did to the card              */
    unsigned renames0;
    unsigned removes0;
    int rc;

    /* E-3: the build finished and the boot died before the journal was moved.
     * The journal still stands and the token claims IT is the pre-state file.
     * §5.2's row is "the record must still verify against J": its rows, its
     * identity, its bytes wholly consumed, judged at J's path. v1 compared
     * two lengths, retired the token and left a scratch built over some other
     * ledger to promote over an incumbent nobody ever read.                */
    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 4u, 300ull);
    po_seed_journal(PO_T, 2u, 900ull);
    jb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(jb > 0, "the posed journal is not on the card");
    before[jb] = '\0';
    po_token_of(PO_I, PO_J, 4u, 300ull, PO_T, 2u, 0);
    l0 = FFS_log_n;
    renames0 = FFS_calls[FFS_OP_RENAME];
    removes0 = FFS_calls[FFS_OP_REMOVE];
    rc = po_settle_ask(&s_po, &rep_big, NULL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a record the standing journal matched"
                                   "refused");
    /* The ORDER is the claim: the incumbent is READ before a single cluster is
     * taken back. A successful settle re-buys its dead-row tally from the same
     * file afterwards, so counting opens here measures nothing; ordering is
     * what a "verify first" rule can actually be held to.                  */
    v_read = ffs_log_find(FFS_OP_OPEN, PO_J, l0);
    a_first = ffs_log_find(FFS_OP_REMOVE, PO_T, l0);
    TEST_ASSERT_TRUE_MESSAGE(v_read >= 0 && a_first >= 0 && v_read < a_first,
                             "the scratch went before anyone read the"
                              "incumbent");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0, FFS_calls[FFS_OP_RENAME],
                                   "E-3 renames nothing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes0 + 2u, FFS_calls[FFS_OP_REMOVE],
                                   "E-3 removes exactly two files: T and I");
    TEST_ASSERT_EQUAL_INT_MESSAGE(-1, ffs_log_find(FFS_OP_OPEN, PO_O, l0),
                                  "the settle opened an archive this state does"
                                  " not have");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_T),
                                  "the abandoned build's scratch kept its"
                                  " clusters: J stands, so T is ours to clear");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_I),
                                  "the token outlived the state it licensed");
    nb = po_bytes(PO_J, now, sizeof(now));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)jb, (int)nb,
                                  "the verified journal was rewritten");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(now, before, (size_t)jb),
                                  "the settle edited the ledger it was only"
                                  " supposed to read");

    /* (b) the same card, but the RECORD's identity witness names a clip the
     * standing journal never named. The file itself is whole and internally
     * consistent (every catalog row carries its own CRC, so hand-editing one
     * member makes the reader refuse the LINE - which is damage, a different
     * matrix row, not this one). What this leg owes is the sharper question:
     * same length, same row count, every row trusted, and the record still is
     * not this file's record. Two lengths cannot see it; the scan's own
     * witness is what refuses - and then the token STAYS and the scratch
     * stays: a refusal removes nothing either.                             */
    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 4u, 300ull);
    po_seed_journal(PO_T, 2u, 900ull);
    jb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(jb > 0, "the posed journal is not on the card");
    before[jb] = '\0';
    nb = po_bytes(PO_T, now, sizeof(now));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the posed scratch is not on the card");
    po_id(other, 0xfeedu);
    po_id(needle, 3u);
    TEST_ASSERT_TRUE_MESSAGE(strstr(before, needle) != NULL &&
                             strstr(before, other) == NULL,
                             "the pose's stranger is already in the ledger");
    po_token(PO_I, (uint64_t)jb, 4u, (uint64_t)nb, 2u, other, 303ull, 0);
    l0 = FFS_log_n;
    renames0 = FFS_calls[FFS_OP_RENAME];
    removes0 = FFS_calls[FFS_OP_REMOVE];
    rc = po_settle_ask(&s_po, &rep_big, NULL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc,
                                  "a journal that is not the record's file"
                                  " certified the record");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_RESIDUE,
                                   (unsigned)rep_big.why,
                                   "a whole readable file that simply is not"
                                    "the"
                                   " record's is residue, and must say so");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes0, FFS_calls[FFS_OP_REMOVE],
                                   "a refused verification removed a file");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0, FFS_calls[FFS_OP_RENAME],
                                   "a refused verification renamed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_log_count(FFS_OP_OPEN, PO_J, l0),
                                   "the incumbent was not read, exactly once");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_I));
    nb = po_bytes(PO_J, now, sizeof(now));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(now, before, (size_t)jb),
                                  "the settle edited the ledger it refused");
    po_down(&s_po);
}

/* E-9 / E-10 (and the "removes nothing" half of T-E14). */
void test_po_a_residue_with_no_journal_and_no_archive_removes_nothing(void)
{
    unsigned renames0;
    unsigned removes0;
    unsigned writes0;

    /* Both of these are "a token, and no ledger anywhere": E-10 with the
     * abandoned scratch still there, E-9 with nothing but the token. §5.2's
     * rows 8 and 10 give the card to 1.7's probe, and "because J stands" is
     * the CONDITION on the scratch licence, not decoration: with no journal
     * this settle touches NOTHING, not even clusters a scratch is holding. */
    po_up(&s_po, 0u);
    po_seed_journal(PO_T, 3u, 700ull);
    po_token(PO_I, 4096ull, 4u, 1024ull, 3u, PO_TOK_5, 7ull, 0);
    renames0 = FFS_calls[FFS_OP_RENAME];
    removes0 = FFS_calls[FFS_OP_REMOVE];
    writes0 = FFS_calls[FFS_OP_WRITE];
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE,
                                  vdog_pruner_compact_settle(&s_po, &rep_big),
                                  "a card with no journal is not this settle's"
                                  " to clear");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_RESIDUE,
                                   (unsigned)rep_big.why,
                                   "the refusal named no reason");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0, FFS_calls[FFS_OP_RENAME],
                                   "a judged refusal renamed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes0, FFS_calls[FFS_OP_REMOVE],
                                   "a judged refusal removed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(writes0, FFS_calls[FFS_OP_WRITE],
                                   "a judged refusal wrote");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_T),
                                  "the scratch went because the journal did not"
                                  " stand to licence it");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_I),
                                  "the only surviving artifact of the act was"
                                  " deleted");
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)rep_big.bytes_reclaimed);

    /* E-9: nothing but the token, claiming a swap that left no trace. The
     * pose's OWN unlink is what takes the scratch away, so the census is
     * re-sampled after it: a refusal's op count is measured from the state
     * the refusal starts in, not from the case's set-up.                   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(seg_sd(), PO_T));
    removes0 = FFS_calls[FFS_OP_REMOVE];
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE,
                                  vdog_pruner_compact_settle(&s_po, &rep_big),
                                  "a token naming no file on the card certified"
                                  " anything");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes0, FFS_calls[FFS_OP_REMOVE],
                                   "E-9 removed a file it cannot name");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_I),
                                  "E-9 retires the intent §5.2 keeps");
    po_down(&s_po);
}


/* E-4: the archive stands BESIDE a journal (a fat-metadata duplication no
 * S1..S9 can produce) - so it is not a promote, and the only licence to
 * remove it is the record verified against it. */
void test_po_the_record_denies_the_archive_and_the_archive_stands(void)
{
    char jbefore[8192];
    char obefore[8192];
    char now[8192];
    long jb;
    long ob;
    long nb;
    unsigned l0;
    unsigned removes0;
    int rc;

    /* (a) the honest pair: the record describes the archive exactly, so the
     * duplicate's clusters come back and the incumbent is not touched. This
     * half is what makes (b) mean something - the settle CAN clear an
     * archive - so (b)'s restraint is a verdict, not an inability.        */
    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 6u, 400ull);
    po_seed_journal(PO_O, 5u, 100ull);
    po_seed_journal(PO_T, 2u, 900ull); /* S4..S6 leaves a scratch: E-4 is    *
                                        * J+O+T, and J+O with no T is the     *
                                        * E-5/E-11 shape the sizes answer     */
    ob = po_bytes(PO_O, obefore, sizeof(obefore));
    TEST_ASSERT_TRUE_MESSAGE(ob > 0, "the posed archive is not on the card");
    obefore[ob] = '\0';
    jb = po_bytes(PO_J, jbefore, sizeof(jbefore));
    TEST_ASSERT_TRUE_MESSAGE(jb > 0, "the posed journal is not on the card");
    jbefore[jb] = '\0';
    po_token_of(PO_I, PO_O, 5u, 100ull, NULL, 0u, 0);
    l0 = FFS_log_n;
    rc = po_settle_ask(&s_po, &rep_big, NULL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the record's own archive was not cleared");
    TEST_ASSERT_TRUE_MESSAGE(ffs_log_find(FFS_OP_OPEN, PO_O, l0) >= 0 &&
                             ffs_log_find(FFS_OP_OPEN, PO_O, l0) <
                                 ffs_log_find(FFS_OP_REMOVE, PO_O, l0),
                             "the duplicate was removed on the record's word"
                             " alone, never verified at its own path");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_O),
                                  "the archive the record described kept its"
                                   "clusters");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_I),
                                  "the token outlived the residue it licensed");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_T),
                                  "the abandoned scratch outlived the settle"
                                   "that"
                                  " held the licence to clear it");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    nb = po_bytes(PO_J, now, sizeof(now));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)jb, (int)nb,
                                  "the incumbent the settle never judged"
                                   "changed");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(now, jbefore, (size_t)jb),
                                  "the incumbent was edited");

    /* (b) the same card, but the record counts FIVE rows and the archive
     * holds SIX: the file the token was built from, with a row added since.
     * Nothing about the two lengths says so - the scan is what sees it - and
     * a refusal removes NOTHING (the archive keeps its clusters, the token
     * keeps its claim) because the residue is 1.7's to judge next.        */
    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 6u, 400ull);
    po_seed_journal(PO_O, 6u, 100ull);
    po_seed_journal(PO_T, 2u, 900ull);
    ob = po_bytes(PO_O, obefore, sizeof(obefore));
    TEST_ASSERT_TRUE_MESSAGE(ob > 0, "the posed archive is not on the card");
    obefore[ob] = '\0';
    jb = po_bytes(PO_J, jbefore, sizeof(jbefore));
    TEST_ASSERT_TRUE_MESSAGE(jb > 0, "the posed journal is not on the card");
    jbefore[jb] = '\0';
    po_token_of(PO_I, PO_O, 5u, 100ull, NULL, 0u, 0);
    l0 = FFS_log_n;
    removes0 = FFS_calls[FFS_OP_REMOVE];
    rc = po_settle_ask(&s_po, &rep_big, NULL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc,
                                  "an archive with more rows than the record"
                                  " signed was cleared");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_RESIDUE,
                                   (unsigned)rep_big.why,
                                   "the refusal did not name the judged"
                                    "mismatch");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(removes0, FFS_calls[FFS_OP_REMOVE],
                                   "a refusal removed the archive it denied");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_log_count(FFS_OP_OPEN, PO_O, l0),
                                   "the archive was not read at its own path");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_I));
    nb = po_bytes(PO_O, now, sizeof(now));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(now, obefore, (size_t)ob),
                                  "the denied archive was edited");
    po_down(&s_po);
}

/* T-B7: each claim is asked at the door that owns it. A row the card denies
 * for a clip the module still answers for is neither droppable nor keepable,
 * and a live lease or the writer's active clip refuses the ACT before the
 * card is asked for anything at all (§4.5).                               */
void test_po_a_clip_the_module_holds_claims_for_is_never_dropped(void)
{
    vdog_pruner_lease_t lease;
    char before[65536];
    char after[65536];
    char kept[VDOG_SEG_ID_CHARS + 1u];
    char gone[VDOG_SEG_ID_CHARS + 1u];
    const char *rows[1];
    const char *dl = NULL;
    char path[VDOG_SD_PATH_MAX + 1u];
    uint64_t prot = 12345ull;
    unsigned dlen = 0u;
    long nb;
    long na;
    unsigned calls;
    unsigned ops0;
    unsigned i;
    int rc;

    /* Three live clips from the shipped publisher, sixty-four dead rows to
     * make the trigger honest, and ONE live clip whose media the pose then
     * removes: its row is exactly the kind the drop set takes. Round 7's
     * BLOCKER was retiring a claim the module still answers for, which
     * re-priced a downloaded clip as free - so a denied row we hold claims
     * for can be neither dropped (that re-prices it) nor kept (that
     * publishes bytes the card denies): the act publishes NOTHING, says why,
     * and leaves the ledger byte-identical.                               */
    po_up(&s_po, 0u);
    for (i = 0u; i < 3u; ++i) {
        po_publish(i + 1u, 100ull + (uint64_t)i);
        if (i == 1u) {
            memcpy(kept, s_po_last_id, sizeof(kept));
        }
    }
    po_publish(777u, 400ull);
    memcpy(gone, s_po_last_id, sizeof(gone));
    rows[0] = gone;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_pruner_pin(&s_po, PO_EVENT, rows, 1u,
                                                  &prot),
                                  "the shipped pin door refused its own clip");
    TEST_ASSERT_TRUE_MESSAGE(prot > 0ull, "a pinned clip priced as free");
    strcpy(path, PUB_CLIPS_PREFIX);
    strcat(path, gone);
    strcat(path, "/video.mjpg");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the published payload is not on the card");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(seg_sd(), path));
    for (i = 0u; i < 64u; ++i) {
        po_dead_clip(2000u + i, 500ull + (uint64_t)i);
    }
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the posed journal is not on the card");
    before[nb] = '\0';
    /* the pass that makes the figures ours                                */
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);
    /* else the refusal below would be UNACCOUNTED, not the claim          */
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.accounting_valid);
    rc = po_ask_verdict(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_PROTECTED, rc,
                                  "the act published over a card that denies a"
                                  " clip we hold a pin for");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_PROTECTED,
                                   (unsigned)rep_big.why,
                                   "the refusal did not name the claim that"
                                   " stopped it");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep_big.completed,
                                   "a refused act claims it completed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_IDLE,
                                   (unsigned)s_po.rot_phase,
                                   "a refused act left a phase parked");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)nb, (int)na,
                                  "the journal moved while the act refused");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(before, after, (size_t)nb),
                                  "the refused act rewrote the ledger behind"
                                   "the"
                                  " refusal");

    /* and the rule is a rule, not a superstition: with the pin given back the
     * same card rotates and that row goes like any other dead row.         */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_pruner_unpin(&s_po, PO_EVENT, &prot),
                                  "the pin the pose took is not the pin to"
                                   "give");
    po_run_until_ok(&s_po, &s_po_run);
    rc = po_ask_verdict(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the card refused to rotate once the pin"
                                   "went");
    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_TRUE_MESSAGE(na > 0, "the rotation left no journal");
    after[na] = '\0';
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_line_of(after, (unsigned)na, gone,
                                                &dl, &dlen),
                                  "the row the pin protected is still on the"
                                  " card after the unpin and the rotation");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_line_of(after, (unsigned)na, kept,
                                                &dl, &dlen),
                                  "a live clip's row left with the dead ones");
    po_down(&s_po);

    /* A live lease refuses the whole act with ZERO driver calls: the gate is
     * asked before the card is, so a refusal there is free - and it is the
     * SAME face as the filter's protected refusal, one question one answer. */
    po_up(&s_po, 0u);
    for (i = 0u; i < 3u; ++i) {
        po_publish(i + 1u, 100ull + (uint64_t)i);
        if (i == 1u) {
            memcpy(kept, s_po_last_id, sizeof(kept));
        }
    }
    for (i = 0u; i < 64u; ++i) {
        po_dead_clip(2000u + i, 500ull + (uint64_t)i);
    }
    po_run_until_ok(&s_po, &s_po_run); /* a measured threshold before a grant */
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.accounting_valid);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_pruner_lease_grant(&s_po, kept, 60u,
                                                          1000000ull, &lease),
                                  "the shipped lease door refused its own"
                                   "clip");
    /* A grant moves protected_bytes, which is exactly the fact that makes the
     * published figures stale, so the host re-measures before asking again:
     * without this the gate below would refuse for UNACCOUNTED and the case
     * would pin the wrong door.                                            */
    po_run_pass(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.accounting_valid);
    ops0 = po_op_total();
    rc = po_ask_verdict(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_PROTECTED, rc,
                                  "the act ran beside a live lease");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_LEASE,
                                   (unsigned)rep_big.why,
                                   "the refusal did not name the lease");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(ops0, po_op_total(),
                                   "the gate asked the card before it refused");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_pruner_lease_release(&s_po, lease),
                                  "the pose cannot give back its lease");

    /* The writer's active clip is the same door with a different face. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_pruner_set_active(&s_po, kept, 4ull),
                                  "the shipped set_active door refused its"
                                   "clip");
    /* same reason: the claim moved the figures                            */
    po_run_pass(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.accounting_valid);
    ops0 = po_op_total();
    rc = po_ask_verdict(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_PROTECTED, rc,
                                  "the act ran while the writer held a clip");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_ACTIVE,
                                   (unsigned)rep_big.why,
                                   "the refusal did not name the active clip");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(ops0, po_op_total(),
                                   "the gate asked the card before it refused");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_set_active(&s_po, NULL, 5ull));
    po_run_pass(&s_po, &s_po_run); /* and once more with nothing held        */
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.accounting_valid);
    rc = po_ask_verdict(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "nothing held a claim and the act still"
                                   "refused");
    po_down(&s_po);
}


/* ============= Round 1, finding 10: the T-C and T-D rows =============
 * The first tranche posed the settle's matrix and the act's shape; these are
 * the three §9.2 rows it did not reach: T-D2 (the two faces of putting the
 * scratch down, asked apart), T-C6 (no handle survives a call boundary) and
 * T-C4 (the credit is the card's volume answer and nothing else).
 */

/* §9.2 T-C6 at OUR layer: vdog_sd_close() frees its slot whatever the driver
 * answers (vdog_sd.c:1982), so a call that returned holding a slot is a leak
 * this unit owns, on every boundary - including the ones below where the
 * pose made the card refuse the close.                                    */
static void po_no_slots_open(const char *msg)
{
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_open_count(seg_sd()), msg);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()), msg);
}

/* §9.2 T-C6 down at the card: no node carries a driver-side open either.
 * Together with po_no_slots_open() this is the whole claim - the dir census
 * alone (what po_ask() has pinned since round 10) cannot see a FILE handle. */
static void po_no_handles_open(const char *msg)
{
    unsigned i;

    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        const ffs_node_t *n = &FFS_nodes[i];

        if (n->exists != 0u) {
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, n->open_count, msg);
        }
    }
    po_no_slots_open(msg);
}

/* What the card charges for a file of `bytes`: one allocation per cluster,
 * the fake's own rule (fake_fs.c capacity_used_bytes) with the unit po_up()
 * poses (FFS_sec_per_clus 8 x 512). */
static uint64_t po_cl(uint64_t bytes)
{
    const uint64_t unit = 4096ull;

    return ((bytes / unit) + (((bytes % unit) != 0ull) ? 1ull : 0ull)) * unit;
}

/* Pose the honest trigger: three clips the card stands behind (published
 * through the shipped door) plus MIN_DEAD_ROWS rows whose declared payload
 * the card denies - the only shape a dead row has. Hands back the id of a
 * live clip so a case can look for its row afterwards.                    */
static void po_trigger_pose(char live_id[VDOG_SEG_ID_CHARS + 1u])
{
    unsigned i;

    for (i = 0u; i < 3u; ++i) {
        po_publish(i + 1u, 100ull + (uint64_t)i);
        if (i == 0u) {
            memcpy(live_id, s_po_last_id, VDOG_SEG_ID_CHARS + 1u);
        }
    }
    for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
        po_dead_clip(0x1000u + (uint32_t)i, 500ull + (uint64_t)i);
    }
}

/* T-D2: the flush and the close are TWO questions the card answers apart,
 * and this unit puts the handle down before any verdict travels (§5.3). A
 * refusal on either face refuses the whole act - the attempt is RETIRED,
 * because a resume seeks to rot_scratch_bytes and writes there, which is
 * only sound while those bytes are committed.                             */
void test_po_a_refused_flush_or_close_renames_nothing(void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    char before[65536];
    char after[65536];
    long nb;
    long na;
    unsigned renames0;
    unsigned writes0;
    unsigned viol0;
    unsigned calls;
    int rc;

    /* (a) the card will not flush the scratch: the bytes the build wrote
     * were never committed, so publishing them would be publishing bytes
     * nobody holds. Nothing moves, the scratch goes, and the handle goes
     * with it - the close after a refused flush still answers, so no layer
     * keeps the file open.                                                 */
    po_up(&s_po, 0u);
    po_trigger_pose(live);
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the publications left no journal");
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);
    renames0 = FFS_calls[FFS_OP_RENAME];
    writes0 = FFS_calls[FFS_OP_WRITE];
    ffs_path_arm("swap.tmp", 0, NULL);
    FFS_fail_at_path[FFS_OP_SYNC] = FFS_PATH_FAIL_ALL;
    rc = po_ask(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_CARD, rc,
                                  "a scratch the card would not flush was"
                                  " published anyway");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_CARD_FAULT,
                                   (unsigned)rep_big.why,
                                   "a refused flush did not name the card");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep_big.completed,
                                   "a refused flush claims it completed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0, FFS_calls[FFS_OP_RENAME],
                                   "a refused flush renamed a scratch the card"
                                   " never committed");
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_WRITE] > writes0,
                             "the act refused before it built a scratch: the"
                             " refused flush is not what stopped it");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)nb, (int)na,
                                  "the journal moved while the flush refused");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(before, after, (size_t)nb),
                                  "the refused flush rewrote the ledger");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_IDLE,
                                   (unsigned)s_po.rot_phase,
                                   "a refused flush left a phase parked");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)s_po.rot_armed,
                                   "a refused flush kept the licence to write");
    po_no_handles_open("a refused flush kept the scratch handle");

    /* and a refusal is a refusal, not a wedge: the retired attempt left
     * nothing for the next call to trip over, so the same card rotates.   */
    ffs_path_arm(NULL, 0, NULL);
    rc = po_ask(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a refused flush wedged the rotation");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)rep_big.completed,
                                   "the recovery act never completed");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_TRUE_MESSAGE(na > 0 && na < nb,
                             "the recovery left the journal the same size");
    po_no_handles_open("the completed act kept a handle open");
    po_down(&s_po);

    /* (b) the same act one card-answer later: the flush LANDS and the close
     * is refused. That is a different face - the driver has already retired
     * the slot that would have told us whether the bytes landed
     * (vdog_sd.c:1981), so there is nothing for a later call to retry - and
     * it is answered the same way, as this unit's own card fault, with no
     * rename and the attempt retired.
     *
     * DISCLOSED, and the reason this leg is posed on its own: the fake keeps
     * a node open when the close it refused never landed (f_file_close
     * returns before its open_count--), and refuses to remove a node that is
     * open (f_file_remove, is_open). So the scratch this leg leaves behind is
     * the CARD's residue, not a handle this unit is holding - which is what
     * the two censuses and the violation counter below pin apart. The SD
     * layer gave its slot back, the unit ASKED for the removal (the
     * violation is the proof it asked), and the card is what would not do
     * it. A leftover scratch is the settle's orphan case from the next boot
     * up, and §5.6 owns it, not this leg.                                  */
    po_up(&s_po, 0u);
    po_trigger_pose(live);
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the publications left no journal");
    po_run_until_ok(&s_po, &s_po_run);
    renames0 = FFS_calls[FFS_OP_RENAME];
    writes0 = FFS_calls[FFS_OP_WRITE];
    viol0 = FFS_open_file_violations;
    ffs_path_arm("swap.tmp", 0, NULL);
    FFS_fail_at_path[FFS_OP_CLOSE] = FFS_PATH_FAIL_ALL;
    rc = po_ask(&s_po, &rep_big, &calls);
    ffs_path_arm(NULL, 0, NULL); /* the arm is this leg's, and it outlives  *
                                  * the case if it is not given back         */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_CARD, rc,
                                  "a scratch the card would not close was"
                                  " published anyway");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_CARD_FAULT,
                                   (unsigned)rep_big.why,
                                   "a refused close did not name the card");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep_big.completed,
                                   "a refused close claims it completed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0, FFS_calls[FFS_OP_RENAME],
                                   "a refused close promoted the scratch");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_IDLE,
                                   (unsigned)s_po.rot_phase,
                                   "a refused close left a phase parked");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)s_po.rot_armed,
                                   "a refused close kept the licence to write");
    TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_WRITE] > writes0,
                             "the act refused before it built a scratch: the"
                             " refused close is not what stopped it");
    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)nb, (int)na,
                                  "the journal moved while the close refused");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(before, after, (size_t)nb),
                                  "the refused close rewrote the ledger");
    po_no_slots_open("a refused close kept OUR slot");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(viol0 + 1u, FFS_open_file_violations,
                                   "the refused close never asked the card to"
                                   " take the scratch back");
    {
        unsigned i;

        for (i = 0u; i < FFS_MAX_NODES; ++i) {
            const ffs_node_t *n = &FFS_nodes[i];

            if (n->exists != 0u && n->open_count != 0u) {
                TEST_ASSERT_EQUAL_INT_MESSAGE(
                    0, strcmp(n->path, PO_T),
                    "the refused close left a handle on a file this unit never"
                    " opened");
            }
        }
    }
    po_down(&s_po);
}

/* T-C6: every boundary a call can end on - a budget park mid-build, a
 * completed rotation and the boot's settle - leaves ZERO handles behind at
 * either layer. A parked phase is the interesting one: the phase travels
 * with its offsets, never with a live handle.                              */
void test_po_no_call_boundary_keeps_a_driver_handle_open(void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    unsigned renames0;
    unsigned calls;
    int rc;

    /* Two rows a call against a 67-row journal: the FIRST call is a real
     * park, and the scratch it made is on the card with its handle closed. */
    po_up(&s_po, 2u);
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);
    renames0 = FFS_calls[FFS_OP_RENAME];
    rc = vdog_pruner_compact(&s_po, &rep_big);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "the pose did not make the build park");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_BUILD,
                                   (unsigned)s_po.rot_phase,
                                   "a parked build is not the build phase");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0, FFS_calls[FFS_OP_RENAME],
                                   "the parked call renamed");
    po_no_handles_open("a parked build phase carried a live handle");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_T));

    /* Run that same act out: the boundary at the OTHER end of the resume. */
    rc = po_ask(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the parked act never finished");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)rep_big.completed,
                                   "the act did not complete");
    po_no_handles_open("the completing call kept a handle open");

    /* The settle's boundary too: a residue it removes is asked for through
     * a handle that must be gone before the door answers.                 */
    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 6u, 400ull);
    po_seed_journal(PO_O, 5u, 100ull);
    po_seed_journal(PO_T, 2u, 900ull);
    po_token_of(PO_I, PO_O, 5u, 100ull, NULL, 0u, 0);
    rc = po_settle_ask(&s_po, &rep_big, NULL);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the settle did not clear the archive");
    po_no_handles_open("the settle returned holding a handle");
    po_down(&s_po);
}

/* T-C4: the credit is the NET window the card itself answers twice, and this
 * unit is not allowed to manufacture a number - not from what it remembers
 * the file was, and not from a card that stops answering.                   */
void test_po_the_credit_is_the_card_answer_and_nothing_else(void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    char before[65536];
    char after[65536];
    long nb;
    long na;
    unsigned cap0;
    unsigned caps;
    unsigned calls;
    int rc;

    /* (a) the honest rotation: the bytes that come back are exactly the
     * clusters the journal itself stops occupying - the scratch is consumed
     * by the promotion and the intent's cluster is its own, so the NET
     * window is the two file spans the card was asked about.              */
    po_up(&s_po, 0u);
    po_trigger_pose(live);
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the publications left no journal");
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.accounting_valid);
    cap0 = FFS_capacity_calls;
    rc = po_ask(&s_po, &rep_big, &calls);
    caps = FFS_capacity_calls - cap0;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the rotation did not complete");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)rep_big.completed,
                                   "the credit was reported by a call that did"
                                   " not retire the act");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep_big.reclaim_unreported,
                                   "a card that answered is not an unreported"
                                   " credit");
    TEST_ASSERT_TRUE_MESSAGE(caps >= 2u,
                             "the act did not ask the card for its volume both"
                             " times the credit needs (S0 and S10)");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(
        (uint64_t)nb, rep_big.journal_bytes_before,
        "the report does not state the bytes the card held");
    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_TRUE_MESSAGE(na > 0 && na < nb,
                             "the rotation did not shrink the journal");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(rep_big.journal_bytes_after, (uint64_t)na,
                                     "the report's after-figure is not the"
                                     " file's size");
    ASSERT_U64_M(po_cl((uint64_t)nb) - po_cl((uint64_t)na),
                 rep_big.bytes_reclaimed,
                 "the credit is not the cluster span the card gave back");
    TEST_ASSERT_TRUE_MESSAGE(rep_big.bytes_reclaimed > 0ull,
                             "64 dead rows came back as zero bytes");
    po_no_handles_open("the credit call kept a handle open");
    po_down(&s_po);

    /* (b) a card that repeats itself gives back NOTHING. The pair S10 reads
     * is the pair the act read at S0, so no cluster moved: a rotation that
     * believed its own estimate of what 64 rows weigh would report a
     * reclaim here. Nothing is owed either - the card ANSWERED.           */
    po_up(&s_po, 0u);
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_TRUE_MESSAGE(FFS_capacity_calls > 0u,
                             "the pose never asked the card for its volume");
    FFS_capacity_frozen = 1u;
    rc = po_ask(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a frozen card stopped the rotation");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)rep_big.completed,
                                   "the frozen act did not retire");
    ASSERT_U64_M(0ull, rep_big.bytes_reclaimed,
                 "bytes were reclaimed from a card whose answer never moved");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep_big.reclaim_unreported,
                                   "an answered question is not an unreported"
                                   " credit");
    FFS_capacity_frozen = 0u;
    po_down(&s_po);

    /* (c) an unlink the card would not witness costs the CREDIT, never the
     * swap: the promotion is the act's job and the card answered THOSE
     * calls, while the bytes stay OWED in reclaim_unreported. That flag is
     * what stops a completed report from claiming a reclaim nobody saw, and
     * §5.4 makes the debt travel rather than quietly vanish.               */
    po_up(&s_po, 0u);
    po_trigger_pose(live);
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the publications left no journal");
    po_run_until_ok(&s_po, &s_po_run);
    po_run_pass(&s_po, &s_po_run); /* the figures the act starts from are  *
                                    * measured, not remembered              */
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.accounting_valid);
    FFS_capacity_fail_after_remove = 1u; /* the act's one successful unlink - *
                                          * the archive at S9 - is followed by *
                                          * a volume ask the card refuses     */
    rc = po_ask(&s_po, &rep_big, &calls);
    FFS_capacity_fail_after_remove = 0u;
    FFS_capacity_fail = 0;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a volume re-read refusal failed the act");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)rep_big.completed,
                                   "the swap did not land");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)rep_big.reclaim_unreported,
                                   "an unwitnessed reclaim was reported as"
                                   " settled");
    ASSERT_U64_M(0ull, rep_big.bytes_reclaimed,
                 "bytes were reported reclaimed behind a refused re-read");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_TRUE_MESSAGE(na > 0 && na < nb,
                             "the swap the report claims is not on the card");
    po_no_handles_open("the unreported-credit call kept a handle open");
    po_down(&s_po);
}


/* ============= Round 1, finding 10: the T-B2/T-B3/T-F1 rows =============
 * The dead-row decision is made TWICE - once by the walk (a count that
 * decides whether an act is worth starting) and once by the act itself, per
 * row, against the card. These three rows pin that the second answer is the
 * one that publishes, that a kept row is the renderer's own bytes, and that
 * a card rotated twelve times in a row is a card, not a pile of residue.
 */

/* Publish one RECOVERED clip through the recovered door: a manifest and
 * journal row carrying the recovery pair, exactly as salvage leaves
 * them after a salvaged clip. */
static void po_publish_recovered(uint32_t seq, uint64_t order)
{
    vdog_segment_final_t f;
    vdog_recovered_publish_job_t rj;
    vdog_publish_result_t res;
    char act_text[512];
    char dir[VDOG_SD_PATH_MAX + 32u];
    char act[VDOG_SD_PATH_MAX + 32u];
    vdog_active_info_t ai;
    uint8_t ok = 0u;
    unsigned i;
    int n;

    pub_final_baseline(&f);
    f.capture_order = order;
    for (i = 0u; i < 8u; ++i) {
        const unsigned d = (unsigned)((seq / (1u << (4u * i))) % 16u);

        f.clip_id[40u - i] = (char)((d < 10u) ? ('0' + d) : ('a' + (d - 10u)));
    }
    strcpy(f.clip_dir, PUB_CLIPS_PREFIX);
    strcat(f.clip_dir, f.clip_id);
    f.recovered = 1u;
    f.close_reason = VDOG_SEG_CLOSE_RECOVERY;
    pub_seed_handoff(&f, 0u);
    n = snprintf(act_text, sizeof(act_text),
                 "{\"v\":1,\"device_id\":\"%s\",\"boot_id\":\"%.32s\","
                 "\"clip_id\":\"%s\",\"capture_order\":%llu,"
                 "\"firmware_version\":\"0.1.0\","
                 "\"hardware_revision\":\"xiao-esp32s3-sense-proto-a\","
                 "\"profile\":{\"width\":64,\"height\":64,\"nominal_fps\":15,"
                 "\"jpeg_quality\":40},"
                 "\"clock\":{\"source\":\"sntp\","
                 "\"start_utc\":\"2026-03-04T11:02:03.250Z\","
                 "\"uncertainty_ms\":120},\"start_boot_us\":1000000}\n",
                 PUB_DEVICE_ID, f.clip_id, f.clip_id,
                 (unsigned long long)order);
    TEST_ASSERT_TRUE(n > 0 && (size_t)n < sizeof(act_text));
    /* PUB_CLIPS_PREFIX already ends in '/': concatenate, never pub_path. */
    (void)strcpy(dir, PUB_CLIPS_PREFIX);
    (void)strcat(dir, f.clip_id);
    pub_path(act, sizeof(act), dir, "active.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(act, (const uint8_t *)act_text,
                                            (uint32_t)n));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_validate_active_file(
                               seg_sd(), &s_po_cat, f.clip_id, "active.json",
                               &ai, &ok));
    TEST_ASSERT_EQUAL_UINT8(1u, ok);
    memset(&rj, 0, sizeof(rj));
    rj.final = &f;
    rj.label_sd = seg_sd();
    rj.label_path = act;
    rj.fw_off = ai.fw_off;
    rj.fw_len = ai.fw_len;
    rj.hw_off = ai.hw_off;
    rj.hw_len = ai.hw_len;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_publish_recovered_clip(seg_sd(),
                                                              &s_po_cat, &rj,
                                                              &res),
                                  "the recovered publisher refused the pose");
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    memcpy(s_po_last_id, f.clip_id, VDOG_SEG_ID_CHARS + 1u);
}

/* Re-seal a journal line's CRC after an in-place edit (same length). */
static void po_reseal_line(char *line)
{
    char *at = strstr(line, ",\"crc32\":\"");
    char hex[VDOG_CRC32_HEX_CHARS + 1u];

    TEST_ASSERT_NOT_NULL_MESSAGE(at, "the line carries its own CRC");
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)line,
                                     (size_t)(at - line)), hex);
    (void)memcpy(at + 10u, hex, VDOG_CRC32_HEX_CHARS);
}

/* Publish through the shipped door with a close_reason of the case's choosing
 * (and the clock shape it wants): both witnesses - manifest and journal row -
 * then carry THAT reason, which is the only way a byte-identity claim can be
 * made about a real card.                                                    */
static void po_publish_as(uint32_t seq, uint64_t order,
                          vdog_seg_close_reason_t why, int clock_unknown)
{
    vdog_segment_final_t f;
    vdog_publish_job_t job;
    vdog_publish_result_t res;
    unsigned i;

    if (clock_unknown != 0) {
        pub_final_clock_unknown(&f);
    } else {
        pub_final_baseline(&f);
    }
    f.capture_order = order;
    f.close_reason = why;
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
    memcpy(s_po_last_id, f.clip_id, VDOG_SEG_ID_CHARS + 1u);
}

/* Copy the FIRST line of `text` naming `needle` and report how many lines
 * name it: "exactly one" is the shape every byte-identity claim needs, and a
 * row that appears twice is damage the case must not paper over.            */
static unsigned po_take_line(const char *text, const char *needle, char *out,
                             unsigned cap)
{
    unsigned hits = 0u;
    const char *p = text;

    while (*p != '\0') {
        const char *e = strchr(p, '\n');
        size_t len = (e != NULL) ? (size_t)(e - p) : strlen(p);
        char line[VDOG_CATALOG_LINE_MAX + 2u];

        TEST_ASSERT_TRUE_MESSAGE(len < sizeof(line),
                                 "a journal line outgrew the frozen cap");
        memcpy(line, p, len);
        line[len] = '\0';
        if (strstr(line, needle) != NULL) {
            hits++;
            if (hits == 1u) {
                TEST_ASSERT_TRUE_MESSAGE(len < cap,
                                         "the case's line buffer is too small");
                memcpy(out, line, len + 1u);
            }
        }
        if (e == NULL) {
            break;
        }
        p = e + 1;
    }
    return hits;
}

/* The highest capture_order ANY row on the card states - clip rows and
 * reserve rows alike. The trailing reserve row owes exactly this number
 * (§4.6, [R1-#1]), and the case may not remember it: a pose that hard-codes
 * a watermark proves only that it typed the same figure twice.              */
static uint64_t po_max_order(const char *text)
{
    static const char needle[] = "\"capture_order\":";
    uint64_t best = 0ull;
    const char *p = text;

    while ((p = strstr(p, needle)) != NULL) {
        uint64_t v = 0ull;
        const char *q = p + (sizeof(needle) - 1u);

        while (*q >= '0' && *q <= '9') {
            v = v * 10ull + (uint64_t)(*q - '0');
            q++;
        }
        if (v > best) {
            best = v;
        }
        p = q;
    }
    return best;
}

/* §9.2 T-B2: the walk's dead count starts the act; the CARD decides, per row,
 * what actually dies. A clip whose payload the card takes back between the
 * walk and the act keeps its row - the walk's cache publishes nothing.      */
void test_po_a_row_the_card_takes_back_is_kept(void)
{
    char live_id[VDOG_SEG_ID_CHARS + 1u];
    char gone_id[VDOG_SEG_ID_CHARS + 1u];
    char first_dead[VDOG_SEG_ID_CHARS + 1u];
    char row[VDOG_CATALOG_LINE_MAX + 2u];
    char path[VDOG_SD_PATH_MAX + 1u];
    static uint8_t payload[1792];
    char before[49152];
    char after[49152];
    unsigned hits;
    unsigned calls;
    unsigned i;
    long nb;
    long na;
    int rc;

    po_up(&s_po, 0u);
    po_publish(1u, 900ull); /* the clip that stays live throughout            */
    memcpy(live_id, s_po_last_id, VDOG_SEG_ID_CHARS + 1u);
    for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
        po_dead_clip(0x2000u + (uint32_t)i, 500ull + (uint64_t)i);
        if (i == 0u) {
            memcpy(first_dead, s_po_last_id, VDOG_SEG_ID_CHARS + 1u);
        }
    }
    /* One more clip, made dead AFTER the honest rows, and this is the row the
     * card will take back: 65 dead rows by the time the walk reads the file. */
    po_dead_clip(0x2100u, 950ull);
    memcpy(gone_id, s_po_last_id, VDOG_SEG_ID_CHARS + 1u);
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the publications left no journal");
    before[nb] = '\0';

    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE((uint64_t)VDOG_PRUNE_OLD_MIN_DEAD_ROWS +
                                     1ull,
                                     s_po.dead_rows,
                                     "the walk did not see 65 dead rows: the "
                                     "pose is not the one being claimed");

    /* The card takes that clip back, one step before the act is asked: the
     * payload stands again at the size the row declares, exactly as a
     * re-download would leave it.                                            */
    strcpy(path, PUB_CLIPS_PREFIX);
    strcat(path, gone_id);
    strcat(path, "/video.mjpg");
    memset(payload, 0xA5u, sizeof(payload));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0,
                                  ffs_seed_file(path, payload,
                                                (uint32_t)1712u),
                                  "the pose could not put the payload back");
    TEST_ASSERT_NOT_NULL_MESSAGE(ffs_find(path),
                                 "the restored payload is not on the card");

    rc = po_ask(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a row the card stands behind stopped the"
                                  " rotation");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)rep_big.completed,
                                   "the rotation never completed");
    /* The sharp figure: the walk counted 65 dead rows, the act dropped 64. */
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(
        (uint64_t)VDOG_PRUNE_OLD_MIN_DEAD_ROWS, rep_big.dead_rows_dropped,
        "the act dropped a row the card had taken back: the walk's cache"
        " published, not the card");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(2ull, rep_big.rows_kept,
                                     "the act did not keep both rows the card"
                                     " stands behind");

    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_TRUE_MESSAGE(na > 0 && na < nb,
                             "the journal did not shrink by the rows that"
                              "died");
    after[na] = '\0';
    /* the restored row stands, byte for byte as the card held it             */
    hits = po_take_line(before, gone_id, row, sizeof(row));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, hits,
                                   "the restored clip's row is not the one line"
                                   " the pose wrote");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_take_line(after, gone_id, row,
                                                    sizeof(row)),
                                   "a row the card took back was dropped");
    hits = po_take_line(after, live_id, row, sizeof(row));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, hits, "the live clip lost its row");
    /* and a row the card still denies is gone: the act is not a no-op        */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, po_take_line(after, first_dead, row,
                                                    sizeof(row)),
                                   "a row the card still denies survived the"
                                   " compaction");
    po_no_handles_open("the restore-and-rotate call kept a handle open");
    po_down(&s_po);
}

/* §9.2 T-B3: the act re-renders every kept row through the shipped builders
 * (vdog_prune_old.c:455), never byte-copies it. So for every close_reason the
 * publisher can name, and for the clock-unknown shape, the row that comes
 * back has to be the SAME BYTES the card held - not a row that merely parses.
 */
void test_po_the_kept_rows_are_the_renderers_own_bytes(void)
{
    static const vdog_seg_close_reason_t why[VDOG_SEG_CLOSE_OTA + 1u] = {
        VDOG_SEG_CLOSE_DURATION, VDOG_SEG_CLOSE_SIZE, VDOG_SEG_CLOSE_SETTINGS,
        VDOG_SEG_CLOSE_CLOCK_CHANGE, VDOG_SEG_CLOSE_SHUTDOWN,
        VDOG_SEG_CLOSE_OTA
    };
    char ids[6][VDOG_SEG_ID_CHARS + 1u];
    char row[VDOG_CATALOG_LINE_MAX + 2u];
    char want[VDOG_CATALOG_LINE_MAX + 2u];
    char before[49152];
    char after[49152];
    uint64_t water;
    unsigned calls;
    unsigned i;
    long nb;
    long na;
    int rc;

    po_up(&s_po, 0u);
    for (i = 0u; i < 6u; ++i) {
        /* the last of the six also states NO clock: start_utc renders null and
         * the card must agree (both witnesses silent)                        */
        po_publish_as(0x11u + i, 300ull + (uint64_t)i, why[i],
                      (i == 5u) ? 1 : 0);
        memcpy(ids[i], s_po_last_id, VDOG_SEG_ID_CHARS + 1u);
    }
    for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
        po_dead_clip(0x4000u + (uint32_t)i, 500ull + (uint64_t)i);
    }
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the publications left no journal");
    before[nb] = '\0';
    water = po_max_order(before);
    /* the watermark the tail owes belongs to a row that is ABOUT to be
     * dropped: 563 outranks every kept clip (300..305)                       */
    TEST_ASSERT_TRUE_MESSAGE(water > 305ull,
                             "the pose let a kept clip own the watermark: the"
                             " [R1-#1] claim is not being tested");

    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);
    rc = po_ask(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, "the rotation did not complete");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(6ull, rep_big.rows_kept,
                                     "six rows the card stands behind did not"
                                     " come back");
    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_TRUE_MESSAGE(na > 0, "the rotation left no journal");
    after[na] = '\0';

    /* (a) each kept row, byte for byte, is the line the card held before.   */
    for (i = 0u; i < 6u; ++i) {
        char was[VDOG_CATALOG_LINE_MAX + 2u];

        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                       po_take_line(before, ids[i], was,
                                                    sizeof(was)),
                                       "the pose's clip does not own one row");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_take_line(after, ids[i], row,
                                                        sizeof(row)),
                                       "a trusted clip's row is not in the new"
                                       " ledger exactly once");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, strcmp(was, row),
                                      "the re-render is not the shipped"
                                      " renderer's own bytes");
        /* and it is what the shipped builder makes for those facts TODAY     */
        TEST_ASSERT_TRUE_MESSAGE(strstr(row, "\"close_reason\":") != NULL,
                                 "the row lost the reason it was published"
                                  "with");
    }
    /* the clock-unknown row really is the null shape, not a row that forgot */
    TEST_ASSERT_TRUE_MESSAGE(strstr(after, "\"start_utc\":null") != NULL,
                             "the clock-unknown row's null did not survive the"
                             " re-render");

    /* (b) the ledger's shape: kept rows then ONE tail, the watermark the CARD
     * had, sealed by the shipped reserve builder.                            */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_reserve_rows(after, (unsigned)na),
                                   "the new ledger is not the one reserve row"
                                   " D-9 allows");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, rep_big.reserve_rows_emitted,
                                     "the owed watermark went unrecorded");
    TEST_ASSERT_EQUAL_INT('\n', (int)after[na - 1]);
    TEST_ASSERT_NULL_MESSAGE(strstr(after, "\n\n"),
                             "the new ledger holds an empty line");
    {
        unsigned want_n = po_reserve_line(want, sizeof(want), water);

        /* the tail is the file's LAST line: want_n bytes ending at na        */
        TEST_ASSERT_TRUE_MESSAGE((unsigned)na > want_n,
                                 "the new ledger is shorter than the row it"
                                  "owes");
        TEST_ASSERT_EQUAL_INT_MESSAGE(
            0, memcmp(after + na - (long)want_n, want, want_n),
            "the trailing row is not the watermark the card held");
    }
    po_no_handles_open("the byte-identity rotation kept a handle open");
    po_down(&s_po);
}

/* §9.2 T-F1: twelve rotations on ONE card, with no re-init and no settle
 * between them. A residue, a wedged phase or a row that quietly stops
 * travelling is only visible across cycles, so this is the cycle case: every
 * rotation completes, the card ends with nothing of ours on it, and the
 * ledger still names every live clip and none of the dead ones.             */
void test_po_twelve_rotations_on_one_card_leave_nothing_behind(void)
{
    char ids[12][VDOG_SEG_ID_CHARS + 1u];
    char dead_ids[12][VDOG_SEG_ID_CHARS + 1u];
    char row[VDOG_CATALOG_LINE_MAX + 2u];
    char before[49152];
    char after[49152];
    uint64_t last_reclaim = 0ull;
    unsigned live = 0u;
    unsigned cycle;
    unsigned i;
    unsigned calls;
    long nb;
    long na;
    int rc;

    po_up(&s_po, 0u);
    /* This pose spends the card: each of the twelve cycles parks 64 dead
     * clips' two surviving files plus their directory on it (a dead row's ONE
     * honest shape keeps manifest.json and frames.jsonl), about 0.8 MiB of
     * cluster per cycle. po_up leaves 1 MiB of slack over the writer's price,
     * so the room this pose's own residue needs is bought up front - once,
     * before the first publication - rather than discovered as a FULL refusal
     * in cycle nine.                                                         */
    TEST_ASSERT_TRUE_MESSAGE(FFS_base_used_bytes > (24ull * 1024ull * 1024ull),
                             "the pose's card is smaller than the pose needs");
    FFS_base_used_bytes -= 12ull * 1024ull * 1024ull;
    for (cycle = 0u; cycle < 12u; ++cycle) {
        po_publish(cycle + 1u, 1000ull + (uint64_t)cycle);
        memcpy(ids[cycle], s_po_last_id, VDOG_SEG_ID_CHARS + 1u);
        live++;
        for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
            po_dead_clip(0x1000u + (cycle * 100u) + (uint32_t)i,
                         2000ull + (uint64_t)(cycle * 100u) + (uint64_t)i);
            if (i == 0u) {
                memcpy(dead_ids[cycle], s_po_last_id, VDOG_SEG_ID_CHARS + 1u);
            }
        }
        nb = po_bytes(PO_J, before, sizeof(before));
        TEST_ASSERT_TRUE_MESSAGE(nb > 0, "a cycle started with no journal");
        before[nb] = '\0';
        po_run_until_ok(&s_po, &s_po_run);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, s_po.scan_complete,
                                        "a cycle's walk never reached EOF");
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(
            (uint64_t)VDOG_PRUNE_OLD_MIN_DEAD_ROWS, s_po.dead_rows,
            "a cycle did not pose 64 dead rows for the walk");

        rc = po_ask(&s_po, &rep_big, &calls);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                      "a rotation in the twelfth cycle"
                                       "refused");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)rep_big.completed,
                                       "a cycle's act never retired itself");
        TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_NONE,
                                       (unsigned)rep_big.why,
                                       "a completed cycle still names a"
                                        "reason");
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(
            (uint64_t)VDOG_PRUNE_OLD_MIN_DEAD_ROWS, rep_big.dead_rows_dropped,
            "a cycle did not drop the rows it was shown");
        TEST_ASSERT_EQUAL_UINT64_MESSAGE((uint64_t)live, rep_big.rows_kept,
                                         "a cycle lost a clip row that the card"
                                         " still stands behind");
        TEST_ASSERT_TRUE_MESSAGE(rep_big.bytes_reclaimed > 0ull,
                                 "a cycle that deleted 64 rows' bytes was paid"
                                 " nothing by the card");
        last_reclaim = rep_big.bytes_reclaimed;

        /* no residue of ANY kind survives a completed cycle (§5.1)          */
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_T),
                                      "a completed cycle left the scratch");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_O),
                                      "a completed cycle left the archive");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_I),
                                      "a completed cycle left its intent");
        TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_IDLE,
                                       (unsigned)s_po.rot_phase,
                                       "a completed cycle left a phase parked");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)s_po.rot_armed,
                                       "a completed cycle kept the licence");
        po_no_handles_open("a completed cycle kept a handle open");

        /* the ledger is the ledger: every live row, once, and no dead one    */
        na = po_bytes(PO_J, after, sizeof(after));
        TEST_ASSERT_TRUE_MESSAGE(na > 0 && na < nb,
                                 "the ledger grew while 64 rows died");
        after[na] = '\0';
        for (i = 0u; i < live; ++i) {
            TEST_ASSERT_EQUAL_UINT_MESSAGE(
                1u, po_take_line(after, ids[i], row, sizeof(row)),
                "a live clip's row did not survive every cycle");
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(
            0u, po_take_line(after, dead_ids[cycle], row, sizeof(row)),
            "a dead row from this cycle survived");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_reserve_rows(after, (unsigned)na),
                                       "a cycle left the ledger without its one"
                                       " watermark row");
    }
    TEST_ASSERT_TRUE_MESSAGE(last_reclaim > 0ull,
                             "the twelfth cycle reported nothing reclaimed");
    po_down(&s_po);
}


/* ============= Round 1, finding 10: the T-H1/T-H2 rows (the boot) =========
 * §6 pins the cold-boot order: init() -> compact_settle() ->
 * vdog_salvage_boot().
 * Those two rows are the ORDER itself, and they are the reason the settle is
 * the pruner's door and not 1.7's probe: 1.7's sal_journal_probe() already
 * treats a leftover catalog.jsonl.tmp / .old as a REBUILD TRIGGER, so a boot
 * that leaves our residue standing pays for a ground-truth rebuild and a
 * catalog.damaged-N.jsonl that never had to exist.
 *
 * T-H3 (a damaged journal is still salvage's, and a rotation against one
 * refuses) is the lock posed by
 * test_po_a_row_the_card_vouches_for_nothing_refuses_the_whole_rotation: our
 * act refuses and produces NO catalog.damaged-* name of its own, which is the
 * other half of the same ownership claim.
 */

static vdog_salvage_t s_po_sal;
static vdog_salvage_report_t s_po_sal_rep;

/* The residue the act can leave behind if a card dies between S5 and S8: the
 * journal the swap promoted, the archive the promote left, the scratch the
 * build abandoned, and the intent that owns all three. Built through the ONE
 * helper the settle's own cases use, so the boot pose and the settle pose
 * cannot drift apart.                                                        */
static void po_pose_residue(void)
{
    po_seed_journal(PO_J, 6u, 400ull);
    po_seed_journal(PO_O, 5u, 100ull);
    po_seed_journal(PO_T, 2u, 900ull);
    po_token_of(PO_I, PO_O, 5u, 100ull, NULL, 0u, 0);
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_I));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_T));
}

static void po_boot_salvage(int expect_rebuilt)
{
    vdog_salvage_cfg_t cfg;
    unsigned boots;
    int rc = VDOG_ERR_SALVAGE_BUDGET;

    vdog_salvage_cfg_default(&cfg);
    cfg.storage_prefix = PO_ROOT;
    cfg.verify_hash = 1u;
    cfg.budget_bytes = 1ull << 20; /* this pose's card is a handful of rows: a
                                    * pass that needs more than a MiB of grant
                                    * is not the pass being described         */
    vdog_salvage_init(&s_po_sal);
    memset(&s_po_sal_rep, 0, sizeof(s_po_sal_rep));
    /* A fresh boot re-reads the ledger too - the catalog the boot hands the
     * pass is the one it just mounted, not one an earlier leg left cached.  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&s_po_cat, seg_sd(), PO_ROOT));
    for (boots = 0u; boots < 40u; ++boots) {
        rc = vdog_salvage_boot(&s_po_sal, seg_sd(), &s_po_cat, &cfg,
                               &s_po_sal_rep);
        if (rc != VDOG_ERR_SALVAGE_BUDGET) {
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the boot's pass never completed its grant");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, s_po_sal_rep.mount_allowed,
                                    "a card with nothing wrong refused its"
                                     "mount");
    if (expect_rebuilt == 0) {
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, s_po_sal_rep.catalog_rebuilt,
                                        "the settle did not keep 1.7's probe"
                                         "off"
                                        " our residue: the boot rebuilt a"
                                         "ledger"
                                        " nobody damaged");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_SALVAGE_VERDICT_CLEAN,
                                       (int)s_po_sal_rep.verdict,
                                       "a residue-free boot is not CLEAN");
    } else {
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, s_po_sal_rep.catalog_rebuilt,
                                        "without the settle the probe is what"
                                        " finds our residue - and it rebuilds"
                                        " instead of reconciling");
    }
}

static unsigned po_damaged_ledgers(void)
{
    unsigned n = 0u;
    unsigned i;

    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists != 0u &&
            strstr(FFS_nodes[i].path, "catalog.damaged-") != NULL) {
            n++;
        }
    }
    return n;
}

void test_po_the_settle_before_the_boot_is_the_order_that_works(void)
{
    char text[8192];
    long nb;

    /* (a) the order §6 pins: the settle first, then the pass. Our residue is
     * gone before 1.7's probe ever looks, so the boot has nothing to rebuild
     * and no damaged ledger to name.                                        */
    po_up(&s_po, 0u);
    po_pose_residue();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, po_settle_ask(&s_po, &rep_big, NULL),
                                  "the settle refused the residue the pose"
                                   "built");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the settle left no journal to boot on");
    po_boot_salvage(0);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, po_damaged_ledgers(),
                                   "the settle-first boot still made a damaged"
                                   " ledger");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_J),
                                  "the boot threw the ledger away");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    po_down(&s_po);

    /* (b) the order that must not be used: the SAME card, the SAME residue,
     * and nobody asked the settle. 1.7's probe finds the .old and the .tmp,
     * calls them what they are to it - a rebuild trigger - and moves the
     * standing ledger aside as catalog.damaged-0.jsonl. This half is a lock
     * on SHIPPED 1.7 behaviour: it is what the settle exists to prevent, and
     * if 1.7 ever stops treating our residue as a trigger, the case says so
     * rather than quietly passing.                                           */
    po_up(&s_po, 0u);
    po_pose_residue();
    po_boot_salvage(1);
    TEST_ASSERT_TRUE_MESSAGE(po_damaged_ledgers() > 0u,
                            "the settle-less boot rebuilt without naming a"
                            " damaged ledger");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1,
                                  po_exists("/vdog/v1/catalog.damaged-0.jsonl"),
                                  "1.7's rebuild no longer moves the incumbent"
                                  " aside under the pinned name");
    po_down(&s_po);
}


/* §9.2 T-C7: the inter-call re-check. A build that parks keeps its scratch,
 * and the next call has to be sure it is still writing the SAME ledger it
 * started from. The writer appends while we are parked - that is the whole
 * point of a bounded call - so the act re-stats the journal it is rebuilding
 * (vdog_prune_old.c:1885) and, when the size is not the one it started from,
 * RETIRES the scratch and rebuilds from what the card actually holds. A build
 * that believed its own stale file would promote a ledger that silently lost
 * the row the writer added.                                                  */
void test_po_a_journal_that_grew_between_calls_is_built_afresh(void)
{
    char late_id[VDOG_SEG_ID_CHARS + 1u];
    char live_id[VDOG_SEG_ID_CHARS + 1u];
    char row[VDOG_CATALOG_LINE_MAX + 2u];
    char before[49152];
    char after[49152];
    unsigned renames0;
    unsigned calls;
    int rc;
    long nb;
    long na;

    po_up(&s_po, 2u); /* two rows per call: the first one is a real park     */
    po_trigger_pose(live_id);
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the pose left no journal");
    before[nb] = '\0';

    rc = vdog_pruner_compact(&s_po, &rep_big);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "the pose did not make the build park");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_BUILD,
                                   (unsigned)s_po.rot_phase,
                                   "a parked build is not the build phase");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_T),
                                  "the parked call made no scratch to keep");

    /* The writer appends while our scratch is parked. This is the ordinary
     * shape of a device that keeps working between two bounded calls.       */
    /* order 300, BELOW the dead rows' 563: the watermark the ledger owes
     * after this act belongs to a row that died, so the tail is owed and the
     * case can pin it.                                                       */
    po_publish(0x77u, 300ull);
    memcpy(late_id, s_po_last_id, VDOG_SEG_ID_CHARS + 1u);
    renames0 = FFS_calls[FFS_OP_RENAME];

    rc = po_ask(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a journal that grew under the build was not"
                                  " rebuilt from truth");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)rep_big.completed,
                                   "the act never retired itself");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE((uint64_t)VDOG_PRUNE_OLD_MIN_DEAD_ROWS,
                                     rep_big.dead_rows_dropped,
                                     "the rebuilt ledger dropped the wrong"
                                      "set");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(4ull, rep_big.rows_kept,
                                     "the kept set is not the four rows the"
                                      "card"
                                     " stands behind");
    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_TRUE_MESSAGE(na > 0, "the act left no journal");
    after[na] = '\0';
    /* the sharp pin: a scratch resumed from before the append does not know
     * this row exists, and promoting it is exactly the bug this row is about */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_take_line(after, late_id, row,
                                                    sizeof(row)),
                                   "the row the writer added between calls was"
                                   " built out of the ledger: the act promoted"
                                   " a scratch of a file that no longer"
                                    "exists");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_take_line(after, live_id, row,
                                                    sizeof(row)),
                                   "a trusted row was lost on the rebuild");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(renames0 + 2u, FFS_calls[FFS_OP_RENAME],
                                   "the rotation is not the two renames the act"
                                   " is");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_reserve_rows(after, (unsigned)na),
                                   "the rebuilt ledger is not the one watermark"
                                   " row D-9 allows");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    po_no_handles_open("the rebuilt rotation kept a handle open");
    po_down(&s_po);
}



/* §6 E-1 + E-2 with the witness those two rows actually name: `dead_rows`.
 * E-1 is `J` alone and E-2 is `J` + `T`; both say the SAME thing about the
 * account - nothing was reclaimed, so the count the scan made stands. A
 * settle that quietly folded the scratch's bytes into the credit, or cleared
 * the count because it had just been in the file, would keep every "the file
 * is right" pin in the battery and still be wrong. So the count is read off
 * the instance BEFORE the settle and demanded AFTER it, with the card's own
 * volume answer unmoved as the second half of the same claim.
 */
void test_po_e1_e2_the_settle_reclaims_nothing_it_did_not_delete(void)
{
    char live_id[VDOG_SEG_ID_CHARS + 1u];
    char keep[32768];
    long jl0, jl1;
    uint64_t dead_before;
    unsigned cap_calls0;
    unsigned rm0, rn0;

    /* (a) E-1: `J` only. The settle is asked and answers without removing a
     * thing: no unlink, no rename, no write, and the account untouched.     */
    po_up(&s_po, 0u);
    po_trigger_pose(live_id);
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);
    dead_before = s_po.dead_rows;
    cap_calls0 = FFS_capacity_calls;
    rm0 = FFS_calls[FFS_OP_REMOVE];
    rn0 = FFS_calls[FFS_OP_RENAME];
    TEST_ASSERT_TRUE_MESSAGE(dead_before >= VDOG_PRUNE_OLD_MIN_DEAD_ROWS,
                             "the E-1 pose has no dead rows to carry");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, po_settle_ask(&s_po, &rep_big, NULL),
                                  "E-1: the settle refused a clean card");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(dead_before, s_po.dead_rows,
                                     "E-1: `J` alone and the dead count moved");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, rep_big.bytes_reclaimed,
                                     "E-1: the settle reported a reclamation");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(rm0, FFS_calls[FFS_OP_REMOVE],
                                   "E-1: the settle removed something");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(rn0, FFS_calls[FFS_OP_RENAME],
                                   "E-1: the settle renamed something");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(cap_calls0, FFS_capacity_calls,
                                   "E-1: the settle had to ASK the volume to"
                                   " discover it had reclaimed nothing");
    po_down(&s_po);

    /* (b) E-2: `J` + `T`. The scratch goes and nothing else does: the journal
     * keeps its bytes, the count keeps its value, the credit stays zero, and
     * the card's free space is the same number it was.                      */
    po_up(&s_po, 0u);
    po_trigger_pose(live_id);
    po_run_until_ok(&s_po, &s_po_run);
    dead_before = s_po.dead_rows;
    cap_calls0 = FFS_capacity_calls;
    rm0 = FFS_calls[FFS_OP_REMOVE];
    rn0 = FFS_calls[FFS_OP_RENAME];
    jl0 = po_bytes(PO_J, keep, sizeof(keep));
    TEST_ASSERT_TRUE_MESSAGE(jl0 > 0, "the E-2 pose left no journal");
    po_write(PO_T, "{\"op\":\"clip\"}\n{\"op\":\"clip\"}\n");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, po_settle_ask(&s_po, &rep_big, NULL),
                                  "E-2: the settle refused an orphan scratch");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_T),
                                  "E-2: `T` survived the settle that owns it");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    jl1 = po_bytes(PO_J, keep, sizeof(keep));
    TEST_ASSERT_TRUE_MESSAGE(jl0 == jl1,
                             "E-2: the settle edited the standing journal");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(dead_before, s_po.dead_rows,
                                     "E-2: the scratch went and the dead count"
                                     " moved with it - nothing was ever"
                                      "reclaimed");
    /* [R3-#2 re-pin, disclosed] E-2 DOES remove the scratch, and the card
     * counts that file's ONE allocation, so the honest credit at this face
     * is exactly one 4,096-byte cluster - the card's answer for the one
     * removal this settle performed, asked BEFORE the unlink and after it.
     * The old zero held only on the stale-cached "before" side round 3
     * retired; the ROW's ban is on crediting what was NOT deleted, and the
     * journal's bytes (jl0 == jl1 above) and the dead count still pin that
     * nothing else was billed. E-1's leg above pins the true zero: a settle
     * that removes nothing credits nothing AND asks the volume nothing.   */
    TEST_ASSERT_EQUAL_UINT64_MESSAGE((uint64_t)(FFS_sec_per_clus * 512u),
                                     rep_big.bytes_reclaimed,
                                     "E-2: the credit is not exactly the ONE"
                                     " cluster the removed scratch held");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, rep_big.reclaim_unreported,
                                     "E-2: an unwitnessed unlink was carried"
                                     " forward from a scratch removal");
    /* No cap-call pin here on purpose: E-2 DOES remove a file, and the only
     * way the module is allowed to say how much that freed is the card's own
     * volume answer (plan: credit comes from a pru_read_volume() delta and
     * nowhere else). What the row forbids is the REPORT, and the two figures
     * above are the report.                                                  */
    po_no_handles_open("E-2: the settle kept a handle open");
    po_down(&s_po);
}



/* ============ Round 1, finding 10, second cut: T-C2, T-C3, T-C5, T-A11,
 * ============ T-R2, T-D3. Each case is one §9.2 row, named in its own
 * ============ comment, and each pins a figure that row itself names.
 */

/* §9.2 T-C2 (verdict V2-H1), three faces asked apart.
 *  (a) a COMPLETED eviction pass pays no stat of the LEDGER: the walk is a
 *      chunked stream and the byte figure the trigger divides by is the offset
 *      it committed to, so `catalog.jsonl` is read and never stat'd;
 *  (b) `journal_bytes` is exactly that: the size a completed pass read;
 *  (c) the ACT's S1/S3 stat pair is what closes the swap, and a card that
 *      refuses the stat publishes nothing: no rename lands and no archive or
 *      record survives the refusal.
 */
void test_po_a_pass_pays_no_stat_and_a_refused_stat_publishes_nothing(void)
{
    static char big[49152];
    vdog_pruner_status_t st;
    char live_id[VDOG_SEG_ID_CHARS + 1u];
    unsigned rn0, rm0;
    unsigned calls;
    long jb;
    int rc;

    /* (a) + (b): the pass, measured against the card.                        */
    po_up(&s_po, 0u);
    po_trigger_pose(live_id);
    ffs_path_arm_exact(PO_J);
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, s_po.scan_complete,
                                    "the pose's pass never completed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_count_hits[FFS_OP_STAT],
                                   "T-C2(a): the pass stat'd the ledger - its"
                                   " byte figure is the offset the walk"
                                   " committed to [V2-H1]");
    TEST_ASSERT_TRUE_MESSAGE(FFS_count_hits[FFS_OP_READ] > 0u,
                             "the ruler is not armed on the file the walk"
                              "reads");
    jb = po_bytes(PO_J, big, sizeof(big));
    TEST_ASSERT_TRUE_MESSAGE(jb > 0, "the pose left no journal to divide by");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_eval(&s_po, &st));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE((uint64_t)jb, st.journal_bytes,
                                     "T-C2(b): journal_bytes is not the offset"
                                     " the completed pass committed to");
    po_down(&s_po);

    /* (c): every stat the card can refuse. The act's first act of business is
     * the S1 stat of the ledger; with the class refused it must not reach a
     * single rename, and it must not leave an archive or a record standing.  */
    po_up(&s_po, 0u);
    po_trigger_pose(live_id);
    po_run_until_ok(&s_po, &s_po_run);
    rn0 = FFS_calls[FFS_OP_RENAME];
    rm0 = FFS_calls[FFS_OP_REMOVE];
    FFS_fail_from[FFS_OP_STAT] = 1; /* EVERY stat the card is asked for      */
    rc = po_ask(&s_po, &rep_big, &calls);
    FFS_fail_from[FFS_OP_STAT] = 0; /* and given back                        */
    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                  "T-C2(c): the rotation completed over a card"
                                  " that refused the stat the swap is priced"
                                   "on");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(rn0, FFS_calls[FFS_OP_RENAME],
                                   "T-C2(c): a refused stat still let a rename"
                                   " through");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_J),
                                  "T-C2(c): the standing ledger is gone and the"
                                  " act answered nothing");
    (void)rm0;
    po_no_handles_open("T-C2(c): the refused act kept a handle open");
    po_down(&s_po);
}

/* §9.2 T-C3 + T-C5, the two figures a parked walk can get wrong in opposite
 * directions. The dead rows are the LAST lines of the pose's ledger, so the
 * final dead row's bytes are owed by the flush that runs AFTER the walk loop:
 * a fold that lived only inside the callback leaves this number short, and one
 * that ran before `*io_offset` advanced makes the resumed call count the parked
 * row twice. Both faces are pinned against the card's own bytes, summed here
 * line by line and not read back out of the module. T-C5 is the same resume
 * from the writing side: an append that resumed without seeking to its own
 * length would put every re-written row in the ledger twice.
 */
void test_po_the_dead_byte_account_is_the_cards_own_sum_across_a_resume(void)
{
    static char before[49152];
    char live_id[VDOG_SEG_ID_CHARS + 1u];
    char dids[VDOG_PRUNE_OLD_MIN_DEAD_ROWS][VDOG_SEG_ID_CHARS + 1u];
    char row[VDOG_CATALOG_LINE_MAX + 2u];
    uint64_t expect = 0ull;
    uint64_t flat_bytes;
    uint64_t flat_rows;
    const char *line = NULL;
    unsigned len = 0u;
    unsigned calls;
    long nb;
    unsigned i;

    /* one instance, the honest pose, and the dead ids kept as the card made
     * them - an id invented here is not the id the row names                */
    po_up(&s_po, 0u);
    for (i = 0u; i < 3u; ++i) {
        po_publish(i + 1u, 100ull + (uint64_t)i);
        if (i == 0u) {
            memcpy(live_id, s_po_last_id, VDOG_SEG_ID_CHARS + 1u);
        }
    }
    for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
        po_dead_clip(0x1000u + (uint32_t)i, 500ull + (uint64_t)i);
        memcpy(dids[i], s_po_last_id, VDOG_SEG_ID_CHARS + 1u);
    }
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the pose left no ledger to account for");
    before[nb] = '\0';
    /* A reserve row is OPTIONAL (§4.5), and the pose needs the ledger's last
     * line to be one of the dead rows. Nothing is invented here: the lines
     * that stay are all lines the shipped publisher wrote.                  */
    for (;;) {
        long end = nb;
        long st;

        while (end > 0 && before[end - 1] == '\n') {
            end--; /* the file's own terminators are not a line             */
        }
        st = end;
        while (st > 0 && before[st - 1] != '\n') {
            st--;
        }
        if (st == end || strstr(before + st, "\"op\":\"reserve\"") == NULL) {
            break;
        }
        before[st] = '\0'; /* what stays is every line the writer wrote      */
        nb = st;
    }
    po_write(PO_J, before);
    for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
        TEST_ASSERT_TRUE_MESSAGE(po_line_of(before, (unsigned)nb, dids[i],
                                            &line, &len),
                                 "a dead row of the pose is not in the ledger");
        expect += (uint64_t)len + 1ull; /* the line AND its newline: the row  */
    }
    /* the sharp shape the row is about: the ledger's very LAST line is one of
     * those dead rows, so its bytes exist only for the post-loop flush      */
    {
        long end = nb;
        long st;

        while (end > 0 && before[end - 1] == '\n') {
            end--;
        }
        st = end;
        while (st > 0 && before[st - 1] != '\n') {
            st--;
        }
        TEST_ASSERT_TRUE_MESSAGE(po_line_of(before, (unsigned)nb,
                                          dids[VDOG_PRUNE_OLD_MIN_DEAD_ROWS-1u],
                                            &line, &len),
                                 "the pose's final line is not a dead row");
        TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)(end - st), len,
                                       "the row the account cannot see is not"
                                        "the"
                                       " one at the end of the file");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(line, before + st, len),
                                      "the row the post-loop flush owes is not"
                                       "the"
                                      " file's last line");
    }

    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);
    flat_bytes = s_po.dead_bytes;
    flat_rows = s_po.dead_rows;
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(expect, s_po.dead_bytes,
                                     "T-C3: the flat pass did not fold every"
                                      "dead"
                                     " row's bytes - the last line's are owed"
                                      "by"
                                     " the flush after the walk");

    /* The same card and the same account through a grant that parks the walk
     * again and again: the number comes out IDENTICAL, neither short (a row
     * never folded) nor long (a parked row folded twice).                  */
    po_down(&s_po);
    po_up(&s_po, 2u);
    for (i = 0u; i < 3u; ++i) {
        po_publish(i + 1u, 100ull + (uint64_t)i);
    }
    for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
        po_dead_clip(0x1000u + (uint32_t)i, 500ull + (uint64_t)i);
    }
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(flat_rows, s_po.dead_rows,
                                     "T-C3: the parked walk counted a different"
                                      "set"
                                     " of rows than the flat one");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(flat_bytes, s_po.dead_bytes,
                                     "T-C3: a walk parked and resumed does not"
                                      "add"
                                     " to the same dead-byte account [H3]");

    /* T-C5's face on the same resume: the ROTATION that follows the parked
     * build is what writes the ledger, so ask for it and then count rows. An
     * append that resumed without seeking to its own length would put every
     * re-written row in the file twice, and a build that lost its place would
     * leave a dead row standing.                                            */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, po_ask(&s_po, &rep_big, &calls),
                                  "T-C5: the rotation off the parked build did"
                                  " not complete");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)rep_big.completed,
                                   "T-C5: the resumed rotation never retired");
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the resumed act left no ledger");
    before[nb] = '\0';
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_take_line(before, live_id, row,
                                                    sizeof(row)),
                                   "T-C5: the trusted row is not in the ledger"
                                   " exactly once after a resumed build");
    for (i = 0u; i < 4u; ++i) {
        TEST_ASSERT_EQUAL_UINT_MESSAGE(
            0u, po_take_line(before, dids[i], row, sizeof(row)),
            "T-C5: a dead row came back out of a scratch that resumed without"
            " seeking");
    }
    po_down(&s_po);
}

/* §9.2 T-A11: the two new byte figures are REPORT figures and nothing else.
 * `compaction_needed` and `dead_rows` are the shipped account's, and the only
 * way to show a threshold did not leak into them is to move the bytes under
 * the verdict and ask again - both ways, so a rule that needed the bytes (or
 * one that let them veto) reddens.                                           */
void test_po_the_byte_figures_move_neither_the_count_nor_the_verdict(void)
{
    char live_id[VDOG_SEG_ID_CHARS + 1u];
    vdog_pruner_status_t st;
    uint64_t rows0;
    uint8_t need0;

    po_up(&s_po, 0u);
    po_trigger_pose(live_id);
    po_run_until_ok(&s_po, &s_po_run);
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.scan_complete);
    rows0 = s_po.dead_rows;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_eval(&s_po, &st));
    need0 = st.compaction_needed;
    TEST_ASSERT_TRUE_MESSAGE(rows0 >= VDOG_PRUNE_OLD_MIN_DEAD_ROWS,
                             "the pose has no dead rows to hold still");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, need0,
                                    "the pose does not owe a compaction");

    /* (a) the bytes are absurd: the count and the verdict do not move.       */
    s_po.dead_bytes = 0x7fffffffffffffffull;
    s_po.journal_bytes = 1ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_eval(&s_po, &st));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(rows0, st.dead_rows,
                                     "T-A11: the dead count followed"
                                      "dead_bytes");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(need0, st.compaction_needed,
                                    "T-A11: compaction_needed is a function of"
                                    " the byte figures [V2 ruling]");

    /* (b) the bytes say the waste is nothing: rows still owe the rotation.   */
    s_po.dead_bytes = 0ull;
    s_po.journal_bytes = 0x7fffffffffffffffull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_eval(&s_po, &st));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(rows0, st.dead_rows,
                                     "T-A11: the dead count followed"
                                      "journal_bytes");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, st.compaction_needed,
                                    "T-A11: zero dead_bytes talked the verdict"
                                    " out of owing a rotation");
    po_down(&s_po);
}

/* §9.2 T-R2: the artifact names are told apart by strcmp, never by a substring
 * ruler - 1.7's lesson, learned the expensive way. The pose is E-3: the ledger
 * stands, the scratch and a valid record stand beside it, and the settle's
 * whole card traffic is `catalog.jsonl.swap.tmp` and `catalog.jsonl.old.intent`
 * - a name that CONTAINS the archive's name as a prefix. A ruler that compared
 * substrings would count the record's removal as archive traffic; the module
 * itself must not either, because it is the same two names.
 */
void test_po_the_ruler_on_the_journal_name_counts_only_the_journal(void)
{
    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 4u, 300ull);
    po_seed_journal(PO_T, 2u, 900ull);
    po_token_of(PO_I, PO_J, 4u, 300ull, PO_T, 2u, 0); /* E-3's own record    */
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));

    /* (a) armed on the ARCHIVE's whole name: the settle removes the scratch
     * and the record, and neither of those is the archive - though one of
     * them is the archive's name with a suffix on it.                       */
    ffs_path_arm_exact(PO_O);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, po_settle_ask(&s_po, &rep_big, NULL),
                                  "T-R2: the E-3 settle did not complete");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_count_hits[FFS_OP_REMOVE],
                                   "T-R2: a ruler on catalog.jsonl.old counted"
                                    "the"
                                   " record under it - the ruler is not"
                                    "comparing"
                                   " whole names [1.7 R6-9]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, FFS_count_hits[FFS_OP_RENAME],
                                   "T-R2: a ruler on catalog.jsonl.old counted"
                                    "a"
                                   " sibling's rename");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));

    /* (b) the same card, armed on the RECORD's name: the very same removal is
     * counted, so the zeros above are a name answer and not a dead ruler.   */
    po_seed_journal(PO_T, 2u, 900ull);
    po_token_of(PO_I, PO_J, 4u, 300ull, PO_T, 2u, 0);
    ffs_path_arm_exact(PO_I);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, po_settle_ask(&s_po, &rep_big, NULL),
                                  "T-R2: the second E-3 settle did not"
                                   "complete");
    TEST_ASSERT_TRUE_MESSAGE(FFS_count_hits[FFS_OP_REMOVE] > 0u,
                             "T-R2: the whole-name ruler cannot see the file it"
                              "is"
                             " armed on - the pin above would be vacuous");
    ffs_path_arm_exact(NULL);
    po_down(&s_po);
}

/* §9.2 T-D3: the record is believed by its CRC OVER ITS OWN BYTES, so a
 * render that is not canonical - here one number written with leading zeros,
 * which a strncmp-based reader would still read as 5 - is a refusal, not
 * something to repair. Nothing on the card moves.                           */
void test_po_a_non_canonical_record_licenses_nothing(void)
{
    char body[192];
    char text[VDOG_PRUNE_OLD_INTENT_MAX + 2u];
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    char last[VDOG_SEG_ID_CHARS + 1u];
    char probe[8192];
    uint64_t ob;
    int n;

    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 6u, 400ull);
    po_seed_journal(PO_O, 5u, 100ull);
    po_seed_journal(PO_T, 2u, 900ull);
    /* the same record po_token_of writes, with pre_bytes spelled 0000000005:
     * the same NUMBER, a render the module is not allowed to read.          */
    po_id(last, 4u);
    ob = (uint64_t)po_bytes(PO_O, probe, sizeof(probe));
    TEST_ASSERT_TRUE_MESSAGE(ob > 0, "the archive the record names is absent");
    n = snprintf(body, sizeof(body),
                 "{\"v\":1,\"pre_bytes\":%019llu,\"pre_rows\":%llu,"
                 "\"new_bytes\":%llu,\"new_rows\":%llu,"
                 "\"last_clip_id\":\"%s\",\"last_capture_order\":%llu",
                 (unsigned long long)ob, (unsigned long long)5ull,
                 (unsigned long long)ob, (unsigned long long)5ull,
                 last, (unsigned long long)104ull);
    TEST_ASSERT_TRUE_MESSAGE(n > 0 && (size_t)n < sizeof(body),
                             "the pose's record outgrew its buffer");
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)body, (size_t)n), hex);
    n = snprintf(text, sizeof(text), "%s,\"crc32\":\"%s\"}\n", body, hex);
    TEST_ASSERT_TRUE_MESSAGE(n > 0 && (size_t)n <= VDOG_PRUNE_OLD_INTENT_MAX,
                             "the pose's record outgrew the frozen record");
    po_write(PO_I, text);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_I),
                                  "the non-canonical record is not on the"
                                   "card");

    TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, po_settle_ask(&s_po, &rep_big, NULL),
                                  "T-D3: a record that is not a canonical"
                                   "render"
                                  " was repaired and believed");
    TEST_ASSERT_NOT_EQUAL_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_NONE,
                                  (unsigned)rep_big.why,
                                  "T-D3: the refusal named no reason");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_O),
                                  "T-D3: a record nothing signed for removed"
                                   "the"
                                  " archive");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_I),
                                  "T-D3: the settle took back a record it did"
                                   "not"
                                  " believe - that is somebody else's token");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    po_no_handles_open("T-D3: the refused settle kept a handle open");
    po_down(&s_po);
}



/* §9.2 T-S1: the 1.15 soak proxy at the scale the row names. One thousand
 * clips live on one card, and the journal is compacted down again and again -
 * each cycle taking another batch of clips' payloads away (the ONE honest
 * shape a dead row has) and then asking for a rotation. Every cycle has to
 * CONVERGE, the ledger has to end up no bigger than the rows it kept can
 * account for, one rotation's card traffic has to stay inside the §4.7 law,
 * and no artifact of any rotation may survive a completed one.
 *
 * What this case does NOT observe, stated plainly: it is a HOST proxy on the
 * fake card. It says nothing about a real FAT volume's cluster behaviour, no
 * real card is involved, and the 1.15 soak's own row stays open.
 */
void test_po_a_thousand_clips_compact_down_and_leave_nothing_behind(void)
{
    static char ids[1000][VDOG_SEG_ID_CHARS + 1u];
    static char text[400000];
    static char row[VDOG_CATALOG_LINE_MAX + 2u];
    unsigned rotations = 0u;
    unsigned killed = 0u;
    unsigned cycle;
    long nb;
    long cap;

    po_up(&s_po, 0u);
    /* A thousand clips is a THOUSAND directories, each keeping its manifest
     * and its index after its payload goes: this pose spends the card, so it
     * buys the room once, up front, the way the twelve-rotation case does.  */
    TEST_ASSERT_TRUE_MESSAGE(FFS_base_used_bytes > (24ull * 1024ull * 1024ull),
                             "the pose's card is smaller than the pose needs");
    FFS_base_used_bytes -= 20ull * 1024ull * 1024ull;

    for (cycle = 0u; cycle < 1000u; ++cycle) {
        po_publish(cycle + 1u, 100ull + (uint64_t)cycle);
        memcpy(ids[cycle], s_po_last_id, VDOG_SEG_ID_CHARS + 1u);
    }
    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_TRUE_MESSAGE(nb > 100000,
                             "a thousand publications did not fill a ledger");

    /* Batches fall in size as the ledger itself shrinks: the trigger asks for
     * dead bytes >= journal / 8 (§4.5), and a 270 KB ledger needs a bigger
     * batch than a 30 KB one. A hundred clips stay live to the end.        */
    for (cycle = 0u; cycle < 16u; ++cycle) {
        unsigned batch;
        unsigned lines = 0u;
        unsigned i;
        long jn;

        /* The batch the §4.5 trigger will accept, read off the card: a
         * rotation is owed dead bytes >= journal / 8, so the batch is an
         * eighth of the ledger's own lines, plus a few for the rounding and
         * for the reserve row it leaves behind - never below the frozen 64. */
        jn = po_bytes(PO_J, text, sizeof(text));
        TEST_ASSERT_TRUE_MESSAGE(jn > 0, "T-S1: a cycle started on no ledger");
        for (i = 0u; i < (unsigned)jn; ++i) {
            if (text[i] == '\n') {
                lines++;
            }
        }
        TEST_ASSERT_TRUE_MESSAGE(lines > 0u, "T-S1: the ledger has no lines");
        batch = (lines / 8u) + 4u;
        if (batch < VDOG_PRUNE_OLD_MIN_DEAD_ROWS) {
            batch = VDOG_PRUNE_OLD_MIN_DEAD_ROWS;
        }
        if (killed + batch > 936u) { /* sixty-four clips stay live to the end */
            batch = 936u - killed;
        }
        if (batch < VDOG_PRUNE_OLD_MIN_DEAD_ROWS) {
            break;
        }
        for (i = 0u; i < batch; ++i) {
            char path[VDOG_SD_PATH_MAX + 1u];

            strcpy(path, PUB_CLIPS_PREFIX);
            strcat(path, ids[999u - (killed + i)]); /* the NEWEST go first:  */
            /* and the newest dying is exactly the shape that owes the ledger
             * its trailing watermark row (§4.5 / D-9), so this pose checks
             * the tail too and not only the body.                           */
            strcat(path, "/video.mjpg");
            TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(seg_sd(), path));
        }
        killed += batch;
        po_run_until_ok(&s_po, &s_po_run);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, s_po.accounting_valid,
                                        "T-S1: the account went stale on a card"
                                        " nothing faulted");
        {   /* [R3-cov] Audit 7's ask: an INDEPENDENT per-call driver
             * census for the rotation, not just the final report's own
             * metadata figure. po_ask's guarantees are mirrored here
             * (no directory handle survives a call; a park moves the
             * cursor or the phase) and TWO census rules are added on
             * top: no call may ask the card more than the ceiling
             * below (MEASURED at this head with slack - the bound is
             * the point, the number is not), and no call may PUBLISH a
             * price ABOVE what the card actually counted behind it. A
             * billing fold that double-counted, or a door stamping a
             * figure the card never saw, reddens here.                    */
            unsigned snap_t[FFS_OP_COUNT];
            unsigned total_census = 0u;
            unsigned max_call = 0u;
            unsigned call_n;
            int rc_c = VDOG_ERR_PRUNER_BUDGET;

            ffs_counters_snapshot(snap_t);
            for (call_n = 0u; call_n < 512u; ++call_n) {
                unsigned s0[FFS_OP_COUNT];
                uint64_t off0 = s_po.rot_scan_off;
                uint8_t phase0 = (uint8_t)s_po.rot_phase;
                unsigned d = 0u;
                unsigned q;

                ffs_counters_snapshot(s0);
                rc_c = vdog_pruner_compact(&s_po, &rep_big);
                for (q = 0u; q < (unsigned)FFS_OP_COUNT; ++q) {
                    d += FFS_calls[q] - s0[q];
                }
                if (d > max_call) {
                    max_call = d;
                }
                total_census += d;
                TEST_ASSERT_EQUAL_UINT_MESSAGE(
                    0u, vdog_sd_dir_open_count(seg_sd()),
                    "T-S1: a compaction call ended with a directory handle"
                    " still open");
                TEST_ASSERT_TRUE_MESSAGE(
                    (unsigned)rep_big.driver_ops_last <= d,
                    "T-S1: a call published a price above the card's own"
                    " census for it");
                if (rc_c != VDOG_ERR_PRUNER_BUDGET) {
                    break;
                }
                TEST_ASSERT_TRUE_MESSAGE(s_po.rot_scan_off != off0 ||
                                             (uint8_t)s_po.rot_phase !=
                                                 phase0,
                                         "T-S1: the act parked without moving"
                                         " anything");
            }
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc_c,
                                          "T-S1: a rotation over a thousand"
                                          " clips did not converge");
            TEST_ASSERT_TRUE_MESSAGE(total_census > 0u,
                                     "T-S1: the whole rotation paid the card"
                                     " nothing - the census is vacuous");
            /* MEASURED at this head: the busiest single call of the
             * thousand-clip rotation asked the card 598 questions on the
             * FULL-suite ordering (hand-picked subsets measure less - the
             * card state each call inherits depends on what ran before).
             * The line grant, the stat fold and the emission cap together
             * bound a call; the figure is the CEILING bar: a door that
             * stopped bounding a call jumps this off the card, while an
             * honest re-ordering may only ever come out lower.            */
            {   /* A CEILING, stated honestly: the metered part of any one
                 * call cannot pass the call-wide stat lease (the shipped
                 * default of 256 is what this pose leaves armed), and the
                 * unmetered scan chatter on top of it measured 598 asks on
                 * the battery's ordering and 638 in hand-picked subsets
                 * (window reads straddle lines differently as the cursor
                 * restarts - the figure is card-state-ordering-sensitive,
                 * so an exact equality would pin the harness, not the
                 * module). Four lease-widths is the bar: a door that
                 * stopped bounding a call re-buys whole scan segments per
                 * call and crosses it at once - the round-2 livelock shape
                 * paid multiples of this for one parked line. The census-
                 * truth pin and the handle pin beside this carry the
                 * honesty; this one carries the bound.                     */
                char dt[64];
                const unsigned bar =
                    4u * VDOG_PRUNER_DEFAULT_STAT_BUDGET;

                (void)snprintf(dt, sizeof(dt),
                               "T-S1: bounded door: max_call=%u (bar %u)",
                               max_call, bar);
                TEST_ASSERT_TRUE_MESSAGE(max_call > 0u && max_call <= bar,
                                         dt);
            }
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)rep_big.completed,
                                       "T-S1: the rotation did not retire"
                                        "itself");
        {   /* §4.7's law is the METADATA budget of the latched commit
             * section, and at this scale it is the number that matters: a
             * rotation of a 270 KB ledger must not pay one metadata ask per
             * kept row.                                                     */
            char diag[96];

            (void)snprintf(diag, sizeof(diag),
                           "T-S1: meta %u driver %u over the §4.7 law",
                           (unsigned)rep_big.meta_ops_last,
                           (unsigned)rep_big.driver_ops_last);
            TEST_ASSERT_TRUE_MESSAGE(rep_big.meta_ops_last <=
                                         VDOG_PRUNE_OLD_COMMIT_OPS,
                                     diag);
        }
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
        po_no_handles_open("T-S1: a completed rotation kept a handle open");
        rotations++;
    }

    TEST_ASSERT_TRUE_MESSAGE(rotations >= 10u,
                             "T-S1: the pose did not reach the rotations the"
                              "row"
                             " asks the proxy to show");
    /* The ledger is no bigger than what it kept: rows_kept rows at the line
     * cap, plus the 512 B the row's own bound allows.                      */
    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "T-S1: the last rotation left no ledger");
    text[nb] = '\0';
    cap = ((long)rep_big.rows_kept * (long)VDOG_CATALOG_LINE_MAX) + 512L;
    TEST_ASSERT_TRUE_MESSAGE(nb <= cap,
                             "T-S1: the ledger outgrew the rows it kept - the"
                             " compaction is not compacting");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_take_line(text, ids[0u], row,
                                                    sizeof(row)),
                                   "T-S1: the oldest clip lost its row");
    /* The pose kills the NEWEST `killed` clips, so the newest one it killed
     * and the newest one it left standing are exactly the neighbours.     */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_take_line(text, ids[999u - killed],
                                                    row,
                                                    sizeof(row)),
                                   "T-S1: the newest clip the pose kept lost"
                                    "its"
                                   " row - the rotation dropped what it should"
                                   " have carried");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, po_take_line(text, ids[999u], row,
                                                    sizeof(row)),
                                   "T-S1: a dead row survived the rotations");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, po_take_line(text, ids[999u - killed +
                                                                    1u], row,
                                                    sizeof(row)),
                                   "T-S1: the newest row the rotation was owed"
                                    "to"
                                   " drop stayed in the ledger");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_reserve_rows(text, (unsigned)nb),
                                   "T-S1: the tail is not the one watermark"
                                    "row");
    po_down(&s_po);
}


/* §9.2 T-B4 (D-9) plus finding #1's second half: what the VERIFICATION re-asks
 * on the scratch. The build decides what the new ledger is; the verification
 * then reads the file back and re-asks its own witnesses - the row count the
 * build claims to have written, the ONE trailing watermark row and its order,
 * and the length the build recorded when it closed the file. A scratch that
 * answers differently than the build left it is not our output, and our output
 * is the only thing this unit is allowed to promote.
 *
 * Two poses, one hazard, and each one isolated so a witness cannot borrow
 * another's credit:
 *   (a) the trailing reserve row is REPLACED by a different reserve row that
 *       the shipped renderer itself signs - canonical, CRC-correct, the SAME
 *       LENGTH - so the only witness that can see the lie is the tail check
 *       finding #1 put in po_verify_cb();
 *   (b) the file gains ONE byte - a terminator nobody wrote - so its content
 *       is untouched and only the length the build recorded can tell.
 *
 * What this case does NOT observe: it says nothing about what the pass does to
 * a journal the CARD damaged (T-B5, T-B6 and the E- rows hold that), and the
 * re-asked row count is pinned by the rotation cases, not here.
 */
void test_po_a_scratch_that_is_not_what_we_wrote_is_never_promoted(void)
{
    char live_id[VDOG_SEG_ID_CHARS + 1u];
    char before[49152];
    char scratch[49152];
    char fixed[49152];
    unsigned budget0;
    unsigned calls;
    unsigned i;
    long nb;
    long ns;
    int rc;

    /* ---- park the verification of a real rotation, twice over ---------- */
    for (i = 0u; i < 2u; ++i) {
        po_up(&s_po, 0u); /* the shipped budgets; the pose tightens one     */
        po_trigger_pose(live_id);
        po_run_until_ok(&s_po, &s_po_run);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, s_po.scan_complete,
                                        "the pose's own pass never finished");
        nb = po_bytes(PO_J, before, sizeof(before));
        TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the pose left no journal");
        before[nb] = '\0';

        /* Two source rows per call: the build crosses the ledger in bounded
         * steps and the verification is the phase that runs out. The grant
         * the shipped init filled in is taken back before the ask: a budget
         * of zero is a REFUSAL at the door, not an infinite walk, and a case
         * that confused the two would pass on the wrong answer.            */
        budget0 = s_po.cfg.scan_lines_budget;
        TEST_ASSERT_TRUE_MESSAGE(budget0 >= 8u,
                                 "init did not fill in a scan budget to give"
                                 " back");
        s_po.cfg.scan_lines_budget = 2u;
        rc = VDOG_ERR_PRUNER_BUDGET;
        for (calls = 0u; calls < 96u; ++calls) {
            rc = vdog_pruner_compact(&s_po, &rep_big);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                           "a parked call kept a listing open");
            if (rc != VDOG_ERR_PRUNER_BUDGET) {
                break;
            }



            if ((unsigned)s_po.rot_phase ==
                (unsigned)VDOG_PRUNE_OLD_VERIFY_SCRATCH) {
                break;
            }
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                      "the pose never made the verification the"
                                      " phase that ran out of grant");
        TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                                       (unsigned)s_po.rot_phase,
                                       "the parked act is not parked in the"
                                       " verification");
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_T),
                                      "a build that finished left no scratch");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_I),
                                      "a token exists before the file it"
                                      " licenses has been verified");
        ns = po_bytes(PO_T, scratch, sizeof(scratch));
        TEST_ASSERT_TRUE_MESSAGE(ns > 0, "the parked verification has no file");
        scratch[ns] = '\0';
        /* the shipped grant comes back                                      */
        s_po.cfg.scan_lines_budget = budget0;

        if (i == 0u) {
            /* (a) the tail lies, and lies in a signature the card itself
             * signs: same builder, same length, a different watermark.     */
            char *last;
            char *q;
            char want[VDOG_CATALOG_LINE_MAX + 2u];
            uint64_t order = 0ull;
            long end = ns;
            long st;
            unsigned wl;
            unsigned digits;
            unsigned i2;

            /* the file's own terminators are not a line: the watermark row
             * is the last line that has CONTENT in it.                     */
            while (end > 0 && scratch[end - 1] == '\n') {
                end--;
            }
            st = end;
            while (st > 0 && scratch[st - 1] != '\n') {
                st--;
            }
            last = scratch + st;
            TEST_ASSERT_TRUE_MESSAGE(
                strstr(last, "\"op\":\"reserve\"") != NULL,
                "the scratch the build left does not end in its watermark row");
            q = strstr(last, "\"capture_order\":");
            TEST_ASSERT_NOT_NULL_MESSAGE(q, "the watermark row names no order");
            q += strlen("\"capture_order\":");
            for (digits = 0u; q[digits] >= '0' && q[digits] <= '9'; ++digits) {
                order = order * 10ull + (uint64_t)(q[digits] - '0');
            }
            TEST_ASSERT_TRUE_MESSAGE(order > 0ull,
                                     "the watermark row carries no digits");
            /* The tamper must keep the number inside the row's own
             * digit width: only then is this a lie about the tail and
             * not a lie about the file's length.
             */
            {
                uint64_t alt = order + 1ull;
                uint64_t p10 = 1ull;
                for (i2 = 0u; i2 < digits; ++i2) {
                    p10 *= 10ull;
                }
                if (alt >= p10) {
                    alt = order - 1ull;
                }
                wl = po_reserve_line(want, sizeof(want), alt);
            }
            {
                char diag[240];

                /* Precision-capped: the two lines can each run to the
                 * catalog line cap, and clang's -Wformat-truncation is
                 * right that the 240-byte diag cannot hold what an
                 * unbounded %s may pour into it. The exact bytes are in
                 * the ledger; the diag only has to point at the row.   */
                (void)snprintf(diag, sizeof(diag),
                               "have[%.90s] want[%.90s] n=%u w=%u",
                               last, want, (unsigned)(end - st), wl);
                TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)(end - st) + 1u, wl,
                                               diag);
            }
            /* the shipped builder's line carries its own terminator:
             * the tamper replaces the row, newline and all.
             */
            memcpy(fixed, scratch, (size_t)st);
            memcpy(fixed + st, want, wl);
            fixed[st + wl] = '\0';
            po_write(PO_T, fixed);

            rc = po_ask(&s_po, &rep_big, &calls);
            TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                          "a scratch whose watermark row is not"
                                          " the row the build decided was"
                                          " promoted as the journal");
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep_big.completed,
                                           "the act retired itself over a"
                                           " scratch it did not sign");
            TEST_ASSERT_EQUAL_UINT_MESSAGE(
                (unsigned)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL,
                (unsigned)rep_big.why,
                "the refusal did not name the scratch it could not trust");
        } else {
            /* (b) content untouched, length up by one: only the size the
             * build recorded can tell this file from the one it closed.   */
            scratch[ns] = '\n';
            scratch[ns + 1] = '\0';
            po_write(PO_T, scratch);

            rc = po_ask(&s_po, &rep_big, &calls);
            TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_OK, rc,
                                          "a scratch that gained a byte nobody"
                                          " wrote was promoted as the journal");
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep_big.completed,
                                           "the act retired itself over a file"
                                           " whose length it never agreed to");
        }

        /* And nothing of the refused act reached the card: the journal is the
         * bytes the pose wrote, and no artifact of the act survives.       */
        {
            char now[49152];
            long nn = po_bytes(PO_J, now, sizeof(now));

            TEST_ASSERT_EQUAL_INT_MESSAGE((int)nb, (int)nn,
                                           "a refused rotation changed the size"
                                           " of the ledger");
            now[nn] = '\0';
            TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(before, now, (size_t)nn),
                                          "a refused rotation rewrote the"
                                          " ledger it was never allowed to"
                                          " replace");
        }
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_I),
                                      "the refused act left its token behind");
        TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_IDLE,
                                       (unsigned)s_po.rot_phase,
                                       "the refused act never left its phase");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)s_po.rot_verify_armed,
                                       "the refused leg left its witness"
                                        "armed");
        po_no_handles_open("the refused verification kept a handle open");
        po_down(&s_po);
    }
}

/* A-12: a card I/O fault while verifying the scratch must answer
 * VDOG_ERR_PRUNER_CARD with WHY_CARD_FAULT and preserve the scratch,
 * not convert to STATE and discard it. */
void test_po_verify_card_fault_preserves_scratch(void)
{
    char live_id[VDOG_SEG_ID_CHARS + 1u];
    char before[49152];
    unsigned budget0, calls;
    long nb;
    int rc;

    po_up(&s_po, 0u);
    po_trigger_pose(live_id);
    po_run_until_ok(&s_po, &s_po_run);
    nb = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the pose left no journal");
    before[nb] = '\0';

    /* Park the act in VERIFY_SCRATCH, as the scratch-mismatch case does. */
    budget0 = s_po.cfg.scan_lines_budget;
    s_po.cfg.scan_lines_budget = 2u;
    rc = VDOG_ERR_PRUNER_BUDGET;
    for (calls = 0u; calls < 96u; ++calls) {
        rc = vdog_pruner_compact(&s_po, &rep_big);
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            break;
        }

        if ((unsigned)s_po.rot_phase ==
            (unsigned)VDOG_PRUNE_OLD_VERIFY_SCRATCH) {
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "the pose never parked in verification");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_T),
                                  "a built act left no scratch");
    s_po.cfg.scan_lines_budget = budget0;
    /* Fail the SECOND stat from here: the first is the resume branch's
     * journal re-ask, the second is the first prove_clip stat in
     * verification, which is a card fault. (The fake has no path gate
     * for STAT, so the global ordinal is the ruler.) */
    (void)live_id;
    FFS_fail_at[FFS_OP_STAT] = (int)FFS_calls[FFS_OP_STAT] + 2;
    FFS_fail_rc[FFS_OP_STAT] = VDOG_ERR_DRIVER;
    rc = vdog_pruner_compact(&s_po, &rep_big);
    FFS_fail_at[FFS_OP_STAT] = 0;
    FFS_fail_rc[FFS_OP_STAT] = 0;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_CARD, rc,
                                  "a verify card fault is not STATE");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_CARD_FAULT,
                                    (unsigned)rep_big.why,
                                    "the verify fault is named as a card fault");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_T),
                                  "a verify card fault must preserve scratch");
    {
        char now[49152];
        long nn = po_bytes(PO_J, now, sizeof(now));

        TEST_ASSERT_EQUAL_INT_MESSAGE((int)nb, (int)nn,
                                      "a verify fault changed the journal");
        now[nn] = '\0';
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(before, now, (size_t)nn),
                                      "a verify fault rewrote the journal");
    }
    /* The settle owns the preserved scratch: it must still be decidable. */
    po_down(&s_po);
}

/* A-13 (verify S3): after a verify walk that completes, the S3 journal
 * re-ask starved by the stat lease is a BUDGET park, not a card fault. */
void test_po_verify_s3_stat_budget_is_not_a_card_fault(void)
{
    char live_id[VDOG_SEG_ID_CHARS + 1u];
    unsigned budget0, calls, remaining;
    uint32_t saved_stat;
    int rc;

    po_up(&s_po, 0u);
    po_trigger_pose(live_id);
    po_run_until_ok(&s_po, &s_po_run);
    /* Park in VERIFY_SCRATCH with a two-line grant. */
    budget0 = s_po.cfg.scan_lines_budget;
    s_po.cfg.scan_lines_budget = 2u;
    rc = VDOG_ERR_PRUNER_BUDGET;
    for (calls = 0u; calls < 96u; ++calls) {
        rc = vdog_pruner_compact(&s_po, &rep_big);
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            break;
        }
        if ((unsigned)s_po.rot_phase ==
            (unsigned)VDOG_PRUNE_OLD_VERIFY_SCRATCH) {
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "the pose never parked in verification");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_T),
                                  "a built act left no scratch");
    s_po.cfg.scan_lines_budget = budget0;
    saved_stat = s_po.cfg.stat_budget;
    /* The scratch holds three live rows. The verify scan has accepted
     * rot_scan_rows of them; each remaining row costs one prove (6 stats)
     * plus the resume re-ask (1) and the scratch-size stat (1). Give the
     * lease exactly that, so the S3 re-ask is the starved face. */
    remaining = 3u - (unsigned)s_po.rot_scan_rows;
    po_lease_rotator(2u + 6u * remaining);
    rc = vdog_pruner_compact(&s_po, &rep_big);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "a starved S3 re-ask is a park");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_BUDGET,
                                    (unsigned)rep_big.why,
                                    "an S3 budget stat must not stamp"
                                    " CARD_FAULT");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        (unsigned)VDOG_PRUNE_OLD_VERIFY_SCRATCH,
        (unsigned)rep_big.phase_last,
        "the park stands at the verify phase");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_T),
                                  "an S3 park preserves the scratch");
    s_po.cfg.stat_budget = saved_stat;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, po_ask(&s_po, &rep_big, NULL));
    TEST_ASSERT_EQUAL_UINT8(1u, rep_big.completed);
    po_down(&s_po);
}

/* A-13 (settle): a stat lease that runs out on the settle's third
 * po_stat_of() is a BUDGET park (WHY_BUDGET), not a card fault. */
void test_po_settle_stat_budget_is_not_a_card_fault(void)
{
    uint32_t saved;
    int rc;

    po_up(&s_po, 0u);
    saved = s_po.cfg.stat_budget;
    po_lease_rotator(2u); /* two stats fund, the third starves */
    rc = vdog_pruner_compact_settle(&s_po, &rep_big);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "a starved settle stat is a park");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_BUDGET,
                                    (unsigned)rep_big.why,
                                    "a budget stat must not stamp CARD_FAULT");
    s_po.cfg.stat_budget = saved;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_pruner_compact_settle(&s_po, &rep_big));
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)VDOG_PRUNE_OLD_WHY_NONE,
                                    (unsigned)rep_big.why,
                                    "a funded settle is quiet");
    po_down(&s_po);
}

/* ============ Round 2, findings 1-3: the witnesses each one named ========
 * Every case below is one finding's harm, posed through the shipped doors
 * only, and each pins a figure the finding said the report had no face for.
 */

/* [R2-#1] The watermark's zero was invisible: a journal whose every trusted
 * row named order 0 (or whose every clip sat at 0 and was dropped) folded
 * max_seen == max_kept == 0, the OLD two-witness test read that as "nothing
 * owed", emitted NO reserve row, and swapped a ledger over a card whose
 * burned floor was 0 with nothing recording it - the next
 * vdog_catalog_reserve_order() handed the same number out again and two
 * clips would share a capture_order. Three witnesses decide what is owed
 * now (seen_any, kept_any, the two maxima), and this case poses the exact
 * card the two-witness test could not tell apart from an empty one.        */
void test_po_a_zero_order_journal_still_buys_its_reserve_row(
    void)
{
    char text[8192];
    char want[VDOG_CATALOG_LINE_MAX + 2u];
    uint64_t order = 999ull;
    unsigned i, calls, want_len;
    long nb;
    int rc;

    po_up(&s_po, 0u);
    /* Sixty-four live clips, ALL published at capture_order 0, then each
     * one's payload removed through the driver so the rotator's walk meets
     * exactly what a card of this shape carries: sixty-four trusted rows
     * naming zero, nothing left to keep.                                    */
    for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
        po_dead_clip(0x5000u + (uint32_t)i, 0ull);
    }
    po_run_until_ok(&s_po, &s_po_run); /* folds the dead-row accounting      */
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, s_po.scan_complete,
                                    "the accounting pass did not reach EOF");
    TEST_ASSERT_TRUE_MESSAGE(s_po.dead_rows >= VDOG_PRUNE_OLD_MIN_DEAD_ROWS,
                             "the zero-order pose has no dead rows to drop");

    rc = po_ask(&s_po, &rep_big, &calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the rotation refused the card every row"
                                  " of it names zero");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, rep_big.completed,
                                    "a rotation that did not complete is not"
                                    " this case's answer");
    /* The new ledger is ONE line: D-9's trailing reserve row at order 0. An
     * emission the two-witness test skipped leaves ZERO lines here.        */
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, rep_big.reserve_rows_emitted,
                                     "the burned floor of 0 owed a reserve"
                                     " row and the build emitted none");
    want_len = po_reserve_line(want, sizeof(want), 0ull);
    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)want_len, (int)nb,
                                  "the promoted ledger is not exactly the one"
                                  " reserve row the zero floor owed");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(text, want, want_len),
                                  "the promoted ledger is not the shipped"
                                  " renderer's own bytes for order 0");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_reserve_rows(text, (unsigned)nb),
                                   "the ledger holds a second reserve row");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));

    /* The harm itself, asked of the shipped seeder: a fresh catalog reading
     * the ledger we just promoted must hand out a number STRICTLY above the
     * floor it records - never the 0 the dropped clips already burned.     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&s_po_cat, seg_sd(), PO_ROOT));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_reserve_order(&s_po_cat, &order));
    TEST_ASSERT_TRUE_MESSAGE(order > 0ull,
                             "a ledger with no reserve row reissued the"
                             " capture_order the dropped clips burned");
    po_down(&s_po);
}

/* [R2-#2] The settle used to stamp its own phase and clear the act's arm
 * BEFORE it asked the card anything, so a boot reconciler that ran while an
 * act was mid-build retired that act's licence out from under it: the next
 * compact() call started a FRESH build over a scratch the old act still
 * owned. The armed answer is now a PARK - report names SETTLE, state moves
 * nothing - and the act resumes exactly where it stood.                    */
void test_po_a_settle_asked_mid_build_leaves_the_act_alone(void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    uint64_t off0, sb0;
    uint8_t phase0, armed0, varmed0;
    int rc;

    po_up(&s_po, 2u); /* a small line grant: the build parks, armed          */
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run);
    rc = vdog_pruner_compact(&s_po, &rep_big);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "the pose did not leave a build parked");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint8_t)VDOG_PRUNE_OLD_BUILD,
                                   (uint8_t)s_po.rot_phase,
                                   "a parked build does not name its phase");
    off0 = s_po.rot_scan_off;
    sb0 = s_po.rot_scratch_bytes;
    phase0 = s_po.rot_phase;
    armed0 = s_po.rot_armed;
    varmed0 = s_po.rot_verify_armed;
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, armed0,
                                   "the parked build holds no arm to keep");

    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET,
                          vdog_pruner_compact_settle(&s_po, &rep_big));
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint8_t)VDOG_PRUNE_OLD_SETTLE,
                                   (uint8_t)rep_big.phase_last,
                                   "the refusing settle does not report the"
                                   " call it was");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(phase0, (uint8_t)s_po.rot_phase,
                                   "the settle stamped its phase over an"
                                   " armed build");
    TEST_ASSERT_EQUAL_UINT64(off0, s_po.rot_scan_off);
    TEST_ASSERT_EQUAL_UINT64(sb0, s_po.rot_scratch_bytes);
    TEST_ASSERT_EQUAL_UINT(armed0, s_po.rot_armed);
    TEST_ASSERT_EQUAL_UINT(varmed0, s_po.rot_verify_armed);

    /* And the act the settle declined to touch still finishes: the same
     * scratch, the same cursor, no rebuild.                                 */
    rc = po_ask(&s_po, &rep_big, NULL);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, rep_big.completed,
                                    "the act the settle stepped around never"
                                    " completed");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    po_down(&s_po);
}

/* [R2-#2] second half: the arm licensed writes that had not been witnessed
 * yet - the OLD code raised rot_armed BEFORE the S1 stat answered, so a card
 * that refused the very first question of the act left a build "armed" over
 * a journal it had not even measured. The arm now goes up only after that
 * stat comes back OK, and a refused opener arms nothing.                    */
/* [R3-#1] The lease knob: po_up() leaves cfg.stat_budget at the shipped
 * default 0 ("no lease is open"; every door is bounded only by its own
 * section page). The S4-funding regression and the lease-park pin need the
 * ROTATOR's doors to run under a non-default call-wide grant - set AFTER
 * the pose and the eviction pass, so the eviction engine keeps its shipped
 * budget and only the compact() calls are measured against this grant. */
static void po_lease_rotator(uint32_t grant)
{
    s_po.cfg.stat_budget = grant;
}

void test_po_a_journal_the_act_cannot_stat_arms_nothing(void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    int rc;

    po_up(&s_po, 0u);
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run);
    /* The card refuses EXACTLY the next stat: that is the act's S1 opener.  */
    FFS_fail_at[FFS_OP_STAT] = (int)FFS_calls[FFS_OP_STAT] + 1;
    FFS_fail_rc[FFS_OP_STAT] = VDOG_ERR_DRIVER;
    rc = vdog_pruner_compact(&s_po, &rep_big);
    FFS_fail_at[FFS_OP_STAT] = 0;
    FFS_fail_rc[FFS_OP_STAT] = 0;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_CARD, rc,
                                  "a journal the card will not describe is"
                                  " not a card answer");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint8_t)VDOG_PRUNE_OLD_WHY_CARD_FAULT,
                                   (uint8_t)rep_big.why,
                                   "the refused opener does not name the card");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, s_po.rot_armed,
                                   "the act armed itself before its first"
                                   " question was answered");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, s_po.rot_verify_armed,
                                   "a build that never opened armed a verify");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint8_t)VDOG_PRUNE_OLD_IDLE,
                                   (uint8_t)s_po.rot_phase,
                                   "a refused opener left a phase standing");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    /* Nothing wedged: with the card answering again the same door rotates.  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, po_ask(&s_po, &rep_big, NULL));
    TEST_ASSERT_EQUAL_UINT8(1u, rep_big.completed);
    po_down(&s_po);

    /* (b) [R3-#4] The OTHER stat refusal: the ledger's own lease, not the
     * card. Under a call-wide grant of B faces the door refuses the NEXT
     * face before the card is ever consulted, and a question nobody asked
     * must be priced nowhere: meta_ops_last is then EXACTLY B - the
     * questions the card really answered - while the scan fold keeps
     * driver_ops_last above it. Under the unconditional po_price this came
     * out B+1: the report claimed a face that never reached the card.     */
    po_up(&s_po, 0u);
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run);
    {
        const uint32_t b_leases = 10u; /* the §4.7 min-viable floor: a grant
                                        * below it refuses the whole attempt
                                        * (MIN_VIABLE) instead of parking a
                                        * leg - the pose must sit above it  */
        uint8_t phase_b;
        char diag[160];
        uint32_t saved_b;
        unsigned cb;

        saved_b = s_po.cfg.stat_budget; /* the shipped 256 the pose tightens */
        po_lease_rotator(b_leases);
        rc = VDOG_ERR_PRUNER_BUDGET;
        for (cb = 0u; cb < 64u; ++cb) {
            rc = vdog_pruner_compact(&s_po, &rep_big);
            if (rc != VDOG_ERR_PRUNER_BUDGET) {
                break; /* the act decided: the leg park the pin wants never
                        * stood, and the assert below says so plainly       */
            }
            if ((uint8_t)rep_big.phase_last ==
                    (uint8_t)VDOG_PRUNE_OLD_VERIFY_SCRATCH &&
                (uint8_t)rep_big.why ==
                    (uint8_t)VDOG_PRUNE_OLD_WHY_BUDGET) {
                break; /* the lease park ON THE VERIFY LEG: that is the
                        * question the pin prices                            */
            }
        }
        phase_b = (uint8_t)rep_big.phase_last;
        (void)snprintf(diag, sizeof(diag),
                       "(b) rc=%d phase=%u why=%u meta=%u driver=%u armed=%u",
                       rc, (unsigned)phase_b, (unsigned)rep_big.why,
                       (unsigned)rep_big.meta_ops_last,
                       (unsigned)rep_big.driver_ops_last,
                       (unsigned)s_po.rot_armed);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                      "(b) a lease that cannot fund the"
                                      " verification leg answered no BUDGET");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(
            (uint8_t)VDOG_PRUNE_OLD_VERIFY_SCRATCH, (unsigned)phase_b, diag);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(
            (uint8_t)VDOG_PRUNE_OLD_WHY_BUDGET, (unsigned)rep_big.why, diag);
        /* The refused face is priced NOWHERE: meta counts the faces the
         * card really answered on this leg's page. Under the arm that
         * prices unconditionally (po_stat_of pricing its own lease refusal)
         * this figure grows by one: the report claims a face that never
         * reached the card. The two probes below carry the measured truth. */
        /* MEASURED at this head: exactly ONE face reached the card on this
         * leg's page before the ledger refused the rest of the leg - the
         * grant's other nine faces were consumed by the build's scan folds.
         * Under the arm that prices po_stat_of unconditionally this comes
         * out TWO: the report claims the stat the ledger itself refused.  */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)rep_big.meta_ops_last,
                                       "(b) the refused stat priced itself:"
                                       " the report counts a face the card"
                                       " was never asked");
        TEST_ASSERT_TRUE_MESSAGE((unsigned)rep_big.driver_ops_last >=
                                     b_leases,
                                 "(b) the published price fell behind even"
                                 " the faces the call really paid");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, s_po.rot_armed,
                                        "(b) a lease PARK retired the act:"
                                        " the S1 source stat had answered");
        /* The lease OPENS again: and the honest way to open it is BACK to
         * the configured grant, not to 0. Zero is not "no lease" on a live
         * instance - init() sanitizes 0 to the shipped default, and the
         * §4.7 min-viable gate (the very door that keeps S4..S9 from
         * splitting) refuses an act configured below it, so writing 0 here
         * asked for a MIN_VIABLE refusal loop and called it a completion. */
        s_po.cfg.stat_budget = saved_b;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, po_ask(&s_po, &rep_big, NULL));
        TEST_ASSERT_EQUAL_UINT8(1u, rep_big.completed);
    }
    po_down(&s_po);
}

/* [R2-#3] A park that NAMED its reason was a verdict to the old [R1-#5]
 * guards: rot_armed went down, the built scratch became residue, and the
 * next call bought the whole walk again - a legal 1,000-clip rotation
 * livelocked (the scaling case is its teeth). Here the census is the
 * witness: under a grant so small the act parks on almost every line, the
 * scratch is opened EXACTLY once, written EXACTLY once, and the swap is
 * exactly the two renames - no call re-bought what a park had already paid
 * for.                                                                      */
/* Sum of every armed-path hit counter since the arm: with
 * ffs_path_arm_exact(PO_J) this is the source journal's own card calls -
 * the open, seeks, chunk reads and close the line walk pays (exactly the
 * ops pru_bill_scan_ops folds into p->stats_spent alone). */
static unsigned po_hits_total(void)
{
    unsigned i;
    unsigned t = 0u;

    for (i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
        t += FFS_count_hits[i];
    }
    return t;
}

/* Drive compact() by hand under a posed call-wide grant until one call
 * answers BUDGET AT the pre-S4 funding gate with the swap untouched, or the
 * act decides. NO Unity asserts: this is a probe, run across a window of
 * grants, and a probe that misses must simply report a miss. Returns 1 only
 * for a DIVERGED park at the S4 gate - phase COMMIT, renames unmoved, the
 * CALL-WIDE grant short of the section while the LEG'S OWN PAGE still holds
 * a section's worth - which is the exact shape the finding names. A weak
 * COMMIT-phase park (either limb alone) is still copied into rep_out so the
 * caller can name it on a miss, but never licenses a witness pass. Returns
 * 0 when the act completed (or never reached COMMIT). Every call's handle
 * census is checked by the witness pass, not here. */
static int po_probe_s4_park(uint32_t grant, unsigned lines_per_call,
                            vdog_prune_old_report_t *rep_out,
                            unsigned *rn_park0, unsigned *calls_out,
                            unsigned *scans_out)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    unsigned calls;
    int rc = VDOG_ERR_PRUNER_BUDGET;

    po_up(&s_po, lines_per_call);
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run);
    po_lease_rotator(grant); /* the lease covers the rotator's doors only    */
    ffs_path_arm_exact(PO_J); /* the walk's own card calls, this path only   */
    for (calls = 0u; calls < 48u; ++calls) {
        unsigned rn0 = FFS_calls[FFS_OP_RENAME];
        unsigned rj0 = po_hits_total();

        rc = vdog_pruner_compact(&s_po, &rep_big);
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            ffs_path_arm_exact(NULL);
            return 0; /* the act decided without the park the gate owes      */
        }
        if ((uint8_t)rep_big.phase_last == (uint8_t)VDOG_PRUNE_OLD_COMMIT &&
            FFS_calls[FFS_OP_RENAME] == rn0) {
            unsigned scans = po_hits_total() - rj0;

            if (rep_out != NULL) {
                *rep_out = rep_big; /* weak-park witness for the miss report */
            }
            if ((unsigned)rep_big.driver_ops_last +
                        VDOG_PRUNE_OLD_COMMIT_OPS <= grant ||
                (uint32_t)grant + (uint32_t)scans <
                    (uint32_t)rep_big.driver_ops_last +
                        VDOG_PRUNE_OLD_COMMIT_OPS) {
                continue; /* a park BOTH balances agree on: not the shape.
                           * The EXACT reading, reconstructed from the call
                           * that parked: pru_enter zeroes stats_spent per
                           * call and pru_budget_start arms the leg's page
                           * with what the call has left, so at the gate the
                           * PAGE held grant - (spent - scans) faces, where
                           * scans are the walk's card calls that
                           * pru_bill_scan_ops folds into the CALL ledger
                           * alone. Short call-wide while the page is not:
                           * that is the divergence, and the pre-fix page
                           * gate can never produce this park - it parks
                           * exactly when the page itself runs short.      */
            }
            if (scans_out != NULL) {
                *scans_out = scans;
            }
            if (rn_park0 != NULL) {
                *rn_park0 = rn0;
            }
            if (calls_out != NULL) {
                *calls_out = calls + 1u;
            }
            ffs_path_arm_exact(NULL);
            return 1; /* the diverged S4 park: page full, grant short        */
        }
    }
    ffs_path_arm_exact(NULL);
    return 0;
}

void test_po_a_commit_park_resumes_the_commit_it_parked_on(void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    vdog_prune_old_report_t park;
    uint32_t grant = 0u;
    uint32_t g;
    uint32_t nd_grant = 0u;
    unsigned park_scans = 0u;
    unsigned rn0;
    unsigned writes_t;
    unsigned calls = 0u;
    int rc;
    int found = 0;

    /* [R3-#1] The pre-S4 funding gate has to be REACHED, from a call-wide
     * grant the shipped default never opens, and its two balances have to
     * DIVERGE at it: the scan visits a verification walks through
     * pru_bill_scan_ops() debit p->stats_spent only, so the leg's own page
     * still says "room" while the call's grant says "no room for a ten-face
     * section". A gate that reads only the page starts the token-and-rename
     * sequence and strands it mid-commit (plan §4.7, Q8). First MEASURE
     * the deciding call's own window (generous lease: the rotation must
     * complete), then search the grants around it - the park exists exactly
     * where the call-wide balance runs short by less than the section's
     * COMMIT_OPS. The pose is deterministic (the fake answers the same
     * every run), so what the probe finds, the witness pass re-runs.     */
    {
        unsigned m;
        uint32_t s_meas = 0u;

        po_up(&s_po, 0u);
        po_trigger_pose(live);
        po_run_until_ok(&s_po, &s_po_run);
        po_lease_rotator(1024u); /* generous: nothing is funded short here  */
        for (m = 0u; m < 64u; ++m) {
            rc = vdog_pruner_compact(&s_po, &rep_big);
            if ((unsigned)rep_big.driver_ops_last > s_meas) {
                s_meas = (unsigned)rep_big.driver_ops_last;
            }
            if (rc != VDOG_ERR_PRUNER_BUDGET) {
                break;
            }
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                      "the pose does not rotate even under a"
                                      " generous grant: the measurement is"
                                      " meaningless");
        TEST_ASSERT_EQUAL_UINT8(1u, rep_big.completed);
        TEST_ASSERT_TRUE_MESSAGE(s_meas >= VDOG_PRUNE_OLD_COMMIT_OPS,
                                 "no call of a real rotation ever paid the"
                                 " card a section's worth of faces: the"
                                 " census fold is not being exercised");
        /* Coarse pass downward from well above the measured window; the
         * park exists just below it, so refine from the first hit.        */
        for (g = 8u; g <= s_meas + 8u; ++g) {
            park.completed = 0xFFu; /* no weak park seen yet at this grant */
            if (po_probe_s4_park(g, 0u, &park, &rn0, &calls,
                              &park_scans) != 0) {
                grant = g;
                found = 1;
                break;
            }
            if ((unsigned)park.completed != 0xFFu) {
                nd_grant = g;
            }
        }
        if (found == 0) {
            char d1[200];

            (void)snprintf(d1, sizeof(d1),
                           "no grant in the window produced a DIVERGED"
                           " pre-S4 park: weak g=%u phase=%u why=%u"
                           " meta=%u driver=%u (s_meas=%u)",
                           (unsigned)nd_grant, (unsigned)park.phase_last,
                           (unsigned)park.why,
                           (unsigned)park.meta_ops_last,
                           (unsigned)park.driver_ops_last, (unsigned)s_meas);
            TEST_FAIL_MESSAGE(d1);
        }
    }

    /* The witness pass: same grant, same pose, asserted this time.         */
    po_up(&s_po, 0u);
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run);
    po_lease_rotator(grant);
    rn0 = FFS_calls[FFS_OP_RENAME];
    /* the write ruler, as the resume story needs it                        */
    ffs_path_arm(NULL, 0, PO_T);
    {
        unsigned i;

        for (i = 0u; i < 48u; ++i) {
            rc = vdog_pruner_compact(&s_po, &rep_big);
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                           vdog_sd_dir_open_count(seg_sd()),
                                           "a compaction call ended with a"
                                           " directory handle still open");
            if (rc != VDOG_ERR_PRUNER_BUDGET) {
                break;
            }
            if ((uint8_t)rep_big.phase_last ==
                    (uint8_t)VDOG_PRUNE_OLD_COMMIT &&
                FFS_calls[FFS_OP_RENAME] == rn0) {
                park = rep_big;
                goto parked;
            }
            rn0 = FFS_calls[FFS_OP_RENAME];
        }
        TEST_FAIL_MESSAGE("the witnessed rotation never parked at the S4 gate");
    }
parked:
    /* (a) the park is the GATE, and nothing else: a phase-true BUDGET, no
     * reason (the card was asked nothing of the swap), no completion.      */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "the S4 funding park answered no BUDGET");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint8_t)VDOG_PRUNE_OLD_COMMIT,
                                   (unsigned)park.phase_last,
                                   "the park did not stand at COMMIT");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint8_t)VDOG_PRUNE_OLD_WHY_NONE,
                                   (unsigned)park.why,
                                   "the pre-S4 park named a reason: the card"
                                   " was asked nothing of the swap");
    TEST_ASSERT_EQUAL_UINT8(0u, park.completed);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(rn0, FFS_calls[FFS_OP_RENAME],
                                   "the park renamed: the gate opened the"
                                   " section it could not fund");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I)); /* no token: the gate refused  */
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J)); /* nothing moved               */
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_T),
                                  "the park threw away the verified scratch"
                                  " the resume must commit");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, s_po.rot_armed,
                                    "a PARK retired the act: the next call"
                                    " would rebuild the whole walk");
    TEST_ASSERT_EQUAL_UINT8(1u, s_po.rot_verify_armed);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, s_po.rot_verified,
                                    "the park lost the completed S2/S3 leg");

    /* (b) the two balances DIVERGED at the gate - measured, not asserted.
     * driver_ops_last is the CALL ledger: pru_* faces plus the walk's own
     * card calls that pru_bill_scan_ops folds in. The leg's PAGE (what the
     * pre-fix gate read) drains only on the pru_* faces, and it was armed
     * with what the call had left at entry (pru_enter zeroes the spend,
     * pru_budget_start arms with the lease remainder), so the page held
     * grant - (driver - scans) faces at the gate - scans being the PO_J
     * walk calls the probe counted in the park's own call. Call-wide short
     * of the section while the page is NOT: the exact shape the finding
     * names, and one the page-only gate can never produce, because it
     * parks exactly when the page itself runs short. (The report's
     * meta_ops_last is NOT this ruler: it counts only the act's own file
     * visits, never the verify leg's pru_stats - a parent measurement
     * showed it can under-count the page's real drain.)                   */
    TEST_ASSERT_TRUE_MESSAGE(park.driver_ops_last + VDOG_PRUNE_OLD_COMMIT_OPS
                                 > grant,
                             "the call-wide grant could not have funded the"
                             " section: if the page alone had been checked,"
                             " this park is where the swap would have opened"
                             " and stranded");
    TEST_ASSERT_TRUE_MESSAGE((uint32_t)grant + (uint32_t)park_scans >=
                                 (uint32_t)park.driver_ops_last +
                                     VDOG_PRUNE_OLD_COMMIT_OPS,
                             "the leg's own page did not reach the gate with"
                             " a commit's worth of faces: the pre-fix page"
                             " gate parks there on its own, so the"
                             " divergence the finding names is not posed");

    /* (c) the resume: the NEXT door, same arms, takes the commit branch -
     * the arms and rot_verified are what make it re-ask the journal and
     * NOTHING else - and completes the swap with the section's own faces.
     * Every kept line is still written exactly once across the whole
     * rotation: the park bought no rebuild.
     * [R4-#2-tight] the resume runs on a FIXED lease the case NAMES - ten
     * faces, a legal grant above the frozen eight-face section - not on
     * the probe-found grant: a carried commit must finish under a fixed
     * grant, the same bounded-convergence rule the cold unlink's park
     * obeys in its own case.                                                */
    s_po.cfg.stat_budget = 10u; /* the FIXED ten-face grant the resume pays   */
    rc = vdog_pruner_compact(&s_po, &rep_big);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                   "the resumed commit ended with a handle"
                                   " still open");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the commit parked at S4 could not be"
                                  " resumed under the same grant");
    TEST_ASSERT_EQUAL_UINT8(1u, rep_big.completed);
    /* [R4-#2-tight] and the fixed lease is still EXACTLY ten faces after
     * the call: the door that passed its funding gate did not quietly
     * widen its own grant to do it.                                         */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(10u, (unsigned)s_po.cfg.stat_budget,
                                   "the completed commit did not run on the"
                                   " fixed ten-face grant: the section"
                                   " figure below prices another window");
    /* MEASURED at this head: the call that carries the resumed commit pays
     * SIX metered faces - the archive unlink and the token retirement, the
     * two renames' cards already paid by the parked window's own ledger.
     * Under the [R3-#1] arm (the gate reading only the leg's page) this
     * call is instead the one that RAN the section without ever being
     * funded for it, and the witness below that counts renames and the
     * token reddens first; the figure itself is the section's true price. */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(6u, (unsigned)rep_big.driver_ops_last,
                                   "the completed commit did not pay the"
                                   " section's own faces (the archive unlink"
                                   " and the token retirement, the only two"
                                   " metered faces the carried commit owes)");
    writes_t = FFS_count_hits[FFS_OP_WRITE];
    ffs_path_arm(NULL, 0, NULL);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        (unsigned)(rep_big.rows_kept + rep_big.reserve_rows_emitted),
        writes_t,
        "a parked call re-bought the scratch's bytes: a park was treated as"
        " a verdict and the kept lines were written again");
    TEST_ASSERT_TRUE_MESSAGE(writes_t >= 1u,
                             "the scratch was never written: the census is"
                             " vacuous");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, FFS_calls[FFS_OP_RENAME] - rn0,
                                   "the swap is two renames, once: a re-bought"
                                   " act renames again");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    po_no_handles_open("the tiny-grant rotation kept a handle open");
    po_down(&s_po);
}

/* The token of po_token(), at a PROTOCOL VERSION the caller names. E-8's row
 * in §5.2 is about a record this unit can read the shape of but not the
 * language of, which the sealed-bytes pose (E-7) cannot produce.            */
static void po_token_v(const char *path, uint64_t pre_b, uint64_t pre_r,
                       uint64_t new_b, uint64_t new_r, const char *last_id,
                       uint64_t last_order, unsigned version)
{
    char body[192];
    char text[VDOG_PRUNE_OLD_INTENT_MAX + 2u];
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    int n;

    n = snprintf(body, sizeof(body),
                 "{\"v\":%u,\"pre_bytes\":%llu,\"pre_rows\":%llu,"
                 "\"new_bytes\":%llu,\"new_rows\":%llu,"
                 "\"last_clip_id\":\"%s\",\"last_capture_order\":%llu",
                 version,
                 (unsigned long long)pre_b, (unsigned long long)pre_r,
                 (unsigned long long)new_b, (unsigned long long)new_r,
                 last_id, (unsigned long long)last_order);
    TEST_ASSERT_TRUE_MESSAGE(n > 0 && (size_t)n < sizeof(body),
                             "the pose's token body outgrew its buffer");
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)body, (size_t)n), hex);
    n = snprintf(text, sizeof(text), "%s,\"crc32\":\"%s\"}\n", body, hex);
    TEST_ASSERT_TRUE_MESSAGE(n > 0 && (size_t)n < sizeof(text),
                             "the pose's token outgrew the frozen cap");
    po_write(path, text);
}

/* [R2-#4] E-3-prime: the swap COMPLETED - the promoted ledger stands, the
 * archive is unlinked - and only the token's own removal was refused. The
 * OLD else-branch judged every no-`.old` four-tuple against the record's
 * PRE-state file, so this state - the standing journal being the record's
 * NEW-side file - matched nothing: the settle reddened STATE on EVERY boot
 * over a journal that was exactly what the record had signed. The card now
 * decides which file stands, and the POST shape reconciles.                 */
void test_po_a_token_left_behind_a_completed_swap_reconciles(
    void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    char before[32768];
    char now[32768];
    long jb0, jb1;
    int rc;

    po_up(&s_po, 0u);
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run);
    jb0 = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(jb0 > 0, "the pose left no journal");
    /* S8's unlink of the token is the only refusal on the card.             */
    ffs_path_arm(".intent", 0, NULL);
    FFS_fail_at_path[FFS_OP_REMOVE] = FFS_PATH_FAIL_ALL;
    rc = po_ask(&s_po, &rep_big, NULL);
    ffs_path_arm(NULL, 0, NULL);
    FFS_fail_at_path[FFS_OP_REMOVE] = -1;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a swap that landed must still be answered");
    TEST_ASSERT_EQUAL_UINT8(1u, rep_big.completed);
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint8_t)VDOG_PRUNE_OLD_WHY_RESIDUE,
                                   (uint8_t)rep_big.why,
                                   "a token that outlived its work is residue"
                                   " and says so");
    TEST_ASSERT_EQUAL_UINT8(1u, rep_big.reclaim_unreported);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_I),
                                  "the pose did not leave the token standing");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));

    /* The next boot's reconciler: the standing journal IS the record's new
     * file; judged against new_bytes/new_rows (the PRE-only identity tuple
     * belongs to a file that no longer exists), it retires the token and
     * claims nothing it did not move. Under the parent this refused STATE on
     * every call and the token stood forever - the token its own S4 had
     * written did not even parse (a stray comma), so every boot answered
     * E-7. The ledger the swap left behind is sampled HERE: the settle may
     * retire the record, never edit the file the record signed.            */
    jb0 = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE_MESSAGE(jb0 > 0, "the swap left no journal behind");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, po_settle_ask(&s_po, &rep_big,
                                                         NULL),
                                  "a completed rotation with its token left"
                                  " behind could never be reconciled");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    jb1 = po_bytes(PO_J, now, sizeof(now));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)jb0, (int)jb1,
                                  "reconciling a finished swap edited the"
                                  " ledger it was only allowed to retire");
    po_down(&s_po);
}

/* [R2-#4] The POST branch's shrink clause, posed: a record whose NEW side
 * describes the standing journal byte for byte while its PRE side claims a
 * file bigger than the ledger ever was is not the state §5.2 lets the
 * settle retire. The swap a rotation never made gets reconciled by nobody:
 * refusal, nothing removed, the record left for whatever wrote it.        */
void test_po_a_token_that_never_shrank_the_file_retires_nothing(void)
{
    vdog_prune_old_report_t rep;
    char keep[4096];
    char now[4096];
    long jlen;
    long jb1;

    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 6u, 5ull);
    jlen = po_bytes(PO_J, keep, sizeof(keep));
    TEST_ASSERT_TRUE(jlen > 0);
    /* new side EXACTLY the journal; pre side SMALLER than it: the record
     * claims a swap that grew (or never shrank) the ledger - §5.2's POST
     * licence is for a compaction, and this is not one.                    */
    po_token(PO_I, (uint64_t)jlen - 5ull, 6ull, (uint64_t)jlen, 6ull,
             PO_TOK_5, 10ull, 0);

    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE,
                                  vdog_pruner_compact_settle(&s_po, &rep),
                                  "a swap that shrank nothing reconciled"
                                  " itself anyway");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint8_t)VDOG_PRUNE_OLD_WHY_RESIDUE,
                                   (unsigned)rep.why,
                                   "the refusal does not name the residue");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_I),
                                  "the settle retired a record its shrink"
                                  " clause forbids it from believing");
    jb1 = po_bytes(PO_J, now, sizeof(now));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)jlen, (int)jb1,
                                  "judging the claim edited the ledger");
    po_no_handles_open("the refusal left a handle open");
    po_down(&s_po);
}

/* [R2-#4] E-8: a record that is well formed and correctly sealed but names a
 * protocol version this unit does not speak is NOT E-7 (junk that seals
 * nothing licenses nothing and the settle touches NOTHING), and it is not a
 * licence. The honest answer sits between: refuse, keep the archive the
 * record might still describe, clear OUR OWN scratch while the journal
 * stands (it is ours by construction, not by this record's word), and put
 * the version in the report so a later build can say WHICH language it met. */
void test_po_a_token_of_an_unknown_version_licenses_nothing(void)
{
    vdog_prune_old_report_t rep;
    char keep[4096];
    long jlen;

    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 6u, 5ull);
    po_seed_journal(PO_O, 9u, 1ull);
    po_write(PO_T, "{\"op\":\"clip\"}\n{\"op\":\"clip\"}\n");
    jlen = po_bytes(PO_J, keep, sizeof(keep));
    TEST_ASSERT_TRUE(jlen > 0);
    po_token_v(PO_I, 9000ull, 9ull, (uint64_t)jlen, 6ull, PO_TOK_5, 10ull,
               2u); /* sealed, well formed, a version we do not know         */

    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE,
                                  vdog_pruner_compact_settle(&s_po, &rep),
                                  "a licence in an unknown language passed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint8_t)VDOG_PRUNE_OLD_WHY_RESIDUE,
                                   (unsigned)rep.why,
                                   "the refusal does not name the residue");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)rep.intent_version,
                                   "the report does not name the version it"
                                   " met");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)rep.intent_version_unknown,
                                   "an unknown version is not reported as"
                                   " unknown");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_O),
                                  "an unreadable licence removed the archive"
                                  " it cannot vouch for");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_I),
                                  "the record is refused, not edited: it"
                                  " stands until its language answers");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_T),
                                  "our own scratch stayed beside a standing"
                                  " journal under a licence we cannot read");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)jlen, (int)po_bytes(PO_J, keep,
                                                           sizeof(keep)),
                                  "the live journal moved while an unreadable"
                                  " record was being refused");
    TEST_ASSERT_EQUAL_UINT8(0u, s_po.accounting_valid);
    TEST_ASSERT_EQUAL_UINT8(0u, s_po.scan_complete);
    po_down(&s_po);
}

/* [R2-#5] The cold reconciler's credit was priced against a BEFORE it had
 * never witnessed: on a boot that had not asked the volume yet, the cached
 * allocated_bytes was 0, so the net window [0, after] claimed nothing while
 * the unlink had really moved clusters. The refresh now happens BEFORE the
 * unlink can move anything - after it there is no way back - and a card that
 * will not answer leaves the bytes OWED (reclaim_unreported), never silent. */
/* [R3-cov] Audit 6's unposed scanner door: a no-newline run LONGER than
 * the grammar's own worst line can never become a record, so the shipped
 * scanner refuses the WHOLE walk inside a fixed bound with -114
 * SCAN_INCOMPLETE, and [R2-#6] maps that answer to a STATE refusal naming
 * the torn tail - never a card fault, because blaming a rotating card for
 * a boundary this unit cannot cross is how the wrong door gets watched.
 * No test in the battery ever drove one. The pose puts an unjudgeable run
 * at EOF behind the kept rows, so every kept row is delivered (the build
 * pays for real work) and only THEN meets bytes it must refuse.          */
void test_po_a_line_too_long_to_judge_refuses_as_a_boundary_not_a_fault(void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    static char text[65536];
    static char before[65536];
    unsigned snap[FFS_OP_COUNT];
    unsigned calls;
    unsigned i;
    long nb;
    long orig;
    int rc = VDOG_ERR_PRUNER_BUDGET;

    po_up(&s_po, 0u);
    po_trigger_pose(live);
    /* The eviction pass runs BEFORE the corruption on purpose: a 1,100-byte
     * unterminated run is exactly the line the shipped pass itself refuses
     * with the raw scanner verdict (round 1's "-114 travels itself" rule,
     * CAT_SCAN_DRAIN_MAX), and that pruner-side answer is pinned where it
     * lives, not here. This case is about what compact() makes of the same
     * bytes.                                                                */
    po_run_until_ok(&s_po, &s_po_run);
    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "the posed ledger is not on the card");
    orig = nb;
    memcpy(before, text, (size_t)nb);
    /* CAT_SCAN_DRAIN_MAX is 2*(VDOG_CATALOG_LINE_MAX+1) = 1,026 bytes:
     * 1,100 'A' with NO newline anywhere is the run the drain gives up
     * on. It starts right after the ledger's last whole row.            */
    TEST_ASSERT_TRUE_MESSAGE(orig + 1101 < (long)sizeof(text),
                             "the ledger will not carry the run");
    for (i = 0u; i < 1100u; ++i) {
        text[orig + (long)i] = 'A';
    }
    text[orig + 1100] = '\0';
    po_write(PO_J, text);
    /* The ruler measures the POSE (whole rows plus the unjudgeable run),
     * not the pre-corruption file: the refusal must leave every byte the
     * pose wrote standing.                                            */
    orig = (long)strlen(text);
    memcpy(before, text, (size_t)orig);
    ffs_counters_snapshot(snap);
    for (calls = 0u; calls < 64u; ++calls) {
        rc = vdog_pruner_compact(&s_po, &rep_big);
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc,
                                  "the unjudgeable run did not come back as"
                                  " the scanner's own bounded refusal");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_TORN_TAIL,
                                   (unsigned)rep_big.why,
                                   "the -114 answer arrived as something"
                                   " other than the torn-tail STATE [R2-#6]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep_big.completed,
                                   "an act that could not judge its bytes"
                                   " completed anyway");
    TEST_ASSERT_TRUE_MESSAGE((unsigned)rep_big.driver_ops_last > 0u,
                             "the refused walk reported paying nothing for"
                             " the kept rows it really streamed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, FFS_calls[FFS_OP_RENAME] - snap[FFS_OP_RENAME],
        "a scan that refused still moved a file: the bound is zero-mutation");
    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_TRUE_MESSAGE(nb == orig &&
                                 memcmp(text, before, (size_t)orig) == 0,
                             "the refused scan rewrote the ledger");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    po_no_handles_open("the refused scan kept a handle open");
    /* The refusal is STABLE: the same bytes answer the same thing, so the
     * rotation waits on 1.7's tail repair instead of livelocking or,
     * worse, blaming the card.                                            */
    /* The refusal is STABLE IN KIND. The deciding call retires the attempt,
     * so the immediate re-ask is a FRESH walk: its parks ("ask again", or a
     * leg park naming the torn tail it is about to judge - the bounded
     * probe pays real card faces) are progress, not a second answer. What
     * may never appear is a DIFFERENT verdict: the boundary must answer
     * STATE naming the torn tail, never a card blame, never a completion,
     * never a mutation.                                                    */
    {
        char d4[96];
        unsigned k;

        rc = VDOG_ERR_PRUNER_BUDGET;
        for (k = 0u; k < 8u && rc == VDOG_ERR_PRUNER_BUDGET; ++k) {
            rc = vdog_pruner_compact(&s_po, &rep_big);
        }
        (void)snprintf(d4, sizeof(d4), "re-ask rc=%d why=%u", rc,
                       (unsigned)rep_big.why);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc, d4);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_TORN_TAIL,
                                       (unsigned)rep_big.why, d4);
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, FFS_calls[FFS_OP_RENAME] - snap[FFS_OP_RENAME],
        "the re-ask moved a file");
    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_TRUE_MESSAGE(nb == orig &&
                                 memcmp(text, before, (size_t)orig) == 0,
                             "the re-ask rewrote the ledger");
    po_no_handles_open("the second refusal kept a handle open");
    po_down(&s_po);
}

/* [R3-cov] Audit 6's second unposed shape: a bad, LF-TERMINATED row in
 * FRONT of a torn (unterminated) tail. The two halves pin opposite rules:
 * (a) a torn tail ALONE is a PAUSE - §5.5's "a partial line is the
 * writer's, ask again", nothing consumed - while (b) a terminated junk
 * row BEFORE that tail is damage the act must REFUSE OUTRIGHT: an act may
 * not park past a row it has already seen, delivered, and judged.        */
void test_po_a_bad_row_before_a_torn_tail_refuses_instead_of_parking(void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    static char text[65536];
    static char before[65536];
    unsigned snap[FFS_OP_COUNT];
    unsigned calls;
    long nb;
    long orig;
    int rc = VDOG_ERR_PRUNER_BUDGET;

    /* ---- (a) the torn tail alone: an honest, stable PAUSE.               */
    po_up(&s_po, 0u);
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run); /* the pass runs on the INTACT ledger:
                                        * what compact() inherits is the
                                        * pass's own completed bookkeeping  */
    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "(a) the posed ledger is not on the card");
    {
        const char *tailp = "{\"op\":\"clip\",\"crc32\":\"12345678";
        size_t tl = strlen(tailp);

        TEST_ASSERT_TRUE_MESSAGE((size_t)nb + tl < sizeof(text),
                                 "(a) the ledger will not carry the tail");
        memcpy(text + nb, tailp, tl);
        text[nb + (long)tl] = '\0';
    }
    po_write(PO_J, text);
    /* The pose's own state - whole rows plus the writer's in-flight tail -
     * is what the pause must leave byte-intact: the ruler measures against
     * the pose, not against the pre-corruption file.                       */
    orig = (long)strlen(text);
    memcpy(before, text, (size_t)orig);
    ffs_counters_snapshot(snap);
    for (calls = 0u; calls < 64u; ++calls) {
        rc = vdog_pruner_compact(&s_po, &rep_big);
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            break;
        }
        if ((uint8_t)rep_big.why != (uint8_t)VDOG_PRUNE_OLD_WHY_NONE &&
            (uint8_t)rep_big.why != (uint8_t)VDOG_PRUNE_OLD_WHY_BUDGET) {
            break; /* a BUDGET that NAMES a reason: the pause's verdict    */
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "(a) the torn tail was answered as a"
                                  " verdict instead of a pause");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_TORN_TAIL,
                                   (unsigned)rep_big.why,
                                   "(a) the pause did not name the torn tail");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep_big.completed,
                                   "(a) a walk that stopped short completed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, FFS_calls[FFS_OP_RENAME] - snap[FFS_OP_RENAME],
        "(a) the pause moved a file: an unterminated tail is never consumed");
    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_TRUE_MESSAGE(nb == orig &&
                                 memcmp(text, before, (size_t)orig) == 0,
                                 "(a) the pause rewrote the ledger");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    po_no_handles_open("(a) the pause kept a handle open");
    po_down(&s_po);

    /* ---- (b) junk row FIRST, then the torn tail: the damage answers.     */
    po_up(&s_po, 0u);
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run); /* on the INTACT ledger: the shipped
                                        * pass answers for whole rows its
                                        * own way; the junk+torn pose below
                                        * belongs to compact()'s reader     */
    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_TRUE_MESSAGE(nb > 0, "(b) the posed ledger is not on the card");
    {
        const char *junk = "{\"op\":\"clip\",\"nope\":1}\n";
        const char *tailp = "{\"op\":\"clip\",\"crc32\":\"12345678";
        size_t jl = strlen(junk);
        size_t tl = strlen(tailp);

        TEST_ASSERT_TRUE_MESSAGE((size_t)nb + jl + tl < sizeof(text),
                                 "(b) the ledger will not carry both");
        memcpy(text + nb, junk, jl);
        memcpy(text + nb + (long)jl, tailp, tl);
        text[nb + (long)jl + (long)tl] = '\0';
    }
    po_write(PO_J, text);
    orig = (long)strlen(text);
    memcpy(before, text, (size_t)orig);
    ffs_counters_snapshot(snap);
    for (calls = 0u; calls < 64u; ++calls) {
        rc = vdog_pruner_compact(&s_po, &rep_big);
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            break;
        }
        if ((uint8_t)rep_big.why != (uint8_t)VDOG_PRUNE_OLD_WHY_NONE &&
            (uint8_t)rep_big.why != (uint8_t)VDOG_PRUNE_OLD_WHY_BUDGET) {
            break;
        }
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc,
                                  "(b) the terminated junk row parked like a"
                                  " torn tail instead of refusing as damage");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL,
                                   (unsigned)rep_big.why,
                                   "(b) the refusal did not name the damage"
                                   " it had already delivered to itself");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep_big.completed,
                                   "(b) a damaged ledger completed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        0u, FFS_calls[FFS_OP_RENAME] - snap[FFS_OP_RENAME],
        "(b) the refused act moved a file");
    nb = po_bytes(PO_J, text, sizeof(text));
    TEST_ASSERT_TRUE_MESSAGE(nb == orig &&
                                 memcmp(text, before, (size_t)orig) == 0,
                                 "(b) the refusal rewrote the ledger");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    po_no_handles_open("(b) the refused act kept a handle open");
    po_down(&s_po);
}

/* [R3-#5] D-9's trailing row and §4.7's per-call emission cap share ONE
 * account. With old_lines_per_call at 1, the call that emits the last kept
 * source row has SPENT its allowance: the owed watermark must PARK for the
 * next call rather than ride out as that call's second line. The witness is
 * the per-call write census - no call ever puts more than one line on the
 * scratch - plus the tail park itself and its landing.
 * The pose keeps its survivors LAST: at-EOF is reached in the same walk
 * that emitted the final kept row only when the journal's closing rows are
 * the ones this build writes, and the watermark is owed only when a DROPPED
 * row holds the highest order the journal named - the pose's dead clips sit
 * above every live order for exactly that reason. (Under the pre-fix reset
 * beside po_scratch_open the tail was handed a fresh account and the park
 * below can never be seen: the witness is the park, not the content.)    */
void test_po_a_tail_row_at_the_emission_cap_parks_and_lands_next_call(void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    char after[65536];
    char tail[VDOG_CATALOG_LINE_MAX + 2u];
    unsigned calls;
    unsigned tl;
    unsigned max_writes_one_call = 0u;
    unsigned tail_park_seen = 0u;
    unsigned n_budget = 0u, n_build = 0u, n_eof = 0u, n_topen = 0u;
    unsigned n_rows = 0u;
    unsigned lb_phase = 0u, lb_why = 0u, lb_tail = 0u;
    uint64_t lb_off = 0ull, lb_src = 0ull, lb_rows = 0ull;
    long na;
    int rc = VDOG_ERR_PRUNER_BUDGET;

    po_up(&s_po, 1u); /* one line a call: the cap IS the pose's only short
                       * budget - the walk itself must never answer BUDGET
                       * for its own sake, or the call that delivers the
                       * LAST kept row could reach EOF in a later call and
                       * the trailing line would ride a fresh allowance
                       * honestly (measured: the shipped 64-line scan
                       * budget moved the illegal same-call double write
                       * across orderings, which is harness ordering, not
                       * the module)                                       */
    s_po.cfg.scan_lines_budget = 4096u;
    {
        unsigned i;

        /* Dropped rows FIRST in the file AND highest in the number line -
         * the shipped suite's own shape (dead clips at 9000 above live
         * ones): the trailing watermark is owed only when a DROPPED row's
         * order beats every kept one, so the survivors at 100..102 sit
         * LAST in the file (their emissions are the call's last before
         * EOF, spending the one-line grant there) and the dropped rows at
         * 500..563 are what make the watermark owed. The pose needs no
         * reserve row of its own - the owed trailing line is exactly the
         * thing that must discover the cap already spent; a hand-written
         * one would both fold into the watermark and mis-ask the
         * question.                                                        */
        for (i = 0u; i < VDOG_PRUNE_OLD_MIN_DEAD_ROWS; ++i) {
            po_dead_clip(0x1000u + (uint32_t)i, 500ull + (uint64_t)i);
        }
        for (i = 0u; i < 3u; ++i) {
            po_publish(i + 1u, 100ull + (uint64_t)i);
            if (i == 0u) {
                memcpy(live, s_po_last_id, VDOG_SEG_ID_CHARS + 1u);
            }
        }
    }
    po_run_until_ok(&s_po, &s_po_run);
    ffs_path_arm(NULL, 0, PO_T); /* ruler: scratch writes, whole name        */
    for (calls = 0u; calls < 300u; ++calls) {
        unsigned before_w = FFS_count_hits[FFS_OP_WRITE];
        unsigned d;

        rc = vdog_pruner_compact(&s_po, &rep_big);
        d = FFS_count_hits[FFS_OP_WRITE] - before_w;
        if (d > max_writes_one_call) {
            max_writes_one_call = d;
        }
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                       "a capped call ended with a directory"
                                       " handle still open");
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            n_budget++;
            if ((uint8_t)rep_big.phase_last ==
                (uint8_t)VDOG_PRUNE_OLD_BUILD) {
                n_build++;
            }
            if (s_po.rot_scan_off >= s_po.rot_src_size) {
                n_eof++;
            }
            if (s_po.rot_tail_done == 0u) {
                n_topen++;
            }
            if (s_po.rot_new_clip_rows > 0ull) {
                n_rows++;
            }
            lb_phase = (unsigned)rep_big.phase_last;
            lb_why = (unsigned)rep_big.why;
            lb_off = s_po.rot_scan_off;
            lb_src = s_po.rot_src_size;
            lb_tail = (unsigned)s_po.rot_tail_done;
            lb_rows = s_po.rot_new_clip_rows;
        }
        if (rc == VDOG_ERR_PRUNER_BUDGET &&
            (uint8_t)rep_big.phase_last ==
                (uint8_t)VDOG_PRUNE_OLD_BUILD &&
            s_po.rot_scan_off >= s_po.rot_src_size &&
            s_po.rot_tail_done == 0u) {
            tail_park_seen = 1u; /* the walk is AT EOF and the owed tail is
                                  * still waiting: this is the park §4.7
                                  * demands and the old reset made illegal   */
        }
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            break;
        }
    }
    ffs_path_arm(NULL, 0, NULL);
    /* Pins in order of what separates the tree from the fix, each with a
     * numeric-only diagnosis: po_bytes answers the driver's bytes with NO
     * terminator, so no string call may run over one until the caller
     * supplies the NUL (the first parent pose did strstr surgery on an
     * unterminated buffer in the miss branch and killed the test binary -
     * a witness that crashes the suite before its FAILED line is no
     * witness at all).                                                     */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, max_writes_one_call,
                                   "a call put more than one line on the"
                                   " scratch under a one-line cap: the"
                                   " trailing reserve rode a spent"
                                   " allowance");
    {
        char d5[240];

        (void)snprintf(d5, sizeof(d5),
                       "the owed tail was never parked at the cap:"
                       " budget=%u build=%u atEOF=%u tailopen=%u rows=%u"
                       " last-park phase=%u why=%u off=%llu src=%llu"
                       " taildone=%u nrows=%llu",
                       n_budget, n_build, n_eof, n_topen, n_rows,
                       lb_phase, lb_why,
                       (unsigned long long)lb_off,
                       (unsigned long long)lb_src,
                       lb_tail, (unsigned long long)lb_rows);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, tail_park_seen, d5);
    }
    {
        char d9[128];

        (void)snprintf(d9, sizeof(d9),
                       "the capped rotation never decided: rc=%d phase=%u"
                       " why=%u off=%llu src=%llu tail=%u rows=%llu",
                       rc, (unsigned)rep_big.phase_last,
                       (unsigned)rep_big.why,
                       (unsigned long long)s_po.rot_scan_off,
                       (unsigned long long)s_po.rot_src_size,
                       (unsigned)s_po.rot_tail_done,
                       (unsigned long long)s_po.rot_new_clip_rows);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc, d9);
    }
    TEST_ASSERT_EQUAL_UINT8(1u, rep_big.completed);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, rep_big.reserve_rows_emitted,
                                    "the landed tail is not in the report");
    na = po_bytes(PO_J, after, sizeof(after));
    TEST_ASSERT_TRUE_MESSAGE(na > 0, "the promoted journal is unreadable");
    if ((unsigned long)na < sizeof(after)) {
        after[na] = '\0'; /* strstr below judges this buffer: po_bytes is
                           * driver-honest and never terminates            */
    }
    tl = po_reserve_line(tail, sizeof(tail), 563ull);
    tail[tl] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(after, tail),
                                 "the parked watermark never landed: the"
                                 " burned floor is unclaimed on the card");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, po_reserve_rows(after, (unsigned)na),
                                   "the new journal holds not exactly the"
                                    " one reserve row D-9 owes");
    po_down(&s_po);
}

void test_po_a_cold_reconcile_prices_its_unlink_before_it_moves_anything(void)
{
    char before[4096];
    char now[4096];
    char lid[VDOG_SEG_ID_CHARS + 1u];
    vdog_sd_capacity_t cap;
    uint64_t free0 = 0ull, free1 = 0ull, moved;
    uint64_t unit;
    long jlen;
    long jb0, jb1;
    unsigned census = 0u;
    unsigned oc;
    unsigned snap[FFS_OP_COUNT];

    /* [R3-#2] Three honest states, each pinned against the EXACT clusters
     * the card really freed - never the moved/2..moved range that let a
     * half-priced (or cache-stale) window through, and never a force-zeroed
     * cache field (that manufactured the cold state instead of meeting it).
     * (a) meets the reconcile on a STALE-WARM cache (po_up's health pose
     * already sampled the volume), (b) adds the act's own S0 sample to the
     * same shape after its archive unlink was refused (the finding's
     * shape), and (c) is the E-5/E-11 four-tuple whose only removal is the
     * archive.                                                            */
    po_up(&s_po, 0u); /* FIRST: po_up is what puts the card's cluster at
                       * eight sectors, so the unit is the card's figure and
                       * never a remembered global from an earlier case     */
    unit = (uint64_t)FFS_sec_per_clus * 512ull; /* the card's cluster        */
    po_seed_journal(PO_J, 6u, 5ull);           /* the record's PRE file       */
    po_write(PO_T, "{\"op\":\"clip\"}\n{\"op\":\"clip\"}\n");
    jlen = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE(jlen > 0);
    po_id(lid, 5u); /* the seeder's last row: base 5, six rows -> id 5, 10   */
    po_token(PO_I, (uint64_t)jlen, 6ull, ((uint64_t)jlen / 2ull) + 1ull,
             3ull, lid, 10ull, 0);
    jb0 = po_bytes(PO_J, now, sizeof(now));
    TEST_ASSERT_EQUAL_INT((int)jlen, (int)jb0);

    /* (a) meets the reconcile on a STALE-WARM cache too - and honestly so:
     * po_up's own health pose asked the card for its volume (the fake's
     * volume model has to be ON for the act to price anything), so by the
     * time the residue is seeded the instance remembers a number from
     * before the scratch and the token existed. That is exactly the
     * half of the finding the pre-fix condition trusted: `allocated_bytes
     * != 0` is NOT a witness for this unlink's before-side, and the settle
     * must re-ask anyway. (b) adds the act's own S0 sample to the same
     * shape; (c) is the E-5/E-11 four-tuple.                              */
    TEST_ASSERT_TRUE_MESSAGE(s_po.allocated_bytes != 0ull,
                             "(a) the pose lost the stale-warm shape the"
                             " finding names: the cache reads cold, so the"
                             " re-ask this leg pins would go untested");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_capacity_refresh(seg_sd()));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, vdog_sd_capacity(seg_sd(), &cap),
                                  "the card would not name its free bytes:"
                                  " no before-side to price against");
    free0 = cap.free_bytes; /* the CARD's figure, not the pruner's cache     */
    /* [R2-#7] on the COLD leg too: the reconciler's walk belongs in the
     * published price, so pin it against the card's own census - every
     * driver call this settle made, counted independently of stats_spent.
     * Without the cold leg's bill the figure drops below the census and
     * this reds; the walk is no longer free.                               */
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, po_settle_ask(&s_po, &rep_big,
                                                         NULL),
                                  "the E-3 four-tuple refused a boot that was"
                                  " only asked to reconcile it");
    for (oc = 0u; oc < (unsigned)FFS_OP_COUNT; ++oc) {
        census += FFS_calls[oc] - snap[oc];
    }
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(unit, rep_big.bytes_reclaimed,
                                     "(a) the stale-warm reconcile's credit"
                                     " is not EXACTLY the one cluster the"
                                     " removed scratch held");
    /* MEASURED at this head: the card counted fifteen calls for this
     * reconcile - the journal's scan pass (open, its streamed reads and
     * closes, the token's visit: SEVEN scanner visits folded by
     * pru_bill_scan_ops) beside the six metadata faces (the four-tuple
     * stats and the two removals) - and the report published thirteen:
     * every ledger visit billed, only the two volume-sampling asks (not
     * ledger visits) outside. Under the parent the figure was six: the
     * cold walk walked free, the very hole [R2-#7] names.               */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(13u, (unsigned)rep_big.driver_ops_last,
                                   "the cold reconcile's published price is"
                                   " not the card's billing: its metadata"
                                   " faces plus the scan pass it owed");
    /* [R4-#2-tight] TWO-SIDED: the published price is the census minus
     * exactly the volume asks - never a bare ceiling that a leg could hide
     * behind by under-asking. The 13u above and this equality together pin
     * fifteen card calls and no more, so no face can go unbilled AND no
     * face can be invented.                                                  */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(census,
                                   (unsigned)rep_big.driver_ops_last + 2u,
                                   "the cold reconcile's published price is"
                                   " not the card's census behind its two"
                                   " volume asks: a leg is unbilled or the"
                                   " figure prices asks the card never saw");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_capacity_refresh(seg_sd()));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, vdog_sd_capacity(seg_sd(), &cap),
                                  "the card would not name its free bytes"
                                  " after the moves either");
    free1 = cap.free_bytes;
    moved = free1 - free0;
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(unit * 2ull, moved,
                                     "(a) the card freed EXACTLY the two"
                                     " clusters the reconcile removed (the"
                                     " scratched paired window plus the"
                                     " unpaired token retirement)");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, rep_big.reclaim_unreported,
                                    "the volume answered: the move is owed a"
                                    " figure, not a shrug");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    jb1 = po_bytes(PO_J, now, sizeof(now));
    TEST_ASSERT_EQUAL_INT((int)jb0, (int)jb1);
    po_down(&s_po);

    /* (b) [R3-#2] the finding's shape: the SAME instance, its allocation
     * cache WARM with the act's own S0 figure (taken before the scratch and
     * the token existed), meets an E-11 residue - the swap landed and the
     * archive unlink was refused. The settle on this instance must not
     * price its removal off that remembered number: it re-asks the volume
     * and credits EXACTLY the archive's own clusters. Under the pre-fix
     * conditional (sample only when the cache reads zero) the before-side
     * here is the stale S0 figure and this credit comes out wrong.        */
    po_up(&s_po, 0u);
    {
        char live[VDOG_SEG_ID_CHARS + 1u];
        char pre_buf[32768]; /* the archive is the pre-rotation ledger: it
                              * outgrows the inline cap, and po_bytes answers
                              * "unreadable" (never a partial) above the
                              * caller's cap, so the buffer is the pose's   */
        unsigned calls;
        int rc2 = VDOG_ERR_PRUNER_BUDGET;
        long osz;
        uint64_t want;

        po_trigger_pose(live);
        /* The trigger gate judges what the eviction pass has PROVEN dead:
         * a pose the pass has never seen answers UNDER_MIN (why=1) and no
         * act ever starts, so no S9 is ever reached. Drive the pass first,
         * exactly as every other rotation pose here does, and only then
         * arm the refusal the finding names.                              */
        po_run_until_ok(&s_po, &s_po_run);
        FFS_fail_path = PO_O; /* the card refuses THIS one unlink            */
        FFS_fail_at_path[FFS_OP_REMOVE] = 1;
        for (calls = 0u; calls < 64u; ++calls) {
            rc2 = vdog_pruner_compact(&s_po, &rep_big);
            if (rc2 != VDOG_ERR_PRUNER_BUDGET) {
                break;
            }
        }
        FFS_fail_path = NULL;
        FFS_fail_at_path[FFS_OP_REMOVE] = -1;
        {
            char db[384];
            char jd[140];
            long jn = po_bytes(PO_J, pre_buf, sizeof(pre_buf));

            if (jn > 120) {
                memmove(jd, pre_buf + (size_t)(jn - 120), 120u);
                jd[120] = '\0';
            } else if (jn > 0) {
                memcpy(jd, pre_buf, (size_t)jn);
                jd[jn] = '\0';
            } else {
                jd[0] = '\0';
            }
            (void)snprintf(db, sizeof(db),
                           "(b) rc=%d ph=%u why=%u unrep=%u comp=%u O=%d"
                           " I=%d T=%d J=%d jn=%ld tail=[%.120s]",
                           rc2, (unsigned)rep_big.phase_last,
                           (unsigned)rep_big.why,
                           (unsigned)rep_big.reclaim_unreported,
                           (unsigned)rep_big.completed,
                           po_exists(PO_O), po_exists(PO_I),
                           po_exists(PO_T), po_exists(PO_J), jn, jd);
            TEST_ASSERT_TRUE_MESSAGE(rc2 == VDOG_ERR_PRUNER_CARD, db);
        }
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, rep_big.completed,
                                        "(b) a rotation whose archive still"
                                        " stands called itself complete");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1u, rep_big.reclaim_unreported,
                                        "(b) the refused unlink was not"
                                        " carried as owed");
        TEST_ASSERT_EQUAL_INT(1, po_exists(PO_O));
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_I),
                                      "(b) the licence vanished with its work"
                                      " unanswered - it is what makes the"
                                      " residue decidable");
        osz = po_bytes(PO_O, pre_buf, sizeof(pre_buf));
        TEST_ASSERT_TRUE_MESSAGE(osz > 0, "(b) the archive is unreadable");
        want = ((uint64_t)osz + unit - 1ull) / unit * unit;
        /* The WARM pin: this is precisely the state the force-zero used to
         * erase - a nonzero cache that describes the world before the
         * scratch and token were ever written.                            */
        TEST_ASSERT_TRUE_MESSAGE(s_po.allocated_bytes != 0ull,
                                 "(b) the pose left the allocation cache"
                                 " cold: the same-instance staleness the"
                                 " finding names is not posed");
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_capacity_refresh(seg_sd()));
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, vdog_sd_capacity(seg_sd(), &cap),
                                      "(b) the card refused the before-side");
        free0 = cap.free_bytes;
        ffs_counters_snapshot(snap);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, po_settle_ask(&s_po, &rep_big,
                                                             NULL),
                                      "(b) the warm E-11 residue was not"
                                      " reconciled");
        po_no_handles_open("(b) the warm reconcile left a handle standing");
        {
            unsigned census_b = 0u;

            for (oc = 0u; oc < (unsigned)FFS_OP_COUNT; ++oc) {
                census_b += FFS_calls[oc] - snap[oc];
            }
            /* [R4-#2-tight] the same two-sided rule on the warm leg: the
             * published price IS the census behind the volume asks, to the
             * call.                                                          */
            TEST_ASSERT_EQUAL_UINT_MESSAGE(census_b,
                                           (unsigned)rep_big.driver_ops_last
                                               + 2u,
                                           "(b) the warm reconcile's"
                                           " published price is not the"
                                           " card's census behind its two"
                                           " volume asks");
        }
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(want, rep_big.bytes_reclaimed,
                                         "(b) the warm settle did not credit"
                                         " EXACTLY the archive's clusters:"
                                         " the before-side came off a stale"
                                         " remembered allocation");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, rep_big.reclaim_unreported,
                                        "(b) the settled debt stayed carried");
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, s_po.rot_armed,
                                        "(b) the reconciled act stayed armed"
                                        " over files that no longer exist");
        po_down(&s_po);
    }

    /* (c) fresh-init E-5/E-11 four-tuple: the swap landed, the archive
     * unlink never happened, and this boot has asked the volume nothing.
     * The removal is the archive alone (the token goes unpaired), so the
     * claim is EXACTLY the archive's clusters and nothing else.           */
    po_up(&s_po, 0u);
    {
        long osz2, jsz2;
        uint64_t want2;

        po_seed_journal(PO_J, 3u, 4ull);     /* the NEW-side journal stands  */
        po_seed_journal(PO_O, 6u, 5ull);     /* the archive the token names  */
        jsz2 = po_bytes(PO_J, now, sizeof(now));
        osz2 = po_bytes(PO_O, before, sizeof(before));
        TEST_ASSERT_TRUE_MESSAGE(jsz2 > 0 && osz2 > jsz2,
                                 "(c) the pose is not a swap that shrank");
        po_id(lid, 5u);
        po_token(PO_I, (uint64_t)osz2, 6ull, (uint64_t)jsz2, 3ull,
                 lid, 10ull, 0);
        {   /* The BOOT's order, honestly posed: the host zeroes the
             * instance, init()s it, and the reconciler runs BEFORE any
             * door has asked the volume - which is the exact shape the
             * pre-fix cold reconcile priced off a remembered number
             * (po_up's own healthy-pose eval had warmed this instance's
             * cache, so asserting "fresh" on it was false). Nothing on
             * the card is touched here; only this instance's memory.    */
            vdog_pruner_cfg_t cfg_c = s_po.cfg;

            TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(&s_po));
            memset(&s_po, 0, sizeof(s_po));
            TEST_ASSERT_EQUAL_INT_MESSAGE(
                VDOG_OK, vdog_pruner_init(&s_po, seg_sd(), &s_po_cat, &cfg_c),
                "(c) the reseat refused: the boot could not have asked");
        }
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, s_po.allocated_bytes,
                                         "(c) not a fresh-init pose");
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_capacity_refresh(seg_sd()));
        TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(seg_sd(), &cap));
        free0 = cap.free_bytes;
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, po_settle_ask(&s_po, &rep_big,
                                                             NULL),
                                      "(c) the E-5/E-11 four-tuple refused"
                                      " its reconcile");
        want2 = ((uint64_t)osz2 + unit - 1ull) / unit * unit;
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(want2, rep_big.bytes_reclaimed,
                                         "(c) the credit is not EXACTLY the"
                                         " archive's clusters - the one file"
                                         " this settle removed");
        TEST_ASSERT_EQUAL_UINT8(0u, rep_big.reclaim_unreported);
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
        TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J)); /* the swap's file stands */
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                      vdog_sd_capacity_refresh(seg_sd()),
                                      "(c) the after-side would not answer");
        TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(seg_sd(), &cap));
        free1 = cap.free_bytes;
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(want2 + unit, free1 - free0,
                                         "(c) the card freed exactly the"
                                         " archive's clusters plus the token"
                                         " retirement's own cluster");
        po_down(&s_po);
    }

    /* (d) what a refused capacity face REALLY is on this card: every fatal
     * driver verdict at the volume face tears the session down through
     * fail_session() (vdog_sd.c, 1.7-inherited), so the honest shape is a
     * CARD answer that MOVES NOTHING and CLAIMS NOTHING - the reconcile is
     * deferred to a boot whose card answers, which is leg (a)'s pose. The
     * unreported-debt half of this rule belongs to the act's own S8/S10
     * face and is pinned there (disclosed: a cold unlink that mutated while
     * its credit read faulted is not a shape this card can present).       */
    po_up(&s_po, 0u);
    po_seed_journal(PO_J, 6u, 5ull);
    po_write(PO_T, "{\"op\":\"clip\"}\n{\"op\":\"clip\"}\n");
    jlen = po_bytes(PO_J, before, sizeof(before));
    po_token(PO_I, (uint64_t)jlen, 6ull, ((uint64_t)jlen / 2ull) + 1ull,
             3ull, lid, 10ull, 0);
    FFS_capacity_fail = VDOG_SD_DRV_IO;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_CARD,
                                  po_settle_ask(&s_po, &rep_big, NULL),
                                  "a refused volume face was answered as a"
                                  " verdict instead of a card fault");
    FFS_capacity_fail = 0;
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, rep_big.bytes_reclaimed,
                                     "a volume nobody heard claimed bytes");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_T),
                                  "the faulted settle unlinked a file behind"
                                  " the volume it could not price");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, po_exists(PO_I),
                                  "the faulted settle retired the licence it"
                                  " could not pay for");
    po_down(&s_po);
}

/* [R4-#1] An unlink the LEDGER refused is a park, never a card verdict.
 * The E-3 fixture meters eleven faces before its two removals, so under a
 * legal fixed ten-face grant the very unlink the reconcile exists to
 * perform is refused BEFORE the card is ever asked. That pre-driver refusal
 * used to be mapped to CARD with the bytes carried as reclaim_unreported -
 * a verdict no card gave for a removal no card saw - and the matched scan
 * disarmed behind it, so every retry re-bought the whole walk it had
 * already answered and starved the unlink again: no card error, no
 * progress. Now the park answers BUDGET claiming nothing, the licence
 * stays armed at its cursor, and the SAME unlink is attempted (and lands)
 * on the next call: bounded convergence under a fixed grant.              */
void test_po_a_cold_unlink_the_grant_refuses_parks_and_lands(void)
{
    char before[4096];
    char now[4096];
    char again[4096];
    char lid[VDOG_SEG_ID_CHARS + 1u];
    uint64_t unit;
    long jlen, jb0, jb1;
    unsigned snap_c[FFS_OP_COUNT];
    unsigned calls;
    unsigned cen = 0u;
    unsigned oc;
    int rc = VDOG_ERR_PRUNER_BUDGET;

    po_up(&s_po, 0u); /* FIRST: the health pose warms the volume cache the
                       * honest way (no force-zero), as the finding's did   */
    unit = (uint64_t)FFS_sec_per_clus * 512ull; /* the card's cluster       */
    po_seed_journal(PO_J, 6u, 5ull);
    po_write(PO_T, "{\"op\":\"clip\"}\n{\"op\":\"clip\"}\n");
    jlen = po_bytes(PO_J, before, sizeof(before));
    TEST_ASSERT_TRUE(jlen > 0);
    po_id(lid, 5u);
    po_token(PO_I, (uint64_t)jlen, 6ull, ((uint64_t)jlen / 2ull) + 1ull,
             3ull, lid, 10ull, 0);
    jb0 = po_bytes(PO_J, now, sizeof(now));
    TEST_ASSERT_EQUAL_INT((int)jlen, (int)jb0);
    /* The finding's legal grant: a FIXED ten-face lease, the same number
     * the commit park's resume obeys - well under a fresh boot's appetite
     * and above the frozen section, so parks are the grant's, not luck.    */
    s_po.cfg.stat_budget = 10u;

    for (calls = 0u; calls < 16u; ++calls) {
        ffs_counters_snapshot(snap_c);
        rc = vdog_pruner_compact_settle(&s_po, &rep_big);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                       "a settle call ended with a directory"
                                       " handle still open");
        cen = 0u;
        for (oc = 0u; oc < (unsigned)FFS_OP_COUNT; ++oc) {
            cen += FFS_calls[oc] - snap_c[oc];
        }
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            break;
        }
        if ((uint8_t)rep_big.why != (uint8_t)VDOG_PRUNE_OLD_WHY_NONE) {
            break; /* a BUDGET that NAMES a reason is a verdict, not a park */
        }
        /* A park defers the question; it decides nothing and owes nothing.
         * Under the parent the first unlink-park lands here RED: CARD with
         * the bytes the card never saw carried as an unreported debt.      */
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, rep_big.reclaim_unreported,
                                        "the grant-refused unlink travelled"
                                        " as an unreported debt: nothing was"
                                        " removed, so no bytes are owed a"
                                        " figure");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, rep_big.completed,
                                        "a parked reconcile called itself"
                                        " complete");
        TEST_ASSERT_TRUE_MESSAGE(
            (unsigned)rep_big.driver_ops_last > 0u,
            "a parked settle call that asked the card reported paying"
            " nothing");
        TEST_ASSERT_TRUE_MESSAGE(
            (unsigned)rep_big.driver_ops_last <= cen,
            "a parked settle call billed above the card's own census for"
            " it: the published price may never exceed what the card"
            " counted");
        /* The licence stands through the park: same files, same bytes.     */
        TEST_ASSERT_EQUAL_INT(1, po_exists(PO_T));
        TEST_ASSERT_EQUAL_INT(1, po_exists(PO_I));
        TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    }
    TEST_ASSERT_TRUE_MESSAGE(calls < 16u,
                             "the cold reconcile never converged under a"
                             " legal fixed ten-face grant: the walk that"
                             " licenses the unlink is re-bought every call");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the budget-parked cold unlink never"
                                  " landed on a later call");
    /* (No completed==1 here BY DESIGN: the reconciler is not the act -
     * (a) shows a settling cold reconcile completes with the flag down.
     * The removals themselves, pinned below, are what completion means.)  */
    TEST_ASSERT_EQUAL_UINT8(0u, rep_big.reclaim_unreported);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(unit, rep_big.bytes_reclaimed,
                                     "the landed reconcile does not credit"
                                     " EXACTLY the scratch's cluster");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    jb1 = po_bytes(PO_J, again, sizeof(again));
    TEST_ASSERT_EQUAL_INT((int)jb0, (int)jb1);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(now, again, (size_t)jb0),
                                  "the reconcile that returned from a park"
                                  " touched the promoted journal");
    TEST_ASSERT_TRUE_MESSAGE((unsigned)rep_big.driver_ops_last <= cen,
                             "the deciding call billed above the card's"
                             " own census for it");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(10u, (unsigned)s_po.cfg.stat_budget,
                                   "a settle call widened the fixed"
                                   " ten-face grant it was given");
    po_no_handles_open("the budget-parked reconcile kept a handle open");
    s_po.cfg.stat_budget = 0u;
    po_down(&s_po);
}

/* [R5-#1] The token retirement is a face like every other face, and the
 * grant may refuse it BEFORE the card is ever asked. The pose is the
 * finding's own recovery state: no `.old`, no scratch, a COMPLETE journal in
 * the 1,025..1,536-byte band (well below the shipped scan row cap), and a
 * PRE intent whose four figures the standing journal answers - so the settle
 * walks the journal, MATCHES, and the only face left is the token's own
 * unlink. Under the finding's fixed ten-face grant that last is the face
 * the ledger refuses pre-driver, and the answer is a park: BUDGET, no
 * reason named, ZERO removal calls on the card's own census, licence and
 * journal byte-identical, and the verified scan stays armed at its cursor
 * ([R4-#1]) so the retry re-asks this ONE face instead of re-buying the
 * walk. Under the parent the same call is CARD (-152) with the reconcile
 * buried, and it never lands.                                               */
void test_po_a_token_retirement_the_grant_refuses_parks_and_lands(void)
{
    char before[4096];
    char now[4096];
    char again[4096];
    char tok0[512];
    char tok1[512];
    char lid[VDOG_SEG_ID_CHARS + 1u];
    long jlen, tb0, tb1;
    unsigned snap_c[FFS_OP_COUNT];
    unsigned calls;
    unsigned cen = 0u;
    unsigned rem = 0u;
    unsigned rem0 = 0u;
    unsigned oc;
    int rc = VDOG_ERR_PRUNER_BUDGET;

    po_up(&s_po, 0u); /* shipped defaults; the case names its own grant below */
    po_seed_journal(PO_J, 4u, 5ull); /* four clip rows: ~1,252 B, inside the
                                      * finding's complete-file band and far
                                      * below the shipped 64-row scan cap   */
    jlen = po_bytes(PO_J, before, sizeof(before));
    memcpy(now, before, (size_t)jlen);
    TEST_ASSERT_TRUE_MESSAGE(jlen >= 1025L && jlen <= 1536L,
                             "the pose's journal is not the finding's"
                             " complete 1,025..1,536-byte file");
    po_id(lid, 3u);
    po_token(PO_I, (uint64_t)jlen, 4ull, ((uint64_t)jlen / 2ull) + 1ull,
             2ull, lid, 8ull, 0);
    /* The finding's card: journal + token and NOTHING else. No `.old`, no
     * scratch: the swap never landed and the last face owed is I's.        */
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    tb0 = po_bytes(PO_I, tok0, sizeof(tok0));
    TEST_ASSERT_TRUE_MESSAGE(tb0 > 0, "the pose could not put the licence"
                                      " on the card");
    rem0 = FFS_calls[FFS_OP_REMOVE]; /* the card's own tally from HERE: the
                                      * pose's own writes unlinked before
                                      * writing, and the counters are shared  */

    s_po.cfg.stat_budget = 10u; /* the finding's fixed ten-face grant        */
    for (calls = 0u; calls < 16u; ++calls) {
        ffs_counters_snapshot(snap_c);
        rc = vdog_pruner_compact_settle(&s_po, &rep_big);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_dir_open_count(seg_sd()),
                                       "a settle call ended with a directory"
                                       " handle still open");
        cen = 0u;
        rem = 0u;
        for (oc = 0u; oc < (unsigned)FFS_OP_COUNT; ++oc) {
            cen += FFS_calls[oc] - snap_c[oc];
            if (oc == (unsigned)FFS_OP_REMOVE) {
                rem = FFS_calls[oc] - snap_c[oc];
            }
        }
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            break;
        }
        if ((uint8_t)rep_big.why != (uint8_t)VDOG_PRUNE_OLD_WHY_NONE) {
            break; /* a BUDGET that NAMES a reason is a verdict, not a park */
        }
        /* The park is the TOKEN face, not the walk: the scan already
         * MATCHED, and an armed tally of every row is the witness.         */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(4u, s_po.rot_scan_rows,
                                       "the grant-refused token unlink did"
                                       " not park behind a COMPLETE verified"
                                       " scan");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, rem,
                                       "the budget-parked token retirement"
                                       " asked the card to remove anything:"
                                       " the ledger refused it pre-driver");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, rep_big.reclaim_unreported,
                                        "the grant-refused retirement"
                                        " travelled as an unreported debt:"
                                        " nothing was removed, nothing owed");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, rep_big.completed,
                                        "a parked reconcile called itself"
                                        " complete");
        TEST_ASSERT_TRUE_MESSAGE(
            (unsigned)rep_big.driver_ops_last > 0u,
            "a parked settle call that asked the card reported paying"
            " nothing");
        TEST_ASSERT_TRUE_MESSAGE(
            (unsigned)rep_big.driver_ops_last <= cen,
            "a parked settle call billed above the card's own census for"
            " it: the published price may never exceed what the card"
            " counted");
        /* The licence stands through every park, byte for byte.            */
        tb1 = po_bytes(PO_I, tok1, sizeof(tok1));
        TEST_ASSERT_EQUAL_INT_MESSAGE((int)tb0, (int)tb1,
                                      "a parked settle changed the licence's"
                                      " length");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(tok0, tok1, (size_t)tb0),
                                      "a parked settle changed the licence's"
                                      " bytes");
        tb1 = po_bytes(PO_J, again, sizeof(again));
        TEST_ASSERT_EQUAL_INT_MESSAGE((int)jlen, (int)tb1,
                                      "a parked settle moved the journal's"
                                      " cursor");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(before, again, (size_t)jlen),
                                      "a parked settle touched the journal");
    }
    TEST_ASSERT_TRUE_MESSAGE(calls < 16u,
                             "the token retirement never landed under a"
                             " legal fixed ten-face grant: the verified"
                             " scan was re-bought instead of re-asked");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "the budget-parked token retirement never"
                                  " landed on a later call");
    TEST_ASSERT_EQUAL_UINT8(0u, rep_big.reclaim_unreported);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, rep_big.bytes_reclaimed,
                                     "a bare licence unlink credited clusters"
                                     " the volume was never asked about");
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_J));
    tb1 = po_bytes(PO_J, again, sizeof(again));
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)jlen, (int)tb1,
                                  "the settle that retired the licence moved"
                                  " the journal");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(now, again, (size_t)jlen),
                                  "the settle that retired the licence"
                                  " touched the journal's bytes");
    TEST_ASSERT_TRUE_MESSAGE((unsigned)rep_big.driver_ops_last <= cen,
                             "the deciding call billed above the card's own"
                             " census for it");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, FFS_calls[FFS_OP_REMOVE] - rem0,
                                   "the reconcile that landed the licence"
                                   " asked the card to remove exactly one"
                                   " file - the token - and nothing else");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(10u, (unsigned)s_po.cfg.stat_budget,
                                   "a settle call widened the fixed"
                                   " ten-face grant it was given");
    po_no_handles_open("the budget-parked token retirement kept a handle"
                       " open");
    s_po.cfg.stat_budget = 0u;
    po_down(&s_po);
}

/* [R2-#6] §4.8's restart, answered as a park: the scratch vanished behind a
 * parked build (a repair pass, a removal nobody licensed), and the build
 * that meets its absence RESTARTS the attempt - it does not append at the
 * remembered offset, does not blame the card, and does not keep a phase
 * alive over a file that no longer exists.                                   */
void test_po_a_scratch_that_vanished_mid_build_restarts_the_act_cleanly(void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    int rc;

    po_up(&s_po, 2u);
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run);
    rc = vdog_pruner_compact(&s_po, &rep_big);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, rc);
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint8_t)VDOG_PRUNE_OLD_BUILD,
                                   (uint8_t)s_po.rot_phase,
                                   "the pose did not park a build");
    TEST_ASSERT_TRUE_MESSAGE(s_po.rot_scratch_bytes > 0ull,
                             "the parked build had written nothing to resume");
    TEST_ASSERT_EQUAL_INT(1, po_exists(PO_T));
    /* The card loses the scratch behind us - by something we never asked.   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(seg_sd(), PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));

    rc = vdog_pruner_compact(&s_po, &rep_big);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUDGET, rc,
                                  "a vanished scratch was answered as a"
                                  " verdict instead of a fresh start");
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint8_t)VDOG_PRUNE_OLD_IDLE,
                                   (uint8_t)s_po.rot_phase,
                                   "the restart left a phase standing");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, s_po.rot_armed,
                                   "the restart kept an arm over a file that"
                                   " no longer exists");
    TEST_ASSERT_EQUAL_UINT64(0ull, s_po.rot_scratch_bytes);
    TEST_ASSERT_EQUAL_UINT64(0ull, s_po.rot_scan_off);

    /* and the same door, asked again, completes the rotation the park lost  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, po_ask(&s_po, &rep_big, NULL));
    TEST_ASSERT_EQUAL_UINT8(1u, rep_big.completed);
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
    TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
    po_down(&s_po);
}

/* [R2-#7] driver_ops_last is the act's price on the CARD's ledger, not a
 * recollection of the metadata faces. The walk is what the old figure
 * omitted: a parked build had already opened the journal, streamed chunks
 * and re-seought it - card calls by the dozen - and still reported the
 * metadata count as its whole bill. The first park of a real rotation is
 * where that difference is visible.                                          */
void test_po_the_act_bills_the_card_s_own_price_not_a_memory(void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    unsigned calls;
    int rc;

    po_up(&s_po, 4u); /* a small grant: the FIRST call parks inside the walk */
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run);
    rc = vdog_pruner_compact(&s_po, &rep_big);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, rc);
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint8_t)VDOG_PRUNE_OLD_BUILD,
                                   (uint8_t)s_po.rot_phase,
                                   "the pose did not park a build");
    TEST_ASSERT_TRUE_MESSAGE(rep_big.driver_ops_last > rep_big.meta_ops_last,
                             "the act billed only its metadata faces: the"
                             " scan it paid for is missing from the figure");
    TEST_ASSERT_TRUE_MESSAGE(rep_big.driver_ops_last > 0u,
                             "a call that opened and streamed the journal"
                             " reported paying nothing");
    /* and it still finishes, with the ledger still climbing                  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, po_ask(&s_po, &rep_big, &calls));
    TEST_ASSERT_EQUAL_UINT8(1u, rep_big.completed);
    po_down(&s_po);

    /* (b) [R3-#3] the REFUSAL window, billed to the last call the card
     * counted. The junk row sits BELOW the kept rows, so the walk fills the
     * scratch, meets the row nobody vouches for, and the refusal that
     * retires the act goes and REMOVES the scratch it had written. The
     * published price must be the card's census behind that cleanup, not
     * the figure po_mark stamped before the removals were paid. The two
     * constants are MEASURED at this head: `unbilled` is the set of calls
     * that are not ledger visits (volume asks), and the equality is what a
     * pre-cleanup publish reddens by exactly the cleanup's own calls.     */
    {
        char text[65536];
        unsigned snap_c[FFS_OP_COUNT];
        unsigned census_b = 0u;
        unsigned rm_b;
        unsigned wr_b;
        long nb;

        po_up(&s_po, 0u);
        po_trigger_pose(live);
        /* The junk row goes LAST: the walk must first keep rows (so the
         * scratch exists and cleanup has a removal to pay for).           */
        nb = po_bytes(PO_J, text, sizeof(text));
        TEST_ASSERT_TRUE_MESSAGE(nb > 0, "(b) the posed ledger is not on the"
                                         " card");
        {
            const char *junk = "{\"op\":\"clip\",\"nope\":1}\n";
            size_t jl = strlen(junk);

            TEST_ASSERT_TRUE_MESSAGE((size_t)nb + jl < sizeof(text),
                                     "(b) the ledger will not hold the row");
            memcpy(text + nb, junk, jl);
            text[nb + (long)jl] = '\0';
        }
        po_write(PO_J, text);
        po_run_until_ok(&s_po, &s_po_run);
        wr_b = FFS_calls[FFS_OP_WRITE]; /* whole-window ruler for the (b)
                                         * scratch-write vacuity pin        */
        rc = VDOG_ERR_PRUNER_STATE;
        for (calls = 0u; calls < 64u; ++calls) {
            /* The census is taken PER CALL and kept for the LAST one: the
             * published driver_ops_last prices the call that decided, and
             * the earlier parks each published (and spent) their own.     */
            ffs_counters_snapshot(snap_c);
            rm_b = FFS_calls[FFS_OP_REMOVE];
            rc = vdog_pruner_compact(&s_po, &rep_big);
            if (rc != VDOG_ERR_PRUNER_BUDGET) {
                break;
            }
        }
        for (calls = 0u; calls < (unsigned)FFS_OP_COUNT; ++calls) {
            census_b += FFS_calls[calls] - snap_c[calls];
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_STATE, rc,
                                      "(b) the junk row did not refuse the"
                                      " act");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL,
                                       (unsigned)rep_big.why,
                                       "(b) the refusal did not name the"
                                       " damage it met");
        TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_REMOVE] > rm_b,
                                 "(b) vacuous: the refusal had no cleanup"
                                 " removal to bill - the scratch never grew");
        TEST_ASSERT_TRUE_MESSAGE(FFS_calls[FFS_OP_WRITE] > wr_b,
                                 "(b) vacuous: nothing was ever written to"
                                 " the scratch");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep_big.completed,
                                       "(b) a damaged ledger completed");
        /* MEASURED at this head: the refusing call published FOURTEEN -
         * every metered face the deciding call paid, INCLUDING the scratch
         * removal its own cleanup performed. The card's census for the same
         * call (open/write/flush/close of the scratch are driver calls but
         * not metered faces) sits above it, and the published figure may
         * only ever sit below that. Under the arm that deletes po_discard's
         * final publish this comes out BELOW fourteen: the report keeps the
         * stamp taken before the cleanup bought its removal - the exact
         * underbilling the finding names.                                 */
        TEST_ASSERT_EQUAL_UINT_MESSAGE(14u,
                                       (unsigned)rep_big.driver_ops_last,
                                       "(b) the refusal published the price"
                                       " it stamped BEFORE cleanup paid for"
                                       " the scratch removal it performed");
        /* [R4-#2-tight] TWO-SIDED, exact, against the independent census.
         * The card counted THIRTY calls for the deciding call. Every one is
         * either a metered ledger face (STAT 7 + SIZE 1 + CLOSE 5 + the
         * cleanup REMOVE 1 = the published FOURTEEN) or the catalog reader's
         * own file opens (5) and streamed reads (11) that the walk buys and
         * the ledger bills separately. So the published price plus those two
         * named unmetered classes IS the census - no more, no less. Under
         * the arm that publishes before po_discard's cleanup the removal
         * leaves the price and this comes out BELOW by the removal's own
         * call, which is exactly the underbilling the finding names.       */
        {
            unsigned opens = FFS_calls[FFS_OP_OPEN] - snap_c[FFS_OP_OPEN];
            unsigned reads = FFS_calls[FFS_OP_READ] - snap_c[FFS_OP_READ];

            TEST_ASSERT_EQUAL_UINT_MESSAGE(
                census_b,
                (unsigned)rep_big.driver_ops_last + opens + reads,
                "(b) the refusal's published price plus its reader opens and"
                " streamed reads is not the card's whole census: a leg"
                " (cleanup removal included) stopped being billed");
        }
        po_no_handles_open("(b) the refused act kept a handle standing");
        po_down(&s_po);
    }
}

/* [R2-#8] T-D2's other two faces: the INTENT's flush and close. The record
 * is the ownership token for everything the swap does, so a token the card
 * would not commit - or would not let go of - licenses NOTHING: the act is
 * refused, no rename is even attempted, and no artifact stands behind the
 * refusal. The scratch's flush/close are pinned by their own case; these
 * are the faces §5.3 says must answer APART.                                */
void test_po_a_refused_intent_flush_or_close_renames_nothing(void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    unsigned rn0;
    unsigned face;

    for (face = 0u; face < 2u; ++face) {
        const ffs_op_t op = (face == 0u) ? FFS_OP_SYNC : FFS_OP_CLOSE;
        int rc;

        po_up(&s_po, 0u);
        po_trigger_pose(live);
        po_run_until_ok(&s_po, &s_po_run);
        rn0 = FFS_calls[FFS_OP_RENAME];
        ffs_path_arm(".intent", 0, NULL);
        FFS_fail_at_path[op] = FFS_PATH_FAIL_ALL;
        rc = po_ask(&s_po, &rep_big, NULL);
        ffs_path_arm(NULL, 0, NULL);
        FFS_fail_at_path[op] = -1;
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_CARD, rc,
                                      "a swap ran behind a token the card"
                                      " would not answer for");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)rep_big.completed,
                                       "a refused token face claims it"
                                       " completed");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(rn0, FFS_calls[FFS_OP_RENAME],
                                       "the swap renamed behind a token that"
                                       " was never committed");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_T),
                                      "the act kept its own scratch behind a"
                                      " refusal that retired it");
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, s_po.rot_armed,
                                       "the act kept its licence through a"
                                       " token nobody took");
        if (face == 0u) {
            /* Flush refused, close answered: the slot is gone, and the
             * discard that owns this unit's artifacts puts the half-built
             * record down with them.                                        */
            TEST_ASSERT_EQUAL_INT_MESSAGE(0, po_exists(PO_I),
                                          "the refused token still stands"
                                          " where its slot answered");
        } else {
            /* Close refused: the slot is still live, and vdog_sd refuses a
             * remove beneath an open path BEFORE the driver (the same rule
             * round 12 measured at vdog_sd.c:2033). The record was created
             * and never committed; neither this call nor a same-boot settle
             * can put it down, and it must not be torn at the driver's
             * expense. It goes when the slot does - the boot - and the
             * E-3 retire path that finally clears such a record is pinned
             * by its own cases.                                             */
            /* The refusal is exactly as deep as the unanswered face and no
             * deeper: the CORE took its slot back at the close attempt
             * (vdog_sd.c:1981 - "close has no leniency", which is why the
             * record may not be appended to a second time), while the
             * DRIVER still counts the one enumeration it never answered -
             * and that is precisely why the record stands: an honest card
             * does not delete a file it is still holding open.              */
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, vdog_sd_open_count(seg_sd()),
                                           "the unanswered close kept a core"
                                           " slot - close must have no"
                                           " leniency");
            TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                           vdog_sd_dir_open_count(seg_sd()),
                                           "the refused close kept a listing"
                                           " open");
            TEST_ASSERT_EQUAL_UINT_MESSAGE(1u,
                                           ffs_find(PO_I)->open_count,
                                           "the driver answered a remove it"
                                           " was still counting an open for");
        }
        if (face == 0u) {
            po_no_handles_open("the answered-close refusal kept a handle"
                               " open");
        }
        po_down(&s_po);
    }
}

/* [R2-#8][R3-#6] T-G1's BUSY half, made DETERMINISTIC. Round 2 raced two
 * workers and disclosed "BUSY was seen at all" as a race observation, which
 * left the finding's hole open: mapping latch contention to anything but
 * BUSY still passed, because nothing REQUIRED a BUSY to exist. This pose
 * holds a REAL pass inside the driver at a controlled rendezvous (the
 * fake's stat gate, armed for the worker's own thread and for the journal
 * name only), so while it parks the section latch is PROVABLY taken - and
 * then compact() and compact_settle() from the main thread MUST answer
 * BUSY with not one card ask between them. Under the forbidden mapping
 * (contention answered as pru_refusal()'s STATE face) this reds by
 * construction. Every thread that exists is JOINED before any assertion
 * that can longjmp, and the create return codes are captured, not asserted
 * over a live sibling.                                                      */
typedef struct {
    vdog_pruner_t *p;
    unsigned busy;
    unsigned illegal;
    unsigned done;
    unsigned ran;
    int rc;
    vdog_prune_old_report_t rep;
} po_race_t;

static void *po_compact_worker(void *arg)
{
    po_race_t *r = (po_race_t *)arg;
    vdog_prune_old_report_t rep;
    unsigned i;

    for (i = 0u; i < 400u; ++i) {
        const int rc = vdog_pruner_compact(r->p, &rep);

        if (rc == VDOG_ERR_PRUNER_BUSY) {
            (void)__atomic_add_fetch(&r->busy, 1u, __ATOMIC_RELAXED);
        } else if (rc == VDOG_OK) {
            if (rep.completed != 0u) {
                (void)__atomic_add_fetch(&r->done, 1u, __ATOMIC_RELAXED);
            }
        } else if (rc != VDOG_ERR_PRUNER_BUDGET &&
                   rc != VDOG_ERR_PRUNER_STATE &&
                   rc != VDOG_ERR_PRUNER_CARD) {
            (void)__atomic_add_fetch(&r->illegal, 1u, __ATOMIC_RELAXED);
        }
    }
    return NULL;
}

/* The gate filter: WHOSE stat may park. Only the armed worker - the same
 * thread that published its own identity here, so the filter never races
 * its own subject. Without it the main thread's probes would consume the
 * one-shot park and spin on a gate nobody else can open.                   */
static volatile unsigned s_po_gate_on;
static pthread_t s_po_worker_tid;

static unsigned po_gate_is_target(void)
{
    return (s_po_gate_on != 0u &&
            pthread_equal(pthread_self(), s_po_worker_tid)) ? 1u : 0u;
}

static void *po_gated_worker(void *arg)
{
    po_race_t *r = (po_race_t *)arg;

    s_po_worker_tid = pthread_self();
    r->rc = vdog_pruner_compact(r->p, &r->rep);
    (void)__atomic_add_fetch(&r->ran, 1u, __ATOMIC_RELEASE);
    return NULL;
}

static unsigned po_census_total(void)
{
    unsigned total = 0u;
    unsigned i;

    for (i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
        total += FFS_calls[i];
    }
    return total;
}

void test_po_a_pass_inside_the_latch_busy_and_a_bad_argument_are_two_answers(
    void)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    unsigned spin;
    int rc;

    po_up(&s_po, 2u);
    /* A pruner the module never published is refused before its magic is
     * read [R7-#3]: argument and busy are different questions.               */
    {
        static vdog_pruner_t stranger;

        memset(&stranger, 0, sizeof(stranger));
        TEST_ASSERT_EQUAL_INT_MESSAGE(
            VDOG_ERR_INVALID_ARG, vdog_pruner_compact(&stranger, &rep_big),
            "a pruner the module never published is an ARGUMENT error, not a"
            " busy one");
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                              vdog_pruner_compact_settle(&stranger, &rep_big));
    }

    /* (a) [R3-#6] the deterministic contention. The gate parks the worker's
     * stat INSIDE the taken section (every pre-latch gate of this door is
     * zero-driver-calls by §4.5), so FFS_stat_gate_hit alone proves the
     * latch is held. Nothing asserts until the join.                        */
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run);
    {
        po_race_t gw;
        pthread_t tg;
        unsigned parked = 0u;
        unsigned traffic_a = 999u;
        unsigned traffic_b = 999u;
        unsigned traffic_rs = 999u;
        unsigned c0, c1;
        uint8_t rs_phase = 0xEEu;
        uint8_t rs_why = 0xDDu;
        int rc_a = 0;
        int rc_b = 0;
        int rc_rs = 0;
        int rc_create;

        memset(&gw, 0, sizeof(gw));
        gw.p = &s_po;
        FFS_stat_gate_is_target = po_gate_is_target;
        FFS_stat_gate_substr = PO_J; /* freeze it AT the journal's stat      */
        FFS_stat_gate_seen = 0u;
        FFS_stat_gate_skip = 0u;
        FFS_stat_gate_hit = 0u;
        __atomic_store_n(&FFS_stat_gate_arm, 1u, __ATOMIC_RELEASE);
        s_po_gate_on = 1u;
        rc_create = pthread_create(&tg, NULL, po_gated_worker, &gw);
        for (spin = 0u; spin < 4000000u; ++spin) {
            if (__atomic_load_n(&FFS_stat_gate_hit, __ATOMIC_ACQUIRE) != 0u) {
                parked = 1u;
                break;
            }
            (void)sched_yield(); /* bounded, quantum-respecting: never a
                                  * clock waited on for a verdict [WP-2]    */
        }
        c0 = po_census_total();
        rc_a = vdog_pruner_compact(&s_po, &rep_big);
        c1 = po_census_total();
        traffic_a = c1 - c0;
        c0 = po_census_total();
        rc_b = vdog_pruner_compact_settle(&s_po, &rep_big);
        c1 = po_census_total();
        traffic_b = c1 - c0;
        /* [R4-#2] the read family's door beside the SAME parked pass: it
         * shares the latch with the two above, and its BUSY face belongs to
         * pru_read_enter()/pru_read_refusal(). Sentinels ride in: a refusal
         * writes no out-params. Asserted only after the join.               */
        c0 = po_census_total();
        rc_rs = vdog_pruner_rotation_state(&s_po, &rs_phase, &rs_why);
        c1 = po_census_total();
        traffic_rs = c1 - c0;
        __atomic_store_n(&FFS_stat_gate_arm, 0u, __ATOMIC_RELEASE);
        if (rc_create == 0) {
            pthread_join(tg, NULL);
        }
        s_po_gate_on = 0u;
        FFS_stat_gate_is_target = NULL;
        FFS_stat_gate_substr = NULL;
        FFS_stat_gate_hit = 0u;
        FFS_stat_gate_seen = 0u;

        TEST_ASSERT_EQUAL_INT(0, rc_create);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, parked,
                                       "the pass never reached the driver:"
                                       " the rendezvous is unproven, and a"
                                       " BUSY after this line would be a"
                                       " race again");
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUSY, rc_a,
                                      "compact() beside a pass PROVABLY"
                                      " inside the driver did not answer"
                                      " BUSY: the contention mapping has"
                                      " left pru_refusal()'s BUSY face");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, traffic_a,
                                       "the BUSY compact() still asked the"
                                       " card: a contended door carries zero"
                                       " driver traffic");
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUSY, rc_b,
                                      "compact_settle() beside a pass inside"
                                      " the driver did not answer BUSY");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, traffic_b,
                                       "the BUSY settle still asked the"
                                       " card");
        /* [R4-#2] rotation_state() is the third door over the same latch.
         * Its refusal comes from pru_read_enter() through
         * pru_read_refusal()'s BUSY face; a door that skipped the check
         * would read rot_phase/rot_why MID-PASS (a torn verdict about an
         * act between phases) and never name the contention.                */
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_PRUNER_BUSY, rc_rs,
                                      "rotation_state() beside a pass"
                                      " PROVABLY inside the driver did not"
                                      " answer BUSY: the read family left"
                                      " pru_read_refusal()'s BUSY face");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, traffic_rs,
                                       "the BUSY rotation_state still asked"
                                       " the card: a contended read door"
                                       " carries zero driver traffic");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0xEEu, (unsigned)rs_phase,
                                       "the refused rotation_state wrote its"
                                       " phase out-param: a BUSY answer"
                                       " claims no state");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0xDDu, (unsigned)rs_why,
                                       "the refused rotation_state wrote its"
                                       " why out-param: a BUSY answer names"
                                       " no reason");
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, gw.ran,
                                       "the gated worker never came back");
        TEST_ASSERT_TRUE_MESSAGE(gw.rc == VDOG_ERR_PRUNER_BUDGET ||
                                 gw.rc == VDOG_OK,
                                 "the worker's own call answered something"
                                 " outside the door's legal set");
        /* The rotation the gate delayed still lands: the park bought no
         * rebuild, the swap is still exactly two renames.                    */
        TEST_ASSERT_EQUAL_INT(VDOG_OK, po_ask(&s_po, &rep_big, NULL));
        TEST_ASSERT_EQUAL_UINT8(1u, rep_big.completed);
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
        po_no_handles_open("the gated contention kept a handle open");
    }
    po_down(&s_po);

    /* (b) [R2-#8] the race half stays: legality of the whole answer set
     * under real contention, and the hard witness that the latch was a
     * TAKE - every completion bought EXACTLY its own two renames.           */
    po_up(&s_po, 2u);
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run);
    {
        po_race_t ra, rb;
        unsigned rn0, rn1, done_total, drain;
        pthread_t ta, tb;
        int rc_ca, rc_cb;

        rn0 = FFS_calls[FFS_OP_RENAME];
        memset(&ra, 0, sizeof(ra));
        memset(&rb, 0, sizeof(rb));
        ra.p = rb.p = &s_po;
        rc_ca = pthread_create(&ta, NULL, po_compact_worker, &ra);
        rc_cb = pthread_create(&tb, NULL, po_compact_worker, &rb);
        if (rc_ca == 0) {
            pthread_join(ta, NULL);
        }
        if (rc_cb == 0) {
            pthread_join(tb, NULL);
        }
        /* NOW the asserts: every thread that exists has been joined.        */
        TEST_ASSERT_EQUAL_INT(0, rc_ca);
        TEST_ASSERT_EQUAL_INT(0, rc_cb);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u,
                                       __atomic_load_n(&ra.illegal,
                                                       __ATOMIC_ACQUIRE) +
                                       __atomic_load_n(&rb.illegal,
                                                       __ATOMIC_ACQUIRE),
                                       "the contended door produced an answer"
                                       " no compaction door is allowed to"
                                       " give");
        /* Drain anything a worker parked, from the main thread.              */
        for (drain = 0u; drain < 64u; ++drain) {
            rc = vdog_pruner_compact(&s_po, &rep_big);
            if (rc == VDOG_OK && rep_big.completed != 0u) {
                break;
            }
            if (rc != VDOG_ERR_PRUNER_BUDGET) {
                break;
            }
        }
        rn1 = FFS_calls[FFS_OP_RENAME];
        done_total = __atomic_load_n(&ra.done, __ATOMIC_ACQUIRE) +
                     __atomic_load_n(&rb.done, __ATOMIC_ACQUIRE) +
                     ((rc == VDOG_OK && rep_big.completed != 0u) ? 1u : 0u);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(2u * done_total, rn1 - rn0,
                                       "a completion did not buy exactly its"
                                       " own two renames: two acts stood"
                                       " inside the pruner together");
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_T));
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_O));
        TEST_ASSERT_EQUAL_INT(0, po_exists(PO_I));
        po_no_handles_open("the contended door kept a handle open");
    }
    po_down(&s_po);
}


/* ============ [R2-#8] §9.2 T-E1..T-E13: each crash row BOOTS =============
 * The plan pins the thirteen crash rows of §6 to a cold boot through the
 * order §5.6 fixes: init(), compact_settle(), vdog_salvage_boot(),
 * run() + eval(). The settle-side judgements of these rows have been pinned
 * since round 1 by the cases above; what was missing - and what round 2
 * named - was the BOOT: after the settle answers, 1.7's probe must answer
 * the POST-state card (never rebuilding a ledger this unit owns, never
 * naming a catalog.damaged-* over residue that is ours to reconcile), and
 * the boot must then CONTINUE: the shipped pass runs to EOF and eval
 * answers. One thin case per row, one shared boot, so a row cannot be
 * remembered into passing by a pose that drifted from the table.           */

typedef struct {
    int set_rc;               /* the settle's terminal answer               */
    int set_why;              /* terminal why, or -1 to leave it unjudged   */
    uint8_t after_j;          /* which artifacts STAND when the settle is   */
    uint8_t after_o;          /*   done - the §6 table's Accepted outcome   */
    uint8_t after_t;
    uint8_t after_i;
    uint8_t touches;          /* the row must remove/rename NOTHING         */
    int rebuilt;              /* what the boot's probe answers afterwards   */
} po_e_row_t;

/* The row's card state, posed exactly as §6's "The card holds" column
 * spells it, on a card po_up() has already taken through init() and its
 * clean-card settle. Rows 1..11 are E-1..E-11, 12 is E-6a, 13 is E-6b.    */
static void po_e_pose(unsigned n)
{
    char keep[4096];
    long jlen;
    long olen;

    switch (n) {
    case 1u: /* E-1: J only (died before S1, or a clean refusal)            */
        po_seed_journal(PO_J, 6u, 5ull);
        break;
    case 2u: /* E-2: J + T                                                   */
        po_seed_journal(PO_J, 6u, 5ull);
        po_seed_journal(PO_T, 2u, 900ull);
        break;
    case 3u: /* E-3: J + T + a valid I that names J as the pre-state file   */
        po_seed_journal(PO_J, 4u, 300ull);
        po_seed_journal(PO_T, 2u, 900ull);
        po_token_of(PO_I, PO_J, 4u, 300ull, PO_T, 2u, 0);
        break;
    case 4u: /* E-4: J + O + T + I - the FAT duplication no S1..S9 produced */
        po_seed_journal(PO_J, 6u, 5ull);
        po_seed_journal(PO_O, 9u, 1ull);
        po_seed_journal(PO_T, 2u, 900ull);
        po_token_of(PO_I, PO_O, 9u, 1ull, PO_J, 6u, 0);
        break;
    case 5u: /* E-5: the swap landed, the unlink never did (J new + O + I)  */
        po_seed_journal(PO_J, 6u, 5ull);
        po_seed_journal(PO_O, 9u, 1ull);
        po_token_of(PO_I, PO_O, 9u, 1ull, PO_J, 6u, 0);
        break;
    case 6u: /* E-6: J absent, the ledger waits at .old, the scratch        *
              * already gone - the verify-at-.old row                        */
        po_seed_journal(PO_O, 7u, 2ull);
        po_token_of(PO_I, PO_O, 7u, 2ull, NULL, 0u, 0);
        break;
    case 12u: /* E-6a: the same four-tuple WITH the scratch still there     */
        po_seed_journal(PO_O, 7u, 2ull);
        po_write(PO_T, "{\"op\":\"reserve\",\"capture_order\":99}\n");
        po_token_of(PO_I, PO_O, 7u, 2ull, NULL, 0u, 0);
        break;
    case 13u: { /* E-6b: and the archive FAILS that verification            */
        char lid[VDOG_SEG_ID_CHARS + 1u];

        po_seed_journal(PO_O, 7u, 2ull);
        olen = po_bytes(PO_O, keep, sizeof(keep));
        TEST_ASSERT_TRUE(olen > 0);
        po_write(PO_T, "{\"op\":\"reserve\",\"capture_order\":99}\n");
        po_id(lid, 6u);
        po_token(PO_I, (uint64_t)olen + 7ull, 7ull, (uint64_t)olen, 7ull,
                 lid, 8ull, 0);
        break;
    }
    case 7u: { /* E-7: J + O + I whose CRC does not seal its own bytes      */
        po_seed_journal(PO_J, 6u, 5ull);
        po_seed_journal(PO_O, 9u, 1ull);
        po_write(PO_T, "{\"op\":\"clip\"}\n");
        jlen = po_bytes(PO_J, keep, sizeof(keep));
        TEST_ASSERT_TRUE(jlen > 0);
        po_token(PO_I, 6000ull, 9ull, (uint64_t)jlen, 6ull,
                 PO_TOK_5, 10ull, 1);
        break;
    }
    case 8u: { /* E-8: J + T + I sealed in a version this build cannot read */
        po_seed_journal(PO_J, 6u, 5ull);
        po_seed_journal(PO_O, 9u, 1ull);
        po_write(PO_T, "{\"op\":\"clip\"}\n{\"op\":\"clip\"}\n");
        jlen = po_bytes(PO_J, keep, sizeof(keep));
        TEST_ASSERT_TRUE(jlen > 0);
        po_token_v(PO_I, 9000ull, 9ull, (uint64_t)jlen, 6ull,
                   PO_TOK_5, 10ull, 2u);
        break;
    }
    case 9u: /* E-9: nothing but the token, claiming a swap no file proves  */
        po_token(PO_I, 4096ull, 4u, 1024ull, 3u, PO_TOK_5, 7ull, 0);
        break;
    case 10u: /* E-10: the settle's OWN stat is refused by the card         */
        po_seed_journal(PO_J, 6u, 5ull);
        po_seed_journal(PO_O, 9u, 1ull);
        po_token_of(PO_I, PO_O, 9u, 1ull, PO_J, 6u, 0);
        FFS_fail_at[FFS_OP_STAT] = (int)FFS_calls[FFS_OP_STAT] + 1;
        FFS_fail_rc[FFS_OP_STAT] = VDOG_ERR_DRIVER;
        break;
    case 11u: /* E-11: the swap completed and S8's unlink was refused - the *
               * card cannot tell this from E-5 and the settle believes only *
               * the card (§5.2), so the same act is owed                    */
        po_seed_journal(PO_J, 6u, 5ull);
        po_seed_journal(PO_O, 9u, 1ull);
        po_token_of(PO_I, PO_O, 9u, 1ull, PO_J, 6u, 0);
        break;
    default:
        TEST_FAIL_MESSAGE("no such crash row");
        break;
    }
}

static void po_e_boot(unsigned n, const po_e_row_t *w, const char *tag)
{
    char live[VDOG_SEG_ID_CHARS + 1u];
    char dbg[96];
    unsigned rn0, rm0;
    unsigned boots;
    int rc;

    snprintf(dbg, sizeof(dbg), "%s: a crash row failed its boot", tag);
    po_up(&s_po, 0u);                /* init() is §5.6's first door          */
    po_e_pose(n);
    rn0 = FFS_calls[FFS_OP_RENAME];
    rm0 = FFS_calls[FFS_OP_REMOVE];

    /* ---- compact_settle(), the boot's FIRST ask about our residue ------- */
    for (boots = 0u; boots < 64u; ++boots) {
        const uint64_t off0 = s_po.rot_scan_off;

        rc = vdog_pruner_compact_settle(&s_po, &rep_big);
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            break;
        }
        TEST_ASSERT_TRUE_MESSAGE(s_po.rot_scan_off != off0,
                                 "a paused settle parked no cursor: the boot"
                                 " would read the same bytes forever");
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(w->set_rc, rc, dbg);
    if (w->set_why >= 0) {
        TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)w->set_why,
                                       (unsigned)rep_big.why, dbg);
    }
    if (w->touches != 0u) {
        TEST_ASSERT_EQUAL_UINT_MESSAGE(rn0, FFS_calls[FFS_OP_RENAME], dbg);
        TEST_ASSERT_EQUAL_UINT_MESSAGE(rm0, FFS_calls[FFS_OP_REMOVE], dbg);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)w->after_j, po_exists(PO_J), dbg);
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)w->after_o, po_exists(PO_O), dbg);
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)w->after_t, po_exists(PO_T), dbg);
    TEST_ASSERT_EQUAL_INT_MESSAGE((int)w->after_i, po_exists(PO_I), dbg);
    if (n == 10u) { /* the refused stat belonged to the settle's question    */
        FFS_fail_at[FFS_OP_STAT] = 0;
        FFS_fail_rc[FFS_OP_STAT] = 0;
    }
    po_no_handles_open("the settle ended a call with a handle open");

    /* ---- vdog_salvage_boot(), the SECOND door: it must answer the         *
     * POST-state card, and a ledger this unit owns must never reach the     *
     * rebuild path.                                                         */
    po_boot_salvage(w->rebuilt);
    if (w->rebuilt == 0) {
        TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, po_damaged_ledgers(), dbg);
    }

    /* ---- run() + eval(): the boot CONTINUES. A published live clip and    *
     * the shipped pass to EOF: the crash row is reconciled history, not a   *
     * wedge. The residue rows' standing artifacts are §6's owed outcome     *
     * and were pinned above; from the probe on 1.7 owns the card, so this   *
     * leg pins that the boot still runs its pass and answers eval.          */
    po_trigger_pose(live);
    po_run_until_ok(&s_po, &s_po_run);
    {
        vdog_pruner_status_t st;

        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_eval(&s_po, &st));
    }
    po_no_handles_open("the boot left a handle open");
    po_down(&s_po);
}

#define PO_E_NONE (-1)

void test_po_e1_card_state_boots_cold_through_the_pinned_order(void)
{
    static const po_e_row_t w = { VDOG_OK, PO_E_NONE, 1u, 0u, 0u, 0u, 1u, 0 };
    po_e_boot(1u, &w, "E-1");
}

void test_po_e2_card_state_boots_cold_through_the_pinned_order(void)
{
    static const po_e_row_t w = { VDOG_OK, PO_E_NONE, 1u, 0u, 0u, 0u, 0u, 0 };
    po_e_boot(2u, &w, "E-2");
}

void test_po_e3_card_state_boots_cold_through_the_pinned_order(void)
{
    static const po_e_row_t w = { VDOG_OK, PO_E_NONE, 1u, 0u, 0u, 0u, 0u, 0 };
    po_e_boot(3u, &w, "E-3");
}

void test_po_e4_card_state_boots_cold_through_the_pinned_order(void)
{
    static const po_e_row_t w = { VDOG_OK, PO_E_NONE, 1u, 0u, 0u, 0u, 0u, 0 };
    po_e_boot(4u, &w, "E-4");
}

void test_po_e5_card_state_boots_cold_through_the_pinned_order(void)
{
    static const po_e_row_t w = { VDOG_OK, PO_E_NONE, 1u, 0u, 0u, 0u, 0u, 0 };
    po_e_boot(5u, &w, "E-5");
}

void test_po_e6_card_state_boots_cold_through_the_pinned_order(void)
{
    /* the verified archive is PROMOTED by rename and the token is then
     * retired - both censuses legitimately move here, and the promote's own
     * byte-travel and zero-credit pins live in the round-1 case.            */
    static const po_e_row_t w = { VDOG_OK, PO_E_NONE, 1u, 0u, 0u, 0u, 0u, 0 };
    po_e_boot(6u, &w, "E-6");
}

void test_po_e6a_card_state_boots_cold_through_the_pinned_order(void)
{
    static const po_e_row_t w = { VDOG_OK, PO_E_NONE, 1u, 0u, 0u, 0u, 0u, 0 };
    po_e_boot(12u, &w, "E-6a");
}

void test_po_e6b_card_state_boots_cold_through_the_pinned_order(void)
{
    /* an unverified archive licenses NOTHING: the four-tuple stands and
     * the probe owns the card from there.                                   */
    static const po_e_row_t w = { VDOG_ERR_PRUNER_STATE,
                                  (int)VDOG_PRUNE_OLD_WHY_RESIDUE,
                                  0u, 1u, 1u, 1u, 1u, 1 };
    po_e_boot(13u, &w, "E-6b");
}

void test_po_e7_card_state_boots_cold_through_the_pinned_order(void)
{
    static const po_e_row_t w = { VDOG_ERR_PRUNER_STATE,
                                  (int)VDOG_PRUNE_OLD_WHY_RESIDUE,
                                  1u, 1u, 1u, 1u, 1u, 1 };
    po_e_boot(7u, &w, "E-7");
}

void test_po_e8_card_state_boots_cold_through_the_pinned_order(void)
{
    /* our own scratch goes (it is ours); the unreadable licence and the
     * archive it cannot vouch for stand - and a standing .old is EXACTLY
     * what 1.7's probe is a rebuild trigger for: the settle could not
     * read the licence, so from here the card is the probe's to judge.     */
    static const po_e_row_t w = { VDOG_ERR_PRUNER_STATE,
                                  (int)VDOG_PRUNE_OLD_WHY_RESIDUE,
                                  1u, 1u, 0u, 1u, 0u, 1 };
    po_e_boot(8u, &w, "E-8");
}

void test_po_e9_card_state_boots_cold_through_the_pinned_order(void)
{
    /* a token claiming a swap no file proves is THIS unit's problem, not
     * the card's: there is no journal, none of OUR residue, and the probe
     * (whose list never names .intent) answers the card CLEAN. The boot's
     * next publication puts a ledger back.                                  */
    static const po_e_row_t w = { VDOG_ERR_PRUNER_STATE,
                                  (int)VDOG_PRUNE_OLD_WHY_RESIDUE,
                                  0u, 0u, 0u, 1u, 1u, 0 };
    po_e_boot(9u, &w, "E-9");
}

void test_po_e10_card_state_boots_cold_through_the_pinned_order(void)
{
    /* the settle could not SEE, so it decided nothing - and the boot's
     * probe, whose own eyes are unimpaired, takes the card from there.     */
    static const po_e_row_t w = { VDOG_ERR_PRUNER_CARD,
                                  (int)VDOG_PRUNE_OLD_WHY_CARD_FAULT,
                                  1u, 1u, 0u, 1u, 1u, 1 };
    po_e_boot(10u, &w, "E-10");
}

void test_po_e11_card_state_boots_cold_through_the_pinned_order(void)
{
    static const po_e_row_t w = { VDOG_OK, PO_E_NONE, 1u, 0u, 0u, 0u, 0u, 0 };
    po_e_boot(11u, &w, "E-11");
}

#endif /* !ESP_PLATFORM */