/*
 * vdog_pruner — Stage 1.8 (docs/plans/1.8-assignment.md): rolling pruning and
 * storage accounting. THE storage-policy authority: what the card holds, what
 * may not be touched, what comes off first, and what space was actually given
 * back.
 *
 * One module on purpose (§4.0). Accounting, protection and eviction share one
 * translation unit because "may this clip go?" must have exactly one reader:
 * the guard re-check and the durable deletion intent live behind the same
 * file-scope re-entrancy latch with no caller code in between, which is the
 * only way "no deletion race" is mechanical rather than hoped for. The
 * catalog stays the authority on journal rows, salvage on recovery, the
 * segment writer on what is active; this file is the authority on SPACE and
 * PROTECTION and nothing else.
 *
 * Portability: pure C99 over the vdog_sd / vdog_catalog / vdog_salvage seams.
 * No platform header, no filesystem of its own, no card enumeration outside
 * the vdog_sd vtable, no clock read anywhere in the eviction path (§5.1), and
 * no thread or timer. The instance is CALLER-OWNED and O(1)-sized: it holds
 * every buffer, and the only file-scope state in vdog_pruner.c is the
 * re-entrancy latch, the instance stamp counter and the ONE live-authority
 * pointer (three words, 12 B of .bss, §8 [H1] as this stage now holds itself
 * to [R7-#1]).
 *
 * Nothing here is registered in the application: no boot hook, no socket, no
 * route, no settings store, no contracts or specs field. The figures the
 * interface needs (§5.6) are PRODUCED here so no later stage can invent its
 * own arithmetic.
 */
#ifndef VDOG_PRUNER_H
#define VDOG_PRUNER_H

#include <stddef.h>
#include <stdint.h>

#include "vdog_catalog.h"
#include "vdog_prune_old.h"
#include "vdog_sd.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Disjoint Stage 1.8 error block (§4.6) -----------------------------
 * -140 .. -157. -131..-139 stays reserved for later stages; -158/-159 are
 * the Stage 1.9 clock block (VDOG_ERR_CLOCK_FMT / VDOG_ERR_CLOCK_JUMP in
 * vdog_clock.h), -160..-169 the Stage 1.9 settings block, and -170..-177
 * the Stage 1.10 supervisor block (vdog_supervisor.h). -178+ are FREE
 * (claimed by nobody: a later stage asks, it does not take).
 * The block joins the pairwise-distinctness case in
 * test_vdog_segment_contract.c, which must keep listing every earlier code
 * INCLUDING -130 VDOG_ERR_SALVAGE_DEFER_FULL, so the block is proven distinct
 * from the whole prior set and not merely from its neighbour [H2].
 * [R4-F1] One code beyond the plan's -140..-155 block is now claimed: the
 * writer's set_active() door is SERIALIZED on the module latch, and "a pass
 * is inside right now, ask again" must not share a number with "your
 * instance is dead" - the first is a retry and the second is a bug, and one
 * verdict cannot tell the writer which to do. DISCLOSED plan deviation
 * (docs/plans/1.8-assignment.md §4.6 reserves -156). */
#define VDOG_ERR_PRUNER_STATE          (-140) /* not initialised / not
                                                * QUALIFIED / nested call    */
#define VDOG_ERR_PRUNER_RANGE          (-141) /* an impossible capacity
                                                * figure, an op that would
                                                * overflow, or the books
                                                * over-committing (§4.3)     */
#define VDOG_ERR_PRUNER_NO_CAPACITY    (-142) /* the volume or the geometry
                                                * cannot be answered: refuse,
                                                * never estimate             */
#define VDOG_ERR_PRUNER_BUDGET         (-143) /* bounded pass parked; call
                                                * again (progress was made)  */
#define VDOG_ERR_PRUNER_NO_EVICTABLE   (-144) /* full: nothing eligible     */
#define VDOG_ERR_PRUNER_TOMBSTONE      (-145) /* intent refused => NOTHING
                                                * was deleted                */
#define VDOG_ERR_PRUNER_DELETE         (-146) /* a delete refused; the intent
                                                * stays for boot to converge */
#define VDOG_ERR_PRUNER_QUOTA          (-147) /* pin refused (QUOTA)        */
#define VDOG_ERR_PRUNER_PRESSURE       (-148) /* refused under pressure     */
#define VDOG_ERR_PRUNER_LEASE_LIMIT    (-149) /* lease quota (LEASE_LIMIT)  */
#define VDOG_ERR_PRUNER_GONE           (-150) /* absent or tombstone-owned   */
#define VDOG_ERR_PRUNER_PROTECTED      (-151) /* refused to act on an
                                                * active/pinned/leased clip  */
#define VDOG_ERR_PRUNER_CARD           (-152) /* the card refused the
                                                * accounting (never
                                                * autoformat)                */
#define VDOG_ERR_PRUNER_LEASE_EXPIRED  (-153) /* the lease's ttl elapsed     */
#define VDOG_ERR_PRUNER_CONFLICT       (-154) /* a second lease for a clip
                                                * another handle holds, or
                                                * the one-downloader cap; on
                                                * the pin side, the contract's
                                                * same-id-different-content
                                                * 409                        */
#define VDOG_ERR_PRUNER_NOT_FOUND      (-155) /* no live lease for that
                                                * handle (NOT_FOUND)         */
#define VDOG_ERR_PRUNER_CAPACITY       (-157) /* [R7-#1] another instance is
                                                * the module's live authority
                                                * already: ONE pruner per
                                                * device is what keeps §5.5's
                                                * lease promise true, because
                                                * a second one deletes with a
                                                * state that cannot see the
                                                * first one's leases, pins or
                                                * active clip. The refused
                                                * init read nothing, wrote
                                                * nothing and displaced
                                                * nothing. NOT BUSY: a BUSY
                                                * caller may retry the same
                                                * call; a CAPACITY caller
                                                * must first give the live
                                                * instance back with
                                                * vdog_pruner_deinit()      */
#define VDOG_ERR_PRUNER_BUSY           (-156) /* a pass or another door
                                                * holds the section: THIS call
                                                * changed nothing - retry
                                                * [R4-F1] (a disclosed claim
                                                * of the plan's reserved
                                                * slot)                      */
/* Feature marker for the serialized writer's door: a battery that must compile
 * against a baseline without it (the parent-overlay measurement) poses the BUSY
 * face only when this is defined, exactly as the 1.7 battery gated on
 * VDOG_SALVAGE_FOLD_CKPT. Nothing in the product reads it.                   */
#define VDOG_PRUNER_HAS_BUSY 1u
/* Feature marker for the second-live-instance capacity refusal [R7-#1] (in
 * rounds 3-6 the same code refused a THIRD instance and accepted a second): a
 * battery that poses it against a baseline without the verdict (the
 * parent-overlay measurement) gates the pose on this, exactly as the BUSY
 * face above does.                                                          */
#define VDOG_PRUNER_HAS_CAPACITY 1u

/* ---- Frozen bounds and declared engineering constants (§4.2, §5.5) ----- */

