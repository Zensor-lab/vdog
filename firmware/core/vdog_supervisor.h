/*
 * vdog_supervisor - Stage 1.10 portable lifecycle
 * supervisor (docs/plans/1.10-assignment.md Sec. 4).
 * Mid layer of the header DAG: includes vdog_power.h,
 * vdog_sd.h, vdog_segment.h only. It never includes
 * vdog_indication.h or vdog_diag.h; the indication
 * face is an opaque callback. Pure sequencer: every
 * step is an injected hook, so the boot order is
 * host-testable. Caller-owned, ZERO file-scope
 * mutable state in the .c file.
 *
 * Purity: no frozen-purity-forbidden token appears in
 * this header (check_core_purity.py). The cam
 * faces are named cam_*; the wire string is built
 * only at the Stage 2.2 boundary by adjacent literal
 * concatenation.
 */
#ifndef VDOG_SUPERVISOR_H
#define VDOG_SUPERVISOR_H

#include <stddef.h>
#include <stdint.h>

#include "vdog_power.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

#if defined(__cplusplus)
#define VDOG_SUP_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define VDOG_SUP_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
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
#ifndef VDOG_ERR_SUP_STATE
#define VDOG_ERR_SUP_STATE (-170)
#endif
#ifndef VDOG_ERR_SUP_CONFIG
#define VDOG_ERR_SUP_CONFIG (-171)
#endif
#ifndef VDOG_ERR_SUP_INIT
#define VDOG_ERR_SUP_INIT (-172)
#endif
#ifndef VDOG_ERR_SUP_INDICATION
#define VDOG_ERR_SUP_INDICATION (-174)
#endif
#ifndef VDOG_ERR_SUP_DIAG
#define VDOG_ERR_SUP_DIAG (-175)
#endif
#ifndef VDOG_ERR_SUP_BOOT_ID
#define VDOG_ERR_SUP_BOOT_ID (-176)
#endif
#ifndef VDOG_ERR_SUP_RADIO
#define VDOG_ERR_SUP_RADIO (-177)
#endif
/* VDOG_ERR_SUP_POWER (-173) is defined in the leaf
 * vdog_power.h and re-exported through this include. */

#define VDOG_SUP_MAGIC 0x56535550u /* "VSUP" */

#define VDOG_SUP_RETRY_BACKOFF_MAX_US 1000000ull
#define VDOG_SUP_CAM_RECOVERY_MAX_US 10000000ull
#define VDOG_SUP_BOOT_ID_ATTEMPTS 3u

typedef enum {
    SUP_BOOTING = 0,
    SUP_RECOVERING,
    SUP_RECORDING,
    SUP_STORAGE_FAULT,
    SUP_CAM_FAULT,
    SUP_STORAGE_FULL,
    SUP_SHUTTING_DOWN,
    SUP_FAULT
} vdog_sup_state_t;

typedef enum {
    VDOG_SUP_FAULT_NONE = 0,
    VDOG_SUP_FAULT_NO_CARD,
    VDOG_SUP_FAULT_UNSUPPORTED_FS,
    VDOG_SUP_FAULT_SD_IO,
    VDOG_SUP_FAULT_CAM_INIT,
    VDOG_SUP_FAULT_NO_EVICTABLE,
    VDOG_SUP_FAULT_LOW_POWER,
    VDOG_SUP_FAULT_RECOVERY_REQUIRED,
    /* Internal only: exhausted Steps 1-3 or 10. The
     * original negative error stays in err_code. */
    VDOG_SUP_FAULT_BOOT_INIT
} vdog_sup_fault_code_t;

typedef enum {
    VDOG_NET_OFF = 0,
    VDOG_NET_AP,
    VDOG_NET_STA
} vdog_net_mode_t;

