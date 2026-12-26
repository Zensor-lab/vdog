/*
 * vdog ESP-IDF camera adapter (package 1.3, plan A3).
 *
 * Target-side component only: it translates the portable capture core
 * (firmware/core/vdog_capture.h, vdog_sensor.h) into calls on the pinned
 * frame source, and nothing else. ALL decision logic (JPEG validation,
 * queueing, timestamp ties, counters, sensor acceptance, pin claim gate)
 * lives in the portable core and is HOST-tested; this file holds no
 * policy — only configuration assembly and lifecycle plumbing.
 *
 * PART A STATUS: link-only. main.c does not include or call this
 * component (exactly the package 0.2 precedent for the pinned driver
 * itself), so NO pin is claimed and NO hardware is initialized by any
 * boot path. The only call sites arrive with the GATED plan §8 device
 * session (1.2 Part B completion + owner board photos + owner release).
 */
#ifndef VDOG_CAMERA_IDF_H
#define VDOG_CAMERA_IDF_H

#include "esp_err.h"

#include "vdog_capture.h"
#include "vdog_sensor.h"

#ifdef __cplusplus
extern "C" {
#endif

/* camera init retry cap per docs/specs/firmware.md §2 ("retry camera
 * init at most three times"); exceeded => clean failure, boot never
 * blocked (and boot never calls this in Part A anyway). */
#define VDOG_CAMERA_INIT_RETRY_MAX 3u

/* Frame-source XCLK for the qualified sensors (20 MHz, the documented
 * OV5640/OV3660 master-clock baseline). */
#define VDOG_CAMERA_XCLK_HZ 20000000

/* Adapter status codes (portable codes live in the core headers). */
#define VDOG_ERR_CAMERA_INIT (-50) /* frame source never came up          */
#define VDOG_ERR_CAMERA_STATE (-51) /* used before init / after shutdown   */
#define VDOG_ERR_CAMERA_OWNED (-52) /* teardown deferred: the driver is    */
                                     /* still owned until consumer frames  */
                                     /* return (reviewer P1)               */

typedef struct {
    vdog_capture_t cap;            /* portable queue/validator/telemetry   */
    vdog_sensor_config_t config;   /* CONFIGURED expectations (profile)    */
    vdog_sensor_id_t probed;       /* MEASURED after a successful probe    */
    vdog_capture_pin_map_t map;    /* reviewed PROVISIONAL map in use      */
    uint8_t driver_ready;          /* frame source initialized             */
    uint8_t probed_ok;             /* probed field valid                   */
    uint8_t init_attempts;         /* attempts used by vdog_camera_init    */
    uint8_t defer_deinit;          /* shutdown held back while consumer     */
                                   /* frames are outstanding (P1)          */
    uint8_t sealed;                /* shutdown completed for THIS handle:  */
                                   /* step reports the core's documented   */
                                   /* VDOG_ERR_CAPTURE_SHUTDOWN (reviewer) */
    uint8_t fb_live;               /* acquired-and-not-returned frame      */
                                   /* buffers (measured, not requested)    */
    uint8_t fb_live_peak;          /* high-water of fb_live (measured)     */
    uint32_t fb_bytes;             /* PSRAM bytes per frame buffer,        */
                                   /* MEASURED at init (0 until known)     */
    uint64_t ts_fallback_count;    /* frames with unset driver timestamp   */
} vdog_camera_handle_t;

/* Validate CONFIGURED config (vdog_sensor_check_config) and the reviewed
 * pin map (vdog_capture_check_pin_map — the claim gate runs BEFORE the
 * frame source sees any pin), initialize the two-buffer PSRAM
 * configuration, and bring the frame source up with at most
 * VDOG_CAMERA_INIT_RETRY_MAX attempts. VDOG_OK on success;
 * VDOG_ERR_INVALID_ARG (bad args/config), VDOG_ERR_CAPTURE_PINMAP (map
 * rejected by the strap/role gate) or VDOG_ERR_CAMERA_INIT (retries
 * exhausted — no partial state left behind). */
int vdog_camera_init(vdog_camera_handle_t *h,
                     const vdog_sensor_config_t *config,
                     const vdog_capture_pin_map_t *map,
                     uint8_t queue_capacity);

#define VDOG_CAMERA_IDF_MAX_JPEG_QUALITY 63u
#define VDOG_CAMERA_IDF_DEFAULT_JPEG_QUALITY 12u

/* Stage 1.12 H5 additive: ONE attempt, no internal retry (the
 * supervisor owns retries, <=3). Round 1 (M2): jpeg_quality must
 * be 1..63 (esp32-camera 2.1.9 driver range); 0 or >63 is refused
 * with VDOG_ERR_INVALID_ARG before narrowing (never masked with
 * 0x3f). The adapter resolves the virgin settings default 80 to
 * VDOG_CAMERA_IDF_DEFAULT_JPEG_QUALITY before calling here.
 * vdog_camera_init() (hardcoded quality 12, 3 retries) is
 * unchanged. */
int vdog_camera_init_once(vdog_camera_handle_t *h,
                          const vdog_sensor_config_t *config,
                          const vdog_capture_pin_map_t *map,
                          uint8_t queue_capacity,
                          uint32_t jpeg_quality);

/* Classify the frame source's detected sensor ID through the portable
 * acceptance model (MEASURED tag). Returns the vdog_sensor_accept_probe
 * verdict (VDOG_OK only for a probed OV5640/OV3660) and, on a successful
 * probe, the CONFIGURED-vs-MEASURED comparison result against the
 * profile expectation in *compare_out (may be NULL). out may be NULL. */
int vdog_camera_probe_identity(vdog_camera_handle_t *h,
                               vdog_sensor_id_t *out,
                               int *compare_out);

/* Start delivery ONLY on a measured, qualified, matching identity
 * (vdog_capture_identity_gate — reviewer P2): unprobed, probe-failed,
 * UNKNOWN/OV2640 or a kind contradicting the configured expectation is
 * refused (the specific sensor verdict, or VDOG_ERR_SENSOR_REJECT when
 * nothing was ever measured) and the frame source never streams. Also
 * refused VDOG_ERR_CAMERA_OWNED while a deferred teardown owns the
 * driver. */
int vdog_camera_start(vdog_camera_handle_t *h);
int vdog_camera_step(vdog_camera_handle_t *h);
int vdog_camera_pop(vdog_camera_handle_t *h, vdog_capture_frame_t *out);
int vdog_camera_release(vdog_camera_handle_t *h,
                        const vdog_capture_frame_t *frame);

/* Drain/stop through the core, then deinitialize the frame source —
 * UNLESS consumer-held frames are outstanding: esp_camera_deinit frees
 * EVERY framebuffer including popped ones, so teardown is deferred
 * (still VDOG_OK — the core's scope is complete) and runs the moment
 * the last frame returns (core all_returned hook). Re-init/start while
 * owned => VDOG_ERR_CAMERA_OWNED. Idempotent; post-shutdown step/pop
 * rejected by the core with VDOG_ERR_CAPTURE_SHUTDOWN. */
int vdog_camera_shutdown(vdog_camera_handle_t *h);

/* Copy MEASURED capture telemetry (frames/drops/invalids/measured FPS/
 * measured buffer memory). VDOG_OK or VDOG_ERR_INVALID_ARG. */
int vdog_camera_metrics(const vdog_camera_handle_t *h,
                        vdog_capture_metrics_t *out);

/* MEASURED heap/PSRAM facts at call time (free bytes now and the
 * since-boot minimum, internal RAM and PSRAM). Pure queries; the values
 * are DEVICE evidence only once actually run on hardware (plan §8) —
 * Part A never calls this. out params may be NULL. */
void vdog_camera_heap_facts(const vdog_camera_handle_t *h,
                            uint32_t *psram_free, uint32_t *psram_free_min,
                            uint32_t *int_free, uint32_t *int_free_min);

/* Stage 1.12 CF-M2: largest free blocks (ESP-IDF v6.1 spelling
 * heap_caps_get_largest_free_block). PSRAM-first argument order,
 * matching vdog_camera_heap_facts. out params may be NULL. */
void vdog_camera_heap_largest_free(const vdog_camera_handle_t *h,
                                   uint32_t *psram_largest_free,
                                   uint32_t *int_largest_free);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_CAMERA_IDF_H */
