/*
 * vdog_prune_old.c - Stage 1.8B (docs/plans/1.8b-assignment.md): the HEALTHY
 * catalog journal rotation, and the metadata-only settle that finishes an
 * interrupted one.
 *
 * WHAT THIS UNIT IS. catalog.jsonl only ever grows: every eviction Stage 1.8A
 * completes leaves a trusted clip row behind whose clip no longer exists, and
 * every reservation burns a line. This unit rewrites the journal in its own
 * append order - streaming it through the catalog's ONE canonical reader,
 * re-rendering each KEPT row through the catalog's own canonical builders
 * (never a byte copy), and swapping the result in with the two renames
 * vdog_sd_rename() actually permits (D-4: a rename onto an existing name is
 * refused with EXISTS, so the journal must be moved aside FIRST). It is a
 * READER of the journal and of each kept clip's manifest; it repairs NOTHING:
 * one damaged line refuses the whole act, because judging damage is Stage
 * 1.7's salvage job and nothing else (D-8).
 *
 * THE TWO ENTRY POINTS, and why neither is reachable except through a door.
 * vdog_prune_old_run() is the rotation act (S0..S10, §4.6) and
 * vdog_prune_old_settle() is the four-tuple reconciler (§5.2). Both are
 * package-private (vdog_pruner_internal.h, never library.json's "headers") and
 * both assume the caller holds the pruner's section: the latch is what makes
 * pru_read_volume() an observation rather than a race, and what makes the
 * S4..S9 block indivisible (Q8). vdog_pruner.c owns the latch and the door
 * faces (§4.9); this file never calls pru_enter()/pru_leave() itself.
 *
 * OWNERSHIP. A leftover catalog.jsonl.old and its intent record are 1.7's
 * residue as much as ours: sal_journal_probe() watches that name and a
 * leftover therefore costs the next boot a rebuild. So the intent record is
 * the OWNERSHIP TOKEN for anything removed from that pair - no record that
 * verifies against the bytes licenses no deletion, ever (§5.3). A scratch
 * removal needs a different witness (a standing journal, Q-v2 ruling 2), and
 * a rename is never credited: only an unlink that actually freed clusters is
 * (§5.4). Every byte figure a caller reads is the card's own answer.
 *
 * PORTABILITY AND SIZE. Pure C99 over the vdog_sd / vdog_catalog seams. No
 * platform header, no card enumeration outside the vdog_sd vtable, no clock,
 * no thread, no timer. File-scope .bss: 0 B (§8) - every piece of resume state
 * is instance state in vdog_pruner_t, and every buffer is on the caller's
 * stack inside the <= 2,048 B frame §8 pins by arithmetic (T-R1).
 */

#include <stdarg.h> /* va_list, for the intent record's one render            */
#include <stdio.h> /* snprintf only: the intent record's one-line render      */
#include <string.h>

#include "vdog_prune_old.h"
#include "vdog_pruner_internal.h"
#include "vdog_catalog.h"
#include "vdog_hash.h"
#include "vdog_sd.h"

/* The four artifact names, spelled ONCE, from the published header. Every
 * comparison against them is strcmp on a whole path: a substring ruler also
 * matches catalog.jsonl.swap.tmp, catalog.damaged-3.jsonl and every other name
 * that merely CONTAINS catalog.jsonl (1.7's measured lesson). */
#define PO_JOURNAL VDOG_PRUNE_OLD_JOURNAL_NAME /* "catalog.jsonl"         */
#define PO_OLD     VDOG_PRUNE_OLD_SWAP_NAME    /* "catalog.jsonl.old"     */
#define PO_SCRATCH VDOG_PRUNE_OLD_SCRATCH_NAME /* "catalog.jsonl.swap.tmp"*/
#define PO_INTENT  VDOG_PRUNE_OLD_INTENT_NAME  /* "catalog.jsonl.old.intent" */

/* The intent record's version. An unknown version means the record is not
 * ours, which is the same answer as no record at all: no license (§5.3). */
#define PO_INTENT_VERSION 1u

/* The record's own CRC field, in the 1.8A convention: the CRC is taken over
 * every byte BEFORE this prefix, so a reader can locate the field, recompute
 * over the bytes it covers, and compare the hex the record states. */
#define PO_CRC_KEY ",\"crc32\":\""
#define PO_CRC_KEY_LEN ((uint32_t)sizeof(PO_CRC_KEY) - 1u)

/* The member that follows the identity, spelled ONCE so its length can never
 * be a hand-counted literal: the reader compares exactly the bytes the writer
 * rendered, and an off-by-one here would silently refuse every honest record
 * while still refusing every dishonest one (which is how such a bug survives
 * a suite that only checks refusals). */
#define PO_ORDER_KEY ",\"last_capture_order\":"
#define PO_ORDER_KEY_LEN ((uint32_t)sizeof(PO_ORDER_KEY) - 1u)

/* One render buffer's worth of headroom over the record's own ceiling, so a
 * render that would exceed Q2's 256 B is DETECTED rather than truncated. */
#define PO_RENDER_MAX (VDOG_PRUNE_OLD_INTENT_MAX + 1u)

/* ------------------------------------------------------------------ helpers */

/* <root><name> through the catalog's ONE path derivation. Nothing here ever
 * hand-builds a journal-class path: the card's recording gate then judges the
 * result exactly as it judges the eviction pass's, and a root that leaves no
 * room is refused by the derivation rather than by a driver answer. */
static int po_path(vdog_pruner_t *p, const char *name, char *out, size_t cap)
{
    return pru_path(p->cat, name, out, cap);
}

/* Every phase records WHERE it stands and WHY it stopped, in the instance, so
 * vdog_pruner_rotation_state() and the status face can answer without asking
 * the card a second question about the same fact. */
static void po_mark(vdog_pruner_t *p, vdog_prune_old_report_t *out,
                    vdog_prune_old_phase_t phase,
                    vdog_prune_old_why_t why)
{
    p->rot_phase = (uint8_t)phase;
    p->rot_why = (uint8_t)why;
    if (out != NULL) {
        out->phase_last = phase;
        out->why = why;
        /* One meaning for the price field at every door: what the LAST call
         * paid the card, read out of the window the pruner billed it and
         * never an estimate of it. Before this, an act that paid for a walk
         * and then parked or refused still reported zero for the work it
         * really did, because only the completion path published it. */
        out->driver_ops_last = p->stats_spent;
    }
}

/* [R2-#2] The report-only face of po_mark: where a settle must answer for
 * a call it made WITHOUT touching the armed act's state, the instance keeps
 * the phase the act really stands in and only the report names SETTLE.
 * po_mark writes both, and the armed-build gate below is exactly the place
 * where writing both would clobber the phase the next compact() reads. */
static void po_mark_report(vdog_prune_old_report_t *out, vdog_pruner_t *p,
                           vdog_prune_old_phase_t phase,
                           vdog_prune_old_why_t why)
{
    if (out != NULL) {
        out->phase_last = phase;
        out->why = why;
        out->driver_ops_last = p->stats_spent;
    }
}

/* Is the card in the one state a rotation may be attempted in? Kept separate
 * from the trigger's arithmetic because the RESUME path re-asks exactly this
 * set on every entry (§4.8, verdict M1-4), and a resumed act must not be able
 * to skip a question a fresh one answers. */
