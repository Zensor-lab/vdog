/*
 * Host fakes for the Stage 1.12 recorder suite (WP-1). A scripted
 * capture driver (2-buffer pool, valid 640x480 JPEGs) plus recorder
 * probe doubles recording every collaborator call. Real capture and
 * segment cores run over fake_fs; only the driver and probes fake.
 */
#ifndef FAKE_RECORDER_H
#define FAKE_RECORDER_H

#include <stdint.h>
#include <stddef.h>

#include "vdog_capture.h"
#include "vdog_recorder.h"

#define FR_MAX_SCRIPT 32u

typedef struct {
    const uint8_t *bytes;
    size_t len;
    uint64_t t_us;
    int fail;
} fr_script_t;

typedef struct {
    fr_script_t script[FR_MAX_SCRIPT];
    unsigned n;
    unsigned next;
    unsigned acquire_calls;
    unsigned release_calls;
    unsigned start_calls;
    unsigned stop_calls;
} fr_driver_t;

extern fr_driver_t FR_DRV;
extern const vdog_capture_driver_t FR_DRIVER;

void fr_driver_reset(void);
void fr_feed_valid(uint64_t t_us);
void fr_feed_bytes(const uint8_t *bytes, size_t len, uint64_t t_us);
void fr_feed_fail(void);
size_t fr_build_jpeg(uint8_t *buf, size_t cap);

typedef struct {
    vdog_rec_mem_probe_t heap;
    int heap_fail;
    int heap_calls;
    uint32_t writer_hwm;
    uint32_t producer_hwm;
    int stack_calls;
    int heartbeat_calls;
    vdog_rec_command_t cmds[8];
    unsigned cmd_n;
    unsigned cmd_next;
    int sup_tick_calls;
    int sup_tick_rc;
    int drain_calls;
    int drain_rc;
    uint64_t drain_drops;
    uint32_t drain_max_records;
    uint32_t drain_max_retries;
    int sd_stats_calls;
    vdog_rec_sd_stats_view_t sd_view;
    int indicate_calls;
    int qualified;
    int qualified_calls;
    int append_outcome_calls;
    int last_append_rc;
    uint8_t last_cut;
    int on_fault_calls;
    int last_fault;
    int pruner_calls;
    int pruner_rc;
    int lock_takes;
    int lock_gives;
    int lock_fail_on; /* absolute 1-based take index to fail once; 0=never */
    int card_removed_calls;
    int card_inserted_calls;
    int shutdown_calls;
    uint64_t pool_waits;
    uint64_t recovery_attempts;
    int drain_pending_failures;
    int sup_pub_attempts; /* attempts to simulate in next sup_tick */
    vdog_recorder_t *rec; /* recorder for pub_attempts accounting */
    int begin_calls;
    int begin_rc;
    int begin_allowed;
    vdog_segment_t *begin_seg;
    vdog_segment_t *drain_seg;
    uint64_t drain_drops_hist[8];
    unsigned drain_hist_n;
} fr_state_t;

extern fr_state_t FR_ST;

void fr_state_reset(void);
void fr_state_probes(vdog_rec_probes_t *p);
void fr_push_command(uint32_t kind);

#endif /* FAKE_RECORDER_H */
