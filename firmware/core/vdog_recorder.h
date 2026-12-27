/*
 * vdog portable recorder core (Stage 1.12 Part A, WP-1).
 * Pure C11, host-tested; identical sources build for the target
 * through components/vdog_sd. The pump decision logic, exactly-once
 * release, bounded final-queue drain, accounting invariants and
 * telemetry aggregation sit behind injected vtables only. No SDK,
 * RTOS, or driver tokens are named here; every concrete module is
 * reached by the adapter through the probes/collaborators below.
 *
 * Pump contract (docs/plans/1.12-assignment.md Sec.4.4, Sec.8.1):
 *   1. Process all queued commands first, then one supervisor tick.
 *   2. Pop one frame under the caller's serialisation (the adapter
 *      holds the capture mutex around pop/release only). Empty ->
 *      wait-timeout path: sync only when ACTIVE, dirty, and due.
 *   3. Append, record the outcome, release exactly once, then drain
 *      the final queue when *cut==1 and SD is qualified.
 *   4. Sample probes and feed the heartbeat.
 * Return: VDOG_OK when no frame was consumed; the append return
 * code (or pop error) when a frame was consumed. A frame is
 * released on every append return.
 *
 * Accounting (Sec.5.3): epoch deltas from the shipped cumulative
 * capture/segment counters. First pump snapshots baselines unless
 * cfg.has_epoch_baseline supplied them; vdog_rec_epoch_reset()
 * re-snapshots after a re-init. Snapshot never mixes a half-updated
 * pair because only the writer pump updates the telemetry.
 */
#ifndef VDOG_RECORDER_H
#define VDOG_RECORDER_H

#include <stddef.h>
#include <stdint.h>

#include "vdog_capture.h"
#include "vdog_segment.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef VDOG_OK
#define VDOG_OK 0
#endif
#ifndef VDOG_ERR_INVALID_ARG
#define VDOG_ERR_INVALID_ARG (-1)
#endif
#ifndef VDOG_ERR_PRUNER_NO_EVICTABLE
#define VDOG_ERR_PRUNER_NO_EVICTABLE (-144) /* shipped pruner code */
#endif
#ifndef VDOG_ERR_PRUNER_BUDGET
#define VDOG_ERR_PRUNER_BUDGET (-143) /* shipped pruner code */
#endif
#ifndef VDOG_ERR_SEG_NO_HEADROOM
#define VDOG_ERR_SEG_NO_HEADROOM (-85)
#endif
#ifndef VDOG_ERR_SEG_FAULTED
#define VDOG_ERR_SEG_FAULTED (-91)
#endif
#ifndef VDOG_ERR_SEG_STATE
#define VDOG_ERR_SEG_STATE (-84)
#endif

#define VDOG_REC_CMD_DEPTH 4u
#define VDOG_REC_TASK_WRITER 0u
#define VDOG_REC_TASK_PRODUCER 1u

typedef enum {
    VDOG_REC_CMD_NONE = 0,
    VDOG_REC_CMD_SHUTDOWN = 1,
    VDOG_REC_CMD_CARD_REMOVED = 2,
    VDOG_REC_CMD_CARD_INSERTED = 3,
    VDOG_REC_CMD_PRUNER_RUN = 4
} vdog_rec_command_kind_t;

typedef struct {
    uint32_t kind; /* vdog_rec_command_kind_t */
    uint32_t arg;
} vdog_rec_command_t;

typedef struct {
    uint32_t heap_free;
    uint32_t heap_free_min;
    uint32_t psram_free;
    uint32_t psram_free_min;
    uint32_t heap_largest_free;
    uint32_t psram_largest_free;
} vdog_rec_mem_probe_t;

/* SD statistics view supplied by the adapter's sd_stats probe.
 * Classes: 0=mount, 1=read, 2=write, 3=sync, 4=truncate.
 * last_class selects which class's last_us is reported as
 * sd_stall_last_us (0 when no class has been sampled). */
typedef struct {
    uint32_t stalls[5];
    uint64_t max_us[5];
    uint64_t last_us[5];
    uint32_t last_class;
    /* Total completed SD ops across all classes; 0 => no sample yet. */
    uint32_t total_ops;
    uint32_t card_removals;
    uint32_t no_card_events;
    uint32_t out_of_space;
} vdog_rec_sd_stats_view_t;

