/*
 * vdog_power - Stage 1.10 power and battery policy (plan
 * docs/plans/1.10-assignment.md Sec. 5). Leaf of the header
 * DAG: includes only <stdint.h>, references no other vdog
 * header. Pure, caller-owned, ZERO file-scope mutable
 * state. There is deliberately NO percentage field and
 * NO percentage API anywhere in this module: voltage
 * never implies a percentage (contracts/device-v1.yaml
 * PowerStatus, docs/specs/firmware.md Sec. 6).
 */
#ifndef VDOG_POWER_H
#define VDOG_POWER_H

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
#ifndef VDOG_ERR_SUP_POWER
#define VDOG_ERR_SUP_POWER (-173) /* power sample/policy refusal */
#endif

/* Sanity bound for a measured pack voltage, NOT a
 * calibration claim: a sample outside 1..5000 mV is a
 * domain refusal, never a clamped reading. */
#define VDOG_POWER_MV_MAX 5000u

typedef struct {
    uint8_t has_mv;      /* 1 = mv was measured, 0 = absent */
    uint32_t mv;         /* valid only when has_mv */
    uint8_t has_external; /* 1 = supply state was measured */
    uint8_t external;    /* valid only when has_external */
    uint8_t calibrated;  /* 1 only with a reviewed calibration table */
} vdog_power_sample_t;

/* Nullable status mirroring contracts/device-v1.yaml
 * PowerStatus. has_* == 0 means the field is absent
 * (null on the wire), never zero. */
typedef struct {
    uint8_t has_mv;
    uint32_t mv;
    uint8_t has_external;
    uint8_t external;
    uint8_t calibrated;
} vdog_power_status_t;

typedef struct {
    uint32_t magic;
    vdog_power_sample_t last_sample;
    vdog_power_status_t last_status;
} vdog_power_t;

#define VDOG_POWER_MAGIC 0x56504F57u /* "VPOW" */

/* Zero the instance. NULL -> VDOG_ERR_INVALID_ARG. */
int vdog_power_init(vdog_power_t *p);

/* Domain-check a sample: NULL -> VDOG_ERR_INVALID_ARG;
 * has_mv with mv outside 1..VDOG_POWER_MV_MAX ->
 * VDOG_ERR_INVALID_ARG. Absent faces are always legal. */
int vdog_power_validate_sample(const vdog_power_sample_t *s);

/* Pure projection sample -> status. NULL -> invalid arg. */
int vdog_power_to_status(const vdog_power_sample_t *s,
                         vdog_power_status_t *out);

/* Low-power verdict, pure over sample + threshold.
 * Returns 1 only when calibrated == 1 AND has_mv == 1
 * AND low_power_mv > 0 AND mv <= low_power_mv. Every
 * other combination, including calibrated && !has_mv,
 * answers 0. NULL -> VDOG_ERR_INVALID_ARG. */
int vdog_power_is_low_power(const vdog_power_sample_t *s,
                            uint32_t low_power_mv);

/* Remember a validated sample in the instance. NULL or
 * domain-invalid -> VDOG_ERR_INVALID_ARG, no writes. */
int vdog_power_record(vdog_power_t *p, const vdog_power_sample_t *s);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_POWER_H */
