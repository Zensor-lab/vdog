/*
 * vdog ESP-IDF camera adapter — implementation (package 1.3, plan A3).
 *
 * Configuration assembly + lifecycle plumbing ONLY; every decision (JPEG
 * bounds, queue, timestamp ties, counters, sensor acceptance, pin claim
 * gate) is made by the portable core over the vdog_capture_driver_t
 * vtable implemented here. Part A wires NO call site: this file compiles
 * and links, and nothing in the boot path calls it (see header banner).
 */
#include <stddef.h>
#include <string.h>

#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "vdog_camera_idf.h"

/* Two-buffer PSRAM starting point: exactly what the portable core
 * documents as the driver pool contract. */
#define CAMERA_DRIVER_FB_COUNT ((size_t)VDOG_CAPTURE_POOL_SIZE)

/* Baseline JPEG quality for the qualified profiles (lower = better;
 * documented starting point, tuned only in the gated device session). */
#define CAMERA_JPEG_QUALITY 12

static camera_config_t assemble_config(const vdog_capture_pin_map_t *map,
                                       vdog_sensor_profile_t profile,
                                       uint32_t jpeg_quality)
{
    camera_config_t cfg;

    memset(&cfg, 0, sizeof(cfg));
    /* Reviewed PROVISIONAL map (already claim-gated by the caller).
     * PWDN/RESET are -1 on this module — verified by the pin-map check. */
    cfg.pin_pwdn = map->pwdn;
    cfg.pin_reset = map->reset;
    cfg.pin_xclk = map->xclk;
    cfg.pin_sccb_sda = map->sccb_sda;
    cfg.pin_sccb_scl = map->sccb_scl;
    cfg.pin_d7 = map->y9;   /* Y9 = D7 ... Y2 = D0 (pin-map.csv order) */
    cfg.pin_d6 = map->y8;
    cfg.pin_d5 = map->y7;
    cfg.pin_d4 = map->y6;
    cfg.pin_d3 = map->y5;
    cfg.pin_d2 = map->y4;
    cfg.pin_d1 = map->y3;
    cfg.pin_d0 = map->y2;
    cfg.pin_vsync = map->vsync;
    cfg.pin_href = map->href;
    cfg.pin_pclk = map->pclk;

    cfg.xclk_freq_hz = VDOG_CAMERA_XCLK_HZ;
    cfg.ledc_timer = LEDC_TIMER_0;
    cfg.ledc_channel = LEDC_CHANNEL_0;
    cfg.pixel_format = PIXFORMAT_JPEG;   /* media-v1 payload class only   */
    cfg.frame_size = (profile == VDOG_SENSOR_PROFILE_SVGA) ? FRAMESIZE_SVGA
                                                           : FRAMESIZE_VGA;
    cfg.jpeg_quality = (uint8_t)jpeg_quality;
    cfg.fb_count = CAMERA_DRIVER_FB_COUNT;      /* two-buffer start point  */
    cfg.fb_location = CAMERA_FB_IN_PSRAM;       /* 8 MB octal PSRAM        */
    cfg.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
    return cfg;
}

/* ---- portable vtable over the pinned frame source --------------------- */

static int cam_start(void *ctx)
{
    (void)ctx; /* the frame source starts with init; no separate action   */
    return VDOG_OK;
}