typedef struct {
    uint32_t max_step_retries;      /* 0 refused; default 3 */
    uint64_t retry_backoff_us;      /* 0 selects 250000; cap 1000000 */
    uint32_t cam_max_retries;       /* 0 refused; default 3 */
    uint64_t cam_recovery_period_us; /* 0 selects 1000000; cap 10000000 */
    uint32_t salvage_max_passes;    /* 0 selects 16 */
    uint32_t settle_max_grants;     /* 0 selects 64: bounded Step 7
                                       BUDGET parks before latching */
    uint32_t low_power_mv;          /* 0 disabled; sole threshold owner */
} vdog_sup_cfg_t;

/* Every hook is REQUIRED. Each carries an explicit
 * void *ctx member. Signatures are exact; see plan
 * Sec. 4.1. */
typedef struct {
    int (*now_us)(void *ctx, uint64_t *out_us);
    void *now_ctx;
    int (*entropy)(void *ctx, uint8_t out[16]);
    void *entropy_ctx;
    int (*settings_load)(void *ctx, uint64_t *out_revision);
    void *settings_ctx;
    int (*clock_init)(void *ctx);
    void *clock_ctx;
    int (*sd_mount)(void *ctx);
    void *sd_ctx;
    int (*catalog_init)(void *ctx);
    void *catalog_ctx;
    int (*pruner_init)(void *ctx);
    void *pruner_ctx;
    int (*compact_settle)(void *ctx);
    void *settle_ctx;
    int (*salvage_boot)(void *ctx);
    void *salvage_ctx;
    int (*cam_init)(void *ctx);
    void *cam_ctx;
    int (*segment_init)(void *ctx, const char boot_id[33]);
    void *segment_ctx;
    int (*segment_begin)(void *ctx);
    void *begin_ctx;
    int (*segment_close)(void *ctx, vdog_seg_close_reason_t reason);
    void *close_ctx;
    int (*segment_abort)(void *ctx);
    void *abort_ctx;
    int (*pruner_card_removed)(void *ctx);
    void *card_removed_ctx;
    int (*publish_drain)(void *ctx);
    void *drain_ctx;
    int (*query_storage)(void *ctx, vdog_sd_capacity_t *out);
    void *storage_ctx;
    int (*query_recording)(void *ctx,
                           char clip_id[VDOG_SEG_ID_CHARS + 1u],
                           uint32_t *frames, uint64_t *dropped,
                           uint32_t *persisted);
    void *rec_ctx;
    int (*query_clock_known)(void *ctx, uint8_t *known);
    void *clock_q_ctx;
    int (*power_sample)(void *ctx, vdog_power_sample_t *out);
    void *power_ctx;
    int (*radio_set_enabled)(void *ctx, int enabled);
    void *radio_ctx;
    int (*radio_activity)(void *ctx, uint64_t now_us);
    void *radio_act_ctx;
    int (*radio_idle_expired)(void *ctx, uint64_t now_us);
    void *radio_idle_ctx;
    int (*ind_update)(void *ctx, const void *snapshot);
    void *ind_ctx;
} vdog_sup_hooks_t;

typedef struct {
    uint8_t state;
    uint8_t fault_code;
    char boot_id[VDOG_SEG_ID_HEX_CHARS + 1u];
    uint64_t uptime_ms;
    uint8_t has_settings_revision;
    uint64_t settings_revision;
    uint8_t has_storage;
    vdog_sd_capacity_t storage;
    vdog_power_status_t power;
    uint8_t network_mode;
    char clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint8_t has_clip_id;
    uint32_t frames;
    uint64_t dropped_frames;
    uint32_t persisted;
    uint8_t clock_known;
} vdog_sup_snapshot_t;

typedef struct {
    uint64_t boot_attempts;
    uint64_t init_retries;
    uint64_t faults_latched;
    uint64_t steps_resumed;
    uint64_t salvage_passes;
    uint64_t cam_recovery_attempts;
    uint64_t shutdown_requests;
    uint64_t low_power_events;
    uint64_t card_removals;
    uint64_t radio_transitions;
} vdog_sup_metrics_t;

VDOG_SUP_STATIC_ASSERT(sizeof(vdog_sup_metrics_t) == 80u,
                       "supervisor metrics are ten uint64_t = 80 B");

