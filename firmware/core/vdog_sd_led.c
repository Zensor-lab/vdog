/*
 * vdog portable GPIO21 SD-CS / user-LED arbitration (package 1.4, plan
 * A1). See vdog_sd_led.h for the contract; this file holds the whole
 * policy and no I/O: the pad is a pure single-owner state with
 * generation-stamped tokens, so a blink/heartbeat/PWM path can never
 * race the SD CS (docs/specs/firmware.md §2: "no independent Blink/
 * heartbeat may toggle a live CS").
 */
#include "vdog_sd_led.h"

#include <stddef.h>

/* Token 0 is reserved as "no token"; generations start at 1 and, once
 * exhausted (2^32 acquires — unreachable on this device), stop rather
 * than recycle, because a recycled token could authenticate a stale
 * release. That is honest and bounded, never wrapped. */
#define VDOG_SD_LED_TOKEN_MAX 0xFFFFFFFFu

void vdog_sd_led_init(vdog_sd_led_t *st)
{
    if (st == NULL) {
        return;
    }
    st->owner = VDOG_SD_LED_FREE;
    st->token = 0u;
    st->generation = 0u;
    st->handoffs = 0u;
    st->led_refusals = 0u;
    st->refused_forged = 0u;
}

static int vdog_sd_led_acquire(vdog_sd_led_t *st, vdog_sd_led_owner_t who,
                               vdog_sd_led_token_t *out)
{
    if (st == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (who != VDOG_SD_LED_SD && who != VDOG_SD_LED_LED) {
        return VDOG_ERR_INVALID_ARG; /* FREE is not an acquirable owner    */
    }
    if (st->owner != VDOG_SD_LED_FREE) {
        return VDOG_ERR_SD_LED_OWNED; /* no preemption, either direction    */
    }
    if (st->generation >= VDOG_SD_LED_TOKEN_MAX) {
        return VDOG_ERR_SD_LED_STATE; /* token space exhausted (see above)  */
    }
    st->generation += 1u;
    st->owner = who;
    st->token = st->generation;
    *out = st->token;
    st->handoffs += 1u;
    return VDOG_OK;
}

int vdog_sd_led_acquire_sd(vdog_sd_led_t *st, vdog_sd_led_token_t *out)
{
    return vdog_sd_led_acquire(st, VDOG_SD_LED_SD, out);
}

int vdog_sd_led_acquire_led(vdog_sd_led_t *st, vdog_sd_led_token_t *out)
{
    return vdog_sd_led_acquire(st, VDOG_SD_LED_LED, out);
}

int vdog_sd_led_release(vdog_sd_led_t *st, vdog_sd_led_owner_t who,
                        vdog_sd_led_token_t token)
{
    if (st == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (who != VDOG_SD_LED_SD && who != VDOG_SD_LED_LED) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (st->owner == VDOG_SD_LED_FREE) {
        return VDOG_ERR_SD_LED_STATE; /* double release / never acquired    */
    }
    if (who != st->owner || token == 0u || token != st->token) {
        st->refused_forged += 1u;
        return VDOG_ERR_SD_LED_TOKEN; /* forged, wrong-identity or stale    */
    }
    st->owner = VDOG_SD_LED_FREE;
    st->token = 0u;
    return VDOG_OK;
}

int vdog_sd_led_allow_effect(vdog_sd_led_t *st,
                             vdog_sd_led_effect_t effect)
{
    if (st == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if ((unsigned)effect >= (unsigned)VDOG_SD_LED_EFFECT_COUNT) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (st->owner == VDOG_SD_LED_SD) {
        st->led_refusals += 1u; /* the refusal is itself a measured fact   */
        return VDOG_ERR_SD_LED_REFUSE;
    }
    return VDOG_OK;
}

/* Reserve-through-write (review 1.4 R1-5): the gate check and the pad
 * reservation are one indivisible state transition, so an LED effect
 * cannot check, get YES, and then have mount() take CS before the write
 * actually lands. While the reservation is live the SD side cannot
 * acquire the pad at all. */
int vdog_sd_led_begin_effect(vdog_sd_led_t *st, vdog_sd_led_effect_t effect,
                             vdog_sd_led_token_t *out_token)
{
    vdog_sd_led_token_t tok = 0u;

    if (st == NULL || out_token == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out_token = 0u;
    if ((unsigned)effect >= (unsigned)VDOG_SD_LED_EFFECT_COUNT) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (st->owner == VDOG_SD_LED_SD) {
        st->led_refusals += 1u;
        return VDOG_ERR_SD_LED_REFUSE;
    }
    if (vdog_sd_led_acquire_led(st, &tok) != VDOG_OK) {
        return VDOG_ERR_SD_LED_REFUSE; /* another holder: never preemptive */
    }
    *out_token = tok;
    return VDOG_OK;
}

int vdog_sd_led_end_effect(vdog_sd_led_t *st, vdog_sd_led_token_t token)
{
    return vdog_sd_led_release(st, VDOG_SD_LED_LED, token);
}

vdog_sd_led_owner_t vdog_sd_led_owner(const vdog_sd_led_t *st)
{
    if (st == NULL) {
        return VDOG_SD_LED_FREE;
    }
    return st->owner;
}
