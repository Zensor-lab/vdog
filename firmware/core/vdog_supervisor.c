/*
 * vdog_supervisor implementation. Pure sequencer over
 * injected hooks; no hardware, no allocation, no
 * file-scope mutable state. Boot order is plan Sec. 4.2.
 */
#include "vdog_supervisor.h"

#include <string.h>

#include "vdog_catalog.h" /* VDOG_ERR_CAT_SCAN_INCOMPLETE */
#include "vdog_pruner.h"  /* VDOG_ERR_PRUNER_NO_EVICTABLE, _BUDGET, _STATE */
#include "vdog_salvage.h" /* VDOG_ERR_SALVAGE_BUDGET */

#define SUP_STEP_DONE 12u

static int sup_valid(const vdog_supervisor_t *s)
{
    return s != NULL && s->magic == VDOG_SUP_MAGIC;
}

static int sup_now(const vdog_supervisor_t *s, uint64_t *out)
{
    return s->hooks.now_us(s->hooks.now_ctx, out);
}

static void sup_latch(vdog_supervisor_t *s, uint8_t state,
                      vdog_sup_fault_code_t fault, int err)
{
    s->state = state;
    s->fault_code = (uint8_t)fault;
    s->err_code = err;
    s->have_deadline = 0;
    s->metrics.faults_latched += 1u;
}

static void sup_park(vdog_supervisor_t *s, uint64_t now)
{
    s->have_deadline = 1;
    s->next_retry_us = now + s->cfg.retry_backoff_us;
}

/* Park from post-hook time (R1-01): a hook that consumed wall
 * time (e.g. a 4 s salvage pass) must not leave next_retry_us
 * in the past, or the next caller (the Writer pump's sup_tick)
 * would grant again in the same Writer iteration with no TWDT
 * feed between passes. On a clock failure the pre-hook time is
 * kept; the caller still returns to the Writer loop, which
 * feeds the TWDT before any resume attempt. */
static void sup_park_fresh(vdog_supervisor_t *s, uint64_t *now)
{
    (void)sup_now(s, now);
    sup_park(s, *now);
}

/* Increment the 32-hex boot_id as a big-endian hex
 * integer. Same-boot card reinitialization re-runs
 * segment_init, and the frozen writer restarts its
 * clip sequence at clip_seq_start, so reusing the
 * boot_id would reissue suffix 00000000 and collide
 * with the previous mount's clip. Rotating the id by
 * one makes every reinitialization's clip IDs
 * distinct from every earlier mount's. */
/* Returns 1 on a successful increment, 0 when every
 * nibble is 'f' (exhaustion). The all-'f' case is
 * detected before any nibble is written, so the
 * boot_id is never wrapped to zero or left
 * non-advancing. True lowercase hex: '0'..'8' step
 * by one, '9' carries to 'a', 'a'..'e' step by one,
 * 'f' becomes '0' and carries to the next nibble. */
static int sup_rotate_boot_id(vdog_supervisor_t *s)
{
    int32_t i;
    int all_f = 1;

    for (i = 0; i < 32; ++i) {
        if (s->boot_id[i] != 'f') {
            all_f = 0;
            break;
        }
    }
    if (all_f) {
        return 0;
    }
    for (i = 31; i >= 0; --i) {
        char c = s->boot_id[i];
        if (c >= '0' && c <= '8') {
            s->boot_id[i] = (char)(c + 1);
            return 1;
        }
        if (c == '9') {
            s->boot_id[i] = 'a';
            return 1;
        }
        if (c >= 'a' && c <= 'e') {
            s->boot_id[i] = (char)(c + 1);
            return 1;
        }
        s->boot_id[i] = '0'; /* 'f' carries */
    }
    return 0;
}

/* Close only if a writer is owned; ownership clears
 * only on success, so a later shutdown can retry. */
static int sup_writer_close(vdog_supervisor_t *s,
                            vdog_seg_close_reason_t reason)
{
    int rc;

    if (!s->writer_active) {
        return VDOG_OK;
    }
    rc = s->hooks.segment_close(s->hooks.close_ctx, reason);
    if (rc == VDOG_OK) {
        s->writer_active = 0;
    }
    return rc;
}

static int sup_writer_abort(vdog_supervisor_t *s)
{
    int rc;

    if (!s->writer_active) {
        return VDOG_OK;
    }
    rc = s->hooks.segment_abort(s->hooks.abort_ctx);
    if (rc == VDOG_OK) {
        s->writer_active = 0;
    }
    return rc;
}

/* Drain a mounted, initialized final queue whether or
 * not a segment is open. SEG_STATE means empty. */
