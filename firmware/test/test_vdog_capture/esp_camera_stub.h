/*
 * Test-facing controls for the host frame-source stub (package 1.3 Part A,
 * reviewer round 4). See esp_camera_stub.c. The whole interface is
 * host-only: the embedded compile-only battery compiles this file out.
 */
#ifndef VDOG_ESP_CAMERA_STUB_H
#define VDOG_ESP_CAMERA_STUB_H

#ifndef ESP_PLATFORM

#include <stddef.h>
#include <stdint.h>

#include "esp_camera.h"

#define ESP_STUB_FB_MAX 8192u

typedef struct {
    int init_result;          /* esp_err_t returned by esp_camera_init     */
    unsigned init_calls;      /* esp_camera_init invocations               */
    unsigned deinit_calls;    /* esp_camera_deinit invocations             */
    unsigned fb_get_calls;    /* successful esp_camera_fb_get returns      */
    unsigned fb_return_calls; /* esp_camera_fb_return invocations          */
    unsigned fb_checked_out;  /* frames currently out of the stub pool     */
    int sensor_present;       /* esp_camera_sensor_get returns NULL when 0 */
    uint16_t sensor_pid;      /* sensor_t.id.PID the probe reads           */
    uint32_t psram_free;      /* scripted free-PSRAM clock                 */
    uint32_t pool_bytes;      /* total the pool consumes at init (even     */
                              /* split across fb_count by the adapter)     */
    int fb_available;         /* fb_get hands out a frame when nonzero     */
    size_t fb_len;            /* payload length of the delivered frame     */
    uint64_t ts_sec, ts_usec; /* driver timestamp stamped on the frame     */
    uint64_t now_us;          /* esp_timer_get_time() clock                */
} esp_stub_t;

extern esp_stub_t esp_stub;
extern uint8_t esp_stub_fb_store[ESP_STUB_FB_MAX];

void esp_stub_reset(void);

#endif /* !ESP_PLATFORM */
#endif /* VDOG_ESP_CAMERA_STUB_H */