/* The two-bundle bar's per-bundle reserve. firmware.md §5 asks for a margin
 * QUALIFIED BY MEASUREMENT: this value is NOT qualified. It is a named
 * engineering placeholder whose qualification belongs to Stage 1.15's
 * qualified-card soak, and until that lands its status is UNVERIFIED in the
 * PR. Everything this file guarantees about the threshold is arithmetic. */
#define VDOG_PRUNE_MARGIN_BYTES (1u * 1024u * 1024u)

/* The frozen contract figure (protected_ceiling_bytes): never more than this
 * may be held out of the rolling pool by pins. */
#define VDOG_PROTECTED_CEILING_BYTES 2000000000ull

/* Frozen contract shapes (interfaces.md §4), taken rather than invented. */
#define VDOG_PRUNER_MAX_CLIPS_PER_EVENT 10u   /* DeviceEventRequest bound     */
#define VDOG_PRUNER_EVENT_ID_CHARS      36u   /* canonical lowercase UUID     */
#define VDOG_PRUNER_LEASE_SLOTS         2u    /* concurrent clip leases       */
#define VDOG_PRUNER_MAX_DOWNLOADERS     1u    /* one downloading client       */
#define VDOG_PRUNER_LEASE_DEFAULT_S     300u  /* default ttl                  */
#define VDOG_PRUNER_LEASE_MAX_S         3600u /* accepted ttl ceiling         */

/* Bounded work per call (§5.2). The candidate register is a fixed oldest-K
 * array inside the instance, so a 10 TB card costs the same RAM as a 4 GiB
 * one; K = 8 keeps the register near 576 B. */
#define VDOG_PRUNER_REGISTER_K       8u
#define VDOG_PRUNER_DEFAULT_MAX_DELETIONS 4u
#define VDOG_PRUNER_DEFAULT_SCAN_LINES    64u
#define VDOG_PRUNER_DEFAULT_STAT_BUDGET   256u

/* [R1-F6][R2-F6] The smallest per-CALL stat grant in which ONE deletion can
 * complete, counted on the DRIVER (FFS_calls[FFS_OP_STAT] in the regression
 * case): T0's proof, the manifest probe's own stat, T1's three guards and
 * the post-delete re-look. vdog_pruner_init REFUSES a cfg.stat_budget below
 * this: a caller that cannot fund the smallest act it is asking for has a
 * configuration bug, not a budget, and a grant that parks in T1 forces the
 * next call to re-pay T0 for the same candidate forever.                    */
#define VDOG_PRUNER_DELETE_MIN_STATS      10u
#define VDOG_PRUNER_DEFAULT_DIR_ENTRIES   256u

/* The pin cache (§5.4): a fixed-capacity array, NOT an unbounded map. The
 * durable records under <root>protection/events/ are the authority; this is a
 * cache that REFUSES a further pin (fail closed, counted, named reason) when
 * full [H1]. 32 distinct pinned clips is the declared working set. */
#define VDOG_PRUNER_PIN_SLOTS  4u
#define VDOG_PRUNER_PIN_CLIPS 32u
#define VDOG_PRUNER_DIGEST_CHARS 32u /* hex chars of SHA-256(event_id)       */

/* The value that separates a live lease record from a stale or forged handle,
 * in the image of vdog_sd_handle_t: a superseded slot can never alias a later
 * grant (§5.1 [H2]). */
#define VDOG_PRUNER_LEASE_MAGIC 0x50524C73u /* 'PRLs' */
#define VDOG_PRUNER_MAGIC       0x5052554eu /* 'PRUn' */

/* The contract's fault vocabulary for the FULL state (§5.7). */
#define VDOG_PRUNER_FAULT_NO_EVICTABLE "NO_EVICTABLE_SPACE"

typedef enum {
    VDOG_PRUNER_IDLE = 0,   /* headroom_bytes >= need_bytes                  */
    VDOG_PRUNER_PRUNING,    /* short, eligible candidates remain             */
    VDOG_PRUNER_FULL,       /* short and NO eligible candidate exists        */
    VDOG_PRUNER_FAULT       /* the card refused the accounting               */
} vdog_pruner_state_t;

/* Caller-supplied configuration. NOTE (§5.1 as amended by the Lead's plan
 * check): there is deliberately NO clock here. Nothing in this module reads a
 * clock; the four lease entry points take `now_us` as an ARGUMENT, which is
 * what makes "pruning never consults the clock" structural instead of a
 * promise (T-8 pins it with a call counter that must stay 0). */
typedef struct {
    uint32_t max_deletions;      /* 0 => VDOG_PRUNER_DEFAULT_MAX_DELETIONS   */
    uint32_t scan_lines_budget;  /* lines per Phase A walk; 0 => default     */
    uint32_t stat_budget;        /* vdog_sd_stat calls per call; 0 => default */
    uint32_t dir_entry_budget;   /* dir_read entries per protection walk      */
    uint64_t protected_max_bytes;/* the configured limit; the APPLIED limit
                                  * is min(ceiling, this, pool - need)     */
    uint32_t max_clip_leases;    /* 0 => frozen 2; may not EXCEED it          */
    uint32_t default_lease_s;    /* 0 => frozen 300; may not exceed 3600      */
    /* Stage 1.8B (§4.10): rows the healthy rotation emits per call. 0 =>
     * VDOG_PRUNE_OLD_LINES_PER_CALL; 1..VDOG_PRUNE_OLD_LINES_PER_CALL
     * accepted; anything larger refuses vdog_pruner_init() with
     * VDOG_ERR_INVALID_ARG, exactly as max_clip_leases and default_lease_s
     * are validated (a tunable validated at init is one a test can pin).  */
    uint32_t old_lines_per_call;
} vdog_pruner_cfg_t;

/* One register entry: a candidate the walk proved and priced. ~72 B, K of
 * them, all inside the instance. */
typedef struct {
    char     clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t capture_order;
    uint64_t alloc_bytes;
    uint64_t duration_us;
    uint8_t  used;
    uint8_t  evicted;    /* T3 completed for this entry in an earlier call   */
} vdog_pruner_cand_t;

/* One cached pin record (§5.4). `digest` is the file name's binding identity
 * (32 lowercase hex chars of SHA-256 over the event id), never the client's
 * string pathed. */
typedef struct {
    uint8_t  used;
    uint32_t gen;
    char     digest[VDOG_PRUNER_DIGEST_CHARS + 1u];
    uint32_t n_clips;
    /* [R2-F1] which pclip[] entries THIS record paid for, by slot index. A
     * refresh sweep must be able to let go of a record the card no longer
     * holds WITHOUT re-reading it (its bytes may be gone), and the exact
     * figure to give back is the one this record brought - the same [T-6]
     * rule unpin follows. A slot cannot be reused under a live bit: a clip
     * leaves the map only at refcount 0, and this record's bit is what keeps
     * that refcount above zero.                                              */
    uint32_t clip_bits;
} vdog_pruner_pin_ev_t;

typedef struct {
    char     clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t alloc_bytes; /* what this clip costs, priced ONCE when it first
                           * enters the map: unpin leaves with exactly what it
                           * brought, with no second measurement to disagree  */
    uint16_t refcount;   /* bytes leave protected_bytes only at refcount 0:
                          * overlapping events SHARE the count and never
                          * double-count a clip (firmware.md §8)             */
    uint8_t  used;
} vdog_pruner_pin_clip_t;

