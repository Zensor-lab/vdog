/*
 * Controllable host stub of the pinned frame source (package 1.3 Part A,
 * reviewer round 4): lets the REAL adapter source compile and run in the
 * native test binary. Tests drive esp_stub_* to script init outcomes,
 * sensor identity, PSRAM pool accounting, frame delivery and clocks.
 * Compiled only on the host (test_build_srcs); the target build always
 * links the real driver component instead.
 */
#ifndef ESP_PLATFORM

#include <string.h>

#include "esp_camera_stub.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

esp_stub_t esp_stub;
uint8_t esp_stub_fb_store[ESP_STUB_FB_MAX];

static camera_fb_t s_fb;
static sensor_t s_sensor;
static int s_pool_allocated;      /* the PSRAM pool is up only between a
                                   * successful init and the deinit that
                                   * frees it (drives the psram clock)     */

void esp_stub_reset(void)
{
    memset(&esp_stub, 0, sizeof(esp_stub));
    s_pool_allocated = 0;
    esp_stub.init_result = ESP_OK;
    esp_stub.sensor_present = 1;
    esp_stub.psram_free = 4000000u;   /* pretend 8 MB octal PSRAM is up    */
    esp_stub.now_us = 1000000ull;
}

esp_err_t esp_camera_init(const camera_config_t *config)
{
    (void)config;
    esp_stub.init_calls++;
    if (esp_stub.init_result != ESP_OK) {
        return esp_stub.init_result;
    }
    /* The frame pool is allocated here (PSRAM delta the adapter measures
     * to derive fb_bytes; pool_bytes must be divisible by fb_count). */
    if (!s_pool_allocated) {      /* pool allocated exactly once per up */
        esp_stub.psram_free = (esp_stub.psram_free > esp_stub.pool_bytes)
                                  ? esp_stub.psram_free - esp_stub.pool_bytes
                                  : 0u;
        s_pool_allocated = 1;
    }
    return ESP_OK;
}

esp_err_t esp_camera_deinit(void)
{
    esp_stub.deinit_calls++;
    if (s_pool_allocated) {       /* pool released exactly once per down  */
        esp_stub.psram_free += esp_stub.pool_bytes;
        s_pool_allocated = 0;
    }
    return ESP_OK;
}

camera_fb_t *esp_camera_fb_get(void)
{
    if (!esp_stub.fb_available) {
        return NULL;                  /* pool exhaustion / not ready       */
    }
    esp_stub.fb_get_calls++;
    s_fb.buf = esp_stub_fb_store;
    s_fb.len = esp_stub.fb_len;
    s_fb.size = ESP_STUB_FB_MAX;
    s_fb.format = PIXFORMAT_JPEG;
    s_fb.timestamp.tv_sec = (time_t)esp_stub.ts_sec;
    s_fb.timestamp.tv_usec = (suseconds_t)esp_stub.ts_usec;
    esp_stub.fb_checked_out++;
    return &s_fb;
}

void esp_camera_fb_return(camera_fb_t *fb)
{
    if (fb != NULL && esp_stub.fb_checked_out > 0u) {
        esp_stub.fb_checked_out--;
    }
    esp_stub.fb_return_calls++;
}

sensor_t *esp_camera_sensor_get(void)
{
    if (!esp_stub.sensor_present) {
        return NULL;
    }
    s_sensor.id.PID = esp_stub.sensor_pid;
    return &s_sensor;
}

uint32_t heap_caps_get_free_size(size_t cap)
{
    return (cap == MALLOC_CAP_SPIRAM) ? esp_stub.psram_free : 200000u;
}

uint32_t heap_caps_get_minimum_free_size(size_t cap)
{
    return (cap == MALLOC_CAP_SPIRAM) ? esp_stub.psram_free : 150000u;
}

int64_t esp_timer_get_time(void)
{
    return (int64_t)esp_stub.now_us;
}


uint32_t heap_caps_get_largest_free_block(size_t cap)
{
    return (cap == MALLOC_CAP_SPIRAM) ? esp_stub.psram_free : 200000u;
}

#endif /* !ESP_PLATFORM */
