/*
 * vdog_prune_old.h - Stage 1.8B (docs/plans/1.8b-assignment.md): the HEALTHY
 * catalog journal rotation. This header is the PUBLISHED surface only: the
 * artifact names, the tunables, the phase and why enums, and the report the
 * host reads back. It declares NOTHING that mutates the card - the act lives
 * behind vdog_pruner_compact()/vdog_pruner_compact_settle(), which take the
 * pruner's own latch, and the package-private entry points live in
 * vdog_pruner_internal.h (never in library.json's "headers" list), so no
 * consumer outside the pruner pair can reach an unlatched door (verdict B5-3).
 *
 * The rotation compacts <root>catalog.jsonl by streaming it in its own append
 * order, re-rendering every KEPT row through the catalog's own canonical
 * builders (never a byte copy), and swapping the scratch in with the two
 * renames vdog_sd_rename() actually permits. It is a reader of the journal,
 * never of clips/, and it refuses outright on any damaged line: repairing
 * damage is 1.7's salvage job, not this one (D-8).
 *
 * Portability: pure C99 over the vdog_sd / vdog_catalog seams. No platform
 * header, no filesystem of its own, no card enumeration outside the vdog_sd
 * vtable, no clock read, no thread or timer. File-scope .bss is 0 B (the whole
 * resume set is instance state, §8).
 */
#ifndef VDOG_PRUNE_OLD_H
#define VDOG_PRUNE_OLD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- The four artifacts (D-11: the scratch is .swap.tmp, NEVER the
 * rebuild's own catalog.jsonl.tmp). Names are fixed strings; a test that
 * must tell them apart compares with strcmp (1.7's lesson: a strstr ruler
 * also matches every catalog.damaged-*). ---- */
#define VDOG_PRUNE_OLD_JOURNAL_NAME "catalog.jsonl"
#define VDOG_PRUNE_OLD_SWAP_NAME    "catalog.jsonl.old"
#define VDOG_PRUNE_OLD_SCRATCH_NAME "catalog.jsonl.swap.tmp"
#define VDOG_PRUNE_OLD_INTENT_NAME  "catalog.jsonl.old.intent"
#define VDOG_PRUNE_OLD_INTENT_MAX   256u /* Q2: v, pre/new sizes, pre/new
                                          * rows, last-row identity, CRC32 -
                                          * one line, one newline           */

/* ---- Tunables (the trigger thresholds; §4.5, §4.7) ---- */
#define VDOG_PRUNE_OLD_LINES_PER_CALL   32u  /* default cfg value           */
#define VDOG_PRUNE_OLD_MIN_DEAD_ROWS    64u  /* §4.5 trigger                */
#define VDOG_PRUNE_OLD_WASTE_DIVISOR     8u  /* dead >= journal / 8         */
#define VDOG_PRUNE_OLD_MIN_DEAD_BYTES 4096u  /* the FLOOR of the cluster
                                              * test; the real bar is
                                              * max(this, p->unit_bytes),
                                              * §4.5 item 6                 */
#define VDOG_PRUNE_OLD_SETTLE_OPS     12u    /* metadata-only settle, §5.5  */
#define VDOG_PRUNE_OLD_COMMIT_OPS        8u    /* §4.7's latched S4..S9
                                                * section, reservable BEFORE
                                                * the first byte of the token:
                                                * the intent's open/write/
                                                * close, the two renames, the
                                                * E-6a rollback rename, the
                                                * `.old` unlink and the token
                                                * unlink, with the plan's
                                                * "at least 8" as the bar    */
#define VDOG_PRUNE_OLD_STACK_MAX    2048u    /* per-frame budget, §8        */

/* The phase the act last stood in (or, for the settle, last inspected).
 * COMMIT is S4..S9 in ONE latch section (Q8); ACCOUNT is S10 (M1-2); there
 * is deliberately NO post-swap verify phase (Q8). Published, never
 * interpreted by the caller. */
typedef enum {
    VDOG_PRUNE_OLD_IDLE = 0,
    VDOG_PRUNE_OLD_SETTLE,
    VDOG_PRUNE_OLD_BUILD,
    VDOG_PRUNE_OLD_VERIFY_SCRATCH,
    VDOG_PRUNE_OLD_COMMIT,
    VDOG_PRUNE_OLD_ACCOUNT
} vdog_prune_old_phase_t;