/* One lease slot (§5.5). RAM-only by design [Q5]: a reboot ends the network
 * session, and a durable lease would protect footage nobody is reading. */
typedef struct {
    uint8_t  used;
    uint32_t gen;
    char     clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t expires_us; /* absolute, computed from the CALLER's now_us      */
    uint32_t ttl_s;      /* the grant's own ttl: a renew extends by THIS     */
    uint8_t  downloading;/* counts against VDOG_PRUNER_MAX_DOWNLOADERS       */
} vdog_pruner_lease_rec_t;

/* The caller's lease handle: a VALUE stamped magic + slot + generation, so a
 * stale or forged one can never alias a later grant [H2]. [R1-F8] carries the
 * stamping instance's owner word too: a re-initialised pruner restarts its
 * slot generations at 1, so magic + slot + generation alone would let a
 * handle from a PREVIOUS instance free a same-slot grant of the next one.
 * The handle is still a value type: no pointers, no references. */
typedef struct {
    uint32_t magic;
    uint16_t slot;
    uint32_t generation;
    uint32_t owner; /* the stamp of the vdog_pruner_t that issued it [R1-F8] */
} vdog_pruner_lease_t;

/* Status figures this module is the SINGLE source of (§5.6 [M2]): the route
 * layer projects StorageStatus and capabilities from these and cannot invent
 * its own arithmetic. Every byte figure is UNDEFINED while
 * accounting_valid == 0 — interfaces.md §4 forbids presenting an unmeasured
 * figure as a measured zero, so the caller emits NULL from that bit, never
 * this struct's zeroes. */
typedef struct {
    uint8_t  mounted;                  /* the card is QUALIFIED              */
    uint8_t  accounting_valid;         /* a complete pass has finished [M2]  */
    uint8_t  accounting_overrun;       /* books over-commit: refused (§4.3)  */
    uint8_t  protection_walk_complete; /* a full pin walk finished [M3]      */
    uint64_t total_bytes;              /* as the card reported it            */
    uint64_t free_bytes;               /* as the card reported it            */
    uint64_t pool_bytes;               /* floor(total * 0.85), the one 85 %  */
    uint64_t allocated_bytes;          /* total - free, never underflowed    */
    uint64_t rolling_bytes;            /* unpinned finalized + the active    */
    uint64_t protected_bytes;          /* DISTINCT pinned clips, once each   */
    uint64_t overhead_bytes;           /* the residual of the identity       */
    uint64_t retained_duration_s;      /* sum of valid UNPROTECTED durations */
    uint64_t headroom_bytes;           /* pool - allocated, floored at 0     */
    uint64_t need_bytes;               /* 2 * bundle_max_bytes(unit) (§4.2)  */
    uint64_t applied_protected_limit_bytes; /* min(ceiling, configured,
                                             * pool - need) (§4.3)           */
    uint64_t configured_protected_max_bytes;
    uint32_t max_clip_leases;
    uint32_t default_lease_s;
    vdog_pruner_state_t state;
    const char *fault_code;            /* VDOG_PRUNER_FAULT_NO_EVICTABLE or
                                        * NULL: the contract's enum spelling  */
    uint8_t  compaction_needed;        /* dead rows make the journal worth a
                                        * healthy rotation (1.8B measures it) */
    uint64_t dead_rows;                /* trusted clip rows that no longer
                                        * prove on disk                       */
    /* Stage 1.8B (§4.2, §7): the two figures the healthy-rotation trigger
     * reads and the last rotation verdict. dead_bytes and journal_bytes are
     * UNDEFINED while accounting_valid == 0, like every byte figure here
     * (interfaces.md §4: NULL from the bit, never these zeroes). */
    uint64_t dead_bytes;               /* deferred fold, §7.1: bytes of the
                                        * dead rows a COMPLETE pass committed */
    uint64_t journal_bytes;            /* bytes the last completed pass read
                                        * to EOF (§7.2); pure arithmetic, no
                                        * new stat on the shipped doors       */
    uint8_t  rotation_phase;           /* vdog_prune_old_phase_t of the last
                                        * compact()/compact_settle() on this
                                        * instance                            */
    uint8_t  compaction_why;           /* vdog_prune_old_why_t of that last
                                        * refusal; WHY_NONE once completed    */
    uint64_t scan_offset;              /* where the resumable walk stands     */
    uint32_t scanned_lines;            /* lines consumed by the last pass     */
} vdog_pruner_status_t;

/* One pass's account (§5.2 T6). Every counter is a claim a reviewer can check
 * against the card; nothing here is estimated. */
typedef struct {
    vdog_pruner_state_t state;
    uint8_t  resumed;                /* a parked pass continued              */
    uint8_t  shed_work;              /* FULL: transfer/preview back off      */
    uint8_t  close_active_requested; /* FULL: recorder closes safely (§5.7)  */
    uint8_t  accounting_overrun;
    uint32_t scanned_lines;
    uint64_t scan_offset;
    uint32_t clips_evicted;          /* T3 completed                          */
    uint64_t bytes_reclaimed;        /* ONLY what the card reported (T4)      */
    uint32_t tombstones_written;     /* T2 durable                           */
    uint32_t tombstones_retired;     /* T3's last act [B4]                    */
    uint32_t tombstone_refused;      /* T2 refused: zero files deleted        */
    uint32_t prune_incomplete;       /* T3 left the tree; the intent stays    */
    uint32_t reclaim_unreported;     /* a full delete the card credited 0 for */
    uint32_t stale_candidates;       /* T0 re-prove refused                   */
    uint32_t protected_skips;        /* T1 refused (any of the three sources) */
    uint32_t order_collisions;       /* two distinct clips genuinely sharing
                                      * an order — the ONLY thing this
                                      * counts [B3]                           */
    uint64_t headroom_bytes;
    uint64_t need_bytes;
} vdog_pruner_report_t;

/* The caller-owned instance. O(1) RAM regardless of card size [H1]. Its
 * declared ceiling is 4096 bytes and T-14 pins the measured figure; the pin
 * cache and the candidate register are fixed arrays INSIDE it, so a full cache
 * refuses instead of growing. */
