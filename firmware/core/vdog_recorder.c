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
    if (rc >= 0 || is_drop_rc(rc) || rc == VDOG_ERR_SEG_NO_HEADROOM ||
        rc == VDOG_ERR_SEG_STATE) {
        return 0;
    }
    return 1;
}

static void cap_lock(vdog_recorder_t *r)
{
    if (r->probes.capture_lock != NULL) {
        r->probes.capture_lock(r->probes.capture_lock_ctx);
    }
}
static void cap_unlock(vdog_recorder_t *r)
{
    if (r->probes.capture_unlock != NULL) {
        r->probes.capture_unlock(r->probes.capture_unlock_ctx);
    }
}

static uint64_t cap_drops_locked(vdog_recorder_t *r, const vdog_capture_t *cap)
{
    vdog_capture_metrics_t m;
    uint64_t drops = 0u;
    cap_lock(r);
    if (vdog_capture_metrics(cap, &m) == VDOG_OK &&
        m.frames_dropped >= r->last_drain_drops_base) {
        drops = m.frames_dropped - r->last_drain_drops_base;
    }
    cap_unlock(r);
    return drops;
}

static void snapshot_baselines(vdog_recorder_t *r, const vdog_capture_t *cap,
                               const vdog_segment_t *w)
{
    if (cap != NULL) {
        vdog_capture_metrics_t m;
        cap_lock(r);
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
    r->has_baseline = 1u;
}

static void refresh_telemetry(vdog_recorder_t *r, const vdog_capture_t *cap,
                              const vdog_segment_t *w)
{
    if (cap != NULL) {
        vdog_capture_metrics_t m;
        cap_lock(r);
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
    if (w != NULL) {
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
            r->tel.has_sd_sample = 1u;
            r->tel.sd_stall_last_us =
                (view.last_class < 5u) ? view.last_us[view.last_class] : 0u;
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

static void pending_push(vdog_recorder_t *r, uint64_t drops)
{
    uint8_t idx;
    if (r->pending_len < VDOG_SEG_FINAL_Q_DEPTH) {
        idx = (uint8_t)((r->pending_head + r->pending_len) % VDOG_SEG_FINAL_Q_DEPTH);
        r->pending[idx].drops = drops;
        r->pending[idx].valid = 1u;
        r->pending_len++;
    } else {
        /* Ring full: overwrite oldest, count as eviction pressure. */
        r->pending[r->pending_head].drops = drops;
        r->pending[r->pending_head].valid = 1u;
        r->pending_head = (uint8_t)((r->pending_head + 1u) % VDOG_SEG_FINAL_Q_DEPTH);
    }
}

/* One bounded drain attempt for the oldest frozen entry. */
static int pending_drain_one(vdog_recorder_t *r, const vdog_capture_t *cap)
{
    int rc;
    if (r->pending_len == 0u || r->probes.drain == NULL) {
        return VDOG_ERR_SEG_STATE;
    }
    rc = r->probes.drain(r->probes.drain_ctx,
                         r->pending[r->pending_head].drops, 2u, 1u);
    r->tel.pump_drain_calls += 1u;
    if (rc == VDOG_OK) {
        vdog_capture_metrics_t m;
        r->pending[r->pending_head].valid = 0u;
        r->pending_head = (uint8_t)((r->pending_head + 1u) % VDOG_SEG_FINAL_Q_DEPTH);
        r->pending_len--;
        cap_lock(r);
        if (vdog_capture_metrics(cap, &m) == VDOG_OK) {
            r->last_drain_drops_base = m.frames_dropped;
        }
        cap_unlock(r);
    }
    return rc;
}

static void pruner_one_pass(vdog_recorder_t *r)
{
    int prc;
    if (r->probes.pruner_run == NULL) {
        r->pruner_pending = 0u;
        return;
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
}

static void dispatch_fault(vdog_recorder_t *r, int rc)
{
    /* Exact table: only FAULTED and SD-band errors fault. Retryable
     * SEG_WRITE/SYNC/CLOCK/ID_EXISTS, begin-refusal codes and
     * SEG_STATE never invent a fault. */
    if (rc == VDOG_ERR_SEG_FAULTED || (rc >= -83 && rc <= -64)) {
        if (r->probes.on_fault != NULL) {
            (void)r->probes.on_fault(r->probes.on_fault_ctx, rc);
        }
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
        pruner_one_pass(r);
        if (did_work != NULL) {
            *did_work = 1u;
        }
    }
    /* Pending final drain retry without waiting for another cut. */
    if (r->pending_len > 0u && r->probes.drain != NULL) {
        int qualified = 1;
        if (r->probes.sd_is_qualified != NULL) {
            qualified = r->probes.sd_qualified_ctx != NULL &&
                        r->probes.sd_is_qualified(r->probes.sd_qualified_ctx);
        }
        if (qualified && pending_drain_one(r, cap) == VDOG_OK &&
            r->pending_len == 0u) {
            /* drained */
        }
        if (did_work != NULL && r->pending_len == 0u) {
            *did_work = 1u;
        }
    }
    cap_lock(r);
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
            int src = vdog_segment_sync(w);
            r->last_sync_us = now_us;
            r->have_last_sync = 1u;
            if (src == VDOG_OK) {
                r->have_dirty = 0u;
            } else {
                dispatch_fault(r, src);
                /* Sync fault may have published a record; drain once. */
                if (w->final_q_len > 0u && r->probes.drain != NULL) {
                    uint64_t drops = cap_drops_locked(r, cap);
                    pending_push(r, drops);
                    (void)pending_drain_one(r, cap);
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
        cap_lock(r);
        (void)vdog_capture_release(cap, &frame);
        cap_unlock(r);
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
        rc = vdog_segment_append(w, frame.data, frame.len, frame.t_us, &cut);
        r->last_activity_us = now_us;
        r->have_activity = 1u;
        if (vdog_segment_metrics(w, &sm) == VDOG_OK) {
            retained_after = sm.frames_retained;
        }
        if (retained_after > retained_before) {
            if (retained_after - retained_before == 1u && rc != VDOG_OK) {
                /* Retained despite durability error: not write_failed. */
                r->tel.sync_durability_errors += 1u;
            }
        } else if (rc < 0 && !is_drop_rc(rc) && rc != VDOG_ERR_SEG_STATE) {
            if (rc == VDOG_ERR_SEG_NO_HEADROOM) {
                r->tel.dropped_no_headroom += 1u;
            } else if (is_write_failed_rc(rc)) {
                r->tel.write_failed += 1u;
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
        /* Release FIRST, then pruner/fault/drain: never prune or do
         * SD drain holding the capture buffer. */
        cap_lock(r);
        (void)vdog_capture_release(cap, &frame);
        cap_unlock(r);
        if (rc == VDOG_ERR_SEG_NO_HEADROOM) {
            r->pruner_pending = 1u;
        }
        dispatch_fault(r, rc);
        if (r->pruner_pending && rc == VDOG_ERR_SEG_NO_HEADROOM) {
            pruner_one_pass(r);
        }
        if (cut != 0u) {
            int qualified = 1;
            if (r->probes.sd_is_qualified != NULL) {
                qualified = r->probes.sd_qualified_ctx != NULL &&
                            r->probes.sd_is_qualified(
                                r->probes.sd_qualified_ctx);
            }
            if (qualified) {
                uint64_t drops = cap_drops_locked(r, cap);
                pending_push(r, drops);
                (void)pending_drain_one(r, cap);
            } else {
                pending_push(r, cap_drops_locked(r, cap));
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
