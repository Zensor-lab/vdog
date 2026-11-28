/*
 * C++ consumer smoke check for the vdog portable capture core
 * (package 1.3, mirrors cpp_smoke_straps.cpp). extern "C" linkage proof
 * for vdog_capture.{h,c} (+ vdog_sensor via the shared config type).
 */
#include "vdog_capture.h"
#include "vdog_sensor.h"

static int sm_start(void *ctx) { (void)ctx; return 0; }
static int sm_stop(void *ctx) { (void)ctx; return 0; }

static int sm_acquire(void *ctx, vdog_capture_frame_t *out)
{
    static uint8_t payload[512];
    size_t i = 0u;
    (void)ctx;
    payload[i++] = 0xFFu; payload[i++] = 0xD8u;             /* SOI         */
    payload[i++] = 0xFFu; payload[i++] = 0xC0u;             /* SOF0        */
    payload[i++] = 0x00u; payload[i++] = 0x11u;
    payload[i++] = 0x08u;
    payload[i++] = (uint8_t)(480u >> 8); payload[i++] = (uint8_t)(480u & 0xFFu);
    payload[i++] = (uint8_t)(640u >> 8); payload[i++] = (uint8_t)(640u & 0xFFu);
    payload[i++] = 0x03u;
    payload[i++] = 0x01u; payload[i++] = 0x22u; payload[i++] = 0x00u;
    payload[i++] = 0x02u; payload[i++] = 0x11u; payload[i++] = 0x01u;
    payload[i++] = 0x03u; payload[i++] = 0x11u; payload[i++] = 0x01u;
    payload[i++] = 0xFFu; payload[i++] = 0xDAu;             /* SOS         */
    payload[i++] = 0x00u; payload[i++] = 0x0Cu;
    payload[i++] = 0x03u;
    payload[i++] = 0x01u; payload[i++] = 0x00u;
    payload[i++] = 0x02u; payload[i++] = 0x11u;
    payload[i++] = 0x03u; payload[i++] = 0x11u;
    payload[i++] = 0x00u; payload[i++] = 0x3Fu; payload[i++] = 0x00u;
    payload[i++] = 0xABu;
    payload[i++] = 0xFFu; payload[i++] = 0xD9u;             /* EOI         */
    out->data = payload;
    out->len = i;
    out->t_us = 42ull;
    out->token = 0;
    return 0;
}

static void sm_release(void *ctx, const vdog_capture_frame_t *frame)
{
    (void)ctx;
    (void)frame;
}

extern "C" int vdog_capture_cpp_smoke(void)
{
    static const vdog_capture_driver_t drv = {
        sm_start, sm_stop, sm_acquire, sm_release,
    };
    vdog_capture_t cap;
    vdog_sensor_config_t cfg;
    vdog_capture_frame_t got;
    vdog_capture_metrics_t m;

    cfg.profile = VDOG_SENSOR_PROFILE_VGA;
    cfg.expected_kind = VDOG_SENSOR_KIND_OV5640;
    cfg.nominal_fps = 24u;
    if (vdog_capture_init(&cap, &drv, 0, &cfg,
                          VDOG_CAPTURE_QUEUE_CAP_DEFAULT) != VDOG_OK) {
        return 10;
    }
    if (vdog_capture_start(&cap) != VDOG_OK) {
        return 11;
    }
    if (vdog_capture_step(&cap) != (int)VDOG_CAPTURE_ENQUEUED) {
        return 12;
    }
    if (vdog_capture_metrics(&cap, &m) != VDOG_OK ||
        m.frames_accepted != 1ull) {
        return 13;
    }
    if (vdog_capture_pop(&cap, &got) != VDOG_OK) {
        return 14;
    }
    if (vdog_capture_release(&cap, &got) != VDOG_OK) {
        return 15;
    }
    if (vdog_capture_shutdown(&cap) != VDOG_OK) {
        return 16;
    }
    if (vdog_capture_step(&cap) != VDOG_ERR_CAPTURE_SHUTDOWN) {
        return 17;
    }
    if (vdog_capture_check_pin_map(&vdog_capture_reviewed_map, 0) != VDOG_OK) {
        return 18; /* the reviewed map clears the claim gate from C++ too  */
    }
    if (vdog_jpeg_verdict_name(VDOG_JPEG_OK) == 0) {
        return 19;
    }
    return 0;
}