typedef struct {
    uint32_t magic;
    vdog_sd_t *sd;
    vdog_catalog_t *cat;
    vdog_pruner_cfg_t cfg;

    /* the accounting snapshot: the only place these figures live */
    vdog_pruner_state_t state;
    uint8_t  accounting_valid;
    uint8_t  accounting_overrun;
    uint8_t  protection_walk_complete;
    uint8_t  mounted;
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint64_t allocated_bytes;
    uint64_t pool_bytes;
    uint64_t headroom_bytes;
    uint64_t need_bytes;
    uint64_t applied_protected_limit_bytes; /* min(ceiling, configured,
                                             * pool - need) (§4.3)          */
    uint64_t protected_bytes;
    uint64_t rolling_bytes;
    uint64_t overhead_bytes;
    uint64_t sum_unprotected_duration_us; /* retained_duration_s = this/1e6  */
    uint64_t dead_rows;
   uint64_t dead_bytes;     /* the deferred fold (§7.1): bytes of the dead rows
                              * a COMPLETED pass committed */
    uint64_t journal_bytes;    /* bytes the last COMPLETED pass read: the size
                                * the compaction trigger and its scratch bar
                                * are judged against (captured at the pass's
                                * EOF, before scan_offset is let go) */
    uint64_t unit_bytes;       /* the allocation unit, once PROVEN legal     */
    uint8_t  unit_valid;       /* 0 until qualification answered it          */

    /* the writer's clip: named by the writer, priced by this module */
    char     active_clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t active_generation;
    uint64_t active_clip_bytes;
    uint8_t  have_active;
    /* [R4-F1] The writer's word is applied ONLY under the module latch, and
     * set_active() takes that same latch: there is no mailbox any more. A
     * round-2/3 design remembered the request in instance fields and let the
     * next door apply it, and a pass that drained the mailbox at its point of
     * no return then deleted a clip the writer named a moment LATER - the
     * last check had already passed, so the request could never be observed.
     * Serialization makes that shape impossible: while a pass holds the
     * latch the writer's door answers VDOG_ERR_PRUNER_BUSY and moves
     * NOTHING, and an accepted call has already landed before it returns.
     * id[0] == '\0' in active_clip_id means "no active clip".               */

    /* Phase A state: the resumable walk plus the bounded oldest-K register */
    uint64_t scan_offset;
    /* §7.1: the dead row whose SIZE is not knowable in its own branch. The
     * scanner advances *io_offset only AFTER the callback returns OK, so the
     * row's byte count is a difference of two offsets the scanner published -
     * folded at the start of the next row or at the EOF flush. UINT64_MAX
     * means "nothing pending": a journal can never be that long.            */
    uint64_t dead_fold_off;
    uint8_t  scan_complete;
    uint8_t  pass_open;      /* 1 while a pass is accumulating its buckets   */
    /* [R3-F5] a candidate was retired on a CARD answer and the journal has
     * not been walked to its end since: the empty register is not yet a
     * verdict, and this survives across budget-separated calls so a batch
     * answered over three grants cannot end in a FULL nobody asked for.
     * Cleared only where a pass closes over the whole journal.              */
    uint8_t  rescan_owed;
    /* [R5-#5] a clip's tree REALLY came down since the last completed walk.
     * rescan_owed answers "a row was answered on a card fact"; this answers
     * "the card has strictly less on it than the books were built from",
     * which is the fact a FULL verdict has to be re-checked against: seven
     * deletions paid for by earlier grants, a final grant that loses its
     * last candidate to a lease, and nothing left to delete THIS call would
     * otherwise report NO_EVICTABLE over a clean clip no walk has visited
     * since those bytes came back. Set by the ONE act that really takes a
     * clip's tree down; cleared only where a pass closes over the whole
     * journal, so it cannot rescan for ever [B4][T-13].                    */
    uint8_t  deleted_since_scan;
    uint8_t  scan_overflow;  /* the last COMPLETED walk could not HOLD what
                              * it proved: a proven candidate stood BEHIND the
                              * oldest-K set [R1-F4], or an incumbent was
                              * DISPLACED out of it by an older arrival
                              * [R2-F2]. It is what separates "the register
                              * happened to be full of answered entries" from
                              * an honest FULL when a pass advances past an
                              * answered batch [B4][T-13].                    */
    uint32_t scanned_lines;
    uint32_t register_next;  /* next eviction position, NOT a count  */
    uint32_t register_live;  /* entries that remain evictable        */
    uint32_t order_collisions_seen; /* distinct clips genuinely sharing one
                                     * capture_order — the ONLY thing the
                                     * report's order_collisions counts [B3] */
    vdog_pruner_cand_t candidates[VDOG_PRUNER_REGISTER_K];

    /* protection caches (§5.4/§5.5): the authorities live on the card and in
     * the lease slots; these arrays are bounded and refuse when full */
    vdog_pruner_pin_ev_t    pins[VDOG_PRUNER_PIN_SLOTS];
    vdog_pruner_pin_clip_t  pclip[VDOG_PRUNER_PIN_CLIPS];
    vdog_pruner_lease_rec_t lease[VDOG_PRUNER_LEASE_SLOTS];
    uint32_t downloaders;

    /* The §5.4 protection walk: exactly ONE parked dir handle, owned by this
     * instance and closed at every abandonment path (the 1.7 discipline). A
     * parked handle, not a re-opened listing, keeps a budgeted walk
     * both cheap and COMPLETE: resuming by entry count would let a record that
     * landed at the skipped position go unseen while the walk still reported
     * itself finished, and pruning against a partial view of protection is the
     * one failure [M3] forbids. */
    vdog_sd_dir_t pin_dir;
    uint8_t  pin_dir_open;
    /* [R2-F7] The card refused to release the parked listing: the handle is
     * STILL open in the driver's ledger, so the next walk may not resume it
     * (the cursor stands behind whatever entry tripped the pass, and skipping
     * it would let a live record go un-answered into the EOF sweep). The
     * retry closes, re-opens and re-reads the tree from its first name.    */
    uint8_t  pin_walk_restart;
    /* [R1-F1] the ONE record whose pricing the budget interrupted. The dir
     * cursor is already past it when pru_prove_clip parks, so without this
     * checkpoint a resume would read the NEXT entry, reach EOF, call the
     * walk complete, and evict a clip the skipped record protects. The
     * digest, the id count and the per-id prices survive so the resume
     * re-reads that one record, continues pricing where it stopped, folds,
     * and only then advances the cursor. Cleared whenever the walk is left
     * (EOF fold, any abandonment path, fresh open).                          */
    uint8_t  pin_pend_valid;
    uint32_t pin_pend_n;
    uint32_t pin_pend_next; /* first id whose price is still owed            */
    char     pin_pend_digest[VDOG_PRUNER_DIGEST_CHARS + 1u];
    uint64_t pin_pend_prices[VDOG_PRUNER_MAX_CLIPS_PER_EVENT];
    /* [R1-F4] the selection floor Phase B advances past candidates it ASKED
     * and refused (a row the card no longer proves, .part residue, a
     * foreign intent). A refused batch must not be mistaken for "the card
     * is full": the next scan skips everything at-or-before the floor and
     * registers the clips BEHIND it, so the oldest-K register cannot stay
     * walled at eight answered entries forever. External invalidations
     * (set_active, a pin, a lease move, card removal) clear it - the
     * witnesses get re-asked then; a Phase-B continuation scan keeps it.   */
    uint8_t  beyond_valid;
    uint64_t beyond_order;
    char     beyond_id[VDOG_SEG_ID_CHARS + 1u];
    uint8_t  protection_dirty; /* a pin/unpin moved the tree since the last
                                * complete walk: the file is owed a re-read  */
    /* [R1-F2] has the §5.4 walk EVER completed for THIS mounted card? The
     * transient protection_walk_complete says "my view is current"; this
     * says "this instance has actually read the tree at least once", which
     * is the honest precondition for a NEW claim: an instance that has
     * never completed a walk holds an EMPTY CACHE, not an empty tree, and
     * a quota judged against it is a quota nobody measured. It is cleared
     * only when the card (the authority) goes away - a repair-time reset
     * of the view keeps the fact that the tree WAS read.                    */
    /* [R3-F2] the cache was DISCARDED by an error (a read the card refused,
     * a write that failed, a delete that would not land), not by the card
     * answering for the tree. While it stands, protected_bytes is an empty
     * figure nobody has reloaded, so a claim that would MOVE it is refused:
     * quota admission against a cache nobody read is how durable claims get
     * charged for nothing. Only a walk that reaches the listing's EOF
     * (protection_walk_complete) clears it. A refresh that merely STARTS does
     * not - the held map is still the card's last answer, and re-filing a
     * claim the walk could not read is how a damaged tree gets repaired.    */
    uint8_t  protection_stale;
    uint8_t  protection_walk_ever;
    /* [R2-F1] the refresh's seen-set over pins[]: armed when a walk starts on
     * a map that had already completed once, folded records mark their slot,
     * and the walk's EOF lets go of the unmarked ones. A refresh therefore
     * NEVER hands a door a partial cache - between its start and its EOF the
     * live map is the old one PLUS what it has folded, an over-estimate that
     * only ever refuses too much - and the ONLY figures a door may judge a
     * quota against stop being an under-estimate. A parked walk keeps both,
     * exactly like the parked handle: the sweep belongs to the walk it was
     * armed for, and a fresh start re-arms it.                               */
    uint32_t sweep_bits;
    uint8_t  sweep_armed;
    /* [R2-F6] the per-CALL stat ledger. One grant covers the WHOLE call -
     * every candidate the delete loop asks, both phases and the manifest
     * probe inside pru_prove_clip - so the figure the caller configured is
     * the figure the driver sees. pru_enter() takes the lease (cfg.
     * stat_budget) and the matching pru_leave() settles it to 0 = "no door
     * open", which bounds a helper by its own section budget alone.        */
    uint32_t stats_lease;
    uint32_t stats_spent;
    uint8_t  figures_derived;  /* the last derive completed: a ceiling
                            * and a bar nobody measured answer nothing [M2]  */
    uint32_t pins_loaded;       /* records folded by the COMPLETED walk       */
    uint32_t pins_refused;      /* records the walk found and could not use   */

    /* foreign-instance detection: the INSTANCE is stamped, never a file-scope
     * array (the 1.7 foreign-pass idea, implemented as a stamp) */
    uint32_t stamp;

    /* ---- Stage 1.8B healthy-journal rotation resume state (§3.1 H4-1).
     * Every byte of the rotator's resume set lives HERE, never on a
     * file-scope buffer (vdog_prune_old.c holds 0 B of .bss, §8) and never on
     * a long-lived stack frame. Stated growth <= 172 B, gated <= 180 B, which
     * keeps sizeof(vdog_pruner_t) < 4096 so the shipped T-14 pin holds. */
    uint8_t  rot_phase;        /* vdog_prune_old_phase_t                     */
    uint8_t  rot_why;          /* vdog_prune_old_why_t of the last refusal   */
    uint8_t  rot_settled;      /* 1 only once the four-tuple is RESOLVED: an */
    uint8_t  rot_armed;        /* 1 while a build is in flight across calls  */
    uint8_t  rot_tail_done;    /* 1 once D-9's trailing reserve row is on the
                                * scratch, so a resumed build cannot re-emit
                                * it                                         */
    uint8_t  rot_cur_after_res;/* [R1-#3] a line landed AFTER a reserve row,
                                * so that reserve is not trailing: damage    */
    uint8_t  rot_cur_res;      /* [R1-#3] reserve rows the CURRENT VERIFY
                                * scan accepted: at most one, nothing after
                                * it. Deliberately NOT rot_res_rows, which
                                * counts the JOURNAL's reserve rows for the
                                * report and for po_tail_reserve(): a verify
                                * that rewrote that figure rewrote the act's
                                * own arithmetic (dead_rows_dropped read 66
                                * where the card had 64)                     */
    uint8_t  rot_settle_scan;  /* [R1-#2][R1-#6] the armed cold verification,
                                * and the ONLY armed flag it needs: a scan is
                                * armed exactly when it stands on a file, so
                                * 0 = none, 1 = catalog.jsonl (E-3 verifies
                                * the record against the INCUMBENT), 2 =
                                * catalog.jsonl.old (E-4, E-6, E-6a). The
                                * four-tuple decides the target on every
                                * entry: a card that moved a parked scan's
                                * file out from under it re-arms from byte 0
                                * on the file the CURRENT four-tuple names,
                                * and the same target under the same record
                                * RESUMES its own cursor instead of re-paying
                                * the grant.                                  */
    uint8_t  rot_verify_armed; /* [R1-#2] 1 while the S2 verification is in
                                * flight across calls: it is what separates a
                                * FRESH leg (cursor and witnesses start over)
                                * from a RESUMED one (both keep what the park
                                * left behind). The phase field cannot tell
                                * them apart because po_mark() reports it on
                                * every answer, refusal or success alike.   */
    uint8_t  rot_seen_any;     /* [R2-#1] 1 once the build has taken ANY
                                * trusted row (clip or reserve). The D-9
                                * owed-test needs it: max_seen == max_kept ==
                                * 0 over a journal that HELD a zero-order
                                * reserve row is not "nothing owed" - the
                                * trailing line is owed whenever the file
                                * ever named an order the survivors do not
                                * carry, and a watermark of 0 is a value,
                                * not an absence.                             */
    uint8_t  rot_kept_any;     /* [R2-#1] 1 once the build has EMITTED a clip
                                * row. Together with rot_seen_any it makes
                                * po_verify_cb()'s reserve-row judgment able
                                * to tell "the journal's survivors top out at
                                * 0" from "the journal held nothing at all".  */
    uint8_t  rot_verified;     /* [R2-#3] 1 once po_verify() has ANSWERED OK:
                                * the S3 re-ask and every witness it folded
                                * stand. A pre-S4 budget park keeps this bit,
                                * which is what licenses the next call to
                                * retry the COMMIT on ONE journal stat instead
                                * of rebuilding and re-verifying the whole
                                * act.                                        */
    uint64_t rot_scan_off;     /* the ONE scan cursor (scan_lines_from's
                                * *io_offset). The scanning phases are
                                * MUTUALLY EXCLUSIVE - S1 reads catalog.jsonl
                                * (needs it present), S2 the scratch and the
                                * cold promote the `.old` (each needs what it
                                * scans to stand) - so ONE cursor serves them
                                * all. It is reset at a phase TRANSITION and
                                * never on a resumed call [R1-#2].           */
    uint64_t rot_scratch_bytes;/* bytes the scratch holds across a pause     */
    uint64_t rot_src_size;     /* catalog.jsonl size S1 stat'd, AND the
                                * intent's pre_bytes: one fact, one field    */
    uint32_t rot_pre_rows;     /* the intent's pre_rows. Every row counter
                                * here counts LINES THIS UNIT PARSED out of a
                                * file whose size the card ANSWERED; a count
                                * that reaches UINT32_MAX is refused, never
                                * wrapped [R1-#8].                          */
    uint32_t rot_new_clip_rows;/* clip rows on the scratch; the intent's
                                * new_rows is this plus D-9's one trailing
                                * reserve row, so it is never stored twice   */
    uint32_t rot_res_rows;     /* reserve rows the BUILD read out of the
                                * JOURNAL: the report's reserve_rows_seen and
                                * po_tail_reserve()'s "is anything owed". The
                                * verify keeps its own count in rot_cur_res,
                                * so a scan can never disagree with itself
                                * [R1-#3]                                    */
    uint32_t rot_scan_rows;    /* [R1-#2] rows the CURRENT scan ACCEPTED,
                                * kept across a budget park so one scan can
                                * span calls and still answer its own witness.
                                * TWO mutually exclusive scans share it: the
                                * S2 verify counts the scratch's clip rows
                                * (a settle never runs while a build is
                                * armed) and the cold verify counts a
                                * candidate's trusted rows against the
                                * record's pre_rows. Each arms by zeroing it
                                * and no scan reads the other's figure.      */
    uint64_t rot_max_kept_order; /* [R1-#1][R1-#3] D-9's other half:
                                  * max_kept_clip_order. The trailing row is
                                  * owed only while rot_max_seen_order beats
                                  * it, and po_verify_cb re-asks BOTH
                                  * witnesses of the scratch, so D-9 is a
                                  * checked property of the file, never an
                                  * assumption about the writer.             */
    uint64_t rot_max_seen_order; /* [R1-#1] the Lead's ruling: the HIGHEST
                                  * capture_order of EVERY trusted clip row
                                  * the build read out of the journal - kept
                                  * AND dropped alike. A dropped clip's order
                                  * is burned just the same (1.7 reserves
                                  * above the journal's maximum, and a pruned
                                  * clip's intent carried its order), so the
                                  * trailing reserve row must stand above the
                                  * whole pre-compaction history, not merely
                                  * above the survivors. Folded at the same
                                  * place rot_res_rows is, counted only on
                                  * consumption [R1-#8].                     */
    char     rot_last_clip_id[VDOG_SEG_ID_CHARS + 1u]; /* the token's binding
                                * and, while no build is armed, the cold
                                * `.old` scan's identity witness: the act and
                                * the cold verify never run in one call, so
                                * ONE field honestly serves both [R1-#2].   */
    uint64_t rot_last_order;   /* the PRE-state file's last clip row, with
                                * rot_last_clip_id: the identity the intent
                                * binds, and the witness an E-6 promote is
                                * judged by (§5.3) */
    uint64_t rot_pre_alloc;    /* allocated_bytes at S0: the credit window.
                                * [R1-#7] written ONCE when a build is armed
                                * and kept across every resume of THAT act. */
} vdog_pruner_t;

