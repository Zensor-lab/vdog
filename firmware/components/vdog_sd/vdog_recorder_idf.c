/*
 * Stage 1.12 WP-2 recorder adapter. BUILD/HOST only.
 * Writer is the single SD owner; Producer only steps the frame
 * source under the capture mutex and never steps when the pool
 * is saturated (queue_len + held >= 2).
 */
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#else
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#endif

#include "vdog_hash.h"
#include "vdog_settings_idf.h"
#include "vdog_supervisor_idf.h"
#include "vdog_recorder_idf.h"

static vdog_recorder_idf_ctx_t s_ctx;

#ifndef ESP_PLATFORM
void vdog_recorder_idf_host_reset(void)
{
    memset(&s_ctx, 0, sizeof(s_ctx));
}
vdog_recorder_idf_ctx_t *vdog_recorder_idf_host_ctx(void)
{
    return &s_ctx;
}
#endif

int vdog_recorder_idf_profile_for(uint32_t width, uint32_t height,
                                  vdog_sensor_profile_t *out)
{
    if (out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (width == 640u && height == 480u) {
        *out = VDOG_SENSOR_PROFILE_VGA;
        return VDOG_OK;
    }
    if (width == 800u && height == 600u) {
        *out = VDOG_SENSOR_PROFILE_SVGA;
        return VDOG_OK;
    }
    return VDOG_ERR_INVALID_ARG;
}

int vdog_recorder_idf_effective_jpeg_quality(const vdog_settings_view_t *view,
                                             uint32_t *out)
{
    if (view == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (view->provisioned == 0 && view->profile.jpeg_quality == 80u) {
        *out = VDOG_CAMERA_IDF_DEFAULT_JPEG_QUALITY;
        return VDOG_OK;
    }
    if (view->profile.jpeg_quality < 1u ||
        view->profile.jpeg_quality > VDOG_CAMERA_IDF_MAX_JPEG_QUALITY) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out = view->profile.jpeg_quality;
    return VDOG_OK;
}

static TickType_t rec_wait_ticks(uint32_t ms)
{
    TickType_t t = pdMS_TO_TICKS(ms);
    return (t > 0u) ? t : (TickType_t)1u;
}

/* Bounded wait of at least 1 tick, capped at 100 ms. */
static TickType_t rec_notify_wait_ticks(void)
{
    TickType_t t = rec_wait_ticks(10u);
    if (t < 1u) {
        t = 1u;
    }
    if (t > rec_wait_ticks(100u)) {
        t = rec_wait_ticks(100u);
    }
    if (t < 1u) {
        t = 1u;
    }
    return t;
}

/* Block on a task notification (never a busy spin). On host stubs this
 * is a recorded no-op; on target it is ulTaskNotifyTake. */
static void rec_wait_notify(void *task)
{
    if (task != NULL) {
        (void)ulTaskNotifyTake(pdTRUE, rec_notify_wait_ticks());
    } else {
        vTaskDelay(1u);
    }
    (void)esp_task_wdt_reset();
}

static void rec_notify_task(void *task)
{
    if (task != NULL) {
        (void)xTaskNotifyGive((TaskHandle_t)task);
    }
}

/* Fail-closed capture mutex: bounded retries with TWDT reset.
 * Returns 1 only when the mutex is held; 0 means do not touch
 * any vdog_capture_t state. */
static int rec_cap_take(vdog_recorder_idf_ctx_t *c)
{
    int attempt;
    if (c->capture_mutex == NULL) {
        c->capture_lock_failed = 1u;
        return 0;
    }
    for (attempt = 0; attempt < 3; ++attempt) {
        if (xSemaphoreTake((SemaphoreHandle_t)c->capture_mutex,
                           rec_wait_ticks(10u)) == pdTRUE) {
            c->capture_lock_failed = 0u;
            return 1;
        }
        (void)esp_task_wdt_reset();
    }
    c->capture_lock_failed = 1u;
    return 0;
}

static void rec_cap_give(vdog_recorder_idf_ctx_t *c)
{
    if (c->capture_mutex != NULL) {
        (void)xSemaphoreGive((SemaphoreHandle_t)c->capture_mutex);
    }
}

/* Telemetry mutex: returns 1 when held. */
static int rec_telem_take(vdog_recorder_idf_ctx_t *c)
{
    if (c->telemetry_mutex == NULL) {
        return 0;
    }
    return xSemaphoreTake((SemaphoreHandle_t)c->telemetry_mutex,
                          rec_wait_ticks(10u)) == pdTRUE;
}
static void rec_telem_give(vdog_recorder_idf_ctx_t *c)
{
    if (c->telemetry_mutex != NULL) {
        (void)xSemaphoreGive((SemaphoreHandle_t)c->telemetry_mutex);
    }
}

/* Writer-only eligibility publication under telemetry_mutex (B3).
 * 1 ONLY when SUP_RECORDING and camera started; fail closed on
 * timeout (leave previous value; Producer reads fail closed). */
static void rec_publish_allowed(vdog_recorder_idf_ctx_t *c)
{
    vdog_sup_snapshot_t snap;
    uint8_t allowed = 0u;
    if (c->sup.magic == VDOG_SUP_MAGIC &&
        vdog_sup_snapshot(&c->sup, &snap) == VDOG_OK &&
        snap.state == SUP_RECORDING && c->camera_started != 0u) {
        allowed = 1u;
    }
    if (rec_telem_take(c)) {
        c->recording_allowed = allowed;
        rec_telem_give(c);
    }
}

static void rec_set_allowed(vdog_recorder_idf_ctx_t *c, uint8_t v)
{
    if (rec_telem_take(c)) {
        c->recording_allowed = v;
        rec_telem_give(c);
    }
}

/* Producer's ONLY eligibility source: fail closed on timeout. */
static int rec_allowed_read(vdog_recorder_idf_ctx_t *c)
{
    int v;
    if (!rec_telem_take(c)) {
        return 0;
    }
    v = (c->recording_allowed != 0u) ? 1 : 0;
    rec_telem_give(c);
    return v;
}

static vdog_sup_state_t rec_sup_state(vdog_recorder_idf_ctx_t *c)
{
    vdog_sup_snapshot_t snap;
    if (c->sup.magic != VDOG_SUP_MAGIC ||
        vdog_sup_snapshot(&c->sup, &snap) != VDOG_OK) {
        return (vdog_sup_state_t)-1;
    }
    return (vdog_sup_state_t)snap.state;
}

int vdog_recorder_idf_device_id(char out[33])
{
    if (out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
#ifdef ESP_PLATFORM
    {
        uint8_t mac[6];
        uint8_t dig[32];
        vdog_sha256_t h;
        static const uint8_t domain[] = "vdog-device-v1\0";
        uint32_t i;
        if (esp_read_mac(mac, ESP_MAC_BASE) != 0) {
            return VDOG_ERR_INVALID_ARG;
        }
        vdog_sha256_init(&h);
        (void)vdog_sha256_update(&h, domain, sizeof(domain) - 1u + 1u);
        (void)vdog_sha256_update(&h, mac, sizeof(mac));
        (void)vdog_sha256_finish(&h, dig);
        memset(mac, 0, sizeof(mac));
        for (i = 0u; i < 16u; ++i) {
            static const char hexd[] = "0123456789abcdef";
            out[i * 2u] = hexd[(dig[i] >> 4u) & 0xFu];
            out[i * 2u + 1u] = hexd[dig[i] & 0xFu];
        }
        out[32] = '\0';
    }
#else
    memcpy(out, "0123456789abcdef0123456789abcdef", 33u);
#endif
    return VDOG_OK;
}

static int dummy_backend_load(void *ctx, const char *ns, const char *key,
                              char *text_out, uint8_t *out_found)
{
    (void)ctx; (void)ns; (void)key; (void)text_out; (void)out_found;
    return VDOG_ERR_INVALID_ARG;
}
static int dummy_backend_store(void *ctx, const char *ns, const char *key,
                               const char *text)
{
    (void)ctx; (void)ns; (void)key; (void)text;
    return VDOG_ERR_INVALID_ARG;
}
static int dummy_backend_erase(void *ctx, const char *ns, const char *key)
{
    (void)ctx; (void)ns; (void)key;
    return VDOG_ERR_INVALID_ARG;
}
static int dummy_backend_commit(void *ctx, const char *ns)
{
    (void)ctx; (void)ns;
    return VDOG_ERR_INVALID_ARG;
}

/* ---- supervisor hooks ---- */
static int hk_now_us(void *ctx, uint64_t *out)
{
    int64_t v;
    (void)ctx;
    if (out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    v = esp_timer_get_time();
    if (v < 0) {
        return VDOG_ERR_SUP_STATE;
    }
    *out = (uint64_t)v;
    return VDOG_OK;
}

static int hk_entropy(void *ctx, uint8_t out[16])
{
    return vdog_supervisor_idf_entropy(ctx, out);
}

static int hk_settings_load(void *ctx, uint64_t *out_revision)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    int rc;
    if (out_revision == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (!c->settings_bound) {
        rc = vdog_settings_idf_bind(&c->settings);
        if (rc != VDOG_OK) {
            return rc;
        }
        c->settings_bound = 1u;
    }
    rc = vdog_settings_load(&c->settings);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = vdog_settings_view(&c->settings, &c->view);
    if (rc != VDOG_OK) {
        return rc;
    }
    c->have_view = 1u;
    *out_revision = c->view.revision;
    return VDOG_OK;
}

static int hk_clock_init(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    return vdog_clock_init(&c->clock, 0u, VDOG_SEG_UINT53_MAX);
}

static int hk_sd_mount(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    if (vdog_sd_state(&c->sd_idf.core) != VDOG_SD_READY) {
        (void)vdog_sd_idf_unmount(&c->sd_idf);
    }
    {
        int rc = vdog_sd_idf_mount(&c->sd_idf);
        if (rc == VDOG_OK) {
            c->salvage_initialized = 0u;
        }
        return rc;
    }
}

static int hk_catalog_init(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    return vdog_catalog_init(&c->cat, &c->sd_idf.core,
                             VDOG_REC_IDF_STORAGE_PREFIX);
}

static int hk_pruner_init(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    vdog_pruner_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    return vdog_pruner_init(&c->pruner, &c->sd_idf.core, &c->cat, &cfg);
}

static int hk_compact_settle(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    return vdog_pruner_compact_settle(&c->pruner, &c->settle_report);
}

static int hk_salvage_boot(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    vdog_salvage_cfg_t cfg;
    int rc;
    vdog_salvage_cfg_default(&cfg);
    cfg.storage_prefix = VDOG_REC_IDF_STORAGE_PREFIX;
    cfg.verify_hash = 1u;
    cfg.budget_bytes = VDOG_REC_IDF_SALVAGE_BUDGET_BYTES;
    if (c->salvage_budget_override != 0u) {
        cfg.budget_bytes = c->salvage_budget_override;
    }
    if (!c->salvage_initialized) {
        vdog_salvage_init(&c->salvage);
        c->salvage_initialized = 1u;
    }
    rc = vdog_salvage_boot(&c->salvage, &c->sd_idf.core, &c->cat, &cfg,
                           &c->salvage_report);
    if (rc == VDOG_ERR_SALVAGE_BUDGET) {
        return rc;
    }
    if (rc == VDOG_OK && c->salvage_report.mount_allowed == 1u) {
        return VDOG_OK;
    }
    if (c->salvage_report.mount_allowed == 0u) {
        return (c->salvage_report.first_error < 0)
                   ? c->salvage_report.first_error
                   : VDOG_ERR_SALVAGE_NOT_READY;
    }
    return rc;
}

static int hk_cam_init(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    vdog_sensor_profile_t profile;
    vdog_sensor_config_t sensor_cfg;
    int rc;
    if (!c->have_view) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = vdog_recorder_idf_profile_for(c->view.profile.width,
                                       c->view.profile.height, &profile);
    if (rc != VDOG_OK) {
        return rc;
    }
    memset(&sensor_cfg, 0, sizeof(sensor_cfg));
    sensor_cfg.profile = profile;
    sensor_cfg.expected_kind = VDOG_SENSOR_KIND_OV5640;
    sensor_cfg.nominal_fps = (uint16_t)c->view.profile.fps;
    {
        uint32_t q;
        rc = vdog_recorder_idf_effective_jpeg_quality(&c->view, &q);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (!rec_cap_take(c)) {
            return VDOG_ERR_CAPTURE_STATE;
        }
        /* Round 11: snapshot the dying epoch before init, but fold
         * it ONLY after init proves the capture epoch actually
         * reset. A refusal such as VDOG_ERR_CAMERA_OWNED leaves
         * the old counters live; folding then would reset the
         * baselines to 0 while cum_* already holds the old
         * deltas, so the next fold counts every frame twice.
         * Caller holds capture_mutex. */
        {
            vdog_capture_metrics_t pre;
            uint8_t have_pre = 0u;
            if (vdog_capture_metrics(&c->cam.cap, &pre) == VDOG_OK) {
                have_pre = 1u;
            }
            rc = vdog_camera_init_once(&c->cam, &sensor_cfg,
                                       &vdog_capture_reviewed_map, 1u, q);
            if (rc == VDOG_OK) {
                if (have_pre) {
                    (void)vdog_rec_rebase_capture_epoch_from_metrics(
                        &c->rec, &pre);
                }
                c->rec.cap_rebased = 0u;
                c->camera_inited = 1u;
            } else {
                c->camera_inited = 0u;
                /* Non-OWNED failures after vdog_capture_init()
                 * has already restarted the counters (all zero
                 * post-init) may still fold the snapshot; any
                 * refusal that left non-zero counters live must
                 * not. */
                if (have_pre && rc != VDOG_ERR_CAMERA_OWNED) {
                    vdog_capture_metrics_t post;
                    if (vdog_capture_metrics(&c->cam.cap, &post) ==
                            VDOG_OK &&
                        post.frames_accepted == 0u &&
                        post.frames_dropped == 0u &&
                        post.dropped_queue_full == 0u &&
                        post.dropped_oversize == 0u &&
                        post.dropped_timestamp_tie == 0u &&
                        post.frames_invalid == 0u &&
                        post.acquire_failures == 0u) {
                        (void)vdog_rec_rebase_capture_epoch_from_metrics(
                            &c->rec, &pre);
                        c->rec.cap_rebased = 0u;
                    }
                }
            }
        }
        rec_cap_give(c);
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    if (!rec_cap_take(c)) {
        return VDOG_ERR_CAPTURE_STATE;
    }
    rc = vdog_camera_probe_identity(&c->cam, NULL, NULL);
    if (rc != VDOG_OK) {
        /* Release the owner claim so supervisor bounded retries run. */
        (void)vdog_camera_shutdown(&c->cam);
        c->camera_inited = 0u;
        c->camera_started = 0u;
    }
    rec_cap_give(c);
    return rc;
}

static int hk_segment_init(void *ctx, const char boot_id[33])
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    vdog_segment_config_t cfg;
    int rc;
    if (!c->have_view || boot_id == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    vdog_segment_config_default(&cfg);
    strcpy(cfg.device_id, c->device_id);
    strcpy(cfg.boot_id, boot_id);
    cfg.width = (uint16_t)c->view.profile.width;
    cfg.height = (uint16_t)c->view.profile.height;
    cfg.nominal_fps = (uint16_t)c->view.profile.fps;
    {
        uint32_t q;
        rc = vdog_recorder_idf_effective_jpeg_quality(&c->view, &q);
        if (rc != VDOG_OK) {
            return rc;
        }
        cfg.jpeg_quality = q;
    }
    cfg.firmware_version = "1.12.0";
    cfg.hardware_revision = "xiao-esp32s3-sense-proto-a";
    cfg.now_us = vdog_supervisor_idf_now_us;
    cfg.now_ctx = NULL;
    cfg.reserve_order = vdog_catalog_reserve_order;
    cfg.reserve_ctx = &c->cat;
    cfg.headroom_ok = vdog_pruner_headroom_cb;
    cfg.headroom_ctx = &c->pruner;
    cfg.map_clock = vdog_clock_map_hook;
    cfg.map_clock_ctx = &c->clock;
    rc = vdog_segment_init(&c->seg, &c->sd_idf.core, &cfg);
    if (rc == VDOG_OK) {
        (void)vdog_rec_epoch_reset(&c->rec, &c->cam.cap, &c->seg);
        c->clip_drop_base = 0u;
    }
    return rc;
}

static void hk_pruner_set_active_begin(vdog_recorder_idf_ctx_t *c)
{
    char id[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    c->pruner_generation += 1u;
    if (vdog_segment_current_id(&c->seg, id, dir) == VDOG_OK) {
        (void)vdog_pruner_set_active(&c->pruner, id, c->pruner_generation);
    }
}

static int hk_segment_begin(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    int rc = vdog_segment_begin(&c->seg);
    if (rc == VDOG_OK) {
        hk_pruner_set_active_begin(c);
    } else if (rc == VDOG_ERR_SEG_NO_HEADROOM) {
        c->rec.pruner_pending = 1u;
    }
    return rc;
}

/* Push one entry into the common recorder pending-drain ring
 * (Round 4 H5): the same ring/last_cut_capture_drops baseline the
 * pump uses at cutover, never a separate shutdown baseline. */
static void rec_pending_push_resolved(vdog_recorder_idf_ctx_t *c,
                                      uint64_t drops, const char *clip_id,
                                      uint8_t resolved)
{
    vdog_recorder_t *r = &c->rec;
    uint8_t idx;
    size_t i;
    if (r->pending_len < VDOG_SEG_FINAL_Q_DEPTH) {
        idx = (uint8_t)((r->pending_head + r->pending_len) % VDOG_SEG_FINAL_Q_DEPTH);
    } else {
        idx = r->pending_head;
    }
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
    if (r->pending_len < VDOG_SEG_FINAL_Q_DEPTH) {
        r->pending_len++;
    } else {
        r->pending_head = (uint8_t)((r->pending_head + 1u) % VDOG_SEG_FINAL_Q_DEPTH);
    }
}

/* Round 7: the single carry-consuming primitive lives in the core
 * (vdog_rec_consume_capture_drops); adapter paths call it directly. */

/* Freeze a drop delta against the single last_cut_capture_drops
 * baseline under capture_mutex. Returns 1 when resolved. */
static int rec_cut_delta(vdog_recorder_idf_ctx_t *c, uint64_t *out_drops)
{
    vdog_capture_metrics_t m;
    if (!rec_cap_take(c)) {
        return 0;
    }
    if (vdog_camera_metrics(&c->cam, &m) != VDOG_OK) {
        rec_cap_give(c);
        return 0;
    }
    *out_drops = vdog_rec_consume_capture_drops(&c->rec, m.frames_dropped);
    rec_cap_give(c);
    return 1;
}

static int hk_segment_close(void *ctx, vdog_seg_close_reason_t reason)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    uint8_t fq_before = c->seg.final_q_len;
    uint64_t pub_before = c->seg.segments_published;
    char pre_close_clip_id[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    int rc;
    uint64_t published;
    uint64_t i;
    pre_close_clip_id[0] = '\0';
    if (vdog_segment_current_id(&c->seg, pre_close_clip_id, dir) != VDOG_OK) {
        pre_close_clip_id[0] = '\0';
    }
    c->pruner_generation += 1u;
    (void)vdog_pruner_set_active(&c->pruner, NULL, c->pruner_generation);
    rc = vdog_segment_close(&c->seg, reason);
    published = (c->seg.segments_published > pub_before)
                    ? (c->seg.segments_published - pub_before)
                    : ((c->seg.final_q_len > fq_before) ? 1u : 0u);
    if (published > 0u && c->rec.inited) {
        uint64_t first_drops = 0u;
        uint8_t resolved = (uint8_t)rec_cut_delta(c, &first_drops);
        for (i = 0u; i < published && i < (uint64_t)VDOG_SEG_FINAL_Q_DEPTH; ++i) {
            const char *clip_id = pre_close_clip_id;
            if (i > 0u && c->seg.final_q_len > 0u) {
                uint8_t tail = (uint8_t)((c->seg.final_q_head +
                                          (c->seg.final_q_len - 1u)) %
                                         VDOG_SEG_FINAL_Q_DEPTH);
                clip_id = c->seg.final_q[tail].clip_id;
            }
            rec_pending_push_resolved(c, (i == 0u) ? first_drops : 0u,
                                      clip_id, (i == 0u) ? resolved : 1u);
        }
    }
    return rc;
}

static int hk_segment_abort(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    c->pruner_generation += 1u;
    (void)vdog_pruner_set_active(&c->pruner, NULL, c->pruner_generation);
    return vdog_segment_abort(&c->seg);
}

static int hk_pruner_card_removed(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    c->pruner_generation += 1u;
    (void)vdog_pruner_set_active(&c->pruner, NULL, c->pruner_generation);
    return vdog_pruner_card_removed(&c->pruner);
}

static int drain_glue(vdog_recorder_idf_ctx_t *c, uint64_t drops,
                      uint32_t max_records, uint32_t max_retries)
{
    return vdog_catalog_drain(&c->seg, &c->sd_idf.core, &c->cat, "1.12.0",
                              "xiao-esp32s3-sense-proto-a", drops,
                              max_records, max_retries);
}

static int hk_publish_drain(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    int rc;
    uint8_t fq_before = c->seg.final_q_len;
    if (c->rec.pub_attempts_this_iter >= 2u) {
        return VDOG_ERR_SEG_STATE;
    }
    /* Round 4 H5: shutdown close enqueues into the SAME common
     * pending-drain ring the pump uses, with the single
     * last_cut_capture_drops baseline. -84 only when BOTH the ring
     * and final_q are empty. */
    if (c->seg.final_q_len == 0u && c->rec.pending_len == 0u) {
        return VDOG_ERR_SEG_STATE;
    }
    if (c->rec.pending_len == 0u && c->seg.final_q_len > 0u) {
        /* A final record reached final_q without a ring entry
         * (e.g. a durability fault-close): synthesize the entry
         * from the final_q head so it is drained, not stranded. */
        char head_clip[VDOG_SEG_ID_CHARS + 1u];
        uint64_t drops = 0u;
        uint8_t resolved;
        memcpy(head_clip, c->seg.final_q[c->seg.final_q_head].clip_id,
               sizeof(head_clip));
        resolved = (uint8_t)rec_cut_delta(c, &drops);
        rec_pending_push_resolved(c, drops, head_clip, resolved);
        if (!resolved) {
            return VDOG_ERR_CAPTURE_STATE;
        }
    }
    if (!c->rec.pending[c->rec.pending_head].drop_delta_resolved) {
        /* Resolve via the single baseline, under capture_mutex. */
        if (rec_cap_take(c)) {
            vdog_capture_metrics_t m;
            if (vdog_camera_metrics(&c->cam, &m) == VDOG_OK) {
                /* Round 7: resolve through the ONE shared core
                 * carry-consuming primitive, as explicit close does,
                 * so carried drops are included exactly once. */
                c->rec.pending[c->rec.pending_head].drops =
                    vdog_rec_consume_capture_drops(&c->rec,
                                                   m.frames_dropped);
                c->rec.pending[c->rec.pending_head].drop_delta_resolved = 1u;
            }
            rec_cap_give(c);
        }
        if (!c->rec.pending[c->rec.pending_head].drop_delta_resolved) {
            return VDOG_ERR_CAPTURE_STATE;
        }
    }
    c->rec.pub_attempts_this_iter += 1u;
    rc = drain_glue(c, c->rec.pending[c->rec.pending_head].drops, 1u, 1u);
    if (rc == VDOG_OK && c->seg.final_q_len < fq_before &&
        c->rec.pending_len > 0u) {
        c->rec.pending[c->rec.pending_head].valid = 0u;
        c->rec.pending[c->rec.pending_head].drop_delta_resolved = 0u;
        c->rec.pending_head = (uint8_t)((c->rec.pending_head + 1u) %
                                        VDOG_SEG_FINAL_Q_DEPTH);
        c->rec.pending_len--;
    }
    return rc;
}

static int hk_query_storage(void *ctx, vdog_sd_capacity_t *out)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    return (vdog_sd_capacity(&c->sd_idf.core, out) == 1)
               ? VDOG_OK
               : VDOG_ERR_SD_CAPACITY;
}

static int hk_query_recording(void *ctx, char clip_id[VDOG_SEG_ID_CHARS + 1u],
                              uint32_t *frames, uint64_t *dropped,
                              uint32_t *persisted)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    char dir[VDOG_SD_PATH_MAX + 1u];
    vdog_capture_metrics_t m;
    if (clip_id != NULL) {
        clip_id[0] = '\0';
    }
    if (frames != NULL) {
        *frames = vdog_segment_current_frames(&c->seg);
    }
    if (persisted != NULL) {
        *persisted = vdog_segment_persisted_frames(&c->seg);
    }
    if (dropped != NULL) {
        *dropped = 0u;
        if (rec_cap_take(c)) {
            if (vdog_camera_metrics(&c->cam, &m) == VDOG_OK &&
                m.frames_dropped >= c->rec.last_cut_capture_drops) {
                *dropped = m.frames_dropped -
                           c->rec.last_cut_capture_drops;
            }
            rec_cap_give(c);
        }
    }
    if (clip_id != NULL &&
        vdog_segment_current_id(&c->seg, clip_id, dir) != VDOG_OK) {
        clip_id[0] = '\0';
    }
    return VDOG_OK;
}

static int hk_query_clock_known(void *ctx, uint8_t *known)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    uint64_t utc_ms = 0u;
    uint64_t unc = 0u;
    uint64_t now_us = 0u;
    if (known == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (vdog_supervisor_idf_now_us(NULL, &now_us) != VDOG_OK) {
        return VDOG_ERR_SUP_STATE;
    }
    return vdog_clock_map(&c->clock, now_us, &utc_ms, &unc, known);
}

static int hk_power_sample(void *ctx, vdog_power_sample_t *out)
{
    return vdog_supervisor_idf_power_sample(ctx, out);
}

static int hk_radio_set_enabled(void *ctx, int enabled)
{
    (void)ctx; (void)enabled;
    return VDOG_OK;
}
static int hk_radio_activity(void *ctx, uint64_t now_us)
{
    (void)ctx; (void)now_us;
    return VDOG_OK;
}
static int hk_radio_idle_expired(void *ctx, uint64_t now_us)
{
    (void)ctx; (void)now_us;
    return VDOG_OK;
}

static int hk_ind_update(void *ctx, const void *snapshot)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    int rc;
    if (!c->ind_ready) {
        return VDOG_OK;
    }
    rc = vdog_indication_update(&c->ind,
                                (const vdog_sup_snapshot_t *)snapshot);
    if (rc == VDOG_ERR_SD_LED_REFUSE &&
        (vdog_sd_state(&c->sd_idf.core) == VDOG_SD_QUALIFIED ||
         vdog_sd_state(&c->sd_idf.core) == VDOG_SD_MOUNTED)) {
        return VDOG_OK;
    }
    return rc;
}

int vdog_recorder_idf_build_hooks(vdog_recorder_idf_ctx_t *ctx,
                                  vdog_sup_hooks_t *out)
{
    if (ctx == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->now_us = hk_now_us; out->now_ctx = ctx;
    out->entropy = hk_entropy; out->entropy_ctx = ctx;
    out->settings_load = hk_settings_load; out->settings_ctx = ctx;
    out->clock_init = hk_clock_init; out->clock_ctx = ctx;
    out->sd_mount = hk_sd_mount; out->sd_ctx = ctx;
    out->catalog_init = hk_catalog_init; out->catalog_ctx = ctx;
    out->pruner_init = hk_pruner_init; out->pruner_ctx = ctx;
    out->compact_settle = hk_compact_settle; out->settle_ctx = ctx;
    out->salvage_boot = hk_salvage_boot; out->salvage_ctx = ctx;
    out->cam_init = hk_cam_init; out->cam_ctx = ctx;
    out->segment_init = hk_segment_init; out->segment_ctx = ctx;
    out->segment_begin = hk_segment_begin; out->begin_ctx = ctx;
    out->segment_close = hk_segment_close; out->close_ctx = ctx;
    out->segment_abort = hk_segment_abort; out->abort_ctx = ctx;
    out->pruner_card_removed = hk_pruner_card_removed;
    out->card_removed_ctx = ctx;
    out->publish_drain = hk_publish_drain; out->drain_ctx = ctx;
    out->query_storage = hk_query_storage; out->storage_ctx = ctx;
    out->query_recording = hk_query_recording; out->rec_ctx = ctx;
    out->query_clock_known = hk_query_clock_known; out->clock_q_ctx = ctx;
    out->power_sample = hk_power_sample; out->power_ctx = ctx;
    out->radio_set_enabled = hk_radio_set_enabled; out->radio_ctx = ctx;
    out->radio_activity = hk_radio_activity; out->radio_act_ctx = ctx;
    out->radio_idle_expired = hk_radio_idle_expired;
    out->radio_idle_ctx = ctx;
    out->ind_update = hk_ind_update; out->ind_ctx = ctx;
    return VDOG_OK;
}

/* ---- recorder probes ---- */
static int rec_heap_probe(void *ctx, vdog_rec_mem_probe_t *out)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    (void)ctx;
    if (!rec_cap_take(c)) {
        return VDOG_ERR_CAPTURE_STATE;
    }
    vdog_camera_heap_facts(&c->cam, &out->psram_free, &out->psram_free_min,
                           &out->heap_free, &out->heap_free_min);
    vdog_camera_heap_largest_free(&c->cam, &out->psram_largest_free,
                                  &out->heap_largest_free);
    rec_cap_give(c);
    return VDOG_OK;
}

static int rec_stack_probe(void *ctx, uint32_t task_id,
                           uint32_t *high_water_bytes)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    void *task;
    uint32_t v;
    if (high_water_bytes == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    task = (task_id == VDOG_REC_TASK_WRITER) ? c->writer_task
                                             : c->producer_task;
    if (task == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
#ifdef ESP_PLATFORM
    v = (uint32_t)uxTaskGetStackHighWaterMark((TaskHandle_t)task);
#else
    v = (uint32_t)uxTaskStackHighWaterMark((TaskHandle_t)task, NULL);
#endif
    *high_water_bytes = v;
    return VDOG_OK;
}

static void rec_heartbeat(void *ctx)
{
    (void)ctx;
    (void)esp_task_wdt_reset();
}

static int rec_command_pop(void *ctx, vdog_rec_command_t *out)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    if (c->cmd_queue == NULL ||
        xQueueReceive(c->cmd_queue, out, 0) != pdTRUE) {
        return VDOG_ERR_INVALID_ARG;
    }
    return VDOG_OK;
}

/* R4-01: run a deferred CARD_INSERTED once the grant is free.
 * The grant is marked BEFORE vdog_sup_on_card_inserted, unconditionally
 * (VDOG_OK, BUDGET park, SD_IO latch or any other return all consume
 * the iteration's grant), never from a post-hoc state-change check.
 * No-op while the grant is spent, so a deferral recorded during a
 * drain is not executed until the next Writer iteration. */
static void rec_execute_deferred_card_inserted(vdog_recorder_idf_ctx_t *c)
{
    int rc;
    if (!c->writer_card_inserted_pending ||
        c->writer_recovery_grant_used ||
        c->sup.magic != VDOG_SUP_MAGIC) {
        return;
    }
    c->writer_card_inserted_pending = 0u;
    c->writer_recovery_grant_used = 1u;
    rc = vdog_sup_on_card_inserted(&c->sup);
    if (rc != VDOG_OK) {
        return;
    }
    c->recording = 0u;
    c->salvage_initialized = 0u;
}

static int rec_sup_tick(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    /* R3-01: one recovery-grant attempt per Writer iteration across
     * every entry path. During the pre-boot command drain the tick
     * is suppressed outright, and once a grant (card reinsertion
     * or an earlier tick) has run, a second tick defers to the
     * next iteration so the Writer loop feeds the TWDT in between.
     * A deferred tick keeps its deadline due, so nothing is lost;
     * a pre-deadline tick is a genuine stall and still grants
     * nothing when it does run. R4-01: a deferred CARD_INSERTED is
     * served here, after process_commands has already serviced any
     * queued cancellation, instead of a sup_tick grant. */
    if (c->writer_sup_tick_suppressed) {
        return VDOG_OK;
    }
    if (c->writer_card_inserted_pending && !c->writer_recovery_grant_used) {
        rec_execute_deferred_card_inserted(c);
        return VDOG_OK;
    }
    if (c->writer_recovery_grant_used) {
        return VDOG_OK;
    }
    c->writer_recovery_grant_used = 1u;
    return vdog_sup_tick(&c->sup);
}

static int rec_drain(void *ctx, uint64_t capture_drops, uint32_t max_records,
                     uint32_t max_retries)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    /* Round 6 B4: charge the shared pub_attempts_this_iter budget
     * EXACTLY ONCE per real drain attempt. The pump caller
     * (pending_drain_one) charges it; hk_publish_drain charges
     * the supervisor route. Charging here as well double-counted
     * every pump attempt. */
    return drain_glue(c, capture_drops, max_records, max_retries);
}

static int rec_sd_stats(void *ctx, vdog_rec_sd_stats_view_t *out)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    vdog_sd_stats_t st;
    const vdog_sd_op_stats_t *classes[5];
    uint32_t i;
    if (vdog_sd_stats(&c->sd_idf.core, &st) != VDOG_OK) {
        return VDOG_ERR_INVALID_ARG;
    }
    classes[0] = &st.mount;
    classes[1] = &st.read;
    classes[2] = &st.write;
    classes[3] = &st.sync;
    classes[4] = &st.truncate;
    memset(out, 0, sizeof(*out));
    for (i = 0u; i < 5u; ++i) {
        out->stalls[i] = classes[i]->stalls;
        out->max_us[i] = classes[i]->max_us;
        out->last_us[i] = classes[i]->last_us;
        out->total_ops += classes[i]->ops;
    }
    out->card_removals = st.card_removals;
    out->no_card_events = st.no_card_events;
    out->out_of_space = st.out_of_space;
    {
        /* True completion order: the driver stamps ONLY the latest
         * completed class; out->last_us[] already holds the vdog_sd
         * core's per-class last_us, so the reported duration is the
         * core's whole-op value for that class (never a single driver
         * sub-call). No stamp yet: keep the previous class (0). */
        uint32_t stamp_cls = 0u;
        if (vdog_sd_idf_last_completed(&stamp_cls) && stamp_cls < 5u) {
            c->sd_last_class = stamp_cls;
        }
        out->last_class = c->sd_last_class;
    }
    return VDOG_OK;
}

static int rec_indicate(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    vdog_sup_snapshot_t snap;
    if (!c->ind_ready) {
        return VDOG_OK;
    }
    if (vdog_sup_snapshot(&c->sup, &snap) != VDOG_OK) {
        return VDOG_OK;
    }
    return hk_ind_update(ctx, &snap);
}

static int rec_qualified(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    return vdog_sd_state(&c->sd_idf.core) == VDOG_SD_QUALIFIED;
}

static int rec_on_append_outcome(void *ctx, int rc, uint8_t cut)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    if (cut != 0u) {
        if (vdog_segment_state(&c->seg) == VDOG_SEGMENT_ACTIVE) {
            hk_pruner_set_active_begin(c);
        } else {
            c->pruner_generation += 1u;
            (void)vdog_pruner_set_active(&c->pruner, NULL,
                                         c->pruner_generation);
        }
    }
    (void)rc;
    return VDOG_OK;
}

