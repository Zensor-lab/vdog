/*
 * Portable recorder pump (Stage 1.12 WP-1). Caller-owned instance,
 * zero file-scope mutable state, no allocation.
 */
#include <string.h>

#include "vdog_recorder.h"

static uint64_t sub_sat(uint64_t a, uint64_t b)
{
    return (a >= b) ? (a - b) : 0u;
}

static int is_drop_rc(int rc)
{
    return rc == VDOG_SEG_DROPPED_TS || rc == VDOG_SEG_DROPPED_SIZE ||
           rc == VDOG_SEG_DROPPED_MALFORMED;
}

static int is_write_failed_rc(int rc)
{
    if (rc >= 0 || is_drop_rc(rc) || rc == VDOG_ERR_SEG_NO_HEADROOM) {
        return 0;
    }
    return 1;
}

static int cap_lock(vdog_recorder_t *r)
{
    if (r->probes.capture_lock != NULL) {
        return r->probes.capture_lock(r->probes.capture_lock_ctx);
    }
    return 1;
}
static void cap_unlock(vdog_recorder_t *r)
{
    if (r->probes.capture_unlock != NULL) {
        r->probes.capture_unlock(r->probes.capture_unlock_ctx);
    }
}

/* Capture metrics assuming the caller already holds the capture
 * lock (Round 4 H6: boundary samples must be taken atomically in
 * the same hold as pop/release, never in a separate lock cycle). */