static int sup_publish_drain(vdog_supervisor_t *s)
{
    uint32_t i;

    for (i = 0u; i < VDOG_SEG_FINAL_Q_DEPTH; ++i) {
        int rc = s->hooks.publish_drain(s->hooks.drain_ctx);
        if (rc == VDOG_ERR_SEG_STATE) {
            return VDOG_OK;
        }
        if (rc != VDOG_OK) {
            sup_latch(s, SUP_STORAGE_FAULT, VDOG_SUP_FAULT_SD_IO, rc);
            return rc;
        }
    }
    return VDOG_OK;
}

/* Cadence-gated sampling. The cadence anchor moves on
 * every attempt, success or failure. Returns OK unless
 * a low-power verdict starts a shutdown. */
static int sup_maybe_sample_power(vdog_supervisor_t *s, uint64_t now)
{
    vdog_power_sample_t sample;
    vdog_power_status_t status;

    if (s->has_last_power &&
        now - s->last_power_us < s->cfg.cam_recovery_period_us) {
        return VDOG_OK;
    }
    s->last_power_us = now;
    s->has_last_power = 1;
    if (s->hooks.power_sample(s->hooks.power_ctx, &sample) != VDOG_OK) {
        return VDOG_OK;
    }
    if (vdog_power_to_status(&sample, &status) != VDOG_OK) {
        return VDOG_OK;
    }
    s->cached_power = sample;
    s->cached_power_status = status;
    s->have_power = 1;
    if (vdog_power_is_low_power(&sample, s->cfg.low_power_mv) == 1) {
        s->metrics.low_power_events += 1u;
        return vdog_sup_request_shutdown(s, 1);
    }
    return VDOG_OK;
}

static int sup_all_zero16(const uint8_t bytes[16])
{
    uint32_t i;
    for (i = 0u; i < 16u; ++i) {
        if (bytes[i] != 0u) {
            return 0;
        }
    }
    return 1;
}

static void sup_hex16(const uint8_t bytes[16], char out[33])
{
    static const char hex[] = "0123456789abcdef";
    uint32_t i;
    for (i = 0u; i < 16u; ++i) {
        out[2u * i] = hex[(bytes[i] >> 4) & 0xFu];
        out[2u * i + 1u] = hex[bytes[i] & 0xFu];
    }
    out[32] = '\0';
}

/* Run steps from next_step until recording, a park, or
 * a latch. Returns VDOG_OK only in SUP_RECORDING. */
