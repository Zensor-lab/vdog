/*
 * vdog portable capture core — implementation (package 1.3, plan A2).
 * Pure scanning/decision code: no allocation, no SDK, no runtime, no pin
 * claims. See vdog_capture.h for the contract.
 */
#include <stddef.h>
#include <string.h>

#include "vdog_capture.h"

/* Reviewed candidate map (hardware/prototype-a/pin-map.csv rows;
 * CANDIDATE_NOT_APPROVED — provisional until 0.3/E07). */
const vdog_capture_pin_map_t vdog_capture_reviewed_map = {
    /* Y2..Y9 (D0..D7) */ 15, 17, 18, 16, 14, 12, 11, 48,
    /* XCLK          */ 10,
    /* PCLK/VSYNC/HREF */ 13, 38, 47,
    /* SCCB SDA/SCL  */ 40, 39,
    /* PWDN/RESET    */ -1, -1,
};

static const char *const g_verdict_names[] = {
    "ok", "zero_len", "oversize", "no_soi", "no_eoi", "truncated",
    "malformed", "sof_missing", "sof_mismatch", "sof_overbound",
    "no_scan", "bad_profile",
};

const char *vdog_jpeg_verdict_name(vdog_jpeg_verdict_t verdict)
{
    if ((unsigned)verdict >=
        sizeof(g_verdict_names) / sizeof(g_verdict_names[0])) {
        return "malformed";
    }
    return g_verdict_names[(unsigned)verdict];
}

/* ---- JPEG structure validation (media-v1; ITU-T T.81 marker classes) -- */

#define M_TEM       0x01u /* TEM: standalone, no length field               */
#define M_SOI       0xD8u
#define M_EOI       0xD9u
#define M_DHT       0xC4u
#define M_SOS       0xDAu

/* SOF set per ITU-T T.81 (lead finding 1): C0-C3, C5-C7, C9-CB, CD-CF.
 * Explicitly NOT C4 (DHT), C8 (JPG), CC (DAC) — and NOT D0-DF (DQT is DB,
 * DRI is DD, RSTn are D0-D7: none of them is ever parsed as SOF). */
static int marker_is_sof(unsigned code)
{
    if (code >= 0xC0u && code <= 0xC3u) { return 1; }
    if (code >= 0xC5u && code <= 0xC7u) { return 1; }
    if (code >= 0xC9u && code <= 0xCBu) { return 1; }
    if (code >= 0xCDu && code <= 0xCFu) { return 1; }
    return 0;
}

/* Standalone 2-byte markers with NO length field: TEM and RSTn (SOI/EOI
 * are handled explicitly). */
