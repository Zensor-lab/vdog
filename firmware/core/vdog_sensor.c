/*
 * vdog portable sensor identity & configuration model — implementation
 * (package 1.3, plan A1). Const tables + pure lookups/decisions only:
 * nothing here touches hardware, an SDK, or a runtime. See vdog_sensor.h
 * for the contract.
 */
#include <stddef.h>

#include "vdog_sensor.h"

/* Qualified sensor table: the two current Sense sensors are accepted, the
 * legacy OV2640 is listed (so it classifies as itself) but acceptance
 * refuses it until a separate qualification record exists. */
typedef struct {
    uint16_t pid;
    vdog_sensor_kind_t kind;
} vdog_sensor_known_t;

static const vdog_sensor_known_t g_known[] = {
    { VDOG_SENSOR_PID_OV5640, VDOG_SENSOR_KIND_OV5640 },
    { VDOG_SENSOR_PID_OV3660, VDOG_SENSOR_KIND_OV3660 },
    { VDOG_SENSOR_PID_OV2640, VDOG_SENSOR_KIND_OV2640 },
};

static const char *const g_kind_names[VDOG_SENSOR_KIND_COUNT] = {
    "none", "ov5640", "ov3660", "ov2640", "unknown",
};

const char *vdog_sensor_kind_name(vdog_sensor_kind_t kind)
{
    if ((unsigned)kind >= (unsigned)VDOG_SENSOR_KIND_COUNT) {
        return "unknown";
    }
    return g_kind_names[(unsigned)kind];
}

static int kind_is_qualified(vdog_sensor_kind_t kind)
{
    return kind == VDOG_SENSOR_KIND_OV5640 || kind == VDOG_SENSOR_KIND_OV3660;
}

int vdog_sensor_classify_pid(uint16_t pid, vdog_sensor_kind_t *out_kind)
{
    size_t i;

    if (out_kind == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    for (i = 0; i < sizeof(g_known) / sizeof(g_known[0]); ++i) {
        if (g_known[i].pid == pid) {
            *out_kind = g_known[i].kind;
            return VDOG_OK;
        }
    }
    *out_kind = VDOG_SENSOR_KIND_UNKNOWN;
    return VDOG_ERR_SENSOR_UNKNOWN;
}

void vdog_sensor_id_from_probe(uint16_t pid, vdog_sensor_id_t *out)
{
    if (out == NULL) {
        return;
    }
    out->pid = pid;
    if (vdog_sensor_classify_pid(pid, &out->kind) != VDOG_OK) {
        out->kind = VDOG_SENSOR_KIND_UNKNOWN;
    }
    out->source = (uint8_t)VDOG_SENSOR_SOURCE_MEASURED;
    out->probed = 1u;
}

void vdog_sensor_id_from_config(vdog_sensor_kind_t kind,
                                vdog_sensor_id_t *out)
{
    size_t i;

    if (out == NULL) {
        return;
    }
    out->pid = 0u;
    for (i = 0; i < sizeof(g_known) / sizeof(g_known[0]); ++i) {
        if (g_known[i].kind == kind) {
            out->pid = g_known[i].pid;
            break;
        }
    }
    out->kind = ((unsigned)kind < (unsigned)VDOG_SENSOR_KIND_COUNT)
                    ? kind : VDOG_SENSOR_KIND_UNKNOWN;
    out->source = (uint8_t)VDOG_SENSOR_SOURCE_CONFIGURED;
    out->probed = 0u;
}

int vdog_sensor_accept_probe(const vdog_sensor_id_t *probe)
{
    vdog_sensor_kind_t classified;

    if (probe == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (probe->kind == VDOG_SENSOR_KIND_NONE || probe->probed == 0u) {
        return VDOG_ERR_SENSOR_PROBE; /* never probed / probe failed        */
    }
    if (probe->source != (uint8_t)VDOG_SENSOR_SOURCE_MEASURED) {
        return VDOG_ERR_SENSOR_SOURCE; /* probed flag set, but the tag says */
    }                                  /* CONFIGURED — never satisfies      */
                                       /* an acceptance claim (TE/reviewer) */
    /* A struct whose kind disagrees with its pid is treated as UNKNOWN:
     * the classification derives from the probe value, never trusted from
     * the caller. */
    if (vdog_sensor_classify_pid(probe->pid, &classified) != VDOG_OK) {
        classified = VDOG_SENSOR_KIND_UNKNOWN;
    }
    if (classified != probe->kind) {
        return VDOG_ERR_SENSOR_UNKNOWN;
    }
    if (probe->kind == VDOG_SENSOR_KIND_OV2640) {
        return VDOG_ERR_SENSOR_UNQUALIFIED; /* legacy, not qualified        */
    }
    if (kind_is_qualified(probe->kind)) {
        return VDOG_OK;
    }
    return VDOG_ERR_SENSOR_UNKNOWN;
}

int vdog_sensor_check_config(const vdog_sensor_config_t *cfg)
{
    if (cfg == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if ((unsigned)cfg->profile >= (unsigned)VDOG_SENSOR_PROFILE_COUNT) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (cfg->nominal_fps < VDOG_SENSOR_NOMINAL_FPS_MIN ||
        cfg->nominal_fps > VDOG_SENSOR_NOMINAL_FPS_MAX) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (cfg->expected_kind == VDOG_SENSOR_KIND_OV2640) {
        return VDOG_ERR_SENSOR_UNQUALIFIED;
    }
    if (!kind_is_qualified(cfg->expected_kind)) {
        return VDOG_ERR_INVALID_ARG;
    }
    return VDOG_OK;
}

int vdog_sensor_profile_dims(vdog_sensor_profile_t profile,
                             uint16_t *w, uint16_t *h)
{
    if (w == NULL || h == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    switch (profile) {
    case VDOG_SENSOR_PROFILE_VGA:
        *w = 640u;
        *h = 480u;
        return VDOG_OK;
    case VDOG_SENSOR_PROFILE_SVGA:
        *w = 800u;
        *h = 600u;
        return VDOG_OK;
    default:
        return VDOG_ERR_INVALID_ARG;
    }
}

int vdog_sensor_compare(const vdog_sensor_id_t *measured,
                        const vdog_sensor_id_t *configured)
{
    if (measured == NULL || configured == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (measured->source == (uint8_t)VDOG_SENSOR_SOURCE_CONFIGURED) {
        return VDOG_ERR_SENSOR_SOURCE; /* CONFIGURED never satisfies a
                                        * detected claim                     */
    }
    if (measured->source != (uint8_t)VDOG_SENSOR_SOURCE_MEASURED ||
        measured->probed == 0u ||
        measured->kind == VDOG_SENSOR_KIND_NONE) {
        return VDOG_ERR_SENSOR_PROBE;
    }
    if (configured->source != (uint8_t)VDOG_SENSOR_SOURCE_CONFIGURED) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (measured->kind != configured->kind) {
        return VDOG_ERR_SENSOR_MISMATCH;
    }
    return VDOG_OK;
}
