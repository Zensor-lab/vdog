/*
 * Shared HOST test fixtures for the package 1.3 capture suite: fake
 * driver (fixed 2-buffer pool + tracked allocator + injected
 * payloads/timestamps), crafted-JPEG builders (media-v1 / ITU-T T.81
 * marker classes) and context helpers. Definitions live in
 * fake_capture.c; both test translation units consume this header.
 */
#ifndef VDOG_TEST_FAKE_CAPTURE_H
#define VDOG_TEST_FAKE_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

#include "vdog_capture.h"
#include "vdog_sensor.h"

#define FAKE_POOL 2u
#define FAKE_INJ_MAX 24u
#define JPEG_MAX 512u

typedef struct {
    const uint8_t *bytes;   /* NULL => zero-filled payload (huge frames)   */
    size_t len;
    uint64_t t_us;
    int fail;               /* nonzero => this acquire fails cleanly       */
} inj_t;

typedef struct {
    inj_t inj[FAKE_INJ_MAX];
    unsigned inj_n, inj_next;
    uint8_t *pool_buf[FAKE_POOL];
    uint8_t pool_held[FAKE_POOL];
    unsigned mallocs, frees;
    uint64_t alloc_live, alloc_peak, alloc_total;
    int start_rc;
    unsigned start_calls, stop_calls, acquire_calls, release_calls;
} fake_t;

extern fake_t g_fake;
extern vdog_capture_t g_cap;
extern vdog_sensor_config_t g_cfg;
extern uint8_t g_buf[JPEG_MAX];
extern const vdog_capture_driver_t g_driver;

void fake_reset(void);
void fake_feed(const uint8_t *bytes, size_t len, uint64_t t_us);
void cfg_vga(uint16_t nominal_fps);
void cfg_svga(uint16_t nominal_fps);
void init_default(uint8_t queue_capacity);   /* reset+feed-ready+start     */
/* Full-width 64-bit equality that works on BOTH Unity builds: the IDF
 * unity config here disables 64-bit support and its UINT64 asserts drop
 * their arguments, so compare the real uint64_t values ourselves. */
#define ASSERT_U64(expected, actual)                                       \
    TEST_ASSERT_TRUE_MESSAGE((uint64_t)(expected) == (uint64_t)(actual),   \
                             #actual)

vdog_capture_metrics_t snap(void);
void assert_zero_leak(void);

/* Realistic sequence (plan v2 finding 1):
 * SOI [APP0] [DQT] SOF0 [DHT] entropy-side (SOS + FF 00 stuffing + RSTn)
 * EOI; options build the deliberate defects. */
typedef struct {
    uint16_t sof_w, sof_h;
    int app0, dqt, dht, sos, stuffing;
    int drop_soi, drop_sof, drop_eoi;
    uint16_t dqt_len;                    /* 0 => default 4                 */
    size_t extra_after_eoi;              /* trailing bytes after EOI       */
    int eoi_mid;                         /* stray EOI mid-stream           */
    int ff00_before_marker;              /* FF 00 between markers          */
} jpeg_opts_t;

void jpeg_opts_valid(jpeg_opts_t *o, uint16_t w, uint16_t h);
size_t build_jpeg(uint8_t *b, const jpeg_opts_t *o);

#endif /* VDOG_TEST_FAKE_CAPTURE_H */
