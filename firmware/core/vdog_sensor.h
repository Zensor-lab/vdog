/*
 * vdog portable sensor identity & configuration model (package 1.3, plan
 * A1 — docs/plans/1.3-assignment.md). Pure C11, host-tested; this is the
 * desk half of "detect/configure the actual Sense sensor": classification
 * of a probed DVP sensor ID, the qualified frame profiles, and the strict
 * MEASURED vs CONFIGURED separation. Nothing here talks to hardware, an
 * SDK, or a runtime — the probe value is handed in by the target-side
 * adapter (components/vdog_camera) and classified offline.
 *
 * Acceptance carried forward from package 1.2 (recorded deviation): the
 * current XIAO ESP32S3 Sense sensors OV5640 and OV3660 are ACCEPTED; the
 * legacy OV2640 is REJECTED unless separately qualified (this module
 * refuses it — no qualification record exists); any other probed ID or a
 * failed probe is REJECTED with a specific status code, never a generic
 * failure. The live-probe DEVICE half runs only under plan §8 (gated).
 *
 * Evidence discipline (1.2 finding 2 extended): a runtime probe ID is
 * tagged MEASURED; a build/profile declaration is tagged CONFIGURED. A
 * CONFIGURED tag can never satisfy a detected claim: acceptance requires a
 * MEASURED probed identity, and vdog_sensor_compare() rejects a "measured"
 * side that is actually CONFIGURED with VDOG_ERR_SENSOR_SOURCE.
 */
#ifndef VDOG_SENSOR_H
#define VDOG_SENSOR_H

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
#ifndef VDOG_ERR_BUFFER_TOO_SMALL
#define VDOG_ERR_BUFFER_TOO_SMALL (-2)
#endif

/* Module-specific status codes (board uses -10.., mem -20..; these stay
 * distinct so a log line names the failing model, not a generic error). */
#define VDOG_ERR_SENSOR_PROBE      (-30) /* probe never succeeded / absent */
#define VDOG_ERR_SENSOR_UNKNOWN    (-31) /* probed ID is not a known sensor */
#define VDOG_ERR_SENSOR_UNQUALIFIED (-32) /* legacy OV2640: rejected absent a
                                           * separate qualification record    */
#define VDOG_ERR_SENSOR_MISMATCH   (-33) /* CONFIGURED expectation conflicts
                                          * with the MEASURED probe          */
#define VDOG_ERR_SENSOR_SOURCE     (-34) /* a "detected" claim backed by a
                                          * CONFIGURED tag (never satisfies) */

/* DVP sensor probe identifiers (the values a successful runtime probe
 * reports for the three sensors this model knows; matches the pinned
 * driver's sensor-ID constants for OV5640/OV3660/OV2640). */
#define VDOG_SENSOR_PID_OV5640 0x5640u
#define VDOG_SENSOR_PID_OV3660 0x3660u
#define VDOG_SENSOR_PID_OV2640 0x0026u

typedef enum {
    VDOG_SENSOR_KIND_NONE = 0,   /* nothing probed / probe failed           */
    VDOG_SENSOR_KIND_OV5640,     /* qualified (current Sense baseline)      */
    VDOG_SENSOR_KIND_OV3660,     /* qualified (current Sense baseline)      */
    VDOG_SENSOR_KIND_OV2640,     /* legacy: REJECTED-unqualified            */
    VDOG_SENSOR_KIND_UNKNOWN,    /* probed, but not any sensor above        */
    VDOG_SENSOR_KIND_COUNT
} vdog_sensor_kind_t;

/* Evidence source tags (vdog_mem convention, same numeric values). */
#define VDOG_SENSOR_SOURCE_MEASURED   0u /* read from the sensor at runtime  */
#define VDOG_SENSOR_SOURCE_CONFIGURED 1u /* declared by the build/profile    */

/* One sensor identity with its evidence tag. `probed` is 1 only when the
 * value came from a successful runtime probe; a CONFIGURED statement is
 * never `probed` and never satisfies an acceptance claim. */
typedef struct {
    uint16_t pid;             /* DVP probe ID (VDOG_SENSOR_PID_* or foreign) */
    vdog_sensor_kind_t kind;  /* classification of pid                       */
    uint8_t source;           /* VDOG_SENSOR_SOURCE_MEASURED | _CONFIGURED   */
    uint8_t probed;           /* 1 = from a successful runtime probe         */
} vdog_sensor_id_t;

/* Qualified JPEG frame profiles (the ONLY geometries Part A accepts):
 * VGA 640x480 and SVGA 800x600. */
