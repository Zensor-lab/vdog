/*
 * Shared HOST test fixtures — definitions (package 1.3 capture suite).
 * The fake driver models the TARGET allocator honestly (reviewer P2):
 * slots are PREALLOCATED at fake_pool() with a fixed FAKE_SLOT_BYTES
 * (the PSRAM pool is allocated at init and reused across deliveries,
 * so addresses are stable and payloads never size the accounting —
 * allocator facts and payload lengths are distinct). The ownership
 * contract is enforced driver-side with held-flags + exactly-once
 * accounting (acquire_events == release_events), so any path that
 * forgets a release fails loudly and assert_zero_leak() proves the
 * core's zero-leak guarantee.
 */
#include <stdlib.h>
#include <string.h>

#include "unity.h"

#include "fake_capture.h"

fake_t g_fake;
vdog_capture_t g_cap;
vdog_sensor_config_t g_cfg;
uint8_t g_buf[JPEG_MAX];

static void pool_alloc_all(void)
{
    unsigned s;

    for (s = 0u; s < g_fake.pool_n; ++s) {
        g_fake.pool_buf[s] = (uint8_t *)malloc(FAKE_SLOT_BYTES);
        TEST_ASSERT_NOT_NULL(g_fake.pool_buf[s]);
        memset(g_fake.pool_buf[s], 0, FAKE_SLOT_BYTES);
        g_fake.mallocs++;
    }
}

static void pool_free_all(void)
{
    unsigned s;

    for (s = 0u; s < FAKE_POOL; ++s) {
        if (g_fake.pool_buf[s] != NULL) {
            free(g_fake.pool_buf[s]);
            g_fake.pool_buf[s] = NULL;
        }
        g_fake.pool_held[s] = 0u;
    }
}

void fake_reset(void)
{
    unsigned n = g_fake.pool_n;
    unsigned keep_pool = (n != 0u) ? n : 2u;

    pool_free_all();
    memset(&g_fake, 0, sizeof(g_fake));
    g_fake.pool_n = keep_pool;    /* same pool geometry across resets      */
    pool_alloc_all();
}

void fake_pool(unsigned n)
{
    TEST_ASSERT_NOT_EQUAL(0u, n);
    TEST_ASSERT_LESS_OR_EQUAL_UINT(FAKE_POOL, n);
    if (n == g_fake.pool_n && g_fake.mallocs == n) {
        return;                   /* already armed at this size            */
    }
    pool_free_all();
    g_fake.pool_n = n;
    g_fake.mallocs = 0u;
    pool_alloc_all();             /* preallocated NOW — never per-acquire  */
}

void fake_feed(const uint8_t *bytes, size_t len, uint64_t t_us)
{
    TEST_ASSERT_LESS_THAN_UINT(FAKE_INJ_MAX, g_fake.inj_n);
    g_fake.inj[g_fake.inj_n].bytes = bytes;
    g_fake.inj[g_fake.inj_n].len = len;
    g_fake.inj[g_fake.inj_n].t_us = t_us;
    g_fake.inj[g_fake.inj_n].fail = 0;
    g_fake.inj_n++;
}

static int fake_start(void *ctx)
{
    fake_t *f = (fake_t *)ctx;
    f->start_calls++;
    return f->start_rc;
}

static int fake_stop(void *ctx)
{
    fake_t *f = (fake_t *)ctx;
    f->stop_calls++;
    return 0;
}

static int fake_acquire(void *ctx, vdog_capture_frame_t *out)
{
    fake_t *f = (fake_t *)ctx;
    const inj_t *i;
    uint8_t *buf;
    unsigned s;

    if (f->inj_next >= f->inj_n) {
        return -1;                       /* nothing queued: clean failure  */
    }
    i = &f->inj[f->inj_next];
    if (i->fail != 0) {
        f->inj_next++;
        f->acquire_calls++;
        return i->fail;
    }
    for (s = 0u; s < f->pool_n; ++s) {
        if (!f->pool_held[s]) {
            break;
        }
    }
    if (s >= f->pool_n) {
        f->pool_exhausted++;             /* the genuine exhaustion branch  */
        return -2;                       /* pool exhaustion: frame stays   */
    }
    buf = f->pool_buf[s];
    TEST_ASSERT_NOT_NULL(buf);           /* preallocated at fake_pool()    */
    if (i->bytes != NULL && !i->no_copy) {
        size_t n = i->len < FAKE_SLOT_BYTES ? i->len : FAKE_SLOT_BYTES;
        memcpy(buf, i->bytes, n);        /* oversize injections are not    */
    } else if (i->bytes == NULL) {       /* copied — the payload is huge   */
        memset(buf, 0, FAKE_SLOT_BYTES); /* and never validated            */
    }
    f->pool_held[s] = 1u;
    f->acquire_events++;
    f->alloc_live += FAKE_SLOT_BYTES;    /* SLOT bytes: never payload len  */
    if (f->alloc_live > f->alloc_peak) {
        f->alloc_peak = f->alloc_live;
    }
    f->alloc_total += FAKE_SLOT_BYTES;
    f->inj_next++;
    f->acquire_calls++;
    out->data = (i->bytes != NULL && i->no_copy) ? i->bytes : buf;
    out->len = i->len;
    out->t_us = i->t_us;
    out->token = (void *)(uintptr_t)s;
    return VDOG_OK;
}