typedef struct {
    int (*heap_probe)(void *ctx, vdog_rec_mem_probe_t *out);
    void *heap_ctx;
    int (*stack_probe)(void *ctx, uint32_t task_id,
                       uint32_t *high_water_bytes);
    void *stack_ctx;
    void (*heartbeat)(void *ctx);
    void *heartbeat_ctx;
    int (*command_pop)(void *ctx, vdog_rec_command_t *out);
    void *command_ctx;
    int (*sup_tick)(void *ctx);
    void *sup_ctx;
    int (*drain)(void *ctx, uint64_t capture_drops, uint32_t max_records,
                 uint32_t max_retries);
    void *drain_ctx;
    int (*sd_stats)(void *ctx, vdog_rec_sd_stats_view_t *out);
    void *sd_stats_ctx;
    int (*indicate)(void *ctx);
    void *indicate_ctx;
    /* CF-M4: keep the pump pure. sd_is_qualified returns 1 when SD
     * is qualified at the drain decision. on_append_outcome records
     * every append return before release. on_fault records fault
     * classification (segment faulted / pruner no-evictable / SD
     * errors). pruner_run runs one bounded pruner pass. All optional. */
    int (*sd_is_qualified)(void *ctx);
    void *sd_qualified_ctx;
    int (*on_append_outcome)(void *ctx, int rc, uint8_t cut);
    void *on_append_ctx;
    int (*on_fault)(void *ctx, int rc);
    void *on_fault_ctx;
    int (*pruner_run)(void *ctx);
    void *pruner_ctx;
    /* Round 2: re-begin after headroom pruning succeeds. Adapter gates
     * on SUP_RECORDING and refreshes pruner active state. Optional. */
    int (*segment_begin)(void *ctx);
    void *segment_begin_ctx;
    /* Round 1: capture serialization. When set, pump wraps every
     * vdog_capture_* touch (metrics/pop/release) in lock/unlock;
     * never held across segment/SD I/O. Optional. */
    /* Returns 1 when the lock is held, 0 on timeout (fail-closed:
     * the pump must not touch capture state). */
    int (*capture_lock)(void *ctx);
    void *capture_lock_ctx;
    void (*capture_unlock)(void *ctx);
    void *capture_unlock_ctx;
    /* Card/shutdown doors: adapter performs supervisor-first
     * ordering (sup_on_card_removed before sd notify). Optional. */
    int (*card_removed)(void *ctx);
    void *card_removed_ctx;
    int (*card_inserted)(void *ctx);
    void *card_inserted_ctx;
    int (*shutdown_request)(void *ctx);
    void *shutdown_ctx;
    /* Measured pool waits (producer saturation) and supervisor
     * recovery attempts. Optional; absent -> fields stay honest 0. */
    uint64_t (*pool_waits)(void *ctx);
    void *pool_waits_ctx;
    uint64_t (*recovery_attempts)(void *ctx);
    void *recovery_ctx;
} vdog_rec_probes_t;

typedef struct {
    uint64_t produced, enqueued, drop_on_enqueue, alloc_failed;
    uint64_t frames_invalid;
    uint64_t written, drop_on_flush, write_failed, dropped_on_shutdown,
             in_flight;
    /* Mutually exclusive with write_failed: appends that retained 0
     * frames and were refused for headroom. */
    uint64_t dropped_no_headroom;
    /* Diagnostic only: append retained 1 frame but returned a
     * sync/durability error. Never counted in write_failed. */
    uint64_t sync_durability_errors;
    uint32_t queue_depth, queue_high_water;
    uint64_t dropped_queue_full, dropped_oversize, dropped_timestamp_tie;
    uint64_t final_evictions;
    uint64_t sd_stall_count, sd_stall_max_us, sd_stall_last_us;
    uint8_t has_sd_sample;
    uint32_t sd_card_removals, sd_no_card_events, sd_out_of_space;
    uint32_t stack_writer_hwm, stack_producer_hwm;
    uint64_t pool_waits;
    vdog_rec_mem_probe_t mem;
    uint8_t has_mem_sample;
    uint64_t start_stop_cycles, fault_latches, recovery_attempts;
    uint64_t pump_iterations, pump_drain_calls;
    /* Adapter-published supervisor identification (Round 3 M10/M11).
     * sup_state/sup_fault mirror vdog_sup_snapshot; last_boot_err is
     * the exact negative startup error when boot init failed. */
    uint8_t sup_state;
    uint8_t sup_fault;
    int32_t last_boot_err;
} vdog_rec_telemetry_t;