/* ---- lifecycle + accounting (§4, §5.1) --------------------------------- */

/* Validate the arguments and the CONFIG (budgets, the frozen lease maxima, and
 * that the derived paths <root>protection/events/<uuid>.json.tmp (a
 * VDOG_PRUNER_EVENT_ID_CHARS name) and <root>tombstones/<clip_id>.json.tmp
 * both fit VDOG_SD_PATH_MAX for the catalog's root — a root prefix that would
 * not leave room is refused at init, never discovered mid-pass [L1]).
 * `cfg` may not be NULL: the budgets and the protected ceiling are the
 * caller's policy and are never defaulted. Zeroes the accounting and performs
 * ZERO card ops: a healthy boot must not pay for the pruner's existence
 * (T-15).
 *
 * ONE live pruner [R7-#1]. A pruner that has been initialised and not given
 * back is the module's single live authority: its leases, pins, writer's
 * active id and parked §5.4 listing are the only ones this module will act
 * on, and a second instance is not a second opinion on the same card - it is
 * a deleter that cannot see the first one's promises. So while an instance is
 * live, init() on any OTHER pointer answers VDOG_ERR_PRUNER_CAPACITY having
 * read nothing at all (not the destination, not the live instance), wrote
 * nothing and displaced nothing. Re-initialising THE live pointer is the legal
 * reuse: it settles that instance's parked listing through its own binding
 * first, and a close the card refused leaves everything intact and retryable.
 *
 * A reuse is refused while the live instance still OWES a protection the card
 * cannot re-derive [R8-#1][R9-#1]: init() on the live pointer answers
 * VDOG_ERR_PRUNER_STATE if the writer still names an active clip or any lease
 * row is still marked used, having changed nothing at all -
 * not the authority, not the magic, not the parked listing. The question is
 * asked UNCONDITIONALLY, with no `mounted` test: set_active() stores the
 * writer's id asking the card for nothing, so an instance that was handed a
 * clip before its first capacity read still owes exactly the same promise
 * [R9-#1]. The reason is the
 * same one that makes a second pruner impossible: the writer's active id and
 * the §5.5 download leases live ONLY in this instance's RAM, so a memset over
 * a live one hands the next pass a clip a consumer is downloading. This
 * module owns no clock (run(), eval() and every lease door take now_us as an
 * ARGUMENT), so an unreaped lease counts as live; release it with
 * vdog_pruner_lease_release() (which asks no clock), put the writer away with
 * vdog_pruner_set_active(p, NULL, gen), or declare the card gone with
 * vdog_pruner_card_removed() - firmware.md §2 kills every lease AND the
 * active-clip claim with the card, which is what makes that door the way out
 * of a refusal rather than a second way to lose the claim - and the reuse
 * proceeds.
 *
 * CALLER'S LIFETIME CONTRACT (the same one vdog_pruner_deinit() states): a
 * live pruner's storage must not go out of scope, be freed or be reused
 * before vdog_pruner_deinit() has taken it back, and no other instance is
 * initialised while it is live. After that contract, "is this pointer the
 * pruner?" is a question the module can answer from its OWN word, which is
 * what lets every door refuse a stranger, a copy or an expired frame without
 * reading a byte of it [R7-#3]. */
