/*
 * vdog_diag - Stage 1.10 sanitized counters and logs
 * (plan Sec. 7). Upper layer of the header DAG: may
 * include vdog_supervisor.h. The formatter has NO
 * secret parameter of any kind and never reads a raw
 * secret buffer. Caller-owned, ZERO file-scope
 * mutable state in the .c file.
 */
#ifndef VDOG_DIAG_H
#define VDOG_DIAG_H

#include <stdint.h>

#include "vdog_supervisor.h"

#if defined(__cplusplus)
#define VDOG_DIAG_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define VDOG_DIAG_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifndef VDOG_OK
#define VDOG_OK 0
#endif
#ifndef VDOG_ERR_INVALID_ARG
#define VDOG_ERR_INVALID_ARG (-1)
#endif
#ifndef VDOG_ERR_BUFFER_TOO_SMALL
#define VDOG_ERR_BUFFER_TOO_SMALL (-2)
#endif
#ifndef VDOG_ERR_SUP_DIAG
#define VDOG_ERR_SUP_DIAG (-175)
#endif

#define VDOG_DIAG_MAGIC 0x56544947u /* "VTIG" */

typedef enum {
    VDOG_DIAG_BOOT = 0,
    VDOG_DIAG_FAULT,
    VDOG_DIAG_PERSISTED,
    VDOG_DIAG_DROPPED,
    VDOG_DIAG_RADIO,
    VDOG_DIAG_SUPPRESSED,
    VDOG_DIAG_LOW_POWER,
    VDOG_DIAG_SHUTDOWN,
    VDOG_DIAG_REFUSAL,
    VDOG_DIAG_INIT_RETRIES
} vdog_diag_event_t;

typedef struct {
    uint64_t boot_attempts;
    uint64_t faults_latched;
    uint64_t frames_persisted;
    uint64_t dropped_frames;
    uint64_t radio_transitions;
    uint64_t indication_suppressed;
    uint64_t low_power_events;
    uint64_t shutdown_requests;
    uint64_t init_retries;
    uint64_t diag_refusals;
} vdog_diag_metrics_t;

VDOG_DIAG_STATIC_ASSERT(sizeof(vdog_diag_metrics_t) == 80u,
                        "diag metrics are ten uint64_t = 80 B");

typedef struct {
    uint8_t state;
    int fault_code;
    uint64_t uptime_ms;
    char boot_id[VDOG_SEG_ID_HEX_CHARS + 1u];
    uint8_t has_boot_id;
    char clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint8_t has_clip_id;
    uint64_t frames_persisted;
    uint64_t dropped_frames;
    uint64_t boot_attempts;
} vdog_diag_record_t;

typedef struct {
    uint32_t magic;
    vdog_diag_metrics_t metrics;
} vdog_diag_t;

VDOG_DIAG_STATIC_ASSERT(sizeof(vdog_diag_t) <= 256u,
                        "diag instance within the 256 B bar");

int vdog_diag_init(vdog_diag_t *d);
int vdog_diag_record_event(vdog_diag_t *d, vdog_diag_event_t event);
int vdog_diag_metrics(const vdog_diag_t *d, vdog_diag_metrics_t *out);

/* Zero-scratch two-pass formatter. Pass 1 measures,
 * Pass 2 writes to buf. Over-cap -> -2, buf untouched.
 * Invalid enum or > UINT53_MAX -> -175, diag_refusals++. */
int vdog_diag_format_status(vdog_diag_t *d, const vdog_diag_record_t *rec,
                            char *buf, size_t cap);

const char *vdog_diag_error_name(int code);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_DIAG_H */
