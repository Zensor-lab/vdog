#ifndef ESP_PLATFORM

#include "fake_supervisor_hooks.h"

#include <string.h>

#define FAKE_STEP_ENTROPY 1
#define FAKE_STEP_SETTINGS 2
#define FAKE_STEP_CLOCK 3
#define FAKE_STEP_SD 4
#define FAKE_STEP_CATALOG 5
#define FAKE_STEP_PRUNER 6
#define FAKE_STEP_SETTLE 7
#define FAKE_STEP_SALVAGE 8
#define FAKE_STEP_CAM 9
#define FAKE_STEP_SEG_INIT 10
#define FAKE_STEP_SEG_BEGIN 11
#define FAKE_STEP_SEG_CLOSE 12
#define FAKE_STEP_DRAIN 13
#define FAKE_STEP_POWER 14

static void fake_log(fake_sup_t *f, int step)
{
    if (f->log_len < FAKE_SUP_MAX_CALLS) {
        f->log[f->log_len++] = step;
    }
}

static int fake_next(int *script, uint32_t *calls, int def)
{
    uint32_t i = *calls;
    *calls += 1u;
    return i < FAKE_SUP_MAX_SCRIPT ? script[i] : def;
}

static int fake_now(void *ctx, uint64_t *out)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    if (f->now_rc != 0) {
        return f->now_rc;
    }
    *out = f->now_us;
    return VDOG_OK;
}

static int fake_entropy(void *ctx, uint8_t out[16])
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    int rc;
    fake_log(f, FAKE_STEP_ENTROPY);
    rc = fake_next(f->entropy_rc, &f->entropy_calls, VDOG_OK);
    if (rc != VDOG_OK) {
        return rc;
    }
    memcpy(out, f->entropy_bytes, 16);
    return VDOG_OK;
}

static int fake_settings(void *ctx, uint64_t *out_rev)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    int rc;
    fake_log(f, FAKE_STEP_SETTINGS);
    rc = fake_next(f->settings_rc, &f->settings_calls, VDOG_OK);
    if (rc == VDOG_OK && out_rev != NULL) {
        *out_rev = f->settings_rev;
    }
    return rc;
}

static int fake_clock(void *ctx)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    fake_log(f, FAKE_STEP_CLOCK);
    return fake_next(f->clock_rc, &f->clock_calls, VDOG_OK);
}

static int fake_sd(void *ctx)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    fake_log(f, FAKE_STEP_SD);
    return fake_next(f->sd_rc, &f->sd_calls, VDOG_OK);
}

static int fake_catalog(void *ctx)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    fake_log(f, FAKE_STEP_CATALOG);
    return fake_next(f->catalog_rc, &f->catalog_calls, VDOG_OK);
}

static int fake_pruner(void *ctx)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    fake_log(f, FAKE_STEP_PRUNER);
    return fake_next(f->pruner_rc, &f->pruner_calls, VDOG_OK);
}

static int fake_settle(void *ctx)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    fake_log(f, FAKE_STEP_SETTLE);
    return fake_next(f->settle_rc, &f->settle_calls, VDOG_OK);
}

static int fake_salvage(void *ctx)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    int rc;
    fake_log(f, FAKE_STEP_SALVAGE);
    if (f->salvage_calls < FAKE_SUP_MAX_SCRIPT) {
        f->salvage_call_times[f->salvage_calls] = f->now_us;
    }
    rc = fake_next(f->salvage_rc, &f->salvage_calls, VDOG_OK);
    /* Simulate the wall-clock cost of one bounded pass: the caller
     * (Writer) feeds the TWDT only when this call returns. */
    f->now_us += f->salvage_advance_us;
    return rc;
}

static int fake_cam(void *ctx)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    fake_log(f, FAKE_STEP_CAM);
    return fake_next(f->cam_rc, &f->cam_calls, VDOG_OK);
}

static int fake_seg_init(void *ctx, const char boot_id[33])
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    fake_log(f, FAKE_STEP_SEG_INIT);
    memcpy(f->seg_init_boot_id, boot_id, 33);
    return fake_next(f->seg_init_rc, &f->seg_init_calls, VDOG_OK);
}