typedef struct {
    uint32_t magic;
    uint8_t state;
    uint8_t fault_code;
    int err_code;
    uint8_t next_step; /* 1..11, 12 = done */
    uint32_t step_attempts;
    uint32_t salvage_passes;
    /* Step 7 returned a compaction-residue refusal (unlicensed
     * .old) and Step 8 salvage has not yet re-evaluated it. */
    uint8_t settle_needs_salvage;
    /* Salvage already ran for this mount: a residue re-settle
     * must not route to salvage twice, and Step 7 success after
     * a salvage must not re-run Step 8. */
    uint8_t settle_resalvage_done;
    uint8_t salvage_ran;
    uint8_t mounted;
    uint8_t recording;
    /* Writer ownership survives fault latching until
     * close or abort actually succeeds. */
    uint8_t writer_active;
    /* Current-mount readiness: 1 ONLY after Step 10
     * (segment_init) succeeds for this mount. Cleared
     * on unmount, on re-entry, and on any failed
     * Step 10. final_q may hold clips only when set. */
    uint8_t segment_ready;
    /* Sticky history: 1 once segment_init has ever
     * run. Used strictly to trigger boot_id rotation
     * on subsequent mounts, so the frozen writer,
     * whose sequence restarts at clip_seq_start,
     * never reissues a clip ID from a previous mount. */
    uint8_t segment_ever_inited;
    uint8_t have_deadline;
    uint64_t next_retry_us;
    uint64_t cam_recovery_next_us;
    uint64_t last_power_us;
    uint8_t has_last_power;
    /* Latest validated sample, read by snapshot()
     * without calling power_sample. */
    vdog_power_sample_t cached_power;
    vdog_power_status_t cached_power_status;
    uint8_t have_power;
    char boot_id[VDOG_SEG_ID_HEX_CHARS + 1u];
    uint8_t has_settings_revision;
    uint64_t settings_revision;
    vdog_sup_cfg_t cfg;
    vdog_sup_hooks_t hooks;
    vdog_sup_metrics_t metrics;
} vdog_supervisor_t;

VDOG_SUP_STATIC_ASSERT(sizeof(vdog_supervisor_t) <= 1024u,
                       "supervisor instance within the 1024 B bar");

/* Validate cfg + hooks, zero the instance, stamp the
 * magic. NULL args, a zero retry count, or any cap
 * breach -> VDOG_ERR_SUP_CONFIG with no writes. */
int vdog_supervisor_init(vdog_supervisor_t *s,
                         const vdog_sup_hooks_t *hooks,
                         const vdog_sup_cfg_t *cfg);

/* Non-blocking boot: runs steps until the first
 * retryable refusal (parked at next_retry_us, returns
 * VDOG_ERR_SUP_INIT) or a latch. Returns VDOG_OK when
 * SUP_RECORDING is reached. */
int vdog_sup_boot(vdog_supervisor_t *s);

/* Non-blocking tick: resumes a parked step at its
 * deadline, retries SUP_STORAGE_FULL, attempts cam
 * recovery, samples power on cadence. Returns VDOG_OK
 * when no work is due. */
int vdog_sup_tick(vdog_supervisor_t *s);

int vdog_sup_request_shutdown(vdog_supervisor_t *s, int low_power);
int vdog_sup_request_fault(vdog_supervisor_t *s,
                           vdog_sup_fault_code_t fault_code);
int vdog_sup_on_card_removed(vdog_supervisor_t *s);
int vdog_sup_on_card_inserted(vdog_supervisor_t *s);
int vdog_sup_radio_set_enabled(vdog_supervisor_t *s, int enabled);
int vdog_sup_radio_activity(vdog_supervisor_t *s, uint64_t now_us);
int vdog_sup_radio_idle_expired(vdog_supervisor_t *s);

int vdog_sup_snapshot(const vdog_supervisor_t *s,
                      vdog_sup_snapshot_t *out);
int vdog_sup_metrics(const vdog_supervisor_t *s,
                     vdog_sup_metrics_t *out);
int vdog_sup_error(const vdog_supervisor_t *s, int *code_out);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_SUPERVISOR_H */