static int rec_shutdown_capture(vdog_recorder_idf_ctx_t *c);

static int rec_on_fault(void *ctx, int rc)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    c->last_error = rc;
    /* Ordinary faults count in telemetry too (startup faults set the
     * shadow separately). Pruner -144 is already counted by the pump. */
    if (rc != VDOG_ERR_PRUNER_NO_EVICTABLE) {
        if (rec_telem_take(c)) {
            c->rec.tel.fault_latches += 1u;
            rec_telem_give(c);
        }
    }
    if (c->sup.magic == VDOG_SUP_MAGIC) {
        /* NO_CARD check first, before any SD_IO mapping. */
        if (vdog_sd_state(&c->sd_idf.core) == VDOG_SD_NO_CARD ||
            rc == VDOG_ERR_SD_NO_CARD) {
            /* R4-01: a fault-driven removal also cancels a
             * deferred insertion. */
            c->writer_card_inserted_pending = 0u;
            /* Exact ordered card-removal sequence: capture stop
             * (sticky on capture-mutex timeout, Round 4 B2),
             * supervisor, then SD notify. */
            (void)rec_shutdown_capture(c);
            (void)vdog_sup_on_card_removed(&c->sup);
            (void)vdog_sd_idf_notify_card_removed(&c->sd_idf);
        } else if (rc == VDOG_ERR_PRUNER_NO_EVICTABLE) {
            (void)vdog_sup_request_fault(&c->sup,
                                         VDOG_SUP_FAULT_NO_EVICTABLE);
        } else if (rc < 0) {
            (void)vdog_sup_request_fault(&c->sup, VDOG_SUP_FAULT_SD_IO);
        }
    }
    return VDOG_OK;
}

