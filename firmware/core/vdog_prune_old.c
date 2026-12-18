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
    if (p->cfg.stat_budget < 10u || p->cfg.scan_lines_budget < 1u ||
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
static int po_prove_row(vdog_pruner_t *p, pru_budget_t *b,
                        const vdog_catalog_entry_t *e, uint64_t order,
                        vdog_segment_final_t *fin, uint8_t *keep)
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
    vdog_sd_handle_t h;      /* the scratch, while the build leg holds it    */
    uint8_t have_h;
    uint8_t verify;          /* 1 = walking the SCRATCH to re-prove it        */
    uint32_t lines;          /* lines consumed since this call began         */
    uint32_t emitted;        /* rows written since this call began (the cap) */
    uint64_t seen_rows;      /* clip rows accounted by this walk             */
    uint64_t max_order;      /* highest capture_order this walk saw          */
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
        if (p->rot_res_rows == 0ull || p->rot_pre_rows == 0ull) {
            return VDOG_ERR_PRUNER_RANGE; /* a count that wrapped is not one  */
        }
        if (order > p->rot_max_reserve_order) {
            p->rot_max_reserve_order = order;
        }
        return VDOG_OK;
    }

    /* A row is kept only if the card still stands behind the clip it names -
     * through the eviction pass's OWN authority, so the two can never disagree
     * about what a clip is (one fact, one witness). */
    {
        vdog_segment_final_t fin;
        uint8_t keep = 0u;

        rc = po_prove_row(p, w->b, entry, order, &fin, &keep);
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            return VDOG_ERR_PRUNER_BUDGET;
        }
        if (rc != VDOG_OK) {
            w->err = (int)((rc == VDOG_ERR_PRUNER_CARD) ?
                           VDOG_PRUNE_OLD_WHY_CARD_FAULT :
                           VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL);
            return rc;
        }
        /* The intent record binds the PRE-state file's LAST clip row (§5.3:
         * the identity that makes the token specific to one file and not merely
         * one length), so it is recorded for every trusted clip row - kept or
         * dropped alike - which is also what makes an E-6 promote checkable:
         * the settle re-scans the `.old` and must find the same identity. */
        p->rot_pre_rows++;
        if (p->rot_pre_rows == 0ull) {
            return VDOG_ERR_PRUNER_RANGE;
        }
        memcpy(p->rot_last_clip_id, entry->clip_id,
               sizeof(p->rot_last_clip_id));
        p->rot_last_order = order;
        if (keep == 0u) {
            return VDOG_OK; /* dead: dropped, counted by pre_rows minus kept  */
        }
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
    }
    p->rot_new_clip_rows++;
    if (p->rot_new_clip_rows == 0ull) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (order > p->rot_max_kept_order) {
        p->rot_max_kept_order = order;
    }
    return VDOG_OK;
}

/* Open (or re-open) the scratch exactly as §4.8 pins it, and position it at
 * the byte the build stopped at. */
