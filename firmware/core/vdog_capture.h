/*
 * vdog portable capture core (package 1.3, plan A2 —
 * docs/plans/1.3-assignment.md). Pure C11, host-tested; the identical
 * sources build in the host `native` test environment and for the target
 * through components/vdog_camera. The runtime frame source is reached
 * ONLY through the injected vtable below, so this module links no SDK and
 * claims no pin: the target-side adapter (components/vdog_camera)
 * implements the vtable, stamps timestamps and owns buffer lifetimes on
 * the device; the host fake driver does the same against a pool +
 * allocator for the HOST suite.
 *
 * Contract (media-format.md §2–§3, media-v1 bounds — the parser enforces
 * them, never the caller):
 *   - dimensions positive, each <= VDOG_SENSOR_DIM_MAX (1600);
 *   - frame size 1..2,097,152 bytes; oversized frames are DROPPED with a
 *     dedicated counter before any parse;
 *   - JPEG structure: SOI FFD8 at offset 0; EOI FFD9 as the exact final
 *     two bytes (trailing bytes after EOI are rejected); ITU-T T.81
 *     marker walk with explicit SOF set (C0-C3, C5-C7, C9-CB, CD-CF),
 *     standalone no-length markers (TEM 0x01, RSTn D0-D7) and
 *     length-bearing segments (APPn, DQT, DHT, DRI, COM, ...) skipped by
 *     length — DQT is never misparsed as SOF;
 *   - every SOF before SOS must state EXACTLY the configured profile
 *     dimensions; entropy data after SOS skips FF 00 stuffing and RSTn
 *     until the terminating marker;
 *   - timestamps (t_us, microseconds since boot) strictly increase over
 *     RETAINED frames; a duplicate or non-monotonic timestamp drops the
 *     later frame with a dedicated counter — capture time is never
 *     falsified.
 *
 * Ownership lifecycle (single path, zero leaks):
 *   acquire -> timestamp -> validate -> enqueue/deliver -> release.
 * Every acquired buffer is released exactly once on every path, including
 * validation-fail, queue-full, oversize, timestamp-drop and shutdown
 * paths. Queue capacity defaults to the two-buffer pool size (1..8);
 * queue-full and driver pool exhaustion (acquire failure) are DISTINCT
 * conditions with distinct counters.
 *
 * Telemetry is MEASURED only: accepted/drop/invalid counters, FPS derived
 * exclusively from retained capture timestamps (never from the nominal
 * rate), and memory facts (live/peak/total buffers and bytes) observed
 * from actual acquisitions — never derived from requested settings.
 */
#ifndef VDOG_CAPTURE_H
#define VDOG_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

#include "vdog_sensor.h"
#include "vdog_straps.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef VDOG_OK
#define VDOG_OK 0
#endif
#ifndef VDOG_ERR_INVALID_ARG
#define VDOG_ERR_INVALID_ARG (-1)
#endif

/* Module-specific status codes (distinct from board -10.., mem -20..,
 * sensor -30..). */
#define VDOG_ERR_CAPTURE_SHUTDOWN (-40) /* operation after shutdown        */
#define VDOG_ERR_CAPTURE_STATE    (-41) /* wrong lifecycle state           */
#define VDOG_ERR_CAPTURE_PINMAP   (-42) /* pin map failed the claim gate   */
#define VDOG_ERR_CAPTURE_EMPTY    (-43) /* pop on an empty queue           */

/* media-v1 hard frame bound (inclusive), bytes. */
#define VDOG_CAPTURE_MAX_FRAME_BYTES 2097152u
/* Queue bounds: default matches the fixed two-buffer driver pool. */
#define VDOG_CAPTURE_QUEUE_CAP_MIN   1u
#define VDOG_CAPTURE_QUEUE_CAP_MAX   8u
#define VDOG_CAPTURE_QUEUE_CAP_DEFAULT 2u
/* Contract for the driver pool starting point (the driver enforces it). */
#define VDOG_CAPTURE_POOL_SIZE       2u

