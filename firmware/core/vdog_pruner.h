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
 * re-entrancy latch plus a stamp word (<= 16 B of .bss, §8 [H1]).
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
#include "vdog_sd.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Disjoint Stage 1.8 error block (§4.6) -----------------------------
 * -140 .. -155. -131..-139 and -156..-159 stay reserved for later stages.
 * The block joins the pairwise-distinctness case in
 * test_vdog_segment_contract.c, which must keep listing every earlier code
 * INCLUDING -130 VDOG_ERR_SALVAGE_DEFER_FULL, so the block is proven distinct
 * from the whole prior set and not merely from its neighbour [H2]. */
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
} vdog_pruner_pin_ev_t;

typedef struct {
    char     clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint16_t refcount;   /* bytes leave protected_bytes only at refcount 0:
                          * overlapping events SHARE the count and never
                          * double-count a clip (firmware.md §8)             */
    int16_t  owner;      /* pin record owning this entry, -1 = orphan        */
    uint8_t  used;
} vdog_pruner_pin_clip_t;

/* One lease slot (§5.5). RAM-only by design [Q5]: a reboot ends the network
 * session, and a durable lease would protect footage nobody is reading. */
typedef struct {
    uint8_t  used;
    uint32_t gen;
    char     clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t expires_us; /* absolute, computed from the CALLER's now_us      */
    uint8_t  downloading;/* counts against VDOG_PRUNER_MAX_DOWNLOADERS       */
} vdog_pruner_lease_rec_t;

/* The caller's lease handle: a VALUE stamped magic + slot + generation, so a
 * stale or forged one can never alias a later grant [H2]. */
typedef struct {
    uint32_t magic;
    uint16_t slot;
    uint32_t generation;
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
    uint32_t unit_bytes;       /* the allocation unit, once PROVEN legal     */
    uint8_t  unit_valid;       /* 0 until qualification answered it          */

    /* the writer's clip: named by the writer, priced by this module */
    char     active_clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t active_generation;
    uint64_t active_clip_bytes;
    uint8_t  have_active;

    /* Phase A state: the resumable walk plus the bounded oldest-K register */
    uint64_t scan_offset;
    uint8_t  scan_complete;
    uint8_t  pass_open;      /* 1 while a pass is accumulating its buckets   */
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

    /* foreign-instance detection: the INSTANCE is stamped, never a file-scope
     * array (the 1.7 foreign-pass idea, implemented as a stamp) */
    uint32_t stamp;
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
 * (T-15). */
int vdog_pruner_init(vdog_pruner_t *p, vdog_sd_t *sd, vdog_catalog_t *cat,
                     const vdog_pruner_cfg_t *cfg);

/* The accounting answer: cheap when it can be, full when it must be. One
 * capacity read always; a catalog walk only when one is needed. On a FULL
 * pruner it costs exactly ONE capacity read and re-walks NOTHING (T-13) —
 * resume from FULL happens in one call on a lease released, a lease expired, a
 * pin removed, or a capacity read that shows headroom recovered. Returns
 * VDOG_ERR_PRUNER_BUDGET (progress made, accounting_valid left clear) when a
 * bounded walk parked. */
int vdog_pruner_eval(vdog_pruner_t *p, vdog_pruner_status_t *out);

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
 * unprotect the right one. clip_id == NULL clears it. No card op at all.   */
void vdog_pruner_set_active(vdog_pruner_t *p, const char *clip_id,
                            uint64_t generation);

/* ---- protection (pins/leases) and the eviction pass: WORK PACKAGE 2/3 ----
 * This commit ships the ACCOUNTING authority only (plan §10 WP-1): the volume
 * figure, the 85 % pool, the two-bundle bar, the resumable journal walk, the
 * oldest-K register and the status/report figures. The protection authorities
 * (§5.4 pins, §5.5 leases), vdog_pruner_mark_page(), vdog_pruner_run() and
 * vdog_pruner_card_removed() are declared and DEFINED in their own work
 * packages, together with the cases that measure them. They are absent HERE on
 * purpose: a function nothing has measured is not a shipped contract, and
 * protection_walk_complete therefore reports 0 for all of WP-1 — so even
 * a caller that reached for an eviction door would find nothing to evict
 * (Phase B is WP-3). The types above (pin/lease/register records) stay,
 * because vdog_pruner_t is sized by them; T-14 pins that size once.     */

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
