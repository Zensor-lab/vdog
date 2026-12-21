/* vdog_pruner_internal.h - the package-private seam between the two units
 * this stage adds to the pruner: vdog_pruner.c (the eviction pass, the pin
 * and lease doors, the boot settle) and vdog_prune_old.c (the healthy
 * catalog.jsonl rotation, Stage 1.8B §4).
 *
 * WHY THIS EXISTS AT ALL (1.8B §3.5, Plan v2 [B5-3], ruling Q1)
 *
 * The rotator must use the pruner's EXISTING authorities - the stat ledger,
 * the clip proof, the volume read, the path derivation - because a second
 * implementation of any of them is a second opinion about one durable fact,
 * which is the defect class this project closes. It must not use them through
 * a published header, because they are not a contract with anybody outside
 * this module: vdog_pruner.h says what a caller may ask, and none of these
 * are that. So they travel here, and this header is deliberately NOT in
 * library.json's "headers" list - the packaged artifact cannot see it, the
 * purity census counts it as a core source file, and any other unit that
 * includes it is a review finding rather than an accident.
 *
 * Everything below is DEFINED in vdog_pruner.c. vdog_prune_old.c may only
 * call them while it holds the pruner's section (§4.6): the latch is what
 * makes pru_read_volume() a trustworthy observation rather than a race.
 */
#ifndef VDOG_PRUNER_INTERNAL_H_
#define VDOG_PRUNER_INTERNAL_H_

#include <stddef.h>
#include <stdint.h>

#include "vdog_pruner.h"