static int rec_pruner_run(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    return vdog_pruner_run(&c->pruner, &c->pruner_report);
}

static int rec_cap_lock(void *ctx)
{
    return rec_cap_take((vdog_recorder_idf_ctx_t *)ctx);
}
static void rec_cap_unlock(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    rec_cap_give(c);
    /* Wake the Producer: a release (or any unlock) may free pool
     * capacity or change recording eligibility. */
    rec_notify_task(c->producer_task);
}
/* Fail-closed capture shutdown. Returns 1 when the capture was
 * drained under the mutex; 0 when the mutex timed out and no
 * vdog_capture_t state was touched. */
static int rec_shutdown_capture(vdog_recorder_idf_ctx_t *c)
{
    (void)esp_task_wdt_reset();
    /* Round 4 B2: clear eligibility immediately under telem_mutex,
     * before any capture-mutex attempt. */
    rec_set_allowed(c, 0u);
    if (!rec_cap_take(c)) {
        /* Sticky: recording stays set and teardown is retried at the
         * top of subsequent Writer steps until the shutdown lands. */
        c->camera_stop_pending = 1u;
        (void)esp_task_wdt_reset();
        return 0;
    }
    /* B2: release any stranded pending frame through the same
     * commit helper as the top-of-pump retry, so its deferred
     * outcome commits exactly once, drain/count queued frames,
     * then FULL camera shutdown under capture_mutex and clear
     * lifecycle flags so init_once + start recover cleanly. */
    if (c->rec.pending_release_valid) {
        (void)vdog_rec_commit_pending_release(&c->rec, &c->cam.cap);
    }
    /* Round 10: fold the final capture counters under the held
     * capture_mutex, before capture/camera teardown and before the
     * first post-stop publication. A pump whose release retry and
     * capture-metrics refresh both timed out left tel.enqueued
     * stale, so publishing the just-committed drop_on_flush would
     * break the writer invariant (enqueued < drop_on_flush). */
    {
        vdog_capture_metrics_t m;
        if (vdog_capture_metrics(&c->cam.cap, &m) == VDOG_OK) {
            (void)vdog_rec_fold_capture_metrics(&c->rec, &m);
        }
    }
    (void)vdog_rec_note_shutdown(&c->rec, &c->cam.cap);
    (void)vdog_capture_shutdown(&c->cam.cap);
    (void)vdog_camera_shutdown(&c->cam);
    c->camera_started = 0u;
    c->camera_inited = 0u;
    c->recording = 0u;
    c->camera_stop_pending = 0u;
    rec_cap_give(c);
    rec_notify_task(c->producer_task);
    (void)esp_task_wdt_reset();
    return 1;
}

