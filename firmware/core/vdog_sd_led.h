/*
 * vdog portable GPIO21 SD-CS / user-LED arbitration (package 1.4, plan
 * A1 — docs/plans/1.4-assignment.md). Pure C11, host-tested; the identical
 * source builds in the host `native` test environment and for the target
 * through components/vdog_sd.
 *
 * hardware/prototype-a/pin-map.csv models the Seeed XIAO ESP32S3 Sense
 * user LED and the SD CS as an INTENTIONAL alias on GPIO21 ("Intentional
 * CS21 alias; no heartbeat or PWM while SD mounted"), and
 * docs/specs/firmware.md §2 requires that "no independent Blink/heartbeat
 * may toggle a live CS" until 0.3/E07 resolves the sharing electrically.
 * This module makes that a mechanical property of the portable core: the
 * pad has exactly ONE owner at a time, and every LED effect path (blink,
 * heartbeat, PWM, direct write) must pass vdog_sd_led_allow_effect()
 * before it may touch the pad. While the SD side owns the pin the gate
 * refuses unconditionally — the blink code cannot "forget" the rule,
 * because the rule lives in the state, not in the caller.
 *
 * Handoff discipline: acquire returns an opaque generation token; release
 * demands the live token and the matching owner, so forged, stale or
 * double releases are refused and never flip the state. The SD side never
 * preempts an in-flight LED effect and vice versa: an effect must release
 * first, which is how "clean release/handoff transitions" is enforced.
 */
#ifndef VDOG_SD_LED_H
#define VDOG_SD_LED_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef VDOG_OK
#define VDOG_OK 0
#endif
#ifndef VDOG_ERR_INVALID_ARG
#define VDOG_ERR_INVALID_ARG (-1)
#endif

/* Module-specific status codes (portable range -60..-63; this module owns
 * exactly these — see vdog_sd.h for the card core range). */
#define VDOG_ERR_SD_LED_OWNED  (-60) /* acquired while the other side owns  */
#define VDOG_ERR_SD_LED_TOKEN  (-61) /* forged / stale / double release     */
#define VDOG_ERR_SD_LED_STATE  (-62) /* release of an unowned pad           */
#define VDOG_ERR_SD_LED_REFUSE (-63) /* LED effect refused: SD owns CS21    */

/* The aliased pad (pin-map rows sd,SPI_CS + indicator,USER_LED). Any
 * other GPIO is a configuration error, not a pad this model owns. */
#define VDOG_SD_LED_GPIO 21u

typedef enum {
    VDOG_SD_LED_FREE = 0,  /* nobody drives the pad                        */
    VDOG_SD_LED_SD,        /* SD SPI CS in service (bus mounted/active)    */
    VDOG_SD_LED_LED        /* user-LED effect session (SD must be down)    */
} vdog_sd_led_owner_t;

/* Every way the user LED can ever be driven (pin-map USER_LED row names
 * blink/heartbeat/PWM explicitly; DIRECT covers any other pad write). */
typedef enum {
    VDOG_SD_LED_EFFECT_BLINK = 0,
    VDOG_SD_LED_EFFECT_HEARTBEAT,
    VDOG_SD_LED_EFFECT_PWM,
    VDOG_SD_LED_EFFECT_DIRECT,
    VDOG_SD_LED_EFFECT_COUNT
} vdog_sd_led_effect_t;

/* Opaque acquire token (generation-stamped; 0 is never valid). */
typedef uint32_t vdog_sd_led_token_t;

typedef struct {
    vdog_sd_led_owner_t owner;
    vdog_sd_led_token_t token;      /* live token of the current owner     */
    uint32_t generation;            /* monotonic acquire counter (no wrap) */
    uint32_t handoffs;              /* successful acquires (measured)      */
    uint32_t led_refusals;          /* effects refused while SD owns (meas)*/
    uint32_t refused_forged;        /* forged/stale/double releases (meas) */
} vdog_sd_led_t;

/* Put the pad in the FREE state (fresh instance; safe on zeroed memory). */
void vdog_sd_led_init(vdog_sd_led_t *st);

/* Single-owner acquisitions. Both refuse with VDOG_ERR_SD_LED_OWNED while
 * the other side holds the pad — no preemption either way — and hand out
 * a fresh generation token on success. NULL out-token is refused. */
int vdog_sd_led_acquire_sd(vdog_sd_led_t *st, vdog_sd_led_token_t *out);
int vdog_sd_led_acquire_led(vdog_sd_led_t *st, vdog_sd_led_token_t *out);

/* Release demands the exact live token AND the matching owner identity:
 * forged or stale tokens and double release return VDOG_ERR_SD_LED_TOKEN,
 * release of an unowned pad VDOG_ERR_SD_LED_STATE; the state never
 * changes on refusal. */
int vdog_sd_led_release(vdog_sd_led_t *st, vdog_sd_led_owner_t who,
                        vdog_sd_led_token_t token);

/* THE pad-write gate: returns VDOG_OK only when the SD CS does not own
 * the pin. Every blink/heartbeat/PWM/direct path must pass through here
 * (and only here) before touching GPIO21; refusals increment the measured
 * led_refusals counter. effect must be a valid enumerator.
 *
 * NOTE (review 1.4 R1-5): a bare allow-check does NOT reserve the pad —
 * between the check and the actual GPIO write, the SD side can acquire
 * the pad and start driving CS on the same wire. Anything that intends
 * to WRITE the pad must use the reserve-through-write pair below, and on
 * the target the adapter serializes the pair against SD mount/unmount
 * with a mutex. */
int vdog_sd_led_allow_effect(vdog_sd_led_t *st,
                             vdog_sd_led_effect_t effect);

/* Reserve-through-write pair (review 1.4 R1-5). begin_effect performs the
 * gate check AND the pad reservation as ONE state transition: it returns
 * VDOG_OK only after the pad is held as the LED side, handing out a
 * token; while that reservation is live, vdog_sd_led_acquire_sd() is
 * refused, so the effect's actual GPIO21 write can never have SD drop CS
 * underneath it mid-write. SD never preempts a held effect, and the
 * effect must end before SD can mount. end_effect demands the live token
 * (forged/stale tokens return VDOG_ERR_SD_LED_TOKEN). A refusal is
 * counted in led_refusals and leaves the pad untouched. */
int vdog_sd_led_begin_effect(vdog_sd_led_t *st, vdog_sd_led_effect_t effect,
                             vdog_sd_led_token_t *out_token);
int vdog_sd_led_end_effect(vdog_sd_led_t *st, vdog_sd_led_token_t token);

/* Current owner for observers/tests. NULL reports FREE. */
vdog_sd_led_owner_t vdog_sd_led_owner(const vdog_sd_led_t *st);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_SD_LED_H */