static int marker_is_standalone(unsigned code)
{
    if (code == M_TEM) { return 1; }
    if (code >= 0xD0u && code <= 0xD7u) { return 1; }
    return 0;
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

/* Bounds checked by the PARSER, never trusted from the caller. */
vdog_jpeg_verdict_t vdog_capture_validate_jpeg(const uint8_t *data,
                                               size_t len,
                                               uint16_t want_w,
                                               uint16_t want_h)
{
    size_t i;
    int saw_sof = 0;
    int saw_scan = 0;

    if (len == 0u) {
        return VDOG_JPEG_ZERO_LEN;    /* checked before any dereference     */
    }
    if (len > (size_t)VDOG_CAPTURE_MAX_FRAME_BYTES) {
        return VDOG_JPEG_OVERSIZE;    /* dropped before any parse           */
    }
    if (data == NULL) {
        return VDOG_JPEG_MALFORMED;   /* caller bug with len > 0            */
    }
    if (want_w == 0u || want_w > (uint16_t)VDOG_SENSOR_DIM_MAX ||
        want_h == 0u || want_h > (uint16_t)VDOG_SENSOR_DIM_MAX) {
        return VDOG_JPEG_BAD_PROFILE;
    }
    if (len < 2u) {
        return VDOG_JPEG_NO_SOI;    /* one byte can never hold an FFD8 pair */
    }
    if (!(data[0] == 0xFFu && data[1] == M_SOI)) {
        return VDOG_JPEG_NO_SOI;
    }
    /* EOI must be the exact final two bytes: this single check covers a
     * missing EOI AND trailing bytes after it. */
    if (!(len >= 4u && data[len - 2u] == 0xFFu && data[len - 1u] == M_EOI)) {
        return VDOG_JPEG_NO_EOI;
    }

    i = 2u;
    for (;;) {
        unsigned code;
        uint16_t seglen;

        if (i >= len) {
            /* A segment ran exactly to the tail: the terminating EOI
             * (pinned at len-2 by the tail check) was swallowed — the
             * marker stream never ended properly. */
            return VDOG_JPEG_TRUNCATED;
        }
        /* Between markers every byte must be a 0xFF (fill) octet. */
        if (data[i] != 0xFFu) {
            return VDOG_JPEG_MALFORMED;
        }
        while (i < len && data[i] == 0xFFu) {
            ++i;                      /* consume fill 0xFF octets           */
        }
        if (i >= len) {
            return VDOG_JPEG_TRUNCATED; /* marker run reached the tail      */
        }
        code = data[i++];
        if (code == 0x00u) {
            return VDOG_JPEG_MALFORMED; /* FF 00 belongs to entropy only    */
        }
        if (marker_is_standalone(code)) {
            continue;                 /* TEM / RSTn: no length field        */
        }
        if (code == M_EOI) {
            /* Valid only as the terminating marker (the tail check above
             * already pins FFD9 at len-2; anything after an EOI here is
             * trailing data). */
            if (i == len && saw_sof) {
                /* A frame is not a frame without at least one scan
                 * (reviewer P2): SOF + EOI with no SOS anywhere is
                 * NO_SCAN, never OK. */
                if (!saw_scan) {
                    return VDOG_JPEG_NO_SCAN;
                }
                return VDOG_JPEG_OK;
            }
            return (i != len) ? VDOG_JPEG_MALFORMED
                              : VDOG_JPEG_SOF_MISSING;
        }
        if (code == M_SOI) {
            return VDOG_JPEG_MALFORMED; /* nested SOI                       */
        }

        /* Everything else is length-bearing: SOF (exact set), DHT, DQT,
         * DRI, APPn, COM, DNL and reserved parameterised markers — all
         * skipped by their 2-byte length (which includes itself). */
        if (i + 2u > len) {
            return VDOG_JPEG_TRUNCATED;
        }
        seglen = be16(data + i);
        if (marker_is_sof(code)) {
            uint16_t h, w;
            if (saw_sof) {
                /* Exactly ONE frame header per image: the supported
                 * payload class is non-hierarchical (T.81 B.2.2/B.3 —
                 * baseline/extended sequential & progressive DCT, all
                 * single-frame). A second SOF could otherwise inherit
                 * saw_scan from the first frame and reach EOI with NO
                 * scan of its own (reviewer P2, round 6). */
                return VDOG_JPEG_MALFORMED;
            }
            if (seglen < 8u) {
                return VDOG_JPEG_MALFORMED; /* prec + h + w + >=1 component */
            }
            if (i + (size_t)seglen > len) {
                return VDOG_JPEG_TRUNCATED;
            }
            h = be16(data + i + 3u);
            w = be16(data + i + 5u);
            if (h == 0u || h > (uint16_t)VDOG_SENSOR_DIM_MAX ||
                w == 0u || w > (uint16_t)VDOG_SENSOR_DIM_MAX) {
                return VDOG_JPEG_SOF_OVERBOUND;
            }
            if (h != want_h || w != want_w) {
                return VDOG_JPEG_SOF_MISMATCH;
            }
            saw_sof = 1;
            i += (size_t)seglen;
            continue;
        }
        if (code == M_SOS) {
            if (seglen < 8u) {
                return VDOG_JPEG_MALFORMED; /* scan header >= 8 bytes       */
            }
            if (i + (size_t)seglen > len) {
                return VDOG_JPEG_TRUNCATED;
            }
            i += (size_t)seglen;
            if (!saw_sof) {
                return VDOG_JPEG_SOF_MISSING; /* SOS without any SOF        */
            }
            saw_scan = 1;             /* the scan header exists (P2)        */
            /* Entropy-coded data (T.81 B.2.4.4): FF 00 stuffed FF,
             * restart markers (RSTn) and FF fill runs all stay INSIDE
             * the scan (reviewer P2 — a fill run before an in-scan
             * restart is legal and must not eject the walk); only a
             * real marker returns to the segment walk. Multi-scan
             * streams continue. */
            size_t scan_data = 0u;    /* real entropy octets in THIS scan   */
            for (;;) {
                size_t start = i;
                unsigned fill = 0u;
                unsigned c;
                if (i < len && data[i] != 0xFFu) {
                    ++i;              /* plain entropy octet                */
                    ++scan_data;
                    continue;
                }
                while (i < len && data[i] == 0xFFu) {
                    ++i;                /* fill octets belong before        */
                    ++fill;             /* MARKERS (B.1.1.2) — counted here */
                }
                if (i >= len) {
                    return VDOG_JPEG_TRUNCATED; /* entropy never terminated */
                }
                c = data[i];
                /* Maximal FF run: the code byte decides for the WHOLE run
                 * (T.81 B.2.4.4 — fill octets before a marker, stuffed
                 * FF 00, and in-scan RSTn/TEM all keep the scan open; a
                 * real marker owns the entire run and returns to the
                 * segment walk from its start). */
                /* T.81 B.2.4.4 — the ONLY codes that live inside a scan
                 * are 0x00 (stuffed FF), 0x01 (TEM) and 0xD0-0xD7 (RSTn),
                 * each possibly preceded by a maximal FF fill run (B.1.1.2).
                 * Everything else — reserved 02-BF, JPG extensions F0-F7,
                 * EOI, a next SOF/SOS — is a real marker: rewind over the
                 * whole FF run and let the SEGMENT WALK validate its length
                 * (reviewer P2: reserved markers must not be swallowed
                 * without their length field). */
                if (c == 0x00u) {
                    /* A stuffed 0x00 escapes ONE coded 0xFF: the run must
                     * be exactly one FF. Extra FF octets before a 0x00 are
                     * not fill (fill precedes markers only) — malformed
                     * (reviewer P2 round 4, T.81 B.2.4.4). */
                    if (fill != 1u) {
                        return VDOG_JPEG_MALFORMED;
                    }
                    ++i;              /* consumes the code octet            */
                    ++scan_data;      /* stuffed FF IS entropy data         */
                    continue;
                }
                if (c == 0x01u || (c >= 0xD0u && c <= 0xD7u)) {
                    ++i;              /* consumes the code octet (i already */
                    continue;         /* sits past the fill run). Bare      */
                }                     /* RSTn/TEM is not entropy data       */
                if (scan_data == 0u) {
                    return VDOG_JPEG_NO_SCAN; /* scan header, zero entropy  */
                }
                i = start;            /* real marker: back to the walk      */
                break;
            }
            continue;
        }
        /* Generic length-bearing segment (APPn E0-EF, DQT DB, DHT C4,
         * DRI DD, COM FE, C8, CC, DC, reserved 02-BF...): skip by length.
         * Never interpreted — DQT in particular is NOT SOF. */
        if (seglen < 2u) {
            return VDOG_JPEG_MALFORMED;
        }
        if (i + (size_t)seglen > len) {
            return VDOG_JPEG_TRUNCATED;
        }
        i += (size_t)seglen;
    }
}

/* ---- capture context lifecycle ---------------------------------------- */

/* Process-wide delivery identity (reviewer P1, round 3): per-capture
 * counters restart at 0 after re-initialization, so a driver descriptor
 * reused across a clean shutdown/restart could match a delivery copy the
 * consumer retained from the PREVIOUS session. This counter only moves
 * forward for the lifetime of the image — a stale serial is therefore
 * permanently stale, regardless of how often the capture is re-created. */
static uint64_t s_delivery_serial;

static void refresh_alloc(vdog_capture_t *c)
{
    vdog_capture_alloc_stats_t s;

    /* Allocator facts come from the driver (plan A2d): the target pool
     * is allocated at init and stays allocated between frames, so
     * payload lengths are NOT the allocator's live/peak/total. */
    if (c->driver->alloc_stats != NULL &&
        c->driver->alloc_stats(c->driver_ctx, &s) == VDOG_OK) {
        c->m.bytes_live = s.bytes_live;
        if (s.bytes_peak > c->m.bytes_peak) {
            c->m.bytes_peak = s.bytes_peak;
        }
        c->m.bytes_total = s.bytes_total;
        c->m.buffers_live = s.buffers_live;
        if (s.buffers_peak > c->m.buffers_peak) {
            c->m.buffers_peak = s.buffers_peak;
        }
        c->m.buffers_total = s.buffers_total;
    }
}

static void account_acquire(vdog_capture_t *c, size_t len)
{
    vdog_capture_metrics_t *m = &c->m;

    if (c->driver->alloc_stats != NULL) {
        refresh_alloc(c);             /* driver-reported facts            */
        return;
    }
    m->buffers_live++;                /* host fallback: payload-sized     */
    if (m->buffers_live > m->buffers_peak) {
        m->buffers_peak = m->buffers_live;
    }
    m->buffers_total++;
    m->bytes_live += (uint64_t)len;
    if (m->bytes_live > m->bytes_peak) {
        m->bytes_peak = m->bytes_live;
    }
    m->bytes_total += (uint64_t)len;
}

static void account_release(vdog_capture_t *c, size_t len)
{
    vdog_capture_metrics_t *m = &c->m;

    if (c->driver->alloc_stats != NULL) {
        refresh_alloc(c);             /* driver-reported facts            */
        return;
    }
    if (m->buffers_live == 0u) {
        return; /* guarded by callers; belt-and-braces                      */
    }
    m->buffers_live--;
    if ((uint64_t)len <= m->bytes_live) {
        m->bytes_live -= (uint64_t)len;
    } else {
        m->bytes_live = 0u;
    }
}

static void recount_fps(vdog_capture_t *c)
{
    vdog_capture_metrics_t *m = &c->m;

    if (m->retained_frames >= 2u && m->last_retained_t_us >
        m->first_retained_t_us) {
        m->measured_fps_milli =
            ((m->retained_frames - 1u) * 1000000000ull) /
            (m->last_retained_t_us - m->first_retained_t_us);
    } else {
        m->measured_fps_milli = 0u;   /* not yet measurable — never nominal */
    }
}

static void count_invalid(vdog_capture_t *c, vdog_jpeg_verdict_t v)
{
    c->m.frames_invalid++;
    /* OVERSIZE never reaches here: step() counts it as a DROP
     * (dropped_oversize), never an invalid frame. The default arm catches
     * only BAD_PROFILE, which init already excluded. */
    switch (v) {
    case VDOG_JPEG_ZERO_LEN:      c->m.invalid_zero_len++;      break;
    case VDOG_JPEG_NO_SOI:        c->m.invalid_no_soi++;        break;
    case VDOG_JPEG_NO_EOI:        c->m.invalid_no_eoi++;        break;
    case VDOG_JPEG_TRUNCATED:     c->m.invalid_truncated++;     break;
    case VDOG_JPEG_MALFORMED:     c->m.invalid_malformed++;     break;
    case VDOG_JPEG_SOF_MISSING:   c->m.invalid_sof_missing++;   break;
    case VDOG_JPEG_SOF_MISMATCH:  c->m.invalid_sof_mismatch++;  break;
    case VDOG_JPEG_SOF_OVERBOUND: c->m.invalid_sof_overbound++; break;
    case VDOG_JPEG_NO_SCAN:       c->m.invalid_no_scan++;       break;
    default:                      c->m.invalid_bad_profile++;   break;
    }
}

int vdog_capture_init(vdog_capture_t *c,
                      const vdog_capture_driver_t *driver,
                      void *driver_ctx,
                      const vdog_sensor_config_t *config,
                      uint8_t queue_capacity)
{
    uint16_t w = 0u, h = 0u;
    int r;

    if (c == NULL || driver == NULL || config == NULL ||
        driver->start == NULL || driver->stop == NULL ||
        driver->acquire == NULL || driver->release == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    r = vdog_sensor_check_config(config);
    if (r != VDOG_OK) {
        return r;                     /* keep the specific sensor verdict   */
    }
    if (vdog_sensor_profile_dims(config->profile, &w, &h) != VDOG_OK) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (queue_capacity < VDOG_CAPTURE_QUEUE_CAP_MIN ||
        queue_capacity > VDOG_CAPTURE_QUEUE_CAP_MAX) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(c, 0, sizeof(*c));
    c->driver = driver;
    c->driver_ctx = driver_ctx;
    c->want_w = w;
    c->want_h = h;
    c->nominal_fps = config->nominal_fps;
    c->queue_capacity = queue_capacity;
    c->state = VDOG_CAPTURE_STATE_NEW;
    if (driver->alloc_stats != NULL) {
        refresh_alloc(c);             /* init-time snapshot: the pool is
                                       * already allocated when a driver
                                       * reports allocator facts          */
    }
    return VDOG_OK;
}

int vdog_capture_start(vdog_capture_t *c)
{
    int r;

    if (c == NULL || c->driver == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (c->state == VDOG_CAPTURE_STATE_SHUTDOWN) {
        return VDOG_ERR_CAPTURE_SHUTDOWN;
    }
    if (c->state == VDOG_CAPTURE_STATE_STARTED) {
        return VDOG_ERR_CAPTURE_STATE;
    }
    r = c->driver->start(c->driver_ctx);
    if (r != VDOG_OK) {
        return r;                     /* state stays NEW: retry allowed     */
    }
    c->state = VDOG_CAPTURE_STATE_STARTED;
    return VDOG_OK;
}

int vdog_capture_step(vdog_capture_t *c)
{
    vdog_capture_frame_t frame;
    vdog_jpeg_verdict_t verdict;
    int r;

    if (c == NULL || c->driver == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (c->state == VDOG_CAPTURE_STATE_SHUTDOWN) {
        return VDOG_ERR_CAPTURE_SHUTDOWN;   /* no acquire after shutdown    */
    }
    if (c->state != VDOG_CAPTURE_STATE_STARTED) {
        return VDOG_ERR_CAPTURE_STATE;
    }

    r = c->driver->acquire(c->driver_ctx, &frame);
    if (r != VDOG_OK) {
        c->m.acquire_failures++;            /* pool exhaustion: distinct    */
        return (int)VDOG_CAPTURE_ACQUIRE_FAILED;
    }
    account_acquire(c, frame.len);

    verdict = vdog_capture_validate_jpeg(frame.data, frame.len,
                                         c->want_w, c->want_h);
    if (verdict == VDOG_JPEG_OVERSIZE) {
        c->m.frames_dropped++;              /* media-v1: dropped counter    */
        c->m.dropped_oversize++;
        c->driver->release(c->driver_ctx, &frame);
        account_release(c, frame.len);
        return (int)VDOG_CAPTURE_DROP_OVERSIZE;
    }
    if (verdict != VDOG_JPEG_OK) {
        count_invalid(c, verdict);
        c->driver->release(c->driver_ctx, &frame);
        account_release(c, frame.len);
        return (int)VDOG_CAPTURE_INVALID;
    }
    /* Strictly increasing t_us over RETAINED frames (media-format §3): a
     * duplicate or backwards timestamp drops the later frame — capture
     * time is never falsified. */
    if (c->m.retained_frames >= 1u && frame.t_us <= c->m.last_retained_t_us) {
        c->m.dropped_timestamp_tie++;
        c->m.frames_dropped++;
        c->driver->release(c->driver_ctx, &frame);
        account_release(c, frame.len);
        return (int)VDOG_CAPTURE_DROP_TS_TIE;
    }
    if (c->queue_len >= c->queue_capacity) {
        c->m.dropped_queue_full++;
        c->m.frames_dropped++;
        c->driver->release(c->driver_ctx, &frame);
        account_release(c, frame.len);
        return (int)VDOG_CAPTURE_DROP_QUEUE_FULL;
    }

    c->slots[c->queue_len++] = frame;       /* buffer owned by the queue    */
    c->m.frames_accepted++;
    c->m.retained_frames++;
    if (c->m.retained_frames == 1u) {
        c->m.first_retained_t_us = frame.t_us;
    }
    c->m.last_retained_t_us = frame.t_us;
    recount_fps(c);
    return (int)VDOG_CAPTURE_ENQUEUED;
}

int vdog_capture_pop(vdog_capture_t *c, vdog_capture_frame_t *out)
{
    uint8_t k;
    uint64_t next;

    if (c == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (c->state == VDOG_CAPTURE_STATE_SHUTDOWN) {
        return VDOG_ERR_CAPTURE_SHUTDOWN;
    }
    if (c->queue_len == 0u) {
        return VDOG_ERR_CAPTURE_EMPTY;
    }
    if (c->held_len >= VDOG_CAPTURE_QUEUE_CAP_MAX) {
        return VDOG_ERR_CAPTURE_STATE;  /* consumer-outstanding bound hit:  */
    }                                   /* frame stays queued, nothing lost */
    *out = c->slots[0];
    for (k = 1u; k < c->queue_len; ++k) {
        c->slots[k - 1u] = c->slots[k];
    }
    c->queue_len--;
    next = __atomic_add_fetch(&s_delivery_serial, 1ull,
                                  __ATOMIC_SEQ_CST);
    out->serial = next;                 /* per-delivery identity (P1):     */
    c->next_serial = next;              /* never resets across sessions,   */
    c->held[c->held_len++] = *out;      /* so stale copies stay stale      */
    return VDOG_OK;
}

int vdog_capture_release(vdog_capture_t *c, const vdog_capture_frame_t *frame)
{
    uint8_t k;

    if (c == NULL || c->driver == NULL || frame == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Identity: only a frame THIS context handed out via pop and not yet
     * released can be released — a double release, a forged frame or a
     * frame still owned by the queue is refused without touching the
     * driver, so buffers_live can never be corrupted by a misbehaving
     * consumer. */
    for (k = 0u; k < c->held_len; ++k) {
        if (c->held[k].token == frame->token &&
            c->held[k].data == frame->data &&
            c->held[k].len == frame->len &&
            c->held[k].serial == frame->serial) {
            break;
        }
    }
    if (k >= c->held_len) {
        return VDOG_ERR_INVALID_ARG;    /* not an OUTSTANDING DELIVERY: the
                                         * serial separates a stale copy of
                                         * an earlier delivery from a live
                                         * one reusing the same driver
                                         * buffer (reviewer P1) */
    }
    for (; k + 1u < c->held_len; ++k) {
        c->held[k] = c->held[k + 1u];
    }
    c->held_len--;
    c->driver->release(c->driver_ctx, frame);
    account_release(c, frame->len);
    if (c->held_len == 0u && c->driver->all_returned != NULL) {
        c->driver->all_returned(c->driver_ctx); /* unblock deferred teardown */
        refresh_alloc(c);       /* a completed deferred teardown freed the
                                 * pool — publish the final facts so metrics
                                 * never report a freed pool as live        */
    }
    return VDOG_OK;
}

int vdog_capture_shutdown(vdog_capture_t *c)
{
    uint8_t k;

    if (c == NULL || c->driver == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (c->state == VDOG_CAPTURE_STATE_SHUTDOWN) {
        return VDOG_OK;                     /* idempotent                   */
    }
    if (c->state == VDOG_CAPTURE_STATE_STARTED) {
        (void)c->driver->stop(c->driver_ctx);
    }
    for (k = 0u; k < c->queue_len; ++k) {   /* drain: each buffer released  */
        c->driver->release(c->driver_ctx, &c->slots[k]);
        account_release(c, c->slots[k].len);
    }
    c->queue_len = 0u;
    refresh_alloc(c);                        /* allocator facts after drain  */
    c->state = VDOG_CAPTURE_STATE_SHUTDOWN;
    /* Success covers the core's scope; a driver with consumer-held frames
     * outstanding (vdog_capture_consumer_held) defers its OWN teardown —
     * release of the last frame re-enters the driver via all_returned. */
    return VDOG_OK;
}

int vdog_capture_metrics(const vdog_capture_t *c,
                         vdog_capture_metrics_t *out)
{
    if (c == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out = c->m;
    return VDOG_OK;
}

uint8_t vdog_capture_consumer_held(const vdog_capture_t *c)
{
    return (c == NULL) ? 0u : c->held_len;
}

uint64_t vdog_capture_delivery_serial(const vdog_capture_t *c)
{
    return (c == NULL) ? 0ull : c->next_serial;
}

int vdog_capture_refresh_alloc(vdog_capture_t *c)
{
    if (c == NULL || c->driver == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (c->driver->alloc_stats != NULL) {
        refresh_alloc(c);
    }
    return VDOG_OK;
}

/* Singleton-owner ticket (reviewer P1, round 3): a driver whose teardown
 * is deferred stays CLAIMED until the teardown actually completes, so no
 * init — from the same handle or a fresh one — can slip in and free
 * buffers the consumer still holds while the old session drains. */
int vdog_capture_owner_claim(vdog_capture_owner_t *o, const void *h)
{
    const void *expected = NULL;

    if (o == NULL || h == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* One winner even if two init paths race (reviewer P2 round 4): the
     * claim is a compare-and-swap, not a load-then-store. */
    if (__atomic_compare_exchange_n(&o->owner, &expected, h, 0,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        return VDOG_OK;
    }
    return VDOG_ERR_CAMERA_OWNED;     /* active OR deferred-teardown pending */
}

void vdog_capture_owner_release(vdog_capture_owner_t *o, const void *h)
{
    const void *expected = h;

    if (o == NULL || h == NULL) {
        return;
    }
    (void)__atomic_compare_exchange_n(&o->owner, &expected, NULL, 0,
                                      __ATOMIC_SEQ_CST,
                                      __ATOMIC_SEQ_CST); /* owner only      */
}

uint8_t vdog_capture_owner_holds(const vdog_capture_owner_t *o,
                                 const void *h)
{
    if (o == NULL || h == NULL) {
        return 0u;
    }
    return (__atomic_load_n(&((vdog_capture_owner_t *)o)->owner,
                            __ATOMIC_SEQ_CST) == h) ? 1u : 0u;
}

int vdog_capture_identity_gate(const vdog_sensor_id_t *probed,
                               const vdog_sensor_config_t *config)
{
    vdog_sensor_id_t expected;
    int r;

    /* Reviewer P2: frames may only flow on a MEASURED, qualified
     * identity that MATCHES the CONFIGURED expectation — a stubbed or
     * contradicted sensor never reaches delivery. Pure + host-tested;
     * the adapter enforces it in vdog_camera_start. */
    if (probed == NULL || config == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (probed->probed == 0u) {
        return VDOG_ERR_SENSOR_REJECT;  /* never probed: nothing measured   */
    }
    r = vdog_sensor_accept_probe(probed);
    if (r != VDOG_OK) {
        return r;                       /* specific UNKNOWN/UNQUALIFIED/... */
    }
    vdog_sensor_id_from_config(config->expected_kind, &expected);
    return vdog_sensor_compare(probed, &expected);
}

int vdog_capture_get_config(const vdog_capture_t *c,
                            uint16_t *w, uint16_t *h, uint16_t *nominal_fps)
{
    if (c == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (w != NULL) {
        *w = c->want_w;
    }
    if (h != NULL) {
        *h = c->want_h;
    }
    if (nominal_fps != NULL) {
        *nominal_fps = c->nominal_fps;
    }
    return VDOG_OK;
}

/* ---- A2e reviewed pin-map cross-check (claim gate, never approval) ---- */

typedef struct {
    const char *name;                        /* for why-strings             */
    const int8_t *gpio;
    const char *expected_role;
} pin_expect_t;

static int check_one_gpio(int8_t gpio, const char *why_pin,
                          const char *expected_role, const char **why)
{
    const char *role = NULL;
    vdog_straps_claim_t claim;

    claim = vdog_straps_check_claim((uint8_t)gpio, VDOG_STRAPS_CLAIM_CAMERA,
                                    &role);
    if (claim != VDOG_STRAPS_PROVISIONAL) {
        if (why != NULL) {
            *why = why_pin;
        }
        return VDOG_ERR_CAPTURE_PINMAP;
    }
    /* Claimant-blind gate: PROVISIONAL alone is NOT sufficient (finding 2)
     * — the role must be EXACTLY the expected camera role. */
    if (role == NULL || strcmp(role, expected_role) != 0) {
        if (why != NULL) {
            *why = why_pin;
        }
        return VDOG_ERR_CAPTURE_PINMAP;
    }
    return VDOG_OK;
}

int vdog_capture_check_pin_map(const vdog_capture_pin_map_t *map,
                               const char **why)
{
    static const char *const why_pwdn =
        "pwdn/reset must be exactly -1 on this module";
    static const char *const why_dup = "duplicate camera GPIO";
    static const char *const why_y2 = "Y2 is not a PROVISIONAL CAM_DATA pin";
    static const char *const why_y3 = "Y3 is not a PROVISIONAL CAM_DATA pin";
    static const char *const why_y4 = "Y4 is not a PROVISIONAL CAM_DATA pin";
    static const char *const why_y5 = "Y5 is not a PROVISIONAL CAM_DATA pin";
    static const char *const why_y6 = "Y6 is not a PROVISIONAL CAM_DATA pin";
    static const char *const why_y7 = "Y7 is not a PROVISIONAL CAM_DATA pin";
    static const char *const why_y8 = "Y8 is not a PROVISIONAL CAM_DATA pin";
    static const char *const why_y9 = "Y9 is not a PROVISIONAL CAM_DATA pin";
    static const char *const why_xclk = "XCLK is not a PROVISIONAL CAM_XCLK pin";
    static const char *const why_pclk = "PCLK is not a PROVISIONAL CAM_SYNC pin";
    static const char *const why_vsync = "VSYNC is not a PROVISIONAL CAM_SYNC pin";
    static const char *const why_href = "HREF is not a PROVISIONAL CAM_SYNC pin";
    static const char *const why_sda = "SCCB_SDA is not a PROVISIONAL CAM_SCCB pin";
    static const char *const why_scl = "SCCB_SCL is not a PROVISIONAL CAM_SCCB pin";
    const int8_t *active[14];
    const char *const *why_one[14];
    size_t a, b;

    if (map == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (map->pwdn != -1 || map->reset != -1) {
        if (why != NULL) {
            *why = why_pwdn;
        }
        return VDOG_ERR_CAPTURE_PINMAP;
    }

    active[0] = &map->y2;    why_one[0] = &why_y2;
    active[1] = &map->y3;    why_one[1] = &why_y3;
    active[2] = &map->y4;    why_one[2] = &why_y4;
    active[3] = &map->y5;    why_one[3] = &why_y5;
    active[4] = &map->y6;    why_one[4] = &why_y6;
    active[5] = &map->y7;    why_one[5] = &why_y7;
    active[6] = &map->y8;    why_one[6] = &why_y8;
    active[7] = &map->y9;    why_one[7] = &why_y9;
    active[8] = &map->xclk;  why_one[8] = &why_xclk;
    active[9] = &map->pclk;  why_one[9] = &why_pclk;
    active[10] = &map->vsync; why_one[10] = &why_vsync;
    active[11] = &map->href; why_one[11] = &why_href;
    active[12] = &map->sccb_sda; why_one[12] = &why_sda;
    active[13] = &map->sccb_scl; why_one[13] = &why_scl;

    /* Pairwise uniqueness across the 14 active GPIOs. */
    for (a = 0u; a < 14u; ++a) {
        for (b = a + 1u; b < 14u; ++b) {
            if (*active[a] == *active[b]) {
                if (why != NULL) {
                    *why = why_dup;
                }
                return VDOG_ERR_CAPTURE_PINMAP;
            }
        }
    }

    for (a = 0u; a < 8u; ++a) {
        if (check_one_gpio(*active[a], *why_one[a],
                           VDOG_STRAPS_ROLE_CAM_DATA, why) != VDOG_OK) {
            return VDOG_ERR_CAPTURE_PINMAP;
        }
    }
    if (check_one_gpio(*active[8], *why_one[8],
                       VDOG_STRAPS_ROLE_CAM_XCLK, why) != VDOG_OK) {
        return VDOG_ERR_CAPTURE_PINMAP;
    }
    for (a = 9u; a <= 11u; ++a) {
        if (check_one_gpio(*active[a], *why_one[a],
                           VDOG_STRAPS_ROLE_CAM_SYNC, why) != VDOG_OK) {
            return VDOG_ERR_CAPTURE_PINMAP;
        }
    }
    for (a = 12u; a <= 13u; ++a) {
        if (check_one_gpio(*active[a], *why_one[a],
                           VDOG_STRAPS_ROLE_CAM_SCCB, why) != VDOG_OK) {
            return VDOG_ERR_CAPTURE_PINMAP;
        }
    }
    return VDOG_OK;
}