static int rec_segment_begin(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    int rc;
    if (c->sup.magic != VDOG_SUP_MAGIC ||
        rec_sup_state(c) != SUP_RECORDING) {
        return VDOG_ERR_SUP_STATE;
    }
    rc = hk_segment_begin(c);
    if (rc == VDOG_ERR_SEG_NO_HEADROOM) {
        c->rec.pruner_pending = 1u;
    }
    return rc;
}
static int rec_card_removed(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    /* R4-01: a removal cancels any deferred insertion. */
    c->writer_card_inserted_pending = 0u;
    /* recording clears only when the capture stop succeeds. */
    (void)rec_shutdown_capture(c);
    /* Supervisor FIRST (abort/drain/pruner notify), then SD notify. */
    if (c->sup.magic == VDOG_SUP_MAGIC) {
        (void)vdog_sup_on_card_removed(&c->sup);
    }
    (void)vdog_sd_idf_notify_card_removed(&c->sd_idf);
    return VDOG_OK;
}
static int rec_card_inserted(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    /* Round 11: a duplicate CARD_INSERTED while recording is
     * refused by the supervisor (not STORAGE_FAULT/FULL). Do not
     * clear recording/salvage state until the supervisor actually
     * accepts the insertion; clearing first would make the Writer
     * re-start the already-running camera and latch CAM_INIT. */
    if (c->sup.magic == VDOG_SUP_MAGIC) {
        /* R4-01: guard before entry. If this iteration's grant is
         * already spent, do not invoke sup_run; defer the insertion
         * to the next iteration, after an intervening TWDT feed.
         * Otherwise mark the grant BEFORE the call, unconditionally:
         * a BUDGET park or SD_IO latch returns non-OK and must still
         * consume the grant (the old post-hoc VDOG_OK state-change
         * check missed exactly those returns). */
        if (c->writer_recovery_grant_used) {
            c->writer_card_inserted_pending = 1u;
            return VDOG_OK;
        }
        c->writer_card_inserted_pending = 0u;
        c->writer_recovery_grant_used = 1u;
        if (vdog_sup_on_card_inserted(&c->sup) != VDOG_OK) {
            return VDOG_OK;
        }
    }
    c->recording = 0u;
    c->salvage_initialized = 0u;
    return VDOG_OK;
}
static int rec_shutdown_request(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    /* R4-01: shutdown cancels any deferred insertion. */
    c->writer_card_inserted_pending = 0u;
    (void)rec_shutdown_capture(c);
    if (c->sup.magic == VDOG_SUP_MAGIC) {
        (void)vdog_sup_request_shutdown(&c->sup, 0);
    }
    return VDOG_OK;
}
static uint64_t rec_pool_waits(void *ctx)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)ctx;
    uint64_t v;
    if (rec_telem_take(c)) {
        v = c->shared_pool_waits;
        rec_telem_give(c);
        return v;
    }
    return 0u; /* fail closed: never read unlocked */
}
static uint64_t rec_recovery_attempts(void *ctx)
{
    vdog_sup_metrics_t m;
    if (vdog_sup_metrics(&((vdog_recorder_idf_ctx_t *)ctx)->sup, &m) == VDOG_OK) {
        return m.cam_recovery_attempts + m.init_retries;
    }
    return 0u;
}