int vdog_pruner_init(vdog_pruner_t *p, vdog_sd_t *sd, vdog_catalog_t *cat,
                     const vdog_pruner_cfg_t *cfg);

/* Gives the instance back [R3-F8][R7-#1]. It is the ONLY way to release a
 * parked §5.4 directory handle without a fresh policy in hand, and the ONLY
 * thing that makes the module's authority pointer empty again - so it is also
 * the only way past a VDOG_ERR_PRUNER_CAPACITY refusal from init(). It asks
 * the section latch (VDOG_ERR_PRUNER_STATE while a door is inside), checks
 * the pointer against the module's own authority word BEFORE reading the
 * object [R7-#3], and puts the listing down through that instance's own
 * binding. A close the card refused leaves the instance EXACTLY as it was -
 * authority, magic and flag - and the verdict travels back, so calling this
 * again is an instruction with an effect, not a re-lease of a slot nobody
 * owns. Success clears the magic and empties the authority: every door aimed
 * at that pointer then answers VDOG_ERR_INVALID_ARG, having read it, until
 * vdog_pruner_init() publishes it again. Calling it on a pointer the module
 * does not publish - never initialised, a copy, one already given back -
 * answers VDOG_OK and changes nothing: nothing is held for it, so there is
 * nothing to refuse, and the door stays idempotent.
 *
 * [R8-#1][R9-#1] A pruner that still OWES a protection the card cannot
 * re-derive cannot be given back over it. deinit() answers
 * VDOG_ERR_PRUNER_STATE when the writer still names an active clip or any
 * lease row is still marked used - asked UNCONDITIONALLY, with no `mounted`
 * test, because set_active() makes that claim before this module has ever
 * read the card - and it changes NOTHING: the authority, the
 * magic and the parked listing all stay, so the retry is an instruction with
 * an effect once the claims are gone. STATE and not BUSY, because nothing
 * that happens on its own ends a lease: this module owns no clock, so an
 * expired-but-unreaped row is a claim exactly like a live one. The caller has
 * three honest doors, none of which needs a clock -
 * vdog_pruner_lease_release(), vdog_pruner_set_active(p, NULL, gen), and
 * vdog_pruner_card_removed() for the case where the card itself is gone
 * (firmware.md §2: every lease, and the active-clip claim, dies with it).
 * After any of them deinit()
 * completes; a refused one keeps the instance intact, so protected() goes on
 * answering for it.
 *
 * CALLER'S LIFETIME CONTRACT: THIS CALL IS MANDATORY BEFORE THE STORAGE DIES.
 * A live pruner must be deinitialised before its memory goes out of scope, is
 * freed or reused, and before any other instance is initialised. The module
 * cannot detect a violation - that is precisely why it must not try [R7-#3]:
 * no word inside expired storage can say "expired", so the ONLY identity a
 * door trusts is the pointer this module published, and deinit() is what hands
 * it back. A caller that loses an instance without this call leaves the module
 * holding a pointer to dead storage, and every later init() on a different
 * pointer answers CAPACITY until the machine reboots. That cost is deliberate:
 * the alternative - accepting a second pruner - loses §5.5's lease guarantee.
 *
 * Lifecycle: init -> doors -> deinit. init keeps the section latch from its
 * first decision to its last store, and reads the destination ONLY when that
 * storage IS the instance this module published; a fresh, zeroed, copied or
 * poisoned destination is read by nothing at all. When the proof holds, the
 * parked listing goes back through the instance's OLD binding (never the
 * incoming sd, which on a rebind names a different card) BEFORE the memset
 * [R4-F2][R7-#6]. */
