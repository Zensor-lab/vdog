/*
 * vdog_indication implementation. Pure mapping and
 * debounce over caller-supplied adapters; no pin or
 * CS access, no file-scope mutable state.
 */
#include "vdog_indication.h"

#include <string.h>

int vdog_indication_init(vdog_indication_t *ind,
                         const vdog_led_adapter_t *led,
                         const vdog_button_adapter_t *button,
                         uint64_t debounce_us, uint64_t long_press_us)
{
    if (ind == NULL || led == NULL || button == NULL ||
        led->begin_effect == NULL || led->pad_write == NULL ||
        led->end_effect == NULL || button->poll == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (debounce_us == 0u || long_press_us <= debounce_us) {
        return VDOG_ERR_SUP_INDICATION;
    }
    memset(ind, 0, sizeof(*ind));
    ind->magic = VDOG_IND_MAGIC;
    ind->led = *led;
    ind->button = *button;
    ind->debounce_us = debounce_us;
    ind->long_press_us = long_press_us;
    ind->accepted_level = 1;
    ind->candidate_level = 1;
    return VDOG_OK;
}

vdog_indication_pattern_t vdog_indication_pattern_for(
    const vdog_sup_snapshot_t *snap)
{
    if (snap == NULL) {
        return VDOG_IND_OFF;
    }
    switch (snap->state) {
    case SUP_BOOTING:
        return VDOG_IND_BOOT_DOUBLE;
    case SUP_RECOVERING:
        return VDOG_IND_RECOVER_SLOW;
    case SUP_RECORDING:
        return snap->persisted ? VDOG_IND_RECORD_HEARTBEAT : VDOG_IND_OFF;
    case SUP_STORAGE_FAULT:
        return VDOG_IND_STORAGE_TRIPLE;
    case SUP_CAM_FAULT:
        return VDOG_IND_CAM_QUAD;
    case SUP_STORAGE_FULL:
        return VDOG_IND_FULL_TRIPLE_LONG;
    case SUP_SHUTTING_DOWN:
        return VDOG_IND_SHUTDOWN_SINGLE;
    case SUP_FAULT:
        return VDOG_IND_FAULT_FIVE;
    default:
        return VDOG_IND_OFF;
    }
}

int vdog_indication_update(vdog_indication_t *ind,
                           const vdog_sup_snapshot_t *snap)
{
    vdog_indication_pattern_t pattern;
    uint32_t token = 0;
    int rc;

    if (ind == NULL || snap == NULL || ind->magic != VDOG_IND_MAGIC) {
        return VDOG_ERR_INVALID_ARG;
    }
    pattern = vdog_indication_pattern_for(snap);
    ind->last_pattern = (uint8_t)pattern;
    if (pattern == VDOG_IND_OFF) {
        return VDOG_OK;
    }
    rc = ind->led.begin_effect(ind->led.ctx, VDOG_SD_LED_EFFECT_BLINK,
                               &token);
    if (rc != VDOG_OK) {
        ind->suppressed_count += 1u;
        return rc;
    }
    rc = ind->led.pad_write(ind->led.ctx, token, 1);
    (void)ind->led.end_effect(ind->led.ctx, token);
    return rc;
}

int vdog_indication_poll_button(vdog_indication_t *ind,
                                vdog_gesture_t *out)
{
    uint8_t level = 0;
    uint64_t now = 0;
    int rc;

    if (ind == NULL || out == NULL || ind->magic != VDOG_IND_MAGIC) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out = VDOG_GESTURE_NONE;
    rc = ind->button.poll(ind->button.ctx, &level, &now);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (ind->have_last_now && now < ind->last_now_us) {
        return VDOG_ERR_SUP_INDICATION;
    }
    ind->last_now_us = now;
    ind->have_last_now = 1;
    if (level != ind->accepted_level) {
        if (level != ind->candidate_level) {
            ind->candidate_level = level;
            ind->candidate_since_us = now;
            return VDOG_OK;
        }
        if (now - ind->candidate_since_us < ind->debounce_us) {
            return VDOG_OK;
        }
        ind->accepted_level = level;
        if (level == 0u) {
            ind->pressed = 1;
            ind->emitted_long = 0;
            ind->press_start_us = now;
            return VDOG_OK;
        }
        if (ind->pressed) {
            ind->pressed = 0;
            *out = ind->emitted_long ? VDOG_GESTURE_RELEASE
                                     : VDOG_GESTURE_SHORT;
            return VDOG_OK;
        }
        return VDOG_OK;
    }
    if (ind->pressed && !ind->emitted_long &&
        now - ind->press_start_us >= ind->long_press_us) {
        ind->emitted_long = 1;
        *out = VDOG_GESTURE_LONG;
    }
    return VDOG_OK;
}