/* One delivered frame. `data`/`len` describe the JPEG payload owned by
 * the DRIVER until the consumer releases it; `token` is the driver's
 * opaque handle to the buffer (the core never dereferences it). */
typedef struct {
    const uint8_t *data;
    size_t len;
    uint64_t t_us;   /* microseconds since boot at acquisition */
    void *token;
} vdog_capture_frame_t;

/* Driver vtable. acquire returns VDOG_OK filling *out, or nonzero when
 * no buffer/frame is available (pool exhaustion — counted separately
 * from queue-full). release is called exactly once per acquired frame
 * (core-guaranteed) with the frame as delivered. */
typedef struct {
    int (*start)(void *ctx);
    int (*stop)(void *ctx);
    int (*acquire)(void *ctx, vdog_capture_frame_t *out);
    void (*release)(void *ctx, const vdog_capture_frame_t *frame);
} vdog_capture_driver_t;

/* JPEG validator verdicts (counted separately by the capture core). */
typedef enum {
    VDOG_JPEG_OK = 0,
    VDOG_JPEG_ZERO_LEN,      /* len == 0                                   */
    VDOG_JPEG_OVERSIZE,      /* len > VDOG_CAPTURE_MAX_FRAME_BYTES          */
    VDOG_JPEG_NO_SOI,        /* first two bytes are not FF D8               */
    VDOG_JPEG_NO_EOI,        /* final two bytes are not FF D9 (missing EOI  *
                              * or trailing bytes after it)                 */
    VDOG_JPEG_TRUNCATED,     /* buffer ends mid-marker/mid-segment          */
    VDOG_JPEG_MALFORMED,     /* bad marker structure (FF 00 between         *
                              * markers, segment length < minimum, data     *
                              * after EOI, nested SOI)                      */
    VDOG_JPEG_SOF_MISSING,   /* no SOF marker before SOS                    */
    VDOG_JPEG_SOF_MISMATCH,  /* SOF dimensions differ from the profile      */
    VDOG_JPEG_SOF_OVERBOUND, /* SOF states 0 or > 1600 in either dimension  */
    VDOG_JPEG_BAD_PROFILE    /* caller's want dims are not a qualified      *
                              * profile (defensive: init already rejects)   */
} vdog_jpeg_verdict_t;

/* Stable lower-case names for logs/tests. Never NULL. */
const char *vdog_jpeg_verdict_name(vdog_jpeg_verdict_t verdict);

/* Validate one JPEG payload against the media-v1 structure rules and the
 * configured (want_w, want_h) profile. The PARSER enforces every bound
 * (len 1..2,097,152; dims positive and <= 1600) - nothing is trusted from
 * the caller beyond the bytes and the wanted geometry. Returns the
 * verdict; VDOG_JPEG_OK only for a structurally valid frame whose SOF
 * dimensions match EXACTLY. Pure function: no state, no allocation. */
vdog_jpeg_verdict_t vdog_capture_validate_jpeg(const uint8_t *data,
                                               size_t len,
                                               uint16_t want_w,
                                               uint16_t want_h);

/* One step() outcome (>= 0). Negative step() returns are module status
 * codes (INVALID_ARG / SHUTDOWN / STATE). */
typedef enum {
    VDOG_CAPTURE_ENQUEUED = 0,   /* accepted, queued, buffer held by queue  */
    VDOG_CAPTURE_DROP_OVERSIZE,  /* counted dropped_oversize, buffer freed  */
    VDOG_CAPTURE_DROP_TS_TIE,    /* counted dropped_timestamp_tie, freed    */
    VDOG_CAPTURE_DROP_QUEUE_FULL,/* counted dropped_queue_full, freed       */
    VDOG_CAPTURE_INVALID,        /* counted frames_invalid (by reason), freed */
    VDOG_CAPTURE_ACQUIRE_FAILED  /* driver pool exhaustion, nothing queued  */
} vdog_capture_step_t;

