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

#define FAKE_POOL 10u
#define FAKE_INJ_MAX 24u
#define JPEG_MAX 512u

typedef struct {
    const uint8_t *bytes;   /* NULL => zero-filled payload (huge frames)   */
    size_t len;
    uint64_t t_us;
    int fail;               /* nonzero => this acquire fails cleanly       */
    int no_copy;            /* 1 => payload bytes are NOT copied into the
                             * slot (the caller's buffer stays authoritative
                             * — lets two deliveries share one content)     */
} inj_t;

typedef struct {
    inj_t inj[FAKE_INJ_MAX];
    unsigned inj_n, inj_next;
    uint8_t *pool_buf[FAKE_POOL]; /* preallocated at fake_pool(), like the
                                   * target PSRAM pool: stable addresses
                                   * reused across deliveries (P1 aliasing) */
    uint8_t pool_held[FAKE_POOL];
    unsigned pool_n;              /* runtime pool size (default 2, <= 10)   */
    unsigned mallocs, frees, acquire_events, release_events;
    unsigned pool_exhausted;        /* times the pool scan failed -2  */
    uint8_t live_now, live_peak;    /* CHECKED-OUT slots + high-water —
                                     * the same meaning as the target
                                     * adapter's fb_live/fb_live_peak   */
    uint8_t session;                /* 1 while the preallocated pool is
                                     * committed (init..teardown), like
                                     * the target driver session        */
    uint8_t defer_deinit;           /* 1 while a shutdown was held back
                                     * for consumer frames — the fake's
                                     * mirror of the adapter's
                                     * defer_deinit                       */
    unsigned all_returned_events;   /* DEFERRED TEARDINS executed by the
                                     * hook (not raw hook calls: the core
                                     * calls the hook on every ordinary
                                     * release that empties the held list
                                     * too — reviewer round 8)            */
    int start_rc;
    unsigned start_calls, stop_calls, acquire_calls, release_calls;
} fake_t;

extern fake_t g_fake;
extern vdog_capture_t g_cap;
extern vdog_sensor_config_t g_cfg;
extern uint8_t g_buf[JPEG_MAX];
extern const vdog_capture_driver_t g_driver;

#define FAKE_SLOT_BYTES 4096u   /* fixed slot size: payload length and
                                 * allocator byte facts are DISTINCT (P2) */
void fake_reset(void);
void fake_pool(unsigned n);      /* runtime pool resize (<= FAKE_POOL)  */
void fake_feed(const uint8_t *bytes, size_t len, uint64_t t_us);
void cfg_vga(uint16_t nominal_fps);
void cfg_svga(uint16_t nominal_fps);
void init_default(uint8_t queue_capacity);   /* reset+feed-ready+start     */
/* Full-width 64-bit equality that works on BOTH Unity builds. The IDF
 * unity config here has UNITY_ENABLE_64BIT off, and its UINT64 asserts
 * then hard-FAIL with UnityStrErr64 (they do NOT silently pass — but do
 * not switch back to them; ASSERT_U64 is width-correct everywhere and
 * names both operands on failure). */
#define ASSERT_U64(expected, actual)                                       \
    TEST_ASSERT_TRUE_MESSAGE((uint64_t)(expected) == (uint64_t)(actual),   \
                             #expected " == " #actual)

int fake_alloc_stats(void *ctx, vdog_capture_alloc_stats_t *out);
uint8_t fake_consumer_held(void);   /* core-side outstanding count         */

vdog_capture_metrics_t snap(void);
void assert_zero_leak(void);

/* Realistic sequence (plan v2 finding 1):
 * SOI [APP0] [DQT] SOF0 [DHT] entropy-side (SOS + FF 00 stuffing + RSTn)
 * EOI; options build the deliberate defects. */
typedef struct {
    uint16_t sof_w, sof_h;
    int app0, dqt, dht, sos, stuffing, com, dri;
    int drop_soi, drop_sof, drop_eoi;
    int no_scan;                     /* 1 => no SOS at all (NO_SCAN)       */
    int fill_before_rst;             /* FF fill run before in-scan RSTn    */
    int empty_scan;                  /* SOS with ZERO entropy octets       */
    int rst_only;                    /* scan contains only RST0 (no data)  */
    int reserved_no_len;             /* FF F0 (reserved JPG ext) without
                                      * length before EOI (reviewer P2)    */
    int ff00_multifill;              /* FF FF 00: fill octets before a
                                      * stuffed zero (only markers take
                                      * fill — reviewer P2 round 4)         */
    int scanless_sof;                /* duplicate (matching) SOF after a
                                      * completed scan — a second frame
                                      * must not inherit the first scan
                                      * (reviewer P2, round 6)             */
    uint16_t dqt_len;                    /* 0 => default 4                 */
    uint16_t dht_len;                    /* 0 => default 4                 */
    uint8_t sof_marker;                  /* 0 in opts_valid => 0xC0 (SOF0) */
    size_t extra_after_eoi;              /* trailing bytes after EOI       */
    int eoi_mid;                         /* stray EOI mid-stream           */
    int ff00_before_marker;              /* FF 00 between markers          */
} jpeg_opts_t;

void jpeg_opts_valid(jpeg_opts_t *o, uint16_t w, uint16_t h);
size_t build_jpeg(uint8_t *b, const jpeg_opts_t *o);

#endif /* VDOG_TEST_FAKE_CAPTURE_H */