#ifdef __cplusplus
extern "C" {
#endif

/* "No dead row is waiting to be folded" (§7.1). The scanner publishes a byte
 * offset the callback cannot know is a row's END until the row after it (or
 * the end of the file) has been reached, so dead_bytes is a DEFERRED fold and
 * this is the sentinel for "nothing pending". A journal cannot be 2^64 bytes
 * long, so the sentinel is not a legal offset. */
#define PRU_DEAD_FOLD_NONE UINT64_MAX

/* The per-section stat ledger (vdog_pruner.c:517): both halves must agree
 * before a stat is asked (1.8A [R2-F6] - cfg.stat_budget bounds a section AND
 * the whole call through stats_lease, so weakening one alone is not a
 * mutation that moves a figure). */
typedef struct {
    uint32_t stats_left;
    uint32_t stats_used;
} pru_budget_t;

/* Start a ledger from the instance's own figures (vdog_pruner.c:529). A
 * rotator S-section takes one of these and hands it to pru_stat()/
 * pru_prove_clip(), exactly as the eviction pass's phases do. */
void pru_budget_start(const vdog_pruner_t *p, pru_budget_t *b);

/* One bounded stat through the pruner's ledger (vdog_pruner.c:545): NOT_FOUND
 * answers exists=0/OK, any other card refusal answers
 * VDOG_ERR_PRUNER_CARD. It spends BOTH ledgers, so a caller that ran out
 * learns BUDGET rather than asking the card. */
int pru_stat(vdog_pruner_t *p, pru_budget_t *b, const char *path,
             uint8_t *exists, uint8_t *is_dir, uint64_t *size);

/* The ONE "is this a clip?" authority (vdog_pruner.c:599): manifest bytes +
 * both media at their declared sizes + no tombstone + no active.json + the
 * facts the manifest states. The rotator asks it for every row it keeps
 * (§4.4) and the eviction pass asks it for everything it prices, so the two
 * can never disagree about what a clip is. */
/* [R1-#10] the three-source protection answer (active / pin / lease), pure
 * RAM, zero card asks: the SAME predicates the classification pass consults,
 * so "is this clip one we hold claims for" has one answer in this module. The
 * rotation asks it before it drops a row the card denies. */
int pru_protected_answer(const vdog_pruner_t *p, const char *clip_id);

int pru_prove_clip(vdog_pruner_t *p, pru_budget_t *b,
                   const char *clip_id, uint8_t row_is_claim,
                   uint64_t row_order,
                   const vdog_catalog_entry_t *row,
                   vdog_manifest_facts_t *facts, uint64_t *alloc_out);

/* One metadata face on the SAME ledger a stat pays (vdog_pruner.c): an
 * unlink is a card op like any other, charged to the call's stat allowance,
 * to the lease, and to p->stats_spent, so driver_ops_last is what the unit
 * was billed and not what it chose to remember. Answers
 * VDOG_ERR_PRUNER_BUDGET, without touching the card, when the ledger cannot
 * pay. The driver's own verdict travels back for the caller to judge. */
int pru_remove(vdog_pruner_t *p, pru_budget_t *b, const char *path);

/* The rename face of the same rule: the driver's verdict travels (the caller
 * must tell EXISTS from IO from OK), the ledger is paid first. */
int pru_rename(vdog_pruner_t *p, pru_budget_t *b,
               const char *from, const char *to);

/* One metadata face that is not a single driver call but the open/work/close
 * sequence around one: a file visit is ONE face, so a settle that promises
 * twelve metadata ops (§5.5) and an act that promises never to split S4..S9
 * across a latch release (§4.7) are both bounded by the figure the ledger
 * actually holds rather than by a count of the calls someone remembered. */
int pru_meta_face(vdog_pruner_t *p, pru_budget_t *b);

/* [R2-#7] Bill the driver calls a bounded SCAN actually made. A
 * vdog_catalog_scan_lines_from() walk opens, seeks, reads and closes through
 * the vdog_sd vtable behind the catalog's own chunk window, and until now
 * NONE of those calls were stamped: a rotation that walked the journal for
 * hundreds of card calls reported driver_ops_last as if it had asked nothing.
 * The scanner now counts every vdog_sd_* it issues and hands the figure back;
 * this folds it into the ONE ledger every other card visit pays, so
 * p->stats_spent (and with it report.driver_ops_last at every po_mark door)
 * is the card's billing and never a recollection. */
void pru_bill_scan_ops(vdog_pruner_t *p, uint32_t ops);

/* Re-ask the card's volume and refresh total/free/unit; a refusal clears
 * accounting_valid/scan_complete/figures_derived (vdog_pruner.c:1216). */
int pru_read_volume(vdog_pruner_t *p);

/* The derivation (§4.1): pool, allocated, headroom, need and the applied
 * protection limit, all pure arithmetic out of the figures
 * pru_read_volume() last put in the instance. [R1-#7] The rotator asks it
 * too: allocated_bytes has exactly ONE writer, and a byte figure used as a
 * threshold - or as one side of a credit window - that was not produced by
 * this function is not the card's answer, it is a memory of one. */
int pru_derive(vdog_pruner_t *p);

/* Saturating unsigned subtract (vdog_pruner.c:83): the ONE credit primitive
 * (§5.4) - never a raw minus. */
uint64_t pru_sub_saturating(uint64_t a, uint64_t b);

/* <root><rel> through the catalog's ONE path derivation (vdog_pruner.c:427).
 * The rotator never hand-builds a path: the card's own recording gate then
 * judges the result exactly as it judges the eviction pass's. */
int pru_path(const vdog_catalog_t *cat, const char *rel, char *out, size_t cap);

/* Does the mounted authority still hold a claim the card cannot see
 * (vdog_pruner.c:1358): a lease row still marked used or a downloader? The
 * §4.5 item-4 gate asks THIS rather than re-deriving a lease predicate, so the
 * rotation and the eviction pass can never disagree about "someone is holding
 * a clip" (one fact, one witness). */
uint8_t pru_holds_claims(const vdog_pruner_t *q);

/* The two entry points vdog_pruner.c's doors call. They are declared HERE and
 * not in vdog_pruner.h because they are not a contract with a caller: a host
 * asks vdog_pruner_compact()/vdog_pruner_compact_settle(), which hold the
 * section around them (§4.6). Each answers VDOG_OK or one of the pruner codes
 * §4.9's table names, and leaves its phase/why in the instance and in *out. */
int vdog_prune_old_run(vdog_pruner_t *p, vdog_prune_old_report_t *out);
int vdog_prune_old_settle(vdog_pruner_t *p, vdog_prune_old_report_t *out);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_PRUNER_INTERNAL_H_ */