static void build_rec_probes(vdog_recorder_idf_ctx_t *c)
{
    memset(&c->rec_probes, 0, sizeof(c->rec_probes));
    c->rec_probes.heap_probe = rec_heap_probe;
    c->rec_probes.heap_ctx = c;
    c->rec_probes.stack_probe = rec_stack_probe;
    c->rec_probes.stack_ctx = c;
    c->rec_probes.heartbeat = rec_heartbeat;
    c->rec_probes.heartbeat_ctx = c;
    c->rec_probes.command_pop = rec_command_pop;
    c->rec_probes.command_ctx = c;
    c->rec_probes.sup_tick = rec_sup_tick;
    c->rec_probes.sup_ctx = c;
    c->rec_probes.drain = rec_drain;
    c->rec_probes.drain_ctx = c;
    c->rec_probes.sd_stats = rec_sd_stats;
    c->rec_probes.sd_stats_ctx = c;
    c->rec_probes.indicate = rec_indicate;
    c->rec_probes.indicate_ctx = c;
    c->rec_probes.sd_is_qualified = rec_qualified;
    c->rec_probes.sd_qualified_ctx = c;
    c->rec_probes.on_append_outcome = rec_on_append_outcome;
    c->rec_probes.on_append_ctx = c;
    c->rec_probes.on_fault = rec_on_fault;
    c->rec_probes.on_fault_ctx = c;
    c->rec_probes.pruner_run = rec_pruner_run;
    c->rec_probes.pruner_ctx = c;
    c->rec_probes.segment_begin = rec_segment_begin;
    c->rec_probes.segment_begin_ctx = c;
    c->rec_probes.capture_lock = rec_cap_lock;
    c->rec_probes.capture_lock_ctx = c;
    c->rec_probes.capture_unlock = rec_cap_unlock;
    c->rec_probes.capture_unlock_ctx = c;
    c->rec_probes.card_removed = rec_card_removed;
    c->rec_probes.card_removed_ctx = c;
    c->rec_probes.card_inserted = rec_card_inserted;
    c->rec_probes.card_inserted_ctx = c;
    c->rec_probes.shutdown_request = rec_shutdown_request;
    c->rec_probes.shutdown_ctx = c;
    c->rec_probes.pool_waits = rec_pool_waits;
    c->rec_probes.pool_waits_ctx = c;
    c->rec_probes.recovery_attempts = rec_recovery_attempts;
    c->rec_probes.recovery_ctx = c;
}