static void fake_release(void *ctx, const vdog_capture_frame_t *frame)
{
    fake_t *f = (fake_t *)ctx;
    unsigned s;

    TEST_ASSERT_NOT_NULL(frame);
    s = (unsigned)(uintptr_t)frame->token;
    TEST_ASSERT_LESS_THAN_UINT(f->pool_n, s);
    TEST_ASSERT_EQUAL_UINT8(1u, f->pool_held[s]);   /* exactly-once proof  */
    f->pool_held[s] = 0u;                            /* slot stays armed   */
    f->frees++;
    f->release_events++;
    TEST_ASSERT_NOT_EQUAL(0u, f->alloc_live);       /* never underflow     */
    TEST_ASSERT_TRUE(f->alloc_live >= FAKE_SLOT_BYTES);
    f->alloc_live -= FAKE_SLOT_BYTES;               /* SLOT bytes          */
    f->release_calls++;
}

int fake_alloc_stats(void *ctx, vdog_capture_alloc_stats_t *out)
{
    fake_t *f = (fake_t *)ctx;

    out->bytes_live = f->alloc_live;
    out->bytes_peak = f->alloc_peak;
    out->bytes_total = f->alloc_total;
    out->buffers_live = f->alloc_live / FAKE_SLOT_BYTES;
    out->buffers_peak = (uint32_t)(f->alloc_peak / FAKE_SLOT_BYTES);
    out->buffers_total = f->acquire_events;
    return VDOG_OK;
}

uint8_t fake_consumer_held(void)
{
    return vdog_capture_consumer_held(&g_cap);
}

const vdog_capture_driver_t g_driver = {
    fake_start, fake_stop, fake_acquire, fake_release,
    fake_alloc_stats, /* all_returned = */ NULL,
};

void cfg_vga(uint16_t nominal_fps)
{
    g_cfg.profile = VDOG_SENSOR_PROFILE_VGA;
    g_cfg.expected_kind = VDOG_SENSOR_KIND_OV5640;
    g_cfg.nominal_fps = nominal_fps;
}

void cfg_svga(uint16_t nominal_fps)
{
    g_cfg.profile = VDOG_SENSOR_PROFILE_SVGA;
    g_cfg.expected_kind = VDOG_SENSOR_KIND_OV5640;
    g_cfg.nominal_fps = nominal_fps;
}

void init_default(uint8_t queue_capacity)
{
    fake_reset();
    cfg_vga(30u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_capture_init(&g_cap, &g_driver, &g_fake, &g_cfg,
                          queue_capacity));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_start(&g_cap));
}

vdog_capture_metrics_t snap(void)
{
    vdog_capture_metrics_t m;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(&g_cap, &m));
    return m;
}

void assert_zero_leak(void)
{
    vdog_capture_metrics_t m = snap();
    TEST_ASSERT_EQUAL_UINT32(0u, m.buffers_live);
    ASSERT_U64(0u, m.bytes_live);
    TEST_ASSERT_EQUAL_UINT(g_fake.acquire_events, g_fake.release_events);
    ASSERT_U64(0u, g_fake.alloc_live);
}

/* ---- crafted JPEG builders --------------------------------------------- */

static size_t put16(uint8_t *b, size_t i, uint16_t v)
{
    b[i] = (uint8_t)(v >> 8);
    b[i + 1u] = (uint8_t)v;
    return i + 2u;
}

void jpeg_opts_valid(jpeg_opts_t *o, uint16_t w, uint16_t h)
{
    memset(o, 0, sizeof(*o));
    o->sof_w = w;
    o->sof_h = h;
    o->app0 = 1;
    o->dqt = 1;
    o->dht = 1;
    o->sos = 1;
    o->stuffing = 1;
    o->sof_marker = 0xC0u;
    o->no_scan = 0;
}