/* One frozen per-clip drain entry (ring depth = final-q depth).
 * clip_id identifies the finalized record this delta belongs to;
 * drops is the exact cumulative-drop delta frozen at cutover. */
typedef struct {
    char clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t drops;
    uint8_t valid;
    /* 0 when the cutover metrics sample timed out: drops is
     * unresolved until a later pump re-samples capture metrics
     * successfully (Round 3 H6). */
    uint8_t drop_delta_resolved;
} vdog_rec_pending_t;

/* Deferred append outcome for a frame whose capture release is
 * stranded (Round 4 B1). Accounting (write_failed /
 * dropped_no_headroom / sync_durability_errors / drop_on_flush
 * for a writer-side drop) is applied only when
 * vdog_capture_release() actually succeeds, never at append. */
typedef enum {
    VDOG_REC_OUTCOME_NONE = 0,
    VDOG_REC_OUTCOME_RETAINED = 1,
    VDOG_REC_OUTCOME_NO_HEADROOM = 2,
    VDOG_REC_OUTCOME_WRITE_FAILED = 3,
    VDOG_REC_OUTCOME_WRITER_DROP = 4
} vdog_rec_pending_outcome_t;

typedef struct {
    uint32_t queue_capacity;
    uint32_t wait_ms;
    uint32_t sync_period_us;
    uint64_t epoch_base_produced, epoch_base_enqueued;
    uint64_t epoch_base_frames_dropped;
    uint32_t pruner_generation;
    uint8_t has_epoch_baseline;
} vdog_rec_cfg_t;

typedef struct {
    vdog_rec_cfg_t cfg;
    vdog_rec_probes_t probes;
    vdog_rec_telemetry_t tel;
    uint8_t inited;
    uint8_t shutdown_requested;
    uint8_t has_baseline;
    /* 1 while a capture rebase has folded an epoch but the capture
     * has not been re-initialised yet; blocks a double fold. */
    uint8_t cap_rebased;
    /* Shared publication-attempt count for this iteration
     * (Round 5): incremented by pending_drain_one() and, through
     * the adapter, by supervisor-side drains; the pump resets it
     * at entry and caps every drain path at 2. */
    uint8_t pub_attempts_this_iter;
    /* Capture-side epoch baselines (Round 5: cap_base_*). Reset to 0
     * by vdog_rec_rebase_capture_epoch() when the capture epoch
     * restarts; segment baselines (base_written etc.) are preserved.
     * Only the independent counters are stored: produced and
     * frames_dropped are derived as accepted+dropped+invalid and
     * the sum of the three drop breakdowns. */
    uint64_t cap_base_enqueued;
    uint64_t cap_base_alloc_failed;
    uint64_t cap_base_frames_invalid;
    uint64_t cap_base_dropped_queue_full;
    uint64_t cap_base_dropped_oversize;
    uint64_t cap_base_dropped_timestamp_tie;
    uint64_t base_written;
    uint64_t base_drop_on_flush;
    uint64_t base_final_evictions;
    /* Cumulative capture deltas folded from dying capture epochs by
     * vdog_rec_rebase_capture_epoch(); refresh_telemetry() adds the
     * current epoch's delta (current - cap_base_*) to these folds. */
    uint64_t cum_enqueued;
    uint64_t cum_alloc_failed;
    uint64_t cum_frames_invalid;
    uint64_t cum_dropped_queue_full;
    uint64_t cum_dropped_oversize;
    uint64_t cum_dropped_timestamp_tie;
    /* Drops in the dying epoch not yet attributed to any cut; the
     * first cut of the next capture epoch publishes them first. */
    uint64_t carried_capture_drops;
    /* Capture drops sampled at the most recent idle-sync boundary;
     * fallback cut boundary when a lock-timeout leaves no live
     * boundary sample. Reset to 0 by rebase. */
    uint64_t last_sync_cap_drops;
    /* Cumulative frames_dropped at the most recent cutover; advanced
     * immediately at cutover, never on drain success. */
    uint64_t last_cut_capture_drops;
    uint64_t last_activity_us;
    uint8_t have_activity;
    vdog_rec_pending_t pending[VDOG_SEG_FINAL_Q_DEPTH];
    uint8_t pending_head;
    uint8_t pending_len;
    /* Frame popped but whose capture-lock release timed out
     * (Round 3 B1): retained until a later pump releases it. */
    uint8_t pending_release_valid;
    vdog_capture_frame_t pending_release;
    /* Deferred append outcome belonging to pending_release
     * (VDOG_REC_OUTCOME_*); 0 when no outcome is deferred. */
    uint8_t pending_release_outcome;
    /* 1 when a VDOG_REC_OUTCOME_RETAINED outcome came from a clean
     * VDOG_OK append: written is still credited on commit, but no
     * sync_durability_errors count is owed. 0 for a
     * retained-with-durability-error append (and every other
     * outcome), preserving the pre-Round-8 RETAINED behaviour. */
    uint8_t pending_release_retained_clean;
    uint8_t pruner_pending;
    uint64_t last_sync_us;
    uint8_t have_last_sync;
    uint64_t oldest_dirty_us;
    uint8_t have_dirty;
} vdog_recorder_t;

#if defined(__cplusplus)
#define VDOG_REC_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define VDOG_REC_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

VDOG_REC_STATIC_ASSERT(sizeof(vdog_recorder_t) <= 1024u,
                       "recorder instance within the 1024 B bar");
VDOG_REC_STATIC_ASSERT(sizeof(vdog_rec_telemetry_t) <= 1024u,
                       "recorder telemetry within the 1024 B bar");

int vdog_recorder_init(vdog_recorder_t *r, const vdog_rec_cfg_t *cfg,
                       const vdog_rec_probes_t *probes);
int vdog_rec_epoch_reset(vdog_recorder_t *r, const vdog_capture_t *cap,
                         const vdog_segment_t *w);
/* THE one exactly-once carry-consuming drop-delta primitive: folds any
 * carried_capture_drops into the delta and advances the single
 * last_cut_capture_drops baseline to cur_drops. A regressed cur_drops
 * still consumes the carry. Pump cuts and adapter drain paths all call
 * this one function, never a duplicate. */
uint64_t vdog_rec_consume_capture_drops(vdog_recorder_t *r,
                                        uint64_t cur_drops);
int vdog_rec_pump(vdog_recorder_t *r, vdog_capture_t *cap,
                  vdog_segment_t *w, uint64_t now_us, uint8_t *did_work);
int vdog_rec_snapshot(const vdog_recorder_t *r, vdog_rec_telemetry_t *out);
int vdog_rec_note_shutdown(vdog_recorder_t *r, const vdog_capture_t *cap);
/* Fold one capture-metrics sample into the published capture
 * counters (enqueued, drop breakdown, alloc_failed, frames_invalid,
 * produced) exactly as refresh_telemetry() does: absolute
 * assignment from cum_* folds plus the current epoch delta, never
 * +=, so repeat folds and a later refresh cannot double-count and
 * cap_base_* are left untouched (rebase stays the only folder).
 * Caller holds the capture lock; queue/in_flight are not touched. */
int vdog_rec_fold_capture_metrics(vdog_recorder_t *r,
                                  const vdog_capture_metrics_t *cm);
/* Release a stranded pending_release and commit its deferred append
 * outcome exactly once (Round 5). Caller holds the capture lock;
 * used by the top-of-pump retry and by the adapter stop door. */
int vdog_rec_commit_pending_release(vdog_recorder_t *r,
                                    vdog_capture_t *cap);
/* Fold the dying capture epoch's final deltas into the cumulative
 * totals, preserve unattributed drops as carried_capture_drops, and
 * reset ONLY the capture-side baselines (cap_base_*,
 * last_cut_capture_drops, last_sync_cap_drops) to 0 for the next
 * capture epoch. Pending final records, pending-release outcomes and
 * segment baselines are preserved. Caller holds the capture lock and
 * must re-initialise the capture before the next pump refresh. */
int vdog_rec_rebase_capture_epoch(vdog_recorder_t *r,
                                  const vdog_capture_t *cap);
/* Staged form of vdog_rec_rebase_capture_epoch(): fold a metrics
 * sample taken BEFORE re-initialisation, but only once the caller
 * has confirmed the capture epoch actually reset. A refused init
 * (e.g. VDOG_ERR_CAMERA_OWNED) leaves the counters live, so the
 * caller must not call this then: the old baselines must survive so
 * the next fold still counts each frame exactly once. */
int vdog_rec_rebase_capture_epoch_from_metrics(
    vdog_recorder_t *r, const vdog_capture_metrics_t *m);
int vdog_rec_check_invariants(const vdog_capture_metrics_t *cap,
                              const vdog_segment_metrics_t *seg,
                              const vdog_rec_telemetry_t *rec);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_RECORDER_H */
