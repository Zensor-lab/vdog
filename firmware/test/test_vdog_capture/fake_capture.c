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
    g_fake.session = 1u;            /* pool committed: the session is up  */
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
    g_fake.session = 0u;            /* torn down: nothing is allocated    */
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
    /* Mirrors the target adapter's cam_stop: stop itself frees NOTHING.
     * The session ends when deinit RUNS — immediately when no consumer
     * frame is outstanding, otherwise at deferred completion (see
     * fake_all_returned). Reviewer round 5: dropping the pool at stop
     * made the post-completion allocator refresh unobservable (removing
     * it kept every case green). The gate is the CORE's consumer-held
     * count — exactly the adapter's deferral condition — so drained
     * queued frames (not consumer deliveries) do not hold the session
     * open. */
    if (vdog_capture_consumer_held(&g_cap) == 0u) {
        f->session = 0u;            /* immediate path: deinit runs now   */
    } else {
        f->defer_deinit = 1u;       /* deferred: completion falls from
                                     * fake_all_returned — mirrors the
                                     * adapter setting defer_deinit      */
    }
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
    f->live_now++;                       /* CHECKED OUT (checkout, not     */
    if (f->live_now > f->live_peak) {    /* allocation: the pool is        */
        f->live_peak = f->live_now;      /* preallocated — like the PSRAM  */
    }                                    /* pool on target)                */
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
    TEST_ASSERT_NOT_EQUAL(0u, f->live_now);         /* never underflow     */
    f->live_now--;
    f->release_calls++;
}

int fake_alloc_stats(void *ctx, vdog_capture_alloc_stats_t *out)
{
    fake_t *f = (fake_t *)ctx;

    /* UNIFIED allocator meanings (reviewer P2, round 3) — identical to
     * the target adapter: bytes_* are the COMMITTED POOL for the session
     * (0 once torn down, never a per-checkout sum, never payload lengths);
     * buffers_live is CHECKED-OUT, buffers_peak its high-water,
     * buffers_total the pool CAPACITY. */
    if (!f->session) {                  /* like the target's driver_ready
                                         * gate: a torn-down session has
                                         * NOTHING allocated or checked
                                         * out — never stale facts        */
        out->bytes_live = 0ull;
        out->bytes_peak = 0ull;
        out->bytes_total = 0ull;
        out->buffers_live = 0u;
        out->buffers_peak = 0u;
        out->buffers_total = 0u;
        return VDOG_OK;
    }
    out->bytes_live = (uint64_t)f->pool_n * FAKE_SLOT_BYTES;
    out->bytes_peak = out->bytes_live;
    out->bytes_total = out->bytes_live;
    out->buffers_live = f->live_now;
    out->buffers_peak = f->live_peak;
    out->buffers_total = f->pool_n;
    return VDOG_OK;
}

uint8_t fake_consumer_held(void)
{
    return vdog_capture_consumer_held(&g_cap);
}

static void fake_all_returned(void *ctx)
{
    fake_t *f = (fake_t *)ctx;
    /* The core calls this hook whenever the last consumer checkout
     * returns — INCLUDING ordinary releases in an ACTIVE session. The
     * target adapter deinits only when a shutdown is pending
     * (defer_deinit); the fake mirrors that gate exactly (reviewer P2,
     * round 8): dropping the pool on an ordinary release made the live
     * pool read zero while acquisition continued. Deferred deinit runs
     * HERE — never at stop — so the core's post-hook allocator refresh
     * stays observable (round 5). */
    if (f->defer_deinit && vdog_capture_consumer_held(&g_cap) == 0u) {
        f->defer_deinit = 0u;
        f->session = 0u;
        f->all_returned_events++;   /* counts REAL deferred teardowns,
                                     * the adapter's observable effect
                                     * (esp_camera_deinit) equivalent    */
    }
}

const vdog_capture_driver_t g_driver = {
    fake_start, fake_stop, fake_acquire, fake_release,
    fake_alloc_stats, fake_all_returned,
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
    /* Leak proof under the UNIFIED allocator semantics: every CHECKED-
     * OUT slot has been returned (live_now / buffers_live == 0). The
     * committed pool bytes are session state, not a leak — they fall to
     * 0 when the session tears down. */
    vdog_capture_metrics_t m = snap();
    TEST_ASSERT_EQUAL_UINT32(0u, m.buffers_live);
    TEST_ASSERT_EQUAL_UINT(g_fake.acquire_events, g_fake.release_events);
    TEST_ASSERT_EQUAL_UINT8(0u, g_fake.live_now);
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
        if (o->empty_scan) {
            /* nothing: SOS immediately followed by the next marker —
             * a scan HEADER with zero entropy data (reviewer P2)     */
        } else if (o->rst_only) {
            b[i++] = 0xFFu; b[i++] = 0xD0u;              /* RST0 is NOT   */
            /* entropy data (T.81 B.2.4.4) — still an empty scan           */
        } else if (o->ff00_multifill) {
            b[i++] = 0xFFu; b[i++] = 0xFFu; b[i++] = 0x00u;
            /* two FF before the stuffed zero: each coded 0xFF needs its
             * OWN 0x00; extra FF octets are not fill there (round 4)      */
        } else {
            b[i++] = 0x11u; b[i++] = 0x22u;              /* real entropy  */
            if (o->stuffing) {
                b[i++] = 0xFFu; b[i++] = 0x00u;          /* FF 00 stuffed */
                b[i++] = 0xFFu; b[i++] = 0xD0u;          /* RST0          */
                b[i++] = 0xFFu; b[i++] = 0x00u;
            }
            if (o->fill_before_rst) {
                b[i++] = 0xFFu;                   /* FF fill run (T.81    */
                b[i++] = 0xFFu;                   /*  B.2.4.4) before an  */
                b[i++] = 0xFFu;                   /* in-scan restart      */
                b[i++] = 0xD1u;
            }
            b[i++] = 0x33u;
            if (o->scanless_sof) {
                /* byte-IDENTICAL second SOF0 header after the scan
                 * payload: dimensions and size are legal, so only the
                 * single-frame rule can reject it (reviewer P2 round 6) */
                b[i++] = 0xFFu; b[i++] = o->sof_marker;
                i = put16(b, i, 17u);
                b[i++] = 0x08u;
                i = put16(b, i, o->sof_h);
                i = put16(b, i, o->sof_w);
                b[i++] = 0x03u;
                b[i++] = 0x01u; b[i++] = 0x22u; b[i++] = 0x00u;
                b[i++] = 0x02u; b[i++] = 0x11u; b[i++] = 0x01u;
                b[i++] = 0x03u; b[i++] = 0x11u; b[i++] = 0x01u;
            }
        }
    }
    if (o->reserved_no_len) {
        b[i++] = 0xFFu; b[i++] = 0xF0u;                  /* reserved JPG  */
        /* extension consumed in-scan without its length => the segment
         * walk MUST validate it (reviewer P2 round 3)                    */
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