static int read_capture_metrics_locked(const vdog_capture_t *cap,
                                       uint64_t *cur_drops)
{
    vdog_capture_metrics_t m;
    if (cur_drops == NULL || cap == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (vdog_capture_metrics(cap, &m) != VDOG_OK) {
        return VDOG_ERR_CAPTURE_STATE;
    }
    *cur_drops = m.frames_dropped;
    return VDOG_OK;
}

static void apply_pending_outcome(vdog_recorder_t *r)
{
    switch (r->pending_release_outcome) {
    case VDOG_REC_OUTCOME_RETAINED:
        r->tel.sync_durability_errors += 1u;
        break;
    case VDOG_REC_OUTCOME_NO_HEADROOM:
        r->tel.dropped_no_headroom += 1u;
        break;
    case VDOG_REC_OUTCOME_WRITE_FAILED:
        r->tel.write_failed += 1u;
        break;
    default:
        break;
    }
    r->pending_release_outcome = 0u;
}

/* Synchronized capture-metrics sample: VDOG_OK only when the lock
 * was held and vdog_capture_metrics succeeded; any failure is an
 * explicit status so callers never advance a baseline on stale data
 * (Round 3 H6). */
static int read_capture_metrics(vdog_recorder_t *r, const vdog_capture_t *cap,
                                uint64_t *cur_drops)
{
    vdog_capture_metrics_t m;
    if (cur_drops == NULL || cap == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (!cap_lock(r)) {
        return VDOG_ERR_CAPTURE_STATE;
    }
    if (vdog_capture_metrics(cap, &m) != VDOG_OK) {
        cap_unlock(r);
        return VDOG_ERR_CAPTURE_STATE;
    }
    *cur_drops = m.frames_dropped;
    cap_unlock(r);
    return VDOG_OK;
}

/* Frozen cutover delta: read cumulative drops, advance the cut base
 * immediately (not on drain success), return the delta. Caller must
 * have verified read_capture_metrics succeeded. */
static uint64_t cut_delta_from_cur(vdog_recorder_t *r, uint64_t cur)
{
    uint64_t d;
    if (cur < r->last_cut_capture_drops) {
        r->last_cut_capture_drops = cur;
        return 0u;
    }
    d = cur - r->last_cut_capture_drops;
    r->last_cut_capture_drops = cur;
    return d;
}

static void snapshot_baselines(vdog_recorder_t *r, const vdog_capture_t *cap,
                               const vdog_segment_t *w)
{
    if (cap != NULL) {
        vdog_capture_metrics_t m;
        if (cap_lock(r)) {
        if (vdog_capture_metrics(cap, &m) == VDOG_OK) {
            r->base_produced = m.frames_accepted + m.frames_dropped +
                               m.frames_invalid;
            r->base_enqueued = m.frames_accepted;
            r->base_drop_on_enqueue = m.dropped_queue_full +
                                      m.dropped_oversize +
                                      m.dropped_timestamp_tie;
            r->base_alloc_failed = m.acquire_failures;
            r->base_frames_invalid = m.frames_invalid;
            r->base_frames_dropped = m.frames_dropped;
            r->base_dropped_queue_full = m.dropped_queue_full;
            r->base_dropped_oversize = m.dropped_oversize;
            r->base_dropped_timestamp_tie = m.dropped_timestamp_tie;
        }
        cap_unlock(r);
        }
    }
    if (w != NULL) {
        vdog_segment_metrics_t m;
        if (vdog_segment_metrics(w, &m) == VDOG_OK) {
            r->base_written = m.frames_retained;
            r->base_drop_on_flush = m.frames_dropped_ts +
                                    m.frames_dropped_size +
                                    m.frames_dropped_bad;
            r->base_final_evictions = m.final_evictions;
        }
    }
    r->last_drain_drops_base = r->base_frames_dropped;
    r->last_cut_capture_drops = r->base_frames_dropped;
    r->has_baseline = 1u;
}

static void refresh_telemetry(vdog_recorder_t *r, const vdog_capture_t *cap,
                              const vdog_segment_t *w)
{
    if (cap != NULL) {
        vdog_capture_metrics_t m;
        if (cap_lock(r)) {
        if (vdog_capture_metrics(cap, &m) == VDOG_OK) {
            r->tel.produced = sub_sat(m.frames_accepted + m.frames_dropped +
                                      m.frames_invalid,
                                      r->base_produced);
            r->tel.enqueued = sub_sat(m.frames_accepted, r->base_enqueued);
            r->tel.drop_on_enqueue =
                sub_sat(m.dropped_queue_full + m.dropped_oversize +
                            m.dropped_timestamp_tie,
                        r->base_drop_on_enqueue);
            r->tel.alloc_failed = sub_sat(m.acquire_failures,
                                          r->base_alloc_failed);
            r->tel.frames_invalid = sub_sat(m.frames_invalid,
                                            r->base_frames_invalid);
            r->tel.dropped_queue_full =
                sub_sat(m.dropped_queue_full, r->base_dropped_queue_full);
            r->tel.dropped_oversize =
                sub_sat(m.dropped_oversize, r->base_dropped_oversize);
            r->tel.dropped_timestamp_tie = sub_sat(
                m.dropped_timestamp_tie, r->base_dropped_timestamp_tie);
            r->tel.queue_depth = cap->queue_len;
            if ((uint32_t)cap->queue_len > r->tel.queue_high_water) {
                r->tel.queue_high_water = cap->queue_len;
            }
            r->tel.in_flight = (uint64_t)cap->queue_len +
                               (uint64_t)cap->held_len;
        }
        cap_unlock(r);
        }
    }
    /* While a release is stranded, the popped frame is still
     * in_flight (B1): do not yet count it as written, so
     * Invariant 2 stays conserved until the retry releases it. */
    if (w != NULL && !r->pending_release_valid) {
        vdog_segment_metrics_t m;
        if (vdog_segment_metrics(w, &m) == VDOG_OK) {
            r->tel.written = sub_sat(m.frames_retained, r->base_written);
            r->tel.drop_on_flush = sub_sat(
                m.frames_dropped_ts + m.frames_dropped_size +
                    m.frames_dropped_bad,
                r->base_drop_on_flush);
            r->tel.final_evictions =
                sub_sat(m.final_evictions, r->base_final_evictions);
        }
    }
}

static void sample_probes(vdog_recorder_t *r)
{
    if (r->probes.heap_probe != NULL) {
        vdog_rec_mem_probe_t out;
        if (r->probes.heap_probe(r->probes.heap_ctx, &out) == VDOG_OK) {
            r->tel.mem = out;
            r->tel.has_mem_sample = 1u;
        }
    }
    if (r->probes.stack_probe != NULL) {
        uint32_t v;
        if (r->probes.stack_probe(r->probes.stack_ctx,
                                  VDOG_REC_TASK_WRITER, &v) == VDOG_OK) {
            r->tel.stack_writer_hwm = v;
        }
        if (r->probes.stack_probe(r->probes.stack_ctx,
                                  VDOG_REC_TASK_PRODUCER, &v) == VDOG_OK) {
            r->tel.stack_producer_hwm = v;
        }
    }
    if (r->probes.sd_stats != NULL) {
        vdog_rec_sd_stats_view_t view;
        uint32_t i;
        if (r->probes.sd_stats(r->probes.sd_stats_ctx, &view) == VDOG_OK) {
            uint64_t count = 0u;
            uint64_t mx = 0u;
            for (i = 0u; i < 5u; ++i) {
                count += view.stalls[i];
                if (view.max_us[i] > mx) {
                    mx = view.max_us[i];
                }
            }
            r->tel.sd_stall_count = count;
            r->tel.sd_stall_max_us = mx;
            if (view.total_ops == 0u) {
                r->tel.has_sd_sample = 0u;
                r->tel.sd_stall_last_us = 0u;
            } else {
                r->tel.has_sd_sample = 1u;
                r->tel.sd_stall_last_us =
                    (view.last_class < 5u) ? view.last_us[view.last_class]
                                           : 0u;
            }
            r->tel.sd_card_removals = view.card_removals;
            r->tel.sd_no_card_events = view.no_card_events;
            r->tel.sd_out_of_space = view.out_of_space;
        }
    }
    if (r->probes.pool_waits != NULL) {
        r->tel.pool_waits = r->probes.pool_waits(r->probes.pool_waits_ctx);
    }
    if (r->probes.recovery_attempts != NULL) {
        r->tel.recovery_attempts =
            r->probes.recovery_attempts(r->probes.recovery_ctx);
    }
    if (r->probes.indicate != NULL) {
        (void)r->probes.indicate(r->probes.indicate_ctx);
    }
}

static void heartbeat(vdog_recorder_t *r)
{
    if (r->probes.heartbeat != NULL) {
        r->probes.heartbeat(r->probes.heartbeat_ctx);
    }
}

static void process_commands(vdog_recorder_t *r)
{
    uint32_t i;
    if (r->probes.command_pop == NULL) {
        return;
    }
    for (i = 0u; i < 8u; ++i) {
        vdog_rec_command_t cmd;
        int rc;
        cmd.kind = VDOG_REC_CMD_NONE;
        cmd.arg = 0u;
        rc = r->probes.command_pop(r->probes.command_ctx, &cmd);
        if (rc != VDOG_OK) {
            break;
        }
        if (cmd.kind == VDOG_REC_CMD_SHUTDOWN) {
            r->shutdown_requested = 1u;
            r->tel.start_stop_cycles += 1u;
            if (r->probes.shutdown_request != NULL) {
                (void)r->probes.shutdown_request(
                    r->probes.shutdown_ctx);
            }
        } else if (cmd.kind == VDOG_REC_CMD_CARD_REMOVED) {
            r->tel.sd_card_removals += 1u;
            if (r->probes.card_removed != NULL) {
                (void)r->probes.card_removed(r->probes.card_removed_ctx);
            } else if (r->probes.on_fault != NULL) {
                (void)r->probes.on_fault(r->probes.on_fault_ctx,
                                         VDOG_ERR_SD_NO_CARD);
            }
        } else if (cmd.kind == VDOG_REC_CMD_CARD_INSERTED) {
            r->shutdown_requested = 0u;
            if (r->probes.card_inserted != NULL) {
                (void)r->probes.card_inserted(
                    r->probes.card_inserted_ctx);
            }
        } else if (cmd.kind == VDOG_REC_CMD_PRUNER_RUN) {
            if (r->probes.pruner_run != NULL) {
                int prc = r->probes.pruner_run(r->probes.pruner_ctx);
                if (prc == VDOG_ERR_PRUNER_NO_EVICTABLE &&
                    r->probes.on_fault != NULL) {
                    (void)r->probes.on_fault(r->probes.on_fault_ctx, prc);
                    r->tel.fault_latches += 1u;
                }
            }
        }
    }
}

int vdog_recorder_init(vdog_recorder_t *r, const vdog_rec_cfg_t *cfg,
                       const vdog_rec_probes_t *probes)
{
    if (r == NULL || cfg == NULL || probes == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (cfg->queue_capacity < 1u || cfg->queue_capacity > 8u) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (cfg->sync_period_us > VDOG_SEG_SYNC_PERIOD_MAX) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(r, 0, sizeof(*r));
    r->cfg = *cfg;
    r->probes = *probes;
    r->inited = 1u;
    if (cfg->has_epoch_baseline != 0u) {
        r->base_produced = cfg->epoch_base_produced;
        r->base_enqueued = cfg->epoch_base_enqueued;
        r->base_frames_dropped = cfg->epoch_base_frames_dropped;
        r->last_drain_drops_base = cfg->epoch_base_frames_dropped;
        r->last_cut_capture_drops = cfg->epoch_base_frames_dropped;
        r->has_baseline = 1u;
    }
    return VDOG_OK;
}

int vdog_rec_epoch_reset(vdog_recorder_t *r, const vdog_capture_t *cap,
                         const vdog_segment_t *w)
{
    if (r == NULL || !r->inited) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Reset epoch-scoped counters together; lifetime accumulators
     * (pump_iterations, fault_latches, start_stop_cycles,
     * has_sd_sample) are preserved. */
    r->tel.write_failed = 0u;
    r->tel.dropped_no_headroom = 0u;
    r->tel.sync_durability_errors = 0u;
    r->tel.dropped_on_shutdown = 0u;
    r->tel.queue_high_water = 0u;
    r->tel.final_evictions = 0u;
    r->pending_head = 0u;
    r->pending_len = 0u;
    memset(r->pending, 0, sizeof(r->pending));
    r->pending_release_valid = 0u;
    r->pending_release_outcome = 0u;
    memset(&r->pending_release, 0, sizeof(r->pending_release));
    r->pruner_pending = 0u;
    r->have_activity = 0u;
    r->have_last_sync = 0u;
    r->have_dirty = 0u;
    r->shutdown_requested = 0u;
    snapshot_baselines(r, cap, w);
    refresh_telemetry(r, cap, w);
    return VDOG_OK;
}

int vdog_rec_note_shutdown(vdog_recorder_t *r, const vdog_capture_t *cap)
{
    if (r == NULL || !r->inited || cap == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    r->tel.dropped_on_shutdown += (uint64_t)cap->queue_len +
                                  (uint64_t)cap->held_len;
    r->tel.in_flight = 0u;
    return VDOG_OK;
}

static void pending_push_resolved(vdog_recorder_t *r, uint64_t drops,
                                  const char *clip_id, uint8_t resolved)
{
    uint8_t idx;
    size_t i;
    if (r->pending_len < VDOG_SEG_FINAL_Q_DEPTH) {
        idx = (uint8_t)((r->pending_head + r->pending_len) % VDOG_SEG_FINAL_Q_DEPTH);
        memset(r->pending[idx].clip_id, 0, sizeof(r->pending[idx].clip_id));
        if (clip_id != NULL) {
            for (i = 0u; i < sizeof(r->pending[idx].clip_id) - 1u &&
                        clip_id[i] != '\0'; ++i) {
                r->pending[idx].clip_id[i] = clip_id[i];
            }
        }
        r->pending[idx].drops = drops;
        r->pending[idx].valid = 1u;
        r->pending[idx].drop_delta_resolved = resolved;
        r->pending_len++;
    } else {
        /* Ring full: overwrite oldest. */
        memset(r->pending[r->pending_head].clip_id, 0,
               sizeof(r->pending[r->pending_head].clip_id));
        if (clip_id != NULL) {
            for (i = 0u; i < sizeof(r->pending[r->pending_head].clip_id) - 1u &&
                        clip_id[i] != '\0'; ++i) {
                r->pending[r->pending_head].clip_id[i] = clip_id[i];
            }
        }
        r->pending[r->pending_head].drops = drops;
        r->pending[r->pending_head].valid = 1u;
        r->pending[r->pending_head].drop_delta_resolved = resolved;
        r->pending_head = (uint8_t)((r->pending_head + 1u) % VDOG_SEG_FINAL_Q_DEPTH);
    }
}

/* Enqueue one pending-drain entry per record published by a single
 * segment op (Round 4 H7/M9: one append/sync can publish TWO final
 * records). published_count is the exact segments_published delta
 * (0, 1, or 2); clip IDs come from the final_q tail (the newest
 * published_count entries, in capture order). The first entry carries
 * the frozen first-record delta; every later entry carries delta 0
 * because the shared last_cut_capture_drops baseline already
 * advanced past the first. */
static void enqueue_published(vdog_recorder_t *r, const vdog_segment_t *w,
                              uint64_t pub_before, uint64_t first_drops,
                              uint8_t first_resolved)
{
    uint64_t pub_after;
    uint64_t count;
    uint64_t i;
    if (w == NULL) {
        return;
    }
    pub_after = w->segments_published;
    if (pub_after <= pub_before) {
        return;
    }
    count = pub_after - pub_before;
    if (count > (uint64_t)VDOG_SEG_FINAL_Q_DEPTH) {
        count = (uint64_t)VDOG_SEG_FINAL_Q_DEPTH;
    }
    if (w->final_q_len == 0u) {
        /* Published record already consumed by a direct drain; fall
         * back to a single entry with the pre-op clip id shape. */
        pending_push_resolved(r, first_drops, NULL, first_resolved);
        return;
    }
    for (i = 0u; i < count; ++i) {
        uint8_t idx;
        const char *clip_id;
        if (count > (uint64_t)w->final_q_len) {
            /* Eviction left fewer queued records than published;
             * only the surviving tail entries are identifiable. */
            if (i < count - (uint64_t)w->final_q_len) {
                continue;
            }
            idx = (uint8_t)((w->final_q_head +
                             (i - (count - (uint64_t)w->final_q_len))) %
                            VDOG_SEG_FINAL_Q_DEPTH);
        } else {
            idx = (uint8_t)((w->final_q_head +
                             ((uint64_t)w->final_q_len - count + i)) %
                            VDOG_SEG_FINAL_Q_DEPTH);
        }
        clip_id = w->final_q[idx].clip_id;
        pending_push_resolved(r, (i == 0u) ? first_drops : 0u,
                              (clip_id[0] != '\0') ? clip_id : NULL,
                              (i == 0u) ? first_resolved : 1u);
    }
}

/* One bounded drain attempt for the oldest frozen entry: exactly one
 * clip per drain call (max_records=1). The ring entry is popped only
 * when the segment final queue actually shrank (consumed). An
 * unresolved entry (cutover metrics timed out) is re-sampled first;
 * on failure the entry is NOT drained and the baseline is untouched
 * (Round 3 H6). *drains_this_pump enforces the shared <=2 budget. */
static int pending_drain_one(vdog_recorder_t *r, const vdog_capture_t *cap,
                             const vdog_segment_t *w, int *drains_this_pump)
{
    int rc;
    uint8_t before_len = (w != NULL) ? w->final_q_len : 0u;
    if (r->pending_len == 0u || r->probes.drain == NULL ||
        drains_this_pump == NULL || *drains_this_pump >= 2) {
        return VDOG_ERR_SEG_STATE;
    }
    if (!r->pending[r->pending_head].drop_delta_resolved) {
        uint64_t cur = 0u;
        if (read_capture_metrics(r, cap, &cur) != VDOG_OK) {
            return VDOG_ERR_CAPTURE_STATE;
        }
        r->pending[r->pending_head].drops = cut_delta_from_cur(r, cur);
        r->pending[r->pending_head].drop_delta_resolved = 1u;
    }
    rc = r->probes.drain(r->probes.drain_ctx,
                         r->pending[r->pending_head].drops, 1u, 1u);
    r->tel.pump_drain_calls += 1u;
    *drains_this_pump += 1;
    if (rc == VDOG_OK && (w == NULL || w->final_q_len < before_len)) {
        r->pending[r->pending_head].valid = 0u;
        r->pending[r->pending_head].drop_delta_resolved = 0u;
        r->pending_head = (uint8_t)((r->pending_head + 1u) % VDOG_SEG_FINAL_Q_DEPTH);
        r->pending_len--;
    }
    return rc;
}

/* Up to 2 drain calls per pump (Q13 budget), shared across the whole
 * pump via *drains_this_pump. Stops on failure or when an entry is
 * not consumed. Returns 1 if any entry was consumed. */
static int pending_drain_loop(vdog_recorder_t *r, const vdog_capture_t *cap,
                              const vdog_segment_t *w, int *drains_this_pump)
{
    int consumed = 0;
    while (r->pending_len > 0u && drains_this_pump != NULL &&
           *drains_this_pump < 2) {
        uint8_t before = r->pending_len;
        if (pending_drain_one(r, cap, w, drains_this_pump) != VDOG_OK) {
            break;
        }
        if (r->pending_len < before) {
            consumed = 1;
        } else {
            break;
        }
    }
    return consumed;
}

static int pruner_one_pass(vdog_recorder_t *r)
{
    int prc;
    if (r->probes.pruner_run == NULL) {
        r->pruner_pending = 0u;
        return VDOG_OK;
    }
    prc = r->probes.pruner_run(r->probes.pruner_ctx);
    if (prc == VDOG_ERR_PRUNER_NO_EVICTABLE) {
        r->pruner_pending = 0u;
        r->tel.fault_latches += 1u;
        if (r->probes.on_fault != NULL) {
            (void)r->probes.on_fault(r->probes.on_fault_ctx, prc);
        }
    } else if (prc == VDOG_ERR_PRUNER_BUDGET) { /* resume next pump */
        r->pruner_pending = 1u;
    } else if (prc == VDOG_OK) {
        r->pruner_pending = 0u;
    }
    return prc;
}

static void maybe_rebegin(vdog_recorder_t *r, const vdog_segment_t *w)
{
    if (w != NULL && vdog_segment_state(w) != VDOG_SEGMENT_ACTIVE &&
        r->probes.segment_begin != NULL) {
        (void)r->probes.segment_begin(r->probes.segment_begin_ctx);
    }
}

/* Unified durability dispatch (Round 3 H7): -89/-90 are retryable
 * while the segment stays ACTIVE and fault-closed only when the
 * resulting state is not ACTIVE. Other FAULTED / SD-band errors keep
 * the exact table. Adapter checks NO_CARD first. */
static void dispatch_fault(vdog_recorder_t *r, int rc,
                           const vdog_segment_t *w)
{
    if (rc == VDOG_ERR_SEG_WRITE || rc == VDOG_ERR_SEG_SYNC) {
        if (w != NULL && vdog_segment_state(w) == VDOG_SEGMENT_ACTIVE) {
            return;
        }
        if (r->probes.on_fault != NULL) {
            (void)r->probes.on_fault(r->probes.on_fault_ctx, rc);
        }
        return;
    }
    if (rc == VDOG_ERR_SEG_FAULTED || (rc >= -83 && rc <= -64)) {
        if (r->probes.on_fault != NULL) {
            (void)r->probes.on_fault(r->probes.on_fault_ctx, rc);
        }
    }
}

/* Idle-sync dispatch: same state-based rule as append. A negative rc
 * while still ACTIVE is retryable (no dispatch); a FAULT / non-ACTIVE
 * result dispatches. Success with FAULT state dispatches FAULTED. */
static void dispatch_sync_fault(vdog_recorder_t *r, int rc,
                                const vdog_segment_t *w)
{
    if (r->probes.on_fault == NULL) {
        return;
    }
    if (rc < 0) {
        if (w != NULL && vdog_segment_state(w) == VDOG_SEGMENT_ACTIVE) {
            return;
        }
        (void)r->probes.on_fault(r->probes.on_fault_ctx, rc);
    } else if (w != NULL && vdog_segment_state(w) == VDOG_SEGMENT_FAULT) {
        (void)r->probes.on_fault(r->probes.on_fault_ctx,
                                 VDOG_ERR_SEG_FAULTED);
    }
}

int vdog_rec_pump(vdog_recorder_t *r, vdog_capture_t *cap,
                  vdog_segment_t *w, uint64_t now_us, uint8_t *did_work)
{
    vdog_capture_frame_t frame;
    int rc;

    if (r == NULL || !r->inited || cap == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (did_work != NULL) {
        *did_work = 0u;
    }
    r->tel.pump_iterations += 1u;
    {
        int drains_this_pump = 0;
        /* B1: retry a stranded pending release before any new pop,
         * prune, or shutdown. Never pop/prune while one is held. */
        if (r->pending_release_valid) {
            if (cap_lock(r)) {
                (void)vdog_capture_release(cap, &r->pending_release);
                cap_unlock(r);
                r->pending_release_valid = 0u;
                /* Deferred append accounting lands only now, when
                 * the release actually succeeded (Round 4 B1). */
                apply_pending_outcome(r);
                if (r->tel.in_flight > 0u) {
                    r->tel.in_flight -= 1u;
                }
            } else {
                refresh_telemetry(r, cap, w);
                sample_probes(r);
                heartbeat(r);
                return VDOG_ERR_CAPTURE_STATE;
            }
        }
        if (!r->has_baseline) {
            snapshot_baselines(r, cap, w);
        }
    process_commands(r);
    if (r->probes.sup_tick != NULL) {
        (void)r->probes.sup_tick(r->probes.sup_ctx);
    }
    if (r->shutdown_requested) {
        refresh_telemetry(r, cap, w);
        sample_probes(r);
        heartbeat(r);
        return VDOG_OK;
    }
    /* Pending pruner pass: one bounded pass per Writer iteration. */
    if (r->pruner_pending) {
        int prc = pruner_one_pass(r);
        if (did_work != NULL) {
            *did_work = 1u;
        }
        if (prc == VDOG_OK) {
            maybe_rebegin(r, w);
        }
    }
    /* Pending final drain retry without waiting for another cut:
     * one clip per drain call, up to 2 calls per pump. */
    if (r->pending_len > 0u && r->probes.drain != NULL) {
        int qualified = 1;
        if (r->probes.sd_is_qualified != NULL) {
            qualified = r->probes.sd_qualified_ctx != NULL &&
                        r->probes.sd_is_qualified(r->probes.sd_qualified_ctx);
        }
        if (qualified && pending_drain_loop(r, cap, w, &drains_this_pump)) {
            if (did_work != NULL) {
                *did_work = 1u;
            }
        }
    }
    uint64_t pop_boundary_drops = 0u;
    uint8_t have_pop_boundary = 0u;
    /* Never pop a frame for a non-ACTIVE segment: the frame stays
     * queued (in_flight) until re-begin restores ACTIVE. */
    if (w != NULL && vdog_segment_state(w) != VDOG_SEGMENT_ACTIVE) {
        refresh_telemetry(r, cap, w);
        sample_probes(r);
        heartbeat(r);
        return VDOG_OK;
    }
    if (!cap_lock(r)) {
        /* Mutex timeout: abort without touching capture state. */
        refresh_telemetry(r, cap, w);
        sample_probes(r);
        heartbeat(r);
        return VDOG_ERR_CAPTURE_STATE;
    }
    /* Round 4 H6: capture the cut-boundary drop count in the
     * SAME capture-lock hold as pop (pre-append). */
    if (read_capture_metrics_locked(cap, &pop_boundary_drops) == VDOG_OK) {
        have_pop_boundary = 1u;
    }
    rc = vdog_capture_pop(cap, &frame);
    cap_unlock(r);
    if (rc == VDOG_ERR_CAPTURE_EMPTY) {
        if (w != NULL && vdog_segment_state(w) == VDOG_SEGMENT_ACTIVE &&
            vdog_segment_current_frames(w) >
                vdog_segment_persisted_frames(w) &&
            ((r->have_dirty && now_us >= r->oldest_dirty_us &&
              (now_us - r->oldest_dirty_us) >= r->cfg.sync_period_us) ||
             (r->have_last_sync && now_us >= r->last_sync_us &&
              (now_us - r->last_sync_us) >= r->cfg.sync_period_us))) {
            {
                uint64_t pub_before = w->segments_published;
                uint64_t cur_drops = 0u;
                int src;
                src = vdog_segment_sync(w);
                r->last_sync_us = now_us;
                r->have_last_sync = 1u;
                if (src == VDOG_OK &&
                    vdog_segment_state(w) == VDOG_SEGMENT_ACTIVE) {
                    r->have_dirty = 0u;
                } else {
                    /* Fault-closed only: ACTIVE retryable syncs
                     * dispatch nothing and enqueue nothing (H7). */
                    int fault_closed = !(w != NULL &&
                        vdog_segment_state(w) == VDOG_SEGMENT_ACTIVE);
                    dispatch_sync_fault(r, src, w);
                    if (fault_closed &&
                        w->segments_published != pub_before &&
                        r->probes.drain != NULL) {
                        if (read_capture_metrics(r, cap, &cur_drops) ==
                            VDOG_OK) {
                            enqueue_published(r, w, pub_before,
                                              cut_delta_from_cur(r, cur_drops),
                                              1u);
                        } else {
                            enqueue_published(r, w, pub_before, 0u, 0u);
                        }
                        (void)pending_drain_loop(r, cap, w,
                                                 &drains_this_pump);
                    }
                }
            }
            if (did_work != NULL) {
                *did_work = 1u;
            }
        }
        refresh_telemetry(r, cap, w);
        sample_probes(r);
        heartbeat(r);
        return VDOG_OK;
    }
    if (rc != VDOG_OK) {
        refresh_telemetry(r, cap, w);
        sample_probes(r);
        return rc;
    }
    if (w == NULL) {
        if (cap_lock(r)) {
            (void)vdog_capture_release(cap, &frame);
            cap_unlock(r);
        } else {
            r->pending_release = frame;
            r->pending_release_valid = 1u;
            r->pending_release_outcome = 0u;
            r->tel.in_flight += 1u;
        }
        if (did_work != NULL) {
            *did_work = 1u;
        }
        refresh_telemetry(r, cap, w);
        sample_probes(r);
        heartbeat(r);
        return VDOG_OK;
    }
    {
        uint8_t cut = 0u;
        uint64_t retained_before = 0u;
        uint64_t retained_after = 0u;
        vdog_segment_metrics_t sm;
        if (vdog_segment_metrics(w, &sm) == VDOG_OK) {
            retained_before = sm.frames_retained;
        }
        {
            uint64_t pub_before = w->segments_published;
            uint8_t outcome = VDOG_REC_OUTCOME_NONE;
            uint64_t boundary_drops = pop_boundary_drops;
            uint8_t have_boundary = have_pop_boundary;
            rc = vdog_segment_append(w, frame.data, frame.len, frame.t_us, &cut);
            r->last_activity_us = now_us;
            r->have_activity = 1u;
            if (vdog_segment_metrics(w, &sm) == VDOG_OK) {
                retained_after = sm.frames_retained;
            }
            /* Classify the append outcome now, but DEFER applying it
             * until the release succeeds (Round 4 B1). */
            if (retained_after > retained_before) {
                if (retained_after - retained_before == 1u && rc != VDOG_OK) {
                    outcome = VDOG_REC_OUTCOME_RETAINED;
                }
            } else if (rc < 0 && !is_drop_rc(rc)) {
                if (rc == VDOG_ERR_SEG_NO_HEADROOM) {
                    outcome = VDOG_REC_OUTCOME_NO_HEADROOM;
                } else if (is_write_failed_rc(rc)) {
                    outcome = VDOG_REC_OUTCOME_WRITE_FAILED;
                }
            }
            if (vdog_segment_current_frames(w) >
                vdog_segment_persisted_frames(w)) {
                if (!r->have_dirty) {
                    r->oldest_dirty_us = now_us;
                    r->have_dirty = 1u;
                }
            } else {
                r->have_dirty = 0u;
            }
            if (r->probes.on_append_outcome != NULL) {
                (void)r->probes.on_append_outcome(r->probes.on_append_ctx, rc,
                                                    cut);
            }
            if (cap_lock(r)) {
                /* Update the cut boundary in the SAME hold as
                 * release (Round 4 H6), then release. */
                if (read_capture_metrics_locked(cap, &boundary_drops) ==
                    VDOG_OK) {
                    have_boundary = 1u;
                }
                (void)vdog_capture_release(cap, &frame);
                cap_unlock(r);
                if (outcome != VDOG_REC_OUTCOME_NONE) {
                    r->pending_release_outcome = outcome;
                    apply_pending_outcome(r);
                }
            } else {
                /* B1: retain ownership; next pump retries before any
                 * pop/prune. Outcome stays deferred until then. */
                r->pending_release = frame;
                r->pending_release_valid = 1u;
                r->pending_release_outcome = outcome;
                r->tel.in_flight += 1u;
            }
            if (rc == VDOG_ERR_SEG_NO_HEADROOM) {
                r->pruner_pending = 1u;
            }
            dispatch_fault(r, rc, w);
            if (r->pruner_pending && rc == VDOG_ERR_SEG_NO_HEADROOM &&
                !r->pending_release_valid) {
                int prc = pruner_one_pass(r);
                if (prc == VDOG_OK) {
                    maybe_rebegin(r, w);
                }
            }
            if (w->segments_published != pub_before) {
                int qualified = 1;
                uint64_t cur_drops = 0u;
                if (r->probes.sd_is_qualified != NULL) {
                    qualified = r->probes.sd_qualified_ctx != NULL &&
                                r->probes.sd_is_qualified(
                                    r->probes.sd_qualified_ctx);
                }
                /* Enqueue ALL published records (1 or 2) from the
                 * locked boundary; a post-cutover metrics read is
                 * only a fallback when no locked boundary exists,
                 * and its timeout freezes the locked boundary
                 * instead of re-sampling later drops. */
                if (have_boundary) {
                    enqueue_published(r, w, pub_before,
                                      cut_delta_from_cur(r, boundary_drops),
                                      1u);
                } else if (read_capture_metrics(r, cap, &cur_drops) ==
                           VDOG_OK) {
                    enqueue_published(r, w, pub_before,
                                      cut_delta_from_cur(r, cur_drops), 1u);
                } else {
                    enqueue_published(r, w, pub_before, 0u, 0u);
                }
                if (qualified && !r->pending_release_valid) {
                    (void)pending_drain_loop(r, cap, w, &drains_this_pump);
                }
            }
        }
    }
    if (did_work != NULL) {
        *did_work = 1u;
    }
    refresh_telemetry(r, cap, w);
    sample_probes(r);
    heartbeat(r);
    return rc;
    } /* drains_this_pump scope */
}

int vdog_rec_snapshot(const vdog_recorder_t *r, vdog_rec_telemetry_t *out)
{
    if (r == NULL || !r->inited || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out = r->tel;
    return VDOG_OK;
}

int vdog_rec_check_invariants(const vdog_capture_metrics_t *cap,
                              const vdog_segment_metrics_t *seg,
                              const vdog_rec_telemetry_t *rec)
{
    if (cap == NULL || seg == NULL || rec == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (cap->frames_dropped != cap->dropped_queue_full +
                                   cap->dropped_oversize +
                                   cap->dropped_timestamp_tie) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (rec->produced != rec->enqueued + rec->drop_on_enqueue +
                             rec->frames_invalid) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (rec->enqueued != rec->written + rec->drop_on_flush +
                             rec->write_failed + rec->dropped_no_headroom +
                             rec->dropped_on_shutdown + rec->in_flight) {
        return VDOG_ERR_INVALID_ARG;
    }
    (void)seg;
    return VDOG_OK;
}