static int po_scratch_open(po_walk_t *w, char *path)
{
    vdog_pruner_t *p = w->p;
    uint8_t fresh = (p->rot_scratch_bytes == 0ull) ? 1u : 0u;
    int rc;

    rc = vdog_sd_open_recording(p->sd, path, fresh, 1u, &w->h);
    if (rc == VDOG_ERR_SD_EXISTS && fresh != 0u) {
        /* Somebody's scratch is sitting on the name and the journal stands
         * (the trigger gate already refused any other residue), so it is ours
         * to clear: remove once, retry once, and a SECOND EXISTS is a card we
         * do not trust with a swap. */
        rc = vdog_sd_remove(p->sd, path);
        if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
            return VDOG_ERR_PRUNER_CARD;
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

/* Flush and close the scratch. BOTH answers must be OK for the caller to
 * claim the bytes it wrote; a refused close follows the shipped retryable
 * rule and is reported as a card fault rather than swallowed. */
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
    if (crc != VDOG_OK && !vdog_sd_close_is_retryable(p->sd, crc)) {
        return VDOG_ERR_PRUNER_CARD;
    }
    return VDOG_OK;
}

/* ------------------------------------------------------- S1..S3, S4..S10 */

/* The act's own context: the report it is filling, the price it has paid, and
 * the four artifact paths it derived once through the catalog's ONE
 * derivation. Nothing in here survives the call - the resume set is the
 * instance's rot_* block, which is what makes a parked act portable across a
 * reboot as well as across a call. */
typedef struct {
    vdog_pruner_t *p;
    vdog_prune_old_report_t *out;
    pru_budget_t b;
    uint32_t meta_ops;      /* metadata faces THIS unit called itself        */
    uint32_t stats_base;    /* p->stats_spent at entry, for the price figure */
    char jp[VDOG_SD_PATH_MAX + 1u]; /* catalog.jsonl                          */
    char op[VDOG_SD_PATH_MAX + 1u];
    char tp[VDOG_SD_PATH_MAX + 1u];
} po_act_t;

/* One metadata face, counted where it is paid: driver_ops_last is the act's
 * own price, not an estimate of one. */
static int po_stat_of(po_act_t *a, const char *path, uint8_t *exists,
                      uint8_t *is_dir, uint64_t *size)
{
    const int rc = pru_stat(a->p, &a->b, path, exists, is_dir, size);

    a->meta_ops++;
    return rc;
}

static int po_remove(po_act_t *a, const char *path)
{
    const int rc = vdog_sd_remove(a->p->sd, path);

    a->meta_ops++;
    return rc;
}

static int po_rename(po_act_t *a, const char *from, const char *to)
{
    const int rc = vdog_sd_rename(a->p->sd, from, to);

    a->meta_ops++;
    return rc;
}

/* D-9's one trailing reserve row, emitted once the build has reached the end
 * of the journal. It carries the HIGHEST burned order the journal named, which
 * is all vdog_catalog_reserve_order()'s seeder asks of the file, and it turns a
 * 10,000-order journal's ~60 B-per-order floor into one line. */
static int po_tail_reserve(po_walk_t *w, char *path)
{
    vdog_pruner_t *p = w->p;
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    int rc;

    if (p->rot_res_rows == 0ull ||
        p->rot_max_reserve_order <= p->rot_max_kept_order) {
        p->rot_tail_done = 1u; /* nothing is owed                            */
        return VDOG_OK;
    }
    if (w->emitted >= p->cfg.old_lines_per_call) {
        return VDOG_ERR_PRUNER_BUDGET; /* the cap covers this line too       */
    }
    if (vdog_catalog_build_reserve_line(p->rot_max_reserve_order, line,
                                        sizeof(line)) != 0) {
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
        if (order != p->rot_max_reserve_order ||
            order <= p->rot_max_kept_order) {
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
    w->seen_rows++;
    if (order > w->max_order) {
        w->max_order = order;
        memcpy(w->last_id, entry->clip_id, sizeof(w->last_id));
    }
    return VDOG_OK;
}

/* The scratch's own byte count, asked of the driver rather than remembered: a
 * build that wrote 4,000 B and a file the card says is 3,000 B are two
 * answers about one fact, and the card's is the one that gets published. */
static int po_scratch_size(vdog_pruner_t *p, const char *path,
                           uint64_t *size)
{
    vdog_sd_stat_t st;
    int rc;

    memset(&st, 0, sizeof(st));
    rc = vdog_sd_stat(p->sd, path, &st);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        *size = 0ull;
        return VDOG_ERR_PRUNER_GONE;
    }
    if (rc != VDOG_OK) {
        return VDOG_ERR_PRUNER_CARD;
    }
    if (st.exists == 0u || st.is_dir != 0u) {
        return VDOG_ERR_PRUNER_GONE;
    }
    *size = st.size;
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
    int rc;

    *done = 0u;
    while (remaining > 0u) {
        uint8_t eof = 0u;

        w->lines = 0u;
        rc = vdog_catalog_scan_lines_from(p->sd, p->cat, path,
                                         &p->rot_scan_off, remaining, &eof,
                                         (w->verify != 0u) ? po_verify_cb :
                                                             po_build_cb, w);
        if (w->lines > remaining) {
            remaining = 0u; /* the grant is a bound, whatever a cb did       */
        } else {
            remaining -= w->lines;
        }
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            return VDOG_OK; /* the stat grant or the emission cap parked it   */
        }
        if (w->err != 0) {
            /* Our own verdict ended the walk: the reason travels, and the
             * caller decides what it means. */
            return VDOG_OK;
        }
        if (rc != VDOG_OK) {
            return (rc == VDOG_ERR_CAT_SCAN_INCOMPLETE) ?
                VDOG_ERR_PRUNER_STATE : rc;
        }
        if (eof != 0u) {
            *done = 1u;
            return VDOG_OK;
        }
        if (w->lines == 0u) {
            return VDOG_OK; /* no progress without eof: parked, not finished  */
        }
    }
    return VDOG_OK; /* the line grant is spent: parked, not finished          */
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

static int po_intent_write(vdog_pruner_t *p, uint64_t new_bytes)
{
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
               "\"last_clip_id\":\"%s\",", p->rot_last_clip_id) != 0 ||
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

    rc = vdog_sd_open_recording(p->sd, path, 1u, 1u, &h);
    if (rc == VDOG_ERR_SD_EXISTS) {
        (void)vdog_sd_remove(p->sd, path);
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
    if (rc != VDOG_OK && !vdog_sd_close_is_retryable(p->sd, rc)) {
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
static int po_intent_read(vdog_pruner_t *p, const char *path,
                          po_intent_t *rec, uint8_t *present)
{
    char buf[VDOG_PRUNE_OLD_INTENT_MAX + 2u];
    vdog_sd_handle_t h;
    uint32_t got = 0u;
    int rc;

    memset(rec, 0, sizeof(*rec));
    *present = 0u;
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
static int po_remove_ok(vdog_pruner_t *p, const char *path)
{
    const int rc = vdog_sd_remove(p->sd, path);

    return (rc == VDOG_ERR_SD_NOT_FOUND) ? VDOG_OK : rc;
}

/* Is the last byte of `path` a newline? One 1-byte read buys the distinction
 * §4.9 asks for between damage and a torn tail, and it is the SAME boundary
 * 1.6's heal certifies (cat_last_nl_boundary): a file whose final byte is not a
 * newline ends in an unterminated line, and that line may become legal the
 * moment the next append lands. Answers 1 (torn), 0 (terminated), or -1 when
 * the card cannot answer - and "cannot answer" is never read as "not torn". */
static int po_tail_terminated(vdog_pruner_t *p, const char *path,
                              uint64_t size)
{
    vdog_sd_handle_t h;
    uint8_t c = 0u;
    uint32_t got = 0u;
    int rc;

    if (size == 0ull) {
        return 1; /* an empty file has no unterminated line                   */
    }
    rc = vdog_sd_open_recording(p->sd, path, 0u, 0u, &h);
    if (rc != VDOG_OK) {
        return -1;
    }
    if (vdog_sd_seek(p->sd, &h, size - 1ull) != VDOG_OK) {
        (void)vdog_sd_close(p->sd, &h);
        return -1;
    }
    rc = vdog_sd_read(p->sd, &h, &c, 1u, &got);
    if (vdog_sd_close(p->sd, &h) != VDOG_OK) {
        return -1;
    }
    if (rc != VDOG_OK || got != 1u) {
        return -1;
    }
    return (c == '\n') ? 1 : 0;
}

/* The scratch and the intent are this unit's own; a refusal at or before S3
 * leaves NEITHER behind. The journal is untouched by construction (no rename
 * has been attempted), which is the half of the claim a test pins by comparing
 * the file's bytes before and after. */
static void po_discard(vdog_pruner_t *p, const char *scratch,
                       const char *intent)
{
    (void)po_remove_ok(p, scratch);
    if (intent != NULL) {
        (void)po_remove_ok(p, intent);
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
}

/* --------------------------------------- E-6 / E-6a: verify before promote */

/* Verifying the promote candidate is a scan, not a settle: it walks every line
 * of the `.old` through the SAME canonical reader, AT THE `.old` PATH, before
 * any rename (verdict V2-B1-1: "verification always happens at the `.old` path,
 * before any rename", so every promote is verify -> rename, never the reverse).
 * It is pausable across calls under cfg.scan_lines_budget, because a multi-KiB
 * `.old` holds more lines than one call may read and a settle that ran out
 * mid-verify must park rather than guess. */
typedef struct {
    const po_intent_t *rec; /* what the record claims the file is             */
    uint64_t rows;          /* lines the walk accepted                        */
    uint64_t clip_rows;     /* of those, the ones that name a clip            */
    uint64_t last_order;    /* the last clip row's capture_order              */
    char     last_id[VDOG_SEG_ID_CHARS + 1u]; /* and its identity             */
    int      err;           /* sticky WHY_*, to travel out of the walk        */
} po_vver_t;

static int po_vver_cb(void *arg, uint8_t trusted, uint8_t is_reserve,
                      uint64_t order, const vdog_catalog_entry_t *entry,
                      uint8_t *stop)
{
    po_vver_t *v = (po_vver_t *)arg;

    (void)stop;
    if (trusted == 0u) {
        /* E-6b: a damaged `.old` is NEVER promoted - the card goes to 1.7,
         * and the reason travels as a verdict, never as an I/O failure. */
        v->err = (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL;
        *stop = 1u;
        return VDOG_OK;
    }
    v->rows++;
    if (is_reserve == 0u) {
        v->clip_rows++;
        v->last_order = order;
        memcpy(v->last_id, entry->clip_id, sizeof(v->last_id));
    }
    return VDOG_OK;
}

/* Walk the `.old` from `*io_off` under the line grant. Answers VDOG_OK with
 * *done clear when the grant ran out (park, ask again), VDOG_OK with *done set
 * when the whole file has been read, and the primary error otherwise. */
static int po_vver_walk(vdog_pruner_t *p, po_vver_t *v, const char *path,
                        uint64_t *io_off, uint8_t *done)
{
    uint32_t hops = 0u;
    uint8_t eof = 0u;
    int rc;

    *done = 0u;
    for (;;) {
        rc = vdog_catalog_scan_lines_from(p->sd, p->cat, path, io_off,
                                         p->cfg.scan_lines_budget, &eof,
                                         po_vver_cb, v);
        if (rc == VDOG_ERR_PRUNER_BUDGET ||
            rc == VDOG_ERR_CAT_SCAN_INCOMPLETE) {
            return VDOG_OK; /* parked: the next call resumes at the same byte */
        }
        if (v->err != 0) {
            /* Our own verdict: the reason travels, not an I/O failure. */
            return VDOG_OK;
        }
        if (rc != VDOG_OK) {
            return rc;
        }
        if (eof != 0u) {
            *done = 1u;
            return VDOG_OK;
        }
        if (++hops > 64u) {
            return VDOG_OK; /* no progress: park rather than spin in one call */
        }
    }
}

/* Judge the `.old` against the token, by scan, at the path it is standing on.
 * Answers VDOG_OK + *match = 1 when every line is a record, the row count is
 * the one the token states, and the final clip row IS the one the token binds;
 * VDOG_OK + *match = 0 when any of that fails (the file then stays exactly
 * where it is - the settle removes nothing on a mismatch, E-6b); or BUDGET when
 * the grant ran out and the scan must be resumed from the same byte.
 *
 * size == pre_bytes is the caller's stat check, so what is settled here is the
 * part a length cannot answer: rows, and the last row's identity. A file whose
 * length, row count AND final identity all match the token is the file the
 * token was written for; a 1.7-era `.old` is not, and neither is a file whose
 * tail was torn by the power cut that left it here. */
static int po_old_matches(vdog_pruner_t *p, const char *old_path,
                          const po_intent_t *rec, uint8_t *match)
{
    po_vver_t v;
    uint8_t done = 0u;
    int rc;

    *match = 0u;
    memset(&v, 0, sizeof(v));
    v.rec = rec;
    rc = po_vver_walk(p, &v, old_path, &p->rot_scan_off, &done);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (v.err != 0) {
        /* Our own verdict ended the scan (an untrusted row): the reason travels
         * BEFORE the resume question, because there is nothing to resume - the
         * file is judged and refused. */
        p->rot_why = (uint8_t)v.err;
        return VDOG_OK;
    }
    if (done == 0u) {
        return VDOG_ERR_PRUNER_BUDGET; /* resume the scan on the next call    */
    }
    if (v.rows != rec->pre_rows || v.last_order != rec->last_order ||
        strcmp(v.last_id, rec->last_id) != 0) {
        return VDOG_OK;
    }
    *match = 1u;
    return VDOG_OK;
}

/* The E-6/E-6a promote, in the order §5.3 pins it: verify at the `.old` path,
 * and rename ONLY after the scan says the file is whole (verdict V2-B1-1 - a
 * promote that published first would publish the very file the settle exists
 * to distrust). A promote credits nothing: a rename frees no clusters §5.4. */
static int po_promote(vdog_pruner_t *p, const char *old_path, const char *jp,
                      const po_intent_t *rec, uint8_t *promoted)
{
    uint8_t match = 0u;
    int rc;

    *promoted = 0u;
    rc = po_old_matches(p, old_path, rec, &match);
    if (rc != VDOG_OK || match == 0u) {
        return rc;
    }
    if (vdog_sd_rename(p->sd, old_path, jp) != VDOG_OK) {
        return VDOG_ERR_PRUNER_CARD; /* destination absent, so a legal rename */
    }
    *promoted = 1u;
    return VDOG_OK;
}

/* ---------------------------------------------------- the act's S1 leg (S1) */

/* One build leg: stream the journal into the scratch under the line grant,
 * put the handle down, and translate what the walk saw into a published
 * verdict. Answers VDOG_OK + *done = 1 at the journal's EOF (with D-9's tail
 * row landed), VDOG_OK + *done = 0 when a budget parked it, or the refusal. */
static int po_build(vdog_pruner_t *p, po_act_t *a, uint8_t *done)
{
    po_walk_t w;
    int rc;

    *done = 0u;
    memset(&w, 0, sizeof(w));
    w.p = p;
    w.b = &a->b;
    w.verify = 0u;

    rc = po_scratch_open(&w, a->tp);
    if (rc != VDOG_OK) {
        po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD, VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        return (rc == VDOG_ERR_PRUNER_GONE) ? VDOG_ERR_PRUNER_GONE
                                            : VDOG_ERR_PRUNER_CARD;
    }
    rc = po_walk(&w, a->jp, p->cfg.scan_lines_budget, done);
    {
       const int put = po_scratch_put_down(&w); /* BEFORE any verdict travels */

        if (rc == VDOG_OK) {
            rc = put;
        }
    }
    if (rc != VDOG_OK && w.err == 0) {
        /* Nothing of ours decided this: the card refused a re-ask mid-act. */
        po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD, VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        return rc;
    }
    if (w.err == (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL) {
        /* Damage or a torn tail, decided by WHERE the untrusted line is: one
         * that runs to the end of the file may become legal when the next
         * append lands, and one that does not is damage this unit never judges
         * (D-8). Either way the scratch goes and the journal is untouched. */
        const int term = po_tail_terminated(p, a->jp, p->rot_src_size);
        const int torn = (term == 0) ? 1 :
                         (term == 1) ? ((p->rot_scan_off +
                                         (uint64_t)VDOG_CATALOG_LINE_MAX + 2ull)
                                        >= p->rot_src_size) : 0;

        po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD,
                (torn != 0) ? VDOG_PRUNE_OLD_WHY_TORN_TAIL
                            : VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL);
        po_discard(p, a->tp, NULL);
        return (torn != 0) ? VDOG_ERR_PRUNER_BUDGET : VDOG_ERR_PRUNER_STATE;
    }
    if (w.err != 0) {
        po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD, (vdog_prune_old_why_t)w.err);
        po_discard(p, a->tp, NULL);
        return VDOG_ERR_PRUNER_CARD;
    }
    if (*done == 0u) {
        /* Parked mid-build. The scratch and the cursor stay exactly as they
         * are - that is the whole resume story - and the handle is closed. */
        po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD, VDOG_PRUNE_OLD_WHY_NONE);
        return VDOG_ERR_PRUNER_BUDGET;
    }
    /* D-9's one trailing reserve row, after the journal's own EOF and inside
     * the same emission cap. */
    if (p->rot_tail_done == 0u) {
        w.emitted = 0u;
        rc = po_scratch_open(&w, a->tp);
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
        po_discard(p, a->tp, NULL);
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
        po_discard(p, a->tp, NULL);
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
        po_discard(p, a->tp, NULL);
            return VDOG_ERR_PRUNER_STATE;
        }
        if (p->rolling_bytes != 0ull) {
            /* The card still stands behind clips this ledger named and the
             * build kept none of them: that is a wipe, not a compaction, and
             * an empty journal over a live card would leave 1.7's rebuild as
             * the only way back. Refuse and let the next pass re-derive.    */
            po_mark(p, a->out, VDOG_PRUNE_OLD_BUILD,
                    VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL);
        po_discard(p, a->tp, NULL);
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
    int rc;

    memset(&w, 0, sizeof(w));
    w.p = p;
    w.b = &a->b;
    w.verify = 1u;
    p->rot_scan_off = 0ull; /* the verify always reads the scratch from 0     */
    rc = po_walk(&w, a->tp, p->cfg.scan_lines_budget, &done);
    {
        const int put = po_scratch_put_down(&w);

        if (rc == VDOG_OK) {
            rc = put;
        }
    }
    if (rc != VDOG_OK && w.err == 0) {
        po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        return rc;
    }
    if (w.err != 0 || (done != 0u && w.seen_rows != p->rot_new_clip_rows)) {
        /* Our own output is not what we wrote, or a clip went between the
         * build and the verify: discard, refuse, let the next pass decide.
         * Checked BEFORE the resume question: a row our own reader could not
         * trust is a verdict, not a park, and a park here would be an
         * infinite one. */
        po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                (vdog_prune_old_why_t)((w.err != 0) ? w.err :
                                      (int)VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL));
        po_discard(p, a->tp, NULL);
        return VDOG_ERR_PRUNER_STATE;
    }
    if (done == 0u) {
        po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                VDOG_PRUNE_OLD_WHY_NONE);
        return VDOG_ERR_PRUNER_BUDGET;
    }
    rc = po_scratch_size(p, a->tp, new_bytes);
    if (rc != VDOG_OK) {
        po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        return rc;
    }
    if (*new_bytes != p->rot_scratch_bytes) {
        po_mark(p, a->out, VDOG_PRUNE_OLD_VERIFY_SCRATCH,
                VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        po_discard(p, a->tp, NULL);
        return VDOG_ERR_PRUNER_CARD;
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
                    VDOG_PRUNE_OLD_WHY_CARD_FAULT);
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
        po_discard(p, a->tp, NULL);
            return VDOG_ERR_PRUNER_BUDGET;
        }
    }
    return VDOG_OK;
}

/* S4..S9, in ONE latch section (Q8). The record goes down FIRST, with both
 * durability answers OK, because it is the token that licenses every later
 * removal; then the two renames in the ONLY order vdog_sd_rename() permits
 * (D-4: a rename onto an existing name is refused with EXISTS, so the journal
 * moves aside before the swap lands); then the unlink; then the token LAST. */
static int po_commit(vdog_pruner_t *p, po_act_t *a, uint64_t new_bytes)
{
    char ip[VDOG_SD_PATH_MAX + 1u];
    int rc;

    if (po_path(p, PO_INTENT, ip, sizeof(ip)) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    p->rot_phase = VDOG_PRUNE_OLD_COMMIT;
    rc = po_intent_write(p, new_bytes);
    if (rc != VDOG_OK) {
        /* Nothing has moved: the scratch is this unit's own to clear, and the
         * journal never left its name. */
        po_mark(p, a->out, VDOG_PRUNE_OLD_COMMIT,
                VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        po_discard(p, a->tp, ip);
        return rc;
    }
    rc = po_rename(a, a->jp, a->op);
    if (rc != VDOG_OK) {
        /* The journal never moved. The scratch and the token are left for the
         * settle, which reads the four-tuple rather than trusting what this
        * call remembers (§4.9: a refusal at or after S4 leaves the record). */
        p->rot_settled = 0u;
       po_mark(p, a->out, VDOG_PRUNE_OLD_COMMIT, VDOG_PRUNE_OLD_WHY_CARD_FAULT);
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
    /* S8: retire the token, and only now: the work it licensed has answered. */
    if (po_remove_ok(p, ip) != VDOG_OK) {
       p->rot_settled = 0u; /* harmless: the next settle clears a stale token */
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
    p->rot_pre_rows = 0ull;
    p->rot_new_clip_rows = 0ull;
    p->rot_max_reserve_order = 0ull;
    p->rot_res_rows = 0ull;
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
    p->rot_pre_alloc = p->allocated_bytes;
    pru_budget_start(p, &a.b);

    /* A fresh act begins its own cursor; a resumed one keeps the instance's
     * (§4.8), which is what lets a build span calls and a reboot. */
    fresh = (p->rot_phase != VDOG_PRUNE_OLD_BUILD &&
             p->rot_phase != VDOG_PRUNE_OLD_VERIFY_SCRATCH) ? 1 : 0;
    if (fresh != 0) {
        po_reset_build(p);
        p->rot_phase = VDOG_PRUNE_OLD_BUILD;
        p->rot_armed = 1u;
        {
            uint8_t ex = 0u;
            uint8_t dir = 0u;

            rc = po_stat_of(&a, a.jp, &ex, &dir, &p->rot_src_size);
            if (rc != VDOG_OK) {
                po_mark(p, out, VDOG_PRUNE_OLD_BUILD,
                        VDOG_PRUNE_OLD_WHY_CARD_FAULT);
                return (rc == VDOG_ERR_PRUNER_BUDGET) ? rc
                                                      : VDOG_ERR_PRUNER_CARD;
            }
            if (ex == 0u || dir != 0u) {
                p->rot_settled = 0u;
                po_mark(p, out, VDOG_PRUNE_OLD_BUILD,
                        VDOG_PRUNE_OLD_WHY_RESIDUE);
                return VDOG_ERR_PRUNER_GONE;
            }
            /* rot_src_size IS the intent's pre_bytes: the size the S1 stat
             * answered, held once, restated by the token and re-checked at S3
             * from the same field (one fact, one witness). */
        }
    }
    if (p->rot_phase == VDOG_PRUNE_OLD_BUILD) {
        rc = po_build(p, &a, &done);
        if (rc != VDOG_OK) {
            return rc;
        }
        p->rot_phase = VDOG_PRUNE_OLD_VERIFY_SCRATCH;
    }
    rc = po_verify(p, &a, &new_bytes);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = po_commit(p, &a, new_bytes);
    if (rc != VDOG_OK) {
        return rc;
    }

    /* S10: the credit, from the card's own volume answer and nothing else
     * (§5.4). The NET window includes the scratch's clusters, the intent's
     * cluster and the scratch consumed by S6's rename, so none of them can
     * masquerade as reclaimed space. */
    p->rot_phase = VDOG_PRUNE_OLD_ACCOUNT;
    if (pru_read_volume(p) != VDOG_OK) {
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
    p->rot_settled = 1u;
    p->rot_armed = 0u;
    po_reset_build(p);
    p->rot_phase = VDOG_PRUNE_OLD_IDLE;
    out->phase_last = VDOG_PRUNE_OLD_IDLE;
    out->why = VDOG_PRUNE_OLD_WHY_NONE;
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
int vdog_prune_old_settle(vdog_pruner_t *p, vdog_prune_old_report_t *out)
{
    po_act_t a;
    po_intent_t rec;
    char ip[VDOG_SD_PATH_MAX + 1u];
    uint8_t jx = 0u, ox = 0u, tx = 0u, ipx = 0u;
    uint8_t jdir = 0u, odir = 0u, tdir = 0u;
    uint64_t jsz = 0ull, osz = 0ull, tsz = 0ull;
    uint64_t before, after;
    uint8_t promoted = 0u;
    uint8_t touched = 0u;
    int rc;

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
    p->rot_phase = VDOG_PRUNE_OLD_SETTLE;
    /* A build that parked across calls OWNS the scratch and the cursor: a
     * settle that swept in now would unlink the very file the act is writing
     * into and steal the cursor out from under it. The door resumes an armed
     * act with compact(); this settle is the boot's and the residue's door. */
    if (p->rot_armed != 0u) {
        po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_NONE);
        return VDOG_ERR_PRUNER_BUDGET;
    }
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
        po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_CARD_FAULT);
        return (rc == VDOG_ERR_PRUNER_BUDGET) ? rc : VDOG_ERR_PRUNER_CARD;
    }
    if (jx == 0u && ox == 0u && tx == 0u && jdir == 0u && odir == 0u &&
        tdir == 0u) {
        /* Nothing of ours on the card. The quiet answer, and the one that must
         * NOT report a residue, so a healthy boot's path through the probe is
         * exactly what it is today (§4.3). */
        p->rot_settled = 1u;
        po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_NONE);
        p->rot_phase = VDOG_PRUNE_OLD_IDLE; /* the reconciler is not a phase
                                     * of the act: at rest the card
                                     * is IDLE and the report says
                                     * SETTLE for this call        */
        return VDOG_OK;
    }
    if (po_path(p, PO_INTENT, ip, sizeof(ip)) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    (void)po_intent_read(p, ip, &rec, &ipx);
   a.meta_ops += 2u; /* the record's own open + read (one face, counted once) */
    if (ipx != 0u && rec.ok == 0u) {
        /* E-7: the token is there and does not seal its own bytes, so it
         * licenses nothing at all. NOTHING is removed. */
        p->rot_settled = 1u;
        po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_RESIDUE);
        p->rot_phase = VDOG_PRUNE_OLD_IDLE; /* the reconciler is not a phase
                                     * of the act: at rest the card
                                     * is IDLE and the report says
                                     * SETTLE for this call        */
        return VDOG_ERR_PRUNER_STATE;
    }

    if (jx == 0u && ox == 0u) {
        /* No journal, no `.old`. With J absent the settle mutates NOTHING:
         * an orphan scratch (E-10) and an intent that claims a swap which left
         * no trace (E-9) are both 1.7's probe's business, not ours. */
        p->rot_settled = 1u;
        po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_RESIDUE);
        p->rot_phase = VDOG_PRUNE_OLD_IDLE; /* the reconciler is not a phase
                                     * of the act: at rest the card
                                     * is IDLE and the report says
                                     * SETTLE for this call        */
        return VDOG_ERR_PRUNER_STATE;
    }

    if (ox != 0u && odir == 0u) {
        if (ipx == 0u) {
            /* E-8: a 1.7-era `.old` with no record is salvage's residue, not
             * ours - and vdog_salvage.c:7201 is the only thing on main that
             * removes one. Leave it; report the residue. */
            p->rot_settled = 1u;
            po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_RESIDUE);
            p->rot_phase = VDOG_PRUNE_OLD_IDLE; /* the reconciler is not a phase
                                     * of the act: at rest the card
                                     * is IDLE and the report says
                                     * SETTLE for this call        */
            return VDOG_ERR_PRUNER_STATE;
        }
        if (jx != 0u && jdir == 0u) {
            /* E-4 / E-5 / E-11: the swap landed and something was owed behind
             * it. The token must describe BOTH files, or the settle is looking
             * at a state no S1..S9 produced and removes nothing at all. */
            if (jdir != 0u || jsz != rec.new_bytes ||
                osz != rec.pre_bytes || rec.new_bytes >= rec.pre_bytes) {
                p->rot_settled = 1u;
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_RESIDUE);
            p->rot_phase = VDOG_PRUNE_OLD_IDLE; /* the reconciler is not a phase
                                     * of the act: at rest the card
                                     * is IDLE and the report says
                                     * SETTLE for this call        */
                return VDOG_ERR_PRUNER_STATE;
            }
            /* §4.7's verdict M3, applied where it bites: this path REMOVES
             * an archive the swap already retired, so its licence is the
             * record's own CRC plus the two lengths of the four-tuple that
             * were just checked - NOT a scan. Reading a multi-KiB `.old` in
             * order to delete it would spend the frozen metadata cap on a
             * file whose contents decide nothing here. A scan belongs to the
             * ONE path that PUBLISHES a `.old` it never wrote (E-6a). */
            before = p->allocated_bytes;
            rc = po_remove(&a, a.op);
            if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
                out->reclaim_unreported = 1u; /* the bytes stay owed */
                p->rot_settled = 1u;
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_RESIDUE);
                return VDOG_ERR_PRUNER_CARD;
            }
            touched = 1u;
            if (pru_read_volume(p) == VDOG_OK) {
                after = p->allocated_bytes;
                out->bytes_reclaimed += pru_sub_saturating(before, after);
            } else {
                out->reclaim_unreported = 1u;
            }
        } else if (jx == 0u) {
            /* E-6 / E-6a: the true between-S5-and-S6 state, and what an S6
             * failure leaves when its in-call recovery also failed. Verify at
             * the `.old` path, promote only a file the scan says is whole, and
             * a promote credits NOTHING (§5.4: a rename frees no clusters). */
            if (a.meta_ops >= VDOG_PRUNE_OLD_SETTLE_OPS) {
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_NONE);
                return VDOG_ERR_PRUNER_BUDGET;
            }
            if (osz != rec.pre_bytes) {
                p->rot_settled = 1u;
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_RESIDUE);
            p->rot_phase = VDOG_PRUNE_OLD_IDLE; /* the reconciler is not a phase
                                     * of the act: at rest the card
                                     * is IDLE and the report says
                                     * SETTLE for this call        */
                return VDOG_ERR_PRUNER_STATE;
            }
            p->rot_scan_off = 0ull;
            rc = po_promote(p, a.op, a.jp, &rec, &promoted);
            if (rc == VDOG_ERR_PRUNER_BUDGET) {
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_NONE);
                return VDOG_ERR_PRUNER_BUDGET; /* resume the scan next call   */
            }
            if (rc != VDOG_OK) {
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_CARD_FAULT);
                return VDOG_ERR_PRUNER_CARD;
            }
            if (promoted == 0u) {
                /* E-6b: never promoted. The journal stays absent and the card
                 * goes to 1.7's probe, which owns a card with no journal. */
                p->rot_settled = 1u;
                po_mark(p, out, VDOG_PRUNE_OLD_SETTLE,
                        VDOG_PRUNE_OLD_WHY_RESIDUE);
            p->rot_phase = VDOG_PRUNE_OLD_IDLE; /* the reconciler is not a phase
                                     * of the act: at rest the card
                                     * is IDLE and the report says
                                     * SETTLE for this call        */
                return VDOG_ERR_PRUNER_STATE;
            }
            touched = 1u;
            p->accounting_valid = 0u;
            p->scan_complete = 0u;
            jx = 1u; /* WE just created the ledger: the fact is ours, no
                      * re-ask needed, and it is what makes the orphan scratch
                      * beside it removable under the rule below (E-6 leaves a
                      * `.tmp` standing next to the file it was swapped for). */
           out->journal_bytes_after = jsz; /* the promoted file, per its stat */
        } else {
            /* A directory where a file belongs: the card is answering something
             * this unit cannot read, so it mutates nothing. */
            p->rot_settled = 1u;
            po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_RESIDUE);
            p->rot_phase = VDOG_PRUNE_OLD_IDLE; /* the reconciler is not a phase
                                     * of the act: at rest the card
                                     * is IDLE and the report says
                                     * SETTLE for this call        */
            return VDOG_ERR_PRUNER_STATE;
        }
    }

    /* An orphan scratch is ours to clear whenever the journal STANDS, whether
     * or not a record exists (Q-v2 ruling 2): 1.7's probe never scans this
     * name, so leaving it would leak its clusters forever after an E-2-shape
     * crash. With J absent the branch above has already refused. Its unlink -
   * not the promote beside it - is what takes the before/after pair (§5.4). */
    if (tx != 0u && tdir == 0u && jx != 0u &&
        a.meta_ops < VDOG_PRUNE_OLD_SETTLE_OPS) {
        before = p->allocated_bytes;
        rc = po_remove(&a, a.tp);
        if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
            out->reclaim_unreported = 1u;
            p->rot_settled = 1u;
            po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_RESIDUE);
            return VDOG_ERR_PRUNER_CARD;
        }
        touched = 1u;
        if (pru_read_volume(p) == VDOG_OK) {
            after = p->allocated_bytes;
            out->bytes_reclaimed += pru_sub_saturating(before, after);
        } else {
            out->reclaim_unreported = 1u;
        }
    }

    /* The token goes LAST, and only once the work it licensed has answered:
     * while it stands, a later boot asks the same four questions and can reach
     * the same safe answer. An unverified token was refused above and is left
     * exactly where it is (E-7). */
    if (ipx != 0u && rec.ok != 0u && touched != 0u &&
        a.meta_ops < VDOG_PRUNE_OLD_SETTLE_OPS) {
        rc = po_remove(&a, ip);
        if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
            p->rot_settled = 1u;
            po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_RESIDUE);
            return VDOG_ERR_PRUNER_CARD;
        }
    }
    p->rot_settled = 1u;
    p->rot_scan_off = 0ull;
    p->rot_phase = VDOG_PRUNE_OLD_IDLE;
    po_mark(p, out, VDOG_PRUNE_OLD_SETTLE, VDOG_PRUNE_OLD_WHY_NONE);
    if (touched != 0u) {
        p->accounting_valid = 0u; /* clusters moved: re-ask before a figure   */
        p->scan_complete = 0u;
    }
    return VDOG_OK;
}