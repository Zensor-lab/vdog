/*
 * Stage 1.12 WP-2: target recorder adapter. Two FreeRTOS tasks
 * (Writer 20 / Producer 18), capture mutex, command queue, TWDT /
 * heap / stack probes, supervisor hook binding to real 1.3-1.10
 * modules. BUILD/HOST evidence only; no device claims.
 */
#ifndef VDOG_RECORDER_IDF_H
#define VDOG_RECORDER_IDF_H

#include <stdint.h>

#include "vdog_capture.h"
#include "vdog_catalog.h"
#include "vdog_finalizer.h"
#include "vdog_clock.h"
#include "vdog_indication.h"
#include "vdog_pruner.h"
#include "vdog_recorder.h"
#include "vdog_salvage.h"
#include "vdog_sd_idf.h"
#include "vdog_settings.h"
#include "vdog_supervisor.h"
#include "../vdog_camera/vdog_camera_idf.h"
#include "vdog_prune_old.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef VDOG_OK
#define VDOG_OK 0
#endif
#ifndef VDOG_ERR_INVALID_ARG
#define VDOG_ERR_INVALID_ARG (-1)
#endif

#define VDOG_REC_IDF_WRITER_PRIO 20u
#define VDOG_REC_IDF_PRODUCER_PRIO 18u
#define VDOG_REC_IDF_WRITER_STACK 8192u
#define VDOG_REC_IDF_PRODUCER_STACK 4096u
#define VDOG_REC_IDF_WAIT_MS 100u
#define VDOG_REC_IDF_CMD_DEPTH 4u
#define VDOG_REC_IDF_STORAGE_PREFIX "/vdog/v1/"
/* B-02: one bounded salvage pass per supervisor return. 1 MiB of
 * billed work is well under the 5 s task-watchdog interval on the
 * pinned SD clock; larger recoveries resume across passes. */
#define VDOG_REC_IDF_SALVAGE_BUDGET_BYTES (1024u * 1024u)

typedef enum {
    VDOG_REC_IDF_CMD_SHUTDOWN = 1,
    VDOG_REC_IDF_CMD_CARD_REMOVED = 2,
    VDOG_REC_IDF_CMD_CARD_INSERTED = 3,
    VDOG_REC_IDF_CMD_PRUNER_RUN = 4
} vdog_rec_idf_cmd_t;