static int po_still_ours(vdog_pruner_t *p, vdog_prune_old_why_t *why)
{
    if (p->state == VDOG_PRUNER_FULL) {
        *why = VDOG_PRUNE_OLD_WHY_FULL;
        return -1;
    }
    if (p->state == VDOG_PRUNER_FAULT) {
        *why = VDOG_PRUNE_OLD_WHY_FAULT;
        return -1;
    }
    if (vdog_sd_state(p->sd) != VDOG_SD_QUALIFIED) {
        *why = VDOG_PRUNE_OLD_WHY_NOT_QUALIFIED;
        return -1;
    }
    if (p->accounting_valid == 0u) {
        *why = VDOG_PRUNE_OLD_WHY_UNACCOUNTED;
        return -1;
    }
    if (p->active_clip_id[0] != '\0') {
        *why = VDOG_PRUNE_OLD_WHY_ACTIVE;
        return -1;
    }
    if (pru_holds_claims(p) != 0u) {
        *why = VDOG_PRUNE_OLD_WHY_LEASE;
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ S0 gate */

/* The §4.5 gate set. ALL of it is RAM: not one driver operation happens
 * before this returns, which is what makes "a refusal at the gate creates
 * nothing at all" a checkable claim rather than a promise. Answers 0 to
 * proceed, or the published refusal code. */
static int po_gate(vdog_pruner_t *p, vdog_prune_old_why_t *why)
{
    uint64_t need_free;
    uint64_t scratch;
    uint64_t c;

    *why = VDOG_PRUNE_OLD_WHY_NONE;

    /* 1-2, 4: the same six questions the RESUME path asks, in the same order.
     * FULL is judged as the shipped verdict (p->state), never as a re-derived
     * predicate, so a healthy IDLE card with nothing left to evict is not told
     * it may not tidy its journal (verdict H1). */
    {
        const int g = po_still_ours(p, why);
        if (g != 0) {
            if (*why == VDOG_PRUNE_OLD_WHY_FULL) {
               return VDOG_ERR_PRUNER_PRESSURE;    /* -148, as the lease door */
            }
            if (*why == VDOG_PRUNE_OLD_WHY_FAULT) {
                return VDOG_ERR_PRUNER_CARD;        /* -152 (L4) */
            }
            if (*why == VDOG_PRUNE_OLD_WHY_ACTIVE ||
                *why == VDOG_PRUNE_OLD_WHY_LEASE) {
                return VDOG_ERR_PRUNER_PROTECTED;   /* -151 */
            }
            return VDOG_ERR_PRUNER_STATE;           /* unaccounted / not ours */
        }
    }

    /* 3: an unsettled four-tuple is answered by the settle, not by an act.
     * The flag is the instance's own record of having ASKED the card, so this
     * gate stays RAM-only; a refusal here is what makes "call compact_settle()
     * first" a rule rather than a suggestion (§4.9's RESIDUE face). */
    if (p->rot_settled == 0u) {
        *why = VDOG_PRUNE_OLD_WHY_RESIDUE;
        return VDOG_ERR_PRUNER_STATE;              /* -140 */
    }

    /* 5: the trigger's own floor, judged on ROWS first so a card with a handful
     * of dead rows is never offered a whole rotation's I/O. */
    if (p->dead_rows < (uint64_t)VDOG_PRUNE_OLD_MIN_DEAD_ROWS) {
        *why = VDOG_PRUNE_OLD_WHY_UNDER_MIN;
        return VDOG_ERR_PRUNER_STATE;
    }

    /* 6 BEFORE 7 (verdict M4): the cluster floor sits ahead of the divisor so
     * each member stays reachable on its own evidence. p->unit_bytes is the
     * card's PROVEN allocation unit, so a 64 KiB-cluster card is not offered a
     * 4 KiB bar (verdict M1-3). */
    c = (uint64_t)p->unit_bytes;
    if (c < (uint64_t)VDOG_PRUNE_OLD_MIN_DEAD_BYTES) {
        c = (uint64_t)VDOG_PRUNE_OLD_MIN_DEAD_BYTES;
    }
    if (p->dead_bytes < c) {
        *why = VDOG_PRUNE_OLD_WHY_NO_CLUSTER;
        return VDOG_ERR_PRUNER_STATE;
    }

    /* 7: the multiplication form. No division anywhere, so journal_bytes == 0
     * cannot trap it (§7.2). */
    if (p->dead_bytes * (uint64_t)VDOG_PRUNE_OLD_WASTE_DIVISOR <
        p->journal_bytes) {
        *why = VDOG_PRUNE_OLD_WHY_LOW_WASTE;
        return VDOG_ERR_PRUNER_STATE;
    }

    /* 8: SCRATCH headroom, never admission (verdict M2-1). The act needs room
     * for one cluster-rounded copy of the journal plus one cluster for the
     * intent record - NOT for the writer's two-bundle bar, which is what
     * headroom_ok() answers and which would refuse the rotation for the whole
     * of PRUNING, precisely when the evictions are creating the dead rows. */
    c = (uint64_t)p->unit_bytes;
    scratch = ((p->journal_bytes + c - 1ull) / c) * c; /* round up, once      */
    if (scratch < p->journal_bytes) {
       *why = VDOG_PRUNE_OLD_WHY_NO_SCRATCH; /* the rounding itself overflowed*/
        return VDOG_ERR_PRUNER_NO_CAPACITY;
    }
    need_free = scratch + c;
    if (need_free < scratch) {
        *why = VDOG_PRUNE_OLD_WHY_NO_SCRATCH;
        return VDOG_ERR_PRUNER_NO_CAPACITY;
    }
    if (p->free_bytes < need_free) {
        *why = VDOG_PRUNE_OLD_WHY_NO_SCRATCH;
        return VDOG_ERR_PRUNER_NO_CAPACITY;        /* -142 */
    }

    /* 9: the minimum viable act (§4.7, verdict M2-2). Checked against the
     * CONFIGURED policy, with the latch still held and nothing created: this
     * pre-check is what makes "S4..S9 never splits across a latch release" a
     * fact rather than an intention, because the section that runs them is the
     * one that was already found able to finish them. */
    /* The plan's own numbers (verdict M2-2): ten stats is what the artifact
     * re-asks of S3/S5/S8 plus the intent's own create/flush/close/re-stat
     * cost, and that same ledger has to be able to fund the eight metadata
     * faces of the latched S4..S9 section in ONE go. One instance budget
     * answers both questions, so one bar is asked of it - the larger of the
     * two - and the act can then never be observed mid-section [R1-#9].     */
    if (p->cfg.stat_budget < 10u ||
        p->cfg.stat_budget < VDOG_PRUNE_OLD_COMMIT_OPS ||
        p->cfg.scan_lines_budget < 1u ||
        p->cfg.old_lines_per_call < 1u) {
        *why = VDOG_PRUNE_OLD_WHY_MIN_VIABLE;
        return VDOG_ERR_PRUNER_BUDGET;              /* -143 */
    }
    return VDOG_OK;
}

/* ------------------------------------------------ the row re-render §4.4 */

/* The row's close_reason spelling, mapped through the CLOSED vocabulary the
 * catalog itself publishes. An unrecognised spelling is refused rather than
 * guessed, because a re-render that wrote "ok" over a row that said
 * "recovery" would be a byte-identity violation the re-render itself cannot
 * see (verdict H2-2). Answers the enum, or -1. */
static int po_reason_enum(const char *spelling)
{
    unsigned i;

    /* "recovery" is not in the catalog's close-reason table (Stage 1.6 never
     * journals a recovered clip), so the table walk below stops at 7 and
     * never sees it. A salvaged clip's row is a healthy journal row, so the
     * spelling maps to VDOG_SEG_CLOSE_RECOVERY here, exactly as
     * sal_reason_enum() does in vdog_salvage.c. */
    if (strcmp(spelling, "recovery") == 0) {
        return (int)VDOG_SEG_CLOSE_RECOVERY;
    }
    for (i = 0u;; ++i) {
        const char *n = vdog_catalog_close_reason_name(
            (vdog_seg_close_reason_t)i);
        if (n == NULL) {
            return -1;
        }
        if (strcmp(n, spelling) == 0) {
            return (int)i;
        }
    }
}

/* Ask the card about one row and turn the ANSWER into the record the builder
 * renders. This is the half of the re-render that needs the manifest facts,
 * and it deliberately owns them alone: the 512-byte render buffer lives in
 * po_emit_clip() instead, so the act never holds facts, the final record AND a
 * line at the same time (§8's frame budget is what that split buys).
 *
 * Never a byte copy: a copied line would carry whatever the previous writer
 * emitted and would let the rotation certify fields it never looked at. The
 * record is assembled from the two witnesses this pass PAID FOR - the row the
 * scanner parsed and the facts pru_prove_clip() read off the card - and any
 * disagreement between them refuses the row, because the builder would
 * otherwise publish a claim only one of them makes.
 * Answers VDOG_OK with *keep = 0 (the card says nothing is allocated behind
 * this row: a dead row, dropped), VDOG_OK with *keep = 1 and *fin filled,
 * BUDGET to park this row, or CARD. */
/* `why_out` names the reason a refusal happened, because the same return code
 * covers two different findings and the report owes the host the TRUE one:
 * a card that will not answer is a card fault, a card that answers "no such
 * clip" about a clip we hold claims for is a protected-claim refusal, and a
 * row that contradicts its own clip is damage. */
static int po_prove_row(vdog_pruner_t *p, pru_budget_t *b,
                        const vdog_catalog_entry_t *e, uint64_t order,
                        vdog_segment_final_t *fin, uint8_t *keep,
                        uint8_t *why_out)
{
    vdog_manifest_facts_t f;
    uint64_t alloc = 0ull;
    int reason;
    int rc;

    *keep = 0u;
    rc = pru_prove_clip(p, b, e->clip_id, 1u, order, e, &f, &alloc);
    if (rc == VDOG_ERR_PRUNER_BUDGET) {
        return VDOG_ERR_PRUNER_BUDGET;
    }
    if (rc != VDOG_OK) {
        return VDOG_ERR_PRUNER_CARD;
    }
    if (alloc == 0ull) {
        /* [R1-#10 / T-B7] The card denies this clip - but is it a clip this
         * module still holds claims for? A pin is DURABLE and a lease is not,
         * and round 7's BLOCKER was exactly this family: silently retiring a
         * claim the module still answers for re-prices a downloaded or
         * protected clip as free. Dropping the row would do the same thing
         * from the other side, and publishing it would publish bytes the card
         * denies. The only honest answer is to publish NOTHING and name the
         * claim that stopped us; the claim's owner (the download session, the
         * pin's unpin, or card_removed) settles it, not a compaction.
         * Pure RAM, so this costs the act zero card asks.                  */
        if (pru_protected_answer(p, e->clip_id) != 0) {
            *why_out = (uint8_t)VDOG_PRUNE_OLD_WHY_PROTECTED;
            return VDOG_ERR_PRUNER_STATE;
        }
        return VDOG_OK; /* dead row: dropped, counted, never rewritten        */
    }
    if (e->clip_id[0] == '\0' || e->bytes == 0ull) {
        return VDOG_ERR_PRUNER_STATE;
    }
    if (strcmp(e->close_reason, f.close_reason) != 0) {
        return VDOG_ERR_PRUNER_STATE; /* row and card tell different stories  */
    }
    reason = po_reason_enum(e->close_reason);
    if (reason < 0) {
        return VDOG_ERR_PRUNER_STATE;
    }
    if (e->recovered != ((reason == (int)VDOG_SEG_CLOSE_RECOVERY) ? 1u : 0u)) {
        return VDOG_ERR_PRUNER_STATE; /* [B1-4] the pair is all-or-nothing    */
    }
    if (e->frame_count > (uint64_t)0xFFFFFFFFull) {
        return VDOG_ERR_PRUNER_STATE; /* the builder renders a uint32         */
    }
    memset(fin, 0, sizeof(*fin));
    memcpy(fin->clip_id, e->clip_id, sizeof(fin->clip_id));
    fin->capture_order = order;
    fin->start_boot_us = f.start_boot_us;
    fin->duration_us = e->duration_us;
    fin->frame_count = (uint32_t)e->frame_count;
    fin->payload_bytes = f.payload_bytes;
    fin->index_bytes = f.index_bytes;
    if (e->start_utc[0] != '\0') {
        fin->clock.has_utc = 1u;
        fin->clock.has_uncertainty = f.has_uncertainty;
        fin->clock.uncertainty_ms = f.uncertainty_ms;
        memcpy(fin->clock.start_utc, e->start_utc,
               sizeof(fin->clock.start_utc));
        if (strcmp(f.clock_source, "sntp") == 0) {
            fin->clock.source = VDOG_SEG_CLOCK_SNTP;
        } else if (strcmp(f.clock_source, "phone") == 0) {
            fin->clock.source = VDOG_SEG_CLOCK_PHONE;
        } else {
            return VDOG_ERR_PRUNER_STATE; /* a clock no writer produces       */
        }
    } else if (f.has_utc != 0u) {
      return VDOG_ERR_PRUNER_STATE; /* the card states a clock the row omits: */
    }                                /* two witnesses, two answers            */
    fin->close_reason = (vdog_seg_close_reason_t)reason;
    fin->recovered = e->recovered;
    fin->width = f.width;
    fin->height = f.height;
    fin->nominal_fps = f.nominal_fps;
    fin->jpeg_quality = (uint32_t)f.jpeg_quality;
    *keep = 1u;
    return VDOG_OK;
}

/* ------------------------------------------------------ S1/S2: build/verify */

/* One build or verify walk's working set. Lives on the CALLER's stack, so a
 * parked call owns nothing across the boundary (§4.8): the handle in here is
 * flushed and closed before any return, and the count of handles this unit
 * holds across a call boundary is therefore zero (T-C6). */
typedef struct {
    vdog_pruner_t *p;
    pru_budget_t *b;
    struct po_act *a;        /* the unit paying for this walk's faces [R1-#9] */
    vdog_sd_handle_t h;      /* the scratch, while the build leg holds it    */
    uint8_t have_h;
    uint8_t verify;          /* 1 = walking the SCRATCH to re-prove it        */
    uint32_t lines;          /* lines consumed since this call began         */
    uint32_t emitted;        /* rows written since this call began (the cap) */
    /* [R1-#2/#3] The rows a scan ACCEPTED are witnesses of the SCAN, not of
     * a call: they live on the INSTANCE (rot_scan_rows, rot_res_rows,
     * rot_cur_after_res) so a verification that parked on a budget can pick
     * up its own evidence where it left it. A struct that dies with the call
     * can never be what a resumed leg re-asks.                            */
    uint64_t max_order;      /* last accepted clip row's order (identity)    */
    char last_id[VDOG_SEG_ID_CHARS + 1u]; /* the identity the scratch holds   */
    int err;                 /* sticky verdict to travel out of the walk     */
} po_walk_t;

/* Write one rendered line to the scratch. Every byte the act puts on the card
 * goes through here, so the "every accepted write is counted" rule has ONE
 * face: a short or refused write is a card fault, never a silently lost row. */
static int po_scratch_write(po_walk_t *w, const char *line)
{
    const uint32_t len = (uint32_t)strlen(line);
    uint32_t wrote = 0u;
    int rc;

    if (len == 0u) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    rc = vdog_sd_write(w->p->sd, &w->h, (const uint8_t *)line, len, &wrote);
    if (rc != VDOG_OK || wrote != len) {
        return VDOG_ERR_PRUNER_CARD;
    }
    w->p->rot_scratch_bytes += (uint64_t)len;
    w->emitted++;
    return VDOG_OK;
}

/* Render one proven row through the catalog's OWN canonical builder and put it
 * on the scratch. The builder, never a memcpy: a copied line would certify
 * bytes nobody looked at. It owns the 512-byte render buffer alone (§8's frame
 * budget: po_prove_row keeps the manifest facts, this keeps the line, and the
 * act never holds both at once). Answers BUDGET when the per-call emission cap
 * was reached BEFORE this row - so the row parks rather than being lost, which
 * is what makes a cap a bound and not a silent drop (§4.7) -, STATE when the
 * row cannot be rendered within VDOG_CATALOG_LINE_MAX, and CARD when the card
 * refuses the write. */
static int po_emit_clip(po_walk_t *w, const vdog_catalog_entry_t *e,
                        const vdog_segment_final_t *fin)
{
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    int rc;

    if (w->emitted >= w->p->cfg.old_lines_per_call) {
        return VDOG_ERR_PRUNER_BUDGET;
    }
    if (vdog_catalog_build_clip_line(fin, e->recovered, e->bytes, line,
                                     sizeof(line)) != 0) {
        return VDOG_ERR_PRUNER_STATE;
    }
    rc = po_scratch_write(w, line);
    return (rc == VDOG_OK) ? VDOG_OK : VDOG_ERR_PRUNER_CARD;
}

/* The build callback: one decision per line, in the journal's own append
 * order (§4.4). Returns VDOG_OK to take the line, VDOG_ERR_PRUNER_BUDGET to
 * park WITHOUT consuming it (the scanner leaves the offset before a line the
 * callback refused, so a parked row is re-delivered rather than lost), or any
 * other error to end the walk. */
static int po_build_cb(void *arg, uint8_t trusted, uint8_t is_reserve,
                       uint64_t order, const vdog_catalog_entry_t *entry,
                       uint8_t *stop)
{
    po_walk_t *w = (po_walk_t *)arg;
    vdog_pruner_t *p = w->p;
    int rc;

    (void)stop;
    w->lines++;

    /* D-8: a line the canonical reader could not trust is DAMAGE, and damage
     * is not ours to judge. The WHOLE act is refused; repairing it is Stage
     * 1.7's, and no "malformed_dropped" figure exists in this report because
     * no such row is ever dropped. */
    if (trusted == 0u) {
        /* The walk ENDS here on OUR OWN verdict, and it ends as a walk that
         * answered rather than as an I/O failure: deciding what to report is
         * po_build's, which owns the damage-versus-torn-tail question. */
        w->err = (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL;
        *stop = 1u;
        return VDOG_OK;
    }
    if (is_reserve != 0u) {
        /* Skipped here, folded into the watermark, and re-emitted at EOF as AT
         * MOST one trailing line (D-9): the burned-order floor is what a
         * 10,000-order journal pays 60 B of, and one line says the same thing
         * to vdog_catalog_reserve_order()'s seeder. */
        p->rot_res_rows++;
        p->rot_pre_rows++; /* the PRE-state file counts every row it holds    */
        p->rot_seen_any = 1u; /* [R2-#1] a trusted reserve row NAMES an order:
                               * the watermark being 0 afterwards is a value,
                               * not an absence, and the D-9 owed-test must
                               * be able to tell it from an empty file        */
        if (p->rot_res_rows == 0u || p->rot_pre_rows == 0u) {
            /* [R1-#8] UINT32_MAX rows out of a file this unit has also had to
             * STAT is not a shape the card answers; a counter that wrapped is
             * refused outright, never folded back into the report as a small
             * number.                                                     */
            return VDOG_ERR_PRUNER_RANGE; /* a count that wrapped is not one  */
        }
        if (order > p->rot_max_seen_order) {
            /* [R1-#1] A reserve row is a trusted row like any other: its
             * number belongs to the ONE watermark the trailing line carries. */
            p->rot_max_seen_order = order;
        }
        return VDOG_OK;
    }

    /* A row is kept only if the card still stands behind the clip it names -
     * through the eviction pass's OWN authority, so the two can never disagree
     * about what a clip is (one fact, one witness). */
    {
        vdog_segment_final_t fin;
        uint8_t keep = 0u;
        uint8_t why = (uint8_t)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL;

        rc = po_prove_row(p, w->b, entry, order, &fin, &keep, &why);
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            return VDOG_ERR_PRUNER_BUDGET;
        }
        if (rc != VDOG_OK) {
            w->err = (int)((rc == VDOG_ERR_PRUNER_CARD) ?
                           (uint8_t)VDOG_PRUNE_OLD_WHY_CARD_FAULT : why);
            return rc;
        }
        if (keep != 0u) {
            rc = po_emit_clip(w, entry, &fin);
            if (rc == VDOG_ERR_PRUNER_BUDGET) {
                return VDOG_ERR_PRUNER_BUDGET;
            }
            if (rc != VDOG_OK) {
                w->err = (int)((rc == VDOG_ERR_PRUNER_CARD) ?
                               VDOG_PRUNE_OLD_WHY_CARD_FAULT :
                               VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL);
                return rc;
            }
            p->rot_new_clip_rows++;
            if (p->rot_new_clip_rows == 0u) {
                return VDOG_ERR_PRUNER_RANGE; /* a count that wrapped is not  */
            }
            p->rot_kept_any = 1u; /* [R2-#1] a clip row THIS build put on the
                                   * scratch: the trailing line is only owed
                                   * above every order the survivors carry    */
            if (order > p->rot_max_kept_order) {
                p->rot_max_kept_order = order;
            }
        }
        /* [R1-#8] The consumption counters move HERE and nowhere earlier:
         * the scanner advances its offset only after the callback returns
         * OK (vdog_catalog.c:4186), so a row whose emission parked on the
         * grant is DELIVERED AGAIN on the resume - and a counter folded
         * before that answer would have double-counted the row, which is
         * double-counted intent fields and a double-counted report.
         *
         * [R1-#1] The two identity witnesses fold over EVERY trusted clip
         * row, kept or dropped alike: the intent binds the PRE-state file,
         * which physically carries the dropped rows too, and the trailing
         * reserve line must stand above every order the journal ever
         * named. A dropped clip's order is burned exactly like a kept
         * one's - 1.7 seeds reservations from the file, and a row that
         * stops being named stops being a witness - so D-9's line is
         * judged by the whole pre-compaction history, not merely by the
         * survivors, and the E-3/E-6 re-scan of the pre-state file finds
         * the identity this build recorded.                                  */
        p->rot_pre_rows++;
        if (p->rot_pre_rows == 0u) {
            return VDOG_ERR_PRUNER_RANGE; /* [R1-#8] wrapped, not counted     */
        }
        p->rot_seen_any = 1u; /* [R2-#1] every trusted clip row, kept or
                               * dropped, names its order in the floor D-9
                               * must beat                                    */
        memcpy(p->rot_last_clip_id, entry->clip_id,
               sizeof(p->rot_last_clip_id));
        p->rot_last_order = order;
        if (order > p->rot_max_seen_order) {
            p->rot_max_seen_order = order; /* [R1-#1] kept AND dropped        */
        }
    }
    return VDOG_OK;
}

/* The act's own context: the report it is filling, the price it has paid, and
 * the four artifact paths it derived once through the catalog's ONE
 * derivation. Nothing in here survives the call - the resume set is the
 * instance's rot_* block, which is what makes a parked act portable across a
 * reboot as well as across a call. The billing helpers below it are declared
 * HERE, before the first walker that pays a face, so no card visit is ever
 * made on an uncharged ledger. */
typedef struct po_act {
    vdog_pruner_t *p;
    vdog_prune_old_report_t *out;
    pru_budget_t b;
    uint32_t meta_ops;      /* metadata faces THIS unit called itself        */
    uint32_t lines_spent;   /* [R2-#3] journal/scratch lines the build of THIS
                             * call already consumed: the verify leg is
                             * bounded by what the CALL has left, not by a
                             * fresh grant per leg (one line grant per call) */
    uint32_t stats_base;    /* p->stats_spent at entry, for the price figure */
    char jp[VDOG_SD_PATH_MAX + 1u]; /* catalog.jsonl                          */
    char op[VDOG_SD_PATH_MAX + 1u];
    char tp[VDOG_SD_PATH_MAX + 1u];
    uint8_t token_left;       /* [R1-#5] S8 asked and the card would not take
                               * the token back: the swap COMPLETED, but the
                               * licence outlived its work, and the completion
                               * block below must not paint over that with
                               * rot_settled = 1 and WHY_NONE.              */
} po_act_t;

/* One file visit - its open, its work and its close - is ONE face on the
 * pruner's ledger, charged at the single place it is paid, so the act's and
 * the settle's price figures are the card's billing rather than a
 * recollection of it [R1-#9]. */
/* The price is PUBLISHED as it is paid. A report that only the completion
 * path filled used to say "0 metadata ops" for a call that had already opened,
 * written and closed two files and then parked; the caller's only face for
 * "did this stay inside its allowance" now carries the running truth from the
 * first face onward, on every return, verdict or park [R1-#9]. */
static void po_price(po_act_t *a)
{
    a->meta_ops++;
    if (a->out != NULL) {
        a->out->meta_ops_last = a->meta_ops;
    }
}

static int po_face(po_act_t *a)
{
    const int rc = pru_meta_face(a->p, &a->b);

    if (rc == VDOG_OK) {
        po_price(a);
    }
    return rc;
}

/* One metadata face, counted where it is paid: driver_ops_last is the act's
 * own price, not an estimate of one. */
static int po_stat_of(po_act_t *a, const char *path, uint8_t *exists,
                      uint8_t *is_dir, uint64_t *size)
{
    const int rc = pru_stat(a->p, &a->b, path, exists, is_dir, size);

    /* [R3-#4] A face is priced where it is PAID. pru_stat() refuses an
     * unfundable ask BEFORE the card is ever consulted, and a refusal that
     * priced itself told the caller the act had asked a question it never
     * asked - the same rule po_remove() and po_rename() have kept since
     * round 1, applied to this face at last. A driver's own error still
     * belongs to the act: the card WAS asked and answered.                  */
    if (rc != VDOG_ERR_PRUNER_BUDGET) {
        po_price(a); /* what the ledger refused to fund was never asked       */
    }
    return rc;
}

static int po_remove(po_act_t *a, const char *path)
{
    const int rc = pru_remove(a->p, &a->b, path); /* [R1-#9] a paid face     */

    if (rc != VDOG_ERR_PRUNER_BUDGET) {
        po_price(a); /* what the ledger refused to fund was never asked       */
    }
    return rc;
}

static int po_rename(po_act_t *a, const char *from, const char *to)
{
    const int rc = pru_rename(a->p, &a->b, from, to); /* [R1-#9] a paid face */

    if (rc != VDOG_ERR_PRUNER_BUDGET) {
        po_price(a); /* the driver's verdict still belongs to the caller      */
    }
    return rc;
}

/* Open (or re-open) the scratch exactly as §4.8 pins it, and position it at
 * the byte the build stopped at. */
static int po_scratch_open(po_walk_t *w, char *path)
{
    vdog_pruner_t *p = w->p;
    uint8_t fresh = (p->rot_scratch_bytes == 0ull) ? 1u : 0u;
    int rc;

    /* [R1-#9] The open, its writes and its close are ONE face, and it is paid
     * AT THE OPEN: a face charged at the close could be refused there, which
     * would leave a handle open across the call boundary - exactly what T-C6
     * refuses to allow. A ledger that cannot fund the visit therefore parks
     * the call BEFORE a handle exists.                                       */
    rc = po_face(w->a);
    if (rc != VDOG_OK) {
        return rc; /* VDOG_ERR_PRUNER_BUDGET: a park, answered by the caller  */
    }
    rc = vdog_sd_open_recording(p->sd, path, fresh, 1u, &w->h);
    if (rc == VDOG_ERR_SD_EXISTS && fresh != 0u) {
        /* Somebody's scratch is sitting on the name and the journal stands
         * (the trigger gate already refused any other residue), so it is ours
         * to clear: remove once, retry once, and a SECOND EXISTS is a card we
         * do not trust with a swap. */
        rc = po_remove(w->a, path); /* the residue is a face too [R1-#9]     */
        if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
            return (rc == VDOG_ERR_PRUNER_BUDGET) ? VDOG_ERR_PRUNER_BUDGET :
                                                    VDOG_ERR_PRUNER_CARD;
        }
        rc = vdog_sd_open_recording(p->sd, path, 1u, 1u, &w->h);
    }
    if (rc != VDOG_OK) {
        return (rc == VDOG_ERR_SD_EXISTS) ? VDOG_ERR_PRUNER_CARD :
               (rc == VDOG_ERR_SD_NOT_FOUND) ? VDOG_ERR_PRUNER_GONE :
                                               VDOG_ERR_PRUNER_CARD;
    }
    w->have_h = 1u;
    if (fresh == 0u) {
        /* Resume: append at the byte we stopped at, never at 0. A file that
         * vanished behind us answers NOT_FOUND above, and the caller discards
         * the cursor and rebuilds from the beginning - never a silent
         * continuation of a file this unit no longer recognises. */
        if (vdog_sd_seek(p->sd, &w->h, p->rot_scratch_bytes) != VDOG_OK) {
            (void)vdog_sd_close(p->sd, &w->h);
            w->have_h = 0u;
            return VDOG_ERR_PRUNER_CARD;
        }
    }
    return VDOG_OK;
}

/* Flush and close the scratch. BOTH answers must be AFFIRMATIVE - each
 * VDOG_OK, in its own right - for the caller to claim the bytes it wrote.
 * [R1-#4] There is deliberately no `vdog_sd_close_is_retryable()` leniency
 * here: closing a file invalidates its slot whatever the verdict says
 * (vdog_sd.c:1981), so a "retryable" refusal can never be retried into an
 * answer - the slot is gone and the reopen that follows re-arms at the
 * scratch's recorded byte, which is a NEW claim, not the answered one. A
 * refusal therefore travels, exactly as a refused write does, and S5 is
 * never entered on a maybe. */
static int po_scratch_put_down(po_walk_t *w)
{
    vdog_pruner_t *p = w->p;
    int rc;
    int crc;

    if (w->have_h == 0u) {
        return VDOG_OK;
    }
    rc = vdog_sd_flush(p->sd, &w->h);
    crc = vdog_sd_close(p->sd, &w->h);
    w->have_h = 0u;
    if (rc != VDOG_OK) {
        return VDOG_ERR_PRUNER_CARD;
    }
    if (crc != VDOG_OK) {
        /* [R1-#4] Refused, refused, REFUSED - and answered as THIS unit's
         * card fault, not the driver's raw code: closing the file has
         * already invalidated the slot (vdog_sd.c:1981), so no caller can
         * do anything with a driver reason that this leg cannot retry, and
         * the door API has always answered card trouble with
         * VDOG_ERR_PRUNER_CARD. The refusal itself - flush OK, close not -
         * is what T-D2 pins the two faces answer separately.                */
        return VDOG_ERR_PRUNER_CARD;
    }
    return VDOG_OK;
}

/* ------------------------------------------------------- S1..S3, S4..S10 */

/* D-9's one trailing reserve row, emitted once the build has reached the end
 * of the journal. It carries the HIGHEST burned order the journal named, which
 * is all vdog_catalog_reserve_order()'s seeder asks of the file, and it turns a
 * 10,000-order journal's ~60 B-per-order floor into one line. */
static int po_tail_reserve(po_walk_t *w, char *path)
{
    vdog_pruner_t *p = w->p;
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    uint64_t order;
    int rc;

    if (p->rot_seen_any == 0u ||
        (p->rot_kept_any != 0u &&
         p->rot_max_seen_order <= p->rot_max_kept_order)) {
        /* [R2-#1] THREE witnesses decide what is owed, not two: a journal
         * that held a zero-order reserve row (or whose every clip sat at 0)
         * and kept nothing has max_seen == max_kept == 0, and the old two
         * watermarks read that as "nothing owed" - so no trailing line was
         * emitted, the intent's new_rows counted none, S10 reported zero
         * emitted, and the swap went in with NO reserve row over a card
         * whose burned floor was 0: the next vdog_catalog_reserve_order()
         * reissued it. A file that named NO trusted row at all still owes
         * nothing. Nothing is emitted when nothing is owed, and
         * rot_tail_done says so: every reader of it (the intent's new_rows,
         * S10's reserve_rows_emitted and po_verify_cb's D-9 tuple) asks
         * "does the file hold that line", so marking it here would have a
         * journal with no reserve row verified against a line that was
         * never written [R1-#3]. Idempotent: a resume re-derives the same
         * answer from the same witnesses. */
        return VDOG_OK;
    }
    if (w->emitted >= p->cfg.old_lines_per_call) {
        return VDOG_ERR_PRUNER_BUDGET; /* the cap covers this line too       */
    }
    /* [R1-#1][R1-#3] D-9 as §4's row table and the Lead's coding-time
     * ruling pose it: the ONE trailing line carries the HIGHEST
     * capture_order of every trusted row the build read - reserve rows and
     * clip rows, kept AND dropped - and it exists exactly when that number
     * beats what the surviving rows already say. A dropped clip's order is
     * still burned: the file no longer names it, so the file can no longer
     * vouch for it, and vdog_catalog_reserve_order()'s seeder reading the
     * new journal would otherwise hand that number out a second time and
     * publish two clips under one capture_order. The tombstone fold is not
     * a substitute either: it only covers clips 1.7 actually saw, while
     * this unit drops rows the card denied long before any tombstone
     * exists. Both numbers are witnesses THIS walk wrote, each folded in
     * po_build_cb as its kind was read, which is what finding #1 was
     * about: the bound had been read off a policy no code filled.          */
    order = p->rot_max_seen_order;
    if (vdog_catalog_build_reserve_line(order, line, sizeof(line)) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (w->have_h == 0u) {
        rc = po_scratch_open(w, path);
        if (rc != VDOG_OK) {
            return rc;
        }
    }
    rc = po_scratch_write(w, line);
    if (rc == VDOG_OK) {
        p->rot_tail_done = 1u; /* the ONE non-clip line the new file holds    */
        /* The watermark stays the FOLD's figure: an emit that wrote a line
         * the fold did not decide would have to be caught, not believed.    */
    }
    return rc;
}

/* S2: re-read the scratch THROUGH THE DRIVER and re-prove every row it holds.
 * This is the leg that makes "the published file was verified before the
 * swap" true, and it is why Q8 could drop a post-swap verify: after it, the
 * bytes are known, so reading them a third time from the other side of the
 * rename buys nothing but an untestable branch. */
static int po_verify_cb(void *arg, uint8_t trusted, uint8_t is_reserve,
                        uint64_t order, const vdog_catalog_entry_t *entry,
                        uint8_t *stop)
{
    po_walk_t *w = (po_walk_t *)arg;
    vdog_pruner_t *p = w->p;
    vdog_manifest_facts_t facts;
    uint64_t alloc = 0ull;
    int rc;

    w->lines++;
    if (trusted == 0u) {
        /* OUR output is not a record: the reason travels as a verdict and the
         * caller discards the scratch. */
        w->err = (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL;
        *stop = 1u;
        return VDOG_OK;
    }
    if (is_reserve != 0u) {
        /* [R1-#3] D-9 is part of what a verification CHECKS, never a property
         * it assumes: at most ONE reserve row, and it must be the LAST line
         * the build emitted. A second one, or one that arrived after a clip
         * row had already been accepted, is damage - and the scratch that
         * carries it is never promoted to the journal.                     */
        if (p->rot_cur_res != 0u || p->rot_cur_after_res != 0u) {
            w->err = (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL;
            *stop = 1u;
            return VDOG_OK;
        }
        p->rot_cur_res = 1u; /* OUR count: the build's rot_res_rows still
                              * says what the JOURNAL held, which is what the
                              * report and po_tail_reserve() ask [R1-#3]     */
        if (order != p->rot_max_seen_order ||
            (p->rot_kept_any != 0u && order <= p->rot_max_kept_order)) {
            /* [R1-#1] [R2-#1] The scratch's ONE reserve line must carry
             * exactly the watermark the build folded over EVERY trusted input
             * row - kept and dropped alike - and must beat every surviving
             * clip row. [R2-#1] "beats every kept row" is asked only when a
             * kept row EXISTS: with nothing kept, rot_max_kept_order is the
             * zeroed field, not a rival, and the zero-order row po_tail_
             * reserve() legitimately emitted over an all-dropped journal
             * would otherwise be convicted as damage by its own witness.
             * A different number, or one the kept rows already say, is not
             * the line po_tail_reserve() decided to write: damage.          */
            w->err = (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL;
            *stop = 1u;
            return VDOG_OK;
        }
        return VDOG_OK;
    }
    /* The row we wrote must still be the card's own answer. A clip that went
     * between the build and the verify is not a reason to publish a row for
     * it: park, discard, and let the next pass decide with fresh eyes. */
    rc = pru_prove_clip(p, w->b, entry->clip_id, 1u, order, entry, &facts,
                        &alloc);
    if (rc == VDOG_ERR_PRUNER_BUDGET) {
        return VDOG_ERR_PRUNER_BUDGET;
    }
    if (rc != VDOG_OK) {
        w->err = (int)VDOG_PRUNE_OLD_WHY_CARD_FAULT;
        return VDOG_ERR_PRUNER_CARD;
    }
    if (alloc == 0ull) {
        w->err = (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL;
        return VDOG_ERR_PRUNER_STATE;
    }
    /* [R1-#3] a clip row AFTER the trailing reserve row means that row is
     * not trailing: damage, and the scratch goes. [R1-#2] The count of rows
     * THIS scan accepted lives on the instance, because the walk that parks
     * on a budget must be able to re-ask the same question after the park
     * instead of starting its evidence over from nothing.                 */
    if (p->rot_cur_res != 0u) {
        p->rot_cur_after_res = 1u;
        w->err = (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL;
        *stop = 1u;
        return VDOG_OK;
    }
    p->rot_scan_rows++;
    if (order > w->max_order) {
        w->max_order = order;
        memcpy(w->last_id, entry->clip_id, sizeof(w->last_id));
    }
    return VDOG_OK;
}

/* The scratch's own byte count, asked of the driver rather than remembered: a
 * build that wrote 4,000 B and a file the card says is 3,000 B are two
 * answers about one fact, and the card's is the one that gets published. */
static int po_scratch_size(po_act_t *a, const char *path, uint64_t *size)
{
    uint8_t exists = 0u;
    uint8_t is_dir = 0u;
    int rc;

    /* [R1-#9] The size of the file about to be swapped onto the journal is a
     * stat like any other, and it used to be asked of the driver BEHIND the
     * ledger: the act then reported a price that left out the very question
     * its decision turned on. Through pru_stat() now, where NOT_FOUND is the
     * quiet GONE the settle expects, a ledger refusal is an honest BUDGET
     * park, and any other refusal is the card's own fault - never a GONE
     * dressed over a fault, which would have the act discard a scratch the
     * card may still be holding open.                                        */
    rc = po_stat_of(a, path, &exists, &is_dir, size);
    if (rc == VDOG_ERR_PRUNER_BUDGET) {
        return rc;
    }
    if (rc != VDOG_OK) {
        return VDOG_ERR_PRUNER_CARD;
    }
    if (exists == 0u || is_dir != 0u) {
        *size = 0ull;
        return VDOG_ERR_PRUNER_GONE;
    }
    return VDOG_OK;
}

/* One walk over the journal (build) or the scratch (verify), in append order,
 * under the line grant, with the emission cap enforced INSIDE the callback so a
 * parked row is re-delivered rather than lost. Answers VDOG_OK with *done set
 * when the whole file has been consumed, VDOG_OK with *done clear when a budget
 * parked it, and the primary error otherwise. */
static int po_walk(po_walk_t *w, const char *path, uint32_t grant,
                   uint8_t *done)
{
    vdog_pruner_t *p = w->p;
    uint32_t remaining = grant;
    uint32_t ops = 0u;
    int rc;

    *done = 0u;
    while (remaining > 0u) {
        uint8_t eof = 0u;

        w->lines = 0u;
        rc = vdog_catalog_scan_lines_from_ops(p->sd, p->cat, path,
                                              &p->rot_scan_off, remaining,
                                              &eof,
                                              (w->verify != 0u) ? po_verify_cb
                                                                : po_build_cb,
                                              w, &ops);
        /* [R2-#7] The walk's card calls belong to the ONE ledger every other
         * visit pays: open, seeks, chunk reads and close are now part of
         * p->stats_spent, so driver_ops_last at any po_mark door (and the
         * S10 completion) reports the walk the call actually paid for.
         * Bill it before any verdict travels - a parked or refused scan
         * still cost what it cost. */
        pru_bill_scan_ops(p, ops);
        ops = 0u;
        if (w->lines > remaining) {
            remaining = 0u; /* the grant is a bound, whatever a cb did       */
        } else {
            remaining -= w->lines;
        }
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            /* [R2-#3] A grant the walk did not spend was still CONSUMED by
             * this leg: the next leg of the SAME call may not re-buy it.   */
            w->a->lines_spent += grant - remaining;
            return VDOG_OK; /* the stat grant or the emission cap parked it   */
        }
        if (w->err != 0) {
            w->a->lines_spent += grant - remaining;
            /* Our own verdict ended the walk: the reason travels, and the
             * caller decides what it means. */
            return VDOG_OK;
        }
        if (rc != VDOG_OK) {
            w->a->lines_spent += grant - remaining;
            return (rc == VDOG_ERR_CAT_SCAN_INCOMPLETE) ?
                VDOG_ERR_PRUNER_STATE : rc;
        }
        if (eof != 0u) {
            w->a->lines_spent += grant - remaining;
            *done = 1u;
            return VDOG_OK;
        }
        if (w->lines == 0u) {
            w->a->lines_spent += grant - remaining;
            return VDOG_OK; /* no progress without eof: parked, not finished  */
        }
    }
    w->a->lines_spent += grant; /* the line grant is spent: parked, not       */
    return VDOG_OK;             /* finished */
}

/* S4: write the ONE intent record. Its fields are the four-tuple's witnesses
 * (§5.3), and its CRC is taken over the bytes BEFORE ,"crc32":" - the same
 * convention 1.8A's protection record uses, so one reader rule judges both.
 * A record that would not fit Q2's 256 B ceiling is REFUSED, never truncated:
 * a half-written token licenses nothing. */
/* Built by hand, with a bound checked at every step: the record's shape IS the
 * settle's grammar, so it is written here in exactly one place and read there
 * in exactly one. Every append goes through po_put(), which refuses rather
 * than truncating - a half-written token licenses nothing. */
static int po_put(char *body, uint32_t cap, uint32_t *n, const char *fmt, ...)
{
    va_list ap;
    int w;

    if (*n >= cap) {
        return -1;
    }
    va_start(ap, fmt);
    w = vsnprintf(body + *n, (size_t)(cap - *n), fmt, ap);
    va_end(ap);
    if (w < 0 || (uint32_t)w >= (cap - *n)) {
        return -1; /* the record would not fit Q2's ceiling: refuse it       */
    }
    *n += (uint32_t)w;
    return 0;
}

static int po_intent_write(po_act_t *a, uint64_t new_bytes)
{
    vdog_pruner_t *p = a->p;
    char path[VDOG_SD_PATH_MAX + 1u];
    char body[VDOG_PRUNE_OLD_INTENT_MAX + 8u];
    vdog_sd_handle_t h;
    uint32_t n = 0u;
    uint32_t wrote = 0u;
    uint32_t crc;
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    size_t body_len;
    int rc;

    if (po_path(p, PO_INTENT, path, sizeof(path)) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (po_put(body, (uint32_t)sizeof(body), &n,
               "{\"v\":%lu,", (unsigned long)PO_INTENT_VERSION) != 0 ||
        po_put(body, (uint32_t)sizeof(body), &n,
               "\"pre_bytes\":%llu,",
               (unsigned long long)p->rot_src_size) != 0 ||
        po_put(body, (uint32_t)sizeof(body), &n,
               "\"pre_rows\":%llu,",
               (unsigned long long)p->rot_pre_rows) != 0 ||
        po_put(body, (uint32_t)sizeof(body), &n,
               "\"new_bytes\":%llu,", (unsigned long long)new_bytes) != 0 ||
        po_put(body, (uint32_t)sizeof(body), &n,
               "\"new_rows\":%llu,",
               (unsigned long long)(p->rot_new_clip_rows +
                                    ((p->rot_tail_done != 0u) ?
                                     1ull : 0ull))) != 0 ||
        po_put(body, (uint32_t)sizeof(body), &n,
               "\"last_clip_id\":\"%s\"", p->rot_last_clip_id) != 0 ||
        po_put(body, (uint32_t)sizeof(body), &n,
               PO_ORDER_KEY "%llu",
               (unsigned long long)p->rot_last_order) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    body_len = (size_t)n;
    crc = vdog_crc32_buf((const uint8_t *)body, body_len);
    vdog_crc32_to_hex(crc, hex);
    if (po_put(body, (uint32_t)sizeof(body), &n,
               PO_CRC_KEY "%s" "\"}\n", hex) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (n > VDOG_PRUNE_OLD_INTENT_MAX) {
        return VDOG_ERR_PRUNER_RANGE;
    }

    if (po_face(a) != VDOG_OK) {
        /* [R1-#9] The token's open+write+flush+close is one face, charged
         * BEFORE the card is asked, because S4..S9 must not split (§4.7). */
        return VDOG_ERR_PRUNER_BUDGET;
    }
    rc = vdog_sd_open_recording(p->sd, path, 1u, 1u, &h);
    if (rc == VDOG_ERR_SD_EXISTS) {
        (void)po_remove(a, path); /* the residue is a face too               */
        rc = vdog_sd_open_recording(p->sd, path, 1u, 1u, &h);
    }
    if (rc != VDOG_OK) {
        return VDOG_ERR_PRUNER_CARD;
    }
    rc = vdog_sd_write(p->sd, &h, (const uint8_t *)body, n, &wrote);
    if (rc != VDOG_OK || wrote != n) {
        (void)vdog_sd_close(p->sd, &h);
        return VDOG_ERR_PRUNER_CARD;
    }
    /* BOTH answers are the claim. A flush the card refuses means the record
     * the settle would trust is not on the volume, so S5 is never entered and
     * the journal is never moved. */
    rc = vdog_sd_flush(p->sd, &h);
    if (rc != VDOG_OK) {
        (void)vdog_sd_close(p->sd, &h);
        return VDOG_ERR_PRUNER_CARD;
    }
    rc = vdog_sd_close(p->sd, &h);
    if (rc != VDOG_OK) {
        /* [R1-#4] The token is the licence for EVERY later removal, so its
         * close must answer affirmatively like its flush did: there is no
         * retryable leniency to lean on, because closing the file has
         * already invalidated the slot (vdog_sd.c:1981) and a "retry" would
         * be a fresh claim, not the answered one. Answered as this unit's
         * CARD fault - the door has one face for card trouble, and S5 is
         * never entered on a maybe.                                          */
        return VDOG_ERR_PRUNER_CARD;
    }
    (void)n; /* the token's length is its own; nothing remembers it          */
    return VDOG_OK;
}

/* The settle's reading of one intent record. `ok` is the ONLY answer that
 * licenses a mutation: it means the bytes parsed in the exact shape S4 writes,
 * named a known version, and their own CRC sealed them (§5.3, E-7). */
typedef struct {
    uint8_t  ok;
    uint8_t  unknown_version; /* [R2-#4] the record opened legibly enough to
                               * NAME its version, and that version is not
                               * one this unit signs - a different answer
                               * from "does not seal its own bytes" (E-7)   */
    uint64_t version_check;
    uint64_t pre_bytes, pre_rows, new_bytes, new_rows, last_order;
    char     last_id[VDOG_SEG_ID_CHARS + 1u];
} po_intent_t;

/* A fixed literal at the cursor. */
static int po_lit(const char *s, uint32_t n, uint32_t *i, const char *lit)
{
    const uint32_t l = (uint32_t)strlen(lit);

    if (*i + l > n) {
        return 0;
    }
    if (memcmp(s + *i, lit, l) != 0) {
        return 0;
    }
    *i += l;
    return 1;
}

/* A canonical decimal (no leading zero, no sign, no exponent, no whitespace).
 * A record whose number is not one S4 would have written is not ours. */
static int po_uint(const char *s, uint32_t n, uint32_t *i, uint64_t *out)
{
    uint64_t v = 0ull;
    uint32_t d = 0u;
    uint32_t at = *i;

    while (*i < n && s[*i] >= '0' && s[*i] <= '9') {
        if (v > (UINT64_MAX - 9ull) / 10ull) {
            return 0;
        }
        v = v * 10ull + (uint64_t)(s[*i] - '0');
        (*i)++;
        d++;
    }
    if (d == 0u || (d > 1u && s[at] == '0')) {
        return 0;
    }
    *out = v;
    return 1;
}

/* Parse + authenticate one record. The grammar is FIXED, in this order, with
 * no room for an extra or a duplicated member: `{"v":N,"pre_bytes":N,
 * "pre_rows":N,"new_bytes":N,"new_rows":N,"last_clip_id":"...",
 * "last_capture_order":N,"crc32":"........"}` plus an optional newline. Every
 * member that is present is required; anything the writer would not emit
 * refuses the record, which is the same answer as no record at all (§5.3). */
static int po_intent_parse(const char *b, uint32_t n, po_intent_t *rec)
{
    uint32_t i = 0u;
    uint32_t head;
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    char want[VDOG_CRC32_HEX_CHARS + 1u];
    unsigned k;

    memset(rec, 0, sizeof(*rec));
    if (n == 0u || n > VDOG_PRUNE_OLD_INTENT_MAX) {
        return 0;
    }
    if (b[n - 1u] == '\n') {
        n--;
    }
    if (n == 0u || !po_lit(b, n, &i, "{\"v\":")) {
        return 0;
    }
    if (!po_uint(b, n, &i, &rec->version_check)) {
        return 0;
    }
    if (rec->version_check != (uint64_t)PO_INTENT_VERSION) {
        /* [R2-#4] Named but unknown: still not our record and still no
         * licence, but the settle must be able to tell "a record from a
         * build this unit does not know" apart from "junk that seals
         * nothing" (E-7), because the honest responses differ.            */
        rec->unknown_version = 1u;
        return 0; /* not our record: the same answer as none, and no license */
    }
    if (!po_lit(b, n, &i, ",\"pre_bytes\":") ||
        !po_uint(b, n, &i, &rec->pre_bytes) ||
        !po_lit(b, n, &i, ",\"pre_rows\":") ||
        !po_uint(b, n, &i, &rec->pre_rows) ||
        !po_lit(b, n, &i, ",\"new_bytes\":") ||
        !po_uint(b, n, &i, &rec->new_bytes) ||
        !po_lit(b, n, &i, ",\"new_rows\":") ||
        !po_uint(b, n, &i, &rec->new_rows) ||
        !po_lit(b, n, &i, ",\"last_clip_id\":\"")) {
        return 0;
    }
    /* The identity is the pre-state file's last clip row: the file the settle
     * would promote, and the binding that stops a length from standing in for
     * a file. Fixed length, exact delimiters. The bound below is the SHORTEST
     * record that could possibly follow the identity - key, one digit, the CRC
     * key, its eight hex digits and the closing `"}` - so an over-short line
     * refuses on length before any read past the buffer can happen. */
    head = i;
    /* The identity is `"x` x 41 `"` : the closing quote is part of the member,
     * so the member that follows starts VDOG_SEG_ID_CHARS + 1 past its opening
     * quote. The bound below is the SHORTEST record that could follow it - the
     * closing quote, the key, one digit, the CRC key, its eight hex digits and
     * the closing `"}` - so an over-short line refuses on length before any
     * read past the buffer could happen. */
    if (head + VDOG_SEG_ID_CHARS + 1u + PO_ORDER_KEY_LEN + 1u +
            PO_CRC_KEY_LEN + VDOG_CRC32_HEX_CHARS + 2u > n) {
        return 0;
    }
    if (memcmp(b + head + VDOG_SEG_ID_CHARS + 1u, PO_ORDER_KEY,
               PO_ORDER_KEY_LEN) != 0) {
        return 0;
    }
    memcpy(rec->last_id, b + head, VDOG_SEG_ID_CHARS);
    rec->last_id[VDOG_SEG_ID_CHARS] = '\0';
    i = head + VDOG_SEG_ID_CHARS + 1u + PO_ORDER_KEY_LEN;
    if (!po_uint(b, n, &i, &rec->last_order) ||
        !po_lit(b, n, &i, PO_CRC_KEY)) {
        return 0;
    }
    if (i + VDOG_CRC32_HEX_CHARS + 2u != n) {
        return 0; /* the CRC is the LAST member, always, eight lower hex     */
    }
    for (k = 0u; k < VDOG_CRC32_HEX_CHARS; ++k) {
        const char c = b[i + k];

        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return 0;
        }
        hex[k] = c;
    }
    hex[VDOG_CRC32_HEX_CHARS] = '\0';
    if (b[i + VDOG_CRC32_HEX_CHARS] != '"' ||
        b[i + VDOG_CRC32_HEX_CHARS + 1u] != '}') {
        return 0;
    }
    head = (uint32_t)(i - PO_CRC_KEY_LEN);
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)b, head), want);
    if (memcmp(hex, want, VDOG_CRC32_HEX_CHARS) != 0) {
        return 0; /* E-7: a token that does not seal its own bytes           */
    }
    rec->ok = 1u;
    return 1;
}

/* Read the record through the driver. Answers 1 when a record was found and
 * authenticated, 0 when it is absent, malformed or over-long - and `*present`
 * tells the caller the difference between "no record" and "a record nobody can
 * trust", which is the difference between a quiet card and E-7. */
static int po_intent_read(po_act_t *a, const char *path,
                          po_intent_t *rec, uint8_t *present)
{
    vdog_pruner_t *p = a->p;
    char buf[VDOG_PRUNE_OLD_INTENT_MAX + 2u];
    vdog_sd_handle_t h;
    uint32_t got = 0u;
    int rc;

    memset(rec, 0, sizeof(*rec));
    *present = 0u;
    if (po_face(a) != VDOG_OK) {
        /* [R1-#9] The token's open+read+close is a face, and the settle's
         * twelve-op cap (§5.5) is only a fact if it is charged.           */
        return VDOG_ERR_PRUNER_BUDGET;
    }
    rc = vdog_sd_open_recording(p->sd, path, 0u, 0u, &h);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        return 0;
    }
    if (rc != VDOG_OK) {
        return -1;
    }
    /* One read is the whole record by construction (Q2's ceiling is below the
     * window); asking for one byte MORE than the ceiling is what lets an
     * over-long file be DETECTED rather than believed. */
    rc = vdog_sd_read(p->sd, &h, (uint8_t *)buf,
                      (uint32_t)sizeof(buf) - 1u, &got);
    if (vdog_sd_close(p->sd, &h) != VDOG_OK) {
        return -1;
    }
    if (rc != VDOG_OK) {
        return -1;
    }
    if (got == 0u) {
        return 0;
    }
    if (got > VDOG_PRUNE_OLD_INTENT_MAX) {
        *present = 1u; /* the token is there and is not one (§5.3)           */
        return 0;
    }
    buf[got] = '\0';
    *present = 1u;
    return po_intent_parse(buf, got, rec) ? 1 : 0;
}

/* ---------------------------------------------------------- removing bits */

/* Remove one of THIS unit's own artifacts. NOT_FOUND is the ordinary bounded
 * answer for an absent path (vdog_sd.h:682), so it is success here: the rule
 * this serves is "after a refusal at or before S3, no artifact of this unit is
 * present", and an artifact that was never created satisfies it. */
static int po_remove_ok(po_act_t *a, const char *path)
{
    const int rc = pru_remove(a->p, &a->b, path); /* [R1-#9] a paid face     */

    if (rc != VDOG_ERR_PRUNER_BUDGET) {
        po_price(a);
    }
    return (rc == VDOG_ERR_SD_NOT_FOUND) ? VDOG_OK : rc;
}

/* [R2-#6] po_tail_terminated() is GONE. It asked the file's last byte a
 * question the scanner's own contract had already answered (only whole,
 * newline-terminated rows reach a callback, so a delivered untrusted row is
 * damage on its own bytes and an in-flight tail never arrives), it paid
 * open+seek+read+close outside the scan billing, and its classification let
 * an unrelated trailing torn tail pardon genuine damage earlier in the file.
 * The torn tail's honest door is the completed walk's cursor check; damage's
 * is the delivered row. Nothing replaces it.                                 */

/* The scratch and the intent are this unit's own; a refusal at or before S3
 * leaves NEITHER behind. The journal is untouched by construction (no rename
 * has been attempted), which is the half of the claim a test pins by comparing
 * the file's bytes before and after. */
static void po_discard(po_act_t *a, const char *scratch, const char *intent)
{
    vdog_pruner_t *p = a->p;

    (void)po_remove_ok(a, scratch); /* [R1-#9] paid faces, not free asks     */
    if (intent != NULL) {
        (void)po_remove_ok(a, intent);
    }
    p->rot_scratch_bytes = 0ull;
    p->rot_scan_off = 0ull;
    p->rot_phase = VDOG_PRUNE_OLD_IDLE;
    /* The attempt is RETIRED, not parked: the arm that licensed its writes
     * goes with it, or a refused rotation would wedge the boot's reconciler
     * forever on the `rot_armed` question at the settle's door. A PARK (a
     * budget refusal) never comes through here - it keeps both the scratch
     * and the arm, because a later call is meant to resume it. */
    p->rot_armed = 0u;
    /* [R3-#3] The price is published AFTER the cleanup it includes, not
     * before it. Every refusal door stamps po_mark() first - the phase and
     * the reason must be in place whatever the card then says - but this
     * discard asks the card too (the scratch, and sometimes the intent, go
     * through po_remove_ok()), and a figure published before those faces
     * were paid truncated the very window it claimed to report: the refusal
     * window was smaller than the driver traffic that produced it, with no
     * path that reconciles the two. The phase and the reason stay exactly
     * where po_mark() put them; only the act's own account is finished.    */
    if (a->out != NULL) {
        a->out->driver_ops_last = p->stats_spent;
    }
}

/* ------------------------- E-3 / E-4 / E-6 / E-6a: verify by scan, at rest */

/* Verifying a record against a file on the card is a SCAN, not a settle: it
 * walks every line through the SAME canonical reader, AT THE PATH THE FILE
 * STANDS ON (verdict V2-B1-1: verification always happens before any rename,
 * so every promote is verify -> rename, never the reverse - and in E-3 the
 * path is the whole point, because a record judged against some other file
 * judges nothing). It is pausable across calls under cfg.scan_lines_budget,
 * because a multi-KiB file holds more lines than one call may read.
 *
 * [R1-#2] The witnesses live on the INSTANCE, not in a struct that dies with
 * a park: a scan that stopped at the grant must re-ask the SAME question with
 * its own row tally, cursor and identity on the next call, without re-paying
 * the grant and without re-counting the rows it already consumed. The armed
 * facts - which file the scan stands on, and its size as of the last stat -
 * live beside them, so every settle entry re-decides from the CURRENT
 * four-tuple what the scan must answer about, and a card that swapped a file
 * out from under a parked scan re-arms from byte 0 instead of letting a stale
 * half-answer judge a whole file. */
#define PO_COLD_NONE      0u
#define PO_COLD_JOURNAL   1u /* E-3: the record against the standing journal */
#define PO_COLD_OLD       2u /* E-4 / E-6 / E-6a: the `.old` under judgement */
#define PO_COLD_POST      3u /* [R2-#4] E-3' (a refused S8): the journal the
                              * swap left behind, judged against the NEW-side
                              * figures - new_bytes and new_rows - and the
                              * clip-identity tuple that only the PRE-state
                              * file can answer is skipped: the record's own
                              * CRC plus a whole, trusted, fully-consumed
                              * file at exactly the signed size is the
                              * licence to retire the act's `.old`.           */

typedef struct {
    vdog_pruner_t *p; /* the witnesses fold into the instance [R1-#2]         */
    int      err;     /* sticky WHY_*, to travel out of the walk              */
} po_cold_t;

static int po_cold_cb(void *arg, uint8_t trusted, uint8_t is_reserve,
                      uint64_t order, const vdog_catalog_entry_t *entry,
                      uint8_t *stop)
{
    po_cold_t *c = (po_cold_t *)arg;

    (void)stop;
    if (trusted == 0u) {
        /* A line the canonical reader could not trust answers for nothing:
         * a damaged candidate is NEVER promoted (E-6b) and a file that
         * cannot vouch for its own rows can never certify a record either.
         * The reason travels as a verdict, never as an I/O failure.        */
        c->err = (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL;
        *stop = 1u;
        return VDOG_OK;
    }
    c->p->rot_scan_rows++;
    if (c->p->rot_scan_rows == 0u) {
        /* [R1-#8] a wrapped tally is not a tally and certifies nothing      */
        c->err = (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL;
        *stop = 1u;
        return VDOG_OK;
    }
    if (is_reserve == 0u) {
        c->p->rot_last_order = order;
        memcpy(c->p->rot_last_clip_id, entry->clip_id,
               sizeof(c->p->rot_last_clip_id));
    }
    return VDOG_OK;
}

/* One leg of a cold verification. EXACTLY ONE scan pass per settle call
 * [R1-#2]: cfg.scan_lines_budget is a per-call bound, and the parent that
 * re-issued the grant sixty-four times inside one call was not a bounded
 * progress guarantee, it was an unbounded one with a counter on it.
 *
 * Answers:
 *   VDOG_OK + *match = 1   - rows, final clip identity and COMPLETE byte
 *                            consumption all stand behind the record;
 *   VDOG_OK + *match = 0   - the file was JUDGED and disagrees (a scanner
 *                            -114 and a cursor that stopped short of the
 *                            stat'd size are both verdicts here, [R1-#6]/
 *                            [R1-#8], not parks: re-asking a question the
 *                            file has already answered is how a settle
 *                            parks forever);
 *   VDOG_ERR_PRUNER_BUDGET - the grant ran out; resume the SAME scan at the
 *                            same byte on the next call;
 *   VDOG_ERR_PRUNER_CARD   - the card refused to speak.
 * A removal is licensed by *match == 1 and by nothing else. */
static int po_cold_scan(po_act_t *a, uint8_t kind, const char *path,
                        uint64_t size, const po_intent_t *rec,
                        uint8_t *match)
{
    vdog_pruner_t *p = a->p;
    po_cold_t c;
    uint8_t eof = 0u;
    uint32_t ops = 0u;
    const uint64_t want_bytes = (kind == PO_COLD_POST) ? rec->new_bytes
                                                        : rec->pre_bytes;
    const uint64_t want_rows = (kind == PO_COLD_POST) ? rec->new_rows
                                                       : rec->pre_rows;
    int rc;

    *match = 0u;
    if (size != want_bytes) {
        /* [R1-#2] The record is the licence, so the record is the yardstick:
         * every cold verification here judges the file the RECORD signed -
         * the PRE-state file for E-3/E-4/E-6/E-6a, the POST-state journal
         * for the E-3' residue a refused S8 leaves [R2-#4]. A size that is
         * not the signed one is the matrix's "stale (size != the record's)"
         * row: JUDGED, never re-armed. The four-tuple is re-stat'd on every
         * settle entry, so a card that grew a parked scan's file underneath
         * us is caught here rather than answered for by half a tally - and
         * no remembered size can drift from the truth the card just gave.  */
        p->rot_settle_scan = PO_COLD_NONE;
        p->rot_why = (uint8_t)VDOG_PRUNE_OLD_WHY_RESIDUE;
        return VDOG_OK;
    }
    if (p->rot_settle_scan != kind) {
        /* [R1-#2] The armed fact describes the QUESTION, not merely a loop:
         * a different target is a different question, and it is owed an
         * answer from byte 0. Same target, same record, same size: the
         * cursor and the tally are kept and the scan RESUMES.                */
        p->rot_settle_scan = kind;
        p->rot_scan_off = 0ull;
        p->rot_scan_rows = 0u;
        p->rot_last_clip_id[0] = '\0';
        p->rot_last_order = 0ull;
    }
    memset(&c, 0, sizeof(c));
    c.p = p;
    rc = vdog_catalog_scan_lines_from_ops(p->sd, p->cat, path,
                                          &p->rot_scan_off,
                                          p->cfg.scan_lines_budget, &eof,
                                          po_cold_cb, &c, &ops);
    pru_bill_scan_ops(p, ops); /* [R2-#7] a cold leg pays its own walk too   */
    if (c.err != 0 || rc == VDOG_ERR_CAT_SCAN_INCOMPLETE) {
        /* Verdict, not park [R1-#6]: a row the canonical reader could not
         * trust, or a no-newline run the scanner cannot certify inside its
         * bound, means the file is NOT the one the record was written for.
         * Nothing removes anything, and re-arming would only re-buy the
         * same refusal.                                                    */
        p->rot_settle_scan = PO_COLD_NONE;
        p->rot_why = (uint8_t)((c.err != 0) ? c.err :
                               (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL);
        return VDOG_OK;
    }
    if (rc != VDOG_OK) {
        p->rot_settle_scan = PO_COLD_NONE;
        return VDOG_ERR_PRUNER_CARD; /* the card refused the re-ask          */
    }
    if (eof == 0u) {
        return VDOG_ERR_PRUNER_BUDGET; /* resume at the same byte next call  */
    }
    if (p->rot_scan_off != size) {
        /* [R1-#3][R1-#8] The scanner reports EOF when it finds no newline
         * left (vdog_catalog.c:4153): an eof with the cursor BEHIND the
         * stat'd size has not consumed the file, and a part-read file is
         * not a verified file. A torn candidate is never promoted and a
         * torn journal never certifies a token - either way the artifacts
         * stay exactly where they are and the card goes to 1.7's probe.    */
        p->rot_settle_scan = PO_COLD_NONE;
        p->rot_why = (uint8_t)VDOG_PRUNE_OLD_WHY_TORN_TAIL;
        return VDOG_OK;
    }
    if (p->rot_scan_rows != want_rows ||
        (kind != PO_COLD_POST &&
         (p->rot_last_order != rec->last_order ||
          strcmp(p->rot_last_clip_id, rec->last_id) != 0))) {
        /* [R2-#4] POST mode judges what the POST-state file CAN answer:
         * rows and whole-file consumption. The clip-identity tuple is a
         * PRE-state witness the swapped-in file no longer carries (its
         * last line is D-9's reserve row), and demanding it would refuse
         * the one shape the refused-S8 residue can honestly present. */
        p->rot_settle_scan = PO_COLD_NONE;
        p->rot_why = (uint8_t)VDOG_PRUNE_OLD_WHY_RESIDUE; /* JUDGED: a whole,
                                   * readable file that simply is not the
                                   * record's file - damage said nothing,
                                   * and the report must not say more.     */
        return VDOG_OK; /* judged and not the record's file: remove nothing  */
    }
    /* [R4-#1] A MATCH keeps the scan armed: the verified licence is the
     * fact the pending removal stands on, and the removal it licenses may
     * still park on a pre-driver grant. Disarming here made every retry
     * re-buy the whole walk it had already answered (11 faces at E-3's
     * fixture) and re-starve the unlink it was supposed to reach - the
     * settle stalled forever on a legal stat_budget. The armed fact still
     * describes the QUESTION (same target, same record, same size at
     * :1522 and :1536), so the resume re-reads nothing it trusted before:
     * the cursor sits AT the size, the walk meets EOF at once, and the
     * tallies re-answer from what the card already showed. Only a
     * DISARMED question is unasked: every judged-no path above disarms,
     * and settle_done() clears the arm when the licensed work lands.    */
    *match = 1u;
    return VDOG_OK;
}

/* [R1-#7] Remove one cold artifact with the volume PAIR that witnesses its
 * credit: the same pru_read_volume()/pru_derive() bookkeeping S10 runs for
 * the act, applied around THIS unlink, so a settled byte is the card's own
 * answer and never a memory of one. A refused unlink leaves the bytes OWED
 * (reclaim_unreported), and so does a refused re-read - the debt travels,
 * it is never silently zeroed. [R2-#5] [R3-#2] The BEFORE side is a figure
 * THIS call asked for, before its first removal: the settle refreshes the
 * pair BEFORE every unlink - not only when its cache looks empty - and a
 * refresh the card refuses makes that unlink's credit UNREPORTED rather
 * than reporting a difference against a remembered, or stale, figure. */
static int po_cold_unlink(po_act_t *a, vdog_prune_old_report_t *out,
                          const char *path, uint8_t *touched)
{
    vdog_pruner_t *p = a->p;
    uint64_t before;
    uint8_t before_valid;
    int rc;

    if (a->meta_ops >= VDOG_PRUNE_OLD_SETTLE_OPS) {
        return VDOG_ERR_PRUNER_BUDGET; /* the frozen cap parks, ask again    */
    }
    before_valid = 1u;
    /* [R2-#5] [R3-#2] The card is asked BEFORE the unlink can move
     * anything - ALWAYS, not only when the cached figure looks unusable. A
     * stale NONZERO allocated_bytes is exactly as unowned a witness as a
     * remembered zero: whoever answered capacity earlier in this boot (any
     * door, any pass) did not answer for THIS reconcile's before-state, and
     * the difference it leaves behind is a reclaim this call never
     * performed - in E-6a the file under judgement may not even stand, so
     * the unlink removes nothing and the "credit" is pure drift between two
     * unrelated moments. A refresh the card refuses is decided before the
     * first destructive call too: no witness, no claim - what moves under
     * an unwitnessed window travels as owed (reclaim_unreported), never as
     * reclaimed. */
    if (pru_read_volume(p) != VDOG_OK || pru_derive(p) != VDOG_OK) {
        before_valid = 0u; /* the before side has no witness: whatever
                            * moves below is owed, never claimed             */
    }
    before = p->allocated_bytes;
    rc = po_remove(a, path);
    if (rc == VDOG_ERR_PRUNER_BUDGET) {
        /* [R4-#1] A refusal BEFORE the driver saw the unlink is a grant
         * park, not a card fault and not a debt: nothing was removed, so
         * nothing is owed a credit (reclaim_unreported would report bytes
         * this call never freed), and turning it into CARD made the settle
         * answer a verdict a legal stat_budget has only postponed. BUDGET
         * travels unchanged - the matched scan stays armed at :1599's
         * rule, and the next call re-answers the licence at the cursor
         * and attempts THIS unlink again.                                   */
        return VDOG_ERR_PRUNER_BUDGET;
    }
    if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
        out->reclaim_unreported = 1u; /* the card refused the removal: the
                                       * bytes stay owed, not reclaimed       */
        return VDOG_ERR_PRUNER_CARD;
    }
    *touched = 1u;
    if (before_valid == 0u || pru_read_volume(p) != VDOG_OK ||
        pru_derive(p) != VDOG_OK) {
        out->reclaim_unreported = 1u; /* moved, but nobody witnessed it       */
    } else {
        out->bytes_reclaimed +=
            pru_sub_saturating(before, p->allocated_bytes);
    }
    return VDOG_OK;
}

/* ---------------------------------------------------- the act's S1 leg (S1) */

/* One build leg: stream the journal into the scratch under the line grant,
 * put the handle down, and translate what the walk saw into a published
 * verdict. Answers VDOG_OK + *done = 1 at the journal's EOF (with D-9's tail
 * row landed), VDOG_OK + *done = 0 when a budget parked it, or the refusal. */
static void po_reset_build(vdog_pruner_t *p); /* [R2-#6] the vanished-scratch
                                                * restart needs it before its
                                                * home below                  */

static int po_build(vdog_pruner_t *p, po_act_t *a, uint8_t *done)
{
    po_walk_t w;
    uint8_t put_refused; /* [T-D2] the put-down itself was refused          */
    int rc;

    (void)p; /* the act owns the instance; the signature keeps this phase's
              * shape uniform with po_verify()'s [R1-#9]                    */
    *done = 0u;
    memset(&w, 0, sizeof(w));
    w.p = p;
    w.b = &a->b;
    w.a = a;
    w.verify = 0u;

    rc = po_scratch_open(&w, a->tp);
    if (rc == VDOG_ERR_PRUNER_BUDGET) {
        /* Nothing was asked of the card and no handle exists: an ordinary
         * park, answered with no reason, exactly like a walk that ran out of
         * grant [R1-#9].                                                     */
        po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD, VDOG_PRUNE_OLD_WHY_NONE);
        return VDOG_ERR_PRUNER_BUDGET;
    }
    if (rc != VDOG_OK) {
        if (rc == VDOG_ERR_PRUNER_GONE) {
            /* [R2-#6] The scratch vanished behind a parked build (1.7's
             * junk sweep, or a card that lost it). §4.8's rule is plain: a
             * file we no longer recognise is never silently continued - the
             * cursor, the witnesses and the arm all go, the phase returns to
             * IDLE, and the NEXT call starts the act from truth with a fresh
             * S1 stat. Answering BUDGET with no reason tells the caller this
             * was no verdict, only a restart nobody asked for; the card was
             * asked one honest question (does the scratch stand) and it
             * answered. */
            po_reset_build(p);
            p->rot_armed = 0u;
            p->rot_verify_armed = 0u;
            po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD, VDOG_PRUNE_OLD_WHY_NONE);
            p->rot_phase = VDOG_PRUNE_OLD_IDLE;
            return VDOG_ERR_PRUNER_BUDGET;
        }
        po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD, VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        return (rc == VDOG_ERR_PRUNER_GONE) ? VDOG_ERR_PRUNER_GONE
                                            : VDOG_ERR_PRUNER_CARD;
    }
    rc = po_walk(&w, a->jp, p->cfg.scan_lines_budget, done);
    put_refused = 0u;
    {
        /* [R1-#9] the put-down is paid for BEFORE any verdict travels.    */
        const int put = po_scratch_put_down(&w);

        if (put != VDOG_OK) {
            /* [R1-#4 / T-D2] The two faces of putting the scratch down are
             * asked apart (§5.3) and this is the answer BOTH get: whatever
             * the walk decided, a scratch whose flush or close the card
             * refused is not a build a later call may append to. A resume
             * seeks to `rot_scratch_bytes` and writes there
             * (po_scratch_open), which is only sound while those bytes are
             * COMMITTED - and a refused flush never committed them, while a
             * refused close has already invalidated the slot that would have
             * told us so (vdog_sd.c:1981). The bytes therefore answer for
             * nothing and the attempt is retired below, exactly like every
             * other build refusal; only the walk's OWN card refusal - with
             * the handle honestly put down - stays a scratch worth resuming. */
            put_refused = 1u;
            if (rc == VDOG_OK) {
                rc = put;
            }
        }
    }
    if (rc != VDOG_OK && w.err == 0) {
        /* Nothing of ours decided this: the scanner could not certify what
         * it read, or the card refused a re-ask mid-act. [R2-#6] Mirroring
         * the verify leg, the scanner's -114 SCAN_INCOMPLETE (a bounded walk
         * that could not reach its boundary) is a STATE answer naming the
         * torn tail - the same §5.5 shape the cursor check answers - and NOT
         * a card fault: blaming a rotating card for a boundary this unit
         * could not cross is how the wrong door gets watched.               */
        if (rc == VDOG_ERR_PRUNER_STATE) {
            po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD,
                    VDOG_PRUNE_OLD_WHY_TORN_TAIL);
        } else {
            po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD,
                    VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        }
        if (put_refused != 0u) {
            po_discard(a, a->tp, NULL); /* mark FIRST, then retire [R1-#9]   */
        }
        return rc;
    }
    if (w.err == (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL) {
        /* [R2-#6] A row the scanner DELIVERED is a whole, newline-terminated
         * line - that is vdog_catalog_scan_lines_from()'s contract: a final
         * line WITHOUT its newline is never consumed and never handed to the
         * callback. So an untrusted row that reached us is damage on its own
         * bytes, whatever the file's last byte happens to be, and the old
         * po_tail_terminated() probe (a) re-read the journal for a question
         * the delivery had already answered, (b) was billed outside every
         * ledger, and (c) could pardon real damage whenever an unrelated
         * unterminated tail sat behind it. The torn tail keeps its own,
         * honest door: the cursor check below catches a walk that claims EOF
         * short of the S1 size, and a row still being composed never
         * reaches a callback at all. Repairing true damage is 1.7's, never
         * this unit's (D-8).                                                 */
        po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD,
                VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL);
        po_discard(a, a->tp, NULL);
        return VDOG_ERR_PRUNER_STATE;
    }
    if (w.err != 0) {
        po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD, (vdog_prune_old_why_t)w.err);
        po_discard(a, a->tp, NULL);
        /* [R1-#10 / T-B7] A protected-claim refusal is NOT a card fault: the
         * card answered, and answered truly ("nothing is allocated behind this
         * row") - it is THIS module's own claim (a pin, a lease, the writer's
         * active clip) that makes dropping the row a lie and keeping it a
         * bigger one. It therefore travels with the same face the §4.5 gate
         * uses when it refuses an act beside a live claim, so a host can tell
         * "the card would not speak" (-152) from "we hold this clip back"
         * (-151) without parsing a report. Nothing else about a build refusal
         * changes family: what the card refused stays a card fault.          */
        return (w.err == (int)VDOG_PRUNE_OLD_WHY_PROTECTED)
            ? VDOG_ERR_PRUNER_PROTECTED : VDOG_ERR_PRUNER_CARD;
    }
    if (*done == 0u) {
        /* Parked mid-build. The scratch and the cursor stay exactly as they
         * are - that is the whole resume story - and the handle is closed. */
        po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD, VDOG_PRUNE_OLD_WHY_NONE);
        return VDOG_ERR_PRUNER_BUDGET;
    }
    /* D-9's one trailing reserve row, after the journal's own EOF and inside
     * the SAME per-call emission cap (§4.7). [R3-#5] The spent count is
     * RETAINED, not reset: w.emitted is the call's emission account, and the
     * tail row is an emission like any other. Zeroing it here handed the
     * tail a second allowance - a last source row that consumed
     * old_lines_per_call left the call one line from its cap, and owing a
     * trailing watermark then wrote cap+1 rows in one call. The tail now
     * parks (po_tail_reserve()'s own cap check answers BUDGET, arms kept,
     * cursor intact) and the NEXT call lands it before anything commits. */
    if (p->rot_tail_done == 0u) {
        rc = po_scratch_open(&w, a->tp);
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD,
                    VDOG_PRUNE_OLD_WHY_NONE);
            return VDOG_ERR_PRUNER_BUDGET;
        }
        if (rc != VDOG_OK) {
            po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD,
                    VDOG_PRUNE_OLD_WHY_CARD_FAULT);
            return VDOG_ERR_PRUNER_CARD;
        }
        rc = po_tail_reserve(&w, a->tp);
        {
            const int put = po_scratch_put_down(&w);

            if (rc == VDOG_OK) {
                rc = put;
            }
        }
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD, VDOG_PRUNE_OLD_WHY_NONE);
            return VDOG_ERR_PRUNER_BUDGET;
        }
        if (rc != VDOG_OK) {
            po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD,
                    VDOG_PRUNE_OLD_WHY_CARD_FAULT);
            po_discard(a, a->tp, NULL);
            return VDOG_ERR_PRUNER_CARD;
        }
    }
    /* A build that kept NOTHING is not a compaction, it is a wipe: publishing
     * an empty journal over a card that still holds clips would leave the
     * rebuild as the only way back. Refuse and try again with fresh eyes. */
    /* An unterminated final line is a PAUSE, never a consumption (§5.5, and
     * 1.7's rule for the same shape): the scanner reads whole lines and stops
     * short of a tail that has no newline, so a walk that claims EOF with the
     * cursor behind the size it stat'd at S1 has left the writer's in-flight
     * line unread. The next append may make that line legal, so this unit
     * copies nothing past it, truncates nothing, and asks again. It is checked
     * here, at the completed walk, and not only on the untrusted-row branch
     * above: a partial line the canonical reader cannot even deliver is still
     * a partial line. */
    if (*done != 0u && p->rot_scan_off < p->rot_src_size) {
        po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD, VDOG_PRUNE_OLD_WHY_TORN_TAIL);
        po_discard(a, a->tp, NULL);
        return VDOG_ERR_PRUNER_BUDGET;
    }
    if (p->rot_new_clip_rows == 0ull) {
        /* Nothing was kept. Two very different worlds say that, and only one
         * of them is a wipe. The eviction pass's OWN pricing is the witness
         * that decides: the trigger gate already demanded accounting_valid,
         * so rolling_bytes is a fresh card answer, not a remembered figure. */
        const uint64_t seen = (p->rot_pre_rows >= p->rot_res_rows) ?
            (p->rot_pre_rows - p->rot_res_rows) : 0ull;

        if (seen == 0ull) {
            /* A ledger with no clip row at all contradicts the trigger that
             * sent us here (dead_rows >= 64 named rows to drop): the file is
             * not what the accounting said it was. Publish nothing. */
            po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD,
                    VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL);
        po_discard(a, a->tp, NULL);
            return VDOG_ERR_PRUNER_STATE;
        }
        if (p->rolling_bytes != 0ull) {
            /* The card still stands behind clips this ledger named and the
             * build kept none of them: that is a wipe, not a compaction, and
             * an empty journal over a live card would leave 1.7's rebuild as
             * the only way back. Refuse and let the next pass re-derive.    */
            po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD,
                    VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL);
        po_discard(a, a->tp, NULL);
            return VDOG_ERR_PRUNER_STATE;
        }
        /* Every clip row the journal named is one the card denies, and it
         * prices nothing: dropping all of them IS the compaction this stage
         * exists for, and the single trailing reserve row (D-9) is all the
         * ledger owes. */
    }
    return VDOG_OK;
}