static int sup_run(vdog_supervisor_t *s)
{
    uint64_t now = 0;

    for (;;) {
        if (s->next_step > SUP_STEP_DONE) {
            return VDOG_OK;
        }
        if (sup_now(s, &now) != VDOG_OK) {
            return VDOG_ERR_SUP_STATE;
        }
        switch (s->next_step) {
        case 1: {
            uint8_t bytes[16];
            int rc = s->hooks.entropy(s->hooks.entropy_ctx, bytes);
            if (rc == VDOG_OK && !sup_all_zero16(bytes)) {
                sup_hex16(bytes, s->boot_id);
                s->next_step = 2u;
                s->step_attempts = 0;
                break;
            }
            if (s->step_attempts + 1u < VDOG_SUP_BOOT_ID_ATTEMPTS) {
                s->step_attempts += 1u;
                s->metrics.init_retries += 1u;
                sup_park_fresh(s, &now);
                return VDOG_ERR_SUP_INIT;
            }
            sup_latch(s, SUP_FAULT, VDOG_SUP_FAULT_BOOT_INIT,
                      VDOG_ERR_SUP_BOOT_ID);
            return VDOG_ERR_SUP_BOOT_ID;
        }
        case 2: {
            uint64_t rev = 0;
            int rc = s->hooks.settings_load(s->hooks.settings_ctx, &rev);
            if (rc != VDOG_OK) {
                sup_latch(s, SUP_FAULT, VDOG_SUP_FAULT_BOOT_INIT, rc);
                return rc;
            }
            s->settings_revision = rev;
            s->has_settings_revision = 1;
            s->next_step = 3u;
            s->step_attempts = 0;
            break;
        }
        case 3: {
            int rc = s->hooks.clock_init(s->hooks.clock_ctx);
            if (rc != VDOG_OK) {
                sup_latch(s, SUP_FAULT, VDOG_SUP_FAULT_BOOT_INIT, rc);
                return rc;
            }
            s->next_step = 4u;
            s->step_attempts = 0;
            break;
        }
        case 4: {
            int rc;
            /* Storage re-init begins: no current-mount
             * segment readiness survives it. */
            s->segment_ready = 0;
            rc = s->hooks.sd_mount(s->hooks.sd_ctx);
            if (rc == VDOG_OK) {
                s->mounted = 1;
                s->next_step = 5u;
                s->step_attempts = 0;
                s->settle_needs_salvage = 0u;
                s->settle_resalvage_done = 0u;
                s->salvage_ran = 0u;
                break;
            }
            if (rc == VDOG_ERR_SD_UNSUPPORTED) {
                sup_latch(s, SUP_STORAGE_FAULT,
                          VDOG_SUP_FAULT_UNSUPPORTED_FS, rc);
                return rc;
            }
            if (s->step_attempts + 1u < s->cfg.max_step_retries) {
                s->step_attempts += 1u;
                s->metrics.init_retries += 1u;
                sup_park_fresh(s, &now);
                return VDOG_ERR_SUP_INIT;
            }
            sup_latch(s, SUP_STORAGE_FAULT,
                      (rc == VDOG_ERR_SD_NO_CARD)
                          ? VDOG_SUP_FAULT_NO_CARD
                          : VDOG_SUP_FAULT_SD_IO,
                      rc);
            return rc;
        }
        case 5: {
            int rc = s->hooks.catalog_init(s->hooks.catalog_ctx);
            if (rc == VDOG_ERR_CAT_SCAN_INCOMPLETE) {
                /* Deferred seed (A-02): the bounded active.json scan
                 * ran out before proving a reservation cursor, but the
                 * catalog binding stands (have_order == 0). That is a
                 * deferral, not a card fault: pruner_init is card-free
                 * and the settle is metadata-only, so continue through
                 * them into Step 8, where salvage's broader scan owns
                 * the reseed. Genuine catalog errors still latch. */
                s->next_step = 6u;
                s->step_attempts = 0;
                break;
            }
            if (rc != VDOG_OK) {
                sup_latch(s, SUP_STORAGE_FAULT, VDOG_SUP_FAULT_SD_IO, rc);
                return rc;
            }
            s->next_step = 6u;
            s->step_attempts = 0;
            break;
        }
        case 6: {
            int rc = s->hooks.pruner_init(s->hooks.pruner_ctx);
            if (rc != VDOG_OK) {
                sup_latch(s, SUP_STORAGE_FAULT, VDOG_SUP_FAULT_SD_IO, rc);
                return rc;
            }
            s->next_step = 7u;
            s->step_attempts = 0;
            break;
        }
        case 7: {
            int rc = s->hooks.compact_settle(s->hooks.settle_ctx);
            if (rc == VDOG_OK) {
                /* Salvage already ran for this mount (A-03
                 * re-evaluation): do not re-run Step 8. */
                s->next_step = s->salvage_ran ? 9u : 8u;
                s->step_attempts = 0;
                break;
            }
            if (rc == VDOG_ERR_PRUNER_BUDGET) {
                /* A-05: a licensed cold verification parks on its
                 * normal per-call grant and resumes from its cursor
                 * on the next call. Park (watchdog pacing) and
                 * re-enter, bounded by settle_max_grants so a
                 * genuine stall still latches. */
                s->step_attempts += 1u;
                s->metrics.init_retries += 1u;
                if (s->step_attempts >= s->cfg.settle_max_grants) {
                    sup_latch(s, SUP_STORAGE_FAULT,
                              VDOG_SUP_FAULT_SD_IO, rc);
                    return rc;
                }
                sup_park_fresh(s, &now);
                return VDOG_ERR_SUP_INIT;
            }
            if (rc == VDOG_ERR_PRUNER_STATE && !s->settle_resalvage_done) {
                /* A-03: unlicensed compaction residue (e.g. a
                 * catalog.jsonl.old with no sealing intent). The
                 * settle's ownership refusal stands - nothing was
                 * settled or deleted - but the state requires
                 * salvage, which owns .old recovery. Route to
                 * Step 8 once; Step 8 success re-runs this settle
                 * cleanly before recording. A refusal after that
                 * resalvage latches as a storage fault. */
                s->settle_needs_salvage = 1u;
                s->settle_resalvage_done = 1u;
                s->next_step = 8u;
                s->step_attempts = 0;
                s->salvage_passes = 0;
                break;
            }
            sup_latch(s, SUP_STORAGE_FAULT, VDOG_SUP_FAULT_SD_IO, rc);
            return rc;
        }
        case 8: {
            int rc;
            s->state = SUP_RECOVERING;
            /* B-02: exactly ONE bounded salvage pass per sup_run.
             * A BUDGET park returns to the caller (the Writer loop
             * feeds the task watchdog between passes) instead of
             * looping synchronously until the 5 s TWDT interval
             * expires on healthy progress. */
            rc = s->hooks.salvage_boot(s->hooks.salvage_ctx);
            if (rc == VDOG_OK) {
                s->salvage_ran = 1u;
                if (s->settle_needs_salvage) {
                    /* Re-evaluate the compaction residue cleanly
                     * (A-03) before any recording step. */
                    s->settle_needs_salvage = 0u;
                    s->next_step = 7u;
                } else {
                    s->next_step = 9u;
                }
                s->step_attempts = 0;
                break;
            }
            if (rc == VDOG_ERR_SALVAGE_BUDGET) {
                s->salvage_passes += 1u;
                s->metrics.salvage_passes += 1u;
                if (s->salvage_passes >= s->cfg.salvage_max_passes) {
                    sup_latch(s, SUP_STORAGE_FAULT,
                              VDOG_SUP_FAULT_RECOVERY_REQUIRED, rc);
                    return rc;
                }
                sup_park_fresh(s, &now);
                return VDOG_ERR_SUP_INIT;
            }
            sup_latch(s, SUP_STORAGE_FAULT,
                      VDOG_SUP_FAULT_RECOVERY_REQUIRED, rc);
            return rc;
        }
        case 9: {
            int rc = s->hooks.cam_init(s->hooks.cam_ctx);
            if (rc == VDOG_OK) {
                s->next_step = 10u;
                s->step_attempts = 0;
                break;
            }
            if (s->step_attempts + 1u < s->cfg.cam_max_retries) {
                s->step_attempts += 1u;
                s->metrics.init_retries += 1u;
                sup_park_fresh(s, &now);
                return VDOG_ERR_SUP_INIT;
            }
            s->cam_recovery_next_us = now + s->cfg.cam_recovery_period_us;
            sup_latch(s, SUP_CAM_FAULT, VDOG_SUP_FAULT_CAM_INIT, rc);
            return rc;
        }
        case 10: {
            int rc;
            int rotate;

            rotate = s->segment_ever_inited;
            s->segment_ever_inited = 1;
            s->segment_ready = 0;
            if (rotate && !sup_rotate_boot_id(s)) {
                /* All-'f' exhaustion: refuse before
                 * segment_init, latch BOOT_INIT with
                 * the existing sequence-exhausted code,
                 * boot_id left unchanged. */
                sup_latch(s, SUP_FAULT, VDOG_SUP_FAULT_BOOT_INIT,
                          VDOG_ERR_SEG_SEQ_EXHAUSTED);
                return VDOG_ERR_SEG_SEQ_EXHAUSTED;
            }
            rc = s->hooks.segment_init(s->hooks.segment_ctx,
                                       s->boot_id);
            if (rc != VDOG_OK) {
                s->segment_ready = 0;
                sup_latch(s, SUP_FAULT, VDOG_SUP_FAULT_BOOT_INIT,
                          VDOG_ERR_SUP_CONFIG);
                return VDOG_ERR_SUP_CONFIG;
            }
            s->segment_ready = 1;
            s->next_step = 11u;
            break;
        }
        case 11: {
            int rc;

            if (!s->mounted || !s->segment_ready) {
                sup_latch(s, SUP_FAULT, VDOG_SUP_FAULT_BOOT_INIT,
                          VDOG_ERR_SUP_STATE);
                return VDOG_ERR_SUP_STATE;
            }
            rc = s->hooks.segment_begin(s->hooks.begin_ctx);
            if (rc == VDOG_OK) {
                s->state = SUP_RECORDING;
                s->recording = 1;
                s->writer_active = 1;
                s->fault_code = (uint8_t)VDOG_SUP_FAULT_NONE;
                s->err_code = 0;
                s->next_step = SUP_STEP_DONE;
                return VDOG_OK;
            }
            if (rc == VDOG_ERR_SEG_NO_HEADROOM) {
                s->state = SUP_STORAGE_FULL;
                s->fault_code = (uint8_t)VDOG_SUP_FAULT_NO_EVICTABLE;
                s->err_code = rc;
                /* Post-hook deadline, as in sup_park_fresh. */
                (void)sup_now(s, &now);
                s->next_retry_us = now + s->cfg.retry_backoff_us;
                return rc;
            }
            sup_latch(s, SUP_STORAGE_FAULT, VDOG_SUP_FAULT_SD_IO, rc);
            return rc;
        }
        default:
            return VDOG_ERR_SUP_STATE;
        }
    }
}