/* ---- single-step Producer / Writer ----
 * Single-writer isolation (B3): Producer NEVER calls
 * vdog_sup_snapshot / supervisor or storage hooks. It reads only
 * recording_allowed (Writer-published under telemetry_mutex) and
 * touches cam only under capture_mutex. */
int vdog_recorder_idf_producer_step(vdog_recorder_idf_ctx_t *c)
{
    int step_rc;
    (void)esp_task_wdt_reset();
    if (c == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Round 4 B3: eligibility comes ONLY from the Writer-published
     * recording_allowed flag under telemetry_mutex; the plain
     * Writer-owned recording byte is never read here. */
    if (!c->tasks_ready || !rec_allowed_read(c)) {
        rec_wait_notify(c->producer_task);
        (void)esp_task_wdt_reset();
        return VDOG_OK;
    }
    if (!rec_cap_take(c)) {
        rec_wait_notify(c->producer_task);
        (void)esp_task_wdt_reset();
        return VDOG_OK;
    }
    (void)esp_task_wdt_reset();
    if (c->cam.cap.queue_len + c->cam.cap.held_len >=
        VDOG_CAPTURE_POOL_SIZE) {
        rec_cap_give(c);
        /* H4: increment shared counter ONLY when telem lock held. */
        if (rec_telem_take(c)) {
            c->shared_pool_waits += 1u;
            rec_telem_give(c);
        }
        rec_wait_notify(c->producer_task);
        (void)esp_task_wdt_reset();
        return VDOG_OK;
    }
    /* Recheck eligibility (Writer-published flag only). */
    if (!rec_allowed_read(c)) {
        rec_cap_give(c);
        rec_wait_notify(c->producer_task);
        (void)esp_task_wdt_reset();
        return VDOG_OK;
    }
    step_rc = vdog_camera_step(&c->cam);
    rec_cap_give(c);
    (void)esp_task_wdt_reset();
    if (step_rc == (int)VDOG_CAPTURE_ENQUEUED && rec_allowed_read(c)) {
        rec_notify_task(c->writer_task);
    } else if (!rec_allowed_read(c)) {
        rec_notify_task(c->writer_task);
    }
    vTaskDelay(1u);
    (void)esp_task_wdt_reset();
    return VDOG_OK;
}

/* H4/M11: Writer-only telemetry publication. Builds a coherent
 * local snapshot, folds shared_pool_waits and live supervisor
 * state/fault, then publishes under telemetry_mutex; fail closed
 * (skip publish) on timeout. */
static void rec_publish_telemetry(vdog_recorder_idf_ctx_t *c)
{
    vdog_rec_telemetry_t local_snap;
    vdog_sup_snapshot_t snap;
    vdog_sup_metrics_t sm;
    if (vdog_rec_snapshot(&c->rec, &local_snap) != VDOG_OK) {
        return;
    }
    /* Writer-owned supervisor fold first: the monotonic fault
     * cumulative and retained boot error are recorded even when
     * this publication is then skipped on a telemetry timeout
     * (Round 4 M11), so the next successful publish cannot lose
     * them. */
    if (c->sup.magic == VDOG_SUP_MAGIC &&
        vdog_sup_snapshot(&c->sup, &snap) == VDOG_OK) {
        int err = 0;
        local_snap.sup_state = (uint8_t)snap.state;
        local_snap.sup_fault = (uint8_t)snap.fault_code;
        if (vdog_sup_metrics(&c->sup, &sm) == VDOG_OK) {
            if (sm.faults_latched > c->sup_fault_cumulative) {
                c->sup_fault_cumulative = sm.faults_latched;
            }
            if (sm.faults_latched > c->last_sup_fault_latches) {
                c->last_sup_fault_latches = sm.faults_latched;
            }
        }
        if (vdog_sup_error(&c->sup, &err) == VDOG_OK && err != 0 &&
            snap.state == SUP_FAULT &&
            snap.fault_code == (uint8_t)VDOG_SUP_FAULT_BOOT_INIT) {
            c->boot_err = err;
        }
    }
    if (c->sup_fault_cumulative > local_snap.fault_latches) {
        local_snap.fault_latches = c->sup_fault_cumulative;
    }
    if (c->boot_err != 0) {
        local_snap.last_boot_err = c->boot_err;
    }
    /* Round 4 H4: take telem_mutex FIRST for the shared 64-bit
     * counter, read shared_pool_waits inside the critical section,
     * fold it into local_snap, publish, then release. */
    if (!rec_telem_take(c)) {
        return; /* fail closed: never read or publish unlocked */
    }
    local_snap.pool_waits = c->shared_pool_waits;
    if (c->sup_fault_cumulative > local_snap.fault_latches) {
        local_snap.fault_latches = c->sup_fault_cumulative;
    }
    if (c->boot_err != 0) {
        local_snap.last_boot_err = c->boot_err;
    }
    c->published_telemetry = local_snap;
    c->published_valid = 1u;
    rec_telem_give(c);
}

int vdog_recorder_idf_writer_step(vdog_recorder_idf_ctx_t *c)
{
    uint64_t now_us = 0u;
    uint8_t did = 0u;
    vdog_sup_state_t state;
    if (c == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* R3: fresh recovery-grant budget for this Writer iteration. */
    c->writer_recovery_grant_used = 0u;
    c->writer_sup_tick_suppressed = 0u;
    (void)esp_task_wdt_reset();
    if (!c->tasks_ready) {
        rec_wait_notify(c->writer_task);
        (void)esp_task_wdt_reset();
        return VDOG_OK;
    }
    /* Round 4 B2: retry a sticky camera stop at the top of every
     * Writer step, before boot/pump work. */
    if (c->camera_stop_pending) {
        (void)rec_shutdown_capture(c);
    }
    if (!c->recording &&
        (rec_sup_state(c) == SUP_BOOTING ||
         rec_sup_state(c) == SUP_RECOVERING)) {
        /* R3-01/R3-02: drain queued commands BEFORE any recovery
         * grant in this iteration, with the pump's sup_tick
         * suppressed. process_commands therefore services queued
         * shutdown/card-removal cancellations (and a slow pruner
         * command, whose elapsed time can no longer consume the
         * fresh 250 ms backoff and re-arm a second grant) before
         * sup_boot can resume a due deadline, and a card
         * reinsertion in the same drain is the iteration's single
         * grant. Only when no grant ran and the supervisor is
         * still booting/recovering may sup_boot grant once; the
         * post-grant tail returns to the Writer loop, feeding the
         * TWDT before the next iteration can grant again. A
         * pre-deadline drain is a genuine stall: sup_boot grants
         * nothing and the deadline is preserved. */
        c->writer_sup_tick_suppressed = 1u;
        (void)vdog_supervisor_idf_now_us(NULL, &now_us);
        (void)vdog_rec_pump(&c->rec, &c->cam.cap, &c->seg, now_us, &did);
        c->writer_sup_tick_suppressed = 0u;
        /* R4-01: a deferred insertion carried from the previous
         * iteration is this iteration's grant, ahead of any boot
         * resume. It is a no-op while the grant is spent, so one
         * recorded in this drain waits for the next iteration. */
        if (!c->writer_recovery_grant_used && !c->recording &&
            c->writer_card_inserted_pending) {
            rec_execute_deferred_card_inserted(c);
        } else if (!c->writer_recovery_grant_used && !c->recording &&
                   (rec_sup_state(c) == SUP_BOOTING ||
                    rec_sup_state(c) == SUP_RECOVERING)) {
            /* Mark BEFORE sup_boot, unconditionally: a BUDGET park
             * or SD_IO latch returns non-OK and must still consume
             * the grant. */
            c->writer_recovery_grant_used = 1u;
            (void)vdog_sup_boot(&c->sup);
        }
        /* Parked, stalled, cancelled or latched: the drain above
         * already ran the pump, so publish/feed and return. Only
         * a completed boot (SUP_RECORDING) falls through to the
         * pump below for camera start and frame work; the tick
         * there is a no-op in RECORDING. */
        if (rec_sup_state(c) != SUP_RECORDING) {
            rec_publish_allowed(c);
            rec_publish_telemetry(c);
            (void)rec_indicate(c);
            (void)esp_task_wdt_reset();
            if (!did) {
                rec_wait_notify(c->writer_task);
            }
            (void)esp_task_wdt_reset();
            return VDOG_OK;
        }
    }
    (void)vdog_supervisor_idf_now_us(NULL, &now_us);
    (void)vdog_rec_pump(&c->rec, &c->cam.cap, &c->seg, now_us, &did);
    (void)esp_task_wdt_reset();
    state = rec_sup_state(c);
    if (state == SUP_RECORDING && !c->recording) {
        int start_rc;
        /* Round 4 B2: a recovery that skipped camera re-init (e.g.
         * SUP_STORAGE_FULL -> SUP_RECORDING via segment_begin after
         * a full shutdown) must init FIRST, then start. hk_cam_init
         * takes capture_mutex internally, so it runs unlocked here. */
        if (c->camera_started == 0u && c->camera_inited == 0u) {
            int init_rc = hk_cam_init(c);
            if (init_rc != VDOG_OK) {
                c->camera_started = 0u;
                c->recording = 0u;
                if (c->sup.magic == VDOG_SUP_MAGIC) {
                    (void)vdog_sup_request_fault(&c->sup,
                                                 VDOG_SUP_FAULT_CAM_INIT);
                }
                rec_publish_allowed(c);
                rec_publish_telemetry(c);
                (void)rec_indicate(c);
                (void)esp_task_wdt_reset();
                return VDOG_OK;
            }
        }
        if (!rec_cap_take(c)) {
            rec_publish_allowed(c);
            rec_publish_telemetry(c);
            (void)rec_indicate(c);
            (void)esp_task_wdt_reset();
            if (!did) {
                rec_wait_notify(c->writer_task);
            }
            (void)esp_task_wdt_reset();
            return VDOG_OK;
        }
        start_rc = vdog_camera_start(&c->cam);
        if (start_rc == VDOG_OK) {
            c->camera_started = 1u;
        } else {
            c->camera_started = 0u;
        }
        rec_cap_give(c);
        if (start_rc == VDOG_OK) {
            c->recording = 1u;
            rec_notify_task(c->producer_task);
        } else {
            c->recording = 0u;
            if (c->sup.magic == VDOG_SUP_MAGIC) {
                (void)vdog_sup_request_fault(&c->sup,
                                             VDOG_SUP_FAULT_CAM_INIT);
            }
        }
    } else if (c->recording && state != SUP_RECORDING) {
        /* Recoverable stop: full camera shutdown via
         * rec_shutdown_capture (B2), not a terminal shutdown.
         * recording clears only on shutdown success. */
        (void)rec_shutdown_capture(c);
        rec_notify_task(c->producer_task);
    }
    rec_publish_allowed(c);
    rec_publish_telemetry(c);
    (void)rec_indicate(c);
    (void)esp_task_wdt_reset();
    if (!did) {
        rec_wait_notify(c->writer_task);
    }
    (void)esp_task_wdt_reset();
    return VDOG_OK;
}

static void writer_task(void *arg)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)arg;
    (void)esp_task_wdt_add(NULL);
    for (;;) {
        (void)vdog_recorder_idf_writer_step(c);
#ifndef ESP_PLATFORM
        if (c->host_task_stop_after_one) {
            break;
        }
#endif
    }
}