/* ------------------------------------------- the act's verify + commit legs */

/* S2 + S3: re-read the scratch THROUGH THE DRIVER, re-prove every row it holds
 * (the leg that makes Q8's dropped post-swap verify honest: by the time the
 * rename lands the bytes are already known), and refuse the whole swap if the
 * journal moved underneath the build. On exit *new_bytes is the size the
 * driver itself reports for the scratch. */
static int po_verify(vdog_pruner_t *p, po_act_t *a, uint64_t *new_bytes)
{
    po_walk_t w;
    uint8_t done = 0u;
    uint32_t grant;
    int rc;

    memset(&w, 0, sizeof(w));
    w.p = p;
    w.b = &a->b;
    w.a = a;
    w.verify = 1u;
    if (p->rot_verify_armed == 0u) {
        /* FRESH leg: the scan starts at byte 0 and its witnesses start empty.
         * [R1-#2] A RESUMED leg keeps the cursor AND the witnesses exactly as
         * the parked call left them. Re-zeroing the cursor made every retry
         * re-walk the scratch from its first byte and re-charge the grant;
         * re-zeroing the counters made a verification that parked halfway
         * unable to answer its own row count, so it could only park again -
         * forever - on any scratch big enough to need a second call.       */
        p->rot_verify_armed = 1u;
        p->rot_scan_off = 0ull;
        p->rot_scan_rows = 0u;
        p->rot_cur_res = 0u;
        p->rot_cur_after_res = 0u;
    }
    /* [R2-#3] ONE line grant per CALL, not one per leg: the build of THIS
     * call already consumed part of cfg.scan_lines_budget, and handing the
     * verify leg a second full grant would have made a single compact() pay
     * for two bounded walks while the ledger behind it funded one. A verify
     * that enters with nothing left parks with no reason BEFORE the card is
     * asked - the same honest park every other refusal-less stop gives - and
     * the next call, with a fresh grant in a fresh act struct, resumes the
     * leg from its parked cursor and witnesses.                            */
    grant = p->cfg.scan_lines_budget;
    if (grant <= a->lines_spent) {
        po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                VDOG_PRUNE_OLD_WHY_NONE);
        return VDOG_ERR_PRUNER_BUDGET;
    }
    grant -= a->lines_spent;
    rc = po_walk(&w, a->tp, grant, &done);
    {
        const int put = po_scratch_put_down(&w);

        if (rc == VDOG_OK) {
            rc = put;
        }
    }
    if (rc != VDOG_OK && w.err == 0) {
        /* [R1-#8] The scanner's own answer, told apart rather than flattened:
         * -114 SCAN_INCOMPLETE (the walk could not certify what it read) is a
         * STATE answer naming a torn tail; anything else the driver said is a
         * card fault naming the driver's code. Saying "card fault" over a
         * scan that simply could not finish is how a rotating card gets
         * blamed for a boundary we failed to cross.                        */
        if (rc == VDOG_ERR_PRUNER_STATE) {
            po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                    VDOG_PRUNE_OLD_WHY_TORN_TAIL);
        } else {
            po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                    VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        }
        return rc;
    }
    if (w.err == (int)VDOG_PRUNE_OLD_WHY_CARD_FAULT) {
        /* A card I/O fault during verification is not journal damage: the
         * scratch is preserved (§4.9) for the settle / a fresh attempt and
         * the card, not the row, is blamed. */
        po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        return VDOG_ERR_PRUNER_CARD;
    }
    if (w.err != 0 ||
        (done != 0u && p->rot_scan_rows != p->rot_new_clip_rows) ||
        (done != 0u && p->rot_cur_res !=
         ((p->rot_tail_done != 0u) ? 1u : 0u)) ||
        p->rot_cur_after_res != 0u) {
        /* [R1-#3] The WHOLE tuple D-9 promises is checked here, not a subset:
         * the clip-row count is what the build claims to have written, the
         * reserve-row count is exactly the one trailing line D-9 allows (and
         * zero when the build owed none), and nothing may land after that
         * line. [R1-#2] The counts are the instance's, so a verification that
         * spanned a park still owns the evidence it gathered. Our own output
         * is not what we wrote, or a clip went between the build and the
         * verify: discard, refuse, let the next pass decide. Checked BEFORE
         * the resume question: a row our own reader could not trust is a
         * verdict, not a park, and a park here would be an infinite one.   */
        po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                (vdog_prune_old_why_t)((w.err != 0) ? w.err :
                                      (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL));
        po_discard(a, a->tp, NULL);
        p->rot_verify_armed = 0u; /* the leg is over; its evidence goes too  */
        return VDOG_ERR_PRUNER_STATE;
    }
    if (done == 0u) {
        po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                VDOG_PRUNE_OLD_WHY_NONE);
        return VDOG_ERR_PRUNER_BUDGET;
    }
    rc = po_scratch_size(a, a->tp, new_bytes);
    if (rc == VDOG_ERR_PRUNER_BUDGET) {
        /* the ledger said no before the card was asked: an honest park     */
        po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                VDOG_PRUNE_OLD_WHY_BUDGET);
        return rc;
    }
    if (rc != VDOG_OK) {
        /* [R1-#9] The size question is a metered stat now: when the LEDGER
         * says no the card was never asked, and that is a park the next call
         * can answer - not a fault to blame the card for.                  */
        po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                (rc == VDOG_ERR_PRUNER_BUDGET) ?
                    VDOG_PRUNE_OLD_WHY_BUDGET : VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        return rc;
    }
    if (*new_bytes != p->rot_scratch_bytes) {
        po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        po_discard(a, a->tp, NULL);
        p->rot_verify_armed = 0u;
        return VDOG_ERR_PRUNER_CARD;
    }
    if (p->rot_scan_off != *new_bytes) {
        /* [R1-#8] The scanner answered "end of file" WITHOUT having consumed
         * every byte: vdog_catalog_scan_lines_from() reports EOF when it
         * finds no newline left, so a torn final line ends a walk whose
         * cursor is still short of the size. A scratch whose verified prefix
         * is not its whole length has never been verified, and nothing may
         * be renamed on the strength of it.                                */
        po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                VDOG_PRUNE_OLD_WHY_TORN_TAIL);
        po_discard(a, a->tp, NULL);
        p->rot_verify_armed = 0u;
        return VDOG_ERR_PRUNER_STATE;
    }
    /* S3: the journal must still be the file the build read. A journal that
     * grew (an append landed behind us) or vanished makes the scratch a
     * derivation from a state that no longer exists. */
    {
        uint8_t ex = 0u;
        uint8_t dir = 0u;
        uint64_t now = 0ull;

        rc = po_stat_of(a, a->jp, &ex, &dir, &now);
        if (rc != VDOG_OK) {
            po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                    (rc == VDOG_ERR_PRUNER_BUDGET)
                        ? VDOG_PRUNE_OLD_WHY_BUDGET
                        : VDOG_PRUNE_OLD_WHY_CARD_FAULT);
            return (rc == VDOG_ERR_PRUNER_BUDGET) ? rc : VDOG_ERR_PRUNER_CARD;
        }
        if (ex == 0u) {
            /* The settle owns this state; the scratch is left alone because
             * its removal is licensed only while the journal stands. */
            p->rot_settled = 0u;
            p->rot_phase = VDOG_PRUNE_OLD_IDLE;
            po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                    VDOG_PRUNE_OLD_WHY_RESIDUE);
            return VDOG_ERR_PRUNER_GONE;
        }
        if (now != p->rot_src_size) {
            po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                    VDOG_PRUNE_OLD_WHY_TORN_TAIL);
            po_discard(a, a->tp, NULL);
            p->rot_verify_armed = 0u;
            return VDOG_ERR_PRUNER_BUDGET;
        }
    }
    /* [R2-#3] The scratch has now been re-proven THROUGH THE DRIVER at its
     * exact recorded size, over a journal the S3 re-ask just confirmed has
     * not moved: that is the witness the commit-retry leg re-enters on. A
     * pre-S4 park (the §4.7 funding check refusing BEFORE the token exists)
     * is a park like any other - the card was asked nothing of the swap -
     * and the next call must not re-walk the build or re-verify bytes it has
     * this very answer for. It re-asks the journal question only.          */
    p->rot_verified = 1u;
    return VDOG_OK;
}