typedef enum {
    VDOG_SENSOR_PROFILE_VGA = 0,  /* 640 x 480 */
    VDOG_SENSOR_PROFILE_SVGA,     /* 800 x 600 */
    VDOG_SENSOR_PROFILE_COUNT
} vdog_sensor_profile_t;

/* Build/profile configuration — every field is CONFIGURED evidence. */
typedef struct {
    vdog_sensor_profile_t profile;       /* geometry expectation             */
    vdog_sensor_kind_t expected_kind;    /* sensor expectation (qualified)   */
    uint16_t nominal_fps;                /* requested rate, 1..30            */
} vdog_sensor_config_t;

/* media-v1 bounds this module enforces on configuration (§2): dimensions
 * positive and each <= 1600; nominal FPS an integer 1..30. */
#define VDOG_SENSOR_DIM_MAX       1600u
#define VDOG_SENSOR_NOMINAL_FPS_MIN 1u
#define VDOG_SENSOR_NOMINAL_FPS_MAX 30u

/* Stable lower-case names for logs (never NULL; "none"/"unknown"). */
const char *vdog_sensor_kind_name(vdog_sensor_kind_t kind);

/* Map a probed DVP ID to its kind. VDOG_OK on a known sensor
 * (OV5640/OV3660/OV2640); VDOG_ERR_SENSOR_UNKNOWN for any other ID;
 * VDOG_ERR_INVALID_ARG when out_kind is NULL. The verdict is separate
 * from qualification — see vdog_sensor_accept_probe(). */
int vdog_sensor_classify_pid(uint16_t pid, vdog_sensor_kind_t *out_kind);

/* Build a MEASURED identity from a successful runtime probe value.
 * kind is derived from pid (foreign -> UNKNOWN). NULL out is ignored. */
void vdog_sensor_id_from_probe(uint16_t pid, vdog_sensor_id_t *out);

/* Build a CONFIGURED identity statement from a profile expectation.
 * Never marks the identity as probed. NULL out is ignored. */
void vdog_sensor_id_from_config(vdog_sensor_kind_t kind,
                                vdog_sensor_id_t *out);

/* The acceptance gate (carried 1.2 deviation). Returns VDOG_OK only for a
 * MEASURED, actually-probed OV5640 or OV3660 whose kind agrees with its
 * pid (a forged struct is treated as UNKNOWN). Verdicts:
 *   VDOG_ERR_INVALID_ARG         probe == NULL
 *   VDOG_ERR_SENSOR_PROBE        kind NONE / probed flag cleared (a probe
 *                                that never succeeded is rejected here)
 *   VDOG_ERR_SENSOR_UNQUALIFIED  OV2640 (legacy; separately unqualified)
 *   VDOG_ERR_SENSOR_UNKNOWN      kind UNKNOWN or pid/kind disagreement */
int vdog_sensor_accept_probe(const vdog_sensor_id_t *probe);

/* Validate a CONFIGURED profile: profile in range, nominal_fps 1..30, and
 * expected_kind must be one of the two qualified kinds. Declaring OV2640
 * as the expectation returns VDOG_ERR_SENSOR_UNQUALIFIED (the model will
 * not configure toward a sensor it cannot accept); NONE/UNKNOWN/foreign
 * return VDOG_ERR_INVALID_ARG. NULL cfg -> VDOG_ERR_INVALID_ARG. */
int vdog_sensor_check_config(const vdog_sensor_config_t *cfg);

/* Exact geometry of a qualified profile. VDOG_OK with both out-params
 * set; NULL out-params -> VDOG_ERR_INVALID_ARG; profile outside the
 * qualified set -> VDOG_ERR_INVALID_ARG (no other geometry in v1). */
int vdog_sensor_profile_dims(vdog_sensor_profile_t profile,
                             uint16_t *w, uint16_t *h);

/* Compare the MEASURED probe against the CONFIGURED expectation.
 * measured must be MEASURED+probed (else VDOG_ERR_SENSOR_PROBE, or
 * VDOG_ERR_SENSOR_SOURCE when it carries a CONFIGURED tag — a declared
 * value can never impersonate a detection); configured must be a
 * CONFIGURED statement (else VDOG_ERR_INVALID_ARG). VDOG_OK when the
 * kinds match exactly; VDOG_ERR_SENSOR_MISMATCH otherwise. NULL either
 * side -> VDOG_ERR_INVALID_ARG. */
int vdog_sensor_compare(const vdog_sensor_id_t *measured,
                        const vdog_sensor_id_t *configured);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_SENSOR_H */