/* MEASURED PSRAM free bytes; 0 if the query is unavailable. */
static uint32_t psram_free_now(void)
{
    return (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
}

static int cam_stop(void *ctx)
{
    (void)ctx; /* teardown is vdog_camera_shutdown's single deinit call    */
    return VDOG_OK;
}

static int cam_acquire(void *ctx, vdog_capture_frame_t *out)
{
    vdog_camera_handle_t *h = (vdog_camera_handle_t *)ctx;
    camera_fb_t *fb;
    uint64_t t_us;

    fb = esp_camera_fb_get();
    if (fb == NULL) {
        return VDOG_ERR_CAMERA_STATE; /* pool exhaustion / not ready      */
    }
    h->fb_live++;                     /* measured outstanding-frame fact   */
    if (h->fb_live > h->fb_live_peak) {
        h->fb_live_peak = h->fb_live; /* allocator-side peak (measured)    */
    }
    t_us = (uint64_t)fb->timestamp.tv_sec * 1000000ull +
           (uint64_t)fb->timestamp.tv_usec;
    if (t_us == 0ull) {
        /* Driver left the acquisition timestamp unset: honest receive-
         * time fallback, counted — never presented as a driver stamp. */
        t_us = (uint64_t)esp_timer_get_time();
        h->ts_fallback_count++;
    }
    out->data = fb->buf;
    out->len = fb->len;
    out->t_us = t_us;
    out->token = fb;
    return VDOG_OK;
}

static void cam_release(void *ctx, const vdog_capture_frame_t *frame)
{
    vdog_camera_handle_t *h = (vdog_camera_handle_t *)ctx;

    if (frame != NULL && frame->token != NULL) {
        if (h->fb_live > 0u) {
            h->fb_live--;             /* measured: back in the pool        */
        }
        esp_camera_fb_return((camera_fb_t *)frame->token);
    }
}

/* Allocator facts (plan A2d, reviewer P2). The pinned 2.1.9 driver has
 * no allocator-stats API, so the adapter MEASURES what it can and never
 * invents numbers: fb_bytes is the PSRAM delta observed across
 * esp_camera_init (the frame pool allocated there, per buffer), and
 * fb_live is counted through the acquire/release boundary. The pool is
 * allocated at init and stays allocated between frames — so bytes_live
 * is the POOL's live footprint (always pool-size while up), NEVER a sum
 * of JPEG payload lengths (the driver hands out the same fixed buffers;
 * payload bytes are not allocations at all). */
static int cam_alloc_stats(void *ctx, vdog_capture_alloc_stats_t *out)
{
    vdog_camera_handle_t *h = (vdog_camera_handle_t *)ctx;
    uint64_t pool;

    if (!h->driver_ready) {           /* down or torn down: nothing is
                                       * allocated — report zeros, never a
                                       * stale snapshot of a freed pool   */
        out->bytes_live = 0u;
        out->bytes_peak = 0u;
        out->bytes_total = 0u;
        out->buffers_live = 0u;
        out->buffers_peak = 0u;
        out->buffers_total = 0u;
        return VDOG_OK;
    }
    pool = (uint64_t)h->fb_bytes * (uint64_t)CAMERA_DRIVER_FB_COUNT;
    out->bytes_live = pool;           /* fixed pool: allocated while up    */
    out->bytes_peak = pool;           /* pool is never reallocated between */
    out->bytes_total = pool;          /* frames (measured once at init)    */
    out->buffers_live = h->fb_live;   /* acquired-not-returned (measured)  */
    out->buffers_peak = h->fb_live_peak; /* measured high-water            */
    out->buffers_total = CAMERA_DRIVER_FB_COUNT; /* documented pool size   */
    return VDOG_OK;
}

/* The frame source is a PROCESS SINGLETON: claimed by vdog_camera_init and
 * released only when teardown has truly COMPLETED — including the deferred
 * window, where consumer frames are still outstanding. While claimed, ANY
 * init (same handle or a fresh one) is refused: a re-init would clear the
 * core's outstanding list and deinit the driver underneath a consumer
 * (reviewer P1, round 3). */
static vdog_capture_owner_t s_cam_owner = VDOG_CAPTURE_OWNER_FREE;

/* Deferred teardown (reviewer P1): esp_camera_deinit frees EVERY
 * framebuffer including consumer-held ones, so shutdown defers it while
 * frames are outstanding; the core re-enters here the moment the last
 * one returns. */
static void cam_all_returned(void *ctx)
{
    vdog_camera_handle_t *h = (vdog_camera_handle_t *)ctx;

    if (h->defer_deinit && vdog_capture_consumer_held(&h->cap) == 0u) {
        h->defer_deinit = 0u;
        h->driver_ready = 0u;
        h->fb_live = 0u;              /* the deinit freed EVERY buffer     */
        h->fb_bytes = 0u;
        (void)esp_camera_deinit();
        vdog_capture_owner_release(&s_cam_owner, h); /* re-init allowed    */
    }
}

static const vdog_capture_driver_t g_capture_driver = {
    cam_start, cam_stop, cam_acquire, cam_release,
    cam_alloc_stats, cam_all_returned,
};


/* ---- lifecycle --------------------------------------------------------- */

int vdog_camera_init(vdog_camera_handle_t *h,
                     const vdog_sensor_config_t *config,
                     const vdog_capture_pin_map_t *map,
                     uint8_t queue_capacity)
{
    camera_config_t cam_cfg;
    const char *why = NULL;
    esp_err_t err = ESP_FAIL;
    uint8_t attempt;
    int r;

    if (h == NULL || config == NULL || map == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Singleton claim BEFORE any frame-source mutation (reviewer P1): an
     * active session or a pending deferred teardown makes the frame source
     * un-claimable — neither a re-init of the owning handle nor a fresh
     * handle during the deferred window can slip through. The claim
     * failure path touches NOTHING (a deferred handle keeps its state).
     * EVERY failure path after the claim releases the ticket (reviewer P1,
     * round 4): a rejected config or pin map must not lock out corrected
     * retries. */
    if (vdog_capture_owner_claim(&s_cam_owner, h) != VDOG_OK) {
        return VDOG_ERR_CAMERA_OWNED;
    }
    /* ALL adapter-owned handle state is initialized BEFORE any callback
     * can observe it (reviewer P2, round 4): vdog_capture_init publishes
     * allocator facts through cam_alloc_stats, which reads driver_ready/
     * fb_live_peak, and start later reads defer_deinit — with caller-
     * allocated (never-zeroed) storage these must not be read first. */
    h->driver_ready = 0u;
    h->probed_ok = 0u;
    h->defer_deinit = 0u;
    h->sealed = 0u;
    h->fb_live = 0u;
    h->fb_live_peak = 0u;
    h->fb_bytes = 0u;
    h->init_attempts = 0u;
    h->ts_fallback_count = 0u;
    memset(&h->probed, 0, sizeof(h->probed));

    r = vdog_sensor_check_config(config);
    if (r != VDOG_OK) {
        vdog_capture_owner_release(&s_cam_owner, h);
        return r;
    }
    /* The claim gate runs BEFORE the frame source could touch any pin:
     * reviewed map only, roles exact, GPIO21/SD/straps/USB/mic excluded. */
    r = vdog_capture_check_pin_map(map, &why);
    if (r != VDOG_OK) {
        vdog_capture_owner_release(&s_cam_owner, h);
        return r;
    }
    r = vdog_capture_init(&h->cap, &g_capture_driver, h, config,
                          queue_capacity);
    if (r != VDOG_OK) {
        vdog_capture_owner_release(&s_cam_owner, h);
        return r;
    }
    h->config = *config;
    h->map = *map;

    cam_cfg = assemble_config(map, config->profile, CAMERA_JPEG_QUALITY);
    for (attempt = 1u; attempt <= VDOG_CAMERA_INIT_RETRY_MAX; ++attempt) {
        uint32_t before = psram_free_now();

        h->init_attempts = attempt;
        /* Deinit before every attempt (NULL-guarded in the pinned 2.1.9
         * driver): a failed esp_camera_init cleans itself up today, but
         * this keeps the retry safe against driver-internal residue on
         * any version. No backoff in Part A — the adapter is never called
         * from the boot path; Part B may add a fixed inter-attempt delay. */
        (void)esp_camera_deinit();
        err = esp_camera_init(&cam_cfg);
        if (err == ESP_OK) {
            /* MEASURED allocator fact: the PSRAM the frame pool took at
             * init is the driver's allocation — divided across the pool
             * it documents (fb_count). Never derived from the requested
             * frame size or payload lengths. */
            uint32_t after = psram_free_now();
            h->fb_bytes = (before > after)
                              ? (before - after) / CAMERA_DRIVER_FB_COUNT
                              : 0u;
            h->fb_live = 0u;
            h->fb_live_peak = 0u;
            h->driver_ready = 1u;
            (void)vdog_capture_refresh_alloc(&h->cap);
            /* allocator facts are published from the first query on —
             * never stale zeros after a successful init (reviewer P2) */
            return VDOG_OK;
        }
    }
    /* Retries exhausted: last-ditch deinit, then a clean failure that
     * keeps cap usable — shutdown-after-failed-init drains nothing (never
     * started) and is an idempotent VDOG_OK, not a lost driver pointer. */
    (void)esp_camera_deinit();
    h->driver_ready = 0u;
    h->probed_ok = 0u;
    h->fb_bytes = 0u;
    vdog_capture_owner_release(&s_cam_owner, h);
    return VDOG_ERR_CAMERA_INIT;
}

int vdog_camera_init_once(vdog_camera_handle_t *h,
                          const vdog_sensor_config_t *config,
                          const vdog_capture_pin_map_t *map,
                          uint8_t queue_capacity,
                          uint32_t jpeg_quality)
{
    camera_config_t cam_cfg;
    const char *why = NULL;
    esp_err_t err;
    int r;

    if (jpeg_quality < 1u || jpeg_quality > VDOG_CAMERA_IDF_MAX_JPEG_QUALITY) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (h == NULL || config == NULL || map == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (vdog_capture_owner_claim(&s_cam_owner, h) != VDOG_OK) {
        return VDOG_ERR_CAMERA_OWNED;
    }
    h->driver_ready = 0u;
    h->probed_ok = 0u;
    h->defer_deinit = 0u;
    h->sealed = 0u;
    h->fb_live = 0u;
    h->fb_live_peak = 0u;
    h->fb_bytes = 0u;
    h->init_attempts = 1u;
    h->ts_fallback_count = 0u;
    memset(&h->probed, 0, sizeof(h->probed));
    r = vdog_sensor_check_config(config);
    if (r != VDOG_OK) {
        vdog_capture_owner_release(&s_cam_owner, h);
        return r;
    }
    r = vdog_capture_check_pin_map(map, &why);
    if (r != VDOG_OK) {
        vdog_capture_owner_release(&s_cam_owner, h);
        return r;
    }
    r = vdog_capture_init(&h->cap, &g_capture_driver, h, config,
                          queue_capacity);
    if (r != VDOG_OK) {
        vdog_capture_owner_release(&s_cam_owner, h);
        return r;
    }
    h->config = *config;
    h->map = *map;
    cam_cfg = assemble_config(map, config->profile, jpeg_quality);
    {
        uint32_t before = psram_free_now();
        (void)esp_camera_deinit();
        err = esp_camera_init(&cam_cfg);
        if (err == ESP_OK) {
            uint32_t after = psram_free_now();
            h->fb_bytes = (before > after)
                              ? (before - after) / CAMERA_DRIVER_FB_COUNT
                              : 0u;
            h->fb_live = 0u;
            h->fb_live_peak = 0u;
            h->driver_ready = 1u;
            (void)vdog_capture_refresh_alloc(&h->cap);
            return VDOG_OK;
        }
    }
    (void)esp_camera_deinit();
    h->driver_ready = 0u;
    h->probed_ok = 0u;
    h->fb_bytes = 0u;
    vdog_capture_owner_release(&s_cam_owner, h);
    return VDOG_ERR_CAMERA_INIT;
}

int vdog_camera_probe_identity(vdog_camera_handle_t *h,
                               vdog_sensor_id_t *out,
                               int *compare_out)
{
    const sensor_t *sensor;
    vdog_sensor_id_t expected;
    int verdict;

    if (h == NULL || !h->driver_ready) {
        return VDOG_ERR_CAMERA_STATE;
    }
    sensor = esp_camera_sensor_get();
    if (sensor == NULL) {
        return VDOG_ERR_SENSOR_PROBE; /* probe failure: specific status    */
    }
    vdog_sensor_id_from_probe(sensor->id.PID, &h->probed);
    h->probed_ok = 1u;
    if (out != NULL) {
        *out = h->probed;
    }
    verdict = vdog_sensor_accept_probe(&h->probed);
    /* CONFIGURED expectation vs MEASURED probe — kept separate; a
     * CONFIGURED tag could never satisfy the acceptance above. */
    vdog_sensor_id_from_config(h->config.expected_kind, &expected);
    if (compare_out != NULL) {
        *compare_out = vdog_sensor_compare(&h->probed, &expected);
    }
    return verdict;
}

int vdog_camera_start(vdog_camera_handle_t *h)
{
    int r;

    if (h == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (!h->driver_ready) {
        return VDOG_ERR_CAMERA_STATE;
    }
    if (h->defer_deinit ||
        !vdog_capture_owner_holds(&s_cam_owner, h)) {
        return VDOG_ERR_CAMERA_OWNED; /* teardown pending, or this handle
                                       * does not own the singleton (P1)   */
    }
    /* Reviewer P2: a rejected probe (e.g. OV2640 -> UNQUALIFIED) or a
     * qualified kind contradicting the configured expectation must block
     * delivery, not just warn. MEASURED + qualified + matching or no
     * frames flow through this adapter. */
    r = vdog_capture_identity_gate(&h->probed, &h->config);
    if (r != VDOG_OK) {
        return r;
    }
    return vdog_capture_start(&h->cap);
}

int vdog_camera_step(vdog_camera_handle_t *h)
{
    if (h == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (h->sealed) {
        return VDOG_ERR_CAPTURE_SHUTDOWN; /* documented status after
                                           * teardown (reviewer): sealed,
                                           * not merely "wrong state"     */
    }
    if (!h->driver_ready) {
        return VDOG_ERR_CAMERA_STATE;     /* init failed / never completed */
    }
    return vdog_capture_step(&h->cap);
}

int vdog_camera_pop(vdog_camera_handle_t *h, vdog_capture_frame_t *out)
{
    if (h == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    return vdog_capture_pop(&h->cap, out);
}

int vdog_camera_release(vdog_camera_handle_t *h,
                        const vdog_capture_frame_t *frame)
{
    if (h == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    return vdog_capture_release(&h->cap, frame);
}

int vdog_camera_shutdown(vdog_camera_handle_t *h)
{
    int r;

    if (h == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    r = vdog_capture_shutdown(&h->cap);   /* drains every queued buffer   */
    if (r == VDOG_OK && h->driver_ready &&
        vdog_capture_owner_holds(&s_cam_owner, h)) {
        if (vdog_capture_consumer_held(&h->cap) > 0u) {
            /* P1: esp_camera_deinit frees ALL framebuffers, including
             * ones a consumer still holds — defer until all_returned
             * (the ticket stays CLAIMED until then). */
            h->defer_deinit = 1u;
        } else {
            (void)esp_camera_deinit();    /* exactly once                   */
            h->driver_ready = 0u;
            h->fb_live = 0u;
            h->fb_bytes = 0u;
            (void)vdog_capture_refresh_alloc(&h->cap);
            /* metrics after teardown read the freed pool as NOT live     */
            vdog_capture_owner_release(&s_cam_owner, h);
        }
    }
    h->probed_ok = 0u;
    if (r == VDOG_OK) {
        h->sealed = 1u;             /* step now reports CAPTURE_SHUTDOWN  */
    }
    return r;
}

int vdog_camera_metrics(const vdog_camera_handle_t *h,
                        vdog_capture_metrics_t *out)
{
    if (h == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    return vdog_capture_metrics(&h->cap, out);
}

void vdog_camera_heap_facts(const vdog_camera_handle_t *h,
                            uint32_t *psram_free, uint32_t *psram_free_min,
                            uint32_t *int_free, uint32_t *int_free_min)
{
    (void)h; /* pure queries; kept on the handle for API symmetry          */
    if (psram_free != NULL) {
        *psram_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    }
    if (psram_free_min != NULL) {
        *psram_free_min =
            (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
    }
    if (int_free != NULL) {
        *int_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    }
    if (int_free_min != NULL) {
        *int_free_min =
            (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    }
}

void vdog_camera_heap_largest_free(const vdog_camera_handle_t *h,
                                   uint32_t *psram_largest_free,
                                   uint32_t *int_largest_free)
{
    (void)h;
    if (psram_largest_free != NULL) {
        *psram_largest_free =
            (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    }
    if (int_largest_free != NULL) {
        *int_largest_free =
            (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    }
}