int vdog_pruner_deinit(vdog_pruner_t *p);

/* The accounting answer: cheap when it can be, full when it must be. One
 * capacity read always; a catalog walk only when one is needed. On a FULL
 * pruner it costs exactly ONE capacity read and re-walks NOTHING (T-13) —
 * resume from FULL happens in one call on a lease released, a lease expired, a
 * pin removed, or a capacity read that shows headroom recovered. Returns
 * VDOG_ERR_PRUNER_BUDGET (progress made, accounting_valid left clear) when a
 * bounded walk parked. */
int vdog_pruner_eval(vdog_pruner_t *p, vdog_pruner_status_t *out);

/* The pass itself (§5.2): Phase A's resumable walk, then the T0-T6 eviction
 * transaction from the bounded oldest-K register. Answers VDOG_OK when the
 * bar is met, VDOG_ERR_PRUNER_BUDGET when progress was made and the caller
 * should call again (a parked scan or a spent grant: DELETIONS NEVER happen
 * before the walk has seen the end of the journal [B3]), and
 * VDOG_ERR_PRUNER_NO_EVICTABLE when the eligibility question was ASKED and
 * answered "nobody" - the FULL verdict, whose report carries the shed and the
 * recorder's safe-close request (§5.7). *out is filled on every answer.   */
int vdog_pruner_run(vdog_pruner_t *p, vdog_pruner_report_t *out);

/* The two-bundle admission bar (firmware.md §5), consulted BEFORE a segment
 * starts and never per frame: *out_admit is 1 only when headroom_bytes
 * >= need_bytes on a freshly read volume. FAILS CLOSED — an unanswered volume
 * or geometry question returns VDOG_ERR_PRUNER_NO_CAPACITY / _CARD / _RANGE
 * and leaves *out_admit at 0, so a segment never starts on an assumption
 * [Q4][H5]. */
int vdog_pruner_admit_segment(vdog_pruner_t *p, uint8_t *out_admit);

/* The vdog_segment headroom_ok adapter (§6.4): ctx is the vdog_pruner_t*.
 * VDOG_OK admits; anything else refuses the begin() with
 * VDOG_ERR_SEG_NO_HEADROOM. Installed as cfg.headroom_ok / headroom_ctx by the
 * (future, Stage 1.10) boot code; NULL in today's builds still reproduces
 * today's bytes, so no existing case moves [B1]. */
int vdog_pruner_headroom_cb(void *ctx);

/* Names the writer's in-progress clip, so it is priced into rolling_bytes and
 * can never be a candidate (§5.3). `generation` rises on every begin/cutover
 * so a pruner holding a stale id can neither protect the wrong directory nor
 * unprotect the right one. clip_id == NULL clears it. No card op at all.
 * [R4-F1] The door is SERIALIZED with every other door under the module
 * latch, and it says so: VDOG_ERR_PRUNER_BUSY means a pass or another door
 * is inside the pruner right now, NOTHING was remembered (no deferred apply
 * exists), and the caller - the writer, at its own retry cadence - must ask
 * again. Returning without the word landing is never silent: VDOG_OK means
 * the view moved before this call returned. VDOG_ERR_INVALID_ARG refuses a
 * name this module cannot trust; VDOG_ERR_PRUNER_STATE a dead instance.    */
int vdog_pruner_set_active(vdog_pruner_t *p, const char *clip_id,
                           uint64_t generation);

/* ---- protection: pins (§5.4) and leases (§5.5): WORK PACKAGE 2 -----------
 * A pin is a DURABLE per-event record under <root>protection/events/, named by
 * the first 32 lowercase hex characters of SHA-256(event_id) so a client string
 * never becomes a path element; the file restates the id and the reader
 * re-derives the digest and refuses a record whose name does not match. A lease
 * is RAM-only: a reboot ends the session, and a durable lease would protect
 * footage nobody is reading [Q5]. */

/* Publish one event's protection set. Validates first (the 36-character
 * canonical lowercase UUID grammar, 1 <= n <= 10, unique, every id
 * vdog_catalog_id_ok()), sorts into canonical order BEFORE any write or
 * comparison, re-proves every clip with the same pru_prove_clip() the eviction
 * pass uses [H4], computes the NEWLY protected bytes (a clip two events both
 * name is priced ONCE), checks the applied ceiling and the bounded cache, and
 * only then writes one record (.tmp -> flush -> close -> rename). Any refusal
 * writes ZERO files and moves protected_bytes by zero [M3]. Same id + same set
 * is an idempotent no-op; same id + different set is VDOG_ERR_PRUNER_CONFLICT;
 * a clip the card does not agree to (absent, tombstone-owned, media not at the
 * declared sizes) is VDOG_ERR_PRUNER_GONE; the ceiling or a full cache is
 * VDOG_ERR_PRUNER_QUOTA; the §5.5 pressure predicate is
 * VDOG_ERR_PRUNER_PRESSURE; the card refusing is VDOG_ERR_PRUNER_CARD.
 * out_protected_bytes reports the module's protected total after the act. */
int vdog_pruner_pin(vdog_pruner_t *p, const char *event_id,
                    const char *const *clip_ids, uint32_t n,
                    uint64_t *out_protected_bytes);

