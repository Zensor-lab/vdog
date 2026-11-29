/*
 * Host-build stub of esp_camera.h (package 1.3 Part A, reviewer round 4).
 *
 * Declares exactly the pinned-2.1.9 surface the adapter touches
 * (camera_config_t fields set by assemble_config, camera_fb_t fields read
 * by cam_acquire/release, sensor_t.id.PID, the five driver entry points).
 * Field NAMES and semantic types follow the pinned driver; nothing else.
 * The ESP-IDF build always sees the real header — this file is only on
 * the native test include path.
 */
#ifndef VDOG_HOST_STUB_ESP_CAMERA_H
#define VDOG_HOST_STUB_ESP_CAMERA_H

#ifndef ESP_PLATFORM   /* target always uses the real IDF header */

#include <stddef.h>
#include <stdint.h>
#include <sys/time.h>

#include "esp_err.h"

typedef enum { PIXFORMAT_JPEG = 1 } pixel_format_t;
typedef enum { FRAMESIZE_SVGA = 7, FRAMESIZE_VGA = 10 } framesize_t;
typedef enum { CAMERA_FB_IN_PSRAM = 1 } fb_location_t;
typedef enum { CAMERA_GRAB_WHEN_EMPTY = 1 } camera_grab_mode_t;

#define LEDC_TIMER_0    0
#define LEDC_CHANNEL_0  0

typedef struct {
    int pin_pwdn, pin_reset, pin_xclk, pin_sccb_sda, pin_sccb_scl;
    int pin_d7, pin_d6, pin_d5, pin_d4, pin_d3, pin_d2, pin_d1, pin_d0;
    int pin_vsync, pin_href, pin_pclk;
    uint32_t xclk_freq_hz;
    int ledc_timer, ledc_channel;
    pixel_format_t pixel_format;
    framesize_t frame_size;
    uint8_t jpeg_quality;
    uint8_t fb_count;
    fb_location_t fb_location;
    camera_grab_mode_t grab_mode;
} camera_config_t;

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t size;
    pixel_format_t format;
    struct timeval timestamp;
} camera_fb_t;

typedef struct { uint16_t PID; } sensor_id_t;
typedef struct { sensor_id_t id; } sensor_t;

/* Implemented by test/esp_host_stub/esp_camera_stub.c (host only). */
esp_err_t esp_camera_init(const camera_config_t *config);
esp_err_t esp_camera_deinit(void);
camera_fb_t *esp_camera_fb_get(void);
void esp_camera_fb_return(camera_fb_t *fb);
sensor_t *esp_camera_sensor_get(void);

#endif /* !ESP_PLATFORM */

#endif /* VDOG_HOST_STUB_ESP_CAMERA_H */