/* MEASURED telemetry only. measured_fps_milli == 0 until at least two
 * RETAINED frames exist ("not yet measurable") — it is never filled from
 * the nominal rate. */
typedef struct {
    uint64_t frames_accepted;
    uint64_t frames_dropped;         /* = queue_full + oversize + tie       */
    uint64_t dropped_queue_full;
    uint64_t dropped_oversize;
    uint64_t dropped_timestamp_tie;
    uint64_t frames_invalid;         /* sum of the invalid_* breakdown      */
    uint64_t invalid_zero_len;
    uint64_t invalid_no_soi;
    uint64_t invalid_no_eoi;
    uint64_t invalid_truncated;
    uint64_t invalid_malformed;
    uint64_t invalid_sof_missing;
    uint64_t invalid_sof_mismatch;
    uint64_t invalid_sof_overbound;
    uint64_t invalid_bad_profile;
    uint64_t acquire_failures;       /* driver pool exhaustion              */
    /* Memory facts observed from real acquisitions (never from requested
     * settings): buffers and bytes currently live, peak, and cumulative. */
    uint32_t buffers_live;
    uint32_t buffers_peak;
    uint64_t buffers_total;
    uint64_t bytes_live;
    uint64_t bytes_peak;
    uint64_t bytes_total;
    /* FPS facts from RETAINED timestamps only. */
    uint64_t retained_frames;
    uint64_t first_retained_t_us;
    uint64_t last_retained_t_us;
    uint64_t measured_fps_milli;
} vdog_capture_metrics_t;

/* Lifecycle states (internal; exposed for host assertions). */
#define VDOG_CAPTURE_STATE_NEW      0u
#define VDOG_CAPTURE_STATE_STARTED  1u
#define VDOG_CAPTURE_STATE_SHUTDOWN 2u

/* Context is caller-allocated (static or heap); no allocation inside. */
typedef struct {
    const vdog_capture_driver_t *driver;
    void *driver_ctx;
    uint16_t want_w;             /* CONFIGURED geometry (from profile)     */
    uint16_t want_h;
    uint16_t nominal_fps;        /* CONFIGURED — never used for measurements */
    uint8_t queue_capacity;
    uint8_t queue_len;
    uint8_t state;
    vdog_capture_frame_t slots[VDOG_CAPTURE_QUEUE_CAP_MAX];
    vdog_capture_frame_t held[VDOG_CAPTURE_QUEUE_CAP_MAX];
    uint8_t held_len;              /* consumer-outstanding tokens          */
    vdog_capture_metrics_t m;
} vdog_capture_t;

/* Reviewed candidate pin map for the XIAO ESP32S3 Sense (mirrors
 * hardware/prototype-a/pin-map.csv — CANDIDATE data, PROVISIONAL until
 * 0.3/E07 sign-off; PWDN/RESET have no GPIO on this module => -1). */
typedef struct {
    int8_t y2, y3, y4, y5, y6, y7, y8, y9; /* DVP data Y2..Y9 (D0..D7)     */
    int8_t xclk;
    int8_t pclk, vsync, href;
    int8_t sccb_sda, sccb_scl;
    int8_t pwdn, reset;                     /* -1 on this module            */
} vdog_capture_pin_map_t;

extern const vdog_capture_pin_map_t vdog_capture_reviewed_map;

/* Validate the CONFIGURED profile, then initialise the context. Returns
 * VDOG_OK; VDOG_ERR_INVALID_ARG for NULL ctx/driver (all four vtable
 * entries must be non-NULL), a bad profile (via vdog_sensor_check_config)
 * or queue_capacity outside 1..8. */
int vdog_capture_init(vdog_capture_t *c,
                      const vdog_capture_driver_t *driver,
                      void *driver_ctx,
                      const vdog_sensor_config_t *config,
                      uint8_t queue_capacity);