/* Remove one event's record and drop ONLY its contributions: a clip another
 * event still names stays protected at the same figure (§5.4, T-6). A record
 * that is not there is VDOG_ERR_PRUNER_NOT_FOUND. */
int vdog_pruner_unpin(vdog_pruner_t *p, const char *event_id,
                      uint64_t *out_protected_bytes);

/* Is this clip protected by ANY of the three sources — the writer's active
 * clip, a live pin refcount, a live lease? Pure RAM: zero card ops, so the page
 * emitter and the route can ask per row without paying the card.
 *
 * It is a VERDICT about what may be deleted, so it is formed UNDER the same
 * section latch a pass takes [R7-#2]: while a pass or another door is inside,
 * this answers VDOG_ERR_PRUNER_BUSY and writes nothing, rather than assembling
 * an answer from a pin map and lease table another thread is rewriting. A
 * pointer the module does not publish answers VDOG_ERR_INVALID_ARG having read
 * nothing [R7-#3]. Retry after the pass. */
int vdog_pruner_protected(const vdog_pruner_t *p, const char *clip_id,
                          uint8_t *out);

/* The 1.6 [Q4] hook: fills entry[i].protected_ for n entries from the same
 * three-source answer. Zero card ops, and the same latch discipline as
 * vdog_pruner_protected(): VDOG_ERR_PRUNER_BUSY while a pass is inside,
 * VDOG_ERR_INVALID_ARG for a pointer this module does not publish, and the
 * entries are written under the section or not at all [R7-#2][R7-#3]. */
int vdog_pruner_mark_page(vdog_pruner_t *p, vdog_catalog_entry_t *entries,
                          uint32_t n);

/* Grant a clip lease. `now_us` is the CALLER's clock value, never read here
 * (§5.1); ttl_s 0 => the frozen default, 1..3600 accepted, > 3600 refused.
 * Refusals: VDOG_ERR_PRUNER_GONE (the card does not agree to the clip),
 * VDOG_ERR_PRUNER_CONFLICT (another live handle holds this clip),
 * VDOG_ERR_PRUNER_LEASE_LIMIT (the frozen 2 slots), VDOG_ERR_PRUNER_PRESSURE
 * (the §5.5 arithmetic predicate, or the bar cannot be met once this clip is
 * held out, or the accounting has never been measured — a grant cannot be
 * justified against a threshold nobody has measured). */
int vdog_pruner_lease_grant(vdog_pruner_t *p, const char *clip_id,
                            uint32_t ttl_s, uint64_t now_us,
                            vdog_pruner_lease_t *out);

/* Renew extends by the lease's own ttl from the caller's now_us; release frees
 * the slot; check answers whether the session may still send. A stale, forged
 * or superseded handle is VDOG_ERR_PRUNER_NOT_FOUND in all three; an elapsed
 * ttl is VDOG_ERR_PRUNER_LEASE_EXPIRED; renew under the §5.5 pressure
 * predicate is VDOG_ERR_PRUNER_PRESSURE (renewal is refusible under
 * pressure). None of the three touches the card. */
int vdog_pruner_lease_renew(vdog_pruner_t *p, vdog_pruner_lease_t lease,
                            uint64_t now_us);
int vdog_pruner_lease_check(vdog_pruner_t *p, vdog_pruner_lease_t lease,
                            uint64_t now_us);
int vdog_pruner_lease_release(vdog_pruner_t *p, vdog_pruner_lease_t lease);

/* Frees every elapsed slot and reports how many it freed. Zero card ops. */
int vdog_pruner_lease_expire(vdog_pruner_t *p, uint64_t now_us,
                             uint32_t *out_expired);

/* Says whether this lease's client is pulling bytes RIGHT NOW. The frozen
 * contract caps that at ONE (StorageCapabilities max_concurrent_downloads) and
 * a cap nobody can enforce is not a cap, so this is the door that enforces it;
 * Stage 2.6's route calls it when a stream starts and stops. Past the cap:
 * VDOG_ERR_PRUNER_CONFLICT, the same code the contract names. */
int vdog_pruner_lease_download(vdog_pruner_t *p, vdog_pruner_lease_t lease,
                               uint8_t downloading, uint32_t *out_downloaders);

/* The card is gone: every lease is invalidated (firmware.md §2), the
 * protection caches and the parked walk handle are dropped, and no
 * completed pass claims to describe the card any more. */
int vdog_pruner_card_removed(vdog_pruner_t *p);

/* ---- the eviction pass: WORK PACKAGE 3 -----------------------------------
 * vdog_pruner_run() (Phase A scan then the T0-T6 transaction) is declared and
 * DEFINED with the cases that measure it. It is absent HERE on purpose: a
 * function nothing has measured is not a shipped contract. Until it lands
 * nothing is evictable even with protection_walk_complete set — Phase B is
 * WP-3. The types above (pin/lease/register records) stay, because
 * vdog_pruner_t is sized by them; T-14 pins that size once.                */

/* ---- Stage 1.8B healthy journal rotation (docs/plans/1.8b-assignment.md) --
 * The three published doors. The two WRITERS take pru_enter()/pru_leave()
 * themselves and map the enter refusal EXPLICITLY (e_ == -1 =>
 * VDOG_ERR_PRUNER_BUSY, -2/-3 => VDOG_ERR_INVALID_ARG) exactly as the shipped
 * vdog_pruner_set_active() does (vdog_pruner.c:1950-1968); they never answer
 * through pru_refusal(), whose -1 is VDOG_ERR_PRUNER_STATE and would hang a
 * caller that retries on it (verdict V2-M1-1, §4.9). The const door joins the
 * shipped READ family (pru_read_enter/pru_read_leave/pru_read_refusal).
 *
 * vdog_pruner_compact() evaluates the §4.5 gates from instance state with ZERO
 * driver ops, then runs the write-ahead rotation (S0..S10) through the
 * package-private vdog_prune_old_run(). vdog_pruner_compact_settle() is the
 * metadata-only reconciler the host MUST call before vdog_salvage_boot()
 * (§5.6): it is the only code that removes a leftover rotation artifact, and
 * it believes only the four-tuple (J / .old / .swap.tmp / CRC-valid intent).
 * Neither is called by any shipped door (Q1/D-2: run/eval/headroom_cb/
 * admit_segment/pin/lease_* gain ZERO driver ops). */
int vdog_pruner_compact(vdog_pruner_t *p, vdog_prune_old_report_t *out);
int vdog_pruner_compact_settle(vdog_pruner_t *p,
                               vdog_prune_old_report_t *out);
int vdog_pruner_rotation_state(const vdog_pruner_t *p, uint8_t *out_phase,
                               uint8_t *out_why);

/* ---- pure arithmetic face (host-testable with no card) ------------------
 * Exported because the plan pins the THRESHOLD ITSELF (T-2): dropping any term
 * from the bundle must move need_bytes by exactly that term, and the 85 %
 * identity is re-proved through the SHIPPED primitive rather than re-derived
 * in a test. c == 1 is legal HERE only (§4.2 [L1]): on a mounted volume the
 * unit must be a power of two in 512..65536 or the pruner refuses. */
uint64_t vdog_pruner_bundle_max_bytes(uint32_t bytes_per_cluster);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_PRUNER_H */