static void producer_task(void *arg)
{
    vdog_recorder_idf_ctx_t *c = (vdog_recorder_idf_ctx_t *)arg;
    (void)esp_task_wdt_add(NULL);
    for (;;) {
        (void)vdog_recorder_idf_producer_step(c);
#ifndef ESP_PLATFORM
        if (c->host_task_stop_after_one) {
            break;
        }
#endif
    }
}

static void rec_startup_fail(int err)
{
    s_ctx.startup_failed = 1u;
    s_ctx.startup_error = err;
    s_ctx.last_error = err;
    s_ctx.tasks_ready = 0u;
    s_ctx.started = 0u;
    memset(&s_ctx.tel_shadow, 0, sizeof(s_ctx.tel_shadow));
    s_ctx.tel_shadow.fault_latches = 1u;
    /* M10: startup failure is identifiable as BOOT_INIT with the
     * exact negative error, never a bare zero snapshot. */
    s_ctx.tel_shadow.sup_state = (uint8_t)SUP_FAULT;
    s_ctx.tel_shadow.sup_fault = (uint8_t)VDOG_SUP_FAULT_BOOT_INIT;
    s_ctx.tel_shadow.last_boot_err = err;
}
static void rec_unclaim_sd(void)
{
    (void)vdog_sd_idf_shutdown(&s_ctx.sd_idf);
    s_ctx.sd_idf.setup_done = 0u;
}
/* B-01: unsubscribe from the task watchdog BEFORE deleting a
 * task. A task that subscribed via esp_task_wdt_add() in its
 * entry point must not be deleted while still subscribed. */
static void rec_delete_task(void *handle)
{
    if (handle != NULL) {
        (void)esp_task_wdt_delete((TaskHandle_t)handle);
        (void)vTaskDelete((TaskHandle_t)handle);
    }
}

static void rec_teardown_handles(void)
{
    if (s_ctx.writer_task != NULL) {
        rec_delete_task(s_ctx.writer_task);
    }
    if (s_ctx.producer_task != NULL) {
        rec_delete_task(s_ctx.producer_task);
    }
#ifdef ESP_PLATFORM
    if (s_ctx.capture_mutex != NULL) {
        (void)vSemaphoreDelete((SemaphoreHandle_t)s_ctx.capture_mutex);
    }
    if (s_ctx.telemetry_mutex != NULL) {
        (void)vSemaphoreDelete((SemaphoreHandle_t)s_ctx.telemetry_mutex);
    }
    if (s_ctx.cmd_queue != NULL) {
        (void)vQueueDelete((QueueHandle_t)s_ctx.cmd_queue);
    }
#endif
    s_ctx.writer_task = NULL;
    s_ctx.producer_task = NULL;
    s_ctx.capture_mutex = NULL;
    s_ctx.telemetry_mutex = NULL;
    s_ctx.cmd_queue = NULL;
    s_ctx.tasks_ready = 0u;
}