/* Every member is reachable; T-A8 pins each one (M4). */
typedef enum {
    VDOG_PRUNE_OLD_WHY_NONE = 0,
    VDOG_PRUNE_OLD_WHY_UNDER_MIN,      /* dead_rows < MIN_DEAD_ROWS         */
    VDOG_PRUNE_OLD_WHY_LOW_WASTE,      /* dead_bytes < journal / 8          */
    VDOG_PRUNE_OLD_WHY_NO_CLUSTER,     /* dead_bytes < max(4096, unit)      */
    VDOG_PRUNE_OLD_WHY_NO_SCRATCH,     /* free cannot hold scratch+intent   */
    VDOG_PRUNE_OLD_WHY_UNACCOUNTED,    /* accounting_valid == 0             */
    VDOG_PRUNE_OLD_WHY_FULL,           /* state == VDOG_PRUNER_FULL         */
    VDOG_PRUNE_OLD_WHY_FAULT,          /* state == VDOG_PRUNER_FAULT   (L4) */
    VDOG_PRUNE_OLD_WHY_NOT_QUALIFIED,  /* the card is not QUALIFIED         */
    VDOG_PRUNE_OLD_WHY_ACTIVE,         /* an active clip                    */
    VDOG_PRUNE_OLD_WHY_LEASE,          /* a live lease / the downloader     */
    VDOG_PRUNE_OLD_WHY_PROTECTED,      /* [R1-#10] the card denied a clip the
                                        * module still holds a pin / lease /
                                        * active claim for: it is neither a
                                        * drop (that re-prices a protected
                                        * clip as free) nor a kept row (that
                                        * publishes bytes the card denies), so
                                        * the act publishes NOTHING          */
    VDOG_PRUNE_OLD_WHY_RESIDUE,        /* an unsettled intent: settle first */
    VDOG_PRUNE_OLD_WHY_MIN_VIABLE,     /* §4.7 budgets cannot finish the act*/
    VDOG_PRUNE_OLD_WHY_DAMAGED_JOURNAL,/* a trusted == 0 line (D-8)         */
    VDOG_PRUNE_OLD_WHY_TORN_TAIL,      /* eof == 1 with io_offset < size    */
    VDOG_PRUNE_OLD_WHY_CARD_FAULT,     /* the card refused a re-ask mid-act */
    VDOG_PRUNE_OLD_WHY_BUDGET          /* a metered face the call's ledger
                                        * could not fund: an honest park     */
} vdog_prune_old_why_t;

/* The report the host reads back. Every figure is the card's own answer or a
 * counter of what this unit did; nothing is estimated (§5.4). */
typedef struct {
    vdog_prune_old_phase_t phase_last;
    vdog_prune_old_why_t   why;
    uint8_t  completed;            /* 1 only on the retiring call           */
    uint8_t  reclaim_unreported;   /* verdict M5-1: an .old unlink the card
                                    * refused; the bytes are owed (§5.4)    */
    uint64_t journal_bytes_before, journal_bytes_after;
    uint64_t dead_rows_dropped, rows_kept;
    uint64_t reserve_rows_seen, reserve_rows_emitted; /* D-9: <= 1          */
    uint64_t bytes_reclaimed;      /* volume-delta only, §5.4               */
    uint64_t intent_version;       /* [R2-#4] the version a foreign token
                                    * NAMED, when intent_version_unknown is
                                    * 1; meaningless otherwise                */
    uint8_t  intent_version_unknown; /* [R2-#4] the settle found a record
                                      * that opened legibly and named a
                                      * version this build does not sign:
                                      * reported, not destroyed (§5.2)      */
    uint32_t driver_ops_last;      /* card ops the last call was charged    */
    uint32_t meta_ops_last;        /* [R1-#9] the metadata faces WITHIN that
                                    * price: opens/writes/closes folded into
                                    * one face each, the two renames, the
                                    * unlinks and every metered stat. Reported
                                    * as the act pays them, so a refusal that
                                    * parked mid-section still says what it
                                    * cost                                    */
} vdog_prune_old_report_t;

#ifdef __cplusplus
}
#endif

#endif /* VDOG_PRUNE_OLD_H */