size_t build_jpeg(uint8_t *b, const jpeg_opts_t *o)
{
    size_t i = 0u;
    jpeg_opts_t eff;               /* no_scan derived view (never dangles:
                                    * lives for the whole build)            */

    if (o->no_scan) {
        eff = *o;
        eff.sos = 0;                                 /* SOF+EOI, no scan   */
        eff.stuffing = 0;
        o = &eff;
    }

    if (!o->drop_soi) {
        b[i++] = 0xFFu; b[i++] = 0xD8u;                  /* SOI            */
    }
    if (o->ff00_before_marker) {
        b[i++] = 0xFFu; b[i++] = 0x00u;                  /* malformed      */
    }
    if (o->app0) {
        static const uint8_t app0[] = {
            0xFFu, 0xE0u, 0x00u, 0x10u, 'J','F','I','F',0x00u,
            0x01u, 0x01u, 0x00u, 0x00u, 0x01u, 0x00u, 0x01u, 0x00u, 0x00u
        };
        memcpy(b + i, app0, sizeof(app0));
        i += sizeof(app0);
    }
    if (o->dqt) {
        b[i++] = 0xFFu; b[i++] = 0xDBu;                  /* DQT (NOT SOF!) */
        i = put16(b, i, (uint16_t)(o->dqt_len != 0u ? o->dqt_len : 4u));
        b[i++] = 0x00u; b[i++] = 0x42u;                  /* payload        */
    }
    if (!o->drop_sof) {
        b[i++] = 0xFFu; b[i++] = o->sof_marker;           /* SOF0 normally  */
        i = put16(b, i, 17u);
        b[i++] = 0x08u;                                  /* precision      */
        i = put16(b, i, o->sof_h);
        i = put16(b, i, o->sof_w);
        b[i++] = 0x03u;
        b[i++] = 0x01u; b[i++] = 0x22u; b[i++] = 0x00u;
        b[i++] = 0x02u; b[i++] = 0x11u; b[i++] = 0x01u;
        b[i++] = 0x03u; b[i++] = 0x11u; b[i++] = 0x01u;
    }
    if (o->dht) {
        b[i++] = 0xFFu; b[i++] = 0xC4u;                  /* DHT            */
        i = put16(b, i, (uint16_t)(o->dht_len != 0u ? o->dht_len : 4u));
        b[i++] = 0x00u; b[i++] = 0x42u;
    }
    if (o->dri) {
        b[i++] = 0xFFu; b[i++] = 0xDDu;                  /* DRI            */
        i = put16(b, i, 4u);
        b[i++] = 0x00u; b[i++] = 0x08u;                  /* restart interval */
    }
    if (o->com) {
        b[i++] = 0xFFu; b[i++] = 0xFEu;                  /* COM            */
        i = put16(b, i, 6u);
        b[i++] = 'v'; b[i++] = 'd'; b[i++] = 'o'; b[i++] = 'g';
    }
    if (o->eoi_mid) {
        b[i++] = 0xFFu; b[i++] = 0xD9u;                  /* stray EOI      */
        b[i++] = 0xFFu; b[i++] = 0xDBu;                  /* keeps walking  */
        i = put16(b, i, 4u);
        b[i++] = 0x00u; b[i++] = 0x01u;
    }
    if (o->sos) {
        b[i++] = 0xFFu; b[i++] = 0xDAu;                  /* SOS            */
        i = put16(b, i, 12u);
        b[i++] = 0x03u;
        b[i++] = 0x01u; b[i++] = 0x00u;
        b[i++] = 0x02u; b[i++] = 0x11u;
        b[i++] = 0x03u; b[i++] = 0x11u;
        b[i++] = 0x00u; b[i++] = 0x3Fu; b[i++] = 0x00u;
        b[i++] = 0x11u; b[i++] = 0x22u;
        if (o->stuffing) {
            b[i++] = 0xFFu; b[i++] = 0x00u;              /* FF 00 stuffed  */
            b[i++] = 0xFFu; b[i++] = 0xD0u;              /* RST0 standalone*/
            b[i++] = 0xFFu; b[i++] = 0x00u;
        }
        if (o->fill_before_rst) {
            b[i++] = 0xFFu;                       /* FF fill run (T.81     */
            b[i++] = 0xFFu;                       /*  B.2.4.4) before an   */
            b[i++] = 0xFFu;                       /* in-scan restart       */
            b[i++] = 0xD1u;
        }
        b[i++] = 0x33u;
    }
    if (!o->drop_eoi) {
        b[i++] = 0xFFu; b[i++] = 0xD9u;                  /* EOI            */
    }
    {
        size_t extra;
        for (extra = 0u; extra < o->extra_after_eoi; ++extra) {
            b[i++] = 0x00u;                              /* trailing junk  */
        }
    }
    return i;
}
