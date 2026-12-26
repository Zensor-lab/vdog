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

static void snapshot_baselines(vdog_recorder_t *r, const vdog_capture_t *cap,
                               const vdog_segment_t *w)
{
    if (cap != NULL) {
        vdog_capture_metrics_t m;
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
            if (view.last_class < 5u) {
                r->tel.sd_stall_last_us = view.last_us[view.last_class];
            }
            r->tel.sd_card_removals = view.card_removals;
            r->tel.sd_no_card_events = view.no_card_events;
            r->tel.sd_out_of_space = view.out_of_space;
        }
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
        } else if (cmd.kind == VDOG_REC_CMD_CARD_REMOVED) {
            r->tel.sd_card_removals += 1u;
            if (r->probes.on_fault != NULL) {
                (void)r->probes.on_fault(r->probes.on_fault_ctx,
                                         VDOG_ERR_SD_NO_CARD);
            }
        } else if (cmd.kind == VDOG_REC_CMD_CARD_INSERTED) {
            r->shutdown_requested = 0u;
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
    rc = vdog_capture_pop(cap, &frame);
    if (rc == VDOG_ERR_CAPTURE_EMPTY) {
        /* Wait-timeout path (H3): sync only when ACTIVE, dirty, due. */
        if (w != NULL && vdog_segment_state(w) == VDOG_SEGMENT_ACTIVE &&
            vdog_segment_current_frames(w) >
                vdog_segment_persisted_frames(w) &&
            r->have_activity &&
            (now_us >= r->last_activity_us) &&
            (now_us - r->last_activity_us) >= r->cfg.sync_period_us) {
            (void)vdog_segment_sync(w);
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
    /* Writer owns the frame from here; release exactly once below. */
    if (w == NULL) {
        (void)vdog_capture_release(cap, &frame);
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
        rc = vdog_segment_append(w, frame.data, frame.len, frame.t_us, &cut);
        r->last_activity_us = now_us;
        r->have_activity = 1u;
        if (is_write_failed_rc(rc)) {
            r->tel.write_failed += 1u;
        }
        if (r->probes.on_append_outcome != NULL) {
            (void)r->probes.on_append_outcome(r->probes.on_append_ctx, rc,
                                              cut);
        }
        if (rc == VDOG_ERR_SEG_NO_HEADROOM && r->probes.pruner_run != NULL) {
            int prc = r->probes.pruner_run(r->probes.pruner_ctx);
            if (prc == VDOG_ERR_PRUNER_NO_EVICTABLE) {
                r->tel.fault_latches += 1u;
                if (r->probes.on_fault != NULL) {
                    (void)r->probes.on_fault(r->probes.on_fault_ctx, prc);
                }
            }
        }
        if (rc == VDOG_ERR_SEG_FAULTED ||
            (rc < 0 && rc <= VDOG_ERR_SD_STATE && !is_drop_rc(rc) &&
             rc != VDOG_ERR_SEG_NO_HEADROOM &&
             rc != VDOG_ERR_SEG_STATE)) {
            if (r->probes.on_fault != NULL) {
                (void)r->probes.on_fault(r->probes.on_fault_ctx, rc);
            }
        }
        (void)vdog_capture_release(cap, &frame);
        if (cut != 0u) {
            int qualified = 1;
            if (r->probes.sd_is_qualified != NULL) {
                qualified = r->probes.sd_is_qualified(
                    r->probes.sd_qualified_ctx);
            }
            if (qualified && r->probes.drain != NULL) {
                uint64_t drops = 0u;
                vdog_capture_metrics_t m;
                if (vdog_capture_metrics(cap, &m) == VDOG_OK &&
                    m.frames_dropped >= r->last_drain_drops_base) {
                    drops = m.frames_dropped - r->last_drain_drops_base;
                }
                r->tel.pump_drain_calls += 1u;
                if (r->probes.drain(r->probes.drain_ctx, drops, 2u,
                                    1u) == VDOG_OK &&
                    vdog_capture_metrics(cap, &m) == VDOG_OK) {
                    r->last_drain_drops_base = m.frames_dropped;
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
                             rec->write_failed + rec->dropped_on_shutdown +
                             rec->in_flight) {
        return VDOG_ERR_INVALID_ARG;
    }
    (void)seg;
    return VDOG_OK;
}