typedef struct vdog_recorder_idf_ctx {
    vdog_sd_idf_t sd_idf;
    vdog_camera_handle_t cam;
    vdog_segment_t seg;
    vdog_catalog_t cat;
    vdog_pruner_t pruner;
    vdog_supervisor_t sup;
    vdog_indication_t ind;
    vdog_clock_t clock;
    vdog_settings_t settings;
    vdog_salvage_t salvage;
    vdog_salvage_report_t salvage_report;
    vdog_prune_old_report_t settle_report;
    vdog_pruner_report_t pruner_report;
    uint8_t settings_bound;
    vdog_recorder_t rec;
    vdog_rec_probes_t rec_probes;
    char device_id[33];
    char boot_id[33];
    vdog_settings_view_t view;
    uint8_t have_view;
    uint32_t pruner_generation;
    uint64_t clip_drop_base;
    uint8_t started;
    uint8_t recording;
    uint8_t nvs_ok;
    uint8_t ind_ready;
    int last_error;
    /* FreeRTOS handles (opaque on host stubs). */
    void *writer_task;
    void *producer_task;
    void *capture_mutex;
    void *cmd_queue;
    uint32_t writer_prio;
    uint32_t producer_prio;
    uint32_t writer_stack;
    uint32_t producer_stack;
    /* Round 1 state. */
    uint8_t startup_failed;
    int startup_error;
    /* Startup barrier: 1 only after BOTH tasks were created. */
    uint8_t tasks_ready;
    uint8_t capture_lock_failed;
    uint8_t salvage_initialized;
    uint64_t pool_waits;
    uint32_t sd_last_class; /* latest driver-stamped SD op class */
    void *telemetry_mutex;
    void *notify;
    vdog_rec_telemetry_t tel_shadow;
    /* Round 3 shared eligibility / published telemetry (Writer-only
     * publication under telemetry_mutex; Producer reads only
     * recording_allowed under the same lock). */
    uint8_t recording_allowed;
    uint8_t camera_started;
    uint8_t camera_inited;
    vdog_rec_telemetry_t published_telemetry;
    uint8_t published_valid;
    uint64_t shared_pool_waits;
    uint64_t last_sup_fault_latches;
    /* Sticky camera-stop: set when a capture stop attempt fails to
     * acquire capture_mutex; cleared only by a successful
     * rec_shutdown_capture() (Round 4 B2). */
    uint8_t camera_stop_pending;
    /* Retained supervisor boot error (Round 4 M10): never clobbered
     * with 0 once a non-zero BOOT_INIT error has been seen. */
    int boot_err;
    /* Test/config override for the salvage byte budget in
     * hk_salvage_boot(); 0 selects the default budget. */
    uint64_t salvage_budget_override;
    /* Monotonic cumulative supervisor fault count (Round 4 M11):
     * only ever increases; folded into every publication even when
     * a telemetry publish is skipped on mutex timeout. */
    uint64_t sup_fault_cumulative;
    /* Host-only: task entry points stop after one iteration when
     * set (never set on target). */
    uint8_t host_task_stop_after_one;
    /* R3 Writer-iteration recovery-grant guard (adapter only; the
     * core stays pure). writer_recovery_grant_used is set when a
     * granting entry (sup_boot resume, pump sup_tick, or card
     * reinsertion) runs in the current Writer iteration, so any
     * further recovery entry defers to the next iteration and the
     * Writer loop feeds the TWDT in between. writer_sup_tick_suppressed
     * is set only for the command-drain pump that precedes a booting
     * sup_boot attempt, so queued cancellations are serviced before
     * any recovery grant. Both are reset at each Writer step. */
    uint8_t writer_recovery_grant_used;
    uint8_t writer_sup_tick_suppressed;
    /* R4-01: a CARD_INSERTED that arrives while the per-iteration
     * grant is already spent is deferred here (not run) and executed
     * once, as the next iteration's grant, after the Writer loop has
     * fed the TWDT. CARD_REMOVED / SHUTDOWN clear it so a cancelled
     * insertion never runs. Reset only by execution or cancellation,
     * never by the per-iteration grant reset. */
    uint8_t writer_card_inserted_pending;
} vdog_recorder_idf_ctx_t;

/* Single entry from main.c. Performs the only nvs_flash_init()
 * (zero retry, zero auto-erase), setup_prefix, supervisor bind,
 * then creates Writer then Producer. */
int vdog_recorder_idf_start(void);
/* Thread-safe command enqueue; full queue -> VDOG_ERR_INVALID_ARG. */
int vdog_recorder_idf_command(vdog_rec_idf_cmd_t cmd);
/* Read-only telemetry snapshot. */
int vdog_recorder_idf_snapshot(vdog_rec_telemetry_t *out);
/* Build the supervisor hook table bound to ctx (host-testable). */
int vdog_recorder_idf_build_hooks(vdog_recorder_idf_ctx_t *ctx,
                                  vdog_sup_hooks_t *out);
/* Derive device_id from the base MAC (host: fixed test ID). */
int vdog_recorder_idf_device_id(char out[33]);
/* Map (width,height) -> sensor profile; other dims refused. */
int vdog_recorder_idf_profile_for(uint32_t width, uint32_t height,
                                  vdog_sensor_profile_t *out);

/* Effective jpeg_quality resolution (M2): virgin
 * (provisioned==0 && quality==80) -> 12; else 1..63 or error. */
int vdog_recorder_idf_effective_jpeg_quality(const vdog_settings_view_t *view,
                                             uint32_t *out);
/* Single-step, testable Producer/Writer iterations (host + target).
 * Producer: returns VDOG_OK, waits >=1 tick when not eligible or
 * saturated, feeds TWDT, never steps at queue+held>=2.
 * Writer: drives boot/start eligibility, pumps under capture lock,
 * feeds TWDT, handles pruner pending passes. */
int vdog_recorder_idf_producer_step(vdog_recorder_idf_ctx_t *c);
int vdog_recorder_idf_writer_step(vdog_recorder_idf_ctx_t *c);

#ifndef ESP_PLATFORM
void vdog_recorder_idf_host_reset(void);
vdog_recorder_idf_ctx_t *vdog_recorder_idf_host_ctx(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* VDOG_RECORDER_IDF_H */
