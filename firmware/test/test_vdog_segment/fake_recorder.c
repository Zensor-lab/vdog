#ifndef ESP_PLATFORM
#include <string.h>

#include "fake_recorder.h"
#include "vdog_supervisor.h"

fr_driver_t FR_DRV;
fr_state_t FR_ST;

static uint8_t fr_payload[FR_MAX_SCRIPT][512];
static unsigned fr_payload_n;

static int fr_start(void *ctx)
{
    fr_driver_t *d = (fr_driver_t *)ctx;
    d->start_calls++;
    return VDOG_OK;
}

static int fr_stop(void *ctx)
{
    fr_driver_t *d = (fr_driver_t *)ctx;
    d->stop_calls++;
    return VDOG_OK;
}

static int fr_acquire(void *ctx, vdog_capture_frame_t *out)
{
    fr_driver_t *d = (fr_driver_t *)ctx;
    fr_script_t *s;
    d->acquire_calls++;
    if (d->next >= d->n) {
        return VDOG_ERR_CAPTURE_STATE;
    }
    s = &d->script[d->next++];
    if (s->fail) {
        return VDOG_ERR_CAMERA_OWNED;
    }
    out->data = s->bytes;
    out->len = s->len;
    out->t_us = s->t_us;
    out->token = (void *)(uintptr_t)(s - d->script + 1u);
    out->serial = 0u;
    return VDOG_OK;
}

static void fr_release(void *ctx, const vdog_capture_frame_t *frame)
{
    fr_driver_t *d = (fr_driver_t *)ctx;
    (void)frame;
    d->release_calls++;
}

static int fr_alloc_stats(void *ctx, vdog_capture_alloc_stats_t *out)
{
    fr_driver_t *d = (fr_driver_t *)ctx;
    (void)d;
    memset(out, 0, sizeof(*out));
    return VDOG_OK;
}

const vdog_capture_driver_t FR_DRIVER = {
    fr_start, fr_stop, fr_acquire, fr_release, fr_alloc_stats, NULL
};

void fr_driver_reset(void)
{
    memset(&FR_DRV, 0, sizeof(FR_DRV));
    fr_payload_n = 0u;
}

void fr_feed_fail(void)
{
    fr_script_t *s;
    if (FR_DRV.n >= FR_MAX_SCRIPT) {
        return;
    }
    s = &FR_DRV.script[FR_DRV.n++];
    memset(s, 0, sizeof(*s));
    s->fail = 1;
}

void fr_feed_bytes(const uint8_t *bytes, size_t len, uint64_t t_us)
{
    fr_script_t *s;
    if (FR_DRV.n >= FR_MAX_SCRIPT) {
        return;
    }
    s = &FR_DRV.script[FR_DRV.n++];
    s->bytes = bytes;
    s->len = len;
    s->t_us = t_us;
    s->fail = 0;
}

void fr_feed_valid(uint64_t t_us)
{
    uint8_t *buf;
    size_t len;
    if (fr_payload_n >= FR_MAX_SCRIPT) {
        return;
    }
    buf = fr_payload[fr_payload_n++];
    len = fr_build_jpeg(buf, sizeof(fr_payload[0]));
    fr_feed_bytes(buf, len, t_us);
}

size_t fr_build_jpeg(uint8_t *buf, size_t cap)
{
    static const uint8_t hdr[] = {
        0xFF, 0xD8, 0xFF, 0xC0, 0x00, 0x11, 0x08, 0x01, 0xE0, 0x02,
        0x80, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11,
        0x01, 0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x11,
        0x03, 0x11, 0x00, 0x3F, 0x00, 0xAB, 0xFF, 0xD9
    };
    if (cap < sizeof(hdr)) {
        return 0u;
    }
    memcpy(buf, hdr, sizeof(hdr));
    return sizeof(hdr);
}

static int fr_heap_probe(void *ctx, vdog_rec_mem_probe_t *out)
{
    fr_state_t *s = (fr_state_t *)ctx;
    s->heap_calls++;
    if (s->heap_fail) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out = s->heap;
    return VDOG_OK;
}