/* S4..S9, in ONE latch section (Q8). The record goes down FIRST, with both
 * durability answers OK, because it is the token that licenses every later
 * removal; then the two renames in the ONLY order vdog_sd_rename() permits
 * (D-4: a rename onto an existing name is refused with EXISTS, so the journal
 * moves aside before the swap lands); then the unlink; then the token LAST. */
static int po_commit(vdog_pruner_t *p, po_act_t *a, uint64_t new_bytes)
{
    /* §4.7's promise, checked rather than intended: the whole of S4..S9 runs
     * inside ONE latch section, so the metadata it is going to ask for has
     * to be reservable NOW, before the first byte of the token is written.
     * Eight is the plan's figure (two opens, two writes, two closes, two
     * renames); two more cover the token's own removal and the `.old`'s
     * unlink, which are part of the same section. A section that cannot be
     * funded in one go is refused BEFORE anything is created, so it can
     * never be observed half-done by the next call or by the boot settle. */
    char ip[VDOG_SD_PATH_MAX + 1u];
    int rc;

    /* [R2-#3] The phase is stamped BEFORE the funding question, not after:
     * this park really does stand at S4 with a built and verified scratch
     * behind it, and the resume predicate reads rot_phase to decide what a
     * parked act owes. A park that left the phase naming VERIFY_SCRATCH had
     * the next call re-walk the scratch it had just proven, which is the
     * repeated verification this finding retired.                            */
    p->rot_phase = VDOG_PRUNE_OLD_COMMIT;
    /* [R3-#1] BOTH ledgers must fund the section before its first byte, not
     * just this leg's own page. a->b.stats_left is the budget THIS call
     * started; p->stats_lease/p->stats_spent is the grant the whole call is
     * running under (the same pair pru_stat()/pru_remove()/pru_rename()
     * consult face by face, via pru_lease_allows()). A resumed final
     * verification arrives here with its local page nearly full but its
     * call-wide balance nearly spent - the walk and the driver re-proofs
     * charged it, not this leg - so checking the page alone let the gate
     * promise the very faces the next pru_* call would refuse: the swap
     * would open mid-section, past the point of no return. The call-wide
     * reserve mirrors the face rule exactly: a lease of 0 means no door
     * opened one, and only the section's own bound applies. What this gate
     * reserves is the latched S4..S9 section's own COMMIT_OPS faces; the
     * resume leg's source/scratch re-asks are funded from the same
     * call-wide balance and each answers BUDGET (a park, arms kept) BEFORE
     * its driver call, so no face is ever asked past the grant - only the
     * SECTION may never start and strand.                                   */
    if (a->b.stats_left < VDOG_PRUNE_OLD_COMMIT_OPS ||
        (p->stats_lease != 0u &&
         p->stats_spent + VDOG_PRUNE_OLD_COMMIT_OPS > p->stats_lease)) {
        po_mark(p, a->out, VDOG_PRUNE_OLD_COMMIT, VDOG_PRUNE_OLD_WHY_NONE);
        return VDOG_ERR_PRUNER_BUDGET;
    }
    if (po_path(p, PO_INTENT, ip, sizeof(ip)) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    rc = po_intent_write(a, new_bytes);
    if (rc != VDOG_OK) {
        /* Nothing has moved: the scratch is this unit's own to clear, and the
         * journal never left its name. */
        po_mark(p, a->out, VDOG_PRUNE_OLD_COMMIT,
                VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        po_discard(a, a->tp, ip);
        return rc;
    }
    rc = po_rename(a, a->jp, a->op);
    if (rc != VDOG_OK) {
        /* The journal never moved. The scratch and the token are left for the
         * settle, which reads the four-tuple rather than trusting what this
        * call remembers (§4.9: a refusal at or after S4 leaves the record). */
        p->rot_settled = 0u;
        po_mark(p, a->out, VDOG_PRUNE_OLD_COMMIT,
                VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        return VDOG_ERR_PRUNER_CARD;
    }
    rc = po_rename(a, a->tp, a->jp);
    if (rc != VDOG_OK) {
        /* One in-call recovery, and only this one: promote the file that is
         * already on the card back into place, so the journal is never left
         * absent because of a swap the driver refused. If THAT fails too the
         * card is in E-6a and the settle - not this call - decides. */
        if (po_rename(a, a->op, a->jp) == VDOG_OK) {
            p->rot_settled = 0u;
            po_mark(p, a->out, VDOG_PRUNE_OLD_COMMIT,
                    VDOG_PRUNE_OLD_WHY_CARD_FAULT);
            return VDOG_ERR_PRUNER_CARD;
        }
        p->rot_settled = 0u;
        po_mark(p, a->out, VDOG_PRUNE_OLD_COMMIT, VDOG_PRUNE_OLD_WHY_FAULT);
        return VDOG_ERR_PRUNER_CARD;
    }
    /* S7: retire the swap file. Its clusters are the act's real reclamation,
     * and S10's NET window is what reports them. */
    rc = po_remove(a, a->op);
    if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
        /* E-11: the swap landed, the unlink did not. The token STAYS - it is
         * the only thing that makes the leftover decidable - and the bytes are
         * recorded as owed, never as reclaimed. */
        a->out->reclaim_unreported = 1u;
        p->rot_settled = 0u;
        po_mark(p, a->out, VDOG_PRUNE_OLD_COMMIT, VDOG_PRUNE_OLD_WHY_RESIDUE);
        return VDOG_ERR_PRUNER_CARD;
    }
    /* S8: retire the token, and only now: the work it licensed has answered.
     * [R1-#5] The answer is SURFACED, never swallowed. A token the card would
     * not remove is a licence that outlived its work, so the act reports
     * itself NOT settled and the next settle asks the four questions again,
     * instead of a report telling the caller nothing is outstanding.        */
    if (po_remove_ok(a, ip) != VDOG_OK) {
        p->rot_settled = 0u;
        p->rot_settle_scan = PO_COLD_NONE;
        a->token_left = 1u;    /* [R1-#5] the completion block must see this  */
        a->out->reclaim_unreported = 1u; /* something is owed (§5.4)         */
        po_mark(p, a->out, VDOG_PRUNE_OLD_COMMIT, VDOG_PRUNE_OLD_WHY_RESIDUE);
    }
    return VDOG_OK;
}

/* ---------------------------------------------- the act's own context bits */

/* Derive every artifact path ONCE per call, through the catalog's ONE
 * derivation (the pruner's pru_path()), so the card's recording gate judges
 * the result exactly as it judges the eviction pass's and nothing in this file
 * ever hand-builds a journal-class name. */
/* The three names every phase of one act can need at once live in the act's
 * own context. The intent's name is deliberately NOT one of them: it is asked
 * for only by po_intent_write(), which already derives it itself, by po_commit
 * and by the settle - never while the build callback is on the stack - so
 * keeping it out of po_act_t is what §8's frame budget buys without giving up
 * a single derivation (§3.5: no name in this file is ever hand-built). */
static int po_paths(vdog_pruner_t *p, po_act_t *a)
{
    return (po_path(p, PO_JOURNAL, a->jp, sizeof(a->jp)) == 0 &&
            po_path(p, PO_OLD, a->op, sizeof(a->op)) == 0 &&
            po_path(p, PO_SCRATCH, a->tp, sizeof(a->tp)) == 0) ? 0 : -1;
}

/* Let go of one rotation's build/verify state. Called on a fresh start (so a
 * stale cursor from a discarded attempt can never be resumed) and on the
 * retiring call. The settle's cursor lives in the same field and is cleared by
 * the settle itself, because the two never run in one call. */
static void po_reset_build(vdog_pruner_t *p)
{
    p->rot_scan_off = 0ull;
    p->rot_scratch_bytes = 0ull;
    p->rot_src_size = 0ull;
    p->rot_pre_rows = 0u;
    p->rot_new_clip_rows = 0u;
    p->rot_res_rows = 0u;
    p->rot_max_seen_order = 0ull; /* [R1-#1] fresh act, fresh watermark      */
    p->rot_seen_any = 0u; /* [R2-#1] owed-ness is judged from all three      */
    p->rot_kept_any = 0u; /* witnesses together: a fresh act owns none of     */
    p->rot_verified = 0u; /* [R2-#3] and no verified leg to retry from       */
    p->rot_scan_rows = 0u;     /* [R1-#2] a fresh act owns no scan evidence  */
    p->rot_cur_after_res = 0u;
    p->rot_verify_armed = 0u;
    p->rot_armed = 0u; /* [R2-#2] the arm is earned only after the S1 stat
                        * answers: no reset path may leave it standing       */
    p->rot_max_kept_order = 0ull;
    p->rot_tail_done = 0u;
    p->rot_last_clip_id[0] = '\0';
    p->rot_last_order = 0ull;
}

/* ------------------------------------------------------ the rotation entry */

/* The rotation act. The caller (vdog_pruner_compact) already holds the
 * pruner's section, so the gate, the build, the verify and the commit all run
 * inside ONE latch (§4.6). Every parked return leaves ZERO open handles, a
 * durable scratch, and the cursor in p->rot_scan_off. */
int vdog_prune_old_run(vdog_pruner_t *p, vdog_prune_old_report_t *out)
{
    po_act_t a;
    uint64_t new_bytes = 0ull;
    uint64_t before_bytes;
    uint8_t done = 0u;
    uint8_t retry_commit = 0u; /* [R2-#3] commit-park re-entry marker      */
    vdog_prune_old_why_t why = VDOG_PRUNE_OLD_WHY_NONE;
    int fresh;
    int rc;

    if (p == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    memset(&a, 0, sizeof(a));
    a.p = p;
    a.out = out;
    if (po_paths(p, &a) != 0) {
        po_mark(p, out, VDOG_PRUNE_OLD_IDLE, VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        return VDOG_ERR_PRUNER_RANGE;
    }
    /* S0: the gate - all RAM, not one driver op (§4.5) - and the pre-act
     * ledger snapshot that makes S10's credit an honest NET figure. */
    rc = po_gate(p, &why);
    if (rc != VDOG_OK) {
        po_mark(p, out, (vdog_prune_old_phase_t)p->rot_phase, why);
        return rc;
    }
    before_bytes = p->journal_bytes;

    /* A fresh act begins its own cursor; a resumed one keeps the instance's
     * (§4.8), which is what lets a build span calls and a reboot. [R2-#3] A
     * COMMIT-phase act the arms still own is ALSO a resume: the only way to
     * reach that state is po_commit()'s pre-S4 funding check refusing BEFORE
     * the token exists - a park where the card was asked nothing of the swap
     * - and the next call continues from the verified scratch instead of
     * rebuilding and re-verifying what this act has already proven. An act
     * whose arms are down is retired whatever its phase letter says, and the
     * settle owns it.                                                        */
    fresh = (p->rot_armed == 0u ||
             (p->rot_phase != VDOG_PRUNE_OLD_BUILD &&
              p->rot_phase != VDOG_PRUNE_OLD_VERIFY_SCRATCH &&
              p->rot_phase != VDOG_PRUNE_OLD_COMMIT)) ? 1 : 0;
    if (fresh != 0) {
        /* [R1-#7] The credit window's BEFORE side is a card figure, so the
         * card is asked for it HERE, before a single byte of scratch exists:
         * pru_read_volume() refreshes total/free and pru_derive() is the ONE
         * writer of allocated_bytes (§4.1). Taking the snapshot off a figure
         * the last eviction pass happened to derive makes S10's NET reclaim
         * a difference between two unrelated moments, and the scratch this
         * act itself allocated would then read as reclaimed space. A refresh
         * that the card refuses is a refusal of the act with NOTHING created
         * yet - never an act measured against a stale baseline.            */
        if (pru_read_volume(p) != VDOG_OK || pru_derive(p) != VDOG_OK) {
            po_mark(p, out, VDOG_PRUNE_OLD_IDLE,
                    VDOG_PRUNE_OLD_WHY_NOT_QUALIFIED);
            return VDOG_ERR_PRUNER_NO_CAPACITY;
        }
        p->rot_pre_alloc = p->allocated_bytes;
    }
    pru_budget_start(p, &a.b);
    if (fresh != 0) {
        po_reset_build(p);
        p->rot_phase = VDOG_PRUNE_OLD_BUILD;
        {
            uint8_t ex = 0u;
            uint8_t dir = 0u;

            /* [R2-#2] The arm is EARNED, not assumed. It used to be raised
             * before the S1 source stat: a call refused THERE (ledger BUDGET
             * or card) left rot_armed == 1 over a phase that had never read
             * one byte, so the next compact() believed it was RESUMING an act
             * that had never begun, skipped the fresh-entry block, and walked
             * a journal whose rot_src_size was zero. The door also stayed
             * locked against the settle for an act that owed it nothing.   */
            rc = po_stat_of(&a, a.jp, &ex, &dir, &p->rot_src_size);
            if (rc != VDOG_OK) {
                po_mark(p, out, VDOG_PRUNE_OLD_BUILD,
                        (rc == VDOG_ERR_PRUNER_BUDGET)
                            ? VDOG_PRUNE_OLD_WHY_BUDGET
                            : VDOG_PRUNE_OLD_WHY_CARD_FAULT);
                p->rot_phase = VDOG_PRUNE_OLD_IDLE; /* nothing was armed      */
                return (rc == VDOG_ERR_PRUNER_BUDGET) ? rc
                                                      : VDOG_ERR_PRUNER_CARD;
            }
            if (ex == 0u || dir != 0u) {
                p->rot_settled = 0u;
                po_mark(p, out, VDOG_PRUNE_OLD_BUILD,
                        VDOG_PRUNE_OLD_WHY_RESIDUE);
                return VDOG_ERR_PRUNER_GONE;
            }
            p->rot_armed = 1u; /* [R2-#2] the card has answered: the act
                                * exists from this byte onward               */
            /* rot_src_size IS the intent's pre_bytes: the size the S1 stat
             * answered, held once, restated by the token and re-checked at S3
             * from the same field (one fact, one witness). */
        }
    }
    if (fresh == 0 && p->rot_phase != VDOG_PRUNE_OLD_COMMIT) {
        uint8_t ex = 0u;
        uint8_t dir = 0u;
        uint64_t now = 0ull;

        /* [R2-#6] §4.8's inter-call re-check on the RESUME side (verdict
         * M1-4): an act that parked between calls must ask whether the
         * journal it is deriving from still has the size its S1 answered
         * BEFORE it writes another scratch byte. The verify leg's own S3
         * re-ask lands too late for a build resume: by then this call has
         * already appended rows derived from lines that may no longer
         * exist. A ledger refusal parks (the card was asked nothing); a
         * card refusal ENDS the act with every artifact in place for the
         * settle, exactly as §4.9 pins; and a journal that moved retires
         * the scratch and the cursor so the next call starts from truth
         * rather than publishing a build of a file that has changed.      */
        rc = po_stat_of(&a, a.jp, &ex, &dir, &now);
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            po_mark(p, out, (vdog_prune_old_phase_t)p->rot_phase,
                    VDOG_PRUNE_OLD_WHY_NONE);
            return VDOG_ERR_PRUNER_BUDGET;
        }
        if (rc != VDOG_OK) {
            po_mark(p, out, (vdog_prune_old_phase_t)p->rot_phase,
                    VDOG_PRUNE_OLD_WHY_CARD_FAULT);
            p->rot_armed = 0u;
            p->rot_verify_armed = 0u;
            return VDOG_ERR_PRUNER_CARD;
        }
        if (ex == 0u || dir != 0u) {
            /* The settle owns a vanished journal; the scratch stays for its
             * four questions, exactly as the fresh entry answers the same
             * shape.                                                         */
            p->rot_settled = 0u;
            po_mark(p, out, (vdog_prune_old_phase_t)p->rot_phase,
                    VDOG_PRUNE_OLD_WHY_RESIDUE);
            p->rot_armed = 0u;
            p->rot_verify_armed = 0u;
            return VDOG_ERR_PRUNER_GONE;
        }
        if (now != p->rot_src_size) {
            po_mark(p, out, VDOG_PRUNE_OLD_IDLE,
                    VDOG_PRUNE_OLD_WHY_TORN_TAIL);
            po_discard(&a, a.tp, NULL); /* puts the phase IDLE, drops armed  */
            p->rot_verify_armed = 0u;
            po_reset_build(p);
            return VDOG_ERR_PRUNER_BUDGET;
        }
    }
    if (p->rot_phase == VDOG_PRUNE_OLD_COMMIT && p->rot_verified != 0u) {
        uint8_t ex = 0u;
        uint8_t dir = 0u;
        uint64_t now = 0ull;

        /* [R2-#3] Re-entry after po_commit()'s pre-S4 funding park: the
         * token does not exist, nothing has been renamed, the card has been
         * asked NOTHING of the swap - so this is a park like every other,
         * not an attempted S4. The build and the verify this act already
         * proved (rot_verified IS that answer, stamped on the driver-read
         * re-proof at the scratch's exact size) are not re-paid for; the
         * ONE question the park may not skip is the journal's, because a
         * scratch derived from a state that no longer stands may not be
         * renamed whatever its own bytes say. new_bytes comes from the
         * scratch size the verify leg confirmed against the driver, which
         * is the figure the intent is about to sign.                        */
        rc = po_stat_of(&a, a.jp, &ex, &dir, &now);
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            po_mark(p, out, VDOG_PRUNE_OLD_COMMIT, VDOG_PRUNE_OLD_WHY_NONE);
            return VDOG_ERR_PRUNER_BUDGET;
        }
        if (rc != VDOG_OK) {
            po_mark(p, out, VDOG_PRUNE_OLD_COMMIT,
                    VDOG_PRUNE_OLD_WHY_CARD_FAULT);
            p->rot_armed = 0u;
            p->rot_verify_armed = 0u;
            return VDOG_ERR_PRUNER_CARD;
        }
        if (ex == 0u || dir != 0u) {
            p->rot_settled = 0u;
            po_mark(p, out, VDOG_PRUNE_OLD_COMMIT,
                    VDOG_PRUNE_OLD_WHY_RESIDUE);
            p->rot_armed = 0u;
            p->rot_verify_armed = 0u;
            return VDOG_ERR_PRUNER_GONE;
        }
        if (now != p->rot_src_size) {
            po_mark(p, out, VDOG_PRUNE_OLD_IDLE,
                    VDOG_PRUNE_OLD_WHY_TORN_TAIL);
            po_discard(&a, a.tp, NULL); /* sets IDLE + drops armed           */
            p->rot_verify_armed = 0u;
            po_reset_build(p);
            return VDOG_ERR_PRUNER_BUDGET;
        }
        new_bytes = p->rot_scratch_bytes;
        retry_commit = 1u;
    }
    if (retry_commit == 0u) {
        if (p->rot_phase == VDOG_PRUNE_OLD_BUILD) {
            rc = po_build(p, &a, &done);
            if (rc != VDOG_OK) {
                /* [R1-#5] [R2-#3] A VERDICT ends the act and hands the card
                 * to the settle; a PARK never does. Whether an answer is a
                 * park is settled by its CODE (-143), not by whether the door
                 * also named a reason: WHY_BUDGET now says WHICH metered face
                 * ran dry, and the two BUDGET doors that genuinely end an
                 * attempt - the scratch vanished behind us, the journal moved
                 * - put both arms down in their own branch before returning.
                 * A scratch whose build met a verdict is residue by
                 * definition, and leaving the act armed would have the door
                 * resume something the act has already judged, with the
                 * settle locked out by rot_armed: the two doors deadlocking
                 * over one file is the bug this retires.                    */
                if (rc != VDOG_ERR_PRUNER_BUDGET) {
                    p->rot_armed = 0u;
                    p->rot_verify_armed = 0u;
                }
                return rc;
            }
            p->rot_phase = VDOG_PRUNE_OLD_VERIFY_SCRATCH;
        }
        rc = po_verify(p, &a, &new_bytes);
        if (rc != VDOG_OK) {
            /* [R1-#5] [R2-#3] The same rule one phase on, keyed the same
             * way: a verification that met a VERDICT - damage, a short scan,
             * a size that lies - retires the act, because its own paths have
             * already put the scratch down and only the settle's four
             * questions remain. A -143 is a park whatever reason it names:
             * retiring the act over the grant this call happened to run out
             * of threw away a built, driver-re-proven scratch and made the
             * next call buy the whole walk again, which is how a legal
             * 1,000-clip rotation livelocked.                                */
            if (rc != VDOG_ERR_PRUNER_BUDGET) {
                p->rot_armed = 0u;
                p->rot_verify_armed = 0u;
            }
            return rc;
        }
    }
    rc = po_commit(p, &a, new_bytes);
    if (rc != VDOG_OK) {
        /* [R1-#5] Once S4 has been ATTEMPTED the ACT is over, whatever the
         * card said: the token - not this call's memory - owns every
         * artifact now, and a resume that re-verified and re-renamed beside
         * a standing record would be a second rotation pretending to be the
         * first. Every answer past that point therefore puts both arms down
         * and hands the four-tuple to the settle, and every one of them is a
         * card answer (po_commit's own paths discard before they return).
         * [R2-#3] The one BUDGET that can leave this block is po_commit()'s
         * pre-S4 funding park: the token does not exist, nothing was renamed,
         * and the card was asked nothing of the swap - so the arms STAY and
         * the next call re-enters po_commit() from the commit branch above,
         * journal re-ask included.                                           */
        if (rc != VDOG_ERR_PRUNER_BUDGET) {
            p->rot_armed = 0u;
            p->rot_verify_armed = 0u;
        }
        return rc;
    }

    /* S10: the credit, from the card's own volume answer and nothing else
     * (§5.4). The NET window includes the scratch's clusters, the intent's
     * cluster and the scratch consumed by S6's rename, so none of them can
     * masquerade as reclaimed space. */
    p->rot_phase = VDOG_PRUNE_OLD_ACCOUNT;
    /* [R1-#7] The AFTER side of the window is derived, not remembered:
     * pru_read_volume() alone leaves allocated_bytes holding the eviction
     * pass's last answer, so the "reclaim" below would have been
     * pre-act-figures minus pre-act-figures - zero for a rotation that
     * really did free clusters, and worse, a number no one had asked the
     * card about. A refused read or a refused derivation keeps the credit
     * UNREPORTED (the debt travels in reclaim_unreported, §5.4); it is never
     * silently zeroed into a completed report.                            */
    if (pru_read_volume(p) != VDOG_OK || pru_derive(p) != VDOG_OK) {
        out->reclaim_unreported = 1u; /* owed, not claimed                    */
    } else {
        out->bytes_reclaimed = pru_sub_saturating(p->rot_pre_alloc,
                                                 p->allocated_bytes);
    }
    out->journal_bytes_before = before_bytes;
    out->journal_bytes_after = new_bytes;
    out->rows_kept = p->rot_new_clip_rows;
    out->dead_rows_dropped = (p->rot_pre_rows >=
                              (p->rot_new_clip_rows + p->rot_res_rows)) ?
        (p->rot_pre_rows - p->rot_new_clip_rows - p->rot_res_rows) : 0ull;
    out->reserve_rows_seen = p->rot_res_rows;
    out->reserve_rows_emitted = (p->rot_tail_done != 0u) ? 1ull : 0ull;
    out->driver_ops_last = p->stats_spent;
    out->completed = 1u;

    /* A published journal makes the pruner's own byte figures about the file
     * that was just swapped, so the accounting is DROPPED and the next pass
     * re-derives it from the card rather than from a remembered figure. */
    p->accounting_valid = 0u;
    p->scan_complete = 0u;
    p->rot_armed = 0u;
    po_reset_build(p);
    p->rot_phase = VDOG_PRUNE_OLD_IDLE;
    out->phase_last = VDOG_PRUNE_OLD_IDLE;
    if (a.token_left == 0u) {
        p->rot_settled = 1u;
        out->why = VDOG_PRUNE_OLD_WHY_NONE;
    }
    /* [R1-#5] token_left: the swap COMPLETED (out->completed says so) but the
     * licence outlived its work, and the report the caller reads keeps the
     * verdict po_commit() already gave it - rot_settled == 0 and
     * VDOG_PRUNE_OLD_WHY_RESIDUE - so compact() stays gated and the settle,
     * not this call's optimism, is what eventually retires the token. The
     * completion block used to overwrite both with 1/NONE here.            */
    return VDOG_OK;
}

/* ------------------------------------------------------------- the settle */

/* The boot settle: the four-tuple, and the one rule each state licenses
 * (§5.2). The caller (vdog_pruner_compact_settle) already holds the section.
 * Metadata-only on every path except an E-6/E-6a promote, whose verification
 * is a scan billed to cfg.scan_lines_budget and pauses where the grant runs
 * out. The metadata faces are capped at VDOG_PRUNE_OLD_SETTLE_OPS so a card
 * that answers nothing cannot pin the boot here; the volume reads that witness
 * a credit are NOT metadata and are not counted against it (§5.4). */
/* [R1-#6] One body for every answer that leaves residue on the card. The
 * phase and why are REPORTING facts (what this call did); the settle flag is
 * a CLAIM about the card, and a card that still holds a `.old`, a `.tmp` or a
 * token has NOT been reconciled - whatever a caller that cannot act on the
 * residue would prefer to hear. Leaving it clear costs one bounded metadata
 * re-ask at the next door and buys the honest answer at every one after. */
static void po_refuse(vdog_pruner_t *p, vdog_prune_old_report_t *out)
{
    p->rot_settled = 0u;
    p->rot_settle_scan = PO_COLD_NONE;
    po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_RESIDUE);
    p->rot_phase = VDOG_PRUNE_OLD_IDLE;
}

/* [R1-#8] The same refusal, but the WHY the scan already worked out is the
 * report's WHY: a line the reader refused (DAMAGED_JOURNAL), a tail the
 * scanner could not certify (TORN_TAIL) and a whole file that simply is not
 * the record's file (RESIDUE) are three different answers to the caller, and
 * flattening them into one is exactly the "everything looks like damage"
 * failure the finding named. rot_settled stays 0 either way: compact() keeps
 * its gate.                                                                */
static int po_refuse_why(vdog_pruner_t *p, vdog_prune_old_report_t *out)
{
    p->rot_settled = 0u;
    p->rot_settle_scan = PO_COLD_NONE;
    po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
            (vdog_prune_old_why_t)p->rot_why);
    p->rot_phase = VDOG_PRUNE_OLD_IDLE;
    return VDOG_ERR_PRUNER_STATE;
}

