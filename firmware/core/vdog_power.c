/*
 * vdog_power implementation. Pure policy only: no
 * hardware, no clock, no allocation, no file-scope
 * mutable state.
 */
#include "vdog_power.h"

#include <string.h>

int vdog_power_init(vdog_power_t *p)
{
    if (p == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(p, 0, sizeof(*p));
    p->magic = VDOG_POWER_MAGIC;
    return VDOG_OK;
}

int vdog_power_validate_sample(const vdog_power_sample_t *s)
{
    if (s == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (s->has_mv && (s->mv == 0u || s->mv > VDOG_POWER_MV_MAX)) {
        return VDOG_ERR_INVALID_ARG;
    }
    return VDOG_OK;
}

int vdog_power_to_status(const vdog_power_sample_t *s,
                         vdog_power_status_t *out)
{
    if (s == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (vdog_power_validate_sample(s) != VDOG_OK) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->has_mv = s->has_mv;
    out->mv = s->has_mv ? s->mv : 0u;
    out->has_external = s->has_external;
    out->external = s->has_external ? s->external : 0u;
    out->calibrated = s->calibrated;
    return VDOG_OK;
}

int vdog_power_is_low_power(const vdog_power_sample_t *s,
                            uint32_t low_power_mv)
{
    if (s == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (!s->calibrated || !s->has_mv || low_power_mv == 0u) {
        return 0;
    }
    return (s->mv <= low_power_mv) ? 1 : 0;
}

int vdog_power_record(vdog_power_t *p, const vdog_power_sample_t *s)
{
    vdog_power_status_t st;

    if (p == NULL || s == NULL || p->magic != VDOG_POWER_MAGIC) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (vdog_power_to_status(s, &st) != VDOG_OK) {
        return VDOG_ERR_INVALID_ARG;
    }
    p->last_sample = *s;
    p->last_status = st;
    return VDOG_OK;
}