static int fr_stack_probe(void *ctx, uint32_t task_id,
                          uint32_t *high_water_bytes)
{
    fr_state_t *s = (fr_state_t *)ctx;
    s->stack_calls++;
    if (high_water_bytes == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    *high_water_bytes = (task_id == VDOG_REC_TASK_WRITER)
                            ? s->writer_hwm
                            : s->producer_hwm;
    return VDOG_OK;
}

static void fr_heartbeat(void *ctx)
{
    fr_state_t *s = (fr_state_t *)ctx;
    s->heartbeat_calls++;
}

static int fr_command_pop(void *ctx, vdog_rec_command_t *out)
{
    fr_state_t *s = (fr_state_t *)ctx;
    if (s->cmd_next >= s->cmd_n) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out = s->cmds[s->cmd_next++];
    return VDOG_OK;
}

static int fr_drain(void *ctx, uint64_t capture_drops, uint32_t max_records,
                    uint32_t max_retries);

static int fr_sup_tick(void *ctx)
{
    fr_state_t *s = (fr_state_t *)ctx;
    int n = s->sup_pub_attempts;
    int i;
    s->sup_tick_calls++;
    s->sup_pub_attempts = 0;
    /* Simulate supervisor-side publication attempts (e.g. a
     * shutdown drain) through the same drain probe, counting
     * against the recorder's shared iteration budget. */
    for (i = 0; i < n; ++i) {
        if (s->rec != NULL) {
            s->rec->pub_attempts_this_iter += 1u;
        }
        (void)fr_drain(s, 0u, 1u, 1u);
    }
    return s->sup_tick_rc;
}

static int fr_drain(void *ctx, uint64_t capture_drops, uint32_t max_records,
                    uint32_t max_retries)
{
    fr_state_t *s = (fr_state_t *)ctx;
    s->drain_calls++;
    s->drain_drops = capture_drops;
    s->drain_max_records = max_records;
    s->drain_max_retries = max_retries;
    if (s->drain_hist_n < 8u) {
        s->drain_drops_hist[s->drain_hist_n++] = capture_drops;
    }
    if (s->drain_rc == VDOG_OK && s->drain_seg != NULL &&
        s->drain_seg->final_q_len > 0u && max_records > 0u) {
        /* Simulate vdog_catalog_drain consuming one record. */
        s->drain_seg->final_q_head =
            (uint8_t)((s->drain_seg->final_q_head + 1u) % VDOG_SEG_FINAL_Q_DEPTH);
        s->drain_seg->final_q_len--;
    }
    return s->drain_rc;
}

static int fr_segment_begin(void *ctx)
{
    fr_state_t *s = (fr_state_t *)ctx;
    s->begin_calls++;
    if (!s->begin_allowed) {
        return VDOG_ERR_SUP_STATE;
    }
    if (s->begin_seg != NULL) {
        return vdog_segment_begin(s->begin_seg);
    }
    return s->begin_rc;
}

static int fr_sd_stats(void *ctx, vdog_rec_sd_stats_view_t *out)
{
    fr_state_t *s = (fr_state_t *)ctx;
    s->sd_stats_calls++;
    *out = s->sd_view;
    return VDOG_OK;
}

static int fr_indicate(void *ctx)
{
    fr_state_t *s = (fr_state_t *)ctx;
    s->indicate_calls++;
    return VDOG_OK;
}

static int fr_qualified(void *ctx)
{
    fr_state_t *s = (fr_state_t *)ctx;
    s->qualified_calls++;
    return s->qualified;
}

static int fr_append_outcome(void *ctx, int rc, uint8_t cut)
{
    fr_state_t *s = (fr_state_t *)ctx;
    s->append_outcome_calls++;
    s->last_append_rc = rc;
    s->last_cut = cut;
    return VDOG_OK;
}

static int fr_on_fault(void *ctx, int rc)
{
    fr_state_t *s = (fr_state_t *)ctx;
    s->on_fault_calls++;
    s->last_fault = rc;
    return VDOG_OK;
}

static int fr_pruner_run(void *ctx)
{
    fr_state_t *s = (fr_state_t *)ctx;
    s->pruner_calls++;
    return s->pruner_rc;
}

static int fr_lock(void *ctx) { fr_state_t *s = (fr_state_t *)ctx; s->lock_takes++; if (s->lock_fail_on != 0 && s->lock_takes == s->lock_fail_on) { s->lock_fail_on = 0; return 0; } return 1; }
static void fr_unlock(void *ctx) { ((fr_state_t *)ctx)->lock_gives++; }
static int fr_card_removed(void *ctx) { ((fr_state_t *)ctx)->card_removed_calls++; return VDOG_OK; }
static int fr_card_inserted(void *ctx) { ((fr_state_t *)ctx)->card_inserted_calls++; return VDOG_OK; }
static int fr_shutdown_req(void *ctx) { ((fr_state_t *)ctx)->shutdown_calls++; return VDOG_OK; }
static uint64_t fr_pool_waits(void *ctx) { return ((fr_state_t *)ctx)->pool_waits; }
static uint64_t fr_recovery(void *ctx) { return ((fr_state_t *)ctx)->recovery_attempts; }

void fr_state_reset(void)
{
    memset(&FR_ST, 0, sizeof(FR_ST));
    FR_ST.qualified = 1;
    FR_ST.begin_allowed = 1;
    FR_ST.sd_view.total_ops = 1u;
    FR_ST.writer_hwm = 1000u;
    FR_ST.producer_hwm = 2000u;
    FR_ST.heap.heap_free = 111u;
    FR_ST.heap.heap_free_min = 50u;
    FR_ST.heap.psram_free = 222u;
    FR_ST.heap.psram_free_min = 90u;
    FR_ST.heap.heap_largest_free = 333u;
    FR_ST.heap.psram_largest_free = 444u;
}

void fr_state_probes(vdog_rec_probes_t *p)
{
    memset(p, 0, sizeof(*p));
    p->heap_probe = fr_heap_probe;
    p->heap_ctx = &FR_ST;
    p->stack_probe = fr_stack_probe;
    p->stack_ctx = &FR_ST;
    p->heartbeat = fr_heartbeat;
    p->heartbeat_ctx = &FR_ST;
    p->command_pop = fr_command_pop;
    p->command_ctx = &FR_ST;
    p->sup_tick = fr_sup_tick;
    p->sup_ctx = &FR_ST;
    p->drain = fr_drain;
    p->drain_ctx = &FR_ST;
    p->sd_stats = fr_sd_stats;
    p->sd_stats_ctx = &FR_ST;
    p->indicate = fr_indicate;
    p->indicate_ctx = &FR_ST;
    p->sd_is_qualified = fr_qualified;
    p->sd_qualified_ctx = &FR_ST;
    p->on_append_outcome = fr_append_outcome;
    p->on_append_ctx = &FR_ST;
    p->on_fault = fr_on_fault;
    p->on_fault_ctx = &FR_ST;
    p->pruner_run = fr_pruner_run;
    p->pruner_ctx = &FR_ST;
    p->segment_begin = fr_segment_begin;
    p->segment_begin_ctx = &FR_ST;
    p->capture_lock = fr_lock;
    p->capture_lock_ctx = &FR_ST;
    p->capture_unlock = fr_unlock;
    p->capture_unlock_ctx = &FR_ST;
    p->card_removed = fr_card_removed;
    p->card_removed_ctx = &FR_ST;
    p->card_inserted = fr_card_inserted;
    p->card_inserted_ctx = &FR_ST;
    p->shutdown_request = fr_shutdown_req;
    p->shutdown_ctx = &FR_ST;
    p->pool_waits = fr_pool_waits;
    p->pool_waits_ctx = &FR_ST;
    p->recovery_attempts = fr_recovery;
    p->recovery_ctx = &FR_ST;
}

void fr_push_command(uint32_t kind)
{
    if (FR_ST.cmd_n < 8u) {
        FR_ST.cmds[FR_ST.cmd_n].kind = kind;
        FR_ST.cmds[FR_ST.cmd_n].arg = 0u;
        FR_ST.cmd_n++;
    }
}
#endif /* !ESP_PLATFORM */