/* Start acquisition through the driver. VDOG_OK or the driver's error;
 * a failed start leaves the state NEW so it may be retried (the target
 * adapter caps retries at three per firmware.md §2). VDOG_ERR_CAPTURE_-
 * SHUTDOWN after shutdown; VDOG_ERR_CAPTURE_STATE if already started. */
int vdog_capture_start(vdog_capture_t *c);

/* Run the single lifecycle: acquire -> timestamp -> validate ->
 * enqueue/deliver. Returns vdog_capture_step_t (>= 0) or a negative
 * status (INVALID_ARG / SHUTDOWN / STATE when not started). The step
 * NEVER leaves an acquired buffer unreleased on a drop/invalid path. */
int vdog_capture_step(vdog_capture_t *c);

/* Hand the oldest queued frame to the consumer (ownership: the consumer
 * MUST vdog_capture_release() it). VDOG_OK, VDOG_ERR_INVALID_ARG,
 * VDOG_ERR_CAPTURE_SHUTDOWN or VDOG_ERR_CAPTURE_EMPTY. */
int vdog_capture_pop(vdog_capture_t *c, vdog_capture_frame_t *out);

/* Release a consumer-held frame exactly once through the driver. Only a
 * frame THIS context handed out by pop and not yet released is accepted
 * (token + data + len identity): double releases, forged frames and frames
 * still owned by the queue are refused with VDOG_ERR_INVALID_ARG without
 * touching the driver. VDOG_OK or VDOG_ERR_INVALID_ARG. */
int vdog_capture_release(vdog_capture_t *c, const vdog_capture_frame_t *frame);

/* Stop (once, if started), drain every queued buffer exactly once and
 * seal the context: further step/pop are rejected with
 * VDOG_ERR_CAPTURE_SHUTDOWN. Idempotent: a second call returns VDOG_OK.
 * A consumer-held frame must be released by the consumer before/after —
 * double releases are refused, drains are core-guaranteed. */
int vdog_capture_shutdown(vdog_capture_t *c);

/* Copy the MEASURED metrics. VDOG_OK or VDOG_ERR_INVALID_ARG. */
int vdog_capture_metrics(const vdog_capture_t *c,
                         vdog_capture_metrics_t *out);

/* Read back the CONFIGURED geometry/rate (kept strictly separate from
 * the MEASURED metrics above). Any out-param may be NULL; VDOG_OK or
 * VDOG_ERR_INVALID_ARG for a NULL ctx. */
int vdog_capture_get_config(const vdog_capture_t *c,
                            uint16_t *w, uint16_t *h, uint16_t *nominal_fps);

/* The A2e claim-gate cross-check (lead finding 2: vdog_straps_check_claim
 * is claimant-blind, so PROVISIONAL alone is NOT sufficient). Checks, in
 * order, against vdog_straps:
 *   (a) pwdn and reset are exactly -1;
 *   (b) the 14 active GPIOs are pairwise distinct;
 *   (c) every active GPIO returns VDOG_STRAPS_PROVISIONAL from a
 *       CLAIM_CAMERA check AND its role string matches EXACTLY the
 *       expected camera role (CAM_DATA for Y2..Y9, CAM_XCLK for XCLK,
 *       CAM_SYNC for PCLK/VSYNC/HREF, CAM_SCCB for SDA/SCL) — GPIO21
 *       (UNCLAIMED role), SD pins 7/8/9 (ROLE_SD_SPI), unassigned
 *       expansion pins (OK/no row), out-of-range GPIOs (>48), straps,
 *       USB, absent, flash-bus, psram-bus and mic pins all fail here.
 * Returns VDOG_OK, VDOG_ERR_INVALID_ARG (NULL map), or
 * VDOG_ERR_CAPTURE_PINMAP with *why naming the failing check (static
 * string; why may be NULL). This module checks claims only — it never
 * approves or initializes a pin. */
int vdog_capture_check_pin_map(const vdog_capture_pin_map_t *map,
                               const char **why);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_CAPTURE_H */