int vdog_supervisor_init(vdog_supervisor_t *s,
                         const vdog_sup_hooks_t *hooks,
                         const vdog_sup_cfg_t *cfg)
{
    vdog_sup_cfg_t c;

    if (s == NULL || hooks == NULL || cfg == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (cfg->max_step_retries == 0u || cfg->cam_max_retries == 0u ||
        cfg->retry_backoff_us > VDOG_SUP_RETRY_BACKOFF_MAX_US ||
        cfg->cam_recovery_period_us > VDOG_SUP_CAM_RECOVERY_MAX_US) {
        return VDOG_ERR_SUP_CONFIG;
    }
    if (hooks->now_us == NULL || hooks->entropy == NULL ||
        hooks->settings_load == NULL || hooks->clock_init == NULL ||
        hooks->sd_mount == NULL || hooks->catalog_init == NULL ||
        hooks->pruner_init == NULL || hooks->compact_settle == NULL ||
        hooks->salvage_boot == NULL || hooks->cam_init == NULL ||
        hooks->segment_init == NULL || hooks->segment_begin == NULL ||
        hooks->segment_close == NULL || hooks->segment_abort == NULL ||
        hooks->pruner_card_removed == NULL ||
        hooks->publish_drain == NULL || hooks->query_storage == NULL ||
        hooks->query_recording == NULL ||
        hooks->query_clock_known == NULL ||
        hooks->power_sample == NULL || hooks->radio_set_enabled == NULL ||
        hooks->radio_activity == NULL ||
        hooks->radio_idle_expired == NULL || hooks->ind_update == NULL) {
        return VDOG_ERR_SUP_CONFIG;
    }
    memset(s, 0, sizeof(*s));
    memset(&c, 0, sizeof(c));
    c = *cfg;
    if (c.retry_backoff_us == 0u) {
        c.retry_backoff_us = 250000ull;
    }
    if (c.cam_recovery_period_us == 0u) {
        c.cam_recovery_period_us = 1000000ull;
    }
    if (c.salvage_max_passes == 0u) {
        c.salvage_max_passes = 16u;
    }
    if (c.settle_max_grants == 0u) {
        c.settle_max_grants = 64u;
    }
    s->magic = VDOG_SUP_MAGIC;
    s->state = SUP_BOOTING;
    s->fault_code = (uint8_t)VDOG_SUP_FAULT_NONE;
    s->next_step = 1u;
    s->cfg = c;
    s->hooks = *hooks;
    return VDOG_OK;
}

int vdog_sup_boot(vdog_supervisor_t *s)
{
    uint64_t now = 0;

    /* Step 8 leaves SUP_RECOVERING while parked between salvage
     * passes (B-02); resuming a parked boot accepts both states. */
    if (!sup_valid(s) ||
        (s->state != SUP_BOOTING && s->state != SUP_RECOVERING)) {
        return VDOG_ERR_SUP_STATE;
    }
    if (s->have_deadline) {
        if (sup_now(s, &now) != VDOG_OK) {
            return VDOG_ERR_SUP_STATE;
        }
        if (now < s->next_retry_us) {
            return VDOG_OK;
        }
        s->have_deadline = 0;
        s->metrics.steps_resumed += 1u;
    }
    s->metrics.boot_attempts += 1u;
    return sup_run(s);
}

int vdog_sup_tick(vdog_supervisor_t *s)
{
    uint64_t now = 0;
    int rc;

    if (!sup_valid(s)) {
        return VDOG_ERR_SUP_STATE;
    }
    if (s->state == SUP_SHUTTING_DOWN) {
        return VDOG_OK;
    }
    if (sup_now(s, &now) != VDOG_OK) {
        return VDOG_ERR_SUP_STATE;
    }
    rc = sup_maybe_sample_power(s, now);
    if (rc != VDOG_OK || s->state == SUP_SHUTTING_DOWN) {
        return rc;
    }
    if (s->state == SUP_RECORDING) {
        return VDOG_OK;
    }
    if (s->state == SUP_STORAGE_FULL) {
        if (!s->mounted || !s->segment_ready) {
            return VDOG_OK;
        }
        if (now < s->next_retry_us) {
            return VDOG_OK;
        }
        rc = s->hooks.segment_begin(s->hooks.begin_ctx);
        if (rc == VDOG_OK) {
            s->state = SUP_RECORDING;
            s->recording = 1;
            s->writer_active = 1;
            s->fault_code = (uint8_t)VDOG_SUP_FAULT_NONE;
            s->err_code = 0;
            s->next_step = SUP_STEP_DONE;
            return VDOG_OK;
        }
        if (rc == VDOG_ERR_SEG_NO_HEADROOM ||
            rc == VDOG_ERR_PRUNER_NO_EVICTABLE) {
            s->fault_code = (uint8_t)VDOG_SUP_FAULT_NO_EVICTABLE;
            s->err_code = rc;
            s->next_retry_us = now + s->cfg.retry_backoff_us;
            return VDOG_OK;
        }
        sup_latch(s, SUP_STORAGE_FAULT, VDOG_SUP_FAULT_SD_IO, rc);
        return rc;
    }
    if (s->state == SUP_CAM_FAULT) {
        /* Camera recovery may call segment_begin only
         * after storage recovery has completed: with no
         * card mounted, stay latched and run no hooks. */
        if (!s->mounted) {
            return VDOG_OK;
        }
        if (sup_now(s, &now) != VDOG_OK) {
            return VDOG_ERR_SUP_STATE;
        }
        if (now < s->cam_recovery_next_us) {
            return VDOG_OK;
        }
        s->metrics.cam_recovery_attempts += 1u;
        rc = s->hooks.cam_init(s->hooks.cam_ctx);
        if (rc != VDOG_OK) {
            s->cam_recovery_next_us =
                now + s->cfg.cam_recovery_period_us;
            return VDOG_OK;
        }
        if (s->writer_active) {
            return VDOG_OK;
        }
        /* Only a ready current mount may resume at
         * segment_begin. Without segment_ready, Step 10
         * must re-run first; Step 11 re-checks both
         * mounted and segment_ready before any begin. */
        s->next_step = s->segment_ready ? 11u : 10u;
        s->step_attempts = 0;
        return sup_run(s);
    }
    if (s->have_deadline) {
        if (sup_now(s, &now) != VDOG_OK) {
            return VDOG_ERR_SUP_STATE;
        }
        if (now < s->next_retry_us) {
            return VDOG_OK;
        }
        s->have_deadline = 0;
        s->metrics.steps_resumed += 1u;
        return sup_run(s);
    }
    return VDOG_OK;
}

int vdog_sup_request_shutdown(vdog_supervisor_t *s, int low_power)
{
    int rc;

    if (!sup_valid(s)) {
        return VDOG_ERR_SUP_STATE;
    }
    if (s->state == SUP_SHUTTING_DOWN) {
        return VDOG_OK;
    }
    s->state = SUP_SHUTTING_DOWN;
    /* Leave recording now; writer ownership is tracked
     * separately in writer_active until close completes. */
    s->recording = 0;
    s->metrics.shutdown_requests += 1u;
    s->fault_code = (uint8_t)(low_power ? VDOG_SUP_FAULT_LOW_POWER
                                        : VDOG_SUP_FAULT_NONE);
    if (s->writer_active) {
        rc = sup_writer_close(s, VDOG_SEG_CLOSE_SHUTDOWN);
        if (rc != VDOG_OK) {
            sup_latch(s, SUP_STORAGE_FAULT, VDOG_SUP_FAULT_SD_IO, rc);
            return rc;
        }
    }
    if (s->mounted && s->segment_ready) {
        rc = sup_publish_drain(s);
        if (rc != VDOG_OK) {
            return rc;
        }
    }
    /* Radio off and indication off: best effort, no rail act. */
    (void)s->hooks.radio_set_enabled(s->hooks.radio_ctx, 0);
    if (s->hooks.ind_update != NULL) {
        vdog_sup_snapshot_t snap;
        if (vdog_sup_snapshot(s, &snap) == VDOG_OK) {
            (void)s->hooks.ind_update(s->hooks.ind_ctx, &snap);
        }
    }
    return VDOG_OK;
}

int vdog_sup_request_fault(vdog_supervisor_t *s,
                           vdog_sup_fault_code_t fault_code)
{
    if (!sup_valid(s)) {
        return VDOG_ERR_SUP_STATE;
    }
    if (s->state == SUP_SHUTTING_DOWN) {
        /* Completed shutdown is terminal and absorbing:
         * late faults run no hooks and change no state. */
        return VDOG_ERR_SUP_STATE;
    }
    int rc = VDOG_OK;

    if (fault_code == VDOG_SUP_FAULT_NONE ||
        fault_code > VDOG_SUP_FAULT_RECOVERY_REQUIRED) {
        return VDOG_ERR_SUP_CONFIG;
    }
    /* SUP_STORAGE_FAULT is preserved until storage
     * re-entry (on_card_inserted) succeeds or shutdown
     * occurs: a follow-up fault must not replace it
     * while a stale mounted/segment_ready pair could
     * drive segment_begin without mount/salvage. */
    if (s->state == SUP_STORAGE_FAULT) {
        return VDOG_ERR_SUP_STATE;
    }
    /* A camera fault is recoverable only over a mounted,
     * segment-ready writer. In NO_CARD or any other
     * unmounted / pre-Step-10 state, refuse it instead
     * of latching SUP_CAM_FAULT, which tick would then
     * drive into segment_begin while mounted == 0. */
    if (fault_code == VDOG_SUP_FAULT_CAM_INIT &&
        (!s->mounted || !s->segment_ready)) {
        return VDOG_ERR_SUP_STATE;
    }
    /* NO_EVICTABLE needs an initialized writer to close
     * and a ready mount to retry segment_begin on. A
     * pre-Step-10 (segment_ready == 0) report is refused
     * with no hooks and no latch. */
    if (fault_code == VDOG_SUP_FAULT_NO_EVICTABLE &&
        (!s->mounted || !s->segment_ready)) {
        return VDOG_ERR_SUP_STATE;
    }
    s->recording = 0;
    switch (fault_code) {
    case VDOG_SUP_FAULT_NO_EVICTABLE:
    case VDOG_SUP_FAULT_CAM_INIT:
        rc = sup_writer_close(s, VDOG_SEG_CLOSE_STORAGE_FAULT);
        break;
    case VDOG_SUP_FAULT_NO_CARD:
    case VDOG_SUP_FAULT_UNSUPPORTED_FS:
    case VDOG_SUP_FAULT_SD_IO:
    case VDOG_SUP_FAULT_RECOVERY_REQUIRED:
        rc = sup_writer_abort(s);
        break;
    default:
        rc = sup_writer_abort(s);
        break;
    }
    if (rc != VDOG_OK) {
        sup_latch(s, SUP_STORAGE_FAULT, VDOG_SUP_FAULT_SD_IO, rc);
        return rc;
    }
    if (fault_code == VDOG_SUP_FAULT_NO_EVICTABLE) {
        sup_latch(s, SUP_STORAGE_FULL, fault_code, VDOG_ERR_SUP_INIT);
    } else if (fault_code == VDOG_SUP_FAULT_CAM_INIT) {
        s->cam_recovery_next_us = 0;
        sup_latch(s, SUP_CAM_FAULT, fault_code, VDOG_ERR_SUP_INIT);
    } else if (fault_code == VDOG_SUP_FAULT_NO_CARD ||
               fault_code == VDOG_SUP_FAULT_UNSUPPORTED_FS ||
               fault_code == VDOG_SUP_FAULT_SD_IO ||
               fault_code == VDOG_SUP_FAULT_RECOVERY_REQUIRED) {
        sup_latch(s, SUP_STORAGE_FAULT, fault_code, VDOG_ERR_SUP_INIT);
        if (fault_code == VDOG_SUP_FAULT_NO_CARD) {
            s->mounted = 0;
            s->segment_ready = 0;
        }
    } else {
        sup_latch(s, SUP_FAULT, fault_code, VDOG_ERR_SUP_INIT);
    }
    return VDOG_OK;
}

int vdog_sup_on_card_removed(vdog_supervisor_t *s)
{
    uint8_t was_mounted = s != NULL ? s->mounted : 0;

    if (!sup_valid(s)) {
        return VDOG_ERR_SUP_STATE;
    }
    /* Completed shutdown is terminal and absorbing: late
     * card events run no hooks and change no state. */
    if (s->state == SUP_SHUTTING_DOWN) {
        return VDOG_OK;
    }
    /* Early removal: Steps 1-3 have not completed, so
     * Step 4 is unreachable and no hook may run. */
    if (s->next_step < 4u) {
        return VDOG_ERR_SUP_STATE;
    }
    if (!s->mounted && !s->writer_active &&
        s->state == SUP_STORAGE_FAULT &&
        s->fault_code == (uint8_t)VDOG_SUP_FAULT_NO_CARD) {
        return VDOG_OK;
    }
    (void)sup_writer_abort(s);
    if (was_mounted) {
        (void)s->hooks.pruner_card_removed(s->hooks.card_removed_ctx);
    }
    s->recording = 0;
    s->mounted = 0;
    s->segment_ready = 0;
    s->next_step = 4u;
    s->step_attempts = 0;
    s->salvage_passes = 0;
    s->settle_needs_salvage = 0u;
    s->settle_resalvage_done = 0u;
    s->salvage_ran = 0u;
    s->metrics.card_removals += 1u;
    s->state = SUP_STORAGE_FAULT;
    s->fault_code = (uint8_t)VDOG_SUP_FAULT_NO_CARD;
    s->err_code = VDOG_ERR_SD_NO_CARD;
    s->have_deadline = 0;
    return VDOG_OK;
}

int vdog_sup_on_card_inserted(vdog_supervisor_t *s)
{
    uint64_t now = 0;

    if (!sup_valid(s)) {
        return VDOG_ERR_SUP_STATE;
    }
    /* Completed shutdown is terminal and absorbing. */
    if (s->state == SUP_SHUTTING_DOWN) {
        return VDOG_ERR_SUP_STATE;
    }
    if (s->state != SUP_STORAGE_FAULT &&
        s->state != SUP_STORAGE_FULL) {
        return VDOG_ERR_SUP_STATE;
    }
    /* Steps 1-3 must already be complete: boot_id and
     * a loaded settings revision must exist. */
    if (s->next_step < 4u || !s->has_settings_revision ||
        s->boot_id[0] == '\0') {
        return VDOG_ERR_SUP_STATE;
    }
    if (s->have_deadline) {
        if (sup_now(s, &now) != VDOG_OK) {
            return VDOG_ERR_SUP_STATE;
        }
        if (now < s->next_retry_us) {
            return VDOG_OK;
        }
    }
    /* Never enter storage init while a writer is still
     * owned. Abort it first; if ownership is not released
     * the reinsertion is refused with no init calls. */
    if (s->writer_active) {
        if (sup_writer_abort(s) != VDOG_OK || s->writer_active) {
            return VDOG_ERR_SUP_STATE;
        }
    }
    /* Re-entry begins: invalidate the old mount until
     * Step 4 remounts and Step 10 re-initializes. */
    s->mounted = 0;
    s->segment_ready = 0;
    s->next_step = 4u;
    s->step_attempts = 0;
    s->salvage_passes = 0;
    s->settle_needs_salvage = 0u;
    s->settle_resalvage_done = 0u;
    s->salvage_ran = 0u;
    s->state = SUP_BOOTING;
    s->fault_code = (uint8_t)VDOG_SUP_FAULT_NONE;
    s->err_code = 0;
    s->have_deadline = 0;
    return sup_run(s);
}

int vdog_sup_radio_set_enabled(vdog_supervisor_t *s, int enabled)
{
    int rc;

    if (!sup_valid(s) || s->state == SUP_SHUTTING_DOWN) {
        return VDOG_ERR_SUP_STATE;
    }
    rc = s->hooks.radio_set_enabled(s->hooks.radio_ctx, enabled ? 1 : 0);
    if (rc != VDOG_OK) {
        return VDOG_ERR_SUP_RADIO;
    }
    s->metrics.radio_transitions += 1u;
    return VDOG_OK;
}

int vdog_sup_radio_activity(vdog_supervisor_t *s, uint64_t now_us)
{
    if (!sup_valid(s) || s->state == SUP_SHUTTING_DOWN) {
        return VDOG_ERR_SUP_STATE;
    }
    return s->hooks.radio_activity(s->hooks.radio_act_ctx, now_us);
}

int vdog_sup_radio_idle_expired(vdog_supervisor_t *s)
{
    uint64_t now = 0;

    if (!sup_valid(s) || s->state == SUP_SHUTTING_DOWN) {
        return VDOG_ERR_SUP_STATE;
    }
    if (sup_now(s, &now) != VDOG_OK) {
        return VDOG_ERR_SUP_STATE;
    }
    return s->hooks.radio_idle_expired(s->hooks.radio_idle_ctx, now);
}

int vdog_sup_snapshot(const vdog_supervisor_t *s,
                      vdog_sup_snapshot_t *out)
{
    uint64_t now = 0;

    if (s == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (s->magic != VDOG_SUP_MAGIC) {
        return VDOG_ERR_SUP_STATE;
    }
    if (sup_now(s, &now) != VDOG_OK) {
        return VDOG_ERR_SUP_STATE;
    }
    memset(out, 0, sizeof(*out));
    out->state = s->state;
    out->fault_code = s->fault_code;
    memcpy(out->boot_id, s->boot_id, sizeof(out->boot_id));
    out->uptime_ms = now / 1000ull;
    out->has_settings_revision = s->has_settings_revision;
    out->settings_revision = s->settings_revision;
    out->network_mode = VDOG_NET_OFF;
    if (s->mounted) {
        if (s->hooks.query_storage(s->hooks.storage_ctx,
                                   &out->storage) == VDOG_OK) {
            out->has_storage = 1;
        }
    }
    if (s->have_power) {
        out->power = s->cached_power_status;
    }
    if (s->recording) {
        uint32_t persisted = 0;
        uint32_t frames = 0;
        uint64_t dropped = 0;
        if (s->hooks.query_recording(s->hooks.rec_ctx, out->clip_id,
                                     &frames, &dropped,
                                     &persisted) == VDOG_OK) {
            out->has_clip_id = 1;
            out->frames = frames;
            out->dropped_frames = dropped;
            out->persisted = persisted;
        }
    }
    if (s->hooks.query_clock_known(s->hooks.clock_q_ctx,
                                   &out->clock_known) != VDOG_OK) {
        out->clock_known = 0;
    }
    return VDOG_OK;
}

int vdog_sup_metrics(const vdog_supervisor_t *s,
                     vdog_sup_metrics_t *out)
{
    if (s == NULL || out == NULL || s->magic != VDOG_SUP_MAGIC) {
        return VDOG_ERR_SUP_STATE;
    }
    *out = s->metrics;
    return VDOG_OK;
}

int vdog_sup_error(const vdog_supervisor_t *s, int *code_out)
{
    if (s == NULL || code_out == NULL || s->magic != VDOG_SUP_MAGIC) {
        return VDOG_ERR_SUP_STATE;
    }
    *code_out = s->err_code;
    return VDOG_OK;
}