int vdog_recorder_idf_start(void)
{
    vdog_settings_backend_t bk;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t sup_cfg;
    vdog_rec_cfg_t rec_cfg;
    vdog_led_adapter_t led;
    vdog_button_adapter_t button;
    int rc;
    /* Once-only startup guard BEFORE any nvs_flash_init() call. */
    if (s_ctx.started) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (s_ctx.startup_failed) {
        return s_ctx.startup_error;
    }
#ifdef ESP_PLATFORM
    {
        esp_err_t nvs_rc = nvs_flash_init();
        if (nvs_rc != 0) {
            rec_startup_fail(VDOG_ERR_SETTINGS_BACKEND);
            return VDOG_ERR_SETTINGS_BACKEND;
        }
    }
#else
    {
        int nvs_rc = nvs_flash_init();
        if (nvs_rc != 0) {
            rec_startup_fail(VDOG_ERR_SETTINGS_BACKEND);
            return VDOG_ERR_SETTINGS_BACKEND;
        }
    }
#endif
    s_ctx.nvs_ok = 1u;
    memset(&bk, 0, sizeof(bk));
    bk.load = dummy_backend_load;
    bk.store = dummy_backend_store;
    bk.erase = dummy_backend_erase;
    bk.commit = dummy_backend_commit;
    (void)vdog_settings_init(&s_ctx.settings, &bk);
    rc = vdog_sd_idf_setup(&s_ctx.sd_idf);
    if (rc != VDOG_OK) {
        rec_startup_fail(rc);
        return rc;
    }
    rc = vdog_sd_idf_setup_prefix(&s_ctx.sd_idf,
                                  VDOG_REC_IDF_STORAGE_PREFIX);
    if (rc != VDOG_OK) {
        rec_startup_fail(rc);
        return rc;
    }
    rc = vdog_supervisor_idf_bind(&s_ctx.sd_idf);
    if (rc != VDOG_OK) {
        rec_startup_fail(rc);
        return rc;
    }
    rc = vdog_recorder_idf_device_id(s_ctx.device_id);
    if (rc != VDOG_OK) {
        rec_startup_fail(rc);
        return rc;
    }
    memset(&led, 0, sizeof(led));
    led.begin_effect = vdog_supervisor_idf_led_begin;
    led.pad_write = vdog_supervisor_idf_led_write;
    led.end_effect = vdog_supervisor_idf_led_end;
    led.ctx = NULL;
    memset(&button, 0, sizeof(button));
    button.poll = vdog_supervisor_idf_button_poll;
    button.ctx = NULL;
    if (vdog_indication_init(&s_ctx.ind, &led, &button, 20000ull,
                             1000000ull) == VDOG_OK) {
        s_ctx.ind_ready = 1u;
    }
    rc = vdog_recorder_idf_build_hooks(&s_ctx, &hooks);
    if (rc != VDOG_OK) {
        rec_startup_fail(rc);
        return rc;
    }
    memset(&sup_cfg, 0, sizeof(sup_cfg));
    sup_cfg.max_step_retries = 3u;
    sup_cfg.retry_backoff_us = 250000ull;
    sup_cfg.cam_max_retries = 3u;
    sup_cfg.cam_recovery_period_us = 1000000ull;
    sup_cfg.salvage_max_passes = 64u; /* 64 x 1 MiB bounded passes */
    sup_cfg.low_power_mv = 0u;
    rc = vdog_supervisor_init(&s_ctx.sup, &hooks, &sup_cfg);
    if (rc != VDOG_OK) {
        rec_startup_fail(rc);
        return rc;
    }
    memset(&rec_cfg, 0, sizeof(rec_cfg));
    rec_cfg.queue_capacity = 1u;
    rec_cfg.wait_ms = VDOG_REC_IDF_WAIT_MS;
    rec_cfg.sync_period_us = 1000000u;
    build_rec_probes(&s_ctx);
    rc = vdog_recorder_init(&s_ctx.rec, &rec_cfg, &s_ctx.rec_probes);
    if (rc != VDOG_OK) {
        rec_startup_fail(rc);
        return rc;
    }
    s_ctx.capture_mutex = xSemaphoreCreateMutex();
    s_ctx.telemetry_mutex = xSemaphoreCreateMutex();
    s_ctx.cmd_queue = xQueueCreate(VDOG_REC_IDF_CMD_DEPTH,
                                   sizeof(vdog_rec_command_t));
    if (s_ctx.capture_mutex == NULL || s_ctx.telemetry_mutex == NULL ||
        s_ctx.cmd_queue == NULL) {
        rec_teardown_handles();
        rec_unclaim_sd();
        rec_startup_fail(VDOG_ERR_INVALID_ARG);
        return VDOG_ERR_INVALID_ARG;
    }
    s_ctx.writer_prio = VDOG_REC_IDF_WRITER_PRIO;
    s_ctx.writer_stack = VDOG_REC_IDF_WRITER_STACK;
    s_ctx.producer_prio = VDOG_REC_IDF_PRODUCER_PRIO;
    s_ctx.producer_stack = VDOG_REC_IDF_PRODUCER_STACK;
    {
        /* B-01: create both tasks into locals and register them
         * in s_ctx only after BOTH succeed. On Producer failure
         * the Writer is unsubscribed from the TWDT and deleted
         * via its local handle (rec_teardown_handles would see
         * no registered task and skip it). */
        TaskHandle_t writer_handle = NULL;
        TaskHandle_t producer_handle = NULL;
        if (xTaskCreate(writer_task, "writer", VDOG_REC_IDF_WRITER_STACK,
                        &s_ctx, VDOG_REC_IDF_WRITER_PRIO,
                        &writer_handle) != pdTRUE) {
            rec_teardown_handles();
            rec_unclaim_sd();
            rec_startup_fail(VDOG_ERR_INVALID_ARG);
            return VDOG_ERR_INVALID_ARG;
        }
        if (xTaskCreate(producer_task, "producer",
                        VDOG_REC_IDF_PRODUCER_STACK, &s_ctx,
                        VDOG_REC_IDF_PRODUCER_PRIO,
                        &producer_handle) != pdTRUE) {
            rec_delete_task(writer_handle);
            rec_teardown_handles();
            rec_unclaim_sd();
            rec_startup_fail(VDOG_ERR_INVALID_ARG);
            return VDOG_ERR_INVALID_ARG;
        }
        s_ctx.writer_task = writer_handle;
        s_ctx.producer_task = producer_handle;
    }
    /* Round 4 H4: publish an initial coherent snapshot under
     * telemetry_mutex BEFORE releasing the task startup barrier,
     * so snapshot() never falls back to live recorder state. */
    rec_publish_telemetry(&s_ctx);
    s_ctx.tasks_ready = 1u;
    s_ctx.started = 1u;
    return VDOG_OK;
}

int vdog_recorder_idf_command(vdog_rec_idf_cmd_t cmd)
{
    vdog_rec_command_t item;
    if (!s_ctx.started || s_ctx.cmd_queue == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    item.kind = (uint32_t)cmd;
    item.arg = 0u;
    if (xQueueSend(s_ctx.cmd_queue, &item, 0) != pdTRUE) {
        return VDOG_ERR_INVALID_ARG;
    }
    rec_notify_task(s_ctx.writer_task);
    return VDOG_OK;
}

int vdog_recorder_idf_snapshot(vdog_rec_telemetry_t *out)
{
    if (out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (s_ctx.startup_failed) {
        *out = s_ctx.tel_shadow;
        return VDOG_OK;
    }
    if (!s_ctx.started) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (s_ctx.telemetry_mutex != NULL) {
        if (xSemaphoreTake((SemaphoreHandle_t)s_ctx.telemetry_mutex,
                           rec_wait_ticks(10u)) != pdTRUE) {
            /* Fail closed: never copy an unlocked snapshot. */
            return -1; /* VDOG_ERR_TIMEOUT / VDOG_ERR_INVALID_ARG */
        }
    }
    {
        /* Round 4 H4: only the published snapshot, under
         * telemetry_mutex. No unlocked live-recorder fallback. */
        if (!s_ctx.published_valid) {
            if (s_ctx.telemetry_mutex != NULL) {
                (void)xSemaphoreGive((SemaphoreHandle_t)s_ctx.telemetry_mutex);
            }
            return VDOG_ERR_INVALID_ARG;
        }
        *out = s_ctx.published_telemetry;
        if (s_ctx.telemetry_mutex != NULL) {
            (void)xSemaphoreGive((SemaphoreHandle_t)s_ctx.telemetry_mutex);
        }
        return VDOG_OK;
    }
}