static int fake_seg_begin(void *ctx)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    int rc;

    fake_log(f, FAKE_STEP_SEG_BEGIN);
    if (f->writer_open) {
        f->seg_begin_calls += 1u;
        return VDOG_ERR_SEG_STATE;
    }
    rc = fake_next(f->seg_begin_rc, &f->seg_begin_calls, VDOG_OK);
    if (rc == VDOG_OK) {
        f->writer_open = 1;
    }
    return rc;
}

static int fake_seg_close(void *ctx, vdog_seg_close_reason_t reason)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    int rc;

    (void)reason;
    fake_log(f, FAKE_STEP_SEG_CLOSE);
    if (!f->writer_open) {
        f->seg_close_calls += 1u;
        return VDOG_ERR_SEG_STATE;
    }
    rc = fake_next(f->seg_close_rc, &f->seg_close_calls, VDOG_OK);
    if (rc == VDOG_OK) {
        f->writer_open = 0;
    }
    return rc;
}

static int fake_abort(void *ctx)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    uint32_t idx = (uint32_t)f->abort_calls;
    int rc;

    f->abort_calls += 1;
    rc = idx < FAKE_SUP_MAX_SCRIPT ? f->seg_abort_rc[idx] : VDOG_OK;
    if (rc != 0) {
        return rc;
    }
    f->writer_open = 0;
    return VDOG_OK;
}

static int fake_card_removed(void *ctx)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    f->card_removed_calls += 1;
    return VDOG_OK;
}

static int fake_drain(void *ctx)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    int rc;

    fake_log(f, FAKE_STEP_DRAIN);
    rc = fake_next(f->drain_rc, &f->drain_calls, VDOG_OK);
    if (rc == VDOG_OK && f->drain_pending > 0u) {
        f->drain_pending -= 1u;
    }
    return rc;
}

static int fake_storage(void *ctx, vdog_sd_capacity_t *out)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    if (f->storage_rc != 0) {
        return f->storage_rc;
    }
    *out = f->capacity;
    return VDOG_OK;
}

static int fake_recording(void *ctx,
                          char clip_id[VDOG_SEG_ID_CHARS + 1u],
                          uint32_t *frames, uint64_t *dropped,
                          uint32_t *persisted)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    if (f->rec_rc != 0) {
        return f->rec_rc;
    }
    memcpy(clip_id, f->clip_id, sizeof(f->clip_id));
    *frames = f->rec_frames;
    *dropped = f->rec_dropped;
    *persisted = f->rec_persisted;
    return VDOG_OK;
}

static int fake_clock_q(void *ctx, uint8_t *known)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    if (f->clock_q_rc != 0) {
        return f->clock_q_rc;
    }
    *known = f->clock_known;
    return VDOG_OK;
}

static int fake_power(void *ctx, vdog_power_sample_t *out)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    fake_log(f, FAKE_STEP_POWER);
    {
        int rc = fake_next(f->power_rc, &f->power_calls, VDOG_OK);
        if (rc != VDOG_OK) {
            return rc;
        }
    }
    *out = f->power_sample;
    return VDOG_OK;
}

static int fake_radio(void *ctx, int enabled)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    f->radio_calls += 1;
    f->radio_enabled_last = enabled;
    return f->radio_enabled_rc;
}

static int fake_radio_activity(void *ctx, uint64_t now_us)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    f->radio_activity_calls += 1u;
    f->radio_activity_last = now_us;
    return f->radio_activity_rc;
}

static int fake_radio_idle(void *ctx, uint64_t now_us)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    (void)now_us;
    f->radio_idle_calls += 1u;
    return f->radio_idle_rc;
}

static int fake_ind(void *ctx, const void *snapshot)
{
    fake_sup_t *f = (fake_sup_t *)ctx;
    (void)snapshot;
    f->ind_calls += 1u;
    return f->ind_rc;
}

