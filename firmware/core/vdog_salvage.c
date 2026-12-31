/* vdog portable core — Stage 1.7 boot salvage implementation.
 * See vdog_salvage.h for the contract; docs/plans/1.7-assignment.md v2
 * §3-§6 for the rulings (B1-B4, H1-H3, M1-M3, L1, Q1-Q10) and the Round-2
 * findings R1-1..R1-13 this file exists to satisfy.
 *
 * O(1) RAM by construction: every media byte is verified THROUGH a
 * 512-byte window (never buffered), the two files of a clip are walked
 * INTERLEAVED (index line i declares exactly the next payload slice, so
 * both handles stream forward in lockstep — no seeks, no frame tables),
 * and the MJPEG grammar machine is a streaming automaton that mirrors the
 * frozen validator's marker-chain walk byte for byte (tools/contracts/
 * jpeg.py::first_image_end_offset + sof_dimensions).
 *
 * Bounded scratch [H1-1]: the bulky records (active record, manifest facts,
 * the record being emitted) exist exactly ONCE, and a candidate remembers
 * only what the walk PROVED (two digests, two order claims, the proven
 * duration, and which frozen spelling carried the bytes). A later phase
 * re-reads from the card what it needs — a row, a manifest, an active
 * record — so no per-candidate copy of a 1.8 KB artifact can ever be
 * needed, and the embedded image pays for nothing it does not use.        */

#include <stdio.h>
#include "vdog_salvage.h"


#include <string.h>

#include "vdog_finalizer.h"
#include "vdog_hash.h"
#include "vdog_segment.h"

/* A card state the pass cannot honestly act on (a name worn by a directory,
 * an unbounded listing, a record that contradicts itself): the pass refuses
 * rather than guessing, and the caller keeps its old journal.              */
#define SAL_ERR_STATE VDOG_ERR_SALVAGE_NO_PREFIX

#ifndef VDOG_ERR_BUFFER_TOO_SMALL
#define VDOG_ERR_BUFFER_TOO_SMALL (-2) /* vdog_core.h's frozen -2            */
#endif

#define SAL_WIN 512u /* the verification window (== FIN_CHUNK)            */
#define SAL_LIST_MAX 12u /* file names remembered per candidate dir       */
#define SAL_TOMB_BATCH 12u /* tombstones replayed per bounded round       */
#define SAL_TOMB_ROUNDS_MAX 16u
#define SAL_BUILD_PER_PASS 16u /* selection width per rebuild pass [B2]    */
#define SAL_RECONCILE_MAX 3u /* rebuild attempts per pass (crash-retry)    */

/* [R13-2] The torn-tail VERDICT (vdog_catalog_journal_tail_ok) is one open,
 * one size, one one-byte read and one close: four metadata calls, billed at
 * one unit each like every other metadata call in this file (1172, 3448,
 * 6269). It is deliberately NOT the walk. An unterminated answer adds
 * sal_charge_journal's price - the ledger's REAL bytes plus one 512-byte
 * window - on top of this, and THAT is the charge a backward scan used to
 * escape: the Reviewer read 32,833 bytes with 11,299 units left and the
 * boot still said VDOG_OK. Billing the VERDICT at a whole window as well was
 * tried first and is wrong: it made a four-call probe cost more than the row
 * it protects. MEASURED, that billing reddened four shipped convergence pins
 * at once - test_sal_r3_equal_grants_finish,
 * test_sal_r4_resumed_hop_reads_nothing,
 * test_sal_r5_frame_larger_than_grant_advances (the [R5-3] 700-byte ladder)
 * and test_sal_r7_selection_pause_advances_and_tmp_is_durable (the [R7-2]
 * equal-grant sweep). Four units is what the probe is, and all four stay
 * green.                                                                    */
#define SAL_TAIL_PROBE_COST 4ull
#define SAL_DEFAULT_CANDIDATES 16u

/* The resumable phases [R1-5] (private numbering, mirrored in the session). */
#define SAL_PH_TOMBSTONES 0u
#define SAL_PH_ENUMERATE 1u
#define SAL_PH_RECONCILE 2u
#define SAL_PH_ACT 3u
#define SAL_PH_FINISH 4u

/* ---------------------------------------------------------------------- */
/* Small pure helpers                                                      */

static int sal_ieq(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        char ca = *a;
        char cb = *b;

        if (ca >= 'A' && ca <= 'Z') {
            ca = (char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return 0;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}




/* ---- pass context ------------------------------------------------------ */

typedef struct {
    char name[VDOG_SD_NAME_MAX];
    uint8_t is_dir;
} sal_ent_t;

typedef struct {
    vdog_sd_t *sd;
    vdog_catalog_t *cat;
    const vdog_salvage_cfg_t *cfg;
    vdog_salvage_report_t *rep;
    vdog_salvage_t *sal;
    uint64_t budget_left;
    uint8_t budget_starved; /* [R9-5c] a dir_read burst outran the grant:
                             * the pass may NOT claim convergence         */
    uint64_t journal_bytes; /* the journal's size, charged per scan [R1-12]  */
    uint8_t jsize_valid; /* [R9-6] journal_bytes is TRUSTWORTHY: set when
                          * something stats the journal, cleared by EVERY
                          * journal mutation (append, health-heal, swap)
                          * so the next scan pays the REAL bytes           */
    uint64_t durable_order; /* highest order the journal already names       */
    uint8_t have_durable;   /* durable_order has been read from the journal  */
    uint8_t have_durable_value; /* [R2-3] durable_order is a REAL claim     */
    uint8_t torn_charged;   /* [R12-3] THIS call has already paid for the
                             * append's backward torn-tail scan; the heal
                             * terminates the tail, so it is not bought twice */
    uint32_t rebuilt_rows;  /* [R5-2] rows the rebuild wrote THIS call   */
    /* [R7-7] the row census MOVED to the instance (census_valid,
     * census_overflow, census_n): a resumed invocation reuses the cached
     * table instead of rescanning the whole journal per window, and it
     * is zeroed at init and by every journal mutation, never stale.     */
    uint8_t dry_run;
} sal_t;

/* The [R1-4] watermark: the greatest capture_order ANY durable claim on the
 * card names. It is folded over the journal AND every archive the rotation
 * can hold AND a leftover .old / .tmp AND the per-clip records AND the
 * tombstones — losing any ONE of those files must never let the writer
 * reuse an order that a surviving manifest already names. */
typedef struct {
    uint64_t max_order;
    uint8_t  have;
} sal_wm_t;

static int sal_cfg_ok(const vdog_salvage_cfg_t *cfg);
static int sal_join(char *out, size_t n, const char *dir, const char *name);
static int sal_concat(char *out, size_t n, const char *a, const char *b);
static int sal_root_rel(sal_t *S, const char *rel, char *out, size_t n);
static int sal_tomb_path(sal_t *S, const char *clip_id, char *out, size_t n);
static int sal_clip_dir(sal_t *S, const char *clip_id, char *out, size_t n);
static int sal_act_quarantine(sal_t *S, const char *clip_id, const char *why,
                              const uint64_t *order,
                              vdog_salvage_candidate_t *c, int err,
                              sal_wm_t *wm);
static int sal_hold_order(sal_t *S, sal_wm_t *wm, uint64_t order);
static void sal_rb_fold_reset(sal_t *S); /* [R16-1] defined with the rebuild */
static void sal_rb_fold_page_forget(sal_t *S); /* [R17-2] its cached page  */
static void sal_rb_discard(sal_t *S); /* [R17-1] ONE .tmp discard face      */
static void sal_advance_cursor(vdog_catalog_t *cat, uint64_t top,
                               uint8_t have); /* [R17-3] allocator never
                                              * walks backward           */

/* ---- card helpers (every one tolerates the idempotent answer) ---------- */

static int sal_stat(vdog_sd_t *sd, const char *path, uint8_t *exists,
                    uint8_t *is_dir, uint64_t *size)
{
    vdog_sd_stat_t st;
    int rc;

    memset(&st, 0, sizeof(st));
    rc = vdog_sd_stat(sd, path, &st);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        st.exists = 0u;
        st.is_dir = 0u;
        st.size = 0ull;
        rc = VDOG_OK;
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists != NULL) {
        *exists = st.exists;
    }
    if (is_dir != NULL) {
        *is_dir = st.is_dir;
    }
    if (size != NULL) {
        *size = st.size;
    }
    return VDOG_OK;
}

static int sal_mkdir_ok(vdog_sd_t *sd, const char *path)
{
    const int rc = vdog_sd_mkdir(sd, path);

    return (rc == VDOG_OK || rc == VDOG_ERR_SD_EXISTS) ? VDOG_OK : rc;
}

static int sal_remove_ok(vdog_sd_t *sd, const char *path)
{
    const int rc = vdog_sd_remove(sd, path);

    return (rc == VDOG_OK || rc == VDOG_ERR_SD_NOT_FOUND) ? VDOG_OK : rc;
}

/* List one directory. The enumeration CLOSES before any mutation returns
 * (the sd open-dir ledger otherwise refuses rename/remove under it, [B4-3]).
 * Names beyond cap are COUNTED, never remembered: `total_out` is what the
 * caller compares against cap to know the answer was complete. A driver
 * that cannot answer truthfully (VDOG_ERR_DRIVER: the sd core's own
 * VDOG_SD_DIR_SCAN_TOTAL cap) propagates — the pass fails CLOSED [Q8].    */
/* [R6-7] ONE public dir_read is reserved from the grant BEFORE the driver
 * call (1 public call + SAL_RAW_RESERVE raw entries the sd core may burn
 * filtering names inside it), the unused reserve is refunded, and a filter
 * run longer than the reserve is charged to zero and stops the pass: a
 * filtered run can never overrun the grant within one call. The EOF call
 * pays through this same gate.                                             */
#define SAL_RAW_RESERVE 16u
#define SAL_PARK_PG 0u /* [R9-4] registry slots: sweep page cursor and    */
#define SAL_PARK_RP 1u /* the selection listing (see sal_park_release)    */
#define SAL_PARK_LOCAL 2u /* [R6-#4] the ONE local-listing cell: a census  */
#define SAL_PARK_N 3u     /* handle the card refused to take down          */
static int sal_bill_dir_read(sal_t *S, vdog_sd_dir_t *d,
                             vdog_sd_dirent_t *de, uint8_t *found)
{
    vdog_sd_stats_t st0, st1;
    const uint64_t allowance = 1ull + SAL_RAW_RESERVE;
    uint64_t billed, extra;
    int rc;

    /* [R9-5]/[R11-3] ONE public dir_read is a SEQUENCE of prepaid, BOUNDED
     * driver excursions. Each slice prepays `allowance` (1 unit for the call
     * itself plus SAL_RAW_RESERVE raw entries the sd core may consume
     * filtering inside it), asks the core to examine AT MOST that many raw
     * entries, and settles: raw entries it examined are kept spent, the
     * unused part is refunded so equal grants advance forward instead of
     * livelocking, and the EOF slice always pays its own unit.
     *
     * WHY A SLICE, AND WHY A LOOP. R9-5 billed the burst only AFTER the
     * driver had run, so a 540-unit grant could still buy 702 raw reads: a
     * bound noticed after the fact is not a bound [R11-3]. Bounding the
     * public call at ONE slice instead made a bound look like a budget
     * pause - the first cut reported BUDGET on a bound, and a phase then
     * restarted its whole listing on every resume and paused again at the
     * same place, so with a burst at the END of the directory the pass never
     * advanced at ANY grant (measured: BUDGET through 2^33 units). A bound
     * is a BILL, not a verdict: repeat on a fresh prepayment, and stop only
     * when the GRANT itself is gone. Raw work then never outruns what was
     * prepaid for it, which is the whole claim.                            */
    rc = VDOG_OK;
    for (;;) {
        uint8_t capped = 0u;

        if (S->budget_left < allowance) {
            return VDOG_ERR_SALVAGE_BUDGET; /* the GRANT is what ran out   */
        }
        S->budget_left -= allowance; /* PAID before the driver runs        */
        memset(de, 0, sizeof(*de));
        (void)vdog_sd_stats(S->sd, &st0);
        rc = vdog_sd_dir_read_bounded(S->sd, d, de, found,
                                      (uint32_t)allowance, &capped);
        (void)vdog_sd_stats(S->sd, &st1);
        if (st1.dir_entries > st0.dir_entries) {
            extra = st1.dir_entries - st0.dir_entries;
        } else {
            extra = 0ull; /* stats never go backwards; defend the subtraction */
        }
        /* [R9-5] A slice that delivered an entry paid for the raw scan it
         * did; a slice that answered EOF examines no entry, so it pays its
         * own unit ALWAYS - otherwise the call that ends a long filtered
         * run gets its final driver read for free.                        */
        billed = extra + ((capped == 0u && *found == 0u) ? 1ull : 0ull);
        if (billed == 0ull) {
            billed = 1ull; /* never a free public call [R9-5]              */
        }
        if (billed > allowance) {
            /* Belt: the bound above makes it unreachable today, but a
             * bound is worth two sentinels - and if SAL_RAW_RESERVE is ever
             * raised past the core's per-call bound, an unbilled burst must
             * still be charged, never silently under-billed.              */
            uint64_t charge = billed - allowance;

            if (charge > S->budget_left) {
                /* [R9-5c] The grant could not honestly pay this work:
                 * remember it, so the pass cannot CLAIM convergence on
                 * scanning it never bought.                               */
                S->budget_left = 0u;
                S->budget_starved = 1u;
            } else {
                S->budget_left -= charge;
            }
        } else {
            S->budget_left += allowance - billed; /* refund the unused part */
        }
        if (rc != VDOG_OK || capped == 0u) {
            break; /* delivered, EOF, or a bounded driver answer            */
        }
    }
    return rc;
}

/* [R6-7] Retire the sweep's open dir cursor: ANY directory mutation (or
 * phase reset) invalidates the position it holds.                        */
static void sal_park_clear_exact(unsigned slot, const vdog_salvage_t *owner,
                                vdog_sd_t *sd, const vdog_sd_dir_t *d);
static int sal_park_reserve(sal_t *S, unsigned slot, vdog_salvage_t *owner);
static void sal_park_unreserve(sal_t *S, unsigned slot,
                              vdog_salvage_t *owner);
static int sal_park_note(sal_t *S, unsigned slot, const vdog_sd_dir_t *d);
static int sal_park_note_as(sal_t *S, unsigned slot, const vdog_sd_dir_t *d,
                            vdog_salvage_t *owner); /* [R6-#4] */
static int sal_park_release(const vdog_salvage_t *owner); /* [R6-#4] */
/* [R9-#2][R9-#3] the ONLY way a parked cursor is retired by "the registry
 * said so": the session asks for itself and clears ITSELF. It replaces
 * round 8's sal_park_forget(), which wrote through an unverified pointer. */
static void sal_park_self_check(vdog_salvage_t *me, vdog_sd_t *sd,
                                unsigned slot);
/* [R9-#2] the token travels WITH the claim: every site that raises a
 * session's parked-open flag stamps the number the cell is at, so
 * `flag == 1` always means "I hold the listing the registry named at THIS
 * number" and a bare look at the cell can tell me whether it still does.  */
static void sal_park_stamp(vdog_salvage_t *me, unsigned slot);
/* [R10-#1][R10-#2] THE one face that asks the card about an ORPHANED listing
 * in ONE cell. Its three answers are in the definition; a caller that wants
 * the tree quiet and a caller that wants the slot both go through it, so the
 * module holds exactly one opinion about what a refused close means.        */
static int sal_park_orphan_settle(vdog_sd_t *sd, unsigned slot,
                                  uint8_t any_owner);
/* [R11-#1] The ONE translation of that face's answer into what a CALLER must
 * return: a close the card only REFUSED is a pause (ask again), a close that
 * FAULTED the binding is the news itself. Both doors use it - the reserve
 * door and the pre-mutation quiesce - so they cannot drift.                */
static int sal_park_orphan_pause(unsigned slot, int orc);
static int sal_local_close(sal_t *S, const vdog_sd_dir_t *held);
static int sal_local_gate(sal_t *S); /* [R6-#4] */

/* [R5-#3] THE way a salvage pass puts a listing down, and the answer it gets
 * back is the point of the call. Three verdicts, and the module may not
 * invent a fourth:
 *
 *   VDOG_OK                    the listing is down: the owner's claim and the
 *                              park registration both go, and the caller may
 *                              mutate under the tree;
 *   a RETRYABLE refusal        the card kept the listing open. The handle
 *                              MUST stay reachable - by its owner's claim if
 *                              it had one, and by CLAIMING one now when the
 *                              caller was holding it unregistered (a fresh
 *                              listing that never reached a park cell, the
 *                              round-5 [R5-#3] hole: the pass returned with
 *                              its only handle in a local variable, so no
 *                              later call could ever name it, and the
 *                              live-ancestor guard refused every remove and
 *                              rename under that directory for the rest of
 *                              the mount). The resumed-cursor fields go with
 *                              the refusal: a handle the card grumbled on
 *                              may answer a CLOSE again, never a RESUME;
 *   a NON-RETRYABLE refusal    [R5-#4] vdog_sd_close_is_retryable() says the
 *                              session that owned the listing is gone (a
 *                              fatal driver verdict invalidated every ledger
 *                              slot) or the handle was never ours. The claim
 *                              goes: after a remount it is a stale name for
 *                              somebody else's slot, and keeping it blocks
 *                              mutations for a listing no call can close.
 *
 * A refusal that cannot be recorded (both cells belong to other sessions)
 * still travels back: the caller then fails, and a pass that cannot name its
 * own open handles claims nothing.                                          */
static int sal_listing_put_down(sal_t *S, unsigned slot,
                               vdog_sd_dir_t *inst_field, uint8_t *open_flag,
                               const vdog_sd_dir_t *held)
{
    const int rc = vdog_sd_dir_close(S->sd, held);

    if (rc == VDOG_OK) {
        if (open_flag != NULL) {
            *open_flag = 0u;
        }
        sal_park_clear_exact(slot, S->sal, S->sd, held);
        /* [R7-#5] Nothing is open behind this handle any more: the
         * registration naming it is gone, and so is the claim this listing
         * reserved for it before the open (either shape, and only either
         * when it names THIS call's binding).                              */
        sal_park_unreserve(S, slot, S->sal);
        return VDOG_OK;
    }
    if (!vdog_sd_close_is_retryable(S->sd, rc)) {
        if (open_flag != NULL) {
            *open_flag = 0u;
        }
        sal_park_clear_exact(slot, S->sal, S->sd, held);
        sal_park_unreserve(S, slot, S->sal); /* no close is left to ask     */
        return rc;
    }
    /* [R6-#1] A handle the card would not take down is CLOSE-ONLY, whether
     * this call was its first close or its fifth. Round 5 cleared the resumed
     * cursor fields only when the handle had NEVER been parked (open_flag ==
     * 0), so the one shape that kept a live cursor was precisely the one the
     * caller could not retry: a parked page read on to EOF, its EOF close
     * refused, the terminal cleanup refused too. The driver then sits at EOF
     * while the instance still describes the OLDER partial page, so the next
     * call's resume guard passes (same mode, same dir, same key), the cached
     * page answers ZERO entries, and the pass CERTIFIES EOF: tombstone replay
     * reported the tree drained after replaying only the prefix it buffered
     * before the pause, and every intent in the discarded suffix was skipped
     * for the whole boot. The entries between the parked count and EOF went
     * into local figures the refused call threw away, so the only honest
     * answer is "I have not seen this listing" - which is what killing the
     * cursor says. The caller's own KEY cursor survives, so the price is one
     * fresh listing from that key, never a whole re-walk [R11-2].          */
    if (S->sal == NULL) {
        /* [R6-#4] No instance can hold a claim for this handle: the registry
         * is the only thing that could ever name it again, so it goes in as
         * an ORPHAN (no owner) that every later release asks about. Closing
         * it raw and dropping the verdict - what three of these faces used to
         * do - leaves the driver holding an enumeration nobody can name, and
         * the live-ancestor rule then refuses every remove and rename under
         * that directory for the rest of the mount.                        */
        (void)sal_park_note_as(S, slot, held, (vdog_salvage_t *)NULL);
        return rc;
    }
    if (inst_field != NULL) {
        *inst_field = *held; /* reachable through the owner's own field ...  */
        (void)sal_park_note(S, slot, inst_field); /* ... and through the
                                                   * registry [R9-4]         */
        if (open_flag != NULL) {
            *open_flag = 1u;
            /* [R9-#2] This flag is raised by a THIRD face (the park sites
             * and here), and a claim without its token is a claim that can
             * never be validated: the pass would either resume a handle the
             * card has taken down or distrust one it still holds. Stamp it
             * at the same instant the claim is made.                        */
            sal_park_stamp(S->sal, slot);
        }
    }
    /* Parked-but-not-resumable, NOW FOR EVERY REFUSAL: the mode token and the
     * directory name both fail every resume guard, so this handle answers a
     * close and nothing else [R8-7]/[R11-2]/[R6-#1].                       */
    if (slot == SAL_PARK_PG) {
        S->sal->pg_mode = 0u;
        S->sal->pg_inpage = 0u;
        S->sal->pg_kept = 0u;
        S->sal->pg_past = 0u;
        S->sal->pg_total = 0u;
        S->sal->pg_after = 0u;
        S->sal->pg_dir[0] = '\0';
    } else if (slot == SAL_PARK_RP) {
        S->sal->rp_skip = 0u;
        S->sal->rp_seen = 0u;
        S->sal->rp_kept = 0u;
        S->sal->rp_total = 0u;
        S->sal->rp_dir[0] = '\0';
    }
    return rc;
}
/* [R4-F3] ONE directory-close contract for the whole stage, and this helper is
 * the salvage half of it: a listing is DONE being held when the driver says
 * "down", and not before.
 *
 * vdog_sd keeps its ledger slot (and the IDF adapter now keeps its FatFs slot)
 * on every refused close precisely so that "close it" stays an instruction with
 * an effect: the SAME handle can be handed back and the close asked again.
 * Round 3 answered the refusal here by clearing pg_open/rp_open and dropping
 * the park registry cell anyway - which threw away the only thing that made a
 * retry possible. The listing stayed live in the driver, this module no longer
 * knew it existed, and the live-ancestor guard then refused every remove and
 * rename under that directory for the rest of the mount: quarantine, disposal
 * and rotation all refuse to claim a mutation they could not perform, so a
 * pass stopped converging on a card whose only fault was one grumble.
 *
 * So the page CURSORS die on every call (a mutation can shift the listing and
 * a shifted page may never answer a resume - [R7-5]/[R9-1]/[R17-2], unchanged),
 * but the HANDLE AND ITS PARK survive a refusal, and the verdict travels back:
 * VDOG_OK means every listing this helper was asked to put down IS down, and
 * nothing that mutates under the tree may run on any other answer.          */
static int sal_page_close(sal_t *S)
{
    int rc = VDOG_OK;

    if (S->sal != NULL) {
        /* [R7-5] ANY mutation under the tree can SHIFT the listing: the
         * paused ENTRY position dies with it (entries SHIFTED must be
         * re-seen, never skipped - the [R2-4] zero-skip guarantee). The
         * position only survives a pure-budget pause. [R9-1]/[R9-2] the
         * cached FULL PAGE too: its contents may shift under a mutation,
         * so it may never answer an entry resume after one.               */
        S->sal->sweep_rk_valid = 0u;
        S->sal->sweep_ei = 0u;
        S->sal->sw_pg_valid = 0u;
        S->sal->sw_pg_n = 0u;
        S->sal->sw_pg_total = 0u;
        S->sal->sel_pg_ok = 0u;
        S->sal->sel_pg_n = 0u;
        S->sal->sel_pg_total = 0u;
        /* [R17-2] the tombstone fold's cached page is a page too: a
         * mutation under the tree can shift it, and a shifted page may
         * never answer an entry resume.                                */
        S->sal->rb_tomb_pg_ok = 0u;
        S->sal->rb_tomb_pg_n = 0u;
        S->sal->rb_tomb_pg_total = 0u;
        S->sal->rb_tomb_pg_i = 0u;
        S->sal->rb_tomb_pg_rk_ok = 0u;
        S->sal->rb_tomb_pg_rk[0] = '\0';
    }
    /* [R9-#2] Validate before asking the card to close what I think I hold.
     * A listing that foreign hands already put down is not mine to close a
     * second time: the driver would refuse a handle it no longer recognises,
     * this helper would report the refusal, and every mutation under that
     * directory would be refused for a listing that is already gone.      */
    sal_park_self_check(S->sal, S->sd, SAL_PARK_PG);
    sal_park_self_check(S->sal, S->sd, SAL_PARK_RP);
    /* [R10-#1] And an ORPHAN in either cell is quiesced HERE. The two puts
     * below ask only about listings this pass can PROVE it holds, so once
     * foreign hands have taken a listing and the card refused to take it
     * down, this helper had nothing left to ask and answered VDOG_OK over an
     * enumeration the driver was still holding - and the mutation that
     * followed (the quarantine rename at §5.4 above all) reached the card
     * under a live directory. The cached-page resume at the sweep's head
     * comes to a mutation through THIS door and no other: it calls neither
     * `sal_page_at()` nor `sal_park_reserve()`, so an orphan that neither of
     * those sees is an orphan nobody asks about.                           */
    {
        const int orc = sal_park_orphan_pause(
            SAL_PARK_PG, sal_park_orphan_settle(S->sd, SAL_PARK_PG, 0u));

        if (orc != VDOG_OK) {
            return orc; /* [R11-#1] a close the card only REFUSED is the same
                         * pause a grant stop is: the tree is NOT quiet, so
                         * the caller asks again - and the pass finisher is
                         * never handed a raw driver refusal to read as a
                         * storage fault on a card that is merely grumbling  */
        }
    }
    {
        const int orc = sal_park_orphan_pause(
            SAL_PARK_RP, sal_park_orphan_settle(S->sd, SAL_PARK_RP, 0u));

        if (orc != VDOG_OK) {
            return orc; /* same: a listing is live and its close was refused */
        }
    }
    /* [R10-#1] The LOCAL cell belongs here for the same reason, and it is
     * asked with [R6-#4]'s standing rule that ANY caller may settle it: a
     * census listing the card would not take down is every bit as live an
     * enumeration to the ancestor rule as a sweep one, and unlike the tracked
     * cells nothing intends to resume on it. `sal_list()` asks before ITS OWN
     * open (sal_local_gate); this is the ask before a MUTATION, which has no
     * gate of its own.                                                      */
    {
        const int orc = sal_park_orphan_pause(
            SAL_PARK_LOCAL, sal_park_orphan_settle(S->sd, SAL_PARK_LOCAL, 1u));

        if (orc != VDOG_OK) {
            return orc; /* a census is still live under the tree            */
        }
    }
    if (S->sal != NULL && S->sal->pg_open != 0u) {
        const int crc = sal_listing_put_down(S, SAL_PARK_PG, &S->sal->pg_d,
                                            &S->sal->pg_open, &S->sal->pg_d);

        if (crc != VDOG_OK) {
            rc = crc; /* the listing is STILL live: pg_open and its park cell
                       * stay, so the next call can hand this very handle back
                       * and ask again [R4-F3][R5-#3]                        */
        } else {
            S->sal->pg_inpage = 0u;
            S->sal->pg_kept = 0u;
        }
    }
    if (S->sal != NULL && S->sal->rp_open != 0u) {
        /* [R8-3] a paused selection listing is retired by every mutation
         * too: the shifted listing must be re-seen, never half-trusted.  */
        const int rrc = sal_listing_put_down(S, SAL_PARK_RP, &S->sal->rp_d,
                                            &S->sal->rp_open, &S->sal->rp_d);

        if (rrc != VDOG_OK) {
            rc = rrc; /* kept for the same reason: still open [R4-F3]      */
        }
    }
    return rc;
}

/* [R7-4] vdog_sd's ancestor guard REFUSES remove/rename beneath a
 * directory the same client still holds open - and the parked sweep
 * cursor parks clips/ itself. EVERY mutation under clips/ therefore
 * retires the parked handle FIRST (idempotent when nothing is parked):
 * classification may run with the handle live, acting may not.
 * [R4-F3] The verdict is the caller's to honour: anything but VDOG_OK means
 * the tree is NOT quiesced - a listing is still live in the driver, kept open
 * on purpose because its close was refused and the close must stay retryable -
 * so the mutation that follows would be refused by the ancestor guard and must
 * never be attempted, let alone claimed. The 47 call sites below answer with
 * that verdict instead of walking into a refusal.                           */
static int sal_mutate_close(sal_t *S)
{
    return sal_page_close(S);
}

static int sal_list(sal_t *S, const char *path, sal_ent_t *ents,
                    uint32_t cap, uint32_t *n_out, uint32_t *total_out)
{
    vdog_sd_t *sd = S->sd;
    vdog_sd_dir_t d;
    uint32_t n = 0u;
    uint32_t total = 0u;
    int rc;

    *n_out = 0u;
    *total_out = 0u;
    memset(&d, 0, sizeof(d));
    rc = sal_local_gate(S); /* [R6-#4] at most one local listing at a time,
                             * and a refusal to settle the last one is a
                             * refusal to enumerate                        */
    if (rc != VDOG_OK) {
        return rc;
    }
    /* [R7-#5] Claim the registry cell BEFORE the handle exists. Everything
     * this function can leave behind - budget pause, read error, EOF - goes
     * through sal_local_close(), and a close the card refused must be able to
     * register the handle it could not put down. That registration used to be
     * the handle's FIRST claim on a cell another listing might still occupy,
     * and a refused claim meant the enumeration lived only in `d`, which this
     * frame is about to lose.                                               */
    rc = sal_park_reserve(S, SAL_PARK_LOCAL, S->sal);
    if (rc != VDOG_OK) {
        return rc; /* the cell is somebody else's live listing: enumerate
                    * nothing until it is settled [R7-#5]                    */
    }
    rc = vdog_sd_dir_open(sd, path, &d);
    if (rc == VDOG_ERR_SD_NO_ENTRY || rc == VDOG_ERR_SD_NOT_FOUND) {
        sal_park_unreserve(S, SAL_PARK_LOCAL, S->sal); /* never opened       */
        return VDOG_OK; /* no such dir / no enumeration face: empty answer  */
    }
    if (rc != VDOG_OK) {
        sal_park_unreserve(S, SAL_PARK_LOCAL, S->sal); /* nothing was opened */
        return rc;
    }
    for (;;) {
        vdog_sd_dirent_t de;
        uint8_t found = 0u;

        /* [R6-7] every public dir_read — filtered raw entries AND the EOF
         * call — is reserved from the grant BEFORE the driver runs.      */
        rc = sal_bill_dir_read(S, &d, &de, &found);
        if (rc == VDOG_ERR_SALVAGE_BUDGET) {
            (void)sal_local_close(S, &d);
            return VDOG_ERR_SALVAGE_BUDGET;
        }
        if (rc != VDOG_OK) {
            (void)sal_local_close(S, &d);
            return rc;
        }
        if (found == 0u) {
            break;
        }
        if (de.overlong != 0u || de.name[0] == '\0' ||
            strcmp(de.name, ".") == 0 || strcmp(de.name, "..") == 0) {
            continue; /* the sd core already counted overlong names          */
        }
        ++total;
        if (n < cap) {
            (void)memcpy(ents[n].name, de.name, sizeof(ents[n].name));
            ents[n].is_dir = de.is_dir;
            ++n;
        }
    }
    rc = sal_local_close(S, &d); /* [R6-#4] a refusal is the pass's verdict,
                                  * and the handle stays askable            */
    if (rc != VDOG_OK) {
        return rc;
    }
    *n_out = n;
    *total_out = total;
    return VDOG_OK;
}


/* ---- the O(1)-RAM windowed reader: budget-metered, optional SHA tap,
 * one-byte pushback so a terminator is never lost ---------------------- */

typedef struct {
    sal_t *S;
    vdog_sd_handle_t h;
    uint8_t opened;
    uint8_t buf[SAL_WIN];
    uint32_t pos;
    uint32_t n;
    uint8_t has_push;
    uint8_t push_c;
    uint64_t delivered; /* fresh bytes handed out (== file bytes consumed)   */
    vdog_sha256_t *sha; /* every FRESH byte delivered by get feeds this     */
} sal_rd_t;

static int sal_rd_open(sal_rd_t *r, sal_t *S, const char *path,
                       vdog_sha256_t *sha)
{
    int rc;

    memset(r, 0, sizeof(*r));
    r->S = S;
    r->sha = sha;
    rc = vdog_sd_open_recording(S->sd, path, 0u, 0u, &r->h);
    if (rc != VDOG_OK) {
        return rc;
    }
    r->opened = 1u;
    return VDOG_OK;
}

static void sal_rd_close(sal_rd_t *r)
{
    if (r->opened != 0u) {
        (void)vdog_sd_close(r->S->sd, &r->h);
    }
}

/* One delivered byte; *ok == 0 is clean EOF. Pushed bytes do NOT re-enter
 * the SHA tap (already hashed on first delivery). */
static int sal_rd_get(sal_rd_t *r, uint8_t *c, uint8_t *ok)
{
    int rc;

    *ok = 0u;
    if (r->has_push != 0u) {
        r->has_push = 0u;
        *c = r->push_c;
        *ok = 1u;
        return VDOG_OK;
    }
    if (r->pos >= r->n) {
        uint32_t got = 0u;
        uint32_t want = SAL_WIN;

        if ((uint64_t)want > r->S->budget_left) {
            want = (uint32_t)r->S->budget_left; /* never charge past zero    */
        }
        if (want == 0u) {
            return VDOG_ERR_SALVAGE_BUDGET;
        }
        rc = vdog_sd_read(r->S->sd, &r->h, r->buf, want, &got);
        if (rc != VDOG_OK) {
            return rc;
        }
        r->pos = 0u;
        r->n = got;
        r->S->budget_left -= (uint64_t)got;
        if (got == 0u) {
            return VDOG_OK; /* EOF */
        }
    }
    *c = r->buf[r->pos++];
    ++r->delivered;
    if (r->sha != NULL) {
        rc = vdog_sha256_update(r->sha, c, 1u);
        if (rc != VDOG_OK) {
            return rc;
        }
    }
    *ok = 1u;
    return VDOG_OK;
}



/* Canonical unsigned decimal: '0' alone or [1-9][0-9]*; the terminator is
 * pushed back, never swallowed. */

/* ---------------------------------------------------------------------- */
/* The streaming ITU-T T.81 marker-chain machine [R1-6] over ONE frame
 * slice. It is the frozen validator's walk (tools/contracts/jpeg.py), not
 * a signature hunt:
 *   - the slice opens with SOI (FFD8) and ENDS at EOI (FFD9): any byte
 *     after the EOI is trailing data no record will ever reach;
 *   - every segment is read by its "2 + big-endian length" field, so
 *     marker-LOOKING bytes inside a table, comment or DRI field are
 *     structure, never a marker;
 *   - after SOS the scan is entropy data: FFD0..FFD7 are legal restarts
 *     and FF00 is a stuffed FF; the between-scan structure (DHT, DAC, the
 *     next SOS, DQT, DNL, DRI, COM, APPn) is read by its length; any other
 *     FFxx inside the scan was data, and a second SOI means the image
 *     ended early;
 *   - a SOF must be seen before the scan opens, and it reports the frame's
 *     dimensions, which the caller binds to the record's own profile.    */

enum {
    J_START = 0, /* need the leading FF of SOI       */
    J_START_D8,  /* need D8                          */
    J_HDR_FF,    /* header: need FF (fill allowed)   */
    J_HDR_MKR,   /* header: need the marker byte     */
    J_LEN_HI,    /* need length high byte            */
    J_LEN_LO,    /* need length low byte             */
    J_SKIP,      /* consuming a segment payload      */
    J_SCAN,      /* entropy-coded data               */
    J_SCAN_FF,   /* FF inside the scan               */
    J_END        /* after EOI: nothing may follow    */
};

typedef struct {
    uint8_t stage;
    uint8_t scanning;
    uint8_t sof_seen;
    uint8_t end_seen;
    uint8_t bad;
    uint8_t hdr_bad;     /* the refusal happened in the header, not the scan */
    uint8_t cur_sof;     /* the segment being skipped is an SOF             */
    uint8_t seg_i;       /* byte index inside the skipped segment           */
    uint8_t len_hi;
    uint32_t skip_left;  /* bytes left in the segment being consumed        */
    uint16_t h;          /* the SOF's own dimensions                        */
    uint16_t w;
} sal_jpg_t;

/* [R5-3] the checkpoint's opaque blob must really hold a jpg parser.     */
typedef char sal_jpg_fits[(sizeof(sal_jpg_t) <=
                          4u * sizeof(uint64_t)) ? 1 : -1];

static void sal_jpg_init(sal_jpg_t *j)
{
    memset(j, 0, sizeof(*j));
    j->stage = J_START;
}

#define SAL_JPG_BAD(j)                                                        \
    do {                                                                      \
        (j)->bad = 1u;                                                        \
        (j)->hdr_bad = ((j)->scanning == 0u && (j)->end_seen == 0u) ? 1u : 0u; \
    } while (0)

static int sal_sof_marker(uint8_t m)
{
    /* SOF = FFC0..FFCF minus DHT (C4), JPG (C8) and DAC (CC). */
    return (m >= (uint8_t)0xC0 && m <= (uint8_t)0xCF &&
            m != (uint8_t)0xC4 && m != (uint8_t)0xC8 && m != (uint8_t)0xCC)
        ? 1
        : 0;
}

static int sal_in_scan_code(uint8_t m)
{
    /* The codes that, after an FF inside a scan, are structure rather than
     * data (T.81 §B.2.1/B.2.4.4): the stuffed byte, the restart range, the
     * between-scan definitions, COM and APPn, and the two end markers.   */
    if (m == (uint8_t)0x00 || m == (uint8_t)0xC4 || m == (uint8_t)0xCC ||
        m == (uint8_t)0xDA || m == (uint8_t)0xDB || m == (uint8_t)0xDC ||
        m == (uint8_t)0xDD || m == (uint8_t)0xFE || m == (uint8_t)0xD8 ||
        m == (uint8_t)0xD9) {
        return 1;
    }
    if (m >= (uint8_t)0xD0 && m <= (uint8_t)0xD7) {
        return 1;
    }
    return (m >= (uint8_t)0xE0 && m <= (uint8_t)0xEF) ? 1 : 0;
}

static void sal_jpg_feed(sal_jpg_t *j, const uint8_t *p, uint32_t n)
{
    uint32_t i;

    for (i = 0u; i < n && j->bad == 0u; ++i) {
        const uint8_t c = p[i];

        switch (j->stage) {
        case J_START:
            if (c != (uint8_t)0xFF) {
                SAL_JPG_BAD(j); /* T.81: an image starts with SOI            */
            } else {
                j->stage = J_START_D8;
            }
            break;
        case J_START_D8:
            if (c != (uint8_t)0xD8) {
                SAL_JPG_BAD(j);
            } else {
                j->stage = J_HDR_FF;
            }
            break;
        case J_HDR_FF:
            if (c != (uint8_t)0xFF) {
                SAL_JPG_BAD(j); /* a byte outside the marker chain           */
            } else {
                j->stage = J_HDR_MKR;
            }
            break;
        case J_HDR_MKR: {
            const uint8_t m = c;

            if (m == (uint8_t)0xFF) {
                break; /* fill byte: stay waiting for the marker             */
            }
            if (m == (uint8_t)0x00 || m == (uint8_t)0x01 ||
                m == (uint8_t)0xD8 || (m >= (uint8_t)0xD0 && m <= (uint8_t)0xD7)) {
                j->stage = J_HDR_FF; /* standalone: no length field          */
                break;
            }
            if (m == (uint8_t)0xD9) {
                if (j->sof_seen == 0u || j->scanning == 0u) {
                    /* [R2-9] EOI with no SOF is no image, and SOF WITHOUT
                     * an entered scan (no SOS) is no frame either: the end
                     * of image means nothing until BOTH have happened.      */
                    SAL_JPG_BAD(j);
                } else {
                    j->end_seen = 1u;
                    j->stage = J_END;
                }
                break;
            }
            j->cur_sof = (uint8_t)sal_sof_marker(m);
            j->stage = J_LEN_HI;
            if (m == (uint8_t)0xDA) {
                if (j->sof_seen == 0u) {
                    SAL_JPG_BAD(j); /* a scan with no frame header           */
                } else {
                    j->scanning = 1u; /* everything after it is entropy data */
                }
            }
            break;
        }
        case J_LEN_HI:
            j->len_hi = c;
            j->stage = J_LEN_LO;
            break;
        case J_LEN_LO: {
            uint32_t len = ((uint32_t)j->len_hi << 8) | (uint32_t)c;

            if (len < 2u) {
                SAL_JPG_BAD(j); /* a segment cannot be shorter than its own  */
            } else if (j->cur_sof != 0u && len < 8u) {
                SAL_JPG_BAD(j); /* no precision/height/width to read         */
            } else {
                j->seg_i = 0u;
                if (len == 2u) {
                    j->stage = j->scanning ? J_SCAN : J_HDR_FF;
                } else {
                    j->stage = J_SKIP;
                }
                j->skip_left = len - 2u;
            }
            break;
        }
        case J_SKIP:
            if (j->cur_sof != 0u) {
                switch (j->seg_i) {
                case 1u:
                    j->h = (uint16_t)((uint16_t)c << 8);
                    break;
                case 2u:
                    j->h = (uint16_t)(j->h | (uint16_t)c);
                    break;
                case 3u:
                    j->w = (uint16_t)((uint16_t)c << 8);
                    break;
                case 4u:
                    j->w = (uint16_t)(j->w | (uint16_t)c);
                    break;
                default:
                    break;
                }
                if (j->seg_i == 4u && j->sof_seen == 0u) {
                    j->sof_seen = 1u; /* the FIRST SOF is the frame's word    */
                }
            }
            ++j->seg_i;
            --j->skip_left;
            if (j->skip_left == 0u) {
                j->stage = j->scanning ? J_SCAN : J_HDR_FF;
            }
            break;
        case J_SCAN:
            j->stage = (c == (uint8_t)0xFF) ? J_SCAN_FF : J_SCAN;
            break;
        case J_SCAN_FF: {
            const uint8_t m = c;

            if (m == (uint8_t)0xFF) {
                /* [R2-9] T.81 marker fill: FF FF ... FF <code>. Every FF
                 * but the last keeps us waiting for the marker code, so a
                 * fill run never eats the marker that follows it.           */
            } else if (m == (uint8_t)0x00) {
                j->stage = J_SCAN; /* stuffed FF: plain data                  */
            } else if (m >= (uint8_t)0xD0 && m <= (uint8_t)0xD7) {
                j->stage = J_SCAN; /* RST0..RST7: legal inside a scan         */
            } else if (m == (uint8_t)0xD9) {
                j->end_seen = 1u;
                j->stage = J_END;
            } else if (m == (uint8_t)0xD8) {
                SAL_JPG_BAD(j); /* a second SOI: this image ended early       */
            } else if (sal_in_scan_code(m) != 0) {
                j->cur_sof = 0u;
                j->stage = J_LEN_HI; /* between-scan structure, read by len   */
            } else {
                j->stage = J_SCAN; /* the FF was data, and so is this byte    */
            }
            break;
        }
        default: /* J_END: EOI-exclusivity — nothing belongs after EOI       */
            SAL_JPG_BAD(j);
            break;
        }
    }
}

static int sal_jpg_done(const sal_jpg_t *j)
{
    /* [R2-9] all four: the marker chain, an SOF, an ENTERED scan, EOI.     */
    return (j->end_seen != 0u && j->sof_seen != 0u && j->scanning != 0u &&
            j->bad == 0u) ? 1 : 0;
}

/* ---- whole-file text + CRC/SHA helpers --------------------------------- */

static uint32_t sal_crc(const char *text, uint32_t len)
{
    return vdog_crc32_buf((const uint8_t *)text, (size_t)len);
}

/* Reads a whole small JSON file (a record, never media). `crc` receives the
 * CRC-32 of the exact bytes, `digest` their SHA-256; either may be NULL. */
static int sal_read_json(sal_t *S, const char *path, char *text,
                         uint32_t cap, uint32_t *len_out, uint32_t *crc,
                         uint8_t digest[32])
{
    sal_rd_t r;
    vdog_sha256_t sha;
    uint32_t n = 0u;
    uint8_t exists = 0u;
    int rc;

    if (len_out != NULL) {
        *len_out = 0u;
    }
    if (crc != NULL) {
        *crc = 0u;
    }
    if (digest != NULL) {
        memset(digest, 0, 32u);
    }
    if (text == NULL || cap == 0u) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = sal_stat(S->sd, path, &exists, NULL, NULL);
    if (rc != VDOG_OK || exists == 0u) {
        return rc;
    }
    memset(&sha, 0, sizeof(sha));
    if (digest != NULL) {
        vdog_sha256_init(&sha);
    }
    rc = sal_rd_open(&r, S, path, NULL);
    if (rc != VDOG_OK) {
        return rc;
    }
    for (;;) {
        uint8_t c = 0u;
        uint8_t ok = 0u;

        rc = sal_rd_get(&r, &c, &ok);
        if (rc != VDOG_OK) {
            sal_rd_close(&r);
            return rc;
        }
        if (ok == 0u) {
            break;
        }
        if (n + 1u >= cap) {
            sal_rd_close(&r);
            return VDOG_ERR_BUFFER_TOO_SMALL; /* not ours */
        }
        text[n++] = (char)c;
        if (digest != NULL) {
            rc = vdog_sha256_update(&sha, &c, 1u);
            if (rc != VDOG_OK) {
                sal_rd_close(&r);
                return rc;
            }
        }
    }
    sal_rd_close(&r);
    text[n] = '\0';
    if (len_out != NULL) {
        *len_out = n;
    }
    if (crc != NULL) {
        *crc = sal_crc(text, n);
    }
    if (digest != NULL) {
        rc = vdog_sha256_finish(&sha, digest);
    }
    return rc;
}

/* Writes bytes at `path` atomically: tmp -> write -> flush/sync -> close ->
 * rename, with the tmp removed on any failure [M3-1]. */
static int sal_write_atomic(sal_t *S, const char *path, const char *text,
                            uint32_t len)
{
    char tmp[VDOG_SD_PATH_MAX];
    vdog_sd_handle_t h;
    uint32_t off = 0u;
    int rc;

    if ((size_t)strlen(path) + 5u >= sizeof(tmp)) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    rc = sal_concat(tmp, sizeof(tmp), path, ".tmp");
    if (rc != VDOG_OK) {
        return rc;
    }
    (void)sal_remove_ok(S->sd, tmp); /* residue is NEVER trusted [L-10]     */
    memset(&h, 0, sizeof(h));
    rc = vdog_sd_open_recording(S->sd, tmp, 1u, 1u, &h);
    if (rc != VDOG_OK) {
        return rc;
    }
    while (off < len) {
        uint32_t got = 0u;
        uint32_t want = len - off;

        if (want > SAL_WIN) {
            want = SAL_WIN;
        }
        rc = vdog_sd_write(S->sd, &h, (const uint8_t *)text + off, want, &got);
        if (rc != VDOG_OK) {
            break;
        }
        if (got == 0u) {
            rc = VDOG_ERR_SD_OUT_OF_SPACE;
            break;
        }
        off += got;
    }
    if (rc == VDOG_OK) {
        rc = vdog_sd_flush(S->sd, &h);
    }
    {
        /* [R2-12] a failing CLOSE is a failing write: the bytes are not
         * proven durable until close answers, and NOTHING renames over a
         * close failure.                                                    */
        const int crc = vdog_sd_close(S->sd, &h);

        if (rc == VDOG_OK) {
            rc = crc;
        }
    }
    if (rc != VDOG_OK) {
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        (void)sal_remove_ok(S->sd, tmp);
        return rc;
    }
    { /* [R4-F3] quiesce, or refuse the mutation */
        const int qrc = sal_mutate_close(S);

        if (qrc != VDOG_OK) {
            return qrc;
        }
    }
    rc = vdog_sd_rename(S->sd, tmp, path);
    if (rc != VDOG_OK && rc != VDOG_ERR_SD_EXISTS) {
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        (void)sal_remove_ok(S->sd, tmp);
    }
    return rc;
}

/* Removes a subtree post-order, bounded. A refused or failed removal
 * propagates: a disposal is never claimed when it could not be done, and
 * the caller then quarantines instead [R1-8]. */
static int sal_remove_tree(sal_t *S, const char *path, uint32_t depth)
{
    sal_ent_t ents[SAL_LIST_MAX];
    uint32_t n = 0u, total = 0u;
    int rc;

    { /* [R4-F3] quiesce, or refuse the mutation */
        const int qrc = sal_page_close(S);

        if (qrc != VDOG_OK) {
            return qrc;
        }
    }
    if (depth > 4u) {
        return SAL_ERR_STATE;
    }
    rc = sal_list(S, path, ents, SAL_LIST_MAX, &n, &total);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (total > n) {
        return SAL_ERR_STATE; /* an unbounded listing: refuse to dispose    */
    }
    {
        uint32_t i;

        for (i = 0u; i < n; ++i) {
            char kid[VDOG_SD_PATH_MAX];

            if ((size_t)strlen(path) + 1u + strlen(ents[i].name) >=
                sizeof(kid)) {
                return VDOG_ERR_BUFFER_TOO_SMALL;
            }
            (void)snprintf(kid, sizeof(kid), "%s/%s", path, ents[i].name);
            if (ents[i].is_dir != 0u) {
                rc = sal_remove_tree(S, kid, depth + 1u);
            } else {
                { /* [R4-F3] quiesce, or refuse the mutation */
                    const int qrc = sal_mutate_close(S);

                    if (qrc != VDOG_OK) {
                        return qrc;
                    }
                }
                rc = sal_remove_ok(S->sd, kid);
            }
            if (rc != VDOG_OK) {
                return rc;
            }
        }
    }
    { /* [R4-F3] quiesce, or refuse the mutation */
        const int qrc = sal_mutate_close(S);

        if (qrc != VDOG_OK) {
            return qrc;
        }
    }
    rc = vdog_sd_remove(S->sd, path);
    return (rc == VDOG_ERR_SD_NOT_FOUND) ? VDOG_OK : rc;
}

/* ---- the frozen frame-record line ---------------------------------------
 * contracts/media-v1/frame-record.schema.json is additionalProperties:false
 * with required [v,seq,offset,size,t_us,crc32], so the writer's compact
 * spelling is the ONLY accepted shape; anything else is not a writer line
 * and therefore ends the verified prefix (never a reason to delete).      */
typedef struct {
    uint8_t  found; /* 0 => clean EOF: the prefix ended at a frame boundary  */
    uint8_t  torn;  /* bytes with no LF terminator                           */
    uint8_t  bad;   /* a line that is not a writer record                    */
    uint64_t seq, offset, size, t_us;
    uint32_t crc;
} sal_frec_t;

static int sal_hex4(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

/* [R1-6] A tail with no LF terminator is only a power-loss TEAR if every
 * byte so far is consistent with a truncated writer record:
 *   {"v":1,"seq":N,"offset":N,"size":N,"t_us":N,"crc32":"xxxxxxxx"}
 * Junk (a random-byte index, a foreign file) fails here and is a MALFORMED
 * cut, so it can never be tolerated as "the tail we did not finish".      */
static int sal_frec_prefix_ok(const char *line, uint32_t len)
{
    static const char *const LIT[] = {
        "{\"v\":1,\"seq\":", ",\"offset\":", ",\"size\":", ",\"t_us\":",
        ",\"crc32\":\""
    };
    static const char *const END = "\"}";
    const uint32_t n_lit = (uint32_t)(sizeof(LIT) / sizeof(LIT[0]));
    uint32_t i = 0u;
    unsigned k;

    for (k = 0u; k < n_lit; ++k) {
        const char *lit = LIT[k];
        uint32_t j = 0u;

        while (lit[j] != '\0') {
            if (i >= len) {
                return 1; /* truncated inside a literal: a plausible tear   */
            }
            if (line[i] != lit[j]) {
                return 0;
            }
            ++i;
            ++j;
        }
        if (k + 1u == n_lit) {
            /* the crc32 field: exactly eight lower hex digits, then the
             * closing quote+brace (or the tear that stopped early)         */
            uint32_t h = 0u;

            while (i < len && h < 8u && sal_hex4(line[i]) >= 0) {
                ++i;
                ++h;
            }
            if (h < 8u) {
                return (i == len) ? 1 : 0;
            }
            break;
        }
        /* a canonical unsigned integer: digits only, no leading zero       */
        if (i >= len) {
            return 1;
        }
        if (line[i] < '0' || line[i] > '9') {
            return 0;
        }
        if (line[i] == '0') {
            ++i; /* canonical notation: 0 stands alone (or is the tear)     */
        }
        while (i < len && line[i] >= '0' && line[i] <= '9') {
            ++i;
        }
        if (i >= len) {
            return 1;
        }
    }
    for (k = 0u; END[k] != '\0'; ++k) {
        if (i >= len) {
            return 1;
        }
        if (line[i] != END[k]) {
            return 0;
        }
        ++i;
    }
    /* a complete record that lost only its LF is still an honest tear      */
    return (i == len) ? 1 : 0;
}

static int sal_lit(const char *line, uint32_t len, uint32_t *p, const char *lit)
{
    uint32_t k = 0u;

    while (lit[k] != '\0') {
        if (*p >= len || line[*p] != lit[k]) {
            return 0;
        }
        ++(*p);
        ++k;
    }
    return 1;
}

static int sal_dec(const char *line, uint32_t len, uint32_t *p, uint64_t *out)
{
    const uint32_t s = *p;
    uint64_t v = 0ull;

    if (*p >= len || line[*p] < '0' || line[*p] > '9') {
        return 0;
    }
    while (*p < len && line[*p] >= '0' && line[*p] <= '9') {
        if (v > (UINT64_MAX - (uint64_t)(line[*p] - '0')) / 10ull) {
            return 0; /* beyond any frozen bound: refuse it as unusable      */
        }
        v = v * 10ull + (uint64_t)(line[*p] - '0');
        ++(*p);
    }
    if (s + 1u < len && line[s] == '0' && line[s + 1u] >= '0' &&
        line[s + 1u] <= '9') {
        return 0; /* a leading zero is not the writer's notation             */
    }
    *out = v;
    return 1;
}

static void sal_frec_parse(const char *line, uint32_t len, sal_frec_t *r)
{
    uint32_t p = 0u, i;
    uint32_t crc = 0u;

    memset(r, 0, sizeof(*r));
    r->found = 1u;
    if (!sal_lit(line, len, &p, "{\"v\":1,\"seq\":") ||
        !sal_dec(line, len, &p, &r->seq) ||
        !sal_lit(line, len, &p, ",\"offset\":") ||
        !sal_dec(line, len, &p, &r->offset) ||
        !sal_lit(line, len, &p, ",\"size\":") ||
        !sal_dec(line, len, &p, &r->size) ||
        !sal_lit(line, len, &p, ",\"t_us\":") ||
        !sal_dec(line, len, &p, &r->t_us) ||
        !sal_lit(line, len, &p, ",\"crc32\":\"")) {
        r->bad = 1u;
        return;
    }
    for (i = 0u; i < 8u; ++i) {
        const int nib = (p < len) ? sal_hex4(line[p]) : -1;

        if (nib < 0) {
            r->bad = 1u;
            return;
        }
        crc = (crc << 4) | (uint32_t)nib;
        ++p;
    }
    r->crc = crc;
    if (!sal_lit(line, len, &p, "\"}") || p != len) {
        r->bad = 1u; /* trailing bytes: not the writer's record              */
    }
}

/* ---------------------------------------------------------------------- */
/* [R1-1][R1-6] THE verification: ONE interleaved forward pass over a
 * payload/index pair, frame by frame. After EVERY fully proven frame the
 * byte counts, the frame count, the last t_us and both SHA-256 states ARE
 * the committed prefix; a frame that fails rolls back to that snapshot, so
 * a damaged tail never discards proven frames and a cut prefix's digests
 * stay byte-exact for the bytes that remain on the card.
 *
 * Both handles stream FORWARD only (no seeks, no frame tables): index
 * record i declares exactly the next payload slice, which is what keeps
 * the pass O(1) RAM.                                                       */

enum {
    SAL_CUT_CLEAN = 0, /* the index ended exactly at a frame boundary        */
    SAL_CUT_TORN,      /* trailing bytes with no LF terminator               */
    SAL_CUT_MALFORMED, /* a trailing line that is not a writer record        */
    SAL_CUT_CHAIN,     /* seq/offset/t_us continuity refused                  */
    SAL_CUT_RANGE,     /* a declared value outside the frozen range          */
    SAL_CUT_SHORT,     /* the payload ended before the declared slice        */
    SAL_CUT_CRC,       /* the slice's CRC-32 is not the declared one         */
    SAL_CUT_JPEG,      /* marker chain refused inside/after the scan         */
    SAL_CUT_JPEG_HDR,  /* marker chain refused before the scan opened        */
    SAL_CUT_DIMS,      /* a CRC-valid frame's SOF disagrees with the record  */
    SAL_CUT_CAP        /* a frozen clip ceiling would be exceeded            */
};

typedef struct {
    uint8_t  complete; /* 1 = the WHOLE pair verified (nothing cut)          */
    uint8_t  cut;      /* the reason the walk stopped                        */
    uint8_t  dims_ok;  /* 0 = a proven frame's SOF disagreed with the claim  */
    uint64_t dims_w, dims_h; /* the disagreeing claim                        */
    uint64_t payload_bytes, index_bytes, frames, last_t_us;
    vdog_sha256_t psha, xsha; /* digests of the KEPT prefix                  */
} sal_pair_t;

static int sal_read_line(sal_rd_t *r, char *line, uint32_t cap, uint32_t *len,
                         uint8_t *found, uint8_t *torn, uint8_t *over)
{
    uint32_t n = 0u;

    *len = 0u;
    *found = 0u;
    *torn = 0u;
    *over = 0u;
    for (;;) {
        uint8_t c = 0u;
        uint8_t ok = 0u;
        const int rc = sal_rd_get(r, &c, &ok);

        if (rc != VDOG_OK) {
            return rc;
        }
        if (ok == 0u) {
            if (n == 0u) {
                return VDOG_OK; /* clean EOF: the prefix is complete         */
            }
            *found = 1u;
            *torn = 1u; /* bytes with no terminator: a torn tail             */
            *len = n;
            return VDOG_OK;
        }
        *found = 1u;
        if (c == (uint8_t)'\n') {
            *len = n;
            return VDOG_OK;
        }
        if (n + 1u >= cap) {
            *over = 1u;
            *len = n;
            return VDOG_OK;
        }
        line[n++] = (char)c;
    }
}

/* [R3-2][R4-5] boundary hop of a resumed walk: ONE seek, never a re-read.
 * Bytes that never cross the wire are never charged; the operations that
 * DO happen (seek, and one probe read only to catch a file that shrank
 * under the resume) are charged like every other op of the pass.           */
static int sal_rd_skip(sal_rd_t *r, uint64_t n)
{
    int rc;

    const uint64_t need = (n > 0ull) ? 4ull : 1ull;

    /* [R5-3] bill EXACTLY the units this hop spends BEFORE spending any:
     * one seek alone, or seek + shrink probe + re-seek. No branch can
     * underflow the meter any more.                                        */
    if (r->S->budget_left < need) {
        return VDOG_ERR_SALVAGE_BUDGET;
    }
    r->S->budget_left -= 1ull;
    rc = vdog_sd_seek(r->S->sd, &r->h, n);
    if (rc != VDOG_OK) {
        return rc;
    }
    r->pos = 0u;
    r->n = 0u;
    r->has_push = 0u;
    if (n > 0ull) {
        uint8_t probe = 0u;
        uint32_t got = 0u;

        r->S->budget_left -= 1ull;
        rc = vdog_sd_seek(r->S->sd, &r->h, n - 1ull); /* byte n-1 must be  */
        if (rc != VDOG_OK) {
            return rc;
        }
        r->S->budget_left -= 1ull;
        rc = vdog_sd_read(r->S->sd, &r->h, &probe, 1u, &got);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (got == 0u) {
            return SAL_ERR_STATE; /* the file shrank under the resume        */
        }
        r->S->budget_left -= 1ull;
        rc = vdog_sd_seek(r->S->sd, &r->h, n);
        if (rc != VDOG_OK) {
            return rc;
        }
        r->pos = 0u;
        r->n = 0u;
        r->has_push = 0u;
    }
    return VDOG_OK;
}

/* [R3-2] the verifier's progress is resumable ONLY for a byte-budget stop;
 * every other exit retires the checkpoint.                                  */
#define SAL_VF_LEAVE(rcx)                                 \
    do {                                                  \
        if (S->sal != NULL &&                             \
            (rcx) != VDOG_ERR_SALVAGE_BUDGET) {           \
            S->sal->vf_active = 0u;                       \
            S->sal->vf_inframe = 0u;                      \
        }                                                 \
    } while (0)

static int sal_verify_pair(sal_t *S, const char *pay_path, const char *idx_path,
                           uint16_t want_w, uint16_t want_h, sal_pair_t *out)
{
    sal_rd_t P, X;
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    uint8_t pbuf[SAL_WIN];
    vdog_sha256_t psha, xsha, p_snap, x_snap;
    uint64_t payload = 0ull, index = 0ull, frames = 0ull, last_t = 0ull;
    uint8_t complete = 0u, cut = SAL_CUT_CLEAN, dims_ok = 1u;
    const uint8_t nl = (uint8_t)'\n';
    uint64_t dims_w = 0ull, dims_h = 0ull;
    uint8_t prefix_only = 0u; /* [R4-5] the checkpoint hop could not hop    */
    uint8_t inframe_go = 0u;  /* [R5-3] resume INSIDE the checkpointed frame */
    const uint64_t b0 = S->budget_left; /* [R4-5] zero-progress detector     */
    int rc;

    memset(out, 0, sizeof(*out));
    memset(&P, 0, sizeof(P));
    memset(&X, 0, sizeof(X));
    vdog_sha256_init(&psha);
    vdog_sha256_init(&xsha);
    rc = sal_rd_open(&P, S, pay_path, NULL);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_rd_open(&X, S, idx_path, NULL);
    if (rc != VDOG_OK) {
        sal_rd_close(&P);
        return rc;
    }
    if (S->sal != NULL && S->sal->vf_active != 0u &&
        strcmp(S->sal->vf_key, pay_path) == 0) {
        /* [R3-2] equal-grant resume: pick up AT the last verified frame
         * boundary — frames, offsets, digests and the free re-read past
         * the proven prefix — so repeated grants strictly advance.         */
        frames = S->sal->vf_frames;
        payload = S->sal->vf_payload;
        index = S->sal->vf_index;
        last_t = S->sal->vf_last_t;
        psha = S->sal->vf_psha;
        xsha = S->sal->vf_xsha;
        p_snap = psha; /* [R4-5] the checkpoint digests, hop or no hop      */
        x_snap = xsha;
        rc = sal_rd_skip(&P, payload);
        if (rc == VDOG_OK) {
            rc = sal_rd_skip(&X, index);
        }
        if (rc != VDOG_OK) {
            if (rc == VDOG_ERR_SALVAGE_BUDGET) {
                /* [R5-3] the hop could not be paid for THIS call: the
                 * checkpoint STANDS and the next (even EQUAL) grant
                 * continues — a budget stop at the checkpoint hop is a
                 * BUDGET answer, NEVER a truncation of a valid tail. The
                 * hop costs a small constant, so any grant above it hops:
                 * no grant that can pay ANY op livelocks.                   */
                sal_rd_close(&P);
                sal_rd_close(&X);
                return VDOG_ERR_SALVAGE_BUDGET;
            }
            S->sal->vf_active = 0u;
            S->sal->vf_inframe = 0u;
            sal_rd_close(&P);
            sal_rd_close(&X);
            return rc;
        }
        if (prefix_only == 0u && S->sal->vf_inframe != 0u &&
            S->sal->vf_off > 0u) {
            inframe_go = 1u; /* [R5-3] continue INSIDE the open frame      */
        }
    } else if (S->sal != NULL) {
        /* [R6-3] a different candidate is a FRESH walk: the committed
         * offsets AND both committed digest contexts are re-initialised
         * BEFORE frame 0 can ever checkpoint mid-frame — otherwise the
         * first frame's checkpoint inherits the previous clip's (or a
         * zeroed session's) digests and publishes corrupted SHAs.        */
        S->sal->vf_active = 0u;
        S->sal->vf_inframe = 0u;
        S->sal->vf_frames = 0ull;
        S->sal->vf_payload = 0ull;
        S->sal->vf_index = 0ull;
        S->sal->vf_last_t = 0ull;
        vdog_sha256_init(&S->sal->vf_psha);
        vdog_sha256_init(&S->sal->vf_xsha);
    }
    while (prefix_only == 0u) {
        sal_frec_t fr;
        uint32_t len = 0u, off = 0u;
        uint8_t found = 0u, torn = 0u, over = 0u;
        vdog_crc32_t crc;
        sal_jpg_t jpg;

        p_snap = psha; /* the checkpoint this frame either reaches or not    */
        x_snap = xsha;
        rc = sal_read_line(&X, line, (uint32_t)sizeof(line), &len, &found,
                           &torn, &over);
        if (rc != VDOG_OK) {
            if (rc == VDOG_ERR_SALVAGE_BUDGET && S->budget_left == b0 &&
                S->sal != NULL) {
                /* [R4-5] not ONE byte read since this call began: no grant
                 * can ever advance this clip — fail CLOSED as the proven
                 * truncated prefix instead of bouncing the pass on it.     */
                S->sal->vf_active = 0u;
                psha = p_snap;
                xsha = x_snap;
                cut = SAL_CUT_SHORT;
                break;
            }
            SAL_VF_LEAVE(rc); /* a budget stop KEEPS the checkpoint [R3-2]  */
            sal_rd_close(&P);
            sal_rd_close(&X);
            return rc;
        }
        if (found == 0u) {
            complete = 1u; /* the index ends exactly at a frame boundary     */
            break;
        }
        if (torn != 0u) {
            xsha = x_snap;
            cut = (sal_frec_prefix_ok(line, len) != 0u) ? SAL_CUT_TORN
                                                        : SAL_CUT_MALFORMED;
            break;
        }
        if (over != 0u || len == 0u) {
            xsha = x_snap;
            cut = SAL_CUT_MALFORMED;
            break;
        }
        sal_frec_parse(line, len, &fr);
        if (fr.bad != 0u) {
            xsha = x_snap;
            cut = SAL_CUT_MALFORMED;
            break;
        }
        /* The clip-level invariants the frozen walker applies: continuity
         * first, then the bounds, then the ceilings.                        */
        if (fr.seq != frames || fr.offset != payload) {
            xsha = x_snap;
            cut = SAL_CUT_CHAIN;
            break;
        }
        if (fr.size == 0ull ||
            fr.size > (uint64_t)VDOG_SEG_FRAME_MAX_BYTES ||
            fr.t_us >= (uint64_t)VDOG_SEG_DURATION_HARD_MAX) {
            /* [R2-9] t_us is a time INSIDE the clip: 120,000,000 is the
             * exclusive media-end (duration) ceiling, never a legal frame
             * stamp.                                                        */
            xsha = x_snap;
            cut = SAL_CUT_RANGE;
            break;
        }
        if (frames + 1ull > (uint64_t)VDOG_SEG_FRAMES_MAX ||
            payload + fr.size > (uint64_t)VDOG_SEG_PAYLOAD_MAX) {
            xsha = x_snap;
            cut = SAL_CUT_CAP;
            break;
        }
        if ((frames == 0ull && fr.t_us != 0ull) ||
            (frames != 0ull && fr.t_us <= last_t)) {
            xsha = x_snap;
            cut = SAL_CUT_CHAIN;
            break;
        }
        if (inframe_go != 0u) {
            /* [R5-3] MID-FRAME resume: the tiny index line was re-read and
             * re-checked above; the payload HOPS to the proven intra-frame
             * offset with CRC, JPEG marker state and the running payload
             * digest carried from the checkpoint. Equal grants advance.     */
            off = S->sal->vf_off;
            crc.state = S->sal->vf_crc.state;
            (void)memcpy(&jpg, S->sal->vf_jpg_state, sizeof(jpg));
            psha = S->sal->vf_pmid;
            /* [R5-3] vf_off counts WITHIN the open frame: the seek target
             * is the frame's absolute start (payload so far) PLUS off.   */
            rc = sal_rd_skip(&P, payload + (uint64_t)off);
            if (rc != VDOG_OK) {
                if (rc == VDOG_ERR_SALVAGE_BUDGET) {
                    /* [R5-3] checkpoint STANDS: the resume retries the hop
                     * with the next grant — never a truncation.             */
                    sal_rd_close(&P);
                    sal_rd_close(&X);
                    return rc;
                }
                /* [R6-5] the hop is bounded seek/read I/O: an error there
                 * is a CARD FAULT, never a confirmed short read. Fail
                 * CLOSED with zero mutation — SAL_CUT_SHORT (which drives
                 * disposal/truncation) is reserved for proven short/EOF
                 * results.                                                  */
                S->sal->vf_active = 0u;
                S->sal->vf_inframe = 0u;
                sal_rd_close(&P);
                sal_rd_close(&X);
                return rc;
            }
            inframe_go = 0u;
        } else {
            vdog_crc32_init(&crc);
            sal_jpg_init(&jpg);
        }
        for (;;) {
            uint32_t got = 0u, want;

            if (off >= (uint32_t)fr.size) {
                break;
            }
            want = (uint32_t)(fr.size - (uint64_t)off);
            if (want > SAL_WIN) {
                want = SAL_WIN;
            }
            if ((uint64_t)want > S->budget_left) {
                want = (uint32_t)S->budget_left;
            }
            if (want == 0u) {
                if (S->budget_left == b0 && S->sal != NULL) {
                    /* [R4-5] zero progress from a fresh call: off < fr.size
                     * below rolls the digests back and cuts SHORT.          */
                    S->sal->vf_active = 0u;
                    S->sal->vf_inframe = 0u;
                    break;
                }
                if (S->sal != NULL && off > 0u) {
                    /* [R5-3] the frame is HALF proven: checkpoint the
                     * running CRC, the JPEG marker state and the payload
                     * digest AT vf_off so equal grants advance WITHIN the
                     * frame — a legal frame larger than one grant finishes. */
                    (void)strncpy(S->sal->vf_key, pay_path,
                                  sizeof(S->sal->vf_key) - 1u);
                    S->sal->vf_key[sizeof(S->sal->vf_key) - 1u] = '\0';
                    S->sal->vf_off = off;
                    S->sal->vf_crc = crc;
                    (void)memcpy(S->sal->vf_jpg_state, &jpg,
                                 sizeof(jpg));
                    S->sal->vf_pmid = psha;
                    S->sal->vf_pstart = p_snap;
                    /* [R6-3] the COMMITTED context travels with it: the
                     * frame-0 checkpoint of a zeroed session (or of a
                     * second clip) must restore frame-0 truth, not the
                     * stale bytes of whatever ran before.                 */
                    S->sal->vf_frames = frames;
                    S->sal->vf_payload = payload;
                    S->sal->vf_index = index;
                    S->sal->vf_last_t = last_t;
                    S->sal->vf_psha = p_snap;
                    S->sal->vf_xsha = x_snap;
                    S->sal->vf_inframe = 1u;
                    S->sal->vf_active = 1u;
                }
                /* the macro KEEPS the checkpoint on a byte-budget stop */
                SAL_VF_LEAVE(VDOG_ERR_SALVAGE_BUDGET);
                sal_rd_close(&P);
                sal_rd_close(&X);
                return VDOG_ERR_SALVAGE_BUDGET;
            }
            rc = vdog_sd_read(S->sd, &P.h, pbuf, want, &got);
            if (rc != VDOG_OK) {
                SAL_VF_LEAVE(rc);
                sal_rd_close(&P);
                sal_rd_close(&X);
                return rc;
            }
            if (got == 0u) {
                break; /* the payload is shorter than the slice it declares  */
            }
            S->budget_left -= (uint64_t)got;
            vdog_crc32_feed(&crc, pbuf, got);
            sal_jpg_feed(&jpg, pbuf, got);
            rc = vdog_sha256_update(&psha, pbuf, got);
            if (rc != VDOG_OK) {
                SAL_VF_LEAVE(rc);
                sal_rd_close(&P);
                sal_rd_close(&X);
                return rc;
            }
            off += got;
        }
        if (off < (uint32_t)fr.size) {
            psha = p_snap;
            xsha = x_snap;
            cut = SAL_CUT_SHORT;
            break;
        }
        if (!sal_jpg_done(&jpg)) {
            psha = p_snap;
            xsha = x_snap;
            cut = (jpg.hdr_bad != 0u) ? SAL_CUT_JPEG_HDR : SAL_CUT_JPEG;
            break;
        }
        if (vdog_crc32_finish(&crc) != fr.crc) {
            psha = p_snap;
            xsha = x_snap;
            cut = SAL_CUT_CRC;
            break;
        }
        if (want_w != 0u &&
            ((uint16_t)jpg.w != want_w || (uint16_t)jpg.h != want_h)) {
            psha = p_snap;
            xsha = x_snap;
            dims_ok = 0u;
            dims_w = (uint64_t)jpg.w;
            dims_h = (uint64_t)jpg.h;
            cut = SAL_CUT_DIMS;
            break;
        }
        /* COMMIT: these bytes, this line and this t_us are now the prefix,
         * and both digests cover exactly them. The index digest covers the
         * line AND its terminator, i.e. the exact kept bytes [B3-3].       */
        rc = vdog_sha256_update(&xsha, (const uint8_t *)line, len);
        if (rc == VDOG_OK) {
            rc = vdog_sha256_update(&xsha, &nl, 1u);
        }
        if (rc != VDOG_OK) {
            SAL_VF_LEAVE(rc);
            sal_rd_close(&P);
            sal_rd_close(&X);
            return rc;
        }
        payload += fr.size;
        index += (uint64_t)len + 1u;
        last_t = fr.t_us;
        ++frames;
        if (S->sal != NULL) {
            /* [R3-2] checkpoint at the verified frame boundary.            */
            (void)strncpy(S->sal->vf_key, pay_path,
                          sizeof(S->sal->vf_key) - 1u);
            S->sal->vf_key[sizeof(S->sal->vf_key) - 1u] = '\0';
            S->sal->vf_frames = frames;
            S->sal->vf_payload = payload;
            S->sal->vf_index = index;
            S->sal->vf_last_t = last_t;
            S->sal->vf_psha = psha;
            S->sal->vf_xsha = xsha;
            S->sal->vf_inframe = 0u; /* [R5-3] the frame closed cleanly    */
            S->sal->vf_active = 1u;
        }
    }
    sal_rd_close(&P);
    sal_rd_close(&X);
    out->complete = complete;
    out->cut = cut;
    out->dims_ok = dims_ok;
    out->dims_w = dims_w;
    out->dims_h = dims_h;
    out->payload_bytes = payload;
    out->index_bytes = index;
    out->frames = frames;
    out->last_t_us = last_t;
    out->psha = psha;
    out->xsha = xsha;
    if (S->sal != NULL && complete != 0u) {
        /* [R1-01] a COMPLETE walk leaves the checkpoint standing at EOF:
         * a budget pause in the post-verification cleanup that follows
         * (sal_clear_parts) must resume by hopping straight to EOF and
         * re-answering from the digests above, never by re-reading every
         * media byte. The checkpoint is retired only once that cleanup
         * finishes (sal_clear_parts); an incomplete walk retires it as
         * before, since its resume re-walks the unproven tail anyway.    */
        (void)strncpy(S->sal->vf_key, pay_path,
                      sizeof(S->sal->vf_key) - 1u);
        S->sal->vf_key[sizeof(S->sal->vf_key) - 1u] = '\0';
        S->sal->vf_frames = frames;
        S->sal->vf_payload = payload;
        S->sal->vf_index = index;
        S->sal->vf_last_t = last_t;
        S->sal->vf_psha = psha;
        S->sal->vf_xsha = xsha;
        S->sal->vf_inframe = 0u;
        S->sal->vf_active = 1u;
    } else {
        SAL_VF_LEAVE(VDOG_OK);
    }
    return VDOG_OK;
}

/* ---- path building (every answer checked, never truncated silently) ---- */

/* Path building goes through the catalog's ONE root derivation: no salvage
 * path is ever hand-assembled from the prefix, and no directory path ever
 * carries a trailing slash (the sd core refuses an empty final element). */
/* Both builders below are called with out == dir / out == a (the caller
 * extends its OWN path in place), and C99 7.19.6.1 makes snprintf with
 * overlapping input and output UNDEFINED — glibc is free to hand back a
 * mangled name, which is exactly what a path builder may never do. Bytes
 * are therefore moved by memmove, which is defined for overlap.           */
static int sal_join(char *out, size_t n, const char *dir, const char *name)
{
    const size_t dl = strlen(dir);
    const size_t nl = strlen(name);
    const size_t sep = (dl != 0u && dir[dl - 1u] == '/') ? 0u : 1u;

    if (dl + sep + nl >= n) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    (void)memmove(out, dir, dl);
    if (sep != 0u) {
        out[dl] = '/';
    }
    (void)memmove(out + dl + sep, name, nl + 1u); /* the NUL rides along    */
    return VDOG_OK;
}

/* Suffix appending (.json / .tmp on a name, never a path element). */
static int sal_concat(char *out, size_t n, const char *a, const char *b)
{
    const size_t al = strlen(a);
    const size_t bl = strlen(b);

    if (al + bl >= n) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    if (out != a) {
        (void)memmove(out, a, al);
    }
    (void)memmove(out + al, b, bl + 1u); /* the NUL rides along            */
    return VDOG_OK;
}

static int sal_clip_dir(sal_t *S, const char *clip_id, char *out, size_t n)
{
    char dir[VDOG_SD_PATH_MAX];
    int rc = sal_root_rel(S, "clips", dir, sizeof(dir));

    if (rc != VDOG_OK) {
        return rc;
    }
    return sal_join(out, n, dir, clip_id);
}

static int sal_root_rel(sal_t *S, const char *rel, char *out, size_t n)
{
    return vdog_catalog_rel_path(S->cat, rel, out, n);
}

/* ---- [R1-2] tombstones: the durable record of a destructive intent -----
 * plan §3 RATIFIED layout and grammar, verbatim:
 *   <root>tombstones/<clip_id>.json
 *   {"v":1,"clip_id":S,"capture_order":N|null,"reason":S,"detail":S|null,
 *    "crc32":"<8 hex>"}   with the CRC over the bytes before ,"crc32":"   */
typedef struct {
    uint8_t  ok;
    char     clip_id[VDOG_SEG_ID_CHARS + 1u];
    char     reason[VDOG_SALVAGE_REASON_CHARS];
    char     detail[VDOG_SALVAGE_REASON_CHARS];
    uint64_t order;
    uint8_t  has_order;
} sal_tomb_t;

static int sal_tombstone_write(sal_t *S, const char *clip_id,
                               const char *reason, const char *detail,
                               const uint64_t *order)
{
    char dir[VDOG_SD_PATH_MAX];
    char path[VDOG_SD_PATH_MAX];
    char text[VDOG_CATALOG_LINE_MAX];
    uint32_t n;
    int rc;

    rc = sal_root_rel(S, VDOG_SALVAGE_TOMB_REL, dir, sizeof(dir));
    if (rc == VDOG_OK) {
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        rc = sal_mkdir_ok(S->sd, dir);
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_join(path, sizeof(path), dir, clip_id);
    if (rc == VDOG_OK) {
        rc = sal_concat(path, sizeof(path), path, VDOG_SALVAGE_TOMB_SUFFIX);
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    {
        uint8_t exists = 0u;

        rc = sal_stat(S->sd, path, &exists, NULL, NULL);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (exists != 0u) {
            return VDOG_OK; /* one tombstone per clip: a re-create is a no-op */
        }
    }
    n = (uint32_t)snprintf(text, sizeof(text),
                           "{\"v\":1,\"clip_id\":\"%s\",\"capture_order\":",
                           clip_id);
    if (n >= sizeof(text)) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    if (order != NULL) {
        n += (uint32_t)snprintf(text + n, sizeof(text) - n, "%llu",
                                (unsigned long long)*order);
    } else {
        n += (uint32_t)snprintf(text + n, sizeof(text) - n, "null");
    }
    if (n >= sizeof(text)) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    n += (uint32_t)snprintf(text + n, sizeof(text) - n, ",\"reason\":\"%s\"",
                            reason);
    if (n >= sizeof(text)) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    if (detail != NULL) {
        n += (uint32_t)snprintf(text + n, sizeof(text) - n, ",\"detail\":\"%s\"",
                                detail);
    } else {
        n += (uint32_t)snprintf(text + n, sizeof(text) - n, ",\"detail\":null");
    }
    if (n >= sizeof(text)) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    {
        const uint32_t crc_at = n; /* the CRC covers ONLY the bytes before it */
        char hex[16];

        n += (uint32_t)snprintf(text + n, sizeof(text) - n, ",\"crc32\":\"");
        if (n >= sizeof(text)) {
            return VDOG_ERR_BUFFER_TOO_SMALL;
        }
        vdog_crc32_to_hex(sal_crc(text, crc_at), hex);
        n += (uint32_t)snprintf(text + n, sizeof(text) - n, "%s\"}\n", hex);
        if (n >= sizeof(text)) {
            return VDOG_ERR_BUFFER_TOO_SMALL;
        }
    }
    return sal_write_atomic(S, path, text, n);
}

static int sal_str_field(const char *t, uint32_t len, uint32_t *p,
                         const char *lit, char *out, size_t n,
                         uint8_t nullable, uint8_t *bad)
{
    if (!sal_lit(t, len, p, lit)) {
        *bad = 1u;
        return VDOG_OK;
    }
    if (nullable != 0u && sal_lit(t, len, p, "null")) {
        out[0] = '\0';
        return VDOG_OK;
    }
    if (!sal_lit(t, len, p, "\"")) {
        *bad = 1u;
        return VDOG_OK;
    }
    {
        size_t k = 0u;

        while (*p < len && t[*p] != '"') {
            if (t[*p] == '\\' || t[*p] < (char)0x20) {
                *bad = 1u; /* no escapes in a tombstone: refuse the whole thing*/
                return VDOG_OK;
            }
            if (k + 1u >= n) {
                *bad = 1u;
                return VDOG_OK;
            }
            out[k++] = t[*p];
            ++(*p);
        }
        out[k] = '\0';
        if (*p >= len) {
            *bad = 1u;
            return VDOG_OK;
        }
        ++(*p); /* the closing quote */
    }
    return VDOG_OK;
}

static void sal_tomb_parse(const char *t, uint32_t len, sal_tomb_t *out)
{
    uint32_t p = 0u, i;
    uint32_t crc = 0u, crc_at = 0u;
    uint8_t bad = 0u;
    char id[VDOG_SEG_ID_CHARS + 2u];

    memset(out, 0, sizeof(*out));
    (void)sal_str_field(t, len, &p, "{\"v\":1,\"clip_id\":", id, sizeof(id), 0u,
                        &bad);
    if (bad != 0u || !vdog_catalog_id_ok(id) ||
        !sal_lit(t, len, &p, ",\"capture_order\":")) {
        return;
    }
    if (sal_lit(t, len, &p, "null")) {
        out->has_order = 0u;
    } else {
        out->has_order = (uint8_t)sal_dec(t, len, &p, &out->order);
        if (out->has_order == 0u) {
            return;
        }
    }
    (void)sal_str_field(t, len, &p, ",\"reason\":", out->reason,
                        sizeof(out->reason), 0u, &bad);
    if (bad != 0u) {
        return;
    }
    (void)sal_str_field(t, len, &p, ",\"detail\":", out->detail,
                        sizeof(out->detail), 1u, &bad);
    if (bad != 0u) {
        return;
    }
    crc_at = p; /* everything before the own-CRC field is what the CRC covers */
    if (!sal_lit(t, len, &p, ",\"crc32\":\"")) {
        return;
    }
    for (i = 0u; i < 8u; ++i) {
        const int nib = (p < len) ? sal_hex4(t[p]) : -1;

        if (nib < 0) {
            return;
        }
        crc = (crc << 4) | (uint32_t)nib;
        ++p;
    }
    if (!sal_lit(t, len, &p, "\"}")) {
        return;
    }
    if (p < len && t[p] == '\n') {
        ++p; /* the ratified records carry ONE trailing newline            */
    }
    if (p != len || sal_crc(t, crc_at) != crc) {
        return;
    }
    (void)memcpy(out->clip_id, id, sizeof(out->clip_id));
    out->ok = 1u;
}

/* Entries under a recovery-tree directory, counted honestly. */
/* The archive holds ONE DIRECTORY per quarantined clip (the CRC sidecar
 * beside it is not a clip), so the [R1-2] cap counts directories. The scan
 * is bounded: a card that stuffs the archive past the bound is treated as
 * FULL — the pass refuses rather than trusting an uncounted archive.      */
#define SAL_QUAR_SCAN_MAX 256u

static int sal_count_dirs(sal_t *S, const char *dir, uint32_t *count)
{
    vdog_sd_dir_t d;
    uint32_t dirs = 0u;
    uint32_t seen = 0u;
    int rc;

    *count = 0u;
    memset(&d, 0, sizeof(d));
    rc = sal_local_gate(S); /* [R6-#4] one local listing at a time          */
    if (rc != VDOG_OK) {
        return rc;
    }
    /* [R7-#5] claim the cell before the open, for the same reason and by the
     * same helper as sal_list(): a census whose close the card refused must
     * still be able to name the enumeration it left open.                  */
    rc = sal_park_reserve(S, SAL_PARK_LOCAL, S->sal);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = vdog_sd_dir_open(S->sd, dir, &d);
    if (rc == VDOG_ERR_SD_NO_ENTRY || rc == VDOG_ERR_SD_NOT_FOUND) {
        sal_park_unreserve(S, SAL_PARK_LOCAL, S->sal); /* never opened       */
        return VDOG_OK; /* nothing archived yet                              */
    }
    if (rc != VDOG_OK) {
        sal_park_unreserve(S, SAL_PARK_LOCAL, S->sal);
        return rc;
    }
    for (;;) {
        vdog_sd_dirent_t de;
        uint8_t found = 0u;

        /* [R4-9]/[R9-5] enumerating the archive IS media work: EVERY
         * public dir_read - the EOF call included, and any filtered run
         * the sd core burns inside one call - pays through the SAME
         * prepaid gate the sweep uses. A one-unit manual charge would
         * let a hostile archive buy 8192 raw reads per grant unit.      */
        rc = sal_bill_dir_read(S, &d, &de, &found);
        if (rc == VDOG_ERR_SALVAGE_BUDGET) {
            (void)sal_local_close(S, &d);
            return VDOG_ERR_SALVAGE_BUDGET;
        }
        if (rc != VDOG_OK) {
            (void)sal_local_close(S, &d);
            return rc;
        }
        if (found == 0u) {
            break;
        }
        if (de.overlong != 0u || de.name[0] == '\0' ||
            strcmp(de.name, ".") == 0 || strcmp(de.name, "..") == 0) {
            continue;
        }
        if (de.is_dir != 0u) {
            ++dirs;
        }
        if (++seen >= SAL_QUAR_SCAN_MAX) {
            (void)sal_local_close(S, &d);
            *count = VDOG_SALVAGE_QUARANTINE_MAX; /* uncountable: refuse     */
            return VDOG_OK;
        }
    }
    rc = sal_local_close(S, &d); /* [R6-#4] refusal = still held, and the
                                  * census says so                          */
    if (rc != VDOG_OK) {
        return rc;
    }
    *count = dirs;
    return VDOG_OK;
}

static int sal_quarantine_dir(sal_t *S, char *out, size_t n)
{
    return sal_root_rel(S, VDOG_SALVAGE_QUAR_REL, out, n);
}

static int sal_quarantine_sidecar(sal_t *S, const char *clip_id,
                                  const char *reason, const char *detail,
                                  const uint64_t *order);

/* [R1-2] plan §4.1/§4.4: tombstone FIRST, then ONE directory rename, then
 * the CRC sidecar, then the tombstone is removed. Every step is idempotent,
 * so a crash between any two of them converges on the next boot's replay. */
static int sal_quarantine(sal_t *S, const char *clip_id, const char *reason,
                          const char *detail, const uint64_t *order, sal_wm_t *wm)
{
    char clips[VDOG_SD_PATH_MAX];
    char qdir[VDOG_SD_PATH_MAX];
    char from[VDOG_SD_PATH_MAX];
    char to[VDOG_SD_PATH_MAX];
    uint8_t exists = 0u, is_dir = 0u;
    uint8_t orphan = 0u; /* [R3-10] both sides of the move already gone     */
    uint32_t count = 0u;
    int rc;

    rc = sal_quarantine_dir(S, qdir, sizeof(qdir));
    if (rc != VDOG_OK) {
        return rc;
    }
    /* The cap is against the ON-DISK archive, so it holds across boots.    */
    rc = sal_count_dirs(S, qdir, &count);
    if (rc != VDOG_OK) {
        return rc;
    }
    /* [R2-5] stat the DESTINATION before the cap consult: a crash AFTER
     * moving the 32nd clip (sidecar or tombstone still owed) must be able
     * to finish the convergent replay at a FULL archive — the entry it
     * lands on is already counted, so re-entering it is cap-neutral.       */
    rc = sal_clip_dir(S, clip_id, clips, sizeof(clips));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_join(to, sizeof(to), qdir, clip_id);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_stat(S->sd, to, &exists, &is_dir, NULL);
    if (rc != VDOG_OK) {
        return rc;
    }
    {
        uint8_t src = 0u;
        uint8_t src_dir = 0u;

        rc = sal_stat(S->sd, clips, &src, &src_dir, NULL);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (exists != 0u) {
            if (is_dir == 0u) {
                return SAL_ERR_STATE; /* a FILE wearing the archive slot     */
            }
            if (src != 0u) {
                /* [R2-5] destination AND source both live: a TRUE collision.
                 * It is never a completed move — treating it as one would
                 * leave the source serving bytes the card decided to
                 * destroy. Fail closed; the pass refuses the mount.         */
                return SAL_ERR_STATE;
            }
        } else if (src == 0u) {
            /* [R3-10] BOTH sides already gone: an orphaned intent. It
             * retires cleanly — the 32-cap cannot block a move that made
             * no archive, and no sidecar is minted for a nonexistent one.   */
            orphan = 1u;
        } else if (count >= VDOG_SALVAGE_QUARANTINE_MAX) {
            ++S->rep->quarantine_full;
            return VDOG_ERR_SALVAGE_QUARANTINE_FULL;
        }
    }
    if (S->dry_run != 0u) {
        /* [R3-4] a dry run NAMES the intent; it creates no tombstone and
         * moves, truncates or removes nothing.                              */
        return VDOG_OK;
    }
    rc = sal_tombstone_write(S, clip_id, VDOG_SALVAGE_R_QUARANTINED, detail,
                             order);
    if (rc != VDOG_OK) {
        return rc;
    }
    { /* [R4-F3] quiesce, or refuse the mutation */
        const int qrc = sal_mutate_close(S);

        if (qrc != VDOG_OK) {
            return qrc;
        }
    }
    rc = sal_mkdir_ok(S->sd, qdir);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_stat(S->sd, clips, &exists, &is_dir, NULL);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists != 0u) {
        if (is_dir == 0u) {
            return SAL_ERR_STATE; /* a FILE wearing a clip-id name: hostile  */
        }
        (void)memcpy(from, clips, strlen(clips) + 1u);
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        rc = vdog_sd_rename(S->sd, from, to);
        if (rc != VDOG_OK && rc != VDOG_ERR_SD_EXISTS) {
            return rc; /* the tombstone stays: the next boot finishes the job */
        }
        if (rc == VDOG_ERR_SD_EXISTS) {
            /* [R3-10] the archive slot was taken: the move counts as DONE
             * only with the source verifiably gone — otherwise fail closed
             * and keep the tombstone for the next boot.                     */
            uint8_t gone = 0u;

            rc = sal_stat(S->sd, clips, &gone, NULL, NULL);
            if (rc != VDOG_OK) {
                return rc;
            }
            if (gone != 0u) {
                return SAL_ERR_STATE;
            }
        }
    }
    if (orphan == 0u) {
        rc = sal_quarantine_sidecar(S, clip_id, reason, detail, order);
        if (rc != VDOG_OK) {
            return rc;
        }
    }
    /* [R4-6] a quarantine whose ONLY durable claim was the clip's own
     * active.json capture_order must not put that order out of every
     * watermark source while it sits mid-move: HOLD the reservation in
     * the journal BEFORE the intent retires, exactly as the empty-disposal
     * paths do. A crash past this line leaves the order committed even
     * though the rebuild has not run.                                       */
    if (order != NULL && wm != NULL && S->dry_run == 0u) {
        rc = sal_hold_order(S, wm, *order);
        if (rc != VDOG_OK) {
            return rc; /* intent stays; the order is not durable yet       */
        }
    }
    /* The archive plus its sidecar is the durable proof, so the intent that
     * authorised it retires LAST. A crash before this line leaves the
     * tombstone, and the next boot's Phase-1 replay converges on this same
     * state [R1-2].                                                          */
    rc = sal_tomb_path(S, clip_id, to, sizeof(to));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_concat(to, sizeof(to), to, VDOG_SALVAGE_TOMB_SUFFIX);
    if (rc != VDOG_OK) {
        return rc;
    }
    return sal_remove_ok(S->sd, to);
}

static int sal_quarantine_sidecar(sal_t *S, const char *clip_id,
                                  const char *reason, const char *detail,
                                  const uint64_t *order)
{
    char qdir[VDOG_SD_PATH_MAX];
    char path[VDOG_SD_PATH_MAX];
    char text[VDOG_CATALOG_LINE_MAX];
    uint8_t exists = 0u;
    uint32_t n;
    int rc;

    rc = sal_quarantine_dir(S, qdir, sizeof(qdir));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_join(path, sizeof(path), qdir, clip_id);
    if (rc == VDOG_OK) {
        rc = sal_concat(path, sizeof(path), path,
                        VDOG_SALVAGE_SIDECAR_SUFFIX);
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_stat(S->sd, path, &exists, NULL, NULL);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists != 0u) {
        return VDOG_OK; /* already proven: sidecars are never rewritten      */
    }
    n = (uint32_t)snprintf(text, sizeof(text),
                           "{\"v\":1,\"clip_id\":\"%s\",\"reason\":\"%s\","
                           "\"capture_order\":",
                           clip_id, reason);
    if (n >= sizeof(text)) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    if (order != NULL) {
        n += (uint32_t)snprintf(text + n, sizeof(text) - n, "%llu",
                                (unsigned long long)*order);
    } else {
        n += (uint32_t)snprintf(text + n, sizeof(text) - n, "null");
    }
    if (n >= sizeof(text)) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    (void)detail; /* the ratified sidecar grammar carries the reason ONLY */
    {
        const uint32_t crc_at = n; /* the CRC covers ONLY the bytes before it */
        char hex[16];

        n += (uint32_t)snprintf(text + n, sizeof(text) - n, ",\"crc32\":\"");
        if (n >= sizeof(text)) {
            return VDOG_ERR_BUFFER_TOO_SMALL;
        }
        vdog_crc32_to_hex(sal_crc(text, crc_at), hex);
        n += (uint32_t)snprintf(text + n, sizeof(text) - n, "%s\"}\n", hex);
        if (n >= sizeof(text)) {
            return VDOG_ERR_BUFFER_TOO_SMALL;
        }
    }
    return sal_write_atomic(S, path, text, n);
}

/* ---- catalog-root line files, read through the ONE canonical parser ---- */

static int sal_cat_path(sal_t *S, const char *rel, char *out, size_t n)
{
    const int rc = vdog_catalog_rel_path(S->cat, rel, out, n);

    return rc;
}

static int sal_fold_order_cb(void *arg, uint8_t trusted, uint8_t is_reserve,
                             uint64_t order, const vdog_catalog_entry_t *entry,
                             uint8_t *stop)
{
    sal_wm_t *wm = (sal_wm_t *)arg;

    (void)is_reserve;
    (void)entry;
    (void)stop;
    if (trusted != 0u && (wm->have == 0u || order > wm->max_order)) {
        wm->max_order = order;
        wm->have = 1u;
    }
    return VDOG_OK;
}

/* [R8-1] probe fold: same claim, PLUS the "anything untrusted?" fact. A
 * healthy journal costs ONE stream (fold) — the precise damaged/torn
 * classification only runs when this scan saw a line that carries no
 * claim, and it is charged too (a second walk is media work).            */
typedef struct {
    sal_wm_t *wm;
    uint8_t   suspect;
} sal_pf_t;

static int sal_probe_fold_cb(void *arg, uint8_t trusted, uint8_t is_reserve,
                             uint64_t order, const vdog_catalog_entry_t *entry,
                             uint8_t *stop)
{
    sal_pf_t *pf = (sal_pf_t *)arg;

    if (trusted == 0u) {
        pf->suspect = 1u;
    }
    return sal_fold_order_cb(arg == NULL ? NULL : (void *)pf->wm, trusted,
                             is_reserve, order, entry, stop);
}

/* [R1-12][R9-6] A journal scan is charged to the budget, so the pass's cost
 * is bounded by what the caller granted — and scales with the number of
 * WINDOWS it walks, never with the number of clips. [R9-6] The charge is
 * computed from the REAL size of the file that is about to be read:
 *   - the LIVE journal uses the cached size, which every mutation
 *     (append, health-heal, swap-commit) invalidates, so the next scan
 *     re-stats and pays the NEW bytes — a deferred drain after a rebuild
 *     can no longer read a grown journal against a stale bill;
 *   - ARCHIVES and residue (.old/.bak) are stat'd here and billed at
 *     their own size + one window walk: the downstream reader takes no
 *     grant parameter, so this is the ONLY place their work can be paid
 *     for. A large archive on a small grant now stops with BUDGET.        */
static int sal_charge_journal(sal_t *S, const char *path)
{
    const size_t plen = strlen(path);
    const size_t nl = strlen(VDOG_CATALOG_JOURNAL_NAME);
    uint8_t is_journal;
    uint64_t cost;

    if (plen < nl) {
        return VDOG_OK; /* cannot be one of the catalog's line files       */
    }
    is_journal = (memcmp(path + plen - nl, VDOG_CATALOG_JOURNAL_NAME, nl) == 0)
                    ? 1u : 0u;
    if (is_journal != 0u && S->jsize_valid != 0u) {
        cost = (S->journal_bytes != 0ull)
                   ? S->journal_bytes + (uint64_t)SAL_WIN
                   : 1ull; /* an absent/empty journal still costs the open */
    } else {
        uint8_t exists = 0u;
        uint64_t size = 0ull;
        int rc = sal_stat(S->sd, path, &exists, NULL, &size);

        if (rc != VDOG_OK) {
            return rc;
        }
        if (is_journal != 0u) {
            S->journal_bytes = (exists != 0u) ? size : 0ull;
            S->jsize_valid = 1u;
            if (S->sal != NULL) {
                S->sal->journal_state = (exists != 0u) ? 1u : 2u;
            }
        }
        cost = (exists != 0u) ? size + (uint64_t)SAL_WIN : 1ull;
    }
    if (S->budget_left < cost) {
        return VDOG_ERR_SALVAGE_BUDGET;
    }
    S->budget_left -= cost;
    return VDOG_OK;
}

/* [R11-4]/[R12-3] AN APPEND IS NOT FREE. The two FACTS appends
 * (vdog_catalog_append, vdog_catalog.c:2746, and
 * vdog_catalog_append_recovered, :3012) each re-walk the WHOLE journal
 * through the card to dedupe the clip_id before they write a line. The
 * rebuild and the deferred drain call them once per fixation, so an
 * unbilled scan let a pass read the ledger a hundred times on a grant that
 * paid for two reads - the same "grant buys more than it billed" class
 * [R9-5] closed for directory listings. The walk is priced HERE, in front,
 * at exactly the price every other whole-journal read in this file pays
 * (sal_charge_journal: the real bytes plus the open/close window),
 * re-measured per append because the ledger GROWS as it is appended to. A
 * grant that cannot read the ledger cannot write it either: it stops with
 * BUDGET instead of converging on work it never paid for.
 *
 * THE THIRD APPEND SITE IS A DIFFERENT SHAPE. The reservation line goes
 * through vdog_catalog_append_line, which performs NO dedupe walk at all
 * (it opens, stats, probes ONE byte and writes) — so billing it a
 * whole-journal walk bought nothing. Its real work is the torn-tail heal:
 * when the last byte is not '\n' it scans BACKWARD through the whole
 * journal in 512-byte windows before it writes (cat_last_nl_boundary).
 * That scan is charged AT THAT SITE [R12-3], once per call, and only when
 * the pass cannot prove the tail is terminated — billing a clean append a
 * walk it will not take is what pushed the pinned pricing contracts
 * (test_sal_r9_archive_charge_bounded, test_sal_r9_rotate_retry_keeps_slot9)
 * past their honest windows in round 11.                                   */
#ifndef SAL_BILL_APPEND
#define SAL_BILL_APPEND 6u /* bits: 2 publication, 4 row. NOT bit 1: the
                            * raw append_line's cost is the torn-tail
                            * backward scan, charged in sal_journal_append
                            * [R12-3], not a dedupe walk.                   */
#endif

#if SAL_BILL_APPEND
static int sal_bill_append(sal_t *S)
{
    char path[VDOG_SD_PATH_MAX];
    int rc;

    if (S->dry_run != 0u) {
        return VDOG_OK; /* a dry run writes no ledger rows                  */
    }
    rc = sal_cat_path(S, VDOG_CATALOG_JOURNAL_NAME, path, sizeof(path));
    if (rc != VDOG_OK) {
        return rc;
    }
    return sal_charge_journal(S, path);
}
#endif /* SAL_BILL_APPEND */

/* [R13-1] A ledger the bounded heal will not certify is not a hard failure:
 * it is a journal that must be REBUILT from ground truth. All three ledger
 * writes funnel such a refusal (and any other torn-tail
 * VDOG_ERR_CAT_SCAN_INCOMPLETE that still reaches them) through these two
 * lines: keep what has already been verified, record the obligation and
 * PAUSE, so the next call reconciles the ledger before anything else is
 * published. A boot must never end in -114 with a verified clip unjournaled.
 */
static uint8_t sal_tail_refused(int rc)
{
    return (rc == VDOG_ERR_CAT_SCAN_INCOMPLETE) ? 1u : 0u;
}

static int sal_tail_pause(sal_t *S)
{
    if (S->sal != NULL) {
        /* [R14-1] Remember WHAT is being interrupted before the rewind
         * erases it. The reconcile branch has to give that phase back: a
         * refusal inside the tombstone replay stops an intent the card
         * already committed to (a pruned directory still standing, a
         * quarantine move still owed, an order whose reservation never
         * landed), and re-sweeping ACT instead leaves it unfinished while
         * the rebuild puts the pruned clip back in the catalog.           */
        S->sal->resume_phase = S->sal->phase;
        if (S->sal->tail_reconcile == 0u && S->sal->reconcile_left == 0u) {
            /* The probe hands out the rebuild's attempt budget when IT finds
             * a lying ledger; this obligation arises later (at a ledger
             * write), so the refusal has to fund its own rebuild ONCE. A
             * second refusal without an intervening re-sweep does not, so a
             * rebuild that keeps failing still exhausts and fails CLOSED.  */
            S->sal->reconcile_left = SAL_RECONCILE_MAX;
        }
        S->sal->need_reconcile = 1u;
        S->sal->tail_reconcile = 1u;
        /* The ledger has to be replaced BEFORE anything else is written to
         * it: go back to the reconcile phase rather than resuming the phase
         * that just refused, which would pause on the same tail forever. A
         * candidate stopped here has published NOTHING (every caller prepays
         * before its first rename), so rewinding the sweep costs no work.  */
        S->sal->phase = SAL_PH_RECONCILE;
        S->sal->cursor = 0u;
        S->sal->have_key = 0u;
    }
    return VDOG_ERR_SALVAGE_BUDGET;
}

/* [R12-3][R13-2] The torn-tail heal, PAID FOR AND PERFORMED before the pass
 * lets an append near the ledger.
 *
 * What an append owes beyond its own bytes: cat_append_line() stats the
 * ledger, probes the LAST byte, and when that byte is not '\n' (a crash's
 * torn tail) it walks BACKWARD through the whole journal in
 * VDOG_CATALOG_CHUNK windows until it reaches the last terminator
 * (cat_last_nl_boundary, vdog_catalog.c) and truncates back to it. That scan
 * is the sd core's work on the pass's grant and it is invisible to the
 * caller's arithmetic: on a torn 32 KiB ledger it is sixty-four 512-byte
 * reads, and it used to be charged at NOTHING on the two clip append paths
 * [R13-2] — only the raw reservation append prepaid it [R12-3]. The pass now
 * pays for the walk up front at exactly the price every other whole-journal
 * read in this file pays (sal_charge_journal: the real bytes plus one
 * window), and then runs the heal ITSELF (vdog_catalog_journal_heal) under
 * that payment, for two reasons:
 *   - the walk happens inside the charged step, so no append can start it
 *     unpaid, whichever of the three ledger writes comes first; and
 *   - the pass learns BEFORE it publishes anything whether the tail can be
 *     certified at all. A tail past the bound is REFUSED by the heal with
 *     VDOG_ERR_CAT_SCAN_INCOMPLETE and the ledger untouched; *out_reconcile
 *     then tells the caller to send the ledger through bounded journal
 *     reconciliation instead of walking into a refusal after the media has
 *     already been renamed [R13-1].
 * WHAT THE CLEAN CASE PAYS: the four calls of the verdict, and nothing else.
 * Billing a clean append a whole-ledger walk is what pushed
 * test_sal_r9_archive_charge_bounded and test_sal_r9_rotate_retry_keeps_slot9
 * past their honest windows in round 11, so the bytes-plus-window charge
 * fires ONLY when the tail is actually unterminated. The walk is bought ONCE
 * per call: after the first heal the tail is terminated.                    */
static int sal_journal_torn_prepay(sal_t *S, uint8_t *out_reconcile)
{
    char jpath[VDOG_SD_PATH_MAX];
    uint8_t healed = 0u;
    uint8_t terminated = 0u;
    int rc;

    if (out_reconcile != NULL) {
        *out_reconcile = 0u;
    }
    if (S->dry_run != 0u || S->torn_charged != 0u) {
        return VDOG_OK;
    }
    rc = sal_cat_path(S, VDOG_CATALOG_JOURNAL_NAME, jpath, sizeof(jpath));
    if (rc != VDOG_OK) {
        return rc;
    }
    /* THE CHEAP VERDICT, PAID FIRST: four metadata calls, billed before they
     * run (vdog_catalog_journal_tail_ok). This is what makes the
     * accounting PRECISE instead of hopeful: the pass does not ask whether
     * some earlier scan happened to CLASSIFY the tail (the round-12 gate
     * trusted the probe's jp_torn, and a torn tail the stream scan never
     * reported left the walk to run unpaid [R13-2] - the Reviewer measured
     * 32,833 bytes read with 11,299 budget units left and the boot still
     * reporting VDOG_OK). It looks at the ledger.                          */
    if (S->budget_left < SAL_TAIL_PROBE_COST) {
        return VDOG_ERR_SALVAGE_BUDGET;
    }
    S->budget_left -= SAL_TAIL_PROBE_COST;
    rc = vdog_catalog_journal_tail_ok(S->sd, S->cat, &terminated);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (terminated != 0u) {
        S->torn_charged = 1u; /* a clean tail: the walk is NOT owed          */
        return VDOG_OK;
    }
    if (S->sal != NULL) {
        S->sal->jp_torn = 1u; /* now KNOWN, not inferred [R12-4a]            */
    }
    rc = sal_charge_journal(S, jpath);
    if (rc != VDOG_OK) {
        return rc; /* cannot read the ledger, cannot heal it                  */
    }
    S->torn_charged = 1u;
    rc = vdog_catalog_journal_heal(S->sd, S->cat, &healed);
    if (rc == VDOG_ERR_CAT_SCAN_INCOMPLETE) {
        if (out_reconcile != NULL) {
            *out_reconcile = 1u;
        }
        return VDOG_OK;
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    if (healed != 0u) {
        S->jsize_valid = 0u; /* [R9-6] the ledger SHRANK: re-stat next scan   */
        if (S->sal != NULL) {
            S->sal->pass_healed = 1u; /* [R14-3] THIS pass did the truncation,
                                       * and the fact survives its own budget
                                       * resumes (it lives on the session)    */
        }
    }
    return VDOG_OK;
}

static int sal_fold_order(sal_t *S, const char *path, sal_wm_t *wm)
{
    int rc = sal_charge_journal(S, path);

    if (rc != VDOG_OK) {
        return rc;
    }
    return vdog_catalog_scan_lines(S->sd, S->cat, path, sal_fold_order_cb, wm);
}

/* [R12-2] One parking fold with the pass's wallet remembered. Deciding how
 * to park slot 9 folds the durable watermark out of up to three files, each
 * billed at its real bytes + one window (sal_charge_journal). A fold that
 * has already been PAID in THIS rotation answers from the checkpoint and
 * costs NOTHING: without this, a grant that stopped in the second fold
 * re-paid the first on every call, and with three archives of ~700 bytes on
 * a ~2,300-unit grant the pass could never get past the folds it had bought
 * — equal grants livelocked and (pre-[R12-2]) the completed replacement was
 * discarded each time as well. `idx` names the file (0 = slot 9, 1 = the
 * existing park, 2 = the backup); the pair (stage, have) distinguishes "this
 * fold found no order" from "this fold has not run".                      */
static int sal_fold_order_ck(sal_t *S, const char *path, sal_wm_t *wm,
                             unsigned idx)
{
    vdog_salvage_t *ss = S->sal;

    if (ss != NULL && (unsigned)ss->rb_fold_stage > idx) {
        wm->have = (uint8_t)((ss->rb_fold_have >> idx) & 1u);
        wm->max_order = ss->rb_fold_order[idx];
        return VDOG_OK; /* already bought: zero driver calls, zero units     */
    }
    memset(wm, 0, sizeof(*wm));
    {
        const int rc = sal_fold_order(S, path, wm);

        if (rc != VDOG_OK) {
            return rc; /* a grant stop: what was paid for stays paid for     */
        }
    }
    if (ss != NULL) {
        ss->rb_fold_order[idx] = wm->max_order;
        ss->rb_fold_have =
            (uint8_t)((ss->rb_fold_have & ~(1u << idx)) |
                      ((wm->have != 0u) ? (1u << idx) : 0u));
        if ((unsigned)ss->rb_fold_stage <= idx) {
            ss->rb_fold_stage = (uint8_t)(idx + 1u);
        }
    }
    return VDOG_OK;
}

/* The checkpoint describes the files as they stood when it was taken, so it
 * retires before anything moves them, and with a rotation that completed or
 * was discarded.                                                          */
static void sal_fold_ck_reset(sal_t *S)
{
    if (S->sal != NULL) {
        S->sal->rb_fold_stage = 0u;
        S->sal->rb_fold_have = 0u;
        memset(S->sal->rb_fold_order, 0, sizeof(S->sal->rb_fold_order));
    }
}

/* A clip's committed journal row (its whole projection) — the [R1-10]
 * evidence for "is this clip already published, and as WHAT". */
typedef struct {
    uint8_t  found;
    uint64_t order;
    vdog_catalog_entry_t e;
} sal_row_t;

typedef struct {
    const sal_ent_t *ents;   /* the window of clip names being acted on     */
    uint32_t         k;
    sal_row_t       *rows;   /* rows[i] answers for ents[i]                 */
    sal_t           *S;      /* the pass, for the census cache              */
    uint8_t          filling;/* this scan also populates the cache          */
} sal_rows_t;

/* [R2-14] ONE journal census serves the WHOLE sweep: the trusted rows are
 * kept in a fixed name-keyed table and every later window answers from
 * memory — the journal is OPENED once per sweep, not once per window, so
 * a healthy boot scales LINEARLY across any number of clips. Any write
 * the pass itself makes to the journal (append, reservation, rebuild)
 * invalidates the cache; a pathological journal beyond the table forces
 * honest re-scans (never stale answers).                                   */
#define SAL_JROW_MAX 96u /* the embedded DRAM budget for the census
                          * table: the SAME number the device runs, so
                          * the healthy-card tests exercise the SAME
                          * cache regime; a card at Plan §6's census
                          * size overflows it and the [R6-7] latch +
                          * bounded probes own that regime.              */
#define SAL_JROW_PROBE_MAX 8u /* [R6-7] targeted journal probes allowed
                               * per pass once the table overflowed; the
                               * honest full rescan stays beyond them.   */

typedef struct {
    char name[VDOG_SD_NAME_MAX];
    sal_row_t row;
} sal_jrow_t;

static sal_jrow_t g_jrow[SAL_JROW_MAX];

/* [R8-4] the shared scan buffers (g_jrow/g_sel/g_ents) belong to ONE
 * salvage session at a time: the stamp names whose data is inside them
 * right now. A session that PAUSED on budget keeps its derived caches
 * (census, selection, sweep positions, parked listings) ONLY while the
 * stamp still says they are its own data; a foreign session driven in
 * between invalidates every one of them, so a paused pass can never
 * consume another pass' rows or candidates — including dry runs.        */
static vdog_salvage_t *g_sal_data; /* whose data is inside them right now */

static sal_ent_t g_ents[SAL_LIST_MAX * 4u]; /* [R3-11] sweep window; the
                                             * parked partial page lives
                                             * here, so the resume guard
                                             * compares against THIS array */

/* [R9-4] EVERY parked real dir handle is registered here together with the
 * sd it belongs to and the session that parked it. A parked handle must
 * have a release path that does NOT depend on reaching the owning session:
 * that storage may already be abandoned (a stack session left behind, a
 * re-init that drops the flags without closing). sal_park_release() closes
 * through the saved sd pointer, so a foreign session starting on the same
 * card can never be blocked by a dead owner's ancestor handle.            *
 * Slots: 0 = the sweep page cursor (sal->pg_d), 1 = the selection listing
 * (sal->rp_d). A stale mirror (double release) is harmless: vdog_sd
 * validates every handle id/generation against its stamped open-dir
 * ledger and refuses closes it does not recognise.                         */
/* [R7-#5] `reserved` separates the two things a cell can be, and the
 * difference is what closes the leak this round names. A REGISTRATION names
 * an OPEN handle: closing it is a driver op and a refusal keeps it. A
 * RESERVATION names a claim on the slot only - the handle it stands for has
 * not been opened yet - so it closes nothing, steals nothing, and is the
 * reason a refused close can never be the FIRST attempt to register a
 * listing that has nowhere to go. Without it, "the cell is free when I open"
 * was an argument (the local gate) and never a fact the close could rely on:
 * a fresh handle whose close was refused, in a slot a foreign orphan still
 * occupied, was registered nowhere at all.                                  */
static struct {
    vdog_sd_dir_t d;
    vdog_sd_t *sd;
    vdog_salvage_t *owner;
    uint8_t open;
    uint8_t reserved; /* [R7-#5] 1 = a claim, NOT an open handle            */
    /* [R9-#2][R9-#3] the occupancy TOKEN. Every change of hands of this cell
     * - a foreign release, an orphaning, a displacement - bumps it, and a
     * session that parked a listing here remembers the number it got. That
     * is how a displaced owner finds out it no longer holds its handle
     * WITHOUT anyone writing through its pointer: the pointer in `owner` may
     * name storage that has already gone out of scope (a stack session left
     * behind at [R9-4], a harness that freed a struct), so round 8's
     * sal_park_forget(lost, slot) was a write to an unverified address. It
     * is gone; a session asks the registry and clears itself.               */
    uint32_t gen;
} g_sal_park[SAL_PARK_N]; /* slots named by SAL_PARK_* [R9-4][R6-#4]     */

/* [R11-2] A registration is a LEASE, never a silent theft. These cells are
 * the RELEASE ledger for parked REAL dir handles (0 = the sweep page,
 * 1 = the selection listing): a session resumes from its OWN copy of the
 * handle, so an entry that is overwritten without closing leaves (a) a
 * handle nobody can close - the SD single-owner ancestor guard then
 * refuses every rename and remove under that directory for the rest of
 * the boot - and (b) a session happily resuming on a handle the registry
 * no longer owns. Round 10 overwrote blindly. Refusing the park outright
 * was also tried and MEASURED to be wrong: a 2-cell registry then gets
 * held hostage by one abandoned claimant and the pass re-lists its prefix
 * from entry zero on every boot (the pinned convergence contracts stop
 * converging). The rule shipped here: the cell belongs to its SLOT, a
 * session refreshes its own cell in place, and a foreign occupant's cell
 * changes hands ONLY with its handle closed and its occupancy TOKEN bumped.
 * [R9-#3] The bump is how the displaced session finds out. Round 8 told it
 * by writing through `cell->owner` - a pointer this module has no way to
 * verify: [R9-4] exists precisely because that storage may already be gone
 * (a stack session left behind, a harness that freed its struct), so the
 * "kindness" was an unverified write into somebody's memory. Now the
 * registry touches ONLY its own cells and the session asks for itself at
 * sal_park_self_check(), where the pointer being cleared is one the caller
 * demonstrably owns. The displaced session loses the buffered page and
 * re-opens from the key cursor it still owns: one fresh listing, no leaked
 * handle, no resume on a closed handle.                                     */

/* [R6-#4] The owner is a PARAMETER, not a read of S->sal: a face that has no
 * session record for this pass (S->sal == NULL) still has to be able to
 * register what it is holding, and a registration nobody can name is the leak
 * this whole contract exists to prevent. `owner == NULL` therefore means
 * ORPHAN from the moment of registration - askable by every later release.
 *
 * The LOCAL cell overrides the foreign-claim rule: a local enumeration has no
 * resumable state for ANYONE (no cursor field, no buffered page, no key), so
 * an occupant of that cell is anybody's to put down, whoever parked it. The
 * rule round 5 shipped (a live session's registration is untouchable) protects
 * a session's ability to RESUME; there is nothing here to resume, and
 * honouring a foreign live claim would strand the handle this call holds.   */
static int sal_park_note_as(sal_t *S, unsigned slot, const vdog_sd_dir_t *d,
                            vdog_salvage_t *owner)
{
    if (g_sal_park[slot].open != 0u) {
        /* [R7-#5] OUR OWN reservation is not an occupant. It names no open
         * handle, so filling it in place closes nothing, displaces nobody and
         * can never be refused - which is exactly the guarantee the caller
         * needed BEFORE it opened: the handle that a refused close leaves
         * behind already has a registered home.                             */
        if (g_sal_park[slot].reserved != 0u &&
            g_sal_park[slot].sd == S->sd &&
            g_sal_park[slot].owner == owner) {
            g_sal_park[slot].d = *d;
            g_sal_park[slot].reserved = 0u;
            return VDOG_OK;
        }
        if (g_sal_park[slot].owner != owner || slot == SAL_PARK_LOCAL) {
            int crc;

            if (g_sal_park[slot].reserved != 0u) {
                /* [R7-#5] Somebody else's CLAIM, not their handle: there is
                 * nothing open behind it to close, so asking the driver to
                 * close a zeroed handle would be an invented verdict. Take
                 * the slot without a card op. The salvage latch makes a
                 * reservation's lifetime exactly one listing call in this
                 * thread, so no live enumeration can be stolen this way.   */
                g_sal_park[slot].open = 0u;
                g_sal_park[slot].reserved = 0u;
                g_sal_park[slot].owner = NULL;
                ++g_sal_park[slot].gen; /* [R9-#3] the claimant reads THIS   */
            } else {
                crc = vdog_sd_dir_close(g_sal_park[slot].sd,
                                        &g_sal_park[slot].d);
                if (crc != VDOG_OK) {
                    /* [R5-#3] The displaced listing is STILL OPEN, so this
                     * slot is not free to hand over: taking it would forget
                     * the only registration that handle has, which is the
                     * leak this whole contract exists to prevent. It stays
                     * exactly where it is - an ORPHAN if its own session is
                     * gone - and the caller parks nowhere, delivers what it
                     * has, and asks again.                                  */
                    if (vdog_sd_close_is_retryable(g_sal_park[slot].sd,
                                                   crc)) {
                        g_sal_park[slot].owner = NULL; /* askable           */
                        ++g_sal_park[slot].gen; /* [R9-#2][R9-#3] and its
                                                 * token moved on: the session
                                                 * that parked it reads THAT */
                        return crc;
                    }
                    /* [R5-#4] Not retryable: that session is gone and the
                     * ledger with it. Forget it and take the slot.         */
                }
            }
            g_sal_park[slot].open = 0u;
            g_sal_park[slot].reserved = 0u; /* [R7-#5] it is a registration */
            g_sal_park[slot].owner = NULL;
            ++g_sal_park[slot].gen; /* [R9-#3] displaced: nobody resumes     */
        }
    }
    g_sal_park[slot].d = *d;
    g_sal_park[slot].sd = S->sd;
    g_sal_park[slot].owner = owner;
    g_sal_park[slot].open = 1u;
    ++g_sal_park[slot].gen; /* [R9-#2] a NEW occupancy deserves a NEW token  */
    return VDOG_OK;
}

static int sal_park_note(sal_t *S, unsigned slot, const vdog_sd_dir_t *d)
{
    return sal_park_note_as(S, slot, d,
                            (S != NULL) ? S->sal : (vdog_salvage_t *)NULL);
}

static void sal_park_clear_exact(unsigned slot, const vdog_salvage_t *owner,
                                vdog_sd_t *sd, const vdog_sd_dir_t *d)
{
    /* [R7-#5] A registration is cleared by IDENTITY or not at all. Rounds 3
     * through 6 asked "does an owner of this slot exist that I may not
     * disturb", and answered NO for every ORPHAN - so closing the listing in
     * front of me emptied the cell that named somebody else's still-open
     * enumeration, and that handle was nameless from then on: no release, no
     * startup and no retry could ever ask the card about it again, while the
     * live-ancestor rule kept refusing every remove and rename under its
     * directory. The cell may only be emptied by the call that is putting
     * THIS handle down, which means the cell has to name THIS handle: same
     * binding, same handle, and not a reservation (a claim is not a handle
     * and is cleared by sal_park_unreserve, which is the only thing allowed
     * to touch one). Anything else in the slot stays exactly where it is.  */
    if (g_sal_park[slot].open == 0u || g_sal_park[slot].reserved != 0u ||
        g_sal_park[slot].sd != sd ||
        memcmp(&g_sal_park[slot].d, d, sizeof(g_sal_park[slot].d)) != 0) {
        return; /* not my listing's registration: nobody's to clear       */
    }
    if (owner != NULL && g_sal_park[slot].owner != owner &&
        g_sal_park[slot].owner != NULL) {
        return; /* not this session's registration either: leave it alone   */
    }
    g_sal_park[slot].open = 0u;
    g_sal_park[slot].owner = NULL;
}

/* [R10-#1][R10-#2] THE one face that asks the card about an ORPHAN, and it
 * asks ONE cell. An orphan is a listing whose close was once refused and whose
 * name has left the cell (owner == NULL): the only thing that can still
 * happen to it is being put down, and `vdog_sd_dir_close()` is the only door
 * that tells the card. Round 9 gave that face to `sal_park_reserve()`, which
 * covers a pass that wants to ENUMERATE. A pass that wants to MUTATE was
 * still missing it: the cached-page resume at the sweep's head takes neither
 * `sal_page_at()` nor a reserve, so its pre-mutation quiesce asked the card
 * about a listing it owned, correctly found that it owned none, and reported
 * the tree QUIET over an enumeration the driver was still holding. The
 * quarantine rename then walked into the live-directory rule [R4-F3] exists
 * to keep unreachable.                                                       *
 * Three answers, and every caller must honour them:
 *   VDOG_OK                  nothing is live in this cell: it was no orphan,
 *                            the card took it down, or the name in it was
 *                            already dead (below) - the caller may go on;
 *   the card's own refusal   the listing is STILL open and still askable, so
 *                            the caller must NOT go on - but what it RETURNS
 *                            is not this raw code. Both doors put it through
 *                            the ONE translation below ([R11-#1]): a refusal
 *                            is a PAUSE, never a storage fault, because the
 *                            card is still qualified and asking again is an
 *                            instruction with an effect;
 *   the card's PRIMARY error the close FAULTED the binding - every fatal
 *                            driver verdict runs teardown_resources() - so
 *                            the cell is dead as a name and goes, AND the
 *                            fault travels. Swallowing it here is what let a
 *                            session torn down by THIS close re-emerge two
 *                            calls later as VDOG_ERR_SD_NOT_QUALIFIED: a true
 *                            statement about the wrong fact [R10-#2].
 *
 * An already-invalid handle (HANDLE / INVALID_ARG / NO_ENTRY) on a card still
 * QUALIFIED is its own class: the enumeration died with the session that
 * minted it, nothing faulted, so the cell is cleared and the answer is
 * VDOG_OK. Retryable is decided by `vdog_sd_close_is_retryable()`, the ONE
 * predicate [R5-#4] hands every holder of a handle - no second opinion here.
 *
 * `any_owner` carries the LOCAL cell's standing rule [R6-#4] into this face:
 * a local listing is NEVER resumed, so putting it down strands nothing its
 * owner still needs, and the cell is anybody's to settle. The tracked PG/RP
 * cells are the opposite - a session holding a matching cursor intends to
 * RESUME on its handle - so there this face asks only about a cell that has
 * already lost its name (owner == NULL), which is what "orphan" means. */
static int sal_park_orphan_settle(vdog_sd_t *sd, unsigned slot,
                                  uint8_t any_owner)
{
    int crc;

    if (sd == NULL || g_sal_park[slot].open == 0u ||
        g_sal_park[slot].reserved != 0u ||
        (!any_owner && g_sal_park[slot].owner != NULL) ||
        g_sal_park[slot].sd != sd) {
        return VDOG_OK; /* not an orphan on THIS binding: nothing to ask     */
    }
    crc = vdog_sd_dir_close(sd, &g_sal_park[slot].d);
    if (crc == VDOG_OK) {
        g_sal_park[slot].open = 0u;
        g_sal_park[slot].owner = NULL;
        ++g_sal_park[slot].gen; /* [R9-#2] it is DOWN: nobody resumes on it  */
        return VDOG_OK;
    }
    if (vdog_sd_close_is_retryable(sd, crc)) {
        return crc; /* STILL open and still askable: the cell is untouched,
                     * so asking again is an instruction with an effect
                     * [R3-F4] - which is why this is not a forgotten handle */
    }
    /* Not ours to close any more: the handle was freed, or its session was
     * torn down under us. Keeping the cell would keep a live claim on a name
     * no call can ever close, so it goes - and its token moves, so a session
     * still holding a matching cursor distrusts it at its own next look
     * [R9-#2][R9-#3].                                                        */
    g_sal_park[slot].open = 0u;
    g_sal_park[slot].owner = NULL;
    memset(&g_sal_park[slot].d, 0, sizeof(g_sal_park[slot].d));
    ++g_sal_park[slot].gen;
    return (vdog_sd_state(sd) == VDOG_SD_QUALIFIED) ? VDOG_OK : crc;
}

/* [R11-#1] The ONE translation of an orphan-settle answer into what a CALLER
 * returns, and both doors read it: `sal_park_reserve()` (round 9 gave the
 * reserve door this shape) and the pre-mutation quiesce `sal_page_close()`
 * (round 10 gave the door, round 11 gives it the same answer).
 *
 *   cell still open    the card REFUSED, and refused only: the binding is
 *                      still QUALIFIED, the enumeration is still askable, so
 *                      this is the SAME pause a grant stop is. A pass that
 *                      is told "come back later" answers
 *                      VDOG_ERR_SALVAGE_BUDGET; a pass handed the raw driver
 *                      code instead is read by sal_finish_report() as
 *                      VDOG_SALVAGE_VERDICT_STORAGE_FAULT with needs_format
 *                      set - an operator told to format a card whose only
 *                      fault was one grumble at one close, on a resume path
 *                      where a fresh grant genuinely can succeed;
 *   cell gone, rc != 0 the close FAULTED the binding: that is the news, and
 *                      it travels verbatim [R10-#2].
 *
 * Deciding it off the CELL rather than the code is deliberate: "still open"
 * is the fact that matters (still askable, so asking again has an effect),
 * and vdog_sd_close_is_retryable() remains the only opinion about WHY.     */
static int sal_park_orphan_pause(unsigned slot, int orc)
{
    if (orc == VDOG_OK) {
        return VDOG_OK; /* down, or nothing to ask                            */
    }
    return (g_sal_park[slot].open != 0u) ? VDOG_ERR_SALVAGE_BUDGET
                                        : orc; /* paused / the fault travels */
}

/* [R7-#5] Claim the cell a listing is ABOUT to occupy, before the driver is
 * asked for the handle. That ordering is the whole fix for the second half of
 * the finding: a refused close used to be the FIRST attempt to register a
 * fresh handle, in a slot that could already be held by a foreign orphan whose
 * own close had been refused - so the note was refused, the close was refused,
 * and the new handle ended up named nowhere but a caller's stack. A claim
 * costs no card op, cannot be refused by another session's open handle (it is
 * not competing with one), and gives `sal_park_note_as` an in-place home for
 * the handle if the card will not take it down.
 *
 * The claim is held for exactly one listing call in this thread (the salvage
 * latch [R11-2b] makes two enumerations impossible at once), so it can never
 * strand a slot: every exit of a reserving function either fills the claim
 * with a real handle, or empties it with sal_park_unreserve(). */
static int sal_park_reserve(sal_t *S, unsigned slot, vdog_salvage_t *owner)
{
    /* [R9-#2] Ask the registry about MY OWN cursor before anything else. A
     * pass whose parked listing was taken by foreign hands still has its
     * pg_open/rp_open standing (the registry no longer writes there), so
     * without this look it would either resume a handle the driver has
     * closed or compete for a cell it no longer owns - and the answer to
     * this function is BUDGET, which is exactly the stall round 9 names:
     * the pass that parked the listing could never get back to it.       */
    sal_park_self_check(owner, S->sd, slot);
    if (g_sal_park[slot].open == 0u) {
        memset(&g_sal_park[slot].d, 0, sizeof(g_sal_park[slot].d));
        g_sal_park[slot].sd = S->sd;
        g_sal_park[slot].owner = owner;
        g_sal_park[slot].open = 1u;
        g_sal_park[slot].reserved = 1u;
        ++g_sal_park[slot].gen; /* [R9-#2] a fresh occupancy                */
        return VDOG_OK;
    }
    if (g_sal_park[slot].reserved != 0u && g_sal_park[slot].sd == S->sd &&
        g_sal_park[slot].owner == owner) {
        return VDOG_OK; /* THIS call already holds it: asking twice is free  */
    }
    /* [R9-#2] An ORPHAN - open, nobody's - is not a reason to stall. It is a
     * listing some close was once refused, and the ONLY thing that can still
     * happen to it is being put down. Round 8 made the caller wait for a
     * FOREIGN release: A parked a listing, B's handover close was refused,
     * and A's own retry then met BUDGET from its own cell and could not
     * converge until some later boot happened to run a release-ALL. The
     * pass that owns the listing asks the card HERE - its own retry, no
     * unrelated init(), no dependence on another session showing up. A
     * refusal still keeps the registration (close-only and askable) and
     * pauses this pass; a success or a verdict that cannot be retried frees
     * the cell, and this call continues into a fresh listing from the key
     * cursor the pass still holds.                                        */
    if (g_sal_park[slot].owner == NULL) {
        if (g_sal_park[slot].reserved != 0u) {
            g_sal_park[slot].open = 0u; /* a claim names no handle          */
            g_sal_park[slot].reserved = 0u;
            ++g_sal_park[slot].gen;
        } else {
            /* [R9-#2][R10-#2] Ask the card through the ONE orphan face, and
             * KEEP its answer. Round 9's first draft treated every
             * non-retryable close as a success, which is right about the
             * cell and wrong about the card: a close that FAULTED the
             * binding had just torn the session down, and the open below
             * would then have answered VDOG_ERR_SD_NOT_QUALIFIED two calls
             * later - so the pass reported the aftermath instead of the
             * fault. The cell is cleared either way; the fault travels.    */
            /* [R11-#1] The same TWO lines the quiesce runs, from the same
             * function: round 9 grew this door's copy of the rule and round
             * 10 grew a second copy at the mutation door, and the two drifted
             * apart in exactly the way copies do. There is now one
             * translation, and a door cannot have it wrong on its own.     */
            const int orc = sal_park_orphan_pause(
                slot, sal_park_orphan_settle(S->sd, slot,
                                             (slot == SAL_PARK_LOCAL) ? 1u
                                                                      : 0u));

            if (orc != VDOG_OK) {
                return orc; /* paused, or the binding's own fault           */
            }
        }
        memset(&g_sal_park[slot].d, 0, sizeof(g_sal_park[slot].d));
        g_sal_park[slot].sd = S->sd;
        g_sal_park[slot].owner = owner;
        g_sal_park[slot].open = 1u;
        g_sal_park[slot].reserved = 1u;
        ++g_sal_park[slot].gen; /* [R9-#2] and it is MINE from here on       */
        return VDOG_OK;
    }
    /* Somebody else's open listing owns this slot. Failing closed is the
     * honest answer - the same rule sal_local_gate() has always run for the
     * LOCAL cell - and reaching it at all means the startup release was
     * refused, which refuses this pass before it ever enumerates [R5-#4].   */
    return VDOG_ERR_SALVAGE_BUDGET;
}

/* Give back a claim this call made and never filled. Identity-matched like
 * the clear, so a foreign claim is never emptied by the wrong hands.       */
static void sal_park_unreserve(sal_t *S, unsigned slot,
                              vdog_salvage_t *owner)
{
    if (g_sal_park[slot].open != 0u && g_sal_park[slot].reserved != 0u &&
        g_sal_park[slot].sd == S->sd && g_sal_park[slot].owner == owner) {
        g_sal_park[slot].open = 0u;
        g_sal_park[slot].reserved = 0u;
        g_sal_park[slot].owner = NULL;
    }
}

/* [R9-#2] A claim and its token are ONE fact: every face that raises a
 * session's parked-open flag calls this in the same breath, so a flag of 1
 * always means "I hold the listing the registry named at THIS number". The
 * LOCAL cell carries no cursor and is never resumed, so it has nothing to
 * stamp and no look to make [R6-#4].                                        */
static void sal_park_stamp(vdog_salvage_t *me, unsigned slot)
{
    if (me == NULL) {
        return; /* no record: the registry alone names this handle [R6-#4]  */
    }
    if (slot == SAL_PARK_PG) {
        me->pg_gen = g_sal_park[SAL_PARK_PG].gen;
    } else if (slot == SAL_PARK_RP) {
        me->rp_gen = g_sal_park[SAL_PARK_RP].gen;
    }
}

/* [R9-#2][R9-#3] The displaced session asks the registry for ITSELF - the
 * replacement for round 8's sal_park_forget(lost, slot), which wrote through
 * a pointer this module cannot verify. `owner` in a cell is a NAME, and a
 * name is not a right to write: [R9-4] exists because that storage may be
 * somebody's stack that has already unwound, or a harness's struct that has
 * already been freed. So the release side now only bumps the cell's token,
 * and the ONLY code that ever clears a session's parked cursor is code that
 * was handed that session by its own owner.
 *
 * What a match means: the cell is open, it is a REGISTRATION (a claim names
 * no handle), it still names ME, on the card I am talking to, and at the
 * token I parked at. Anything else - a foreign release, an orphaning, a
 * displacement, a remount - and I have no listing: my flags go, and the
 * name/key cursors deliberately SURVIVE, because they are positions in a
 * listing and not handles. Wiping those is what made a pass re-list its
 * prefix from entry zero on every boot, and the convergence contracts then
 * never converged. Losing a buffered page costs one fresh listing from a
 * cursor the pass still owns; it never costs an entry (already-acted entries
 * answer from the candidate table, [R2-4]).
 *
 * WHY THE TOKEN AND NOT THE BYTES. The handle is not an identity, it is a
 * POSITION: the driver advances the copy it was handed on every read, so a
 * parked cursor's bytes stop matching the cell's the first time the pass
 * consumes an entry. Comparing them would distrust a listing the card still
 * holds behind me - and the price of that is not a wrong answer, it is the
 * whole page re-walked on every resume, which is the quadratic census [R6-7]
 * exists to prevent (MEASURED: with the comparison in, one pinned rebuild
 * pose goes from 17.9 s to 519 s for the same verdict). Identity is the
 * token's job, and the token is bumped by every face that changes the
 * cell's hands.                                                              */
static void sal_park_self_check(vdog_salvage_t *me, vdog_sd_t *sd,
                                unsigned slot)
{
    if (me == NULL || sd == NULL || slot == SAL_PARK_LOCAL) {
        return; /* [R6-#4] a local listing owns no resume state to check:
                 * its handle is the whole of its registration              */
    }
    if (slot == SAL_PARK_PG) {
        if (me->pg_open == 0u) {
            return;
        }
        if (g_sal_park[slot].open != 0u && g_sal_park[slot].reserved == 0u &&
            g_sal_park[slot].owner == me && g_sal_park[slot].sd == sd &&
            g_sal_park[slot].gen == me->pg_gen) {
            return; /* still MY listing at MY token: the resume may run     */
        }
        me->pg_open = 0u;
        me->pg_inpage = 0u;
        me->pg_kept = 0u;
        me->pg_past = 0u;
        me->pg_mode = 0u;
        return;
    }
    if (me->rp_open == 0u) {
        return;
    }
    if (g_sal_park[slot].open != 0u && g_sal_park[slot].reserved == 0u &&
        g_sal_park[slot].owner == me && g_sal_park[slot].sd == sd &&
        g_sal_park[slot].gen == me->rp_gen) {
        return;
    }
    me->rp_open = 0u;
}

/* Explicit release path [R9-4]: close every parked handle still open for
 * `owner` (NULL = ANY owner, the abandonment path). Idempotent.
 *
 * [R4-F3] ONE directory-close contract for the whole stage, and this is the
 * release door of it: the card's answer is the point of the call, so it is
 * ANSWERED. vdog_sd keeps its ledger slot on a refused close precisely so
 * that "put this down" stays an instruction with an effect - a release that
 * cleared the registration anyway made the close UNASKABLE: the listing stayed
 * live in the driver, the module no longer knew it existed, no later call could
 * name the handle, and the live-ancestor guard refused every remove and rename
 * under that directory for the rest of the mount (quarantine, disposal and
 * rotation all decline to claim a mutation they could not perform). So a
 * refusal keeps the registration, with its owner cleared: an ORPHAN that
 * every later bring-up asks again - including the pass that parked it, whose
 * own reserve now settles an ownerless cell ([R9-#2]; the parent had no such
 * branch, so a pass that had been refused its close paused until somebody
 * else ran a fresh boot it did not owe). And the cell's TOKEN moves on
 * [R9-#2][R9-#3]: this function never touches the session's storage, because
 * `owner` here is only a NAME, and a name is not a right to write - the
 * session that parked the listing reads the cell for itself and clears its
 * own cursor (sal_park_self_check). VDOG_OK means every handle this call was
 * asked to put down IS down.                                              */
/* [R6-#4] A LOCAL enumeration - the one a census opens into a function-scope
 * variable and closes on its way out - has no owner field, no park cell of
 * its own and no cursor. Round 5 gave the TRACKED handles a close whose
 * refusal stays askable and left the local ones raw, so a bounded refusal
 * there left the driver holding an enumeration whose only copy had just gone
 * out of scope. Nothing could ever name it again: the live-ancestor rule then
 * refuses every remove and rename under that directory for the rest of the
 * mount (quarantine, disposal and rotation all decline to claim a mutation
 * they could not perform) - and a census is exactly what runs before all
 * three.
 *
 * What makes the leak impossible rather than unlikely: a LOCAL cell that is
 * OCCUPied blocks every new local open (sal_local_gate), so at most ONE
 * un-closed local listing exists at a time, and its close stays askable by
 * any later release - the next census's, the next startup's, the next
 * boot's.                                                                  */
static int sal_local_close(sal_t *S, const vdog_sd_dir_t *held)
{
    const int rc = vdog_sd_dir_close(S->sd, held);
    const vdog_salvage_t *me = (S != NULL) ? S->sal : (vdog_salvage_t *)NULL;

    if (rc == VDOG_OK) {
        /* [R7-#5] Nothing is open any more, so both shapes of this call's
         * record go: the CLAIM this listing reserved, and - if an earlier
         * refusal had already filled it - the registration naming exactly
         * this handle. Neither is ever taken from another listing's hands.  */
        sal_park_clear_exact(SAL_PARK_LOCAL, me, S->sd, held);
        sal_park_unreserve(S, SAL_PARK_LOCAL, S->sal);
        return VDOG_OK;
    }
    if (!vdog_sd_close_is_retryable(S->sd, rc)) {
        sal_park_clear_exact(SAL_PARK_LOCAL, me, S->sd, held);
        sal_park_unreserve(S, SAL_PARK_LOCAL, S->sal);
        return rc; /* [R5-#4] that session is gone and its ledger with it:
                    * the claim names a slot no call can close, so nothing of
                    * ours is kept                                          */
    }
    /* [R7-#5] The card kept it: the claim this listing reserved BECOMES the
     * registration in place (sal_park_note_as recognises our own claim and
     * fills it without competing with anyone), so the handle the driver is
     * still holding is named by the registry from this instant on. Before
     * this round the note could be REFUSED by a foreign orphan already in the
     * cell, and the fresh handle then existed only in a caller's stack.    */
    (void)sal_park_note(S, SAL_PARK_LOCAL, held);
    /* sal_local_gate() guaranteed the cell was free, so the park cannot be
     * refused here; if it ever is, the card's answer still travels back and
     * this census fails - a refusal is never reported as a close.          */
    return rc;
}

/* [R6-#4] Ask for the right to open a LOCAL listing: if the card still holds
 * one it refused earlier, that close is asked again HERE - so the retry has
 * an effect - and the census is refused until the tree is quiet. Failing
 * closed is the honest direction: a pass that cannot name its own open
 * handles claims nothing.                                                  *
 * [R12-#1] WHAT that refusal ANSWERS, now the same in both doors. This very
 * cell is settled and translated by the pre-mutation quiesce
 * (sal_page_close -> sal_park_orphan_settle + sal_park_orphan_pause), which
 * has answered a close the card only REFUSED as VDOG_ERR_SALVAGE_BUDGET -
 * the same pause a grant stop is, ask again - ever since rounds 9 to 11.
 * This door returned sal_park_release()'s card code VERBATIM instead, so one
 * fact about one cell answered two ways inside one module: the mutation
 * waited politely while the census beside it was sorted by
 * sal_finish_report() into VDOG_SALVAGE_VERDICT_STORAGE_FAULT with
 * needs_format set - an operator told to FORMAT a QUALIFIED, healthy card
 * because it grumbled once at one close, on a path where the very next boot
 * succeeds. Same question, same face, same answer. A close that FAULTS the
 * binding still travels verbatim [R10-#2], and a cell this binding does not
 * own is still answered by the sweep below, as it always has been.
 *
 * MEASURED, AND DISCLOSED TO THE LEAD (round 12): on the shipped paths this
 * ask is never the DECIDING face. A pass that resumes with a refused LOCAL
 * close meets the pre-mutation quiesce (sal_page_close, which asks this cell
 * with the same face) or reaches sal_park_reserve(SAL_PARK_LOCAL) one line
 * later, and both carry the same ONE translation; re-pointing this return at
 * a unique code left such a resume at VDOG_ERR_SALVAGE_BUDGET, i.e. the door
 * did not answer. It is kept because a door that opens a listing must fail
 * closed on ITS OWN facts rather than assume a neighbour will notice, not
 * because a pose can tell the two doors apart. */
static int sal_local_gate(sal_t *S)
{
    int rc;

    /* [R6-#4] The door's own standing rule, UNCHANGED: a census with nothing
     * of its own in the way asks the card nothing and disturbs no tracked
     * cell. Only when THIS cell holds the refused listing does the door have
     * a fact to answer - and then it answers it the way the other door does. */
    if (g_sal_park[SAL_PARK_LOCAL].open == 0u) {
        return VDOG_OK;
    }
    /* [R6-#4] the LOCAL cell has NO owner by construction (sal_park_note_as
     * files it orphan), so settling it is anybody's call: any_owner = 1.    */
    rc = sal_park_orphan_pause(
        SAL_PARK_LOCAL, sal_park_orphan_settle(S->sd, SAL_PARK_LOCAL, 1u));
    if (rc != VDOG_OK) {
        return rc; /* paused, or the fault the close itself caused          */
    }
    return sal_park_release(NULL); /* the OTHER cells, exactly as this door
                                    * has always put them down [R6-#4]      */
}

static int sal_park_release(const vdog_salvage_t *owner)
{
    int rc = VDOG_OK;
    unsigned i;

    for (i = 0u; i < SAL_PARK_N; ++i) {
        if (g_sal_park[i].open != 0u && g_sal_park[i].reserved != 0u) {
            /* [R7-#5] A CLAIM is not a listing: no handle has been opened
             * behind it, so there is nothing to ask the card about and
             * nothing an ancestor rule can be guarding. Dropping the claim
             * costs a caller its slot, never a driver its enumeration - and
             * a reservation cannot be mid-listing while this runs, because
             * the salvage latch admits one pass at a time and a claim lives
             * exactly as long as the listing call that made it.            */
            g_sal_park[i].open = 0u;
            g_sal_park[i].reserved = 0u;
            g_sal_park[i].owner = NULL;
            ++g_sal_park[i].gen; /* [R9-#3] its claimant reads THIS, not a
                                  * write through a pointer it never gave    */
            continue;
        }
        /* A live session's registration belongs to that session and to
         * nobody else [R12-1]. An ORPHAN - a listing the card refused to
         * take down when its own session released it - has no session left
         * to protect, and the only thing that can still happen to it is
         * being put down: every release therefore asks the card again about
         * one, whoever calls.                                              *
         * [R6-#4] The LOCAL cell is in that class even while its owner is
         * live: a local listing is never resumed, so putting it down strands
         * nothing its owner still needs.                                   *
         * [R9-#3] `owner` is COMPARED here and NEVER DEREFERENCED. Every
         * branch below changes only the cell, and each one bumps its token:
         * that is how the session that parked the listing learns it no
         * longer holds it, at its own next look (sal_park_self_check).
         * Round 8 did the same telling by writing through the name in the
         * cell - three sites here and three in sal_park_note_as() - which
         * was a store to an address this module cannot check: the whole
         * reason the registry carries an `sd` and an `owner` at all [R9-4]
         * is that the session behind a parked listing may already be gone. */
        if (g_sal_park[i].open != 0u &&
            (owner == NULL || i == SAL_PARK_LOCAL ||
             g_sal_park[i].owner == owner ||
             g_sal_park[i].owner == NULL)) {
            const int crc = vdog_sd_dir_close(g_sal_park[i].sd,
                                              &g_sal_park[i].d);

            if (crc != VDOG_OK) {
                if (!vdog_sd_close_is_retryable(g_sal_park[i].sd, crc)) {
                    /* [R5-#4] The session that owned this listing is gone
                     * (or the handle came from an earlier one): the claim
                     * can never succeed, not now and not after a remount,
                     * so it goes now rather than refusing every release for
                     * the rest of the boot. A BOUNDED refusal still keeps
                     * the orphan: that close is askable.                   */
                    g_sal_park[i].open = 0u;
                    g_sal_park[i].owner = NULL;
                } else {
                    /* [R8-#2][R9-#2] An ORPHAN must never be made in
                     * silence. Round 8's answer was to write to the parked
                     * session; the finding here is that the parked session's
                     * storage is exactly what this module may not touch. The
                     * token is the same telling with no address involved.
                     * Without EITHER telling the displaced pass keeps a
                     * matching cursor, the resume guard at sal_page_at()
                     * only checks mode, dir and key - and the pass dies on
                     * VDOG_ERR_SD_HANDLE resuming a handle the driver has
                     * already closed. With the bump it re-lists once from
                     * the key cursor it still owns [R11-2].               */
                    g_sal_park[i].owner = NULL; /* orphan: open, retryable */
                }
                ++g_sal_park[i].gen; /* [R9-#2] whoever the owner was       */
                if (rc == VDOG_OK) {
                    rc = crc; /* the card's own answer, verbatim            */
                }
                continue;
            }
            g_sal_park[i].open = 0u;
            g_sal_park[i].owner = NULL;
            ++g_sal_park[i].gen; /* [R9-#2] the handle is DOWN: whoever was
                                  * holding it must not resume on it         */
        }
    }
    return rc;
}

static int sal_rows_cb(void *arg, uint8_t trusted, uint8_t is_reserve,
                       uint64_t order, const vdog_catalog_entry_t *entry,
                       uint8_t *stop)
{
    sal_rows_t *s = (sal_rows_t *)arg;
    uint32_t i;

    (void)stop; /* the LAST trusted line for an id is the authoritative one  */
    if (trusted == 0u || is_reserve != 0u) {
        return VDOG_OK;
    }
    if (s->filling != 0u) {
        sal_jrow_t *slot = NULL;

        for (i = 0u; i < s->S->sal->census_n; ++i) {
            if (strcmp(g_jrow[i].name, entry->clip_id) == 0) {
                slot = &g_jrow[i]; /* the LAST trusted line wins            */
                break;
            }
        }
        if (slot == NULL) {
            if (s->S->sal->census_n >= SAL_JROW_MAX) {
                s->S->sal->census_overflow = 1u; /* beyond the table: rescan, never
                                           * serve a partial census          */
            } else {
                slot = &g_jrow[s->S->sal->census_n++];
                (void)strncpy(slot->name, entry->clip_id,
                              sizeof(slot->name) - 1u);
                slot->name[sizeof(slot->name) - 1u] = '\0';
            }
        }
        if (slot != NULL) {
            slot->row.found = 1u;
            slot->row.order = order;
            slot->row.e = *entry;
        }
    }
    for (i = 0u; i < s->k; ++i) {
        if (strcmp(s->ents[i].name, entry->clip_id) == 0) {
            s->rows[i].found = 1u;
            s->rows[i].order = order;
            s->rows[i].e = *entry;
        }
    }
    return VDOG_OK;
}

/* [R1-12] ONE journal scan answers the row question for EVERY name in the
 * window: a pass costs a scan per window of clips, never a scan per clip,
 * and the memory is the fixed row table (O(1) in the number of clips).    */
static int sal_rows_scan(sal_t *S, const sal_ent_t *ents, uint32_t k,
                         sal_row_t *rows)
{
    char path[VDOG_SD_PATH_MAX];
    sal_rows_t scan;
    uint32_t i;
    int rc;

    for (i = 0u; i < k; ++i) {
        memset(&rows[i], 0, sizeof(rows[i]));
    }
    if (S->rep->journal_exists == 0u &&
        (S->sal == NULL || S->sal->journal_state != 1u)) {
        /* [R5-2] the fact lives on the INSTANCE across a phase resume:
         * the probe ran in an EARLIER phase and the per-call report was
         * re-zeroed — an unknown journal must never answer "absent".     */
        return VDOG_OK; /* nothing journalled: every window row is absent   */
    }
    if (S->sal->census_valid != 0u) {
        /* [R2-14] cache hit: the census answers WITHOUT opening the card —
         * the journal's read cost is O(journal), never O(windows).         */
        uint32_t j;
        uint8_t miss = 0u;

        for (i = 0u; i < k; ++i) {
            uint8_t hit = 0u;

            for (j = 0u; j < S->sal->census_n; ++j) {
                if (strcmp(g_jrow[j].name, ents[i].name) == 0) {
                    rows[i] = g_jrow[j].row;
                    hit = 1u;
                    break;
                }
            }
            if (hit == 0u && S->sal->census_overflow != 0u) {
                miss = 1u; /* uncached row: only THEN may the journal walk */
            }
        }
        if (S->sal->census_overflow == 0u || miss == 0u) {
            return VDOG_OK; /* [R6-7] a LATCHED overflow never re-opens   *
                             * the journal for cached names: one walk per  *
                             * pass, not per window.                        */
        }
        if (S->sal != NULL && S->sal->jprobe_left != 0u) {
            /* [R6-7] ONE targeted walk for the uncached names of THIS
             * window, budgeted per pass — never a full rescan per window. */
            --S->sal->jprobe_left;
            rc = sal_cat_path(S, VDOG_CATALOG_JOURNAL_NAME, path,
                              sizeof(path));
            if (rc != VDOG_OK) {
                return rc;
            }
            rc = sal_charge_journal(S, path);
            if (rc != VDOG_OK) {
                return rc;
            }
            scan.ents = ents;
            scan.k = k;
            scan.rows = rows;
            scan.S = S;
            scan.filling = 0u; /* the cached table stays: probe answers    */
            return vdog_catalog_scan_lines(S->sd, S->cat, path,
                                           sal_rows_cb, &scan);
        }
        /* probe budget spent: the honest full census rescan follows      */
    }
    rc = sal_cat_path(S, VDOG_CATALOG_JOURNAL_NAME, path, sizeof(path));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_charge_journal(S, path);
    if (rc != VDOG_OK) {
        return rc;
    }
    S->sal->census_n = 0u;
    scan.ents = ents;
    scan.k = k;
    scan.rows = rows;
    scan.S = S;
    /* [R8-7] refill ALWAYS — under the overflow latch too. Clearing the
     * table AND disabling refill made every later cached window re-walk
     * the journal: the table is rebuilt fresh, the cb re-latches
     * overflow itself once it is beyond capacity, and the cached prefix
     * keeps serving the rest of the pass.                                 */
    scan.filling = 1u;
    rc = vdog_catalog_scan_lines(S->sd, S->cat, path, sal_rows_cb, &scan);
    if (rc == VDOG_OK) {
        S->sal->census_valid = 1u; /* [R6-7] latch the overflow scan too: the
                             * table (capped) plus the overflow fact serve
                             * every later cached window of this pass.    */
    }
    return rc;
}

/* Does a trusted row exist for this clip at all? (One pass, no copy.) */
typedef struct {
    const char *want;
    uint8_t     found;
} sal_known_t;



/* [R2-4][R2-6] One bounded window of a directory's entries, RESUMED AFTER
 * the named key — never a raw index offset, which silently SKIPS entries
 * when the pass itself removes directories under the cursor mid-sweep.
 * `*missed` reports that the parked key is no longer in the listing (the
 * caller restarts from the top; the operation is idempotent, so a restart
 * costs work, never correctness); `*ended`, when given, reports that the
 * scan ran to the end of the listing AFTER the key and COLLECTED EVERYTHING
 * past it — the only honest "fully seen" answer. The skipped prefix that
 * reaches the key is counted separately from `after`, the entries past it:
 * conflating the two lets a directory merely LARGER than the window report
 * "never ended" and starve the caller in a rescan loop.                    */
static int sal_page_at(sal_t *S, const char *dir, sal_ent_t *ents,
                       uint32_t cap, const char *key, uint8_t have,
                       uint32_t *n_out, uint32_t *total_out, uint8_t *missed,
                       uint8_t *ended, uint8_t stop_early, uint8_t mode)
{
    vdog_sd_dir_t freshd;
    vdog_sd_dir_t *d;
    uint32_t kept = 0u, total = 0u, after = 0u;
    uint8_t past = (have == 0u) ? 1u : 0u;
    uint8_t resume = 0u;
    uint8_t eof = 0u;
    char last[VDOG_SD_NAME_MAX]; /* [R7-7] last entry the driver RETURNED   */
    int rc;
    uint8_t park_ok = 1u; /* [R11-2] 0 = no registry cell was available    */

    last[0] = '\0';

    *n_out = 0u;
    *total_out = 0u;
    *missed = 0u;
    if (ended != NULL) {
        *ended = 0u;
    }
    /* [R9-#2] Ask the registry whether the listing I believe I parked is
     * STILL mine before a byte of it is consumed. A foreign release, an
     * orphaning or a displacement bumps the cell's token, and this is the
     * one place that can act on the answer without touching anybody else's
     * storage: the cursor being cleared here belongs to the pass that is
     * asking. A pass that no longer holds its handle loses the buffered
     * page and re-lists once from the key cursor it still owns.           */
    sal_park_self_check(S->sal, S->sd, SAL_PARK_PG);
    /* [R6-7] A resumable sweep CONTINUES its parked dir handle: walking
     * the previous prefix again on every page made the healthy census
     * quadratic (Plan §6 wants ONE listing pass). The cursor is retired
     * by every directory mutation (sal_page_close), so what it resumes
     * past is exactly what this pass has already read.                    *
     * [R9-1] TWO park kinds, matched by the caller's cursor key:
     *   - PARTIAL PAGE (pg_inpage): the listing stopped mid-page on
     *     budget. Nothing of the page was processed yet, so the caller
     *     retries with its ORIGINAL cursor key (unchanged until entries
     *     are marked) — that key is what the park stored, NOT the last
     *     name the driver read, and the buffered entries (g_ents up to
     *     pg_kept) continue onward. No prefix re-walk, no skipped entry.
     *   - DELIVERED PAGE: the window filled and was processed; the park
     *     stores the LAST PROCESSED name, which the caller's cursor
     *     convention makes the next incoming key.                        *
     * The partial-page park may only be consumed by the SAME buffer that
     * holds the buffered entries (g_ents), so a foreign sweep can never
     * resume into someone else's half-page. Mode tokens keep harvest,
     * act and tombstone listings from resuming each other.               */
    if (S->sal != NULL && S->sal->pg_open != 0u &&
        S->sal->pg_mode == mode && strcmp(S->sal->pg_dir, dir) == 0 &&
        ents == g_ents &&
        ((S->sal->pg_inpage != 0u)
             ? ((have == 0u) ? (S->sal->pg_key[0] == '\0')
                             : (strcmp(S->sal->pg_key, key) == 0))
             : (have != 0u && strcmp(S->sal->pg_key, key) == 0))) {
        resume = 1u;
        d = &S->sal->pg_d;
        past = S->sal->pg_past;
        total = S->sal->pg_total;
        after = S->sal->pg_after;
        kept = (S->sal->pg_inpage != 0u) ? S->sal->pg_kept : 0u;
        last[0] = '\0';
    } else {
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_page_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        /* [R7-#5] The claim comes BEFORE the open. Every exit this listing
         * can take either parks the handle (sal_park_note, which fills OUR
         * claim in place) or puts it down through the contract - and a close
         * the card refused must land its handle in the registry, which used
         * to be an act this function could lose: with a foreign orphan in the
         * cell the note was refused, and `freshd` - a local - was the only
         * place the driver's live enumeration was named.                   */
        rc = sal_park_reserve(S, SAL_PARK_PG, S->sal);
        if (rc != VDOG_OK) {
            return rc;
        }
        memset(&freshd, 0, sizeof(freshd));
        rc = vdog_sd_dir_open(S->sd, dir, &freshd);
        if (rc == VDOG_ERR_SD_NO_ENTRY || rc == VDOG_ERR_SD_NOT_FOUND) {
            sal_park_unreserve(S, SAL_PARK_PG, S->sal); /* never opened      */
            if (ended != NULL && have == 0u) {
                *ended = 1u; /* nothing there at all: fully seen            */
            }
            return VDOG_OK;
        }
        if (rc != VDOG_OK) {
            sal_park_unreserve(S, SAL_PARK_PG, S->sal); /* nothing was opened */
            return rc;
        }
        d = &freshd;
    }
    for (;;) {
        vdog_sd_dirent_t de;
        uint8_t found = 0u;

        /* [R6-7] every public dir_read — filtered raw entries AND the EOF
         * call — is reserved from the grant BEFORE the driver runs.       */
        rc = sal_bill_dir_read(S, d, &de, &found);
        if (rc == VDOG_ERR_SALVAGE_BUDGET) {
            /* [R8-3]/[R9-1] PARK, don't discard. The partial page keeps
             * the caller's ORIGINAL cursor key (it has processed none of
             * this page yet, so that key is still its cursor) plus the
             * buffered count: the retry with the same key continues the
             * parked handle at the driver position and fills g_ents on
             * from pg_kept — forward progress without prefix re-reads
             * and without skipping a single entry.                        */
            if (S->sal != NULL) {
                if (resume == 0u) {
                    S->sal->pg_d = freshd;
                    if (sal_park_note(S, SAL_PARK_PG, &freshd) != VDOG_OK) {
                        /* [R11-2] Both registry cells belong to OTHER
                         * sessions: an unregistered handle may never stay
                         * open (nothing could ever close it), so it asks to
                         * close HERE and the next grant re-lists from the
                         * key. [R5-#3] If the card refuses, the claim and
                         * the registration survive anyway (the helper
                         * claims what it can) and this pause returns the
                         * same BUDGET answer - the next call finds pg_open
                         * set and finishes the close before it touches the
                         * tree.                                            */
                        (void)sal_listing_put_down(S, SAL_PARK_PG,
                                                   &S->sal->pg_d,
                                                   &S->sal->pg_open, &freshd);
                        S->sal->pg_inpage = 0u;
                        S->sal->pg_kept = 0u;
                        return VDOG_ERR_SALVAGE_BUDGET;
                    }
                    (void)strncpy(S->sal->pg_dir, dir,
                                  sizeof(S->sal->pg_dir) - 1u);
                    S->sal->pg_dir[sizeof(S->sal->pg_dir) - 1u] = '\0';
                }
                S->sal->pg_mode = mode; /* refresh on EVERY park [R8-7]    */
                if (have == 0u) {
                    S->sal->pg_key[0] = '\0'; /* top-of-dir listing        */
                } else {
                    (void)strncpy(S->sal->pg_key, key,
                                  sizeof(S->sal->pg_key) - 1u);
                    S->sal->pg_key[sizeof(S->sal->pg_key) - 1u] = '\0';
                }
                S->sal->pg_inpage = 1u;
                S->sal->pg_kept = kept;
                S->sal->pg_past = past;
                S->sal->pg_total = total;
                S->sal->pg_after = after;
                S->sal->pg_open = 1u;
                /* [R9-#2] my resume is worth exactly as much as the number
                 * this occupancy was parked at still says.                  */
                sal_park_stamp(S->sal, SAL_PARK_PG);
            } else {
                /* [R6-#4] With no session record there is no field that
                 * could ever name this handle again, so the registry is its
                 * only possible owner: put it down THROUGH the contract,
                 * which registers it as an orphan when the card says no.
                 * Round 5 closed it raw and dropped the verdict.           */
                (void)sal_listing_put_down(S, SAL_PARK_PG,
                                           (vdog_sd_dir_t *)NULL,
                                           (uint8_t *)NULL, d);
            }
            return VDOG_ERR_SALVAGE_BUDGET;
        }
        if (rc != VDOG_OK) {
            /* Closed before ANY action - and [R5-#3] a refusal leaves the
             * handle reachable rather than nameless.                       */
            (void)sal_listing_put_down(S, SAL_PARK_PG,
                                       (S->sal != NULL) ? &S->sal->pg_d
                                                        : (vdog_sd_dir_t *)NULL,
                                       (S->sal != NULL) ? &S->sal->pg_open
                                                        : (uint8_t *)NULL, d);
            if (S->sal != NULL) {
                S->sal->pg_inpage = 0u;
                S->sal->pg_kept = 0u;
            }
            return rc;
        }
        if (found == 0u) {
            eof = 1u;
            break;
        }
        (void)memcpy(last, de.name, sizeof(last)); /* [R7-7] processed      */
        last[sizeof(last) - 1u] = '\0';
        if (de.overlong != 0u || de.name[0] == '\0' ||
            strcmp(de.name, ".") == 0 || strcmp(de.name, "..") == 0) {
            continue;
        }
        if (past == 0u) {
            if (strcmp(de.name, key) == 0) {
                past = 1u; /* everything AFTER this entry is new             */
            }
            ++total;
            continue;
        }
        if (kept < cap) {
            (void)memcpy(ents[kept].name, de.name, sizeof(ents[kept].name));
            ents[kept].is_dir = de.is_dir;
            ++kept;
        }
        ++total;
        ++after; /* [R3-1] a past-key entry, kept OR dropped                */
        if (stop_early != 0u && kept == cap) {
            break; /* [R6-7] window full: PARK the handle; the next page
                    * dir_reads ON from here — never a prefix re-walk.      */
        }
    }
    if (eof != 0u) {
        /* [R4-F3][R5-#3] "I read the whole tree" and "a listing is still
         * open under it" cannot both be this pass's answer. The verdict
         * travels back, and the handle keeps a CLAIM and a REGISTRATION -
         * including the fresh case round 5 named, where this pass had never
         * parked the handle and its only copy lived in a local variable: a
         * refusal there used to leave an enumeration the driver still held
         * that no later call could ever name. The claim is closeable and
         * never resumable (the helper zeroes the cursor feeders).          */
        rc = sal_listing_put_down(S, SAL_PARK_PG,
                                  (S->sal != NULL) ? &S->sal->pg_d
                                                   : (vdog_sd_dir_t *)NULL,
                                  (S->sal != NULL) ? &S->sal->pg_open
                                                   : (uint8_t *)NULL, d);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (S->sal != NULL) {
            S->sal->pg_inpage = 0u;
            S->sal->pg_kept = 0u;
        }
    } else if (stop_early != 0u && past != 0u && kept == cap &&
               S->sal != NULL) {
        if (resume == 0u) {
            S->sal->pg_d = freshd; /* PARK the open handle at this position */
            if (sal_park_note(S, SAL_PARK_PG, &freshd) != VDOG_OK) {
                /* [R11-2] no cell to claim: never leave a handle open
                 * that no release path can reach — close it and deliver
                 * the page anyway; the NEXT window re-lists from the key.
                 * (The page is already filled, so dropping it here would
                 * cost work the grant already paid for.)                   */
                /* [R5-#3] Same rule as the budget park above: the close is
                 * asked for, and a refusal keeps the handle reachable.    */
                (void)sal_listing_put_down(S, SAL_PARK_PG, &S->sal->pg_d,
                                           &S->sal->pg_open, &freshd);
                park_ok = 0u;
            } else {
                S->sal->pg_open = 1u;
                sal_park_stamp(S->sal, SAL_PARK_PG); /* [R9-#2] parked at THIS
                                                      * occupancy's token     */
                (void)strncpy(S->sal->pg_dir, dir,
                              sizeof(S->sal->pg_dir) - 1u);
                S->sal->pg_dir[sizeof(S->sal->pg_dir) - 1u] = '\0';
            }
        }
        if (park_ok == 0u) {
            /* nothing parked: the cursor fields below still describe the
             * DELIVERED page, but no handle backs them, so the resume
             * branch (gated on pg_open) cannot consume them.              */
            S->sal->pg_inpage = 0u;
            S->sal->pg_kept = 0u;
        }
        S->sal->pg_mode = mode; /* refresh on EVERY park [R8-7]            */
        S->sal->pg_inpage = 0u; /* DELIVERED page: cursor is last processed */
        S->sal->pg_kept = 0u;
        /* [R7-7]/[R8-7] park the LAST PROCESSED name — and refresh it on
         * a RESUMED full page too (the Round-6 strand: the key stayed one
         * page behind and forced a root reopen). The incoming key equals
         * this name by the caller's cursor convention.                     */
        (void)strncpy(S->sal->pg_key, last, sizeof(S->sal->pg_key) - 1u);
        S->sal->pg_key[sizeof(S->sal->pg_key) - 1u] = '\0';
        S->sal->pg_past = past;
        S->sal->pg_total = total;
        S->sal->pg_after = after;
    } else {
        /* [R4-F3] The named strand. Round 3 put the checkpoint down BEFORE
         * reading the answer: on a refused close this pass returned an error
         * (good) while having already forgotten pg_open, pg_inpage, pg_kept
         * and the park cell (bad). The listing stayed live in the driver and
         * the core's ledger kept its slot for it, so the ONLY handle able to
         * release it was gone - the live-ancestor guard then refused every
         * remove and rename under that directory for the rest of the mount,
         * and the retry this refusal exists to allow had nothing to retry.
         * The books now follow the answer: put them down only when the card
         * says the listing is down.                                         */
        /* [R6-#4] One face for both outcomes. When this call resumed on the
         * instance's own handle (keep), a refusal must keep pg_open and the
         * registration exactly as round 5 said; when the handle came from a
         * FRESH open in a local variable, a refusal used to drop the only
         * copy of it while the driver kept the enumeration alive. The
         * contract registers both shapes - the instance's field when there is
         * one, the registry as an orphan when there is not.                */
        rc = sal_listing_put_down(S, SAL_PARK_PG,
                                  (S->sal != NULL) ? &S->sal->pg_d
                                                   : (vdog_sd_dir_t *)NULL,
                                  (S->sal != NULL) ? &S->sal->pg_open
                                                   : (uint8_t *)NULL, d);
        if (rc != VDOG_OK) {
            return rc; /* still live: pg_open, its cursor and its park cell
                        * all stay, so the next call can close this listing  */
        }
        if (S->sal != NULL) {
            S->sal->pg_open = 0u;
            S->sal->pg_inpage = 0u;
            S->sal->pg_kept = 0u;
            sal_park_clear_exact(SAL_PARK_PG, S->sal, S->sd, d);
        }
    }
    *missed = (past == 0u) ? 1u : 0u;
    /* [R3-1] EOF with entries DROPPED past the page cap is NOT "fully
     * seen": only a walk that collected EVERYTHING past the key ends.      */
    if (ended != NULL && past != 0u && eof != 0u && after <= cap) {
        *ended = 1u;
    }
    *n_out = kept;
    *total_out = total;
    return VDOG_OK;
}

/* The key-cursor mark: a name is marked only when its entry was FULLY
 * handled; an entry abandoned mid-way (budget stop) is revisited.         */
static void sal_mark(sal_t *S, const char *name)
{
    (void)strncpy(S->sal->cursor_key, name, sizeof(S->sal->cursor_key) - 1u);
    S->sal->cursor_key[sizeof(S->sal->cursor_key) - 1u] = '\0';
    S->sal->have_key = 1u;
}

static int sal_find_candidate(sal_t *S, const char *name)
{
    uint32_t i;

    for (i = 0u; i < S->rep->n_candidates; ++i) {
        if (strcmp(S->rep->candidate[i].clip_id, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* [R6-4] a report row is DONE only when it reached a terminal state. A
 * row whose fixation was DEFERRED (or abandoned mid-way) is NOT seen:
 * the re-sweep must re-evaluate it, or the pass can answer READY with
 * the clip still active.                                                   */
static uint8_t sal_candidate_terminal(const vdog_salvage_candidate_t *c)
{
    return (c->published != 0u || c->preserved != 0u ||
            c->quarantined != 0u) ? 1u : 0u;
}

static uint8_t sal_seen_candidate(sal_t *S, const char *name)
{
    int i = sal_find_candidate(S, name);

    if (i < 0) {
        return 0u;
    }
    return sal_candidate_terminal(&S->rep->candidate[(uint32_t)i]);
}

/* ---------------------------------------------------------------------- */
/* [R1-2] Phase 0: replay the tombstones BEFORE anything is classified.
 * A tombstone is the durable record of an intent a previous boot may not
 * have finished; converging it first is what keeps a crash between the
 * tombstone write and the directory rename from "resurrecting" a clip the
 * card already decided to destroy (and, for 1.8's "pruned", from re-adding
 * a row for a clip the operator deleted). Either intent converges
 * idempotently, so replaying a finished one is a no-op that costs a rename
 * attempt. The tombstone is removed LAST, and its capture_order is folded
 * into the watermark BEFORE that removal (plan §3).                       */

static int sal_tomb_path(sal_t *S, const char *clip_id, char *out, size_t n)
{
    char dir[VDOG_SD_PATH_MAX];
    int rc = sal_root_rel(S, VDOG_SALVAGE_TOMB_REL, dir, sizeof(dir));

    if (rc != VDOG_OK) {
        return rc;
    }
    return sal_join(out, n, dir, clip_id);
}

/* One durable append to the journal, creating it when the card has none.
 * The line arrives already sealed (CRC + '\n'), exactly as the live append
 * hands it over; nothing is trusted from a previous attempt.               */
/* [R15-4] "Did THIS pass heal the tail?" is a question about the calls the
 * pass made ITSELF. vdog_catalog_t's heal bit is sticky and shared by every
 * caller of the instance, so inferring a heal from "the bit is set, and it
 * was clear when the pass started" let a pass that PAUSED, while an unrelated
 * catalog call healed the ledger, resume and sign for a repair it never
 * performed. Each of the pass's own journal writes is bracketed with these
 * two: a bit that flips across one of OUR calls is OUR fact, and it lands on
 * the session, where it survives the pass's own budget resumes.            */
static uint8_t sal_heal_before(const sal_t *S)
{
    return (S->sal != NULL && S->cat != NULL) ? S->cat->tail_healed : 0u;
}

static void sal_heal_note(sal_t *S, uint8_t before)
{
    if (S->sal != NULL && S->cat != NULL && before == 0u &&
        S->cat->tail_healed != 0u) {
        S->sal->pass_healed = 1u;
    }
}

static int sal_journal_append(sal_t *S, const char *line)
{
    /* [R2-3] the SAME checked append the live catalog uses: a previous
     * crash's no-LF tail is never glued under the reservation line — the
     * catalog's torn-tail semantics quarantine (truncate back over) the
     * fragment BEFORE the append instead of corrupting the record after
     * it, and a failed write rolls back to the proven size.                */
    const uint32_t len = (uint32_t)strlen(line);
    int rc;

    /* [R12-3][R13-2] An append is not the free step it was billed as: it
     * heals a torn tail with a backward walk through the whole ledger, on the
     * pass's grant, invisible to the caller's arithmetic. The walk is paid
     * and performed up front in sal_journal_torn_prepay (its comment is the
     * account), and a tail the bound will not certify sends the pass to
     * reconciliation instead of into a refusal after the row was owed
     * [R13-1].                                                             */
    {
        uint8_t reconcile = 0u;

        rc = sal_journal_torn_prepay(S, &reconcile);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (reconcile != 0u) {
            return sal_tail_pause(S); /* [R13-1] replace, then resume       */
        }
    }
    {
        uint8_t hb = sal_heal_before(S); /* [R15-4] ours, or somebody else's */

        rc = vdog_catalog_append_line(S->sd, S->cat, line, (size_t)len);
        sal_heal_note(S, hb);
    }
    if (sal_tail_refused(rc) != 0u) {
        return sal_tail_pause(S); /* [R13-1] reconcile, never a hard -114    */
    }
    if (rc == VDOG_OK) {
        /* [R9-6] the append may ALSO have healed a torn tail (truncate
         * then write), so no arithmetic on the old size is trusted: the
         * next scan re-stats and pays the REAL bytes.                     */
        S->jsize_valid = 0u;
        S->rep->journal_exists = 1u;
        if (S->sal != NULL) {
            S->sal->journal_state = 1u; /* [R5-2] survives the resume     */
        }
        S->sal->census_valid = 0u; /* the census went stale [R2-14]          */
        S->sal->census_n = 0u;
        S->sal->census_overflow = 0u;
        S->jsize_valid = 0u; /* [R9-6] the journal GREW: next scan re-stats */
    }
    return rc;
}

/* [R1-2] plan §3: a destructive intent's capture_order is folded into the
 * watermark BEFORE its tombstone is removed — and it has to survive that
 * removal, so the highest such order is journalled as a reservation. A
 * pruned or archived clip is the only evidence its order ever existed, and
 * a fresh boot must never hand that order out again.                       */
static int sal_hold_order(sal_t *S, sal_wm_t *wm, uint64_t order)
{
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    char path[VDOG_SD_PATH_MAX];
    int rc;

    if (S->have_durable == 0u) {
        sal_wm_t base; /* the JOURNAL's own watermark, not the pass's claims  */

        memset(&base, 0, sizeof(base));
        rc = sal_cat_path(S, VDOG_CATALOG_JOURNAL_NAME, path, sizeof(path));
        if (rc != VDOG_OK) {
            return rc;
        }
        rc = sal_fold_order(S, path, &base);
        if (rc != VDOG_OK) {
            return rc;
        }
        S->durable_order = (base.have != 0u) ? base.max_order : 0ull;
        /* [R2-3] "the journal committed NO order" is its OWN state, kept
         * in have_durable_value — NEVER conflated with a committed
         * capture_order of 0, which is a real, first-clip claim.            */
        S->have_durable_value = base.have;
        if (base.have != 0u &&
            (wm->have == 0u || base.max_order > wm->max_order)) {
            wm->max_order = base.max_order;
            wm->have = 1u;
        }
        S->have_durable = 1u;
    }
    /* [R3-6] the allocation cursor must never lag a committed claim — even
     * one this call does not re-append because the journal already holds
     * it. [R4-10] a dry run touches NOTHING, least of all the caller's
     * catalog: the sync only belongs to a pass that can journal.          */
    if (S->dry_run == 0u && S->have_durable_value != 0u &&
        (S->cat->have_order == 0u ||
         S->durable_order + 1ull > S->cat->next_order)) {
        S->cat->next_order = S->durable_order + 1ull;
        S->cat->have_order = 1u;
    }
    if (S->have_durable_value != 0u && order <= S->durable_order) {
        return VDOG_OK; /* the journal already outranks this intent          */
    }
    if (S->dry_run != 0u) {
        return VDOG_OK; /* a dry run names the intent and touches nothing    */
    }
    if (vdog_catalog_build_reserve_line(order, line, sizeof(line)) != 0) {
        return SAL_ERR_STATE;
    }
    rc = sal_journal_append(S, line);
    if (rc != VDOG_OK) {
        return rc;
    }
    S->durable_order = order;
    S->have_durable_value = 1u; /* the reservation IS a committed claim now  */
    /* [R3-6] the claim is durable, so the SAME vdog_catalog_t instance must
     * never hand that order out again: advance its allocation cursor.      */
    if (S->cat->have_order == 0u || order >= S->cat->next_order) {
        S->cat->next_order = order + 1ull;
        S->cat->have_order = 1u;
    }
    return VDOG_OK;
}

static int sal_replay_one(sal_t *S, const char *name, sal_wm_t *wm,
                          uint8_t *replayed)
{
    char dir[VDOG_SD_PATH_MAX];
    char path[VDOG_SD_PATH_MAX];
    char text[VDOG_CATALOG_LINE_MAX + 2u];
    sal_tomb_t tb;
    uint32_t len = 0u;
    uint8_t exists = 0u, is_dir = 0u;
    int rc;

    rc = sal_root_rel(S, VDOG_SALVAGE_TOMB_REL, dir, sizeof(dir));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_join(path, sizeof(path), dir, name);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_concat(path, sizeof(path), path, VDOG_SALVAGE_TOMB_SUFFIX);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_read_json(S, path, text, (uint32_t)sizeof(text), &len, NULL, NULL);
    if (rc == VDOG_ERR_BUFFER_TOO_SMALL) {
        /* [R2-6] a tombstone too big to be ONE canonical record is junk,
         * not a verdict: delete-and-count and let replay keep cleaning —
         * never abort the whole phase before the cleanup completes.
         * [R3-4] a dry run NAMES the junk and touches nothing; [R3-10]
         * only a REMOVE that succeeded earns the count.                    */
        /* [R4-8] a junk file that CANNOT be removed stays in place and
         * fails the pass CLOSED: the cursor never advances past it, the
         * retry meets it again, and it never gets to suppress anything.  */
        if (S->dry_run != 0u) {
            return VDOG_OK; /* a dry run names the junk, touches nothing  */
        }
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        rc = sal_remove_ok(S->sd, path);
        if (rc != VDOG_OK) {
            return rc;
        }
        ++S->rep->tombstones_bad;
        return VDOG_OK;
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    sal_tomb_parse(text, len, &tb);
    if (tb.ok == 0u || strcmp(tb.clip_id, name) != 0 ||
        (strcmp(tb.reason, VDOG_SALVAGE_R_PRUNED) != 0 &&
         strcmp(tb.reason, VDOG_SALVAGE_R_QUARANTINED) != 0)) {
        /* [R3-4] dry run: name it, touch nothing. [R4-8] a failed remove
         * fails CLOSED: an intent that can still authorize things must
         * never be walked past.                                           */
        if (S->dry_run != 0u) {
            return VDOG_OK;
        }
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        rc = sal_remove_ok(S->sd, path);
        if (rc != VDOG_OK) {
            return rc;
        }
        ++S->rep->tombstones_bad; /* it can authorize nothing              */
        return VDOG_OK;
    }
    if (tb.has_order != 0u &&
        (wm->have == 0u || tb.order > wm->max_order)) {
        wm->max_order = tb.order; /* harvested BEFORE the tombstone goes away */
        wm->have = 1u;
    }
    if (tb.has_order != 0u) {
        rc = sal_hold_order(S, wm, tb.order);
        if (rc != VDOG_OK) {
            return rc; /* the tombstone stays: the order is not held yet     */
        }
    }
    if (S->dry_run != 0u) {
        *replayed = 1u;
        return VDOG_OK;
    }
    if (strcmp(tb.reason, VDOG_SALVAGE_R_PRUNED) == 0) {
        char clips[VDOG_SD_PATH_MAX];

        rc = sal_clip_dir(S, tb.clip_id, clips, sizeof(clips));
        if (rc != VDOG_OK) {
            return rc;
        }
        rc = sal_stat(S->sd, clips, &exists, &is_dir, NULL);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (exists != 0u && is_dir != 0u) {
            rc = sal_remove_tree(S, clips, 0u);
            if (rc != VDOG_OK) {
                return rc; /* the tombstone stays: nothing is claimed        */
            }
        }
        *replayed = 1u;
        return sal_remove_ok(S->sd, path);
    }
    /* "quarantined": converge the move (if the clip is still under clips/),
     * make sure the sidecar exists, then retire the tombstone.             */
    {
        const uint64_t *order = (tb.has_order != 0u) ? &tb.order : NULL;
        const char *detail = (tb.detail[0] != '\0') ? tb.detail : NULL;
        char clips[VDOG_SD_PATH_MAX];
        uint8_t pending = 0u;

        rc = sal_clip_dir(S, tb.clip_id, clips, sizeof(clips));
        if (rc != VDOG_OK) {
            return rc;
        }
        rc = sal_stat(S->sd, clips, &pending, NULL, NULL);
        if (rc != VDOG_OK) {
            return rc;
        }
        rc = sal_quarantine(S, tb.clip_id,
                            (detail != NULL) ? detail
                                             : VDOG_SALVAGE_R_NO_INFO,
                            detail, order, wm);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (pending != 0u) {
            /* the move was still owed to the crash: this boot finished it  */
            ++S->rep->clips_quarantined;
        }
    }
    *replayed = 1u;
    return sal_remove_ok(S->sd, path);
}

/* [R3-1] durable scan position for the tombstone replay. */
static void sal_tomb_mark(sal_t *S, const char *name)
{
    (void)strncpy(S->sal->tomb_key, name, sizeof(S->sal->tomb_key) - 1u);
    S->sal->tomb_key[sizeof(S->sal->tomb_key) - 1u] = '\0';
    S->sal->tomb_have = 1u;
}

int sal_replay_tombstones(sal_t *S, sal_wm_t *wm, uint8_t *done)
{
    char dir[VDOG_SD_PATH_MAX];
    sal_ent_t *const ents = g_ents; /* [R9-1] the shared window: a partial
                                      * page survives the budget stop and
                                      * resumes without a prefix re-walk   */
    uint32_t n = 0u, total = 0u, i;
    uint8_t missed = 0u, ended = 0u;
    int rc;

    *done = 1u;
    rc = sal_root_rel(S, VDOG_SALVAGE_TOMB_REL, dir, sizeof(dir));
    if (rc != VDOG_OK) {
        return rc;
    }
    /* [R2-6] the scan position is a durable KEY, not an index: it advances
     * across IGNORED (non-tombstone) entries too, so a junk prefix can
     * never starve a valid tombstone behind the window's first names. A
     * parked entry that a previous round retired sends the scan back to
     * the top — consumed tombstones are gone, so it converges.            */
    rc = sal_page_at(S, dir, ents, SAL_LIST_MAX, S->sal->tomb_key,
                     S->sal->tomb_have, &n, &total, &missed, &ended, 0u,
                     1u); /* [R8-3] tombstone listing = park mode 1        */
    if (rc != VDOG_OK) {
        return rc;
    }
    if (missed != 0u) {
        S->sal->tomb_have = 0u;
        rc = sal_page_at(S, dir, ents, SAL_LIST_MAX, S->sal->tomb_key,
                         0u, &n, &total, &missed, &ended, 0u, 1u);
        if (rc != VDOG_OK) {
            return rc;
        }
    }
    for (i = 0u; i < n; ++i) {
        uint32_t nl = (uint32_t)strlen(ents[i].name);
        uint32_t sl = (uint32_t)strlen(VDOG_SALVAGE_TOMB_SUFFIX);

        if (ents[i].is_dir != 0u || nl <= sl ||
            strcmp(ents[i].name + (nl - sl), VDOG_SALVAGE_TOMB_SUFFIX) != 0) {
            sal_tomb_mark(S, ents[i].name); /* junk is fully handled the
                                              * moment it is classified     */
            continue; /* anything else in the tree is not a tombstone       */
        }
        {
            char base[VDOG_SD_NAME_MAX];
            uint8_t replayed = 0u;

            (void)memcpy(base, ents[i].name, nl - sl);
            base[nl - sl] = '\0';
            rc = sal_replay_one(S, base, wm, &replayed);
            if (rc != VDOG_OK) {
                /* [R3-1] a refused move stops the replay with the cursor
                 * BEFORE this tombstone: the next retry converges on it,
                 * it is never skipped.                                     */
                return rc;
            }
            sal_tomb_mark(S, ents[i].name); /* replayed: advance the mark   */
            if (replayed != 0u) {
                ++S->rep->tombstones_replayed;
            }
        }
    }
    if (ended == 0u) {
        *done = 0u; /* the window filled: the next round resumes AT tomb_key */
    } else {
        S->sal->tomb_have = 0u; /* drained: a fresh dir starts at the top    */
    }
    return VDOG_OK;
}

/* ---------------------------------------------------------------------- */
/* Classification + action (plan §4.1-§4.4)                                  */

#define SAL_ACTIVE_NAME   "active.json"
#define SAL_MANIFEST_NAME "manifest.json"
#define SAL_MANIFEST_TMP  "manifest.json.tmp"
#define SAL_PAY_NAME      "video.mjpg"
#define SAL_PAY_PART      "video.mjpg.part"
#define SAL_IDX_NAME      "frames.jsonl"
#define SAL_IDX_PART      "frames.jsonl.part"

typedef struct {
    uint8_t  present; /* stat says a FILE of that name exists               */
    uint8_t  is_dir;  /* the name is worn by a directory (hostile)          */
    uint64_t size;
} sal_file_t;

/* One-instance scratch: these are the bulky records the pass needs for the
 * candidate it is working on RIGHT NOW (never per candidate, never a pool,
 * and a candidate's own durable memory is its report row).                 */
static vdog_active_info_t    g_active;
static vdog_manifest_facts_t g_facts;

static int sal_probe(sal_t *S, const char *dir, const char *name,
                     sal_file_t *f)
{
    char path[VDOG_SD_PATH_MAX];
    int rc = sal_join(path, sizeof(path), dir, name);

    memset(f, 0, sizeof(*f));
    if (rc != VDOG_OK) {
        return rc;
    }
    /* [R4-9] a stat is a real card operation: charged like the rest.      */
    if (S->budget_left == 0ull) {
        return VDOG_ERR_SALVAGE_BUDGET;
    }
    S->budget_left -= 1ull;
    return sal_stat(S->sd, path, &f->present, &f->is_dir, &f->size);
}

static int sal_read_active(sal_t *S, const char *clip_id,
                           vdog_active_info_t *ai, uint8_t *ok)
{
    memset(ai, 0, sizeof(*ai));
    *ok = 0u;
    return vdog_catalog_validate_active_file(S->sd, S->cat, clip_id,
                                             SAL_ACTIVE_NAME, ai, ok);
}

static int sal_read_manifest(sal_t *S, const char *clip_id,
                             vdog_manifest_facts_t *mf, uint8_t *ok)
{
    memset(mf, 0, sizeof(*mf));
    *ok = 0u;
    /* [R2-8] the canonical STREAMING parser (its own 16 KiB ceiling) is
     * the ONE reader of manifest.json: no fixed 4 KiB re-read stands
     * between a legal 4-16 KiB long-label manifest and the pass. The
     * probe's IDENTITY-BOUND clip_id member retires the old byte-digest
     * and foreign-id re-checks as dead code: a manifest naming another
     * clip never answers ok, and a kept manifest is never rewritten.       */
    return vdog_catalog_manifest_probe(S->sd, S->cat, clip_id, mf, ok);
}

/* Fills the handoff record for a PROVEN prefix (or a proven complete pair)
 * from the active record's claims plus what the walk actually verified. */
static void sal_fill_final(vdog_segment_final_t *f, const char *clip_id,
                           const vdog_active_info_t *ai, const sal_pair_t *p)
{
    const uint64_t fps = (ai->nominal_fps != 0u) ? (uint64_t)ai->nominal_fps
                                                 : 1ull;
    const uint64_t step = (1000000ull + fps - 1ull) / fps;

    memset(f, 0, sizeof(*f));
    (void)memcpy(f->clip_id, clip_id, strlen(clip_id) + 1u);
    (void)memcpy(f->boot_id, ai->boot_id, strlen(ai->boot_id) + 1u);
    (void)memcpy(f->device_id, ai->device_id, strlen(ai->device_id) + 1u);
    f->capture_order = ai->capture_order;
    f->start_boot_us = ai->start_boot_us;
    f->payload_bytes = p->payload_bytes;
    f->index_bytes = p->index_bytes;
    f->frame_count = (uint32_t)p->frames;
    f->last_t_us = p->last_t_us;
    /* The media end is the writer's measured rule, unchanged: the exclusive
     * end of the last frame at the nominal rate, capped at the hard max.  */
    f->duration_us = (p->frames == 0ull ||
                      p->last_t_us > (uint64_t)VDOG_SEG_DURATION_HARD_MAX)
        ? (uint64_t)VDOG_SEG_DURATION_HARD_MAX
        : ((p->last_t_us + step < (uint64_t)VDOG_SEG_DURATION_HARD_MAX)
               ? p->last_t_us + step
               : (uint64_t)VDOG_SEG_DURATION_HARD_MAX);
    f->close_reason = VDOG_SEG_CLOSE_RECOVERY;
    f->recovered = 1u;
    f->width = ai->width;
    f->height = ai->height;
    f->nominal_fps = ai->nominal_fps;
    f->jpeg_quality = (uint32_t)ai->jpeg_quality;
    f->clock.source = (strcmp(ai->clock_source, "phone") == 0)
        ? VDOG_SEG_CLOCK_PHONE
        : ((strcmp(ai->clock_source, "sntp") == 0) ? VDOG_SEG_CLOCK_SNTP
                                                   : VDOG_SEG_CLOCK_UNKNOWN);
    if (ai->has_utc != 0u) {
        (void)memcpy(f->clock.start_utc, ai->start_utc,
                     strlen(ai->start_utc) + 1u);
    }
    f->clock.has_utc = ai->has_utc;
    f->clock.has_uncertainty = ai->has_uncertainty;
    f->clock.uncertainty_ms = ai->uncertainty_ms;
}

static int sal_digest_hex(const vdog_sha256_t *snapshot, char out[65])
{
    uint8_t digest[32];
    vdog_sha256_t copy = *snapshot;
    int rc = vdog_sha256_finish(&copy, digest);

    if (rc != VDOG_OK) {
        return rc;
    }
    return vdog_sha256_to_hex(digest, out);
}

/* [R1-1][R-4] A repair truncation is issued on a `.part` path ONLY. */
static int sal_truncate_part(sal_t *S, const char *dir, const char *name,
                             uint64_t to, uint8_t *did)
{
    char path[VDOG_SD_PATH_MAX];
    vdog_sd_handle_t h;
    size_t nl = strlen(name);
    int rc;

    *did = 0u;
    if (S->dry_run != 0u) {
        return VDOG_OK; /* [R3-4] a dry run truncates NOTHING                */
    }
    {
        const size_t pl = strlen(SAL_PAY_PART);
        const size_t il = strlen(SAL_IDX_PART);

        if (!((nl == pl && strcmp(name + nl - pl, SAL_PAY_PART) == 0) ||
              (nl == il && strcmp(name + nl - il, SAL_IDX_PART) == 0))) {
            return SAL_ERR_STATE; /* a final name is NEVER truncated        */
        }
    }
    rc = sal_join(path, sizeof(path), dir, name);
    if (rc != VDOG_OK) {
        return rc;
    }
    memset(&h, 0, sizeof(h));
    /* [R8-5] truncation IS a mutation under the tree: retire the parked
     * clips/ root BEFORE open/truncate/flush, so a torn .part repair in
     * a full continuation window can never start with a live ancestor.  */
    { /* [R4-F3] quiesce, or refuse the mutation */
        const int qrc = sal_mutate_close(S);

        if (qrc != VDOG_OK) {
            return qrc;
        }
    }
    rc = vdog_sd_open_recording(S->sd, path, 0u, 1u, &h);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = vdog_sd_truncate(S->sd, &h, to);
    if (rc == VDOG_OK) {
        rc = vdog_sd_flush(S->sd, &h);
    }
    {
        /* [R2-12] the repaired .part is PROVEN only when close answers:
         * a bounded close failure never proceeds to rename or publish.      */
        const int crc = vdog_sd_close(S->sd, &h);

        if (rc == VDOG_OK) {
            rc = crc;
        }
    }
    if (rc == VDOG_OK) {
        *did = 1u;
        ++S->rep->media_truncations;
    }
    return rc;
}

/* Does the committed row disagree with the projection the recovered
 * publish is about to write? [R2-10] the ONLY dedupe question that
 * matters before discharging the writer's active.json.                    */
static uint8_t sal_row_conflicts(const sal_row_t *row,
                                 const vdog_segment_final_t *f)
{
    if (row == NULL || row->found == 0u) {
        return 0u;
    }
    if (row->order != f->capture_order ||
        row->e.frame_count != (uint64_t)f->frame_count ||
        row->e.bytes != f->payload_bytes + f->index_bytes ||
        row->e.duration_us != f->duration_us ||
        row->e.recovered != f->recovered ||
        strcmp(row->e.close_reason, "recovery") != 0 ||
        strcmp(row->e.start_utc,
               (f->clock.has_utc != 0u) ? f->clock.start_utc : "") != 0) {
        return 1u;
    }
    return 0u;
}

/* Publishes a proven prefix through the SHARED finalizer emitter and
 * journals it, then disposes of the writer residue it replaced. */

/* [R3-5] a fixation DEFERRED by a stale-row conflict is remembered here so
 * the RECONCILE phase can complete it the SAME boot the replacement journal
 * commits. defer_row names the candidate row already filled in (255 = a
 * scratch row from a full report).                                          */
static int sal_defer(sal_t *S, const char *clip_id, int rep_idx)
{
    uint32_t i;
    uint8_t idx;

    if (S->sal == NULL) {
        return VDOG_OK;
    }
    /* [R5-4] the row's identity is a PLAIN INDEX carried by the caller:
     * ordering a scratch candidate against the report array compared
     * pointers to UNRELATED objects — undefined. No longer.              */
    idx = (rep_idx >= 0 && rep_idx < (int)VDOG_SALVAGE_CANDIDATE_MAX)
              ? (uint8_t)rep_idx
              : 255u;
    for (i = 0u; i < S->sal->n_defer; ++i) {
        if (strcmp(S->sal->defer_id[i], clip_id) == 0) {
            S->sal->defer_row[i] = idx;
            return VDOG_OK;
        }
    }
    if (S->sal->n_defer < SAL_DEFER_MAX) {
        (void)strncpy(S->sal->defer_id[S->sal->n_defer], clip_id,
                      sizeof(S->sal->defer_id[0]) - 1u);
        S->sal->defer_id[S->sal->n_defer]
            [sizeof(S->sal->defer_id[0]) - 1u] = '\0';
        S->sal->defer_row[S->sal->n_defer] = idx;
        ++S->sal->n_defer;
        return VDOG_OK;
    }
    /* [R4-4] a fixation CANNOT simply be dropped when the queue is full:
     * the clip would reach READY half-fixed (visible with no manifest).
     * Record the breach: the mount stays refused (the FINISH gate), the
     * rebuilt journal retires the lying row, and the next boot completes
     * the fixation from the truth. The pass itself continues - the debt
     * is visible, never silent.                                            */
    S->sal->defer_failed = 1u;
    /* [R5-4] an owed fixation the queue cannot carry is NOT completion:
     * the caller sees a distinct error — never the archive cap's code.  */
    return VDOG_ERR_SALVAGE_DEFER_FULL;
}

static int sal_publish_prefix(sal_t *S, const char *clip_id,
                              const vdog_active_info_t *ai,
                              const sal_pair_t *p, const char *pay_name,
                              const char *idx_name,
                              const sal_row_t *row,
                              vdog_salvage_candidate_t *c,
                              int rep_idx)
{
    vdog_segment_final_t final;
    vdog_recovered_publish_job_t job;
    vdog_publish_result_t res;
    char dir[VDOG_SD_PATH_MAX];
    char labels[VDOG_SD_PATH_MAX];
    int rc;

    rc = sal_clip_dir(S, clip_id, dir, sizeof(dir));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_join(labels, sizeof(labels), dir, SAL_ACTIVE_NAME);
    if (rc != VDOG_OK) {
        return rc;
    }
    sal_fill_final(&final, clip_id, ai, p);
    (void)snprintf(final.clip_dir, sizeof(final.clip_dir), "%s", dir);
    /* [R2-10] BEFORE any fixation: a journal row that DISAGREES with what
     * this pass is about to prove is a lying ledger. The ground-truth
     * rebuild owns it — fixation is DEFERRED (never forced through a
     * dedupe conflict, which is how round 2 refused the whole recovery),
     * active.json — the record keeping the clip findable — RETAINS, and
     * the mount stays refused until the replacement journal commits.     */
    if (row != NULL && row->found != 0u && sal_row_conflicts(row, &final)) {
        if (S->sal != NULL) {
            S->sal->need_reconcile = 1u;
            rc = sal_defer(S, clip_id, rep_idx); /* [R3-5] THIS boot       */
            if (rc != VDOG_OK && rc != VDOG_ERR_SALVAGE_DEFER_FULL) {
                c->first_error = rc; /* [R4-4] lost debt = lost mount       */
                return rc;
            }
        }
        S->rep->journal_damaged = 1u;
        if (S->dry_run != 0u) {
            c->preserved = 1u;
        }
        return VDOG_OK;
    }
    if (S->dry_run != 0u) {
        c->published = 1u;
        return VDOG_OK;
    }
    /* [R4-7] an interrupted publication can leave BOTH spellings of a
     * media file on the card. The pass verified ONE of them; the finalizer
     * rename refuses to clobber the other, and the duplicate is writer
     * residue either way: retire the unverified spelling first.            */
    {
        const char *alt[2];
        uint32_t k;

        alt[0] = (strcmp(pay_name, SAL_PAY_NAME) == 0) ? SAL_PAY_PART
                                                        : SAL_PAY_NAME;
        alt[1] = (strcmp(idx_name, SAL_IDX_NAME) == 0) ? SAL_IDX_PART
                                                        : SAL_IDX_NAME;
        for (k = 0u; k < 2u; ++k) {
            char stale[VDOG_SD_PATH_MAX];
            uint8_t lives = 0u;

            rc = sal_join(stale, sizeof(stale), dir, alt[k]);
            if (rc != VDOG_OK) {
                return rc;
            }
            /* stat FIRST: the ordinary (single-spelling) card must issue
             * no REMOVE call at all here.                                   */
            rc = sal_stat(S->sd, stale, &lives, NULL, NULL);
            if (rc != VDOG_OK) {
                return rc;
            }
            if (lives != 0u) {
                { /* [R4-F3] quiesce, or refuse the mutation */
                    const int qrc = sal_mutate_close(S);

                    if (qrc != VDOG_OK) {
                        return qrc;
                    }
                }
                rc = sal_remove_ok(S->sd, stale);
                if (rc != VDOG_OK) {
                    return rc;
                }
            }
        }
    }
    rc = sal_digest_hex(&p->psha, final.payload_sha256);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_digest_hex(&p->xsha, final.index_sha256);
    if (rc != VDOG_OK) {
        return rc;
    }
    memset(&job, 0, sizeof(job));
    job.final = &final;
    job.dropped_frames_total = 0ull;
    job.label_path = labels;
    job.label_sd = S->sd;
    job.fw_off = ai->fw_off;
    job.fw_len = ai->fw_len;
    job.hw_off = ai->hw_off;
    job.hw_len = ai->hw_len;
    memset(&res, 0, sizeof(res));
    /* [R8-5] the finalizer RENAMES media under clips/ (vdog_finalizer.c
     * rename face): no parked root may survive into publication — the SD
     * ancestor guard would refuse the rename and fail the repair.       */
    { /* [R4-F3] quiesce, or refuse the mutation */
        const int qrc = sal_mutate_close(S);

        if (qrc != VDOG_OK) {
            return qrc;
        }
    }
#if SAL_BILL_APPEND & 2u
    rc = sal_bill_append(S); /* [R11-4] publication's step-6 journal append
                              * is a whole-journal walk: paid first, against
                              * the size the ledger has RIGHT NOW [R12-3].  */
    if (rc != VDOG_OK) {
        return rc;
    }
#endif
    {
        /* [R13-2] that step-6 append ALSO heals a torn tail, and until now
         * only the reservation append prepaid the backward walk. Pay it and
         * run the heal HERE, before a single media file is renamed, so an
         * unhealable ledger sends the pass to reconciliation instead of
         * leaving a published clip without its row [R13-1].                */
        uint8_t reconcile = 0u;

        rc = sal_journal_torn_prepay(S, &reconcile);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (reconcile != 0u) {
            return sal_tail_pause(S); /* [R13-1] replace, then resume       */
        }
    }
    {
        uint8_t hb = sal_heal_before(S); /* [R15-4] the publish appends the
                                          * row itself, so its heal is OURS */

        rc = vdog_publish_recovered_clip(S->sd, S->cat, &job, &res);
        sal_heal_note(S, hb);
    }
    if (sal_tail_refused(rc) != 0u) {
        return sal_tail_pause(S); /* [R13-1] */
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    /* [R12-3] The recovered row is ALREADY in the ledger: the finalizer's
     * step 6 appends it itself (vdog_publish_recovered_clip -> fin_publish
     * -> vdog_catalog_append_recovered, and that append dedupes a whole-job
     * retry). The second append this site used to make — guarded by the
     * pass's own census saying "no row" — re-opened and re-walked the ledger
     * for nothing, and was charged from the journal length cached BEFORE
     * the first append had grown it (measured: billed 10 bytes against 254
     * on disk, then 254 against 498, 498 against 742). What the pass owes
     * instead is the truth: the instant the ledger grows, the cached size
     * and the row census retire, so the next scan re-stats and pays the
     * REAL bytes [R9-6].                                                   */
    S->sal->census_valid = 0u; /* the census went stale [R2-14]          */
    S->sal->census_n = 0u;
    S->sal->census_overflow = 0u;
    S->jsize_valid = 0u; /* [R9-6] the journal GREW: next scan re-stats */
    /* [R2-10] a MATCHING row already in the ledger (crash between an
     * earlier fixation and its cleanup) is left exactly as it is: the
     * fixation above is idempotent and the row must never be doubled.    */
    /* active.json is the writer's own record and the clip is now published
     * from it: it retires LAST, after the renames and the journal line.    */
    { /* [R4-F3] quiesce, or refuse the mutation */
        const int qrc = sal_mutate_close(S);

        if (qrc != VDOG_OK) {
            return qrc;
        }
    }
    rc = sal_remove_ok(S->sd, labels);
    if (rc != VDOG_OK) {
        c->first_error = rc;
        return rc;
    }
    c->published = 1u;
    (void)pay_name;
    (void)idx_name;
    return VDOG_OK;
}

static int sal_reason_enum(const char *nm, vdog_seg_close_reason_t *out)
{
    if (strcmp(nm, "duration") == 0) {
        *out = VDOG_SEG_CLOSE_DURATION;
    } else if (strcmp(nm, "size") == 0) {
        *out = VDOG_SEG_CLOSE_SIZE;
    } else if (strcmp(nm, "settings") == 0) {
        *out = VDOG_SEG_CLOSE_SETTINGS;
    } else if (strcmp(nm, "clock_change") == 0) {
        *out = VDOG_SEG_CLOSE_CLOCK_CHANGE;
    } else if (strcmp(nm, "shutdown") == 0) {
        *out = VDOG_SEG_CLOSE_SHUTDOWN;
    } else if (strcmp(nm, "storage_fault") == 0) {
        *out = VDOG_SEG_CLOSE_STORAGE_FAULT;
    } else if (strcmp(nm, "ota") == 0) {
        *out = VDOG_SEG_CLOSE_OTA;
    } else if (strcmp(nm, "recovery") == 0) {
        *out = VDOG_SEG_CLOSE_RECOVERY;
    } else {
        return SAL_ERR_STATE;
    }
    return VDOG_OK;
}

/* The handoff record a PROVEN manifest describes: the row the journal is
 * missing is re-emitted from the manifest's own words, never re-derived. */
static void sal_fill_from_facts(vdog_segment_final_t *f, const char *clip_id,
                                const vdog_manifest_facts_t *mf,
                                const char *dir)
{
    memset(f, 0, sizeof(*f));
    (void)memcpy(f->clip_id, clip_id, strlen(clip_id) + 1u);
    (void)snprintf(f->clip_dir, sizeof(f->clip_dir), "%s", dir);
    f->capture_order = mf->capture_order;
    f->start_boot_us = mf->start_boot_us;
    f->payload_bytes = mf->payload_bytes;
    f->index_bytes = mf->index_bytes;
    (void)memcpy(f->payload_sha256, mf->payload_sha256,
                 sizeof(f->payload_sha256));
    (void)memcpy(f->index_sha256, mf->index_sha256, sizeof(f->index_sha256));
    f->frame_count = (uint32_t)mf->frame_count;
    f->duration_us = mf->duration_us;
    f->recovered = mf->recovered;
    f->width = mf->width;
    f->height = mf->height;
    f->nominal_fps = mf->nominal_fps;
    f->jpeg_quality = (uint32_t)mf->jpeg_quality;
    f->clock.source = (strcmp(mf->clock_source, "phone") == 0)
        ? VDOG_SEG_CLOCK_PHONE
        : ((strcmp(mf->clock_source, "sntp") == 0) ? VDOG_SEG_CLOCK_SNTP
                                                   : VDOG_SEG_CLOCK_UNKNOWN);
    if (mf->has_utc != 0u) {
        (void)memcpy(f->clock.start_utc, mf->start_utc,
                     strlen(mf->start_utc) + 1u);
    }
    f->clock.has_utc = mf->has_utc;
    f->clock.has_uncertainty = mf->has_uncertainty;
    f->clock.uncertainty_ms = mf->uncertainty_ms;
    (void)sal_reason_enum(mf->close_reason, &f->close_reason);
}

static void sal_set_reason(vdog_salvage_candidate_t *c, const char *why)
{
    size_t n = strlen(why);

    if (n >= sizeof(c->reason)) {
        n = sizeof(c->reason) - 1u;
    }
    (void)memcpy(c->reason, why, n);
    c->reason[n] = '\0';
}

/* The row a proven-but-unjournaled clip needs. The recovered spelling goes
 * through the ONLY producer of that pair [B1-4]; every other reason keeps
 * the Stage 1.6 append, dedupe and byte shape untouched. */
static int sal_journal_facts(sal_t *S, const char *clip_id,
                             const vdog_manifest_facts_t *mf, const char *dir)
{
    vdog_segment_final_t final;
    int rc;

    if (S->dry_run != 0u) {
        return VDOG_OK; /* [R3-4] a dry run writes no ledger rows            */
    }
    /* [R2-13] no quality gate HERE: the journal ROW carries no quality
     * field at all, so a legal UINT53 manifest claim survives healthy boot
     * and gets its row — narrowing was never on this path.                  */
    sal_fill_from_facts(&final, clip_id, mf, dir);
#if SAL_BILL_APPEND & 4u
    rc = sal_bill_append(S); /* [R11-4] the row's dedupe walk is REAL work */
    if (rc != VDOG_OK) {
        return rc;
    }
#endif
    {
        /* [R13-2] the third and last ledger write: same owed backward walk,
         * paid and performed here rather than started unpaid inside
         * cat_append_line.                                                  */
        uint8_t reconcile = 0u;

        rc = sal_journal_torn_prepay(S, &reconcile);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (reconcile != 0u) {
            return sal_tail_pause(S); /* [R13-1] replace, then resume       */
        }
    }
    {
        uint8_t hb = sal_heal_before(S); /* [R15-4] the facts row is written
                                          * by THIS pass, so is any heal it
                                          * performs on the way in          */

        if (mf->recovered != 0u) {
            rc = vdog_catalog_append_recovered(S->sd, S->cat, &final,
                                               mf->total_bytes);
        } else {
            rc = vdog_catalog_append(S->sd, S->cat, &final, mf->total_bytes);
        }
        sal_heal_note(S, hb);
    }
    if (sal_tail_refused(rc) != 0u) {
        return sal_tail_pause(S); /* [R13-1] */
    }
    if (rc == VDOG_OK) {
        S->sal->census_valid = 0u; /* the census went stale [R2-14]          */
        S->sal->census_n = 0u;
        S->sal->census_overflow = 0u;
        S->jsize_valid = 0u; /* [R9-6] the journal GREW: next scan re-stats */
    }
    return rc;
}

/* Removes the writer's own residue in the pinned order (plan §4.3): the two
 * `.part` names, then manifest.json.tmp, then active.json LAST among files,
 * then the directory. A refused rmdir becomes a quarantine, never a force. */
static int sal_dispose_residue(sal_t *S, const char *clip_id, const char *dir,
                               uint8_t with_active,
                               vdog_salvage_candidate_t *c, const char *why)
{
    static const char *const order[] = {SAL_PAY_PART, SAL_IDX_PART,
                                        SAL_MANIFEST_TMP, SAL_ACTIVE_NAME};
    uint32_t i;
    int rc = VDOG_OK;

    { /* [R4-F3] quiesce, or refuse the mutation */
        const int qrc = sal_page_close(S);

        if (qrc != VDOG_OK) {
            return qrc;
        }
    }
    if (S->dry_run != 0u) {
        c->disposed = 1u;
        return VDOG_OK;
    }
    for (i = 0u; i < 4u; ++i) {
        char path[VDOG_SD_PATH_MAX];

        if (i == 3u && with_active == 0u) {
            break;
        }
        rc = sal_join(path, sizeof(path), dir, order[i]);
        if (rc != VDOG_OK) {
            return rc;
        }
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        rc = sal_remove_ok(S->sd, path);
        if (rc != VDOG_OK) {
            return rc;
        }
    }
    { /* [R4-F3] quiesce, or refuse the mutation */
        const int qrc = sal_mutate_close(S);

        if (qrc != VDOG_OK) {
            return qrc;
        }
    }
    rc = vdog_sd_remove(S->sd, dir);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        rc = VDOG_OK;
    }
    if (rc != VDOG_OK) {
        /* The card will not let the directory go: quarantine it instead of
         * forcing, so nothing is left in a half-disposed state.            */
        return sal_act_quarantine(S, clip_id, why, (const uint64_t *)0, c,
                                    VDOG_OK, (sal_wm_t *)0);
    }
    c->disposed = 1u;
    sal_set_reason(c, why);
    return VDOG_OK;
}


/* The committed digest of a kept prefix, compared against a manifest's
 * claim without ever sealing the caller's live context. */
static int sal_sha_eq(const vdog_sha256_t *snapshot, const char *hex)
{
    uint8_t digest[32];
    vdog_sha256_t copy = *snapshot;
    char text[VDOG_SHA256_HEX_CHARS + 1u];

    if (strlen(hex) != VDOG_SHA256_HEX_CHARS) {
        return 0;
    }
    if (vdog_sha256_finish(&copy, digest) != VDOG_OK) {
        return 0;
    }
    if (vdog_sha256_to_hex(digest, text) != VDOG_OK) {
        return 0;
    }
    return (strcmp(text, hex) == 0) ? 1 : 0;
}

/* The writer's own leftovers after a proven manifest: a `.part` whose size
 * IS the manifest's declared bytes is residue and goes; one that disagrees
 * contradicts the published pair, so the clip is not ours to keep.        */
static int sal_clear_parts(sal_t *S, const char *dir)
{
    static const char *const parts[] = {SAL_PAY_PART, SAL_IDX_PART,
                                        SAL_MANIFEST_TMP};
    const uint64_t want[] = {g_facts.payload_bytes, g_facts.index_bytes, 0ull};
    uint32_t i;

    for (i = 0u; i < 3u; ++i) {
        sal_file_t f;
        char path[VDOG_SD_PATH_MAX];
        int rc = sal_probe(S, dir, parts[i], &f);

        if (rc != VDOG_OK) {
            return rc;
        }
        if (f.present == 0u) {
            continue;
        }
        if (i < 2u && f.size != want[i]) {
            return SAL_ERR_STATE; /* it contradicts the proven manifest     */
        }
        if (S->dry_run != 0u) {
            continue;
        }
        rc = sal_join(path, sizeof(path), dir, parts[i]);
        if (rc != VDOG_OK) {
            return rc;
        }
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        rc = sal_remove_ok(S->sd, path);
        if (rc != VDOG_OK) {
            return rc;
        }
    }
    /* [R1-01] cleanup finished: the completed-verification checkpoint
     * that a budget pause inside this loop would have resumed from is
     * no longer owed. A non-OK return above keeps it only until its
     * call site, which retires it on every non-budget error [R2-01];
     * only a budget pause resumes on the EOF hop, not a full re-read. */
    if (S->sal != NULL) {
        S->sal->vf_active = 0u;
        S->sal->vf_inframe = 0u;
    }
    return VDOG_OK;
}

/* A proven clip whose row is missing must appear in /clips; a row whose
 * projection disagrees with the manifest that proves it is NOT quietly
 * papered over — the catalog is reconciled from ground truth instead
 * [R1-10], which is also why active.json is never deleted on that path.  */
static int sal_ensure_row(sal_t *S, const char *clip_id,
                          const vdog_manifest_facts_t *mf, const char *dir,
                          const sal_row_t *row, uint8_t *conflict)
{
    int rc;

    if (conflict != NULL) {
        *conflict = 0u;
    }

    if (row->found == 0u) {
        rc = sal_journal_facts(S, clip_id, mf, dir);
        if (rc == VDOG_ERR_SALVAGE_BUDGET) {
            /* [R11-4] the row's dedupe walk is a PAUSE, not a verdict: a
             * grant that cannot pay for it stops the pass RESUMABLY. A
             * budget stop must never be dressed up as a journal fault —
             * that would burn a reconcile attempt and refuse the card for
             * nothing more than an under-funded caller.                    */
            return rc;
        }
        if (rc != VDOG_OK) {
            /* a row the card will not take is a JOURNAL failure: the pass
             * reports it as such and the old journal stays authoritative  */
            if (S->rep->first_error == VDOG_OK) {
                S->rep->first_error = rc;
            }
            return VDOG_ERR_SALVAGE_JOURNAL;
        }
        return VDOG_OK;
    }
    if (row->order != mf->capture_order ||
        row->e.frame_count != mf->frame_count ||
        row->e.bytes != mf->total_bytes ||
        row->e.duration_us != mf->duration_us ||
        row->e.recovered != mf->recovered ||
        strcmp(row->e.close_reason, mf->close_reason) != 0 ||
        strcmp(row->e.start_utc, mf->start_utc) != 0) {
        if (S->sal != NULL) {
            S->sal->need_reconcile = 1u; /* rebuild from ground truth        */
        }
        S->rep->journal_damaged = 1u;
        if (conflict != NULL) {
            /* [R2-10] the caller must HOLD active.json until the rebuild
             * commits — the row that lies is retired only by the ground
             * truth, never by deleting the clip's last live record.        */
            *conflict = 1u;
        }
    }
    return VDOG_OK;
}

/* Every refusal to prove a clip archives it (plan §4.1) and says so in the
 * candidate row with the frozen reason vocabulary. */
static int sal_act_quarantine(sal_t *S, const char *clip_id, const char *why,
                              const uint64_t *order,
                              vdog_salvage_candidate_t *c, int err,
                              sal_wm_t *wm)
{
    int rc;

    { /* [R4-F3] quiesce, or refuse the mutation */
        const int qrc = sal_page_close(S);

        if (qrc != VDOG_OK) {
            return qrc;
        }
    }
    rc = sal_quarantine(S, clip_id, why, why, order, wm);

    if (rc == VDOG_OK) {
        c->quarantined = 1u;
        sal_set_reason(c, why);
        /* [R1-2] A journal row that names an archived clip is a lie the
         * catalog must not keep: only the ground-truth rebuild retires it,
         * so an archive DEMANDS one. Without this the clip would still be
         * enumerable on /clips while its bytes sit under quarantine/.      */
        if (S->sal != NULL) {
            S->sal->need_reconcile = 1u;
        }
        if (err != VDOG_OK && c->first_error == VDOG_OK) {
            c->first_error = err; /* the card-level cause stays visible     */
        }
    } else if (rc == VDOG_ERR_SALVAGE_QUARANTINE_FULL) {
        c->first_error = rc; /* a full archive is a hard refusal            */
    } else {
        /* [R2-5] a quarantine that could not be done is a HARD failure:
         * the clip is neither archived nor left serving as if proven. The
         * pass returns the error and the mount stays refused — a refusal
         * to destroy is never silently converted into "continue".           */
        if (c->first_error == VDOG_OK) {
            c->first_error = rc;
        }
        if (S->rep->first_error == VDOG_OK) {
            S->rep->first_error = rc;
        }
    }
    return rc;
}

/* The one-name-per-file facts of plan §4.1, gathered by stat (a dirent
 * carries no size) plus ONE listing for the foreign/empty questions.      */
static int sal_act_dir(sal_t *S, const char *clip_id, uint8_t tombstoned,
                       const sal_row_t *row, vdog_salvage_candidate_t *c,
                       int rep_idx, sal_wm_t *wm)
{
    char dir[VDOG_SD_PATH_MAX];
    sal_file_t act, man, man_tmp, pay, pay_p, idx, idx_p;
    sal_ent_t ents[SAL_LIST_MAX];
    const char *pay_name, *idx_name;
    uint32_t n = 0u, total = 0u, i;
    uint8_t foreign = 0u, hostile = 0u, m_ok = 0u, a_ok = 0u;
    uint8_t stale_active = 0u;
    uint8_t preempt = 0u; /* [R2-7] manifest precedence over duplicate names */
    sal_pair_t p;
    int rc;

    memset(c, 0, sizeof(*c));
    (void)snprintf(c->clip_id, sizeof(c->clip_id), "%s", clip_id);
    memset(&p, 0, sizeof(p));
    rc = sal_clip_dir(S, clip_id, dir, sizeof(dir));
    if (rc != VDOG_OK) {
        c->first_error = rc;
        return rc;
    }
    rc = sal_list(S, dir, ents, SAL_LIST_MAX, &n, &total);
    if (rc != VDOG_OK) {
        c->first_error = rc;
        return rc;
    }
    for (i = 0u; i < n; ++i) {
        if (ents[i].is_dir != 0u) {
            hostile = 1u;
            continue;
        }
        if (sal_ieq(ents[i].name, SAL_ACTIVE_NAME) ||
            sal_ieq(ents[i].name, SAL_MANIFEST_NAME) ||
            sal_ieq(ents[i].name, SAL_MANIFEST_TMP) ||
            sal_ieq(ents[i].name, SAL_PAY_NAME) ||
            sal_ieq(ents[i].name, SAL_PAY_PART) ||
            sal_ieq(ents[i].name, SAL_IDX_NAME) ||
            sal_ieq(ents[i].name, SAL_IDX_PART)) {
            continue;
        }
        ++foreign;
    }
    rc = sal_probe(S, dir, SAL_ACTIVE_NAME, &act);
    if (rc == VDOG_OK) {
        rc = sal_probe(S, dir, SAL_MANIFEST_NAME, &man);
    }
    if (rc == VDOG_OK) {
        rc = sal_probe(S, dir, SAL_MANIFEST_TMP, &man_tmp);
    }
    if (rc == VDOG_OK) {
        rc = sal_probe(S, dir, SAL_PAY_NAME, &pay);
    }
    if (rc == VDOG_OK) {
        rc = sal_probe(S, dir, SAL_PAY_PART, &pay_p);
    }
    if (rc == VDOG_OK) {
        rc = sal_probe(S, dir, SAL_IDX_NAME, &idx);
    }
    if (rc == VDOG_OK) {
        rc = sal_probe(S, dir, SAL_IDX_PART, &idx_p);
    }
    if (rc != VDOG_OK) {
        c->first_error = rc;
        return rc;
    }
    if (act.is_dir != 0u || man.is_dir != 0u || pay.is_dir != 0u ||
        pay_p.is_dir != 0u || idx.is_dir != 0u || idx_p.is_dir != 0u) {
        hostile = 1u;
    }
    /* manifest.json.tmp is writer residue and NEVER a claim: it goes first
     * (plan §4.1), so the later rename cannot collide with it.              */
    if (man_tmp.present != 0u && S->dry_run == 0u) {
        char path[VDOG_SD_PATH_MAX];

        rc = sal_join(path, sizeof(path), dir, SAL_MANIFEST_TMP);
        if (rc == VDOG_OK) {
            { /* [R4-F3] quiesce, or refuse the mutation */
                const int qrc = sal_mutate_close(S);

                if (qrc != VDOG_OK) {
                    return qrc;
                }
            }
            rc = sal_remove_ok(S->sd, path);
        }
        if (rc != VDOG_OK) {
            c->first_error = rc;
            return rc;
        }
    }
    c->active_ok = 0u;
    c->has_active = (act.present != 0u) ? 1u : 0u;
    c->has_manifest = (man.present != 0u) ? 1u : 0u;
    c->has_parts = (pay_p.present != 0u || idx_p.present != 0u) ? 1u : 0u;
    c->has_finals = (pay.present != 0u && idx.present != 0u) ? 1u : 0u;

    if (tombstoned != 0u) {
        sal_set_reason(c, "tombstoned");
        return VDOG_OK; /* replay owns this directory: never resurrected    */
    }
    /* [R1-8] ONLY a zero-entry directory is disposal residue. Anything else
     * without BOTH records is unprovable and gets archived, never removed. */
    if (act.present == 0u && man.present == 0u) {
        if (total == 0u) {
            return sal_dispose_residue(S, clip_id, dir, 0u, c,
                                       VDOG_SALVAGE_R_NO_INFO);
        }
        return sal_act_quarantine(S, clip_id, VDOG_SALVAGE_R_NO_INFO,
                                  NULL, c, VDOG_OK, wm);
    }
    if (total > n || foreign != 0u || hostile != 0u) {
        const uint64_t *claim = (const uint64_t *)0;

        /* [R4-6] active.json may be the SOLE durable claim this order ever
         * made: parse it before the archive retires the intent, so the
         * hold lands in the journal and the order is never re-issued.     */
        if (act.present != 0u) {
            uint8_t ok = 0u;

            rc = sal_read_active(S, clip_id, &g_active, &ok);
            if (rc != VDOG_OK) {
                /* [R5-6] an unreadable SOLE active claim must not be
                 * dropped on the floor: the directory may not MOVE until
                 * its order is provably held. Fail closed BEFORE any
                 * mutation — the pass retries with a fresh grant.        */
                c->first_error = rc;
                return rc;
            }
            if (ok != 0u && strcmp(g_active.clip_id, clip_id) == 0) {
                claim = &g_active.capture_order;
            }
        }
        return sal_act_quarantine(S, clip_id, VDOG_SALVAGE_R_AMBIGUOUS,
                                  claim, c, VDOG_OK, wm);
    }
    if (act.present != 0u) {
        rc = sal_read_active(S, clip_id, &g_active, &a_ok);
        if (rc != VDOG_OK) {
            c->first_error = rc;
            return rc;
        }
        c->active_ok = (a_ok != 0u) ? 1u : 0u;
        if (a_ok == 0u || strcmp(g_active.clip_id, clip_id) != 0) {
            if (man.present == 0u) {
                return sal_act_quarantine(S, clip_id, VDOG_SALVAGE_R_PROFILE,
                                          (a_ok != 0u) ? &g_active.capture_order
                                                       : (const uint64_t *)0,
                                          c, VDOG_OK, (sal_wm_t *)0);
            }
            /* a manifest exists: it outranks a claim salvage cannot read,
             * so the manifest branch below decides [H1-2]                  */
            stale_active = 1u;
        } else {
            c->capture_order = g_active.capture_order;
        }
    }
    /* [R2-8] ONE streaming probe reads the manifest for the whole
     * classification (identity-bound clip_id: a foreign record never
     * answers ok, so the old digest/foreign re-reads were dead code).     */
    if (man.present != 0u) {
        rc = sal_read_manifest(S, clip_id, &g_facts, &m_ok);
        if (rc != VDOG_OK) {
            c->first_error = rc;
            return rc;
        }
    }
    {
        /* Only a valid active record for THIS clip may lend its order; an
         * invalid/foreign active.json must never pass a bogus capture_order
         * to quarantine. Fall back to the manifest's order when it is the
         * one witness that did validate. */
        const uint64_t *ord =
            (a_ok != 0u && strcmp(g_active.clip_id, clip_id) == 0)
                ? &g_active.capture_order
                : ((m_ok != 0u) ? &g_facts.capture_order
                                : (const uint64_t *)0);

        /* [R2-7] a canonical manifest whose BOTH finals sit on the card at
         * the declared sizes is manifest PRECEDENCE (plan §4.4; frozen
         * active-manifest-precedence-divergent): duplicated final and
         * .part names are the writer's crash residue, not an ambiguity —
         * the deep verification in the manifest branch owns the verdict.  */
        if (man.present != 0u && m_ok != 0u &&
            pay.present != 0u && idx.present != 0u &&
            pay.size == g_facts.payload_bytes &&
            idx.size == g_facts.index_bytes) {
            preempt = 1u;
        }
        if (preempt == 0u) {
            if (pay.present != 0u && pay_p.present != 0u) {
                return sal_act_quarantine(S, clip_id,
                                          VDOG_SALVAGE_R_AMBIGUOUS,
                                          ord, c, VDOG_OK, wm);
            }
            if (idx.present != 0u && idx_p.present != 0u) {
                return sal_act_quarantine(S, clip_id,
                                          VDOG_SALVAGE_R_AMBIGUOUS,
                                          ord, c, VDOG_OK, wm);
            }
        }
    }
    /* ---- the manifest branch ------------------------------------------ */
    if (man.present != 0u) {
        if (m_ok != 0u) {
            c->manifest_ok = 1u;
            c->capture_order = g_facts.capture_order;
            if (stale_active != 0u) {
                /* The writer's LAST step is removing its own active.json; a
                 * crash there leaves a record that contradicts a clip the
                 * journal already serves. When the manifest is valid, BOTH
                 * finals sit at the declared sizes and the row is already
                 * journalled, the clip was proven by the writer's own
                 * finalize: the stale record retires — no re-read, and the
                 * bytes stay exactly as they are [R1-7].                   */
                if (pay.present == 0u || idx.present == 0u ||
                    pay.size != g_facts.payload_bytes ||
                    idx.size != g_facts.index_bytes) {
                    return sal_act_quarantine(S, clip_id,
                                              VDOG_SALVAGE_R_FINAL_BAD,
                                              &g_facts.capture_order, c,
                                              VDOG_OK, wm);
                }
                {
                    /* [R2-7] retiring the writer's leftover demands PROVING
                     * the manifest it contradicts: stat sizes and a journal
                     * row are NOT proof (same-length corrupted media is
                     * invisible to both). Deep-verify the finals — index
                     * chain, every frame CRC, both SHA-256 digests — and
                     * only then does active.json go.                       */
                    char fp[VDOG_SD_PATH_MAX];
                    char fi[VDOG_SD_PATH_MAX];

                    rc = sal_join(fp, sizeof(fp), dir, SAL_PAY_NAME);
                    if (rc == VDOG_OK) {
                        rc = sal_join(fi, sizeof(fi), dir, SAL_IDX_NAME);
                    }
                    if (rc != VDOG_OK) {
                        c->first_error = rc;
                        return rc;
                    }
                    rc = sal_verify_pair(S, fp, fi, (uint16_t)g_facts.width,
                                         (uint16_t)g_facts.height, &p);
                    if (rc != VDOG_OK) {
                        c->first_error = rc;
                        return rc;
                    }
                    c->scanned_bytes = p.payload_bytes + p.index_bytes;
                    S->rep->bytes_scanned += c->scanned_bytes;
                    if (p.dims_ok == 0u) {
                        /* [R4-7] the media contradicts the manifest's OWN
                         * geometry claim: size-matching finals prove the
                         * BYTES, never the manifest. An unproven manifest
                         * carries NO verdict — its veto dies with it. The
                         * FAIL path below removes it and active.json, the
                         * writer's own word, carries the recovery.         */
                        goto manifest_unproven;
                    }
                    if (p.complete == 0u ||
                        p.frames != g_facts.frame_count ||
                        p.payload_bytes != g_facts.payload_bytes ||
                        p.index_bytes != g_facts.index_bytes ||
                        sal_sha_eq(&p.psha, g_facts.payload_sha256) == 0 ||
                        sal_sha_eq(&p.xsha, g_facts.index_sha256) == 0) {
                        /* [R6-6] with active.json present but UNREADABLE
                         * (stale_active) a digest disagreement is not a
                         * proven-bad final: it is an UNRESOLVED claim —
                         * the ambiguity reason owns it, zero deletions.   */
                        return sal_act_quarantine(S, clip_id,
                                                  (stale_active != 0u)
                                                    ? VDOG_SALVAGE_R_AMBIGUOUS
                                                    : VDOG_SALVAGE_R_FINAL_BAD,
                                                  &g_facts.capture_order, c,
                                                  VDOG_OK, wm);
                    }
                }
                if (row->found == 0u || row->order != g_facts.capture_order) {
                    /* nothing proves the row was ever written: fall back to
                     * the manifest-precedence verification below            */
                    stale_active = 0u;
                } else {
                    uint8_t conflict = 0u;
                    char stale[VDOG_SD_PATH_MAX];

                    c->media_proof = 1u;
                    c->media_ok = 1u;
                    c->payload_bytes = pay.size;
                    c->index_bytes = idx.size;
                    c->frame_count = g_facts.frame_count;
                    rc = sal_ensure_row(S, clip_id, &g_facts, dir, row,
                                        &conflict);
                    if (rc != VDOG_OK) {
                        c->first_error = rc;
                        return rc;
                    }
                    rc = sal_clear_parts(S, dir);
                    /* [R2-01] a terminal cleanup error is not a budget
                     * pause: retire the completed-verification checkpoint
                     * on VDOG_OK and on every non-budget error; only
                     * VDOG_ERR_SALVAGE_BUDGET keeps it for the EOF hop. */
                    if (rc != VDOG_ERR_SALVAGE_BUDGET && S->sal != NULL) {
                        S->sal->vf_active = 0u;
                        S->sal->vf_inframe = 0u;
                    }
                    if (rc != VDOG_OK) {
                        c->first_error = rc;
                        return rc;
                    }
                    /* [R2-10] with a conflicting row the rebuild owns the
                     * retirement — active.json (and the clip's visibility)
                     * survives until the replacement journal commits; the
                     * next boot's deep-verified stale path discharges it. */
                    if (S->dry_run == 0u && conflict == 0u) {
                        rc = sal_join(stale, sizeof(stale), dir,
                                      SAL_ACTIVE_NAME);
                        if (rc == VDOG_OK) {
                            { /* [R4-F3] quiesce, or refuse the mutation */
                                const int qrc = sal_mutate_close(S);

                                if (qrc != VDOG_OK) {
                                    return qrc;
                                }
                            }
                            rc = sal_remove_ok(S->sd, stale);
                        }
                        if (rc != VDOG_OK) {
                            c->first_error = rc;
                            return rc;
                        }
                    } else if (conflict != 0u) {
                        rc = sal_defer(S, clip_id, rep_idx); /* [R3-5]     *
                                                        * discharge once the *
                                                        * rebuild commits    */
                        if (rc != VDOG_OK &&
                            rc != VDOG_ERR_SALVAGE_DEFER_FULL) {
                            /* [R5-4] only a genuine fault fails closed; an
                             * overflowed queue keeps the pass running with
                             * defer_failed gating the mount.               */
                            c->first_error = rc;
                            return rc;
                        }
                        /* [R7-3] an OVERFLOWED queue means the active.json
                         * cleanup was NOT queued - preservation is still
                         * OWED. Marking the row terminal here would let
                         * the re-sweep skip it (sal_seen_candidate) and the
                         * boot answer READY with the clip still active.
                         * Only a QUEUED discharge may close the row.      */
                        if (rc == VDOG_ERR_SALVAGE_DEFER_FULL) {
                            return VDOG_OK;
                        }
                    }
                    c->preserved = 1u;
                    return VDOG_OK;
                }
            }
            if (act.present == 0u) {
                /* "no active.json, valid manifest": published when the two
                 * finals are on the card AT THE DECLARED SIZES [R1-9];
                 * anything else violates the manifest ⇒ quarantine, with NO
                 * mutation of the finals.                                   */
                if (g_facts.frame_count == 0ull) {
                    /* [R1-8] a final whose OWN manifest claims zero frames
                     * was never a clip: it is evidence under the frozen
                     * zero-frame-final reason, never an inert published
                     * directory the pass walks past.                        */
                    return sal_act_quarantine(S, clip_id,
                                              VDOG_SALVAGE_R_ZERO_FRAME,
                                              &g_facts.capture_order, c,
                                              VDOG_OK, wm);
                }
                if (!pay.present || !idx.present ||
                    pay.size != g_facts.payload_bytes ||
                    idx.size != g_facts.index_bytes) {
                    c->media_proof = 2u;
                    return sal_act_quarantine(S, clip_id,
                                              VDOG_SALVAGE_R_FINAL_BAD,
                                              &g_facts.capture_order, c, VDOG_OK, wm);
                }
                c->media_proof = 1u;
                c->media_ok = 1u;
                c->payload_bytes = pay.size;
                c->index_bytes = idx.size;
                c->frame_count = g_facts.frame_count;
                /* [R2-13] a legal UINT53 quality in a finalized manifest is
                 * no reason to archive: the row never carried it.           */
                if (g_facts.payload_bytes + g_facts.index_bytes !=
                    g_facts.total_bytes) {
                    return sal_act_quarantine(S, clip_id,
                                              VDOG_SALVAGE_R_FINAL_BAD,
                                              &g_facts.capture_order, c, VDOG_OK, wm);
                }
                if (pay_p.present != 0u || idx_p.present != 0u) {
                    char dp[VDOG_SD_PATH_MAX];
                    char di[VDOG_SD_PATH_MAX];

                    /* [R6-6] a DUPLICATE spelling voids the mere same-size
                     * match: a .part beside a same-length damaged final is
                     * suspicious (docs/specs/firmware.md:114-118) and must
                     * never stay visible unverified. FULL deep manifest
                     * proof owns the verdict; on failure the directory is
                     * QUARANTINED with the ambiguity reason and NEITHER
                     * spelling is deleted.                                 */
                    rc = sal_join(dp, sizeof(dp), dir, SAL_PAY_NAME);
                    if (rc == VDOG_OK) {
                        rc = sal_join(di, sizeof(di), dir, SAL_IDX_NAME);
                    }
                    if (rc != VDOG_OK) {
                        c->first_error = rc;
                        return rc;
                    }
                    rc = sal_verify_pair(S, dp, di,
                                         (uint16_t)g_facts.width,
                                         (uint16_t)g_facts.height, &p);
                    if (rc != VDOG_OK) {
                        c->first_error = rc;
                        return rc;
                    }
                    c->scanned_bytes = p.payload_bytes + p.index_bytes;
                    S->rep->bytes_scanned += c->scanned_bytes;
                    if (p.dims_ok == 0u || p.complete == 0u ||
                        p.frames != g_facts.frame_count ||
                        p.payload_bytes != g_facts.payload_bytes ||
                        p.index_bytes != g_facts.index_bytes ||
                        sal_sha_eq(&p.psha, g_facts.payload_sha256) == 0 ||
                        sal_sha_eq(&p.xsha, g_facts.index_sha256) == 0) {
                        return sal_act_quarantine(S, clip_id,
                                                  VDOG_SALVAGE_R_AMBIGUOUS,
                                                  &g_facts.capture_order, c,
                                                  VDOG_OK, wm);
                    }
                }
                /* Deep verification has succeeded (a .part spelling was
                 * present): retire matching .part leftovers now, instead of
                 * leaving them to trigger a full SHA-256 re-scan on every
                 * future boot. With no .part files there is nothing to
                 * clear, and probing would only spend grant. */
                if (pay_p.present != 0u || idx_p.present != 0u) {
                    rc = sal_clear_parts(S, dir);
                    /* [R2-01] a terminal cleanup error is not a budget
                     * pause: retire the completed-verification checkpoint
                     * on VDOG_OK and on every non-budget error; only
                     * VDOG_ERR_SALVAGE_BUDGET keeps it for the EOF hop. */
                    if (rc != VDOG_ERR_SALVAGE_BUDGET && S->sal != NULL) {
                        S->sal->vf_active = 0u;
                        S->sal->vf_inframe = 0u;
                    }
                    if (rc != VDOG_OK) {
                        c->first_error = rc;
                        return rc;
                    }
                }
                {
                    uint8_t conflict = 0u;

                    rc = sal_ensure_row(S, clip_id, &g_facts, dir, row,
                                        &conflict);
                }
                if (rc != VDOG_OK) {
                    c->first_error = rc;
                    return rc;
                }
                c->preserved = 1u;
                return VDOG_OK;
            }
            /* active + valid manifest ⇒ DEEP VERIFY FIRST [R1-7]: the
             * manifest is a claim, not evidence. The finals must exist as
             * files at the declared sizes and every byte must re-verify.   */
            if (pay.present == 0u || idx.present == 0u) {
                c->media_proof = 2u;
            } else {
                c->media_proof = (pay.size == g_facts.payload_bytes &&
                                  idx.size == g_facts.index_bytes)
                    ? 1u
                    : 2u;
            }
            /* [R3-8] an UNPROVEN manifest (finals absent or wrong-sized:
             * media_proof == 2) carries no verdict: its profile claims are
             * DISCARDED and the active .part pair is judged from
             * active.json below. The gate fires only once the finals have
             * actually PROVEN the manifest.                                 */
            if (c->media_proof == 1u) {
                char fp[VDOG_SD_PATH_MAX];
                char fi[VDOG_SD_PATH_MAX];
                uint8_t conflict = 0u;

                rc = sal_join(fp, sizeof(fp), dir, SAL_PAY_NAME);
                if (rc == VDOG_OK) {
                    rc = sal_join(fi, sizeof(fi), dir, SAL_IDX_NAME);
                }
                if (rc != VDOG_OK) {
                    c->first_error = rc;
                    return rc;
                }
                /* [R2-7] under manifest precedence the manifest's own
                 * declared geometry is the claim under test — the stale
                 * active.json's numbers can veto nothing.                  */
                rc = sal_verify_pair(S, fp, fi,
                                     (uint16_t)((preempt != 0u)
                                                    ? g_facts.width
                                                    : g_active.width),
                                     (uint16_t)((preempt != 0u)
                                                    ? g_facts.height
                                                    : g_active.height),
                                     &p);
                if (rc != VDOG_OK) {
                    c->first_error = rc;
                    return rc;
                }
                c->scanned_bytes = p.payload_bytes + p.index_bytes;
                S->rep->bytes_scanned += c->scanned_bytes;
                /* [R4-7] a manifest whose OWN claimed geometry the media
                 * contradicts is UNPROVEN — size-matching finals prove the
                 * bytes, not the manifest. Under precedence (preempt) the
                 * claim under test was the manifest's, so its verdict dies
                 * with it: fall through to the FAIL path, discard the
                 * manifest and attempt recovery from active.json. Only a
                 * media-vs-ACTIVE disagreement (the writer's own claim)
                 * still quarantines.                                       */
                if (p.dims_ok == 0u && preempt == 0u) {
                    return sal_act_quarantine(S, clip_id,
                                              VDOG_SALVAGE_R_DIMENSIONS,
                                              &g_facts.capture_order, c, VDOG_OK, wm);
                }
                if (p.dims_ok != 0u &&
                    p.complete != 0u && p.frames == g_facts.frame_count &&
                    p.payload_bytes == g_facts.payload_bytes &&
                    p.index_bytes == g_facts.index_bytes &&
                    sal_sha_eq(&p.psha, g_facts.payload_sha256) != 0 &&
                    sal_sha_eq(&p.xsha, g_facts.index_sha256) != 0) {
                    /* [R3-8] the manifest is PROVEN now — only THEN may its
                     * profile speak. With no duplicate pair (preempt == 0)
                     * active.json is still the writer's last word: two
                     * proven records disagreeing is one of them LYING.      */
                    if (preempt == 0u &&
                        (g_facts.width != g_active.width ||
                         g_facts.height != g_active.height ||
                         g_facts.nominal_fps != g_active.nominal_fps ||
                         g_facts.jpeg_quality != g_active.jpeg_quality ||
                         g_facts.start_boot_us != g_active.start_boot_us)) {
                        return sal_act_quarantine(
                            S, clip_id, VDOG_SALVAGE_R_PROFILE,
                            &g_facts.capture_order, c, VDOG_OK, wm);
                    }
                    /* PASS: manifest precedence. The bytes and the manifest
                     * stay EXACTLY as they are; the writer's leftovers go;
                     * the row is guaranteed; active.json retires.          */
                    c->media_ok = 1u;
                    c->payload_bytes = p.payload_bytes;
                    c->index_bytes = p.index_bytes;
                    c->frame_count = p.frames;
                    conflict = 0u;
                    rc = sal_clear_parts(S, dir);
                    /* [R2-01] a terminal cleanup error is not a budget
                     * pause: retire the completed-verification checkpoint
                     * on VDOG_OK and on every non-budget error; only
                     * VDOG_ERR_SALVAGE_BUDGET keeps it for the EOF hop. */
                    if (rc != VDOG_ERR_SALVAGE_BUDGET && S->sal != NULL) {
                        S->sal->vf_active = 0u;
                        S->sal->vf_inframe = 0u;
                    }
                    if (rc != VDOG_OK) {
                        c->first_error = rc;
                        return rc;
                    }
                    /* [R2-13] no quality gate: the row carries no quality
                     * field, and the manifest keeps its UINT53 claim
                     * verbatim.                                             */
                    rc = sal_ensure_row(S, clip_id, &g_facts, dir, row,
                                        &conflict);
                    if (rc != VDOG_OK) {
                        c->first_error = rc;
                        return rc;
                    }
                    /* [R2-10] a conflicting row is retired ONLY by the
                     * ground-truth rebuild: active.json — the record that
                     * keeps this clip findable while the journal lies —
                     * stays until that rebuild commits.                     */
                    if (S->dry_run == 0u && conflict == 0u) {
                        char path[VDOG_SD_PATH_MAX];

                        rc = sal_join(path, sizeof(path), dir,
                                      SAL_ACTIVE_NAME);
                        if (rc == VDOG_OK) {
                            { /* [R4-F3] quiesce, or refuse the mutation */
                                const int qrc = sal_mutate_close(S);

                                if (qrc != VDOG_OK) {
                                    return qrc;
                                }
                            }
                            rc = sal_remove_ok(S->sd, path);
                        }
                        if (rc != VDOG_OK) {
                            c->first_error = rc;
                            return rc;
                        }
                    } else if (conflict != 0u) {
                        rc = sal_defer(S, clip_id, rep_idx); /* [R3-5]     *
                                                        * discharge once the *
                                                        * rebuild commits    */
                        if (rc != VDOG_OK &&
                            rc != VDOG_ERR_SALVAGE_DEFER_FULL) {
                            /* [R5-4] only a genuine fault fails closed; an
                             * overflowed queue keeps the pass running with
                             * defer_failed gating the mount.               */
                            c->first_error = rc;
                            return rc;
                        }
                        /* [R7-3] an OVERFLOWED queue means the active.json
                         * cleanup was NOT queued - preservation is still
                         * OWED. Marking the row terminal here would let
                         * the re-sweep skip it (sal_seen_candidate) and the
                         * boot answer READY with the clip still active.
                         * Only a QUEUED discharge may close the row.      */
                        if (rc == VDOG_ERR_SALVAGE_DEFER_FULL) {
                            return VDOG_OK;
                        }
                    }
                    c->preserved = 1u;
                    return VDOG_OK;
                }
            }
 manifest_unproven:
            /* [R5-5] Frozen Media v1 §6: when BOTH spellings of a media
             * file sit on the card and the manifest could NOT be deep-
             * proven, precedence is UNPROVEN and the ambiguity is not
             * salvage's to resolve: archive the clip and delete NEITHER
             * spelling. The single-spelling fallback below stays exactly
             * as frozen: an unproven manifest carries no verdict, and
             * active.json, the writer's own word, carries the recovery.  */
            if ((pay.present != 0u && pay_p.present != 0u) ||
                (idx.present != 0u && idx_p.present != 0u)) {
                return sal_act_quarantine(S, clip_id,
                                          VDOG_SALVAGE_R_AMBIGUOUS,
                                          (act.present != 0u && a_ok != 0u)
                                              ? &g_active.capture_order
                                              : &g_facts.capture_order,
                                          c, VDOG_OK, wm);
            }
            /* FAIL: the manifest is unverifiable. Removing it is permitted
             * ONLY because active.json is present to carry the clip [H1-2],
             * and it also clears the collision the later rename would hit. */
            if (S->dry_run == 0u) {
                char path[VDOG_SD_PATH_MAX];

                rc = sal_join(path, sizeof(path), dir, SAL_MANIFEST_NAME);
                if (rc == VDOG_OK) {
                    { /* [R4-F3] quiesce, or refuse the mutation */
                        const int qrc = sal_mutate_close(S);

                        if (qrc != VDOG_OK) {
                            return qrc;
                        }
                    }
                    rc = sal_remove_ok(S->sd, path);
                }
                if (rc != VDOG_OK) {
                    c->first_error = rc;
                    return rc;
                }
            }
        } else if (act.present == 0u) {
            /* no active, and the manifest is not a canonical record of this
             * clip either: nothing here proves a clip ⇒ archive, never
             * guess (plan §4.1).                                            */
            return sal_act_quarantine(S, clip_id, VDOG_SALVAGE_R_NO_INFO,
                                      NULL, c, VDOG_OK, wm);
        }
        /* active + invalid manifest ⇒ torn-manifest ⇒ treat as no-manifest
         * and prefix-repair (fixture active-torn-manifest-recovers).       */
        if (S->dry_run == 0u && man.present != 0u && m_ok == 0u) {
            char path[VDOG_SD_PATH_MAX];

            rc = sal_join(path, sizeof(path), dir, SAL_MANIFEST_NAME);
            if (rc == VDOG_OK) {
                { /* [R4-F3] quiesce, or refuse the mutation */
                    const int qrc = sal_mutate_close(S);

                    if (qrc != VDOG_OK) {
                        return qrc;
                    }
                }
                rc = sal_remove_ok(S->sd, path);
            }
            if (rc != VDOG_OK) {
                c->first_error = rc;
                return rc;
            }
        }
    } else if (act.present == 0u) {
        return VDOG_OK; /* nothing was ever claimed here                     */
    }

    /* ---- prefix repair (§4.2) ----------------------------------------- */
    pay_name = (pay.present != 0u) ? SAL_PAY_NAME
                                   : ((pay_p.present != 0u) ? SAL_PAY_PART
                                                            : (const char *)0);
    idx_name = (idx.present != 0u) ? SAL_IDX_NAME
                                   : ((idx_p.present != 0u) ? SAL_IDX_PART
                                                            : (const char *)0);
    if (pay_name == NULL || idx_name == NULL) {
        if (pay.present != 0u || idx.present != 0u) {
            return sal_act_quarantine(S, clip_id, VDOG_SALVAGE_R_ZERO_FRAME,
                                      &g_active.capture_order, c, VDOG_OK, wm);
        }
        /* [R3-7] active.json may be the ONLY durable claim this order ever
         * made: park it in the journal BEFORE the disposal retires it.     */
        if (act.present != 0u && a_ok != 0u) {
            rc = sal_hold_order(S, wm, g_active.capture_order);
            if (rc != VDOG_OK) {
                c->first_error = rc;
                return rc;
            }
        }
        return sal_dispose_residue(S, clip_id, dir, 1u, c,
                                   VDOG_SALVAGE_R_ZERO_FRAME);
    }
    {
        char fp[VDOG_SD_PATH_MAX];
        char fi[VDOG_SD_PATH_MAX];

        rc = sal_join(fp, sizeof(fp), dir, pay_name);
        if (rc == VDOG_OK) {
            rc = sal_join(fi, sizeof(fi), dir, idx_name);
        }
        if (rc != VDOG_OK) {
            c->first_error = rc;
            return rc;
        }
        rc = sal_verify_pair(S, fp, fi, g_active.width, g_active.height, &p);
        if (rc != VDOG_OK) {
            c->first_error = rc;
            return rc;
        }
    }
    c->scanned_bytes = p.payload_bytes + p.index_bytes;
    S->rep->bytes_scanned += c->scanned_bytes;
    c->media_ok = (p.complete != 0u) ? 1u : 0u;
    c->media_proof = 1u; /* the pair was read and hashed to its true end    */
    c->payload_bytes = p.payload_bytes;
    c->index_bytes = p.index_bytes;
    c->frame_count = p.frames;
    if (p.dims_ok == 0u) {
        /* A CRC-valid frame whose SOF disagrees with the record's own
         * profile: the record is lying, so the clip is archived [B3-2].    */
        return sal_act_quarantine(S, clip_id, VDOG_SALVAGE_R_DIMENSIONS,
                                  &g_active.capture_order, c, VDOG_OK, wm);
    }
    /* [R1-1][R2-1][R3-9] Once at least one frame is PROVEN (p.frames > 0;
     * the walk rolled its SHA snapshots back to exactly that verified
     * prefix), ANY later damage — a bad CRC, a corrupt JPEG tail, a chain
     * break, a malformed index line, a range violation including
     * t_us >= 120,000,000 — is cut at the last verified frame: truncate
     * ONLY the .part files and publish. Quarantine is reserved for the
     * shapes with NOTHING proven (p.frames == 0) and for a CRC-valid SOF
     * that disagrees with the record (dims, handled above).                */
    if (p.frames == 0ull && p.cut != SAL_CUT_CLEAN &&
        p.cut != SAL_CUT_TORN && p.cut != SAL_CUT_SHORT) {
        const char *cw = VDOG_SALVAGE_R_FINAL_BAD;
        int err = VDOG_ERR_SALVAGE_FRAME;

        if (p.cut == SAL_CUT_MALFORMED || p.cut == SAL_CUT_RANGE ||
            p.cut == SAL_CUT_CHAIN) {
            cw = VDOG_SALVAGE_R_FINAL_BAD;
            err = VDOG_ERR_SALVAGE_INDEX;
        } else if (p.cut == SAL_CUT_JPEG || p.cut == SAL_CUT_JPEG_HDR ||
                   p.cut == SAL_CUT_CAP) {
            cw = VDOG_SALVAGE_R_FINAL_BAD;
            err = VDOG_ERR_SALVAGE_BAD_HEADER;
        } else if (p.cut == SAL_CUT_CRC) {
            cw = VDOG_SALVAGE_R_FINAL_BAD;
            err = VDOG_ERR_SALVAGE_FRAME;
        } else if (p.cut == SAL_CUT_DIMS) {
            cw = VDOG_SALVAGE_R_DIMENSIONS;
            err = VDOG_ERR_SALVAGE_BAD_HEADER;
        }
        return sal_act_quarantine(S, clip_id, cw, &g_active.capture_order, c,
                                  err, wm);
    }
    if (p.frames == 0ull) {
        /* Nothing was ever claimed. Only the honest power-loss shapes — an
         * empty or short pair with no accepted frame — are writer residue
         * that may be disposed; a corrupt first frame is EVIDENCE and is
         * archived whole [R1-8].                                            */
        if (pay.present != 0u || idx.present != 0u) {
            return sal_act_quarantine(S, clip_id, VDOG_SALVAGE_R_ZERO_FRAME,
                                      &g_active.capture_order, c,
                                      VDOG_ERR_SALVAGE_NO_PREFIX, wm);
        }
        /* [R3-7] the empty active pair may hold the SOLE durable claim to
         * its capture_order: reserve it in the journal (creating one when
         * the card has none) BEFORE the disposal retires active.json.      */
        if (act.present != 0u && a_ok != 0u) {
            rc = sal_hold_order(S, wm, g_active.capture_order);
            if (rc != VDOG_OK) {
                c->first_error = rc;
                return rc;
            }
        }
        return sal_dispose_residue(S, clip_id, dir, 1u, c,
                                   VDOG_SALVAGE_R_ZERO_FRAME);
    }
    /* [Q9a] a final-named file whose size is not the proven prefix sum is
     * an inconsistency, NEVER something salvage truncates.                  */
    if (pay.present != 0u && pay.size != p.payload_bytes) {
        return sal_act_quarantine(S, clip_id, VDOG_SALVAGE_R_FINAL_BAD,
                                  &g_active.capture_order, c, VDOG_OK, wm);
    }
    if (idx.present != 0u && idx.size != p.index_bytes) {
        return sal_act_quarantine(S, clip_id, VDOG_SALVAGE_R_FINAL_BAD,
                                  &g_active.capture_order, c, VDOG_OK, wm);
    }
    if (pay_p.present != 0u && pay_p.size > p.payload_bytes) {
        uint8_t did = 0u;

    rc = sal_truncate_part(S, dir, SAL_PAY_PART, p.payload_bytes, &did);
        if (rc != VDOG_OK) {
            c->first_error = rc;
            return rc;
        }
        c->truncated |= did;
    }
    if (idx_p.present != 0u && idx_p.size > p.index_bytes) {
        uint8_t did = 0u;

    rc = sal_truncate_part(S, dir, SAL_IDX_PART, p.index_bytes, &did);
        if (rc != VDOG_OK) {
            c->first_error = rc;
            return rc;
        }
        c->truncated |= did;
    }
    if (g_active.jpeg_quality > (uint64_t)UINT32_MAX) {
        /* The frozen 1.5 handoff record cannot carry that claim, and a
         * narrowed one would be a lie: archive rather than publish [R1-11]. */
        return sal_act_quarantine(S, clip_id, VDOG_SALVAGE_R_PROFILE,
                                  &g_active.capture_order, c, VDOG_OK, wm);
    }
    rc = sal_publish_prefix(S, clip_id, &g_active, &p, pay_name, idx_name,
                            row, c, rep_idx);
    if (rc != VDOG_OK) {
        c->first_error = rc;
        return rc;
    }
    (void)pay_name;
    (void)idx_name;
    return VDOG_OK;
}

/* ---------------------------------------------------------------------- */
/* Buffered line writer (the report artifact and the rebuild tmp)          */

typedef struct {
    sal_t *S;
    vdog_sd_handle_t h;
    char buf[SAL_WIN];
    uint32_t n;
    uint8_t open;
    int err;
} sal_w_t;

static int sw_flush(sal_w_t *w)
{
    uint32_t off = 0u;

    while (off < w->n) {
        uint32_t got = 0u;
        const uint32_t want = w->n - off;
        int rc = vdog_sd_write(w->S->sd, &w->h, (const uint8_t *)w->buf + off,
                               want, &got);

        if (rc != VDOG_OK) {
            return rc;
        }
        if (got == 0u) {
            return VDOG_ERR_SD_OUT_OF_SPACE;
        }
        off += got;
    }
    w->n = 0u;
    return VDOG_OK;
}

static int sw_open(sal_w_t *w, sal_t *S, const char *path)
{
    int rc;

    memset(w, 0, sizeof(*w));
    w->S = S;
    (void)sal_remove_ok(S->sd, path); /* residue is never appended to       */
    rc = vdog_sd_open_recording(S->sd, path, 1u, 1u, &w->h);
    if (rc != VDOG_OK) {
        return rc;
    }
    w->open = 1u;
    return VDOG_OK;
}

/* [R6-2] reopen the in-flight rebuild .tmp for CONTINUED writing: the
 * bytes already emitted stand, the writer resumes at EOF. size must be
 * the file's current size; the last byte is re-read (free) to position
 * the handle exactly past it.                                              */
static int sw_open_append(sal_w_t *w, sal_t *S, const char *path,
                          uint64_t size)
{
    int rc;

    memset(w, 0, sizeof(*w));
    w->S = S;
    rc = vdog_sd_open_recording(S->sd, path, 0u, 1u, &w->h);
    if (rc != VDOG_OK) {
        return rc;
    }
    w->open = 1u;
    if (size > 0ull) {
        uint8_t probe = 0u;
        uint32_t got = 0u;

        rc = vdog_sd_seek(S->sd, &w->h, size - 1ull);
        if (rc == VDOG_OK) {
            rc = vdog_sd_read(S->sd, &w->h, &probe, 1u, &got);
        }
        if (rc != VDOG_OK || got != 1u) {
            (void)vdog_sd_close(S->sd, &w->h);
            w->open = 0u;
            return (rc != VDOG_OK) ? rc : VDOG_ERR_DRIVER;
        }
    }
    return VDOG_OK;
}

static void sw_str(sal_w_t *w, const char *s)
{
    if (w->err != VDOG_OK) {
        return;
    }
    while (*s != '\0') {
        if (w->n == sizeof(w->buf)) {
            w->err = sw_flush(w);
            if (w->err != VDOG_OK) {
                return;
            }
        }
        w->buf[w->n++] = *s++;
    }
}

static void sw_u64(sal_w_t *w, uint64_t v)
{
    char text[21];

    (void)snprintf(text, sizeof(text), "%llu", (unsigned long long)v);
    sw_str(w, text);
}

static void sw_i64(sal_w_t *w, int64_t v)
{
    char text[24];

    (void)snprintf(text, sizeof(text), "%lld", (long long)v);
    sw_str(w, text);
}

/* flush + fsync + close: the bytes are durable when this answers VDOG_OK. */
static int sw_finish(sal_w_t *w)
{
    int rc;

    if (w->open == 0u) {
        return SAL_ERR_STATE;
    }
    if (w->err != VDOG_OK) {
        rc = w->err;
    } else {
        rc = sw_flush(w);
    }
    if (rc == VDOG_OK) {
        rc = vdog_sd_flush(w->S->sd, &w->h);
    }
    {
        /* [R2-12] the rebuilt journal (every buffered durable artifact) is
         * finished only when CLOSE answers VDOG_OK.                         */
        const int crc = vdog_sd_close(w->S->sd, &w->h);

        if (rc == VDOG_OK) {
            rc = crc;
        }
    }
    w->open = 0u;
    if (rc != VDOG_OK) {
        return rc;
    }
    return w->err;
}

static void sw_abort(sal_w_t *w)
{
    if (w->open != 0u) {
        (void)vdog_sd_flush(w->S->sd, &w->h);
        (void)vdog_sd_close(w->S->sd, &w->h);
        w->open = 0u;
    }
}

/* ---------------------------------------------------------------------- */
/* [R1-4] The rebuild: build catalog.jsonl.tmp from ground truth FIRST,
 * then rotate the damaged journal through the frozen damaged-N names, then
 * swap. A pass that cannot finish discards the tmp and leaves the OLD
 * journal authoritative — a partial catalog is never swapped in.         */

#define SAL_SEL_K 16u /* the K-way selection window (plan §5.5 step 2)     */

typedef struct {
    char     name[VDOG_SEG_ID_CHARS + 1u];
    uint64_t order;
} sal_sel_t;

static sal_sel_t g_sel[SAL_SEL_K];
/* g_ents (sweep window) lives with the [R9-1] park registry.           */
static vdog_salvage_candidate_t g_scand; /* [R3-2] over-cap action row */
/* [R1-12] the window's journal rows, filled by ONE scan per window.        */
static sal_row_t g_rows[SAL_LIST_MAX * 4u];

/* [R8-3] park a paused SELECTION listing. The handle AND the exact
 * enumeration position survive the budget pause (only a finished or
 * mutated pass retires them), so equal grants smaller than a whole
 * listing still advance strictly forward instead of restarting the
 * directory walk at entry zero. Every consumed entry is counted BEFORE
 * a park decision: a parked listing can never silently skip one.      */
static void sal_rp_park(sal_t *S, const vdog_sd_dir_t *d, const char *dir,
                        uint32_t skip, uint32_t seen, uint32_t kept,
                        uint32_t total)
{
    if (S->sal == NULL) {
        /* [R6-#4] [R5-#3] "nowhere to park" was true of the INSTANCE and
         * false of the module: the registry is the owner that has no session
         * behind it. Closing raw here meant a bounded refusal left an
         * enumeration the driver still held with nothing on any book naming
         * it, and the ancestor rule then refused every remove and rename
         * under the enumerated directory for the rest of the mount - while
         * this selection pass reported its own work as merely incomplete.
         * Going through the contract registers the orphan, so the next
         * release asks the card again and the mutation becomes possible.   */
        (void)sal_listing_put_down(S, SAL_PARK_RP, (vdog_sd_dir_t *)NULL,
                                   (uint8_t *)NULL, d);
        return;
    }
    if (sal_park_note(S, SAL_PARK_RP, d) != VDOG_OK) {
        /* [R11-2] every registration belongs to another session: an
         * unregistered handle may not stay open, so it retires now and
         * the selection re-lists from its window on the next grant.
         * [R5-#3] "retires now" is a REQUEST, not a fact: when the card
         * says no the claim and the registration survive (the helper claims
         * what it can), so a refused close never becomes a handle nobody can
         * name. The cursor feeders go: this listing may be closed again, it
         * may never be resumed.                                            */
        (void)sal_listing_put_down(S, SAL_PARK_RP, &S->sal->rp_d,
                                   &S->sal->rp_open, d);
        S->sal->rp_skip = 0u;
        S->sal->rp_seen = 0u;
        S->sal->rp_kept = 0u;
        S->sal->rp_total = 0u;
        S->sal->rp_dir[0] = '\0'; /* never resumable: only closable        */
        return;
    }
    S->sal->rp_d = *d;
    S->sal->rp_open = 1u;
    sal_park_stamp(S->sal, SAL_PARK_RP); /* [R9-#2] the same rule pg_gen
                                          * carries                          */
    (void)strncpy(S->sal->rp_dir, dir, sizeof(S->sal->rp_dir) - 1u);
    S->sal->rp_dir[sizeof(S->sal->rp_dir) - 1u] = '\0';
    S->sal->rp_skip = skip;
    S->sal->rp_seen = seen;
    S->sal->rp_kept = kept;
    S->sal->rp_total = total;
}

/* One bounded window of clips/ entries, starting at `skip`. */
static int sal_page(sal_t *S, const char *dir, uint32_t skip, sal_ent_t *ents,
                    uint32_t cap, uint32_t *n_out, uint32_t *total_out)
{
    vdog_sd_dir_t d;
    uint32_t seen = 0u, kept = 0u, total = 0u;
    uint8_t resume = 0u;
    int rc;

    *n_out = 0u;
    *total_out = 0u;
    memset(&d, 0, sizeof(d));
    /* [R9-#2] the same look the sweep cursor gets: my selection listing is
     * mine only while the cell still names it at my token.                */
    sal_park_self_check(S->sal, S->sd, SAL_PARK_RP);
    if (S->sal != NULL && S->sal->rp_open != 0u) {
        if (strcmp(S->sal->rp_dir, dir) == 0 && S->sal->rp_skip == skip) {
            resume = 1u; /* [R8-3] continue the listing where it paused    */
            d = S->sal->rp_d;
            seen = S->sal->rp_seen;
            kept = S->sal->rp_kept;
            total = S->sal->rp_total;
        } else {
            /* [R5-#3] A different window re-lists fresh - but only once the
             * card has actually taken the old listing down. A refusal keeps
             * the claim AND the registration and refuses this call: a pass
             * never holds two listings under one tree behind its own back. */
            rc = sal_listing_put_down(S, SAL_PARK_RP, &S->sal->rp_d,
                                      &S->sal->rp_open, &S->sal->rp_d);
            if (rc != VDOG_OK) {
                return rc;
            }
        }
    }
    if (resume == 0u) {
        /* [R7-#5] claim the RP cell before the handle exists, so the park in
         * sal_rp_park() and the close on every other exit both have a home
         * for a listing the card will not put down.                        */
        rc = sal_park_reserve(S, SAL_PARK_RP, S->sal);
        if (rc != VDOG_OK) {
            return rc;
        }
        rc = vdog_sd_dir_open(S->sd, dir, &d);
        if (rc == VDOG_ERR_SD_NO_ENTRY || rc == VDOG_ERR_SD_NOT_FOUND) {
            sal_park_unreserve(S, SAL_PARK_RP, S->sal); /* never opened      */
            return VDOG_OK;
        }
        if (rc != VDOG_OK) {
            sal_park_unreserve(S, SAL_PARK_RP, S->sal); /* nothing was opened */
            return rc;
        }
    }
    for (;;) {
        vdog_sd_dirent_t de;
        uint8_t found = 0u;

        /* [R4-9][R9-5] enumerating the card IS media work: every dir_read
         * pays, and it runs ONLY on the prepaid bounded allowance — the
         * same single-step wrapper the sweeps use, so a grant below the
         * allowance can no longer buy thousands of driver reads.        */
        rc = sal_bill_dir_read(S, &d, &de, &found);
        if (rc == VDOG_ERR_SALVAGE_BUDGET) {
            sal_rp_park(S, &d, dir, skip, seen, kept, total);
            return rc;
        }
        if (rc != VDOG_OK) {
            /* Closed before ANY action - and [R5-#3] a refusal leaves the
             * handle REACHABLE, because the read error is not the only fact
             * this call is leaving behind.                                 */
            (void)sal_listing_put_down(S, SAL_PARK_RP,
                                       (S->sal != NULL) ? &S->sal->rp_d
                                                        : (vdog_sd_dir_t *)NULL,
                                       (S->sal != NULL) ? &S->sal->rp_open
                                                        : (uint8_t *)NULL,
                                       &d);
            return rc;
        }
        if (found == 0u) {
            break;
        }
        if (de.overlong != 0u || de.name[0] == '\0' ||
            strcmp(de.name, ".") == 0 || strcmp(de.name, "..") == 0) {
            if (S->budget_left == 0ull) {
                sal_rp_park(S, &d, dir, skip, seen, kept, total);
                return VDOG_ERR_SALVAGE_BUDGET;
            }
            continue;
        }
        if (seen >= skip && kept < cap) {
            (void)memcpy(ents[kept].name, de.name, sizeof(ents[kept].name));
            ents[kept].is_dir = de.is_dir;
            ++kept;
        }
        ++seen;
        ++total;
        if (S->budget_left == 0ull) {
            sal_rp_park(S, &d, dir, skip, seen, kept, total);
            return VDOG_ERR_SALVAGE_BUDGET;
        }
    }
    /* [R5-#3][R5-#4] The listing goes down, or it stays ASKABLE. Clearing
     * the claim on a refusal is what made a refused close permanent: the
     * card still held the enumeration, this module no longer knew it
     * existed, and the live-ancestor guard then refused every quarantine
     * remove under that directory. The window is not delivered over a
     * refusal either - `ents` would be a page read from a tree this pass
     * cannot account for, and the rebuild selector may not choose from it. */
    rc = sal_listing_put_down(S, SAL_PARK_RP,
                              (S->sal != NULL) ? &S->sal->rp_d
                                               : (vdog_sd_dir_t *)NULL,
                              (S->sal != NULL) ? &S->sal->rp_open
                                               : (uint8_t *)NULL, &d);
    if (rc != VDOG_OK) {
        return rc;
    }
    *n_out = kept;
    *total_out = total;
    return VDOG_OK;
}

/* Is this directory's manifest a surviving, byte-proven record? Cheap
 * first (facts + stat [R1-9]); the caller deep-verifies what it emits. */
static int sal_manifest_survives(sal_t *S, const char *clip_id,
                                 uint8_t *survives, uint64_t *order)
{
    char dir[VDOG_SD_PATH_MAX];
    char pay[VDOG_SD_PATH_MAX];
    char idx[VDOG_SD_PATH_MAX];
    uint8_t ok = 0u, e1 = 0u, e2 = 0u, d1 = 0u, d2 = 0u;
    uint64_t s1 = 0ull, s2 = 0ull;
    int rc;

    rc = sal_clip_dir(S, clip_id, dir, sizeof(dir));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_join(pay, sizeof(pay), dir, SAL_PAY_NAME);
    if (rc == VDOG_OK) {
        rc = sal_join(idx, sizeof(idx), dir, SAL_IDX_NAME);
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    /* [R5-7] these are MEDIA stats and the catalog's manifest probe is
     * real card work: every one of them pays like any other op.           */
    if (S->budget_left < 3ull) {
        return VDOG_ERR_SALVAGE_BUDGET; /* two stats + the manifest probe   */
    }
    S->budget_left -= 3ull;
    /* [R1-9] both finals must be FILES at the declared sizes BEFORE a row
     * is journalled or the watermark advances: a manifest whose media is
     * gone is not a surviving clip, it is an inconsistency.                */
    rc = sal_stat(S->sd, pay, &e1, &d1, &s1);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_stat(S->sd, idx, &e2, &d2, &s2);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (e1 == 0u || e2 == 0u || d1 != 0u || d2 != 0u) {
        *survives = 0u; /* [R1-9] the declared media is not on the card     */
        return VDOG_OK;
    }
    rc = vdog_catalog_manifest_probe(S->sd, S->cat, clip_id, &g_facts, &ok);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (ok == 0u || s1 != g_facts.payload_bytes || s2 != g_facts.index_bytes ||
        g_facts.frame_count == 0ull ||
        g_facts.payload_bytes + g_facts.index_bytes != g_facts.total_bytes) {
        *survives = 0u;
        return VDOG_OK;
    }
    *survives = 1u;
    *order = g_facts.capture_order;
    return VDOG_OK;
}

/* [R14-1] Does a tombstone OWN this clip RIGHT NOW? Replay owns tombstoned
 * clips, so a rebuild that builds rows from the DISK resurrects what the card
 * decided to destroy — and this one did: with a valid "pruned" tombstone
 * whose replay the torn-tail refusal had interrupted, the pruned clip stood
 * on disk AND landed in the freshly swapped catalog.
 * Only a VALID intent suppresses a row: a junk tombstone authorizes
 * nothing (replay deletes it, and one that cannot be deleted fails the pass
 * CLOSED), so it must not cost a live clip its row. The clip's capture_order
 * is not lost either way — replay folds it into the watermark before the
 * tombstone goes away, and the rebuild's last word is the reservation line.
 *
 * This is real driver work and is billed as such: one stat, plus a bounded
 * read when the file is there, charged by the reader itself. A grant stop
 * returns VDOG_ERR_SALVAGE_BUDGET and the rebuild parks its .tmp exactly as it
 * does for a half-emitted batch.                                            */
static int sal_tomb_owns(sal_t *S, const char *clip_id, uint8_t *yes)
{
    char path[VDOG_SD_PATH_MAX];
    char text[VDOG_CATALOG_LINE_MAX + 2u];
    sal_tomb_t tb;
    uint32_t len = 0u;
    uint8_t exists = 0u, is_dir = 0u;
    int rc;

    *yes = 0u;
    rc = sal_tomb_path(S, clip_id, path, sizeof(path));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_concat(path, sizeof(path), path, VDOG_SALVAGE_TOMB_SUFFIX);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_stat(S->sd, path, &exists, &is_dir, NULL);
    if (rc != VDOG_OK || exists == 0u || is_dir != 0u) {
        return rc; /* no tombstone: nothing owns this clip                  */
    }
    rc = sal_read_json(S, path, text, (uint32_t)sizeof(text), &len, NULL,
                       NULL);
    if (rc == VDOG_ERR_BUFFER_TOO_SMALL) {
        return VDOG_OK; /* too big to be ONE canonical record: junk         */
    }
    if (rc != VDOG_OK) {
        return rc; /* a real fault, or the grant stop the caller parks on   */
    }
    sal_tomb_parse(text, len, &tb);
    if (tb.ok == 0u || strcmp(tb.clip_id, clip_id) != 0 ||
        (strcmp(tb.reason, VDOG_SALVAGE_R_PRUNED) != 0 &&
         strcmp(tb.reason, VDOG_SALVAGE_R_QUARANTINED) != 0)) {
        return VDOG_OK; /* it is junk, not an intent: replay will remove it  */
    }
    *yes = 1u;
    return VDOG_OK;
}

static int sal_emit_row(sal_t *S, sal_w_t *w, const char *clip_id,
                        uint8_t *emitted)
{
    char dir[VDOG_SD_PATH_MAX];
    char pay[VDOG_SD_PATH_MAX];
    char idx[VDOG_SD_PATH_MAX];
    char line[VDOG_CATALOG_LINE_MAX + 1u];
    vdog_segment_final_t final;
    vdog_manifest_facts_t mf;
    uint8_t ok = 0u;
    int rc;

    *emitted = 0u; /* [R15-1] NOTHING below claims a row until sw_str seals
                    * one. A skipped clip is not a published clip: counting
                    * it as one is what let the replacement journal omit the
                    * reservation for the very order that was skipped.      */
    /* [R14-1] A clip a tombstone owns gets NO row: replay is the only phase
     * that may retire it, and it has not finished. Its capture_order stays
     * claimed by the watermark (folded before the tombstone goes away) and
     * the reservation line below carries it onward.                        */
    {
        uint8_t owned = 0u;

        rc = sal_tomb_owns(S, clip_id, &owned);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (owned != 0u) {
            return VDOG_OK;
        }
    }
    rc = sal_clip_dir(S, clip_id, dir, sizeof(dir));
    if (rc == VDOG_OK) {
        rc = sal_join(pay, sizeof(pay), dir, SAL_PAY_NAME);
    }
    if (rc == VDOG_OK) {
        rc = sal_join(idx, sizeof(idx), dir, SAL_IDX_NAME);
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = vdog_catalog_manifest_probe(S->sd, S->cat, clip_id, &mf, &ok);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (ok == 0u) {
        return VDOG_OK; /* it went away under us: skip, never invent        */
    }
    /* [R1-9] Before a rebuilt row is journalled BOTH finals are proven to
     * EXIST, to be files and to carry the declared byte counts. The rebuild
     * NEVER re-reads media: the row re-states a manifest the writer sealed
     * after its own verification, and the boot that has nothing to do keeps
     * its zero media opens [Q5]. An unproven manifest gets no row and no
     * watermark of its own.                                                 */
    {
        uint8_t e1 = 0u, d1 = 0u, e2 = 0u, d2 = 0u;
        uint64_t s1 = 0ull, s2 = 0ull;

        rc = sal_stat(S->sd, pay, &e1, &d1, &s1);
        if (rc != VDOG_OK) {
            return rc;
        }
        rc = sal_stat(S->sd, idx, &e2, &d2, &s2);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (e1 == 0u || e2 == 0u || d1 != 0u || d2 != 0u ||
            s1 != mf.payload_bytes || s2 != mf.index_bytes ||
            mf.payload_bytes + mf.index_bytes != mf.total_bytes) {
            return VDOG_OK; /* the manifest does not match the card         */
        }
    }
    /* [R2-13] a finalized manifest with a legal UINT53 jpeg_quality is a
     * VALID clip and earns its row: the journal row carries no quality
     * field, so nothing narrows, nothing lies, nothing is omitted.         */
    sal_fill_from_facts(&final, clip_id, &mf, dir);
    if (vdog_catalog_build_clip_line(&final, mf.recovered, mf.total_bytes,
                                     line, sizeof(line)) != 0) {
        return VDOG_ERR_CAT_LINE_TOO_LONG;
    }
    sw_str(w, line); /* the builder seals the line WITH its terminator      */
    if (w->err != VDOG_OK) {
        return w->err;
    }
    *emitted = 1u; /* [R15-1] a row really went into .tmp: only now is this
                    * clip one of the published ones                         */
    return VDOG_OK;
}

static int sal_sel_better(uint64_t o1, const char *n1, uint64_t o2,
                          const char *n2)
{
    if (o1 != o2) {
        return o1 < o2;
    }
    return strcmp(n1, n2) < 0;
}

static int sal_after_prev(uint64_t o, const char *n, uint64_t po,
                          const char *pn)
{
    if (o != po) {
        return o > po;
    }
    return strcmp(n, pn) > 0;
}

/* [R1-3] EVERY surviving verified manifest is emitted, in strict
 * (capture_order, clip_id) order: duplicate orders never drop a clip, and
 * a row that the old journal had is never skipped because a neighbour's
 * journal line was unreadable (the rebuild comes from DISK).              */
static int sal_select_next(sal_t *S, const char *clips, uint64_t prev_order,
                           const char *prev_id, uint32_t *k_out,
                           uint8_t *exhausted)
{
    uint32_t skip = 0u, k = 0u;
    uint8_t first = 1u; /* [R7-2] only the FIRST page re-enters at sel_i   */
    int rc = VDOG_OK;

    *k_out = 0u;
    *exhausted = 0u;
    if (S->sal != NULL && S->sal->sel_have != 0u) {
        /* [R7-2] resume INSIDE the scan: the listing position AND the
         * collected batch (g_sel is static: it survives BUDGET returns)
         * continue exactly where the pause left them - equal grants
         * advance strictly forward, never restart at position 0.          */
        skip = S->sal->sel_skip;
        k = S->sal->sel_k;
    }
    for (;;) {
        sal_ent_t *ents = g_ents;
        uint32_t n = 0u, total = 0u, i;

        if (first != 0u && S->sal != NULL && S->sal->sel_have != 0u &&
            S->sal->sel_pg_ok != 0u && S->sal->sel_i <= S->sal->sel_pg_n) {
            /* [R9-2] the SELECTION cursor resumes on the CACHED page: no
             * listing runs at all, so a smaller grant that would stop in
             * a listing phase can never reset the selection progress —
             * entries already picked are picked exactly once.            */
            n = S->sal->sel_pg_n;
            total = S->sal->sel_pg_total;
        } else {
            if (S->sal != NULL) {
                S->sal->sel_k0 = k; /* picks to roll back if this page dies */
            }
            rc = sal_page(S, clips, skip, ents, (uint32_t)(sizeof(g_ents) /
                                                           sizeof(g_ents[0])),
                          &n, &total);
            if (rc != VDOG_OK) {
                if (S->sal != NULL && rc == VDOG_ERR_SALVAGE_BUDGET) {
                    /* the page itself is unfinished: its picks (if any
                     * survived from a retired cache) roll back [R9-2]     */
                    k = S->sal->sel_k0;
                    S->sal->sel_have = 1u; /* [R7-2] park the position     */
                    S->sal->sel_skip = skip;
                    S->sal->sel_k = k;
                    S->sal->sel_i = 0u;
                    S->sal->sel_pg_ok = 0u;
                }
                return rc;
            }
            if (S->sal != NULL) {
                S->sal->sel_pg_ok = 1u; /* [R9-2] cache the delivered page */
                S->sal->sel_pg_n = n;
                S->sal->sel_pg_total = total;
            }
        }
        for (i = (first != 0u && S->sal != NULL &&
                  S->sal->sel_have != 0u) ? S->sal->sel_i : 0u;
             i < n; ++i) {
            uint64_t order = 0ull;

            first = 0u; /* [R7-2] later pages of this scan start at entry 0 */
            /* [R9-7] RESERVE THE COMBINED COST UP FRONT: the manifest
             * check pays 3 and a surviving candidate pays SAL_WIN. The
             * old gate accepted >= SAL_WIN and the two subtractions
             * (3 + 512) could then UNDERFLOW the unsigned budget, which
             * bypassed every later check. Nothing enters the manifest
             * probe unless both payments are already affordable.         */
            if (S->budget_left < (uint64_t)SAL_WIN + 3ull) {
                if (S->sal != NULL) {
                    S->sal->sel_have = 1u; /* [R7-2] park mid-entry        */
                    S->sal->sel_skip = skip;
                    S->sal->sel_k = k;
                    S->sal->sel_i = i; /* the grant already PAID for
                                        * entries below i: never redo them */
                    S->sal->sel_pg_ok = 1u; /* [R9-2] the page survives   */
                    S->sal->sel_pg_n = n;
                    S->sal->sel_pg_total = total;
                }
                return VDOG_ERR_SALVAGE_BUDGET;
            }
            uint8_t survives = 0u;

            if (ents[i].is_dir == 0u ||
                !vdog_catalog_id_ok(ents[i].name)) {
                continue; /* junk names are never a claim on the catalog    */
            }
            rc = sal_manifest_survives(S, ents[i].name, &survives, &order);
            if (rc != VDOG_OK) {
                return rc;
            }
            if (survives == 0u) {
                continue; /* quarantine-classified: no row, no watermark    */
            }
            if (!sal_after_prev(order, ents[i].name, prev_order, prev_id)) {
                continue;
            }
            S->budget_left -= (uint64_t)SAL_WIN; /* affordable: reserved    */
            if (k < SAL_SEL_K) {
                (void)memcpy(g_sel[k].name, ents[i].name,
                             sizeof(g_sel[k].name));
                g_sel[k].order = order;
                ++k;
                /* insertion sort keeps the window the K smallest so far    */
                {
                    uint32_t j = k;

                    while (j > 1u && sal_sel_better(g_sel[j - 1u].order,
                                                    g_sel[j - 1u].name,
                                                    g_sel[j - 2u].order,
                                                    g_sel[j - 2u].name)) {
                        sal_sel_t t = g_sel[j - 1u];

                        g_sel[j - 1u] = g_sel[j - 2u];
                        g_sel[j - 2u] = t;
                        --j;
                    }
                }
            } else if (sal_sel_better(order, ents[i].name,
                                      g_sel[SAL_SEL_K - 1u].order,
                                      g_sel[SAL_SEL_K - 1u].name)) {
                (void)memcpy(g_sel[SAL_SEL_K - 1u].name, ents[i].name,
                             sizeof(g_sel[0].name));
                g_sel[SAL_SEL_K - 1u].order = order;
                {
                    uint32_t j = SAL_SEL_K;

                    while (j > 1u && sal_sel_better(g_sel[j - 1u].order,
                                                    g_sel[j - 1u].name,
                                                    g_sel[j - 2u].order,
                                                    g_sel[j - 2u].name)) {
                        sal_sel_t t = g_sel[j - 1u];

                        g_sel[j - 1u] = g_sel[j - 2u];
                        g_sel[j - 2u] = t;
                        --j;
                    }
                }
            }
        }
        if (total <= skip + n) {
            break;
        }
        skip += n;
    }
    if (S->sal != NULL) {
        S->sal->sel_have = 0u; /* [R7-2] the scan COMPLETED: next round
                                * legitimately starts at position 0        */
        S->sal->sel_skip = 0u;
        S->sal->sel_k = 0u;
        S->sal->sel_i = 0u;
        S->sal->sel_pg_ok = 0u; /* [R9-2] the scan is done: no cached page */
        S->sal->sel_pg_n = 0u;
        S->sal->sel_pg_total = 0u;
        S->sal->sel_k0 = 0u;
    }
    *k_out = k;
    *exhausted = (k < SAL_SEL_K) ? 1u : 0u;
    return VDOG_OK;
}

/* The damaged-journal rotation of plan §5.5 step 5: deterministic,
 * FAT-timestamp-free shift rotation over the ten frozen names. */
/* [R6-1] A CLAIM outranks a silent file: a CRC-valid reserve line is a
 * durable reservation even at order 0, where two claim-less files merely
 * tie. Compare (have, max_order) lexicographically, never max_order alone
 * (which scored order 0 == no claim and let rotation delete the ONLY
 * durable reservation before the swap).                                    */
static uint8_t sal_wm_ge(const sal_wm_t *a, const sal_wm_t *b)
{
    if (a->have != b->have) {
        return (a->have != 0u) ? 1u : 0u;
    }
    if (a->have == 0u) {
        return 1u; /* neither holds a trusted claim: a tie                 */
    }
    return (a->max_order >= b->max_order) ? 1u : 0u;
}

static int sal_rotate(sal_t *S)
{
    char from[VDOG_SD_PATH_MAX];
    char to[VDOG_SD_PATH_MAX];
    char rel[VDOG_SD_PATH_MAX];
    uint8_t exists = 0u;
    int rc;
    int i;
    /* [R8-8] rotation is RESUMABLE: the shift loop continues at the slot
     * whose rename last failed (the rename itself is idempotent: source
     * still there, target just vacated), and the journal move below is
     * guarded by its own exists-check. A swap retry therefore never
     * shifts the archive chain a SECOND time.                            *
     * [R9-3] Once the chain has COMPLETED (255), the slot-9 PARK must
     * not run again on the retry either: its present content is the
     * archive the first attempt just shifted out of slot 8, and parking
     * it would move a surviving archive into .old — where the post-commit
     * sweep discards it. The completed rotation is honored BEFORE the
     * first slot-9 access.                                                 *
     * [R11-1] The PARKING step and the SHIFT LOOP are two separate
     * resumable steps, and the resume point is keyed on the PARK, not on
     * rb_chain_i: (a) a mid-shift failure used to re-enter the park on the
     * retry and move the archive the loop had just shifted into slot 9 out
     * to .old, where the post-commit sweep deletes it; (b) a FRESH session
     * has rb_chain_i == 0 after init, so the old `start_i = rb_chain_i`
     * ran the shift loop for slot 0 ONLY — the archive in slot 1 was
     * overwritten and slots 2..9 never advanced. A rotation that has not
     * parked yet is a rotation that has not shifted at all: it starts at 8.
     */
    uint8_t need_park = (S->sal != NULL && S->sal->rb_parked != 0u) ? 0u : 1u;
    int start_i = (S->sal != NULL && S->sal->rb_parked != 0u)
                      ? (int)S->sal->rb_chain_i
                      : 8;

    if (S->sal != NULL && S->sal->rb_rotated != 0u) {
        return VDOG_OK; /* [R9-3] rotation PAID: the retry lands the swap  */
    }
    (void)snprintf(rel, sizeof(rel), "catalog.damaged-9.jsonl");
    rc = sal_cat_path(S, rel, from, sizeof(from));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_stat(S->sd, from, &exists, NULL, NULL);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (need_park != 0u && exists == 0u && S->sal != NULL) {
        /* [R11-1] nothing to park: the parking step is complete the moment
         * it is reached, and slot 9's FUTURE content (the shift moves
         * archive 8 into it) belongs to the chain, never to the park.    */
        S->sal->rb_parked = 1u;
    }
    if (need_park != 0u && exists != 0u) {
        /* [R3-3] slot 9 is NEVER deleted before the replacement journal
         * commits: it is PARKED as catalog.damaged-9.old (removed only
         * after the swap succeeds) and its orders are harvested from the
         * .old on the boot of an interrupted rotation.                      */
        char park[VDOG_SD_PATH_MAX];
        char bak[VDOG_SD_PATH_MAX];
        uint8_t pe = 0u;

        /* [R4-1] TWO interrupted rotations must never drop the highest
         * durable reservation: an existing park (possibly the ONLY copy of
         * a higher order left by the previous interrupted rotation) is
         * MOVED to a backup name — never deleted — before slot 9 replaces
         * it. Every crash point between here and the swap commit leaves at
         * least one of {park, backup} holding the high order, and the
         * probe harvests both until the replacement journal commits.      */
        (void)snprintf(rel, sizeof(rel), "catalog.damaged-9.old");
        rc = sal_cat_path(S, rel, park, sizeof(park));
        if (rc != VDOG_OK) {
            return rc;
        }
        (void)snprintf(rel, sizeof(rel), "catalog.damaged-9.bak");
        rc = sal_cat_path(S, rel, bak, sizeof(bak));
        if (rc != VDOG_OK) {
            return rc;
        }
        rc = sal_stat(S->sd, park, &pe, NULL, NULL);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (pe != 0u) {
            /* [R5-1] INDUCTION-SAFE parks. The max durable reservation on
             * disk may NEVER decrease before the replacement journal
             * commits, for ANY number of consecutive interruptions: an
             * existing park is unlinked ONLY when its max order is
             * dominated by a copy that survives this rotation, and slot 9
             * is never deleted, only parked ([R3-3] holds at any N).     */
            uint8_t be = 0u;
            sal_wm_t w9, wo, wb;

            rc = sal_stat(S->sd, bak, &be, NULL, NULL);
            if (rc != VDOG_OK) {
                return rc;
            }
            /* [R12-2] Each fold is PAID AT MOST ONCE PER ROTATION: a grant
             * that stops in the middle of the three resumes at the fold it
             * did not buy instead of re-reading the ones it already paid
             * for, which is what makes repeated equal grants converge.    */
            rc = sal_fold_order_ck(S, from, &w9, 0u);
            if (rc != VDOG_OK) {
                return rc;
            }
            rc = sal_fold_order_ck(S, park, &wo, 1u);
            if (rc != VDOG_OK) {
                return rc;
            }
            memset(&wb, 0, sizeof(wb));
            if (be != 0u) {
                rc = sal_fold_order_ck(S, bak, &wb, 2u);
                if (rc != VDOG_OK) {
                    return rc;
                }
            }
            /* The decision is made; the files are about to MOVE. The
             * checkpoint describes THIS instant, so it retires before the
             * first mutation: a stop mid-block re-derives from disk.       */
            sal_fold_ck_reset(S);
            if (sal_wm_ge(&w9, &wo) != 0u && sal_wm_ge(&w9, &wb) != 0u) {
                (void)sal_remove_ok(S->sd, bak); /* dominated by slot 9  */
                { /* [R4-F3] quiesce, or refuse the mutation */
                    const int qrc = sal_mutate_close(S);

                    if (qrc != VDOG_OK) {
                        return qrc;
                    }
                }
                rc = vdog_sd_rename(S->sd, park, bak);
                if (rc != VDOG_OK) {
                    return rc;
                }
                /* [R6-1] the WINNER parks too: slot 9 must stand VACANT
                 * for the shift loop below (renaming slot 8 into an
                 * occupied slot 9 fails on a healthy card). The durable
                 * high never drops: slot 9 dominated BOTH retirees, so
                 * max(.old, .bak) across this instant still holds it.    */
                { /* [R4-F3] quiesce, or refuse the mutation */
                    const int qrc = sal_mutate_close(S);

                    if (qrc != VDOG_OK) {
                        return qrc;
                    }
                }
                rc = vdog_sd_rename(S->sd, from, park);
                if (rc != VDOG_OK) {
                    return rc;
                }
            } else if (sal_wm_ge(&wo, &wb) != 0u) {
                (void)sal_remove_ok(S->sd, bak); /* dominated by the park */
                { /* [R4-F3] quiesce, or refuse the mutation */
                    const int qrc = sal_mutate_close(S);

                    if (qrc != VDOG_OK) {
                        return qrc;
                    }
                }
                rc = vdog_sd_rename(S->sd, from, bak);
                if (rc != VDOG_OK) {
                    return rc;
                }
            } else {
                (void)sal_remove_ok(S->sd, park); /* dominated by .bak    */
                { /* [R4-F3] quiesce, or refuse the mutation */
                    const int qrc = sal_mutate_close(S);

                    if (qrc != VDOG_OK) {
                        return qrc;
                    }
                }
                rc = vdog_sd_rename(S->sd, from, park);
                if (rc != VDOG_OK) {
                    return rc;
                }
            }
        } else {
            { /* [R4-F3] quiesce, or refuse the mutation */
                const int qrc = sal_mutate_close(S);

                if (qrc != VDOG_OK) {
                    return qrc;
                }
            }
            rc = vdog_sd_rename(S->sd, from, park);
            if (rc != VDOG_OK) {
                return rc;
            }
        }
        ++S->rep->journal_archived; /* beyond ten the oldest is dropped      */
        if (S->sal != NULL) {
            /* [R11-1] the parking step is PAID: the resume is the SHIFT
             * LOOP ONLY. Slot 9 now holds the archive this rotation put
             * there (or will), not a stale occupant to be parked.         */
            S->sal->rb_parked = 1u;
        }
    }
    for (i = (start_i > 8) ? -1 : start_i; i >= 0; --i) {
        char a[VDOG_SD_PATH_MAX];
        char b[VDOG_SD_PATH_MAX];
        uint8_t ae = 0u;

        (void)snprintf(rel, sizeof(rel), "catalog.damaged-%d.jsonl", i);
        rc = sal_cat_path(S, rel, a, sizeof(a));
        if (rc != VDOG_OK) {
            return rc;
        }
        (void)snprintf(rel, sizeof(rel), "catalog.damaged-%d.jsonl", i + 1);
        rc = sal_cat_path(S, rel, b, sizeof(b));
        if (rc != VDOG_OK) {
            return rc;
        }
        rc = sal_stat(S->sd, a, &ae, NULL, NULL);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (ae == 0u) {
            continue;
        }
        if (S->sal != NULL) {
            S->sal->rb_chain_i = (uint8_t)i; /* retry resumes HERE       */
        }
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        rc = vdog_sd_rename(S->sd, a, b);
        if (rc != VDOG_OK) {
            return rc;
        }
    }
    if (S->sal != NULL) {
        S->sal->rb_chain_i = 255u; /* chain done; move is idempotent     */
    }
    rc = sal_cat_path(S, VDOG_CATALOG_JOURNAL_NAME, from, sizeof(from));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_stat(S->sd, from, &exists, NULL, NULL);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists != 0u) {
        (void)snprintf(rel, sizeof(rel), "catalog.damaged-0.jsonl");
        rc = sal_cat_path(S, rel, to, sizeof(to));
        if (rc != VDOG_OK) {
            return rc;
        }
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        rc = vdog_sd_rename(S->sd, from, to);
        if (rc != VDOG_OK) {
            return rc;
        }
        S->jsize_valid = 0u; /* [R9-6] the live journal just MOVED: nothing
                              * cached about it may be trusted             */
        ++S->rep->journal_archived;
    }
    return VDOG_OK;
}

/* [R7-1] the ONLY place the final swap lives: entered with a COMPLETE,
 * synced .tmp - first attempt or post-failed-swap retry (rb_ready). A
 * failed rename returns the error with rb_ready STILL SET, so the next
 * equal grant retries the swap alone: no rows, no reserve line, no
 * rotation re-spend through the append path.                              */
static int sal_rebuild_swap(sal_t *S, const char *tmp, const char *fin,
                            const sal_wm_t *wm, uint8_t *rebuilt)
{
    int rc;

    /* [R8-8] rotation is paid ONCE per swap: sal_rotate resumes at the
     * slot whose rename failed (rb_chain_i) and its journal move is
     * idempotent, so the failed-rename retry lands the rename ONLY — it
     * never shifts the archives a second time and ages an extra damaged
     * journal out.                                                        */
    rc = sal_rotate(S);
    if (rc == VDOG_ERR_SALVAGE_BUDGET) {
        /* [R12-2] A GRANT STOP IS A PAUSE, NOT A VERDICT. The replacement
         * is COMPLETE and SYNCED, the archives are exactly where the folds
         * left them, and rb_ready/rb_active stand — so the next equal
         * grant walks back into the same rotation and buys the fold it
         * could not afford last time (sal_fold_order_ck). Discarding the
         * .tmp on a budget stop, which is what this site used to do, made
         * every retry re-write a whole ledger and then throw it away: a
         * card whose parking folds cost more than one grant livelocked
         * forever with the old journal still authoritative. Only a REAL
         * fault below gives up the replacement. The mutation-close still
         * runs: no parked ancestor may survive into the next call's
         * renames [R7-4][R8-5].                                            */
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        return rc;
    }
    if (rc != VDOG_OK) {
        sal_fold_ck_reset(S); /* the rotation is abandoned: re-derive       */
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        (void)sal_remove_ok(S->sd, tmp);
        sal_rb_discard(S); /* [R17-1] and the abandoned replacement
                            * owes its rows AND its walk again     */
        return rc;
    }
    if (S->sal != NULL) {
        S->sal->rb_rotated = 1u;
    }
    { /* [R4-F3] quiesce, or refuse the mutation */
        const int qrc = sal_mutate_close(S);

        if (qrc != VDOG_OK) {
            return qrc;
        }
    }
    rc = vdog_sd_rename(S->sd, tmp, fin);
    if (rc != VDOG_OK) {
        return rc; /* [R7-1] rb_ready stands: the retry lands the swap    */
    }
    if (S->sal != NULL) {
        S->sal->rb_active = 0u; /* [R6-2] the ledger COMMITTED: done        */
        S->sal->rb_rotated = 0u; /* [R8-8] the NEXT rebuild rotates anew    */
        S->sal->rb_chain_i = 8u;
        S->sal->rb_parked = 0u;  /* [R11-1] next rotation parks AND shifts */
        sal_fold_ck_reset(S);    /* [R12-2] next rotation pays its folds   */
        sal_rb_fold_reset(S);    /* [R16-1] the watermark is durable in the
                                  * ledger now: the next rebuild re-derives
                                  * its own walk from the tree              */
    }
    /* [R2-2] ONLY now — the replacement has COMMITTED — does the displaced
     * journal retire; [R2-14] and the row census is stale for the pass.   */
    {
        char old[VDOG_SD_PATH_MAX];

        rc = sal_cat_path(S, VDOG_CATALOG_JOURNAL_NAME ".old", old,
                          sizeof(old));
        if (rc != VDOG_OK) {
            return rc;
        }
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        (void)sal_remove_ok(S->sd, old);
        /* [R3-3] ONLY now — committed — does the parked slot 9 retire.     */
        (void)snprintf(old, sizeof(old), "catalog.damaged-9.old");
        {
            char park[VDOG_SD_PATH_MAX];

            rc = sal_cat_path(S, old, park, sizeof(park));
            if (rc != VDOG_OK) {
                return rc;
            }
            { /* [R4-F3] quiesce, or refuse the mutation */
                const int qrc = sal_mutate_close(S);

                if (qrc != VDOG_OK) {
                    return qrc;
                }
            }
            (void)sal_remove_ok(S->sd, park);
            /* [R4-1] the backup of the PREVIOUS park retires too: the
             * committed replacement journal now carries the watermark.    */
            (void)snprintf(old, sizeof(old), "catalog.damaged-9.bak");
            rc = sal_cat_path(S, old, park, sizeof(park));
            if (rc != VDOG_OK) {
                return rc;
            }
            { /* [R4-F3] quiesce, or refuse the mutation */
                const int qrc = sal_mutate_close(S);

                if (qrc != VDOG_OK) {
                    return qrc;
                }
            }
            (void)sal_remove_ok(S->sd, park);
        }
    }
    S->sal->census_valid = 0u; /* the census went stale [R2-14]          */
    S->sal->census_n = 0u;
    S->sal->census_overflow = 0u;
    S->jsize_valid = 0u; /* [R9-6] the NEW journal has its own size: the
                          * deferred drain must pay for it, not for the
                          * bytes the probe once measured.                */
    /* [R17-3] the replacement is the live ledger from this instant, so
     * the allocator moves with it — but never backward: a later rebuild
     * in the same boot whose own watermark is lower must not resurrect
     * an order this boot has already handed out.                       */
    sal_advance_cursor(S->cat, wm->max_order, wm->have);
    S->sal->swap_done = 1u; /* [R5-2] the swap COMMITTED: retries drain    *
                             * fixations only, never re-spend an attempt.  */
    S->rep->catalog_rebuilt = 1u;
    if (S->sal != NULL) {
        S->sal->rebuilt_ever = 1u; /* [R5-2] survives a resumed FINISH    */
    }
    S->sal->rb_ready = 0u; /* [R7-1] nothing left to retry                 */
    *rebuilt = 1u;
    return VDOG_OK;
}

/* [R16-1] The rebuild's own watermark walk, from scratch. Called wherever a
 * replacement .tmp is thrown away or committed: the rows it still owes and
 * the intents it still has to read are facts about THIS .tmp, never about
 * the session — and a claim carried over from a discarded replacement would
 * let a later one seal a watermark it never actually walked.               */
static void sal_rb_fold_reset(sal_t *S)
{
    if (S->sal == NULL) {
        return;
    }
    S->sal->rb_rows_done = 0u;
    S->sal->rb_tomb_state = 0u;
    S->sal->rb_tomb_have = 0u;
    S->sal->rb_tomb_order = 0ull;
    S->sal->rb_tomb_key[0] = '\0';
    sal_rb_fold_page_forget(S);
}

/* [R17-2] Retire the fold's cached page. The window is SHARED, so a page
 * is only ever a fact while the walk that was handed it still owns it:
 * every cursor reset, every .tmp discard and every foreign-session stamp
 * goes through here, and a resume that cannot prove the page is its own
 * lists again rather than walking someone else's window.                */
static void sal_rb_fold_page_forget(sal_t *S)
{
    if (S->sal == NULL) {
        return;
    }
    S->sal->rb_tomb_pg_ok = 0u;
    S->sal->rb_tomb_pg_n = 0u;
    S->sal->rb_tomb_pg_total = 0u;
    S->sal->rb_tomb_pg_i = 0u;
    S->sal->rb_tomb_pg_rk_ok = 0u;
    S->sal->rb_tomb_pg_rk[0] = '\0';
}

/* [R17-1] THE one face for throwing a replacement .tmp away. Which rows
 * are still owed and how far the watermark walk got are facts about THAT
 * file, so they retire with it — together, from one place. Sites that
 * each cleared their own subset is how a brand-new EMPTY .tmp inherited
 * "the rows are done" from a file it replaced and swapped in a ledger
 * with no clip rows at all.                                              */
static void sal_rb_discard(sal_t *S)
{
    if (S->sal == NULL) {
        return;
    }
    S->sal->rb_active = 0u;
    S->sal->rb_pend_have = 0u;
    S->sal->rb_pend_id[0] = '\0';
    sal_rb_fold_reset(S);
}

/* [R17-3] Hand the bound catalog the allocation cursor a completed pass
 * PROVED, and only ever upward. A capture_order is never reissued, and
 * after the swap the live ledger may still gain a higher order in the
 * SAME boot — a clip the resumed sweeps harvest, recover and publish,
 * or a reservation the replay re-answers. A cursor seeded at the swap
 * and refreshed only while it is still zero therefore handed that order
 * out a second time. RAISING is always safe (it burns an order);
 * LOWERING is what reissues, so this never does.                      */
static void sal_advance_cursor(vdog_catalog_t *cat, uint64_t top,
                               uint8_t have)
{
    uint64_t want;

    if (cat == NULL) {
        return;
    }
    if (have == 0u) {
        if (cat->have_order == 0u) {
            cat->have_order = 1u; /* the ledger claims nothing: order 0 */
            cat->next_order = 0ull;
        }
        return;
    }
    want = top + 1ull;
    if (cat->have_order == 0u || want > cat->next_order) {
        cat->have_order = 1u;
        cat->next_order = want;
    }
}

/* [R6-2] A grant stop inside the rebuild is a PAUSE, never a failure: the
 * rows completed so far are flushed, synced and CLOSED into .tmp, the cursor
 * and the manifest watermark state are parked on the instance, and the caller
 * gets VDOG_ERR_SALVAGE_BUDGET. The OLD journal stays authoritative until the
 * swap. [R15-2] The candidate that was IN FLIGHT is parked with it: the grant
 * already paid to SELECT it (a full listing pass plus its SAL_WIN), so a
 * resume that paid to find it again could spend every equal grant on the same
 * work and never finish — the selection checkpoint cannot tell "selected"
 * apart from "emitted" unless the emission cursor says so.                 */
static int sal_rb_park(sal_t *S, sal_w_t *w, const char *tmp,
                       uint64_t prev_order, const char *prev_id,
                       uint8_t have_manifest, uint64_t max_manifest,
                       uint8_t pend_have, uint64_t pend_order,
                       const char *pend_id)
{
    int prc = sw_finish(w); /* flush + sync + CLOSE the rows so far         */

    if (prc != VDOG_OK) {
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        (void)sal_remove_ok(S->sd, tmp);
        if (S->sal != NULL) {
            S->sal->rb_active = 0u;
            S->sal->rb_pend_have = 0u;
            sal_rb_fold_reset(S); /* [R16-1] the .tmp is GONE: the next
                                   * replacement re-derives rows and the
                                   * watermark walk from the card            */
        }
        return prc; /* a REAL card fault: a spent attempt                    */
    }
    if (S->sal != NULL) {
        S->sal->rb_active = 1u;
        S->sal->rb_order = prev_order;
        (void)strncpy(S->sal->rb_id, prev_id, VDOG_SEG_ID_CHARS);
        S->sal->rb_id[VDOG_SEG_ID_CHARS] = '\0';
        S->sal->rb_haveman = have_manifest;
        S->sal->rb_maxman = max_manifest;
        S->sal->rb_pend_have = pend_have;
        S->sal->rb_pend_order = pend_order;
        if (pend_have != 0u) {
            (void)strncpy(S->sal->rb_pend_id, pend_id, VDOG_SEG_ID_CHARS);
            S->sal->rb_pend_id[VDOG_SEG_ID_CHARS] = '\0';
        } else {
            S->sal->rb_pend_id[0] = '\0';
        }
    }
    return VDOG_ERR_SALVAGE_BUDGET;
}

/* [R16-1] One outstanding intent's claim. Reads <clip_id>.json in the
 * tombstone tree and folds its capture_order, accepting EXACTLY what
 * sal_tomb_owns() accepts as an intent — same grammar, same reasons, same
 * "junk authorizes nothing" rule — so the seal and the row suppression can
 * never disagree about which files are verdicts. A budget stop inside the
 * read propagates: the parked cursor still names the entry BEFORE this one,
 * so the resume re-reads it (folding is a max: harmless to repeat).       */
static int sal_fold_tomb_claim(sal_t *S, const char *clip_id, uint64_t *io_max,
                               uint8_t *io_have)
{
    char path[VDOG_SD_PATH_MAX];
    char text[VDOG_CATALOG_LINE_MAX + 2u];
    sal_tomb_t tb;
    uint32_t len = 0u;
    int rc;

    rc = sal_tomb_path(S, clip_id, path, sizeof(path));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_concat(path, sizeof(path), path, VDOG_SALVAGE_TOMB_SUFFIX);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_read_json(S, path, text, (uint32_t)sizeof(text), &len, NULL,
                       NULL);
    if (rc == VDOG_ERR_BUFFER_TOO_SMALL) {
        return VDOG_OK; /* too big to be ONE canonical record: junk        */
    }
    if (rc != VDOG_OK) {
        return rc; /* a real fault, or the grant stop the caller parks on   */
    }
    sal_tomb_parse(text, len, &tb);
    if (tb.ok == 0u || tb.has_order == 0u || strcmp(tb.clip_id, clip_id) != 0 ||
        (strcmp(tb.reason, VDOG_SALVAGE_R_PRUNED) != 0 &&
         strcmp(tb.reason, VDOG_SALVAGE_R_QUARANTINED) != 0)) {
        return VDOG_OK; /* junk, or an order it never carried: no claim     */
    }
    if (*io_have == 0u || tb.order > *io_max) {
        *io_max = tb.order;
        *io_have = 1u;
    }
    return VDOG_OK;
}

/* [R16-1] THE WATERMARK THE SEAL OWES THE CARD.
 *
 * Plan §5.5 step 3 makes the replacement journal reserve every order the
 * card has burned, because the replacement is the LIVE LEDGER from the
 * instant the swap lands and orders are never reissued. Replay folds the
 * intents it reaches — but a pass whose replay the torn tail interrupted has
 * reached only SOME of them, and an intent whose clip directory is already
 * gone is invisible to the clip scan entirely: no candidate, no
 * sal_tomb_owns(), no fold. Measured at e3abefd1 with three finalized clips
 * and valid "pruned" intents outstanding, the swapped-in ledger carried ONE
 * reserve line (the single intent replay had reached), both intents stayed
 * on the card, and a fresh vdog_catalog_init() + vdog_catalog_reserve_order()
 * handed an already-burned capture_order out again.
 *
 * So the rebuild asks the tree itself, once, between the last row and the
 * reserve line. The walk is the SAME resumable machinery every other sweep
 * uses — a durable key cursor plus a parked driver page under its own mode
 * token, so it can never resume into another sweep's half-page — and it
 * bills its own listing and reads: an equal grant continues this walk
 * forward instead of re-buying the prefix — drained to EOF exactly as the
 * replay drains its own window (stop_early 0, the shipped convention this
 * fold mirrors: an early-stop window was tried and would not terminate, and
 * an unexplained spin is not a saving worth taking). Nothing here deletes or
 * changes anything: retiring intents stays replay's job, a listing that
 * yields neither entries nor an EOF proof is refused rather than sealed
 * over, and a refusal cannot discard the claim the walk has already earned. */
static int sal_rb_fold_tombs(sal_t *S, sal_wm_t *wm)
{
    char dir[VDOG_SD_PATH_MAX];
    sal_ent_t *const ents = g_ents; /* [R9-1] the shared window */
    uint64_t mx = 0ull;
    uint8_t have_order = 0u;
    uint32_t n = 0u, total = 0u, i;
    const uint32_t cap = (uint32_t)(sizeof(g_ents) / sizeof(g_ents[0]));
    uint8_t missed = 0u, ended = 0u;
    uint8_t retried_top = 0u;
    uint8_t saw_eof = 0u; /* [R17-2] only a listing that REACHED EOF
                           * certifies the tree was fully seen          */
    uint8_t cached = 0u;
    uint32_t start = 0u;
    int rc;

    if (S->sal != NULL && S->sal->rb_tomb_state == 2u) {
        /* THIS rebuild already walked the tree: the claim is durable on the
         * session (wm lives on the pass's stack and is re-derived across a
         * budget return), so re-apply it and get on with the seal.         */
        if (S->sal->rb_tomb_have != 0u &&
            (wm->have == 0u || S->sal->rb_tomb_order > wm->max_order)) {
            wm->max_order = S->sal->rb_tomb_order;
            wm->have = 1u;
        }
        return VDOG_OK;
    }
    if (S->sal != NULL) {
        mx = S->sal->rb_tomb_order;
        have_order = S->sal->rb_tomb_have;
    }
    rc = sal_root_rel(S, VDOG_SALVAGE_TOMB_REL, dir, sizeof(dir));
    if (rc != VDOG_OK) {
        return rc;
    }
    for (;;) {
        const char *key = (S->sal != NULL) ? S->sal->rb_tomb_key : "";
        uint8_t have = (S->sal != NULL && S->sal->rb_tomb_state == 1u)
                           ? 1u : 0u;

        cached = 0u;
        start = 0u;
        if (S->sal != NULL && S->sal->rb_tomb_pg_ok != 0u &&
            S->sal->rb_tomb_pg_rk_ok != 0u &&
            S->sal->rb_tomb_pg_i < S->sal->rb_tomb_pg_n &&
            S->sal->rb_tomb_pg_n <= cap &&
            strcmp(S->sal->rb_tomb_key, S->sal->rb_tomb_pg_rk) == 0) {
            /* [R17-2] THE PAUSED ENTRY. The grant died inside ONE intent's
             * read; the page it was handed is still the shared window, and
             * the parked cursor still names the position that page was
             * delivered against — the SAME identity proof the sweep's cached
             * page uses — so the walk continues at the entry it could not
             * finish and NO listing runs. That is the difference between a
             * pause that advances and a pause that re-buys the tree: a
             * 546-name tombstone directory made every equal grant spend
             * itself on the listing, folded max unchanged, the seal never
             * arriving. A page this walk cannot prove is its own falls
             * through and is simply listed again: never trusted.          */
            n = S->sal->rb_tomb_pg_n;
            total = S->sal->rb_tomb_pg_total;
            start = S->sal->rb_tomb_pg_i;
            cached = 1u;
            missed = 0u;
            ended = 0u;
        } else {
            sal_rb_fold_page_forget(S);
            n = 0u;
            total = 0u;
            missed = 0u;
            ended = 0u;
            rc = sal_page_at(S, dir, ents, cap, key, have, &n, &total,
                             &missed, &ended, 0u, 4u);
            /* [R16-1] tombstone fold = park mode 4: it resumes ONLY its own
             * parked listing, never replay's (mode 1) or a sweep's (2/3).  */
            if (rc == VDOG_ERR_SALVAGE_BUDGET) {
                return VDOG_ERR_SALVAGE_BUDGET; /* parked by sal_page_at;
                                                 * the cursor still names
                                                 * the entry BEFORE the one
                                                 * being read                 */
            }
            if (rc != VDOG_OK) {
                return rc;
            }
            if (missed != 0u) {
                /* the parked entry was retired under us: start over from
                 * the top, exactly as the replay does. The folded max is a
                 * fact and survives, but the page died with the cursor.   */
                if (S->sal != NULL) {
                    S->sal->rb_tomb_state = 0u;
                    S->sal->rb_tomb_key[0] = '\0';
                    sal_rb_fold_page_forget(S);
                }
                continue;
            }
            if (ended != 0u) {
                saw_eof = 1u; /* a real EOF, from a real listing        */
            }
            if (S->sal != NULL) {
                S->sal->rb_tomb_pg_ok = 1u; /* the page is this walk's  */
                S->sal->rb_tomb_pg_n = n;
                S->sal->rb_tomb_pg_total = total;
                S->sal->rb_tomb_pg_i = 0u;
                S->sal->rb_tomb_pg_rk_ok = 0u;
                S->sal->rb_tomb_pg_rk[0] = '\0';
            }
        }
        for (i = start; i < n; ++i) {
            uint32_t nl = (uint32_t)strlen(ents[i].name);
            uint32_t sl = (uint32_t)strlen(VDOG_SALVAGE_TOMB_SUFFIX);

            if (ents[i].is_dir != 0u || nl <= sl ||
                strcmp(ents[i].name + (nl - sl), VDOG_SALVAGE_TOMB_SUFFIX)
                    != 0) {
                if (S->sal != NULL) {
                    (void)strncpy(S->sal->rb_tomb_key, ents[i].name,
                                  sizeof(S->sal->rb_tomb_key) - 1u);
                    S->sal->rb_tomb_key[sizeof(S->sal->rb_tomb_key) -
                                        1u] = '\0';
                    S->sal->rb_tomb_state = 1u;
                }
                continue; /* classified: the cursor may pass it             */
            }
            {
                char base[VDOG_SD_NAME_MAX];

                (void)memcpy(base, ents[i].name, nl - sl);
                base[nl - sl] = '\0';
                rc = sal_fold_tomb_claim(S, base, &mx, &have_order);
            }
            if (rc == VDOG_ERR_SALVAGE_BUDGET) {
                /* [R17-2] PARK THE ENTRY, not just the key: this very
                 * intent is what the next equal grant must read, with the
                 * page it was delivered in. The cursor stays BEFORE it,
                 * so an intent never fully read is never passed over —
                 * the watermark it names is owed, not forfeited.        */
                if (S->sal != NULL) {
                    S->sal->rb_tomb_pg_ok = 1u;
                    S->sal->rb_tomb_pg_n = n;
                    S->sal->rb_tomb_pg_total = total;
                    S->sal->rb_tomb_pg_i = i;
                    (void)strncpy(S->sal->rb_tomb_pg_rk, S->sal->rb_tomb_key,
                                  sizeof(S->sal->rb_tomb_pg_rk) - 1u);
                    S->sal->rb_tomb_pg_rk[sizeof(S->sal->rb_tomb_pg_rk) -
                                          1u] = '\0';
                    S->sal->rb_tomb_pg_rk_ok = 1u;
                }
                return VDOG_ERR_SALVAGE_BUDGET;
            }
            if (rc != VDOG_OK) {
                sal_rb_fold_page_forget(S); /* the walk is over: the page
                                             * dies with it               */
                return rc;
            }
            if (S->sal != NULL) {
                S->sal->rb_tomb_order = mx; /* durable AFTER each intent   */
                S->sal->rb_tomb_have = have_order;
                (void)strncpy(S->sal->rb_tomb_key, ents[i].name,
                              sizeof(S->sal->rb_tomb_key) - 1u);
                S->sal->rb_tomb_key[sizeof(S->sal->rb_tomb_key) - 1u] = '\0';
                S->sal->rb_tomb_state = 1u;
            }
        }
        sal_rb_fold_page_forget(S); /* this page is spent [R17-2]      */
        if (cached != 0u) {
            /* The page was consumed on a resume that carried NO EOF
             * proof: LIST before deciding anything. Completing on a
             * cached page is exactly how a walk would claim to have seen
             * a tree it only half read.                                  */
            continue;
        }
        if (ended != 0u) {
            break;
        }
        if (n == 0u) {
            /* Nothing came back AND no EOF proof: the tree went away
             * under the walk (or the cursor's entry never came back). One
             * top-of-dir re-walk decides it — and an EMPTY tree really
             * does reach EOF there, which is what lets the fold complete
             * below. A second fruitless pass is not a verdict: a watermark
             * this walk cannot prove is refused, never sealed over.      */
            if (S->sal != NULL) {
                S->sal->rb_tomb_state = 0u;
                S->sal->rb_tomb_key[0] = '\0';
            }
            if (retried_top != 0u) {
                return VDOG_ERR_DRIVER;
            }
            retried_top = 1u;
            continue;
        }
    }
    if (saw_eof == 0u) {
        /* [R17-2] Fail CLOSED. This fold has no EOF proof, so it cannot
         * say it saw every outstanding intent, and an unproven watermark
         * is the same class of overclaim as the unperformed heal: refuse
         * and keep the OLD journal authoritative.                        */
        return VDOG_ERR_DRIVER;
    }
    if (S->sal != NULL) {
        S->sal->rb_tomb_order = mx;
        S->sal->rb_tomb_have = have_order;
        S->sal->rb_tomb_state = 2u; /* complete: a resume does not re-walk */
        S->sal->rb_tomb_key[0] = '\0';
        sal_rb_fold_page_forget(S);
    }
    if (have_order != 0u && (wm->have == 0u || mx > wm->max_order)) {
        wm->max_order = mx;
        wm->have = 1u;
    }
    return VDOG_OK;
}

static int sal_rebuild(sal_t *S, sal_wm_t *wm, uint8_t *rebuilt)
{
    char clips[VDOG_SD_PATH_MAX];
    char tmp[VDOG_SD_PATH_MAX];
    char fin[VDOG_SD_PATH_MAX];
    char line[VDOG_CATALOG_LINE_MAX + 1u];
    uint64_t prev_order = 0ull;
    char prev_id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t max_manifest = 0ull;
    uint8_t have_manifest = 0u;
    uint8_t pend_have = 0u; /* [R15-2] candidate in flight at the last pause */
    uint64_t pend_order = 0ull;
    char pend_id[VDOG_SEG_ID_CHARS + 1u];
    uint8_t emitted = 0u;
    sal_w_t w;
    int rc;

    uint8_t resuming = 0u;
    uint64_t tsz = 0ull;

    *rebuilt = 0u;
    if (S->dry_run != 0u) {
        return VDOG_OK;
    }
    /* [R18-1] The bound allocator is part of the watermark. What the disk
     * proves (the judged journal, the archive, the tombstone fold) can sit
     * BELOW what this boot has already handed out: an order whose line was
     * appended after the torn tail is durable in the file yet invisible to
     * the walk that rebuilds from it. Sealing on the disk alone wrote a
     * reserve line under the live cursor, and a catalog initialized over
     * that ledger reissued an order this boot had already given away. A
     * last assigned order is never un-assigned, so the replacement must
     * cover it too — folded HERE, so every face below (the rows' cursor
     * claim, the seal, the swap's advance) carries the same number.      */
    if (S->cat != NULL && S->cat->have_order != 0u &&
        S->cat->next_order > 0ull) {
        const uint64_t live = S->cat->next_order - 1ull;

        if (wm->have == 0u || live > wm->max_order) {
            wm->max_order = live;
            wm->have = 1u;
        }
    }
    prev_id[0] = '\0';
    pend_id[0] = '\0';
    rc = sal_root_rel(S, "clips", clips, sizeof(clips));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_cat_path(S, VDOG_CATALOG_JOURNAL_NAME ".tmp", tmp, sizeof(tmp));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_cat_path(S, VDOG_CATALOG_JOURNAL_NAME, fin, sizeof(fin));
    if (rc != VDOG_OK) {
        return rc;
    }
    /* [R6-2] an equal grant CONTINUES the .tmp this pass already wrote:
     * the cursor, the emitted-row fact and the manifest watermark state
     * live on the INSTANCE across VDOG_ERR_BUDGET returns. The OLD journal
     * stays authoritative until the swap either way; a fresh boot never
     * reaches this with rb_active set (its init discards both).           */
    if (S->sal != NULL && S->sal->rb_ready != 0u) {
        uint8_t te = 0u, td = 0u;
        uint64_t tsz2 = 0ull;

        rc = sal_stat(S->sd, tmp, &te, &td, &tsz2);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (te != 0u && td == 0u) {
            /* [R7-1] the .tmp is COMPLETE and SYNCED (rows AND the reserve
             * line): a failed final swap retries the SWAP ONLY. Reopening
             * the append path here would re-emit the whole suffix and the
             * merge would publish duplicate clips.                         */
            return sal_rebuild_swap(S, tmp, fin, wm, rebuilt);
        }
        S->sal->rb_ready = 0u; /* the .tmp vanished: rebuild anew          */
        S->sal->rb_active = 0u;
        sal_fold_ck_reset(S); /* [R12-2] a NEW rotation re-derives its folds */
    }
    if (S->sal != NULL && S->sal->rb_active != 0u) {
        uint8_t te = 0u, td = 0u;

        rc = sal_stat(S->sd, tmp, &te, &td, &tsz);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (te != 0u && td == 0u) {
            resuming = 1u;
            prev_order = S->sal->rb_order;
            (void)strncpy(prev_id, S->sal->rb_id, sizeof(prev_id) - 1u);
            prev_id[sizeof(prev_id) - 1u] = '\0';
            max_manifest = S->sal->rb_maxman;
            have_manifest = S->sal->rb_haveman;
            pend_have = S->sal->rb_pend_have;
            pend_order = S->sal->rb_pend_order;
            (void)strncpy(pend_id, S->sal->rb_pend_id, sizeof(pend_id) - 1u);
            pend_id[sizeof(pend_id) - 1u] = '\0';
            if (pend_have != 0u &&
                !sal_after_prev(pend_order, pend_id, prev_order, prev_id)) {
                /* [R15-2] a pending candidate that no longer sits AFTER the
                 * parked cursor belongs to a different sweep: drop it and
                 * let selection re-derive the truth rather than emit a row
                 * the cursor has already passed.                            */
                pend_have = 0u;
                S->sal->rb_pend_have = 0u;
            }
        } else {
            S->sal->rb_active = 0u; /* the .tmp vanished: rebuild anew     */
            S->sal->rb_pend_have = 0u;
        }
    }
    /* [B2-3] build-and-sync the WHOLE replacement FIRST; the damaged
     * journal is untouched until the tmp is durable and closed.           */
    if (S->sal != NULL && resuming == 0u) {
        S->sal->sel_have = 0u; /* [R7-2] a NEW session scans from position 0 */
        sal_rb_fold_reset(S); /* [R16-1] a NEW replacement re-derives BOTH
                               * its rows and its watermark walk: a claim
                               * earned by a discarded .tmp is not a fact    */
    }
    rc = (resuming != 0u) ? sw_open_append(&w, S, tmp, tsz)
                          : sw_open(&w, S, tmp);
    if (rc != VDOG_OK && resuming != 0u) {
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        (void)sal_remove_ok(S->sd, tmp);
        if (S->sal != NULL) {
            /* [R17-1] THE .tmp THIS reopen failed on is GONE, and a new
             * EMPTY one takes its place: the rows it had written are not
             * in the new file and the watermark walk it had done proves
             * nothing about it. Clearing only the selection cursor here
             * left rb_rows_done set, so the loop below skipped row
             * emission entirely and swapped in a ledger with ZERO clip
             * rows and one reserve line. One face, every fact at once.  */
            sal_rb_discard(S);
            /* [R8-2] the replacement .tmp starts EMPTY, so the selection
             * MUST restart at position 0: inheriting the paused cursor
             * would let the new file skip the ledger's earlier rows that
             * were never emitted into THIS tmp — and then replace the
             * journal with that truncated catalog.                        */
            S->sal->sel_have = 0u;
            S->sal->sel_skip = 0u;
            S->sal->sel_k = 0u;
            S->sal->sel_i = 0u;
        }
        sal_page_close(S); /* [R8-3] the parked listing is stale too: retire
                            * BOTH parked handles (closed, flags cleared)   */
        resuming = 0u;
        prev_order = 0ull;
        prev_id[0] = '\0';
        max_manifest = 0ull;
        have_manifest = 0u;
        pend_have = 0u; /* [R15-2] a NEW .tmp owes every row, in order     */
        pend_order = 0ull;
        pend_id[0] = '\0';
        if (S->sal != NULL) {
            S->sal->rb_pend_have = 0u;
        }
        rc = sw_open(&w, S, tmp);
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    /* [R4-2] NO batch cap: the loop leaves ONLY by verified exhaustion
     * (select walked the WHOLE listing) or by error/budget — every early
     * exit discards the tmp and keeps the old journal authoritative. A
     * partial ledger is never swapped in, whatever the clip count.       */
    for (;;) {
        uint32_t k = 0u, i;
        uint8_t exhausted = 0u;

        if (pend_have == 0u && S->sal != NULL && S->sal->rb_rows_done != 0u) {
            /* [R16-1] EVERY row is durable in .tmp already: the grant that
             * stopped last ran out INSIDE the watermark fold below, after
             * the rows were finished. Re-entering the selection now would
             * walk the WHOLE clips tree to discover nothing sits after the
             * parked cursor — exactly the work a parked step exists to save
             * [R15-2] — so leave for the fold and the seal. A candidate in
             * flight is never skipped: it is continued above.               */
            break;
        }
        if (pend_have != 0u) {
            /* [R15-2] CONTINUE the candidate the grant already paid to
             * SELECT. Re-running the listing to find it again spent an
             * equal grant entirely on work already done, so the same clip
             * was re-selected and its tombstone re-read forever and the
             * .tmp never grew past its first rows. The guard above proved
             * this candidate still sits AFTER the parked cursor, so it is
             * emitted (or skipped) exactly once.                           */
            emitted = 0u;
            rc = sal_emit_row(S, &w, pend_id, &emitted);
            if (rc == VDOG_ERR_SALVAGE_BUDGET) {
                return sal_rb_park(S, &w, tmp, prev_order, prev_id,
                                   have_manifest, max_manifest, 1u,
                                   pend_order, pend_id);
            }
            if (rc != VDOG_OK) {
                sw_abort(&w);
                { /* [R4-F3] quiesce, or refuse the mutation */
                    const int qrc = sal_mutate_close(S);

                    if (qrc != VDOG_OK) {
                        return qrc;
                    }
                }
                (void)sal_remove_ok(S->sd, tmp);
                sal_rb_discard(S); /* [R17-1] the file is gone: so are
                                    * its rows and its watermark walk  */
                return rc;
            }
            pend_have = 0u;
            if (S->sal != NULL) {
                S->sal->rb_pend_have = 0u;
            }
            (void)memcpy(prev_id, pend_id, sizeof(prev_id));
            prev_order = pend_order;
            if (emitted != 0u) {
                ++S->rebuilt_rows; /* [R5-2] REAL progress this call        */
                if (have_manifest == 0u || pend_order > max_manifest) {
                    max_manifest = pend_order;
                    have_manifest = 1u;
                }
            }
            continue;
        }
        rc = sal_select_next(S, clips, prev_order, prev_id, &k, &exhausted);
        if (rc == VDOG_ERR_SALVAGE_BUDGET) {
            /* [R6-2] a grant stop is a PAUSE: PARK the completed rows
             * durably in .tmp, remember the cursor, return BUDGET. No
             * candidate is in flight here, so none is parked as pending.   */
            return sal_rb_park(S, &w, tmp, prev_order, prev_id,
                               have_manifest, max_manifest, 0u, 0ull,
                               pend_id);
        }
        if (rc != VDOG_OK) {
            sw_abort(&w);
            (void)sal_remove_ok(S->sd, tmp); /* old journal stays            */
            sal_rb_discard(S); /* [R17-1] one face, every fact           */
            return rc;
        }
        if (k == 0u) {
            break;
        }
        for (i = 0u; i < k; ++i) {
            emitted = 0u;
            rc = sal_emit_row(S, &w, g_sel[i].name, &emitted);
            if (rc == VDOG_ERR_SALVAGE_BUDGET) {
                /* [R6-2] the row NOT yet in .tmp: the cursor stays at the
                 * last COMPLETED row, so the resume re-emits exactly one.
                 * [R15-2] THIS candidate is parked as pending with it, so
                 * the resume CONTINUES it instead of paying a whole listing
                 * pass to find it again.                                   */
                return sal_rb_park(S, &w, tmp, prev_order, prev_id,
                                   have_manifest, max_manifest, 1u,
                                   g_sel[i].order, g_sel[i].name);
            }
            if (rc != VDOG_OK) {
                sw_abort(&w);
                { /* [R4-F3] quiesce, or refuse the mutation */
                    const int qrc = sal_mutate_close(S);

                    if (qrc != VDOG_OK) {
                        return qrc;
                    }
                }
                (void)sal_remove_ok(S->sd, tmp);
                sal_rb_discard(S); /* [R17-1] one face, every fact   */
                return rc;
            }
            (void)memcpy(prev_id, g_sel[i].name, sizeof(prev_id));
            prev_order = g_sel[i].order;
            if (emitted != 0u) {
                /* [R15-1] ONLY a row that actually went into .tmp counts as
                 * a published clip. A clip skipped here — tombstone-owned,
                 * gone, or a manifest the card does not back — is NOT
                 * published, and counting its capture_order here is what
                 * let the replacement journal omit the durable reservation
                 * for exactly that order. The cursor above DOES advance
                 * past a processed candidate: selection owes it no second
                 * visit, and re-selecting it would never emit it either.  */
                ++S->rebuilt_rows; /* [R5-2] REAL progress this call       */
                if (have_manifest == 0u || g_sel[i].order > max_manifest) {
                    max_manifest = g_sel[i].order;
                    have_manifest = 1u;
                }
            }
        }
        if (exhausted != 0u) {
            break;
        }
    }
    if (S->sal != NULL) {
        /* [R16-1] The rows are COMPLETE (the loop above leaves only by
         * verified exhaustion) and durable in .tmp. Remember it: a grant
         * stop in the fold below is then a pause in the SEAL, not a reason
         * to re-buy the selection.                                         */
        S->sal->rb_rows_done = 1u;
    }
    /* [R16-1] The watermark the seal writes must cover EVERY order the card
     * has burned, and replay may have reached only some of the intents (or
     * none). Ask the tombstone tree itself — bounded, billed and resumable.
     */
    rc = sal_rb_fold_tombs(S, wm);
    if (rc == VDOG_ERR_SALVAGE_BUDGET) {
        /* [R16-1] A PAUSE, not a failure: the rows stay parked in .tmp, the
         * fold keeps its own cursor and its folded max on the session, and
         * the next equal grant continues the walk it was on.               */
        return sal_rb_park(S, &w, tmp, prev_order, prev_id, have_manifest,
                           max_manifest, 0u, 0ull, pend_id);
    }
    if (rc != VDOG_OK) {
        sw_abort(&w);
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        (void)sal_remove_ok(S->sd, tmp); /* old journal stays       */
        sal_rb_discard(S); /* [R16-1]/[R17-1] nothing of this one
                            * survives: not its rows, not its walk  */
        return rc;
    }
    /* [B2-2] the durable watermark line, LAST, whenever reservations exist
     * beyond the published clips — including the zero-clip case.           */
    if (wm->have != 0u &&
        (have_manifest == 0u || wm->max_order > max_manifest)) {
        if (vdog_catalog_build_reserve_line(wm->max_order, line,
                                            (size_t)sizeof(line)) != 0) {
            sw_abort(&w);
            { /* [R4-F3] quiesce, or refuse the mutation */
                const int qrc = sal_mutate_close(S);

                if (qrc != VDOG_OK) {
                    return qrc;
                }
            }
            (void)sal_remove_ok(S->sd, tmp);
            sal_rb_discard(S); /* [R17-1] one face, every fact   */
            return VDOG_ERR_CAT_LINE_TOO_LONG;
        }
        sw_str(&w, line); /* sealed WITH its terminator by the builder      */
    }
    rc = sw_finish(&w); /* flushed, synced and CLOSED before the swap       */
    if (rc != VDOG_OK) {
        { /* [R4-F3] quiesce, or refuse the mutation */
            const int qrc = sal_mutate_close(S);

            if (qrc != VDOG_OK) {
                return qrc;
            }
        }
        (void)sal_remove_ok(S->sd, tmp);
        sal_rb_discard(S); /* [R17-1] one face, every fact       */
        return rc;
    }
    if (S->sal != NULL) {
        /* [R7-1] EVERY row and the reserve line are durable NOW: from
         * here the only unfinished step is the swap, and a retry must
         * never touch the append path again.                               */
        S->sal->rb_ready = 1u;
    }
    return sal_rebuild_swap(S, tmp, fin, wm, rebuilt);
}

static void sal_fold_claim(sal_wm_t *wm, uint64_t order)
{
    if (wm->have == 0u || order > wm->max_order) {
        wm->max_order = order;
        wm->have = 1u;
    }
}

/* Does a clip directory still carry a tombstone? (Replay owns it, so the
 * classifier must not resurrect anything it names.) */
static int sal_tombstoned(sal_t *S, const char *clip_id, uint8_t *yes)
{
    char path[VDOG_SD_PATH_MAX];
    uint8_t exists = 0u, is_dir = 0u;
    int rc = sal_tomb_path(S, clip_id, path, sizeof(path));

    *yes = 0u;
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_concat(path, sizeof(path), path, VDOG_SALVAGE_TOMB_SUFFIX);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_stat(S->sd, path, &exists, &is_dir, NULL);
    if (rc != VDOG_OK) {
        return rc;
    }
    *yes = (exists != 0u && is_dir == 0u) ? 1u : 0u;
    return VDOG_OK;
}

/* One bounded window of the clips/ sweep. acting==0 is the harvest pass
 * (counts + order claims only); acting==1 classifies and mutates.        */
static int sal_sweep(sal_t *S, sal_wm_t *wm, uint8_t acting, uint8_t *done)
{
    char clips[VDOG_SD_PATH_MAX];
    uint32_t cap_lim;
    int rc;

    *done = 0u;
    rc = sal_root_rel(S, "clips", clips, sizeof(clips));
    if (rc != VDOG_OK) {
        return rc;
    }
    cap_lim = S->cfg->max_candidates;
    if (cap_lim == 0u || cap_lim > VDOG_SALVAGE_CANDIDATE_MAX) {
        cap_lim = VDOG_SALVAGE_CANDIDATE_MAX;
    }
    for (;;) { /* [R7-5] only a BUDGET return preserves the entry position;
                * completion and fresh passes clear it (see below/init).   */
        uint32_t n = 0u, total = 0u, i;
        uint8_t missed = 0u;
        uint8_t first = 1u;

        if (S->sal->sw_pg_valid != 0u && S->sal->sweep_rk_valid != 0u &&
            S->sal->sweep_rk_act == acting && S->sal->have_key != 0u &&
            strcmp(S->sal->cursor_key, S->sal->sweep_rk) == 0 &&
            S->sal->sweep_ei <= S->sal->sw_pg_n) {
            /* [R9-2] LISTING cursor and SELECTION cursor are separate: the
             * paused ENTRY cursor resumes on the cached delivered page,
             * so no listing runs and a small grant can never reset (or
             * re-charge) the walk of entries this page holds.            */
            n = S->sal->sw_pg_n;
            total = S->sal->sw_pg_total;
        } else {
            rc = sal_page_at(S, clips, g_ents,
                             (uint32_t)(sizeof(g_ents) / sizeof(g_ents[0])),
                             S->sal->cursor_key, S->sal->have_key, &n, &total,
                             &missed, NULL,
                             (S->sal->have_key != 0u) ? 1u : 0u,
                             (uint8_t)(2u + ((acting != 0u) ? 1u : 0u)));
                             /* [R8-3] harvest = mode 2, act = mode 3: each
                              * sweep resumes ONLY its own parked listing*/
            if (rc != VDOG_OK) {
                return rc;
            }
            if (missed != 0u) {
                /* [R2-4] the entry the cursor rested on was archived under
                 * us: restart from the top. Entries already acted on answer
                 * from the candidate table (no re-action, no re-charge);
                 * entries that SHIFTED are simply seen again — zero skips. */
                S->sal->have_key = 0u;
                S->sal->sw_pg_valid = 0u; /* [R9-2] page identity died    */
                continue;
            }
            S->sal->sw_pg_valid = 1u; /* [R9-2] cache the delivered page   */
            S->sal->sw_pg_n = n;
            S->sal->sw_pg_total = total;
        }
        if (acting != 0u && n > 0u) {
            /* [R1-12] one journal scan for the WHOLE window, before any of
             * its candidates is classified or mutated.                     */
            rc = sal_rows_scan(S, g_ents, n, g_rows);
            if (rc != VDOG_OK) {
                return rc;
            }
        }
        for (i = (first != 0u && S->sal->sweep_rk_valid != 0u &&
                  S->sal->sweep_rk_act == acting &&
                  S->sal->have_key != 0u &&
                  strcmp(S->sal->cursor_key, S->sal->sweep_rk) == 0)
                     ? S->sal->sweep_ei
                     : 0u; /* [R7-5] resume the paused page at the paused
                            * entry: its grant was already spent           */
             i < n; ++i) {
            sal_file_t act, man, pay_p, idx_p;
            char dir[VDOG_SD_PATH_MAX];
            uint8_t tomb = 0u;

            first = 0u;

            /* [R2-4] a resumed ACT call walking past a removal: an entry
             * already fully acted on answers from the candidate table —
             * skip it WITHOUT re-charging or re-classifying.               */
            if (acting != 0u && sal_seen_candidate(S, g_ents[i].name)) {
                sal_mark(S, g_ents[i].name);
                continue;
            }
            if (S->budget_left < (uint64_t)SAL_WIN) {
                /* [R7-5] park the ENTRY position: equal grants advance
                 * strictly forward instead of re-walking (and re-paying
                 * for) the same page head forever.                        */
                S->sal->sweep_ei = i;
                (void)strncpy(S->sal->sweep_rk, S->sal->cursor_key,
                              sizeof(S->sal->sweep_rk) - 1u);
                S->sal->sweep_rk[sizeof(S->sal->sweep_rk) - 1u] = '\0';
                S->sal->sweep_rk_valid = S->sal->have_key;
                S->sal->sweep_rk_act = acting;
                S->sal->sw_pg_valid = 1u; /* [R9-2] the page rides along:  */
                S->sal->sw_pg_n = n;      /* the entry resume needs NO     */
                S->sal->sw_pg_total = total; /* listing at all             */
                return VDOG_ERR_SALVAGE_BUDGET;
            }
            S->budget_left -= 1ull;
            ++S->rep->dirs_seen;
            if (g_ents[i].is_dir == 0u ||
                !vdog_catalog_id_ok(g_ents[i].name)) {
                ++S->rep->junk_dirs;
                sal_mark(S, g_ents[i].name);
                continue; /* NEVER opened, NEVER touched: hostile name      */
            }
            ++S->rep->dirs_scanned;
            rc = sal_tombstoned(S, g_ents[i].name, &tomb);
            if (rc != VDOG_OK) {
                return rc;
            }
            rc = sal_clip_dir(S, g_ents[i].name, dir, sizeof(dir));
            if (rc != VDOG_OK) {
                return rc;
            }
            rc = sal_probe(S, dir, SAL_ACTIVE_NAME, &act);
            if (rc == VDOG_OK) {
                rc = sal_probe(S, dir, SAL_MANIFEST_NAME, &man);
            }
            if (rc == VDOG_OK) {
                rc = sal_probe(S, dir, SAL_PAY_PART, &pay_p);
            }
            if (rc == VDOG_OK) {
                rc = sal_probe(S, dir, SAL_IDX_PART, &idx_p);
            }
            if (rc != VDOG_OK) {
                return rc;
            }
            if (tomb == 0u && act.present != 0u && act.is_dir == 0u) {
                uint8_t a_ok = 0u;

                rc = sal_read_active(S, g_ents[i].name, &g_active, &a_ok);
                if (rc != VDOG_OK) {
                    return rc;
                }
                if (a_ok != 0u) {
                    sal_fold_claim(wm, g_active.capture_order);
                }
            }
            if (tomb == 0u && man.present != 0u && man.is_dir == 0u) {
                uint8_t survives = 0u;
                uint64_t order = 0ull;

                rc = sal_manifest_survives(S, g_ents[i].name, &survives,
                                           &order);
                if (rc != VDOG_OK) {
                    return rc;
                }
                if (survives != 0u) {
                    sal_fold_claim(wm, order);
                    if (S->rep->journal_exists == 0u &&
                        S->sal->journal_state != 1u) {
                        S->sal->need_reconcile = 1u; /* (b) absent journal   */
                    }
                }
            }
            if (acting == 0u) {
                if (pay_p.present != 0u || idx_p.present != 0u) {
                    ++S->rep->candidates_total;
                }
                sal_mark(S, g_ents[i].name);
                continue;
            }
            {
                vdog_salvage_candidate_t *cc;
                int rep_idx;
                int have_i = sal_find_candidate(S, g_ents[i].name);
                uint8_t new_row = 0u;

                if (have_i >= 0) {
                    /* [R6-4] a DEFERRED/interrupted row of THIS pass:
                     * re-evaluate it in place — no duplicate report row,
                     * no silent skip.                                      */
                    cc = &S->rep->candidate[(uint32_t)have_i];
                    rep_idx = have_i;
                } else if (S->rep->n_candidates < cap_lim) {
                    cc = &S->rep->candidate[S->rep->n_candidates];
                    rep_idx = (int)S->rep->n_candidates;
                    new_row = 1u;
                } else {
                    /* [R3-2] a FULL REPORT is not a full card: max_candidates
                     * bounds the SUMMARY ARRAY only. The sweep keeps acting
                     * on a scratch row and counting totals — it never
                     * stalls on the same clip forever.                     */
                    memset(&g_scand, 0, sizeof(g_scand));
                    cc = &g_scand;
                    rep_idx = -1; /* [R5-4] no report row, no pointer test */
                    new_row = 0u;
                }
                rc = sal_act_dir(S, g_ents[i].name, tomb, &g_rows[i], cc,
                                 rep_idx, wm);
                if (cc->quarantined != 0u) {
                    ++S->rep->clips_quarantined;
                } else if (cc->preserved != 0u) {
                    ++S->rep->clips_published;
                } else if (cc->published != 0u) {
                    ++S->rep->clips_recovered;
                }
                if (rc != VDOG_OK) {
                    if (rc == VDOG_ERR_SALVAGE_QUARANTINE_FULL) {
                        /* full archive: fail closed, keeping everything     */
                        S->rep->first_error = rc;
                    }
                    return rc;
                }
                if (new_row != 0u && S->rep->n_candidates < cap_lim) {
                    ++S->rep->n_candidates; /* [R6-4] only a FRESH row    */
                }
            }
            sal_mark(S, g_ents[i].name);
        }
        S->sal->sw_pg_valid = 0u; /* [R9-2] page CONSUMED: the next window
                                   * must be a real listing, never a
                                   * replay of these entries               */
        if (n < (uint32_t)(sizeof(g_ents) / sizeof(g_ents[0]))) {
            break; /* the listing ENDED inside this page                     */
        }
    }
    S->sal->enumerated = 1u;
    *done = 1u;
    S->sal->sweep_rk_valid = 0u; /* [R7-5] the sweep COMPLETED: no
                                       * paused entry survives it        */
    S->sal->sweep_ei = 0u;
    S->sal->sw_pg_valid = 0u;
    S->sal->sw_pg_n = 0u;
    S->sal->sw_pg_total = 0u;
    return VDOG_OK;
}
/* The committed-catalog facts that decide the rebuild, folded into the
 * watermark on the way (plan §5.5 triggers a/b/c). */
static int sal_journal_probe(sal_t *S, sal_wm_t *wm, uint8_t *need)
{
    char path[VDOG_SD_PATH_MAX];
    vdog_catalog_health_t health;
    sal_pf_t pf;
    uint8_t exists = 0u;
    uint8_t i;
    int rc;

    *need = 0u;
    rc = sal_cat_path(S, VDOG_CATALOG_JOURNAL_NAME, path, sizeof(path));
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_stat(S->sd, path, &exists, NULL, &S->journal_bytes);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists == 0u) {
        S->journal_bytes = 0ull;
    }
    S->jsize_valid = 1u; /* [R9-6] freshly measured: the cache is honest
                          * until the next append/heal/swap clears it      */
    S->rep->journal_exists = (exists != 0u) ? 1u : 0u;
    S->sal->journal_state = (exists != 0u) ? 1u : 2u; /* [R5-2]           */
    memset(&health, 0, sizeof(health));
    pf.wm = wm;
    pf.suspect = 0u;
    if (exists != 0u) {
        if (S->sal == NULL || S->sal->jp_fold == 0u) {
            /* [R8-1] ONE stream scan of the live journal carries the
             * watermark claim AND flags any line that holds no claim.
             * The charge is atomic (all-or-nothing): a probe stopped by
             * budget consumed nothing and re-runs honestly later.        */
            rc = sal_charge_journal(S, path);
            if (rc != VDOG_OK) {
                return rc;
            }
            rc = vdog_catalog_scan_lines(S->sd, S->cat, path,
                                         sal_probe_fold_cb, &pf);
            if (rc != VDOG_OK) {
                return rc;
            }
            if (S->sal != NULL) {
                S->sal->jp_fold = 1u;
                S->sal->jp_suspect = pf.suspect;
            }
        } else if (S->sal != NULL) {
            pf.suspect = S->sal->jp_suspect; /* replayed: not re-paid,
                                              * never skipped            */
        }
        if (pf.suspect != 0u) {
            /* A claim-less line may be DAMAGE or a torn tail, and the
             * report must tell them apart: the precise classification
             * runs only then, charged as the second walk it is.         */
            if (S->sal == NULL || S->sal->jp_health == 0u) {
                rc = sal_charge_journal(S, path);
                if (rc != VDOG_OK) {
                    return rc;
                }
                rc = vdog_catalog_journal_health(S->cat, &health);
                if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
                    return rc;
                }
                S->jsize_valid = 0u; /* [R9-6] health may have HEALED the
                                      * tail: the size on disk is new       */
                if (S->sal != NULL) {
                    if (rc == VDOG_OK) {
                        if (health.damaged_lines > 0ull) {
                            S->sal->jp_damaged = 1u;
                        }
                        if (health.torn_tail != 0u) {
                            S->sal->jp_torn = 1u;
                        }
                    }
                    S->sal->jp_health = 1u; /* an answer, never a pause  */
                }
            } else if (S->sal != NULL) {
                if (S->sal->jp_damaged != 0u) {
                    health.damaged_lines = 1ull;
                }
                if (S->sal->jp_torn != 0u) {
                    health.torn_tail = 1u;
                }
            }
        }
    }
    if (health.damaged_lines > 0ull) {
        *need = 1u; /* (a) damaged lines */
        S->rep->journal_damaged = 1u;
    }
    /* [R13-1] A torn tail used to earn two claims here that it had not paid
     * for.
     *
     * The first was torn_tail_healed, set the moment the tail was CLASSIFIED
     * on the theory that "the append self-heals it" [Q6]. A heal is a
     * truncation that COMMITTED. The catalog records that fact on its own
     * instance (vdog_catalog_t.tail_healed) at the moment the truncate goes
     * through, and the report says so only at FINISH, from that bit. A pass
     * whose heal was refused no longer claims a repair it did not perform.
     *
     * The second was the assumption that the heal is always available. It is
     * BOUNDED: cat_last_nl_boundary reads backward at most
     * VDOG_CATALOG_TAIL_SCAN_MAX bytes and then REFUSES with
     * VDOG_ERR_CAT_SCAN_INCOMPLETE, leaving the ledger byte-for-byte as it
     * was. An unterminated tail past that ceiling is not a heal at all - it
     * is a ledger whose history cannot be certified, and the honest answer is
     * the same bounded reconciliation every other lying journal gets (plan
     * §5.5): the displaced ledger is folded into the archive, the reservation
     * claims survive the fold, and rows come back from ground truth. The
     * routing itself lives at the three ledger writes
     * (sal_journal_torn_prepay -> sal_tail_pause), BEFORE any of them
     * publishes, so a verified clip is never left without its row.
     *
     * The probe deliberately does NOT guess healability from the ledger's
     * SIZE: a 700 KB ledger whose tail lost four bytes heals in ONE backward
     * read, and a 2 KB ledger with a 70 KB tail heals in none. Only the
     * bounded walk itself knows, so only its refusal reconciles a card.  */
    /* (c) a leftover tmp is untrusted and discarded; a leftover .old is
     * harvested into the watermark and then removed — either is a rebuild
     * trigger, because the journal's history is no longer trustworthy.    */
    {
        static const char *const residue[] = {VDOG_CATALOG_JOURNAL_NAME ".tmp",
                                              VDOG_CATALOG_JOURNAL_NAME ".old",
                                              "catalog.damaged-9.old",
                                              "catalog.damaged-9.bak"};
        uint32_t k;

        for (k = (S->sal != NULL) ? (uint32_t)S->sal->jp_res_i : 0u;
             k < 4u; ++k) {
            uint8_t re = 0u;

            rc = sal_cat_path(S, residue[k], path, sizeof(path));
            if (rc != VDOG_OK) {
                return rc;
            }
            rc = sal_stat(S->sd, path, &re, NULL, NULL);
            if (rc != VDOG_OK) {
                return rc;
            }
            if (re != 0u) {
                *need = 1u;
                if (k != 0u) { /* [R3-3] the parked slot 9 feeds the watermark
                                * exactly like the displaced journal does    */
                    rc = sal_fold_order(S, path, wm);
                    if (rc != VDOG_OK) {
                        return rc;
                    }
                    /* [R2-2] the displaced journal is NOT removed here: the
                     * rebuild adopts it into the damaged archive only AFTER
                     * its own replacement has COMMITTED. Removing it at probe
                     * time burned the evidence a crashed (or refused) rebuild
                     * still needs on the next boot.                          */
                } else if (S->dry_run == 0u) {
                    { /* [R4-F3] quiesce, or refuse the mutation */
                        const int qrc = sal_mutate_close(S);

                        if (qrc != VDOG_OK) {
                            return qrc;
                        }
                    }
                    rc = sal_remove_ok(S->sd, path);
                    if (rc != VDOG_OK) {
                        return rc;
                    }
                }
            }
            /* [R8-1] slot FULLY serviced (or honestly absent): a resumed
             * probe starts here, never before — the orphan-.tmp obligation
             * set above survives the budget exit via need_reconcile.     */
            if (S->sal != NULL) {
                S->sal->jp_res_i = (uint8_t)(k + 1u);
            }
        }
    }
    /* the archives ALWAYS feed the watermark, damage or no damage */
    {
        sal_wm_t journal_wm = *wm; /* what the JOURNAL itself claimed       */

        for (i = (S->sal != NULL) ? (uint32_t)S->sal->jp_arch_i : 0u;
             i < 10u; ++i) {
            char rel[VDOG_SD_PATH_MAX];
            sal_wm_t arch;

            (void)snprintf(rel, sizeof(rel), "catalog.damaged-%u.jsonl",
                           (unsigned)i);
            rc = sal_cat_path(S, rel, path, sizeof(path));
            if (rc != VDOG_OK) {
                return rc;
            }
            memset(&arch, 0, sizeof(arch));
            rc = sal_fold_order(S, path, &arch);
            if (rc != VDOG_OK) {
                return rc;
            }
            if (S->sal != NULL) {
                /* [R8-1] this archive's fold PAID: a resumed probe starts
                 * at the NEXT slot — no re-charge, no skipped archive.   */
                S->sal->jp_arch_i = (uint8_t)(i + 1u);
            }
            if (arch.have == 0u) {
                continue;
            }
            if (journal_wm.have == 0u ||
                arch.max_order > journal_wm.max_order) {
                /* [R2-2] an archive OUTRANKS the live journal (or the
                 * journal is ABSENT while archives speak): the catalog
                 * lies about history that only ground truth can settle.   */
                *need = 1u;
            }
            if (wm->have == 0u || arch.max_order > wm->max_order) {
                wm->max_order = arch.max_order;
                wm->have = 1u;
            }
        }
    }
    return VDOG_OK;
}

/* [R12-#3] The ONE "record the fault that ENDED this pass" rule, read by
 * both rebuild returns below and by the two endings of the pass finisher: a
 * report that says NOTHING may be filled, and so may one whose only news is
 * the pause marker an earlier call of THIS session left in it - a report may
 * not END a run saying "waiting on a grant" beside a code that is not a
 * pause [R11-#2]. A fault an earlier phase recorded is NEVER overwritten:
 * the first cause is the explanation and a later one cannot improve on it. */
static void sal_note_primary(vdog_salvage_report_t *rep, int code)
{
    if (rep->first_error == VDOG_OK ||
        rep->first_error == VDOG_ERR_SALVAGE_BUDGET) {
        rep->first_error = code;
    }
}

/* [R12-#2] The ONE "what has THIS pass accomplished" verdict, read by every
 * ending that names one. A pass that merely PAUSED cannot keep calling
 * itself a storage fault because an earlier call of the same session ended
 * in one, and neither can one that COMPLETED: the verdict belongs to what
 * the card shows, not to the worst moment the session has had.            */
static vdog_salvage_verdict_t sal_verdict_of(const vdog_salvage_report_t *rep)
{
    if (rep->clips_recovered != 0u || rep->clips_quarantined != 0u ||
        rep->catalog_rebuilt != 0u || rep->tombstones_replayed != 0u ||
        rep->media_truncations != 0u) {
        return VDOG_SALVAGE_VERDICT_RECOVERED;
    }
    if (rep->candidates_total != 0u) {
        return VDOG_SALVAGE_VERDICT_UNRECOVERABLE;
    }
    return VDOG_SALVAGE_VERDICT_CLEAN;
}

static int sal_machine(sal_t *S, sal_wm_t *wm)
{
    for (;;) {
        uint8_t done = 0u;
        int rc;


        if (S->budget_left < (uint64_t)SAL_WIN) {
            return VDOG_ERR_SALVAGE_BUDGET;
        }
        switch (S->sal->phase) {
        case SAL_PH_TOMBSTONES:
            rc = sal_replay_tombstones(S, wm, &done);
            if (rc != VDOG_OK) {
                return rc;
            }
            if (done == 0u) {
                if (S->sal->tomb_rounds + 1u >= SAL_TOMB_ROUNDS_MAX) {
                    return VDOG_ERR_SALVAGE_BUDGET;
                }
                ++S->sal->tomb_rounds;
                break;
            }
            S->sal->phase = SAL_PH_ENUMERATE;
            S->sal->cursor = 0u;
            S->sal->have_key = 0u;
            break;
        case SAL_PH_ENUMERATE:
            rc = sal_sweep(S, wm, 0u, &done);
            if (rc != VDOG_OK) {
                return rc;
            }
            S->sal->phase = SAL_PH_ACT;
            S->sal->cursor = 0u;
            S->sal->have_key = 0u;
            break;
        case SAL_PH_ACT:
            rc = sal_sweep(S, wm, 1u, &done);
            if (rc != VDOG_OK) {
                return rc;
            }
            S->sal->phase = SAL_PH_RECONCILE;
            S->sal->cursor = 0u;
            S->sal->have_key = 0u;
            break;
        case SAL_PH_RECONCILE:
            if (S->sal->need_reconcile != 0u) {
                if (S->sal->swap_done == 0u) {
                    uint8_t rebuilt = 0u;

                    if (S->sal->reconcile_left == 0u) {
                        /* [R12-#3] The same rule the return below runs: an
                         * inherited pause marker is not news this ending
                         * may reuse. DISCLOSED: no pose on the shipped
                         * paths reaches THIS return with the marker up
                         * (every attempt above ends the pass with its own
                         * code); it is the consistency half of one rule.  */
                        sal_note_primary(S->rep, VDOG_ERR_SALVAGE_JOURNAL);
                        return VDOG_ERR_SALVAGE_JOURNAL;
                    }
                    rc = sal_rebuild(S, wm, &rebuilt);
                    if (rc == VDOG_ERR_SALVAGE_BUDGET) {
                        /* [R6-2] an ordinary grant stop is a PAUSE whether
                         * or not the first row landed: .tmp and its cursor
                         * survive on the instance, NO attempt is burned
                         * and NO journal fault is returned.                *
                         * [R11-4] An append is a WHOLE-JOURNAL walk now,
                         * so a boot can legitimately stop with fewer rows
                         * written than before. An attempt is spent ONLY by
                         * a boot that moved NOTHING: rows land in .tmp and
                         * advance rb_order, so a big ledger on a small
                         * grant pauses forward forever, while a rebuild
                         * that cannot make a single row under ANY grant
                         * still exhausts its attempts and fails CLOSED.    */
                        return VDOG_ERR_SALVAGE_BUDGET;
                    }
                    --S->sal->reconcile_left; /* a REAL attempt was spent   */
                    if (rc != VDOG_OK) {
                        /* [B2-3] the tmp is discarded and the OLD journal
                         * stays authoritative: the pass reports the journal
                         * failure, card's own answer kept as first_error.
                         * [R12-#3] "kept" has to mean KEPT. A boot that
                         * paused earlier in THIS session recorded that
                         * pause as first_error (that is what a paused
                         * report says), and filling only an EMPTY one there
                         * swallowed the card's answer entirely: the API
                         * wrapped the rebuild as VDOG_ERR_SALVAGE_JOURNAL,
                         * the report named no fault at all, and the one
                         * figure that says whether the MEDIA is sick - a
                         * -74 from the driver, not a rebuild verdict - never
                         * reached the operator. The pause marker is the only
                         * thing this ending may replace [R11-#2]: a fault
                         * an earlier phase recorded stays the primary.    */
                        sal_note_primary(S->rep, rc);
                        return VDOG_ERR_SALVAGE_JOURNAL;
                    }
                }
                /* [R3-5][R4-3] the truthful ledger committed: complete
                 * every deferred fixation NOW — publish, journal row and
                 * the active.json discharge all land THIS boot, before the
                 * mount is allowed. [R4-4] the drain is NOT conditional on
                 * rebuilt (an empty rebuild still owes every fixation) and
                 * an entry that does not discharge fails the pass CLOSED:
                 * the queue survives, need_reconcile survives, and the
                 * READY gate below refuses the mount either way.           */
                if (S->sal->n_defer != 0u) {
                    uint8_t d;

                    for (d = S->sal->defer_cursor;
                         d < S->sal->n_defer; ++d) {
                        sal_ent_t one;
                        sal_row_t drow;
                        vdog_salvage_candidate_t scratch;
                        vdog_salvage_candidate_t *cc;
                        int rep_idx;

                        (void)strncpy(one.name, S->sal->defer_id[d],
                                      sizeof(one.name) - 1u);
                        one.name[sizeof(one.name) - 1u] = '\0';
                        one.is_dir = 1u;
                        rc = sal_rows_scan(S, &one, 1u, &drow);
                        if (rc != VDOG_OK) {
                            if (S->rep->first_error == VDOG_OK) {
                                S->rep->first_error = rc; /* [R4-3]         */
                            }
                            return rc;
                        }
                        if (S->sal->defer_row[d] <
                            (uint8_t)S->rep->n_candidates) {
                            cc = &S->rep->candidate[S->sal->defer_row[d]];
                            rep_idx = (int)S->sal->defer_row[d];
                        } else {
                            memset(&scratch, 0, sizeof(scratch));
                            cc = &scratch;
                            rep_idx = -1; /* [R5-4] plain index, no games  */
                        }
                        rc = sal_act_dir(S, S->sal->defer_id[d], 0u, &drow,
                                         cc, rep_idx, wm);
                        if (rc != VDOG_OK) {
                            /* [R4-3] any fault — budget, IO, archive full —
                             * keeps the queue queued: the pass fails and
                             * the mount stays refused.                     */
                            if (S->rep->first_error == VDOG_OK) {
                                S->rep->first_error = rc;
                            }
                            return rc;
                        }
                        if (cc->quarantined == 0u && cc->preserved == 0u &&
                            cc->published == 0u) {
                            /* [R4-4] the revisit did NOT discharge the
                             * fixation: never walk past an owed clip.      */
                            if (S->rep->first_error == VDOG_OK) {
                                S->rep->first_error =
                                    VDOG_ERR_SALVAGE_JOURNAL;
                            }
                            return VDOG_ERR_SALVAGE_JOURNAL;
                        }
                        if (cc->quarantined != 0u) {
                            ++S->rep->clips_quarantined;
                        } else if (cc->preserved != 0u) {
                            ++S->rep->clips_published;
                        } else if (cc->published != 0u) {
                            ++S->rep->clips_recovered;
                        }
                        /* [R5-2] this fixation is DISCHARGED: a resumed
                         * drain continues PAST it, never from the head.   */
                        S->sal->defer_cursor = (uint8_t)(d + 1u);
                    }
                    S->sal->n_defer = 0u;
                    S->sal->defer_cursor = 0u;
                }
                /* [R4-3] owed-until-drained. Both ways OUT of a reconcile
                 * discharge the obligation: the drain of deferred fixations
                 * (below) and the round-13 re-sweep, whose ledger is already
                 * committed and whose owed work is an ACTION the rewound
                 * sweep still has to do. Leaving need_reconcile set there
                 * made the very next check fail the pass CLOSED on a rebuild
                 * that had just succeeded.                                  */
                S->sal->need_reconcile = 0u;
                if (S->sal->tail_reconcile != 0u) {
                    /* [R13-1] The refusal stopped work BEFORE it published,
                     * and the phase was rewound to reconcile. The truthful
                     * ledger is in place now, so hand the interrupted phase
                     * BACK. [R14-1] Which phase that was matters:
                     *   - an ACTION candidate stopped before its rename has
                     *     to be swept again, and published candidates answer
                     *     from the candidate table (no re-action, no
                     *     re-charge);
                     *   - the TOMBSTONE REPLAY owns intents the card already
                     *     committed to. Replaying it is the ONLY thing that
                     *     retires a pruned directory and lands its order
                     *     reservation; resuming ACT instead left the
                     *     directory standing, and the rebuild — which builds
                     *     the catalog from the DISK — served the pruned clip
                     *     back. The replay's own cursor still points at the
                     *     tombstone that was refused (it advances only after
                     *     a completed replay), so this is a continuation,
                     *     not a restart; the harvest and action sweeps that
                     *     follow re-derive everything else on the truthful
                     *     ledger.
                     * The ledger is brand new and terminated either way, so
                     * its torn claim retires with it.                       */
                    S->sal->tail_reconcile = 0u;
                    S->sal->jp_torn = 0u;
                    S->jsize_valid = 0u;
                    S->sal->phase =
                        (S->sal->resume_phase == SAL_PH_TOMBSTONES)
                            ? SAL_PH_TOMBSTONES
                            : SAL_PH_ACT;
                    S->sal->cursor = 0u;
                    S->sal->have_key = 0u;
                    break;
                }
            }
            if (S->sal->need_reconcile != 0u) {
                /* [R2-4] a rebuild the pass still OWES cannot be waived:
                 * mounting on a journal whose rows still lie would serve
                 * catalog entries the card contradicts. Fail closed; the
                 * next boot retries with a fresh reconcile budget.         */
                if (S->rep->first_error == VDOG_OK) {
                    S->rep->first_error = VDOG_ERR_SALVAGE_JOURNAL;
                }
                return VDOG_ERR_SALVAGE_JOURNAL;
            }
            if (S->sal->defer_failed != 0u) {
                /* [R5-2][R5-4] the debt queue OVERFLOWED earlier in this
                 * same pass: the truthful rebuild retired the lying rows,
                 * yet the clips the queue dropped still owe fixation —
                 * they were never even queued. Re-sweep ACT: fixed dirs
                 * answer from the candidate table (no re-action, no
                 * re-charge), the missed ones queue and drain now. The
                 * ledger resets so a SECOND overflow still fails closed.  */
                S->sal->defer_failed = 0u;
                S->sal->tail_reconcile = 0u; /* this sweep is owed anyway   */
                S->sal->phase = SAL_PH_ACT;
                S->sal->cursor = 0u;
                S->sal->have_key = 0u;
                break;
            }
            S->sal->phase = SAL_PH_FINISH;
            break;
        default:
            /* [R9-5c] If any dir_read burst outran the grant, the cap
             * (or its refund path) could not honestly bill that call:
             * the pass must not CLAIM convergence on work it never
             * paid for. Stop as if on budget - a fresh, honest grant
             * finishes and converges.                                    */
            return (S->budget_starved != 0u) ? VDOG_ERR_SALVAGE_BUDGET
                                             : VDOG_OK;
        }
    }
}

static void sal_finish_report(sal_t *S, vdog_salvage_report_t *rep, int rc)
{
    if (S->sal != NULL && S->sal->rebuilt_ever != 0u) {
        rep->catalog_rebuilt = 1u; /* [R5-2] committed EARLIER in the pass */
    }
    if (rc == VDOG_ERR_SALVAGE_BUDGET) {
        rep->resumed = 1u;   /* [R1-5] incomplete: the mount stays refused  */
        rep->budget_hit = 1u;
        rep->mount_allowed = 0u;
        /* [R12-#2] The mirror of [R11-#2] below, for the one rule BOTH
         * directions of the same bug needed: a report says ONE thing. A
         * fatal verdict ENDS a pass and clears the pause flags; a PAUSE is
         * not an ending, so it cannot carry an ending's advice. The
         * documented same-session resume hands this call the very report an
         * earlier call of THIS session filled, and nothing on a paused
         * report may keep saying "this card is sick, format it": §5 sends
         * the operator to that advisory, and the boot that follows the pause
         * may well be the one that finishes the work. needs_format is set
         * ONLY by an ending above and by a startup refusal that returns
         * without running, so clearing it here cannot erase a live
         * advisory - and a fresh boot zeroes the report anyway, which is
         * why this changes nothing at all for a pass that never was ended. */
        rep->needs_format = 0u;
        if (rep->verdict == VDOG_SALVAGE_VERDICT_STORAGE_FAULT) {
            /* the stale ending's verdict, never this pass's: what this pass
             * has ACTUALLY done is the only honest answer while it runs on */
            rep->verdict = sal_verdict_of(rep);
        }
        /* NOT sal_note_primary(): a pause is news about the GRANT, never
         * about the card, so it may fill an empty report but may never
         * displace a fault an earlier phase recorded [R11-#2].            */
        if (rep->first_error == VDOG_OK) {
            rep->first_error = rc;
        }
        return;
    }
    if (rc == VDOG_ERR_SALVAGE_DEFER_FULL) {
        /* [R5-4] owed fixation, never silent: the mount stays refused and
         * the debt code is distinct from BOTH completion and the full
         * archive's VDOG_ERR_SALVAGE_QUARANTINE_FULL.                     */
        rep->mount_allowed = 0u;
        rep->resumed = 0u;
        rep->budget_hit = 0u;
        /* [R11-#2] Same rule as the fatal branch below, for the same reason:
         * this verdict is an ENDING with a name of its own (owed fixation),
         * so the pause marker a resumed report carried cannot stay as the
         * report's first news. DISCLOSED: no pose on the shipped paths
         * reaches THIS branch on an inherited paused report - the fatal
         * branch above is the one with a discriminator; this mirror is the
         * consistency half of the same one rule, not a measured fix.      */
        if (rep->first_error == VDOG_OK ||
            rep->first_error == VDOG_ERR_SALVAGE_BUDGET) {
            rep->first_error = rc;
        }
        rep->verdict = sal_verdict_of(rep);
        /* [R12-#2] The ONE rule this function now runs: needs_format rides
         * VDOG_SALVAGE_VERDICT_STORAGE_FAULT and NOTHING else. This ending
         * names its own verdict (owed fixation, never a sick card), so the
         * advisory an earlier ending stamped cannot ride it into report.json
         * beside a RECOVERED verdict. DISCLOSED: the consistency half of the
         * rule above - no pose reaches THIS branch on an inherited report. */
        rep->needs_format = 0u;
        return;
    }
    if (rc != VDOG_OK) {
        rep->verdict = VDOG_SALVAGE_VERDICT_STORAGE_FAULT;
        rep->mount_allowed = 0u;
        rep->needs_format = 1u; /* advisory ONLY: the operator decides      */
        /* [R11-#2] A fatal verdict ENDS the pause it followed. The documented
         * same-session resume hands THIS call the very report the paused call
         * filled, and a paused report says first_error == BUDGET with the two
         * pause flags up. Filling only an EMPTY first_error there left ONE
         * report saying two things: the API answered the card's own fault
         * while the report still claimed the pass was merely waiting on a
         * grant - and a caller that reads the report, as §5 tells it to, is
         * told to wait for a pass that is over. Only the pause marker may be
         * replaced: a fault an earlier phase recorded stays on the report. */
        if (rep->first_error == VDOG_OK ||
            rep->first_error == VDOG_ERR_SALVAGE_BUDGET) {
            rep->first_error = rc;
        }
        rep->resumed = 0u;   /* a fault is an ENDING, not a pause [R11-#2]  */
        rep->budget_hit = 0u;
        return;
    }
    /* [R13-1] "The torn tail was healed" is a fact about a truncation that
     * COMMITTED — never a prediction made at classification time.
     * [R14-3]/[R15-4] It is ALSO a fact about THIS PASS and nothing else.
     * pass_healed is set only across the catalog calls THIS pass made (the
     * heal sal_journal_torn_prepay performs, and the bracketed journal
     * writes), and it lives on the session, so it survives the pass's own
     * budget resumes. The catalog instance's bit is sticky and SHARED: a
     * pass that paused while an unrelated caller healed the ledger gets a
     * better card and still reports 0, because it did not repair anything.  */
    if (S->sal != NULL && S->sal->pass_healed != 0u) {
        rep->torn_tail_healed = 1u;
    }
    /* [R13-1] A PASS THAT FINISHED OWES NO ERROR. An earlier call in this
     * same session stopped on the grant and sal_finish_report recorded that
     * pause as first_error (that is what a paused report says). The caller
     * resumed with the same session and the pass COMPLETED, so the pause is
     * answered history, not a fault: reporting VDOG_ERR_SALVAGE_BUDGET as
     * the first error of a pass that returns VDOG_OK and allows the mount
     * contradicts both. Only that marker is cleared — a real fault recorded
     * by any earlier phase stays on the report.                            */
    if (rep->first_error == VDOG_ERR_SALVAGE_BUDGET) {
        rep->first_error = VDOG_OK;
    }
    rep->resumed = 0u;
    rep->budget_hit = 0u;
    rep->mount_allowed = 1u;
    if (S->sal != NULL && S->sal->dry_run != 0u) {
        /* [R4-10] a dry run is DIAGNOSIS ONLY: whatever it simulated —
         * publications, quarantines, a rebuild — nothing is durable, so
         * the mount stays refused.                                        */
        rep->mount_allowed = 0u;
    }
    if (S->sal->need_reconcile != 0u) {
        /* [R2-4] defense in depth: an unretired lying row blocks the
         * mount even if some future path reaches FINISH with need set.    */
        rep->mount_allowed = 0u;
        if (rep->first_error == VDOG_OK) {
            rep->first_error = VDOG_ERR_SALVAGE_JOURNAL;
        }
    }
    if (S->sal->n_defer != 0u || S->sal->defer_failed != 0u) {
        /* [R4-4] a fixation the pass OWES (queued, or lost to overflow)
         * is unfinished business: half-fixed clips must never reach a
         * mounted, downloadable card.                                       */
        rep->mount_allowed = 0u;
        if (rep->first_error == VDOG_OK) {
            rep->first_error = (S->sal->defer_failed != 0u)
                ? VDOG_ERR_SALVAGE_DEFER_FULL /* [R5-4] NOT the archive cap */
                : VDOG_ERR_SALVAGE_JOURNAL;
        }
    }
    if (rep->clips_recovered != 0u || rep->clips_quarantined != 0u ||
        rep->catalog_rebuilt != 0u || rep->tombstones_replayed != 0u ||
        rep->media_truncations != 0u) {
        rep->verdict = VDOG_SALVAGE_VERDICT_RECOVERED;
    } else if (rep->candidates_total != 0u) {
        rep->verdict = VDOG_SALVAGE_VERDICT_UNRECOVERABLE;
    } else {
        rep->verdict = VDOG_SALVAGE_VERDICT_CLEAN;
    }
    /* [R12-#2] And the advisory follows it, the same way it follows the
     * verdict in every branch above. A pass that COMPLETES has just earned
     * the mount: the report that says so may not also carry the "this card
     * is sick, format it" advice an earlier ending of THIS session stamped
     * on it - and this is the one ending that writes the report to
     * recovery/report.json (see the caller below), so left alone that
     * advice became DURABLE news about a card that was just mounted.      */
    rep->needs_format = 0u;
}

static int sal_start(vdog_salvage_t *sal, vdog_sd_t *sd, vdog_catalog_t *cat,
                     const vdog_salvage_cfg_t *cfg,
                     vdog_salvage_report_t *report, uint8_t forced_dry,
                     uint8_t one_shot)
{
    sal_t S;
    sal_wm_t wm;
    uint64_t budget;
    uint8_t need = 0u;
    uint8_t fresh = 0u;
    int rc;
    int prc; /* a release verdict this boot must not lose [R4-F3]          */
    /* [R5-#4] Every verdict this boot received for putting a listing DOWN -
     * my own parked handles, a foreign registration, and the terminal close.
     * Round 5 named the two places these were dropped: startup continued
     * after a failed foreign release, and the finished pass discarded the
     * final close answer before deciding readiness. The FIRST refusal is
     * kept (a later one cannot explain the pass better than the first) and
     * decides the pass's answer whenever the machine itself succeeded:
     * "the tree is quiet enough to mount on" is not this pass's to claim
     * while an enumeration it could not put down is live in the driver.  */
    int open_close = VDOG_OK;

    if (sal == NULL || sd == NULL || cat == NULL || report == NULL ||
        !sal_cfg_ok(cfg) || cfg->verify_hash != 1u) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (vdog_sd_state(sd) != VDOG_SD_READY &&
        vdog_sd_state(sd) != VDOG_SD_QUALIFIED) {
        report->verdict = VDOG_SALVAGE_VERDICT_STORAGE_FAULT;
        report->mount_allowed = 0u;
        report->needs_format = 1u; /* advisory ONLY: the operator decides  */
        report->first_error = VDOG_ERR_SALVAGE_NOT_READY;
        return VDOG_ERR_SALVAGE_NOT_READY;
    }
    if (vdog_sd_state(sd) == VDOG_SD_READY &&
        (forced_dry != 0u || cfg->dry_run != 0u)) {
        /* [R3-4] a dry run NEVER mounts: the pass cannot inspect a READY
         * card without mutating its state, so it answers cleanly instead.  */
        report->verdict = VDOG_SALVAGE_VERDICT_CLEAN;
        report->mount_allowed = 0u;
        report->first_error = VDOG_ERR_SALVAGE_NOT_READY;
        return VDOG_ERR_SALVAGE_NOT_READY;
    }
    if (vdog_sd_state(sd) == VDOG_SD_READY) {
        /* [R2-11] READY was accepted but NEVER served: every fs face the
         * pass uses gates on QUALIFIED, so the pass MOUNTS here and
         * reports the mount's own verdict on failure.                      */
        rc = vdog_sd_mount(sd);
        if (rc == VDOG_OK && (cat->sd == NULL || cat->prefix[0] == '\0')) {
            /* [R3-12] Plan §5.0 calls salvage BEFORE any catalog could
             * init: a freshly zeroed (or failed-init) instance is set up
             * HERE, on the freshly mounted card, from cfg's own root.
             * [R4-11] the PRIMARY error survives: a rejected root, an
             * invalid argument or an I/O fault at seed is reported as the
             * pass failed, never papered over by the mount's OK code. A
             * catalog the seed merely deferred (lazy re-seed at the first
             * reserve) still answers VDOG_OK here and keeps its derived
             * identity — the distinction is whether the instance is
             * USABLE, which the catalog itself signals with VDOG_OK.     */
            const int irc = vdog_catalog_init(cat, sd,
                                              cfg->storage_prefix);
            if (irc != VDOG_OK &&
                !(irc == VDOG_ERR_CAT_SCAN_INCOMPLETE &&
                  cat->sd == sd && cat->prefix[0] != '\0' &&
                  cat->have_order == 0u)) {
                report->verdict = VDOG_SALVAGE_VERDICT_STORAGE_FAULT;
                report->mount_allowed = 0u;
                report->first_error = irc;
                return irc;
            }
            /* [R5-8] VDOG_ERR_CAT_SCAN_INCOMPLETE with a BOUND catalog and
             * no reservation claim is the seed's own DEFERRAL (lazy
             * re-seed above the scan limit, vdog_catalog.c: the binding
             * stands and have_order==0): salvage's broader scan owns the
             * reseed from here. Rejected roots, invalid arguments and
             * genuine I/O faults still fail fast above with the primary
             * error preserved [R4-11].                                     */
        }
        if (rc != VDOG_OK) {
            report->verdict = VDOG_SALVAGE_VERDICT_STORAGE_FAULT;
            report->mount_allowed = 0u;
            report->needs_format = 1u; /* advisory ONLY: the operator decides */
            report->first_error = rc;
            return rc;
        }
    }
    if (sal->started != 0u) {
        /* a resume MUST be the same pass on the same card [R1-5]           */
        if (sal->sd != sd || sal->cat != cat ||
            sal->rep != (const vdog_salvage_report_t *)report ||
            sal->prefix != cfg->storage_prefix ||
            sal->dry_run != (uint8_t)(forced_dry != 0u || cfg->dry_run != 0u)) {
            return VDOG_ERR_INVALID_ARG;
        }
    } else {
        sal->sd = sd;
        sal->cat = cat;
        sal->rep = report;
        sal->prefix = cfg->storage_prefix;
        sal->dry_run = (uint8_t)(forced_dry != 0u || cfg->dry_run != 0u);
        sal->phase = SAL_PH_TOMBSTONES;
        sal->cursor = 0u;
        sal->have_key = 0u;  /* [R2-4] fresh pass, fresh scan positions     */
        sal->tomb_have = 0u; /* [R2-6]                                       */
        sal->n_defer = 0u;   /* [R3-5] no fixations owed yet                */
        sal->defer_failed = 0u; /* [R4-4] fresh queue, fresh ledger     */
        sal->swap_done = 0u;    /* [R5-2] no committed swap yet            */
        sal->journal_state = 0u; /* [R5-2] unknown until THIS pass probes   */
        sal->resume_phase = SAL_PH_TOMBSTONES; /* [R14-1] nothing is
                                                * interrupted yet           */
        sal->pass_healed = 0u;   /* [R14-3]/[R15-4] this pass has healed
                                  * nothing, and only its own calls may say
                                  * otherwise                                */
        sal->rebuilt_ever = 0u;  /* [R5-2] fresh pass, fresh ledger         */
        sal->defer_cursor = 0u; /* [R5-2] the drain starts at the head     */
        sal->vf_active = 0u; /* [R3-2] no verifier progress to resume        */
        sal->vf_inframe = 0u;
        sal->sel_have = 0u;    /* [R7-2] fresh boot starts selection at 0    */
        sal->sel_skip = 0u;
        sal->sel_k = 0u;
        sal->sel_i = 0u;
        sal->sweep_ei = 0u;    /* [R7-5] sweeps restart at entry 0 fresh    */
        sal->sweep_rk_valid = 0u;
        sal->census_valid = 0u; /* [R7-7] a fresh boot starts the census over  */
    sal->census_n = 0u;
    sal->census_overflow = 0u;
    sal->rb_active = 0u; /* [R6-2] a FRESH boot never continues a .tmp   */
        sal->rb_order = 0ull;
        sal->rb_id[0] = '\0';
        sal->rb_haveman = 0u;
        sal->rb_maxman = 0ull;
        sal->rb_pend_have = 0u; /* [R15-2] a fresh boot selects from 0 and
                                 * owes every row, so nothing is in flight  */
        sal->rb_pend_order = 0ull;
        sal->rb_pend_id[0] = '\0';
        sal->rb_rows_done = 0u; /* [R16-1] a fresh boot's replacement owes
                                 * every row AND every intent it must read */
        sal->rb_tomb_state = 0u;
        sal->rb_tomb_have = 0u;
        sal->rb_tomb_order = 0ull;
        sal->rb_tomb_key[0] = '\0';
        prc = sal_park_release(sal); /* [R9-4] close MY parked handles too:
                                      * the flags below are cleared, so nothing
                                      * else on this instance could ever reach
                                      * them. [R4-F3] When the card refuses one,
                                      * the flag STAYS: the listing is live, the
                                      * registration is an orphan, and over-
                                      * claiming a handle this instance still
                                      * owes is the only honest direction.   */
        /* [R9-#2] The release no longer tells me anything (it may not write
         * through a session pointer), so I ask the registry for myself: a
         * cursor the card no longer stands behind is cleared by MY hand, and
         * one it still honours at my token survives to resume.            */
        sal_park_self_check(sal, sd, SAL_PARK_PG);
        sal_park_self_check(sal, sd, SAL_PARK_RP);
        if (prc != VDOG_OK) {
            /* [R5-#4] Remembered, not swallowed: open_close carries the
             * verdict to the decision below, where the pass either gets a
             * quiet tree or does not run at all.                            */
            open_close = prc;
        } else {
            sal->pg_open = 0u; /* [R6-7] a stale dir handle is never trusted */
        }
        sal->pg_past = 0u;    /* [R8-3] parked position state is fresh too   */
        sal->pg_mode = 0u;
        sal->pg_inpage = 0u;  /* [R9-1] no partial-page park across a boot   */
        sal->pg_kept = 0u;
        sal->rb_tomb_pg_ok = 0u; /* [R17-2] nor the fold's cached page   */
        sal->rb_tomb_pg_n = 0u;
        sal->rb_tomb_pg_total = 0u;
        sal->rb_tomb_pg_i = 0u;
        sal->rb_tomb_pg_rk_ok = 0u;
        sal->rb_tomb_pg_rk[0] = '\0';
        sal->sel_pg_ok = 0u;  /* [R9-2] no cached selection page either      */
        sal->sw_pg_valid = 0u;
        sal->sw_pg_n = 0u;
        sal->sw_pg_total = 0u;
        if (prc == VDOG_OK) {
            sal->rp_open = 0u; /* [R8-3] no stale selection listing either  */
        }
        sal->probe_done = 0u; /* [R8-1] a fresh boot probes from scratch     */
        sal->jp_fold = 0u;
        sal->jp_suspect = 0u;
        sal->jp_health = 0u;
        sal->jp_damaged = 0u;
        sal->jp_torn = 0u;
        sal->jp_res_i = 0u;
        sal->jp_arch_i = 0u;
        sal->journal_bytes_saved = 0ull; /* [R8-7] re-statted by the probe   */
        sal->jsize_valid = 0u; /* [R9-6] nothing is cached on a fresh boot   */
        sal->rb_rotated = 0u;  /* [R8-8] a fresh rebuild rotates exactly once*/
        sal->rb_chain_i = 8u;
        sal->rb_parked = 0u; /* [R11-1] a fresh session parks AND shifts   */
        sal->rb_fold_stage = 0u; /* [R12-2] a fresh boot pays its own folds */
        sal->rb_fold_have = 0u;
        sal->jprobe_left = SAL_JROW_PROBE_MAX; /* [R6-7] fresh probe budget  */
        sal->reconcile_left = SAL_RECONCILE_MAX;
        /* [R6-#5] NOT here. This line used to publish ownership of the
         * session the moment the fresh block ran, BEFORE either release had
         * answered - so the startup the card refused (the inherited orphan
         * this block exists to settle) left `started` at 1 and the retry took
         * the resume branch, which skips the whole fresh block: the release
         * that had failed was never asked again, pg_open/rp_open stayed set,
         * and the pass ran against a card that still held the enumeration
         * whose directory every later remove sits under. [R7-1]'s own promise
         * - "a startup that stopped early must stay retryable" - is now true
         * of the claim itself, not just of the report.                     */
        fresh = 1u;
        memset(report, 0, sizeof(*report));
    }
    /* [R8-4] the shared scan buffers (g_jrow/g_sel/g_ents) carry a stamp
     * of the session whose data sits inside them. If it is not OURS,
     * NOTHING derived from them may be trusted: every paused cache that
     * lives inside them restarts honestly — the census re-walks, the
     * selection and the sweeps re-scan from position zero, and the
     * parked listings retire together with the buffer contents they
     * referenced. A single owning pass is never disturbed (the stamp is
     * self throughout, so equal-grant convergence is untouched); only a
     * foreign interleaving pays the honest re-walk. Dry-run sessions
     * stamp and are stamped the same way.                                 */
    if (g_sal_data != sal) {
        /* [R9-4] release EVERY parked real handle through the registry —
         * including one whose owning session's storage is already gone
         * (a dead owner could never be reached through its flags, and the
         * reviewer pinned exactly that: a foreign live handle blocking
         * this session's repairs).
         *
         * [R7-#4] AND THE RELEASE IS ASKED FIRST. Round 6 published THIS
         * pass as the buffer owner on the line that used to stand here, and
         * asked the card afterwards - which was right for the fresh pass (its
         * `started` flag stayed 0, so the retry re-entered the whole fresh
         * block) and wrong for the one that was already running. The shape
         * the finding names: A pauses, B starts and parks a listing, A comes
         * back and this handover is REFUSED - but A had already stamped
         * itself owner, so A's next retry found `g_sal_data == sal`, skipped
         * BOTH release paths and ran a pass against a card still holding B's
         * enumeration, under which every remove, disposal and rotation the
         * ancestor rule guards is refused. Ownership is now the reward for a
         * clean handover: nothing is stamped, no cache is dropped and no flag
         * is cleared until the card has put every foreign listing down, so a
         * refused handover is still a handover somebody else owns and the
         * retry walks into this same call again [R6-#5]'s promise, this time
         * of the buffers and not only of `started`.                          */
        prc = sal_park_release(NULL);
        /* [R9-#2] NO self-check here on purpose: [R7-#4] pins that a REFUSED
         * handover drops no cache and clears no flag, so the retry walks
         * back into this call owing what it still owes. The validation that
         * matters runs where the harm was - at the resume heads
         * (sal_page_at, sal_page) and at sal_park_reserve() - so a cursor
         * foreign hands closed can never be resumed, and the pass that
         * parked it settles the orphan itself.                             */
        if (prc == VDOG_OK) { /* [R4-F3] a listing the card kept is not gone */
            g_sal_data = sal;
            sal->census_valid = 0u;
            sal->census_n = 0u;
            sal->sel_have = 0u;
            sal->sel_skip = 0u;
            sal->sel_k = 0u;
            sal->sel_i = 0u;
            sal->rb_tomb_pg_ok = 0u; /* [R17-2] and so did the fold's page  */
            sal->rb_tomb_pg_n = 0u;
            sal->rb_tomb_pg_total = 0u;
            sal->rb_tomb_pg_i = 0u;
            sal->rb_tomb_pg_rk_ok = 0u;
            sal->rb_tomb_pg_rk[0] = '\0';
            sal->sel_pg_ok = 0u;   /* [R9-2] the cached page held THEIR rows */
            sal->sel_pg_n = 0u;
            sal->sel_pg_total = 0u;
            sal->sw_pg_valid = 0u; /* [R9-2] and so did the cached sweep page */
            sal->sw_pg_n = 0u;
            sal->sw_pg_total = 0u;
            sal->sweep_ei = 0u;
            sal->sweep_rk_valid = 0u;
            sal->pg_inpage = 0u;
            sal->pg_kept = 0u;
            sal->pg_open = 0u;
            sal->rp_open = 0u;
        } else if (open_close == VDOG_OK) {
            /* [R5-#4] A FOREIGN listing the card would not take down is this
             * pass's problem too: whoever owns the registration, the
             * enumeration is live in the driver, and the live-ancestor guard
             * refuses every quarantine remove, disposal and rotation under
             * that directory - so a pass started now could only fail to
             * converge while claiming it tried. The verdict is carried to the
             * refusal below instead, and THIS pass claims nothing: the
             * buffers still belong to the session whose listing is open, and
             * my parked state survives so the retry can settle it [R7-#4].  */
            open_close = prc;
        }
    }
    budget = (cfg->budget_bytes != 0ull) ? cfg->budget_bytes
              : (uint64_t)(VDOG_SEG_PAYLOAD_MAX + VDOG_SEG_INDEX_MAX);
    report->budget_bytes = budget;
    memset(&S, 0, sizeof(S));
    memset(&wm, 0, sizeof(wm));
    S.sd = sd;
    S.cat = cat;
    S.cfg = cfg;
    S.rep = report;
    S.sal = sal;
    S.dry_run = sal->dry_run;
    S.budget_left = budget;
    S.journal_bytes = sal->journal_bytes_saved; /* [R8-7] a RESUMED pass
                                                 * charges real journal
                                                 * bytes, not a zeroed     *
                                                 * per-call report field   */
    S.jsize_valid = sal->jsize_valid; /* [R9-6] trustworthy only until the
                                       * next mutation clears it           */
    wm.max_order = sal->watermark;
    wm.have = sal->have_order;
    /* [R7-6] NO orphan .tmp discard here: the checked journal probe below
     * is what sees a crashed rebuild's .tmp, sets the rebuild obligation
     * and discards it (never during a dry run [R3-4]). Deleting it before
     * the probe ran let a parseable live journal + orphan .tmp bypass the
     * rebuild Plan §5.5 mandates. The instance rebuild cursor is reset at
     * fresh boot in the init block above, which mutates nothing.          */
    if (open_close != VDOG_OK) {
        /* [R5-#4] A listing that would not come down at startup is not a
         * detail to run a pass around: every quarantine remove, disposal and
         * journal rotation this pass could attempt sits under that very
         * directory, and the live-ancestor rule refuses them all. The pass
         * reports the card's answer verbatim and the mount stays refused;
         * the instance's own claim and the registry registration SURVIVED
         * (that is what sal_park_release does on a refusal), so asking again
         * is an instruction with an effect.                                */
        sal_finish_report(&S, report, open_close);
        return open_close; /* [R6-#5] started STAYS 0: the next call is the
                            * same fresh startup and re-asks the card about
                            * the orphan, so the retry is an instruction with
                            * an effect rather than a resume that forgets it  */
    }
    /* [R6-#5] Ownership is published only now, with the tree quiet and both
     * releases answered: from here the instance owns a pass that has begun,
     * which is the only state the resume branch is allowed to resume.      */
    sal->started = 1u;
    if (fresh != 0u || sal->probe_done == 0u) {
        /* [R8-1]/[R7-6] the probe is NOT a fresh-only phase: until it has
         * run COMPLETE, EVERY resume re-enters it (phases already paid are
         * skipped by their instance flags, so nothing is re-spent). A
         * small first grant that stopped the probe mid-way can no longer
         * let the pass skip the damage check, the residue inspection or
         * the archive watermark scan. The folded claims, the persisted
         * journal size and the rebuild obligation ALL survive the budget
         * exit. The probe (not a silent up-front delete) is what sees and
         * discards the orphan .tmp Plan §5.5 keeps mandatory.             */
        rc = sal_journal_probe(&S, &wm, &need);
        sal->watermark = wm.max_order; /* probe claims survive a stop     */
        sal->have_order = wm.have;
        if (need != 0u) {
            sal->need_reconcile = 1u;  /* obligation persisted on BUDGET  */
        }
        sal->journal_bytes_saved = S.journal_bytes; /* [R8-7]              */
        if (rc != VDOG_OK) {
            if (rc != VDOG_ERR_SALVAGE_BUDGET || one_shot != 0u) {
                sal_page_close(&S); /* [R8-3] terminal (or one-shot): no
                                     * parked handle may outlive the call  */
            }
            sal_finish_report(&S, report, rc);
            return rc;
        }
        sal->probe_done = 1u;
    }
    sal->busy = 1u;
    rc = sal_machine(&S, &wm);
    sal->busy = 0u;
    sal->watermark = wm.max_order;
    sal->have_order = wm.have;
    sal->journal_bytes_saved = S.journal_bytes; /* [R9-6] the measured size */
    sal->jsize_valid = S.jsize_valid;           /* and its trust survive    */
    if (rc != VDOG_ERR_SALVAGE_BUDGET || one_shot != 0u) {
        /* [R6-7]/[R8-3] a FINISHED (or one-shot) pass retires every parked
         * dir handle; a budget pause PARKS them so the next equal grant
         * resumes the driver's real position instead of re-listing from
         * entry zero — the livelock the reviewer pinned.                  */
        const int crc = sal_page_close(&S);

        /* [R5-#4] The answer is kept, not discarded. sal_page_close() keeps
         * the handle AND its park cell on a refusal, so the listing is still
         * askable - but a pass that says "done" while one is open is claiming
         * a quiet tree it never got.                                       */
        if (crc != VDOG_OK && open_close == VDOG_OK) {
            open_close = crc;
        }
    }
    if (rc == VDOG_OK && sal->defer_failed == 0u && sal->dry_run == 0u &&
        cat->next_order == 0ull) {
        /* [R6-8]/[R7-8] the pass SAW THE WHOLE LEDGER (rc OK with no
         * deferred fixation means every sweep ran to EOF): hand the full
         * scanned watermark to a catalog that has NOT claimed a next
         * order yet — INCLUDING the claim-free card, which gets order 0
         * so its very first vdog_catalog_reserve_order() lands at once
         * instead of re-running the capped seed scan (which could only
         * refuse with SCAN_INCOMPLETE again) [R5-8 follow-up].            */
        cat->have_order = 1u;
        cat->next_order = (sal->have_order != 0u) ? sal->watermark + 1ull
                                                  : 0ull;
    } else if (rc == VDOG_OK && sal->defer_failed == 0u &&
               sal->dry_run == 0u) {
        /* [R17-3] The cursor was ALREADY seeded — by the swap this boot
         * landed. Sweeps that ran after that swap may have harvested,
         * recovered and published a HIGHER order into the ledger the
         * card is now running on, and mount is about to be allowed on
         * this catalog: hand it the watermark the pass actually
         * verified, so its next vdog_catalog_reserve_order() cannot
         * reissue an order this boot already burned.                   */
        sal_advance_cursor(cat, sal->watermark, sal->have_order);
    }
    if (rc == VDOG_OK && sal->defer_failed != 0u) {
        /* [R5-4] a pass that OWES a fixation it could not queue has NOT
         * completed: the caller sees the distinct debt code with the
         * mount refused — never VDOG_OK, never the quarantine cap.        */
        rc = VDOG_ERR_SALVAGE_DEFER_FULL;
    }
    if (rc == VDOG_OK && open_close != VDOG_OK) {
        /* [R5-#4] The machine succeeded; the card never gave this pass a
         * quiet tree. The close's own verdict travels back verbatim, and
         * sal_finish_report() turns it into the storage fault with the mount
         * refused. A pass that already failed for its own reason keeps that
         * primary verdict - the first refusal above is the explanation.    */
        rc = open_close;
    }
    sal_finish_report(&S, report, rc);
    if (rc == VDOG_OK && sal->dry_run == 0u &&
        report->verdict != VDOG_SALVAGE_VERDICT_CLEAN) {
        /* [R2-14] a CLEAN boot did NOTHING, so it reports NOTHING: a
         * healthy card never sees recovery/report.json appear, making the
         * zero-mutation contract observable from the card itself.          */
        (void)vdog_salvage_report_write(sd, cat, report);
    }
    return rc;
}

void vdog_salvage_init(vdog_salvage_t *sal)
{
    if (sal != NULL) {
        if (g_sal_data == sal) {
            /* [R8-4] this session's stamped data is being abandoned: drop
             * the stamp so the next session invalidates honestly.         */
            g_sal_data = NULL;
        }
        /* [R9-4]/[R12-1] abandonment has an explicit cleanup path, and it
         * belongs to the session being abandoned and to NOBODY ELSE. A
         * parked REAL dir handle is that session's checkpoint: closing it
         * here also cleared its buffered page and its driver position, so
         * initialising an unrelated session (a dry run, a second pass, a
         * test harness) silently destroyed work a LIVE pass had paid for.
         * Releasing EVERY owner stays where it belongs — in sal_start(),
         * where a boot takes the shared scan buffers and may go on to
         * MUTATE the card, and a surviving foreign ancestor handle would
         * then refuse those repairs [R9-4]. Init writes nothing, so it
         * closes nothing but its own.                                     */
        (void)sal_park_release(sal); /* [R4-F3] init's contract is its own
                                      * handles; a refusal keeps the cell as
                                      * an orphan for the next boot's
                                      * release-ALL                           */
        memset(sal, 0, sizeof(*sal));
    }
}

int vdog_salvage_boot(vdog_salvage_t *sal, vdog_sd_t *sd, vdog_catalog_t *cat,
                      const vdog_salvage_cfg_t *cfg,
                      vdog_salvage_report_t *report)
{
    return sal_start(sal, sd, cat, cfg, report, 0u, 0u);
}

int vdog_salvage_mount(vdog_sd_t *sd, vdog_catalog_t *cat,
                       const vdog_salvage_cfg_t *cfg,
                       vdog_salvage_report_t *report)
{
    vdog_salvage_t sal;
    int rc;
    int prc; /* the release this door promised to complete [R4-F3]         */

    vdog_salvage_init(&sal);
    /* [R8-4]/[R9-4] one-shot: its session dies with the call, so it must
     * never stay owner and must leave NO parked handle behind: release on
     * EVERY return path, exactly as the release comment promised.         */
    rc = sal_start(&sal, sd, cat, cfg, report, 0u, 1u);
    if (g_sal_data == &sal) {
        g_sal_data = NULL;
    }
    /* [R4-F3] This door promised to leave NO parked handle behind, so the
     * promise is part of its verdict: a session that dies with the call and
     * cannot put its listing down may not report the pass's success. The
     * registration survives as an orphan and the next boot's release-ALL asks
     * again - which is the only way the card's ledger ever comes back to
     * zero.                                                                */
    prc = sal_park_release(&sal);
    if (rc == VDOG_OK) {
        rc = prc;
    }
    return rc;
}

int vdog_salvage_dry_run(vdog_sd_t *sd, vdog_catalog_t *cat,
                         const vdog_salvage_cfg_t *cfg,
                         vdog_salvage_report_t *report)
{
    vdog_salvage_t sal;
    int rc;
    int prc; /* the release this door promised to complete [R4-F3]         */

    vdog_salvage_init(&sal);
    rc = sal_start(&sal, sd, cat, cfg, report, 1u, 1u);
    if (g_sal_data == &sal) { /* [R9-4] same release discipline */
        g_sal_data = NULL;
    }
    prc = sal_park_release(&sal); /* [R4-F3] the same promise, kept          */
    if (rc == VDOG_OK) {
        rc = prc;
    }
    return rc;
}

void vdog_salvage_cfg_default(vdog_salvage_cfg_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->verify_hash = 1u; /* mandatory [Q5]; 0 refuses                      */
}

static int sal_cfg_ok(const vdog_salvage_cfg_t *cfg)
{
    size_t pl;

    if (cfg == NULL || cfg->storage_prefix == NULL ||
        cfg->verify_hash != 1u ||
        cfg->max_candidates > VDOG_SALVAGE_CANDIDATE_MAX) {
        return 0;
    }
    pl = strlen(cfg->storage_prefix);
    if (pl == 0u || cfg->storage_prefix[pl - 1u] != '/' ||
        pl > (size_t)VDOG_SD_PATH_MAX - 32u) {
        return 0; /* every derived path must fit the frozen budget            */
    }
    return 1;
}

/* The device-local diagnostic record: canonical compact JSON at
 * <root>recovery/report.json, written tmp+sync+rename. It is NOT a media
 * artifact and NOT part of any frozen contract. */
int vdog_salvage_report_write(vdog_sd_t *sd, const vdog_catalog_t *cat,
                              const vdog_salvage_report_t *report)
{
    char dir[VDOG_SD_PATH_MAX];
    char path[VDOG_SD_PATH_MAX];
    char tmp[VDOG_SD_PATH_MAX];
    sal_t shim;
    sal_w_t w;
    uint32_t i;
    int rc;

    if (sd == NULL || cat == NULL || report == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (report->n_candidates > VDOG_SALVAGE_CANDIDATE_MAX) {
        return VDOG_ERR_INVALID_ARG; /* candidate[] has no room past the cap */
    }
    if (vdog_catalog_rel_path(cat, VDOG_SALVAGE_DIR_REL, dir,
                              sizeof(dir)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = sal_mkdir_ok(sd, dir);
    if (rc != VDOG_OK) {
        return rc;
    }
    /* Bounds-checked join: the old manual copy only reserved the slash, so
     * a recovery dir of 84..91 chars overflowed path[] by 1..8 bytes when
     * "report.json" was appended. */
    rc = sal_join(path, sizeof(path), dir, VDOG_SALVAGE_REPORT_NAME);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_concat(tmp, sizeof(tmp), path, ".tmp");
    if (rc != VDOG_OK) {
        return rc; /* tmp and final are NEVER the same path [B2-3]          */
    }
    memset(&shim, 0, sizeof(shim));
    shim.sd = sd;
    rc = sw_open(&w, &shim, tmp);
    if (rc != VDOG_OK) {
        return rc;
    }
    sw_str(&w, "{\"v\":1,\"verdict\":");
    sw_u64(&w, (uint64_t)report->verdict);
    sw_str(&w, ",\"first_error\":");
    sw_i64(&w, (int64_t)report->first_error);
    sw_str(&w, ",\"mount_allowed\":");
    sw_u64(&w, report->mount_allowed);
    sw_str(&w, ",\"needs_format\":");
    sw_u64(&w, report->needs_format);
    sw_str(&w, ",\"catalog_rebuilt\":");
    sw_u64(&w, report->catalog_rebuilt);
    sw_str(&w, ",\"journal_exists\":");
    sw_u64(&w, report->journal_exists);
    sw_str(&w, ",\"journal_damaged\":");
    sw_u64(&w, report->journal_damaged);
    sw_str(&w, ",\"torn_tail_healed\":");
    sw_u64(&w, report->torn_tail_healed);
    sw_str(&w, ",\"resumed\":");
    sw_u64(&w, report->resumed);
    sw_str(&w, ",\"dirs_scanned\":");
    sw_u64(&w, report->dirs_scanned);
    sw_str(&w, ",\"dirs_seen\":");
    sw_u64(&w, report->dirs_seen);
    sw_str(&w, ",\"junk_dirs\":");
    sw_u64(&w, report->junk_dirs);
    sw_str(&w, ",\"clips_published\":");
    sw_u64(&w, report->clips_published);
    sw_str(&w, ",\"candidates_total\":");
    sw_u64(&w, report->candidates_total);
    sw_str(&w, ",\"clips_recovered\":");
    sw_u64(&w, report->clips_recovered);
    sw_str(&w, ",\"clips_quarantined\":");
    sw_u64(&w, report->clips_quarantined);
    sw_str(&w, ",\"tombstones_replayed\":");
    sw_u64(&w, report->tombstones_replayed);
    sw_str(&w, ",\"tombstones_bad\":");
    sw_u64(&w, report->tombstones_bad);
    sw_str(&w, ",\"quarantine_full\":");
    sw_u64(&w, report->quarantine_full);
    sw_str(&w, ",\"media_truncations\":");
    sw_u64(&w, report->media_truncations);
    sw_str(&w, ",\"journal_archived\":");
    sw_u64(&w, report->journal_archived);
    sw_str(&w, ",\"bytes_scanned\":");
    sw_u64(&w, report->bytes_scanned);
    sw_str(&w, ",\"budget_bytes\":");
    sw_u64(&w, report->budget_bytes);
    sw_str(&w, ",\"budget_hit\":");
    sw_u64(&w, report->budget_hit);
    sw_str(&w, ",\"candidates\":[");
    for (i = 0u; i < report->n_candidates; ++i) {
        const vdog_salvage_candidate_t *c = &report->candidate[i];

        if (i != 0u) {
            sw_str(&w, ",");
        }
        sw_str(&w, "{\"clip_id\":\"");
        sw_str(&w, c->clip_id);
        sw_str(&w, "\",\"has_active\":");
        sw_u64(&w, c->has_active);
        sw_str(&w, ",\"active_ok\":");
        sw_u64(&w, c->active_ok);
        sw_str(&w, ",\"has_manifest\":");
        sw_u64(&w, c->has_manifest);
        sw_str(&w, ",\"manifest_ok\":");
        sw_u64(&w, c->manifest_ok);
        sw_str(&w, ",\"has_parts\":");
        sw_u64(&w, c->has_parts);
        sw_str(&w, ",\"has_finals\":");
        sw_u64(&w, c->has_finals);
        sw_str(&w, ",\"media_ok\":");
        sw_u64(&w, c->media_ok);
        sw_str(&w, ",\"media_proof\":");
        sw_u64(&w, c->media_proof);
        sw_str(&w, ",\"capture_order\":");
        sw_u64(&w, c->capture_order);
        sw_str(&w, ",\"scanned_bytes\":");
        sw_u64(&w, c->scanned_bytes);
        sw_str(&w, ",\"payload_bytes\":");
        sw_u64(&w, c->payload_bytes);
        sw_str(&w, ",\"index_bytes\":");
        sw_u64(&w, c->index_bytes);
        sw_str(&w, ",\"frame_count\":");
        sw_u64(&w, c->frame_count);
        sw_str(&w, ",\"published\":");
        sw_u64(&w, c->published);
        sw_str(&w, ",\"preserved\":");
        sw_u64(&w, c->preserved);
        sw_str(&w, ",\"quarantined\":");
        sw_u64(&w, c->quarantined);
        sw_str(&w, ",\"truncated\":");
        sw_u64(&w, c->truncated);
        sw_str(&w, ",\"disposed\":");
        sw_u64(&w, c->disposed);
        sw_str(&w, ",\"reason\":\"");
        sw_str(&w, c->reason);
        sw_str(&w, "\",\"first_error\":");
        sw_i64(&w, (int64_t)c->first_error);
        sw_str(&w, "}");
    }
    sw_str(&w, "]}\n");
    rc = sw_finish(&w);
    if (rc != VDOG_OK) {
        (void)sal_remove_ok(sd, tmp);
        return rc;
    }
    rc = sal_remove_ok(sd, path);
    if (rc != VDOG_OK) {
        return rc;
    }
    return vdog_sd_rename(sd, tmp, path);
}

/* ---- the one exported tombstone writer (§6.2) [M4] ----------------------
 * 1.8's pruner must write a deletion intent it did not invent: the boot
 * replay at sal_tomb_owns()/sal_tombstoned() judges these bytes, so a second
 * implementation of the grammar in the pruner could drift into an intent the
 * replay silently ignores. This is that single implementation, reached from
 * outside the boot pass.
 *
 * It is a thin face over sal_tombstone_write(): the tmp+flush+sync+close+
 * rename durability, the canonical field order and the CRC over the bytes
 * before the CRC field all stay exactly where 1.7 froze them. Everything that
 * decides WHAT may be recorded - which clip, which reason - is validated here,
 * before a single driver call. */
int vdog_salvage_write_tombstone(vdog_sd_t *sd, const vdog_catalog_t *cat,
                                 const char *clip_id, const char *reason,
                                 const char *detail, const uint64_t *order)
{
    sal_t S;
    size_t i;

    if (sd == NULL || cat == NULL || reason == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (vdog_catalog_id_ok(clip_id) != 1) {
        return VDOG_ERR_INVALID_ARG;   /* a name the replay could never bind */
    }
    /* Only the two words the boot reader understands. A third reason would be
     * written, read back and IGNORED: a silent no-op is the worst failure this
     * module can ship, so an unknown reason is refused here rather than
     * discovered by a replay that never saw it [M4].                         */
    if (strcmp(reason, VDOG_SALVAGE_R_PRUNED) != 0 &&
        strcmp(reason, VDOG_SALVAGE_R_QUARANTINED) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (detail != NULL) {
        /* Rendered inside a JSON string by the writer below with no
         * escaping, so an escape or a control byte here would put bytes
         * in the file that no reader of this grammar can reproduce.         */
        for (i = 0u; detail[i] != '\0'; ++i) {
            const unsigned char c = (unsigned char)detail[i];

            if (c < 0x20u || c == 0x7Fu || c == '"' || c == '\\') {
                return VDOG_ERR_INVALID_ARG;
            }
            if (i + 1u >= VDOG_SALVAGE_REASON_CHARS) {
                return VDOG_ERR_INVALID_ARG;
            }
        }
    }
    if (order != NULL && *order > VDOG_SEG_UINT53_MAX) {
        return VDOG_ERR_INVALID_ARG;   /* not expressible in the frozen JSON */
    }
    /* A pruner-owned (not boot-owned) instance: no session, so every parked
     * listing, cached page and cursor this pass owns is simply absent - which
     * is what sal_page_close()/sal_mutate_close() already tolerate. Nothing
     * here can invalidate a sweep cursor that does not exist, and nothing here
     * may pretend to advance one that does.                                  */
    memset(&S, 0, sizeof(S));
    S.sd = sd;
    /* The pass holds a non-const catalog because its own rebuild writes to
     * it. This face only ever DERIVES paths from it (sal_root_rel asks
     * vdog_catalog_rel_path, which takes const), so the caller's const is
     * honoured by every line that runs below; the cast says exactly that.  */
    S.cat = (vdog_catalog_t *)cat;
    S.sal = NULL;
    return sal_tombstone_write(&S, clip_id, reason, detail, order);
}
