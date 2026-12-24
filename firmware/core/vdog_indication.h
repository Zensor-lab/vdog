/*
 * vdog_indication - Stage 1.10 visible status and
 * physical-control abstraction (plan Sec. 6). Upper
 * layer of the header DAG: may include
 * vdog_supervisor.h. It never drives a pin and never
 * toggles SPI CS: every pad write goes through an
 * adapter bracket inside one tick. Caller-owned,
 * ZERO file-scope mutable state in the .c file.
 */
#ifndef VDOG_INDICATION_H
#define VDOG_INDICATION_H

#include <stdint.h>

#include "vdog_sd_led.h"
#include "vdog_supervisor.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef VDOG_OK
#define VDOG_OK 0
#endif
#ifndef VDOG_ERR_INVALID_ARG
#define VDOG_ERR_INVALID_ARG (-1)
#endif
#ifndef VDOG_ERR_SUP_INDICATION
#define VDOG_ERR_SUP_INDICATION (-174)
#endif

#define VDOG_IND_MAGIC 0x56494E44u /* "VIND" */
#define VDOG_IND_DEBOUNCE_DEFAULT_US 20000ull
#define VDOG_IND_LONG_PRESS_DEFAULT_US 1000000ull

typedef enum {
    VDOG_IND_OFF = 0,
    VDOG_IND_BOOT_DOUBLE,
    VDOG_IND_RECOVER_SLOW,
    VDOG_IND_RECORD_HEARTBEAT,
    VDOG_IND_STORAGE_TRIPLE,
    VDOG_IND_CAM_QUAD,
    VDOG_IND_FULL_TRIPLE_LONG,
    VDOG_IND_SHUTDOWN_SINGLE,
    VDOG_IND_FAULT_FIVE
} vdog_indication_pattern_t;

typedef enum {
    VDOG_GESTURE_NONE = 0,
    VDOG_GESTURE_SHORT,
    VDOG_GESTURE_LONG,
    VDOG_GESTURE_RELEASE
} vdog_gesture_t;

/* LED adapter: begin_effect/end_effect bracket one
 * pad_write inside a single tick. pad_write level
 * polarity is encapsulated here (active-low/active-high
 * is an adapter concern). */
typedef struct {
    int (*begin_effect)(void *ctx, vdog_sd_led_effect_t effect,
                        uint32_t *out_token);
    int (*pad_write)(void *ctx, uint32_t token, int level);
    int (*end_effect)(void *ctx, uint32_t token);
    void *ctx;
} vdog_led_adapter_t;

typedef struct {
    int (*poll)(void *ctx, uint8_t *level, uint64_t *now_us);
    void *ctx;
} vdog_button_adapter_t;

typedef struct {
    uint32_t magic;
    vdog_led_adapter_t led;
    vdog_button_adapter_t button;
    uint64_t debounce_us;
    uint64_t long_press_us;
    uint64_t suppressed_count;
    uint8_t last_pattern;
    uint8_t accepted_level;
    uint8_t candidate_level;
    uint8_t pressed;
    uint8_t emitted_long;
    uint64_t candidate_since_us;
    uint64_t press_start_us;
    uint64_t last_now_us;
    uint8_t have_last_now;
    /* Pattern phase anchored to snapshot uptime_ms;
     * last_level is the last pad level actually written. */
    uint64_t pattern_start_ms;
    uint8_t have_pattern;
    uint8_t last_level;
} vdog_indication_t;

int vdog_indication_init(vdog_indication_t *ind,
                         const vdog_led_adapter_t *led,
                         const vdog_button_adapter_t *button,
                         uint64_t debounce_us, uint64_t long_press_us);

/* Pure state -> pattern map. Recording unpersisted
 * maps to OFF; persisted maps to heartbeat. */
vdog_indication_pattern_t vdog_indication_pattern_for(
    const vdog_sup_snapshot_t *snap);

/* Refresh from a snapshot: one atomic bracket
 * (begin -> one pad write -> end) inside this call.
 * A begin refusal suppresses the write, increments
 * suppressed_count, and returns the adapter's code.
 * Level is a function of snapshot uptime_ms since the
 * pattern was entered: boot double 400 ms, recover
 * 1000 ms, heartbeat 2000 ms, storage triple 900 ms,
 * cam quad 1000 ms, full triple then 1500 ms pause,
 * shutdown one finite 200 ms pulse then off, fault
 * five then 2000 ms pause. A level change, including
 * to OFF, is written explicitly. */
int vdog_indication_update(vdog_indication_t *ind,
                           const vdog_sup_snapshot_t *snap);

/* Debounced gesture poll. Button levels are active-
 * high at this boundary: 0 = released/inactive, 1 =
 * pressed/active. Any hardware inversion lives in the
 * target GPIO adapter, never here. Returns VDOG_OK
 * with *out set, or VDOG_ERR_SUP_INDICATION on
 * non-monotonic now_us (state unchanged).
 * LONG vs RELEASE: at most one gesture per tick. A
 * held press emits LONG once on an intermediate poll
 * at or after long_press_us from press acceptance;
 * its later release emits RELEASE, never SHORT. If
 * no intermediate poll occurs, release acceptance
 * checks now_us - press acceptance against
 * long_press_us: at or above it, that single tick
 * emits LONG (never SHORT) and no RELEASE follows;
 * below it the tick emits SHORT. */
int vdog_indication_poll_button(vdog_indication_t *ind,
                                vdog_gesture_t *out);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_INDICATION_H */
