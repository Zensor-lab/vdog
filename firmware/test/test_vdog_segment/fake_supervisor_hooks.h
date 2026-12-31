#ifndef FAKE_SUPERVISOR_HOOKS_H
#define FAKE_SUPERVISOR_HOOKS_H

#ifndef ESP_PLATFORM

#include <stdint.h>

#include "vdog_supervisor.h"

#define FAKE_SUP_MAX_CALLS 64u
#define FAKE_SUP_MAX_SCRIPT 8u

typedef struct {
    uint64_t now_us;
    int now_rc;
    int log[FAKE_SUP_MAX_CALLS];
    uint32_t log_len;
    int entropy_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t entropy_calls;
    uint8_t entropy_bytes[16];
    int settings_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t settings_calls;
    uint64_t settings_rev;
    int clock_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t clock_calls;
    int sd_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t sd_calls;
    int catalog_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t catalog_calls;
    int pruner_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t pruner_calls;
    int settle_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t settle_calls;
    int salvage_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t salvage_calls;
    uint64_t salvage_advance_us; /* fake-clock advance per salvage call */
    uint64_t salvage_call_times[FAKE_SUP_MAX_SCRIPT];
    int cam_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t cam_calls;
    int seg_init_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t seg_init_calls;
    char seg_init_boot_id[33];
    int seg_begin_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t seg_begin_calls;
    int seg_close_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t seg_close_calls;
    int drain_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t drain_calls;
    int power_rc[FAKE_SUP_MAX_SCRIPT];
    uint32_t power_calls;
    vdog_power_sample_t power_sample;
    int radio_enabled_rc;
    int radio_calls;
    int radio_enabled_last;
    int radio_activity_rc;
    uint32_t radio_activity_calls;
    uint64_t radio_activity_last;
    int radio_idle_rc;
    uint32_t radio_idle_calls;
    int ind_rc;
    uint32_t ind_calls;
    int abort_calls;
    int seg_abort_rc[FAKE_SUP_MAX_SCRIPT];
    uint8_t writer_open;
    uint32_t drain_pending;
    int card_removed_calls;
    vdog_sd_capacity_t capacity;
    int storage_rc;
    char clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint32_t rec_frames;
    uint64_t rec_dropped;
    uint32_t rec_persisted;
    int rec_rc;
    uint8_t clock_known;
    int clock_q_rc;
} fake_sup_t;

void fake_sup_init(fake_sup_t *f);
void fake_sup_bind(fake_sup_t *f, vdog_sup_hooks_t *hooks);
void fake_sup_set_cfg(vdog_sup_cfg_t *cfg);

#endif /* ESP_PLATFORM */
#endif /* FAKE_SUPERVISOR_HOOKS_H */