void fake_sup_init(fake_sup_t *f)
{
    uint32_t i;
    memset(f, 0, sizeof(*f));
    for (i = 0u; i < FAKE_SUP_MAX_SCRIPT; ++i) {
        f->entropy_rc[i] = VDOG_OK;
        f->settings_rc[i] = VDOG_OK;
        f->clock_rc[i] = VDOG_OK;
        f->sd_rc[i] = VDOG_OK;
        f->catalog_rc[i] = VDOG_OK;
        f->pruner_rc[i] = VDOG_OK;
        f->settle_rc[i] = VDOG_OK;
        f->salvage_rc[i] = VDOG_OK;
        f->cam_rc[i] = VDOG_OK;
        f->seg_init_rc[i] = VDOG_OK;
        f->seg_begin_rc[i] = VDOG_OK;
        f->seg_close_rc[i] = VDOG_OK;
        f->seg_abort_rc[i] = VDOG_OK;
        f->drain_rc[i] = VDOG_OK;
        f->power_rc[i] = VDOG_OK;
    }
    f->settings_rev = 7u;
    f->now_us = 1000000ull;
    f->drain_pending = 2u;
    for (i = 0u; i < 16u; ++i) {
        f->entropy_bytes[i] = (uint8_t)(0x11u + i * 0x10u);
    }
    memcpy(f->clip_id, "0123456789abcdef0123456789abcdef-00000000",
           sizeof(f->clip_id));
    f->capacity.total_bytes = 32000000000ull;
    f->capacity.free_bytes = 1000000000ull;
}

void fake_sup_bind(fake_sup_t *f, vdog_sup_hooks_t *hooks)
{
    memset(hooks, 0, sizeof(*hooks));
    hooks->now_us = fake_now;
    hooks->now_ctx = f;
    hooks->entropy = fake_entropy;
    hooks->entropy_ctx = f;
    hooks->settings_load = fake_settings;
    hooks->settings_ctx = f;
    hooks->clock_init = fake_clock;
    hooks->clock_ctx = f;
    hooks->sd_mount = fake_sd;
    hooks->sd_ctx = f;
    hooks->catalog_init = fake_catalog;
    hooks->catalog_ctx = f;
    hooks->pruner_init = fake_pruner;
    hooks->pruner_ctx = f;
    hooks->compact_settle = fake_settle;
    hooks->settle_ctx = f;
    hooks->salvage_boot = fake_salvage;
    hooks->salvage_ctx = f;
    hooks->cam_init = fake_cam;
    hooks->cam_ctx = f;
    hooks->segment_init = fake_seg_init;
    hooks->segment_ctx = f;
    hooks->segment_begin = fake_seg_begin;
    hooks->begin_ctx = f;
    hooks->segment_close = fake_seg_close;
    hooks->close_ctx = f;
    hooks->segment_abort = fake_abort;
    hooks->abort_ctx = f;
    hooks->pruner_card_removed = fake_card_removed;
    hooks->card_removed_ctx = f;
    hooks->publish_drain = fake_drain;
    hooks->drain_ctx = f;
    hooks->query_storage = fake_storage;
    hooks->storage_ctx = f;
    hooks->query_recording = fake_recording;
    hooks->rec_ctx = f;
    hooks->query_clock_known = fake_clock_q;
    hooks->clock_q_ctx = f;
    hooks->power_sample = fake_power;
    hooks->power_ctx = f;
    hooks->radio_set_enabled = fake_radio;
    hooks->radio_ctx = f;
    hooks->radio_activity = fake_radio_activity;
    hooks->radio_act_ctx = f;
    hooks->radio_idle_expired = fake_radio_idle;
    hooks->radio_idle_ctx = f;
    hooks->ind_update = fake_ind;
    hooks->ind_ctx = f;
}

void fake_sup_set_cfg(vdog_sup_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->max_step_retries = 3u;
    cfg->retry_backoff_us = 250000ull;
    cfg->cam_max_retries = 3u;
    cfg->cam_recovery_period_us = 1000000ull;
    cfg->salvage_max_passes = 16u;
    cfg->low_power_mv = 0u;
}

#endif /* ESP_PLATFORM */