int vdog_prune_old_settle(vdog_pruner_t *p, vdog_prune_old_report_t *out)
{
    po_act_t a;
    po_intent_t rec;
    char ip[VDOG_SD_PATH_MAX + 1u];
    uint8_t jx = 0u, ox = 0u, tx = 0u, ipx = 0u;
    uint8_t jdir = 0u, odir = 0u, tdir = 0u;
    uint64_t jsz = 0ull, osz = 0ull, tsz = 0ull;
    uint8_t touched = 0u;
    uint8_t matched = 0u;
    uint8_t retire_i = 0u;
    int rc;
    int irc;

    if (p == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    memset(&a, 0, sizeof(a));
    a.p = p;
    a.out = out;
    /* The settle's stats ride the SAME ledger an eviction pass uses, so the
     * ledger has to be STARTED before the first po_stat_of() asks one: an
     * untouched pru_budget_t has stats_left == 0, and the four questions that
     * ARE the four-tuple would all answer BUDGET before the card was ever
     * consulted. The frozen SETTLE_OPS cap below is still the tighter bound;
     * this one only makes the stat face reachable. */
    pru_budget_start(p, &a.b);
    if (po_paths(p, &a) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    /* A build that parked across calls OWNS the scratch and the cursor: a
     * settle that swept in now would unlink the very file the act is writing
     * into and steal the cursor out from under it. The door resumes an armed
     * act with compact(); this settle is the boot's and the residue's door.
     * [R2-#2] The armed question is asked BEFORE the phase is stamped: an
     * early return that had already written SETTLE over rot_phase would
     * clobber the parked act's own phase, and the next compact() - whose
     * resume predicate reads rot_phase to decide fresh-vs-resume - would
     * find SETTLE where BUILD belonged and start a FRESH act over the
     * scratch the armed one still owns. The report still names what THIS
     * call was; only the report.                                            */
    if (p->rot_armed != 0u) {
        po_mark_report(out, p, VDOG_PRUNE_OLD_SETTLE,
                       VDOG_PRUNE_OLD_WHY_NONE);
        return VDOG_ERR_PRUNER_BUDGET;
    }
    p->rot_phase = VDOG_PRUNE_OLD_SETTLE;
    /* The four facts, from the card and nothing else - not from a remembered
     * phase, not from sizes that "look right", not from the order the stats
     * happened to arrive in (§5.2). */
    rc = po_stat_of(&a, a.jp, &jx, &jdir, &jsz);
    if (rc == VDOG_OK) {
        rc = po_stat_of(&a, a.op, &ox, &odir, &osz);
    }
    if (rc == VDOG_OK) {
        rc = po_stat_of(&a, a.tp, &tx, &tdir, &tsz);
    }
    if (rc != VDOG_OK) {
        po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                (rc == VDOG_ERR_PRUNER_BUDGET)
                    ? VDOG_PRUNE_OLD_WHY_BUDGET
                    : VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        return (rc == VDOG_ERR_PRUNER_BUDGET) ? rc : VDOG_ERR_PRUNER_CARD;
    }
    if (po_path(p, PO_INTENT, ip, sizeof(ip)) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    irc = po_intent_read(&a, ip, &rec, &ipx);
    if (irc == VDOG_ERR_PRUNER_BUDGET) {
        /* [R1-#6] The token question is not answerable on this grant, and
         * "I could not ask" is a PARK, never the quiet verdict the old
         * (void) call handed out by leaving `ipx` at zero: a card with a
         * token this call never read would have gone settled and unlocked
         * compact() over a standing licence.                              */
        po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_NONE);
        return VDOG_ERR_PRUNER_BUDGET;
    }
    if (irc < 0) {
        /* [R1-#6] The card refused to speak about the token. "Cannot read"
         * is a CARD fault, surfaced - never folded into "no record", which
         * is the difference between an E-7 and a quiet card answered off a
         * stalled card.                                                   */
        p->rot_settled = 0u;
        po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        return VDOG_ERR_PRUNER_CARD;
    }
    if (jx != 0u || ox != 0u || tx != 0u || ipx != 0u || jdir != 0u ||
        odir != 0u || tdir != 0u) {
        /* [R1-#6] Residue is on the record the MOMENT the card shows it,
         * before any dispatch below: a pass that parks or refuses further
         * down must not leave an earlier call's rot_settled == 1 standing
         * as if ownership were resolved. compact()'s gate reads this field;
         * it cannot pass while any of the four stands unjudged.          */
        p->rot_settled = 0u;
    }
    if (jx == 0u && ox == 0u && tx == 0u && ipx == 0u && jdir == 0u &&
        odir == 0u && tdir == 0u) {
        /* Nothing of ours on the card - ALL FOUR facts, [R1-#6]: the old
         * quiet check never asked about the token, so a card carrying
         * nothing but an intent answered "quiet" and unlocked compact()
         * over a standing licence. This is the answer that must NOT report
         * a residue, so a healthy boot's path through the probe is exactly
         * what it is today (§4.3).                                     */
        p->rot_settled = 1u;
        p->rot_settle_scan = PO_COLD_NONE;
        po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_NONE);
        p->rot_phase = VDOG_PRUNE_OLD_IDLE; /* the reconciler is not a phase
                                     * of the act: at rest the card
                                     * is IDLE and the report says
                                     * SETTLE for this call        */
        return VDOG_OK;
    }
    if (jdir != 0u || odir != 0u || tdir != 0u) {
        /* A directory where a file belongs: the card is answering something
         * this unit cannot read, so it mutates NOTHING and reports (§5.2
         * read across every row: no verified record, no removal).        */
        po_refuse(p, out); /* [R1-#6] a directory was found                   */
        return VDOG_ERR_PRUNER_STATE;
    }
    if (ipx != 0u && rec.unknown_version != 0u) {
        /* [R2-#4] A token that opened legibly and NAMED a version this unit
         * does not sign. That is a different animal from E-7's unsealed
         * junk: a record from a newer (or older) build may be a genuine
         * licence, and tearing down it, or anything it may own, on the
         * strength of a version this unit has never seen is the settle
         * overreaching. So: the version is REPORTED (intent_version +
         * intent_version_unknown), the token's own bytes and any `.old` it
         * may license stay exactly where they are, and the one removal is
         * the scratch - which is THIS unit's own to clear under a standing
         * journal (Q-v2 ruling 2, §5.2 row 2), licensed by the journal's
         * existence and not by the foreign record. No journal stands:
         * nothing moves at all, and the no-journal card belongs to 1.7's
         * probe. Then refuse: STATE, compact() stays gated, and a build
         * that speaks this record's language answers for the rest.        */
        out->intent_version = rec.version_check;
        out->intent_version_unknown = 1u;
        if (jx != 0u && tx != 0u) {
            rc = po_cold_unlink(&a, out, a.tp, &touched);
            if (rc == VDOG_ERR_PRUNER_BUDGET) {
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_NONE);
                return VDOG_ERR_PRUNER_BUDGET;
            }
            if (rc != VDOG_OK) {
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_CARD_FAULT);
                return VDOG_ERR_PRUNER_CARD;
            }
            p->accounting_valid = 0u; /* clusters moved: re-ask every
                                       * byte figure before it is trusted  */
            p->scan_complete = 0u;
        }
        po_refuse(p, out); /* [R1-#6] a licence this unit cannot read       */
        return VDOG_ERR_PRUNER_STATE;
    }
    if (ipx != 0u && rec.ok == 0u) {
        /* E-7: the token is there and does not seal its own bytes (or names
         * a version this unit does not know), so it licenses nothing at all.
         * NOTHING is removed - not the scratch beside it, not the archive:
         * an unverified token is no one's ownership proof.                */
        po_refuse(p, out); /* [R1-#6] an unsealed token still stands          */
        return VDOG_ERR_PRUNER_STATE;
    }
    if (jx == 0u && ox == 0u) {
        /* No journal, no `.old`. With `J` absent the settle mutates NOTHING
         * (Q-v2 ruling 2): an orphan scratch (E-10) and an intent claiming
         * a swap that left no trace (E-9) are both 1.7's probe's business,
         * not ours - it owns a card with no journal.                     */
        po_refuse(p, out); /* [R1-#6] residue with no journal to judge it     */
        return VDOG_ERR_PRUNER_STATE;
    }

    if (ipx == 0u) {
        /* No record stands: the ONLY licensed removal is the orphan scratch
         * while the journal stands (Q-v2 ruling 2, §5.2 row 2: 1 stat + 1
         * unlink - `sal_journal_probe()` never scans this name, so after an
         * E-2-shape crash an abandoned build's `.tmp` would otherwise leak
         * its clusters forever). A surviving `.old` with no record is 1.7's
         * archive (E-8): vdog_salvage.c:7201 is the only remover main has,
         * so we leave it and report the residue.                          */
        if (jx == 0u) {
            /* [R1-#5] "Because J stands" is a CONDITION, not decoration: the
             * scratch licence, the archive's non-removal and the settle's own
             * silence all hang on it. With no journal the card belongs to
             * 1.7's probe (§5.2 rows 8 and 10) and this settle touches
             * NOTHING - not the archive, and not a scratch whose clusters
             * look so tempting. */
            po_refuse(p, out);
            return VDOG_ERR_PRUNER_STATE;
        }
        if (tx != 0u) {
            rc = po_cold_unlink(&a, out, a.tp, &touched); /* [R1-#7] paired   */
            if (rc == VDOG_ERR_PRUNER_BUDGET) {
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_NONE);
                return VDOG_ERR_PRUNER_BUDGET;
            }
            if (rc != VDOG_OK) {
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_CARD_FAULT);
                return VDOG_ERR_PRUNER_CARD;
            }
        }
        if (ox != 0u) {
            po_refuse(p, out); /* [R1-#6] 1.7's archive is left standing      */
            return VDOG_ERR_PRUNER_STATE;
        }
        goto settle_done;
    }

    if (ox != 0u) {
        if (jx != 0u) {
            if (tx != 0u) {
                /* E-4: NOT a promote - the incumbent journal stands. This is
                 * the state S1..S9 cannot produce (S5 removed J, S6 consumes
                 * T), so it is a FAT metadata duplication or 1.7's rebuild
                 * committing over an older `.old`. [R1-#6]: the licence is
                 * the FULL scan - rows, final clip identity and complete
                 * byte consumption - judged at the `.old` path, not the two
                 * lengths the old code stopped at: two files of the right
                 * sizes can still be two different files.                 */
                rc = po_cold_scan(&a, PO_COLD_OLD, a.op, osz, &rec,
                                  &matched);
                if (rc == VDOG_ERR_PRUNER_BUDGET) {
                    po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                            VDOG_PRUNE_OLD_WHY_NONE);
                    return VDOG_ERR_PRUNER_BUDGET;
                }
                if (rc != VDOG_OK) {
                    po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                            VDOG_PRUNE_OLD_WHY_CARD_FAULT);
                    return VDOG_ERR_PRUNER_CARD;
                }
                if (matched == 0u) {
                    return po_refuse_why(p, out); /* judged: no removal,
                                                   * report what the scan
                                                   * actually saw (§5.2)  */
                }
                rc = po_cold_unlink(&a, out, a.op, &touched); /* then O       */
                if (rc == VDOG_ERR_PRUNER_BUDGET) {
                    po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                            VDOG_PRUNE_OLD_WHY_NONE);
                    return VDOG_ERR_PRUNER_BUDGET;
                }
                if (rc != VDOG_OK) {
                    po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                            VDOG_PRUNE_OLD_WHY_CARD_FAULT);
                    return VDOG_ERR_PRUNER_CARD;
                }
                if (tx != 0u) { /* then T, while the licence still stands    */
                    rc = po_cold_unlink(&a, out, a.tp, &touched);
                    if (rc == VDOG_ERR_PRUNER_BUDGET) {
                        po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                                VDOG_PRUNE_OLD_WHY_NONE);
                        return VDOG_ERR_PRUNER_BUDGET;
                    }
                    if (rc != VDOG_OK) {
                        po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                                VDOG_PRUNE_OLD_WHY_CARD_FAULT);
                        return VDOG_ERR_PRUNER_CARD;
                    }
                }
            } else {
                /* E-5 / E-11: died after S6, before S8 (or S8's unlink was
                 * refused). Three sizes must all say the swap landed and the
                 * archive is the file the record retired (verdict V2-B1-3);
                 * here no rename publishes anything, so the four-tuple's
                 * lengths ARE the state S5..S8 leaves, and no scan is owed
                 * for a removal the swap already performed (§4.7's M3).  */
                if (osz != rec.pre_bytes || jsz != rec.new_bytes ||
                    rec.new_bytes >= rec.pre_bytes) {
                    po_refuse(p, out); /* the token names no S1..S9 state     */
                    return VDOG_ERR_PRUNER_STATE;
                }
                rc = po_cold_unlink(&a, out, a.op, &touched);
                if (rc == VDOG_ERR_PRUNER_BUDGET) {
                    po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                            VDOG_PRUNE_OLD_WHY_NONE);
                    return VDOG_ERR_PRUNER_BUDGET;
                }
                if (rc != VDOG_OK) {
                    po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                            VDOG_PRUNE_OLD_WHY_CARD_FAULT);
                    return VDOG_ERR_PRUNER_CARD;
                }
            }
        } else {
            /* E-6 / E-6a: the true between-S5-and-S6 state (with T) and what
             * a failed S6 leaves when its in-call recovery also failed (with
             * or without T). Verify at the `.old` PATH by scan under
             * cfg.scan_lines_budget - ONE bounded pass per call, resumable,
             * [R1-#2] - and promote only a file the scan says is whole. A
             * promote credits nothing (§5.4: a rename frees no clusters);
             * T goes between the promote and the token, and a verification
             * failure removes nothing (E-6b): the card, journal absent, is
             * 1.7's probe's to judge.                                     */
            if (osz != rec.pre_bytes) {
                po_refuse(p, out); /* the token names no S1..S9 state         */
                return VDOG_ERR_PRUNER_STATE;
            }
            rc = po_cold_scan(&a, PO_COLD_OLD, a.op, osz, &rec, &matched);
            if (rc == VDOG_ERR_PRUNER_BUDGET) {
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_NONE);
                return VDOG_ERR_PRUNER_BUDGET; /* resume the SAME scan        */
            }
            if (rc != VDOG_OK) {
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_CARD_FAULT);
                return VDOG_ERR_PRUNER_CARD;
            }
            if (matched == 0u) {
                return po_refuse_why(p, out); /* [R1-#6] E-6b: never
                                              * promoted; the scan's own
                                              * verdict is the report     */
            }
            rc = po_rename(&a, a.op, a.jp); /* destination absent: legal      */
            if (rc == VDOG_ERR_PRUNER_BUDGET) {
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_NONE);
                return VDOG_ERR_PRUNER_BUDGET;
            }
            if (rc != VDOG_OK) {
                p->rot_settled = 0u;
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_CARD_FAULT);
                return VDOG_ERR_PRUNER_CARD;
            }
            touched = 1u;
            p->accounting_valid = 0u; /* WE just created the ledger: bytes    *
                                       * moved, so the figures are re-asked  */
            p->scan_complete = 0u;
            /* the promoted file, measured by its own stat                */
            out->journal_bytes_after = osz;
            if (tx != 0u) {
                /* §5.2's row: remove T BETWEEN the promote and the token */
                rc = po_cold_unlink(&a, out, a.tp, &touched);
                if (rc == VDOG_ERR_PRUNER_BUDGET) {
                    po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                            VDOG_PRUNE_OLD_WHY_NONE);
                    return VDOG_ERR_PRUNER_BUDGET;
                }
                if (rc != VDOG_OK) {
                    po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                            VDOG_PRUNE_OLD_WHY_CARD_FAULT);
                    return VDOG_ERR_PRUNER_CARD;
                }
            }
        }
        retire_i = 1u;
    } else {
        /* No `.old`: E-3 (died after S4, before S5 - the journal was never
         * moved) or a token outliving a swap that completed or half-ran.
         * [R1-#6]: the record must verify against the STANDING journal - its
         * length, its rows, its identity, whole bytes consumed - BEFORE
         * anything of the act is removed. [R2-#4] THREE shapes stand behind
         * this else now, and the file decides which:
         *   jsz == pre_bytes              - the swap never landed: the
         *                                   record's PRE-state file is
         *                                   standing, run the full E-3
         *                                   judgement against it;
         *   jsz == new_bytes, new < pre   - E-3', the swap COMPLETED and the
         *                                   token outlived it (S9's removal
         *                                   was refused or parked, and the
         *                                   `.old` is already gone): the
         *                                   standing journal IS the record's
         *                                   NEW-side file, judged against
         *                                   new_bytes/new_rows with the
         *                                   PRE-only identity tuple skipped
         *                                   - its last line is D-9's reserve
         *                                   row, not a clip;
         *   anything else                 - neither file the record was
         *                                   written for: refuse, the token
         *                                   stays, nothing goes.
         * The old code refused EVERYTHING that was not pre_bytes, so a
         * completed rotation whose token removal the card once refused could
         * never be reconciled: the settle reddened STATE on every boot while
         * the journal it guarded was already exactly what the record signed.
         */
        if (jsz == rec.pre_bytes) {
            rc = po_cold_scan(&a, PO_COLD_JOURNAL, a.jp, jsz, &rec, &matched);
        } else if (jsz == rec.new_bytes && rec.new_bytes < rec.pre_bytes) {
            rc = po_cold_scan(&a, PO_COLD_POST, a.jp, jsz, &rec, &matched);
        } else {
            po_refuse(p, out); /* neither file the record was written for     */
            return VDOG_ERR_PRUNER_STATE;
        }
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_NONE);
            return VDOG_ERR_PRUNER_BUDGET;
        }
        if (rc != VDOG_OK) {
            po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                    VDOG_PRUNE_OLD_WHY_CARD_FAULT);
            return VDOG_ERR_PRUNER_CARD;
        }
        if (matched == 0u) {
            return po_refuse_why(p, out); /* judged against J: I stays,
                                           * nothing moves; the scan's
                                           * verdict is the report        */
        }
        if (tx != 0u) {
            rc = po_cold_unlink(&a, out, a.tp, &touched);
            if (rc == VDOG_ERR_PRUNER_BUDGET) {
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_NONE);
                return VDOG_ERR_PRUNER_BUDGET;
            }
            if (rc != VDOG_OK) {
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_CARD_FAULT);
                return VDOG_ERR_PRUNER_CARD;
            }
        }
        retire_i = 1u;
    }

    if (retire_i != 0u) {
        /* The token goes LAST, and only once the work it licensed has
         * answered: while it stands, a later boot asks the same four
         * questions and can reach the same safe answer. An unverified token
         * was refused above and is left exactly where it is (E-7).        */
        if (a.meta_ops >= VDOG_PRUNE_OLD_SETTLE_OPS) {
            po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_NONE);
            return VDOG_ERR_PRUNER_BUDGET; /* the frozen cap parks, ask again */
        }
        rc = po_remove(&a, ip);
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            /* [R5-#1] A grant that cannot fund the LAST face is not the
             * card's answer, and CARD would be doubly wrong here: no card
             * was asked (the ledger refused pre-driver, so the REMOVE never
             * reached it), and naming the card buries the one true reason
             * the retry is cheap - the verified scan above already MATCHED
             * and stays armed at its cursor ([R4-#1]), so the next call
             * re-asks THIS face, not the walk. Park like every other face
             * the grant refuses: BUDGET travels unmapped, the licence
             * stands, nothing is decided, and ask again.                   */
            po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_NONE);
            return VDOG_ERR_PRUNER_BUDGET;
        }
        if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
            /* [R1-#6] The licence outlives its work on purpose: a token the
             * card would not remove keeps the reconcile OPEN, because the
             * next boot asking the same four questions is exactly what the
             * record exists for.                                           */
            p->rot_settled = 0u;
            po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                    VDOG_PRUNE_OLD_WHY_CARD_FAULT);
            return VDOG_ERR_PRUNER_CARD;
        }
    }
settle_done:
    p->rot_settled = 1u;
    p->rot_scan_off = 0ull;
    p->rot_settle_scan = PO_COLD_NONE; /* [R1-#2] no question stays armed     */
    p->rot_scan_rows = 0u;              /* nor does a parked tally            */
    p->rot_phase = VDOG_PRUNE_OLD_IDLE;
    po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_NONE);
    if (touched != 0u) {
        p->accounting_valid = 0u; /* clusters moved: re-ask before a figure   */
        p->scan_complete = 0u;
    }
    return VDOG_OK;
}
