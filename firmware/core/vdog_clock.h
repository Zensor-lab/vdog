/*
 * vdog_clock - Stage 1.9 wall-clock authority (docs/plans/1.9-assignment.md
 * §4). A pure, caller-owned mapping between the monotonic boot clock and
 * UTC: it persists nothing, reads no card, touches no radio and owns no
 * clock of its own (D-2/D-1). The recorder consumes the shipped
 * vdog_seg_clock_t vocabulary through the cfg.map_clock seam
 * (vdog_segment.h:239-247); this module NEVER redefines it (D-9).
 *
 * Error surface is EXACTLY two codes (§8.2):
 *   VDOG_ERR_CLOCK_FMT  -158  UTC text not canonical / not derivable, or
 *                           a projection outside the calendar bounds.
 *   VDOG_ERR_CLOCK_JUMP -159  the monotonic floor was violated: a
 *                           now_us() sample regressed or refused where
 *                           a floor is mandatory.
 * Every domain violation is VDOG_ERR_INVALID_ARG; UNKNOWN is NOT a code,
 * it is the successful absent-pair answer (§4.3).
 */
#ifndef VDOG_CLOCK_H
#define VDOG_CLOCK_H

#include <stdint.h>

#include "vdog_segment.h" /* vdog_seg_clock_t / _src_t / _UTC_CHARS: reuse,
                           * never duplicate the writer's vocabulary (D-9) */
#include "vdog_sd.h"      /* vdog_sd_now_us_fn (int, vdog_sd.h:382)        */

#ifdef __cplusplus
extern "C" {
#endif

/* cutover_ask() verdicts (§4.5). */
#define VDOG_CLOCK_CUTOVER_NONE 0u
#define VDOG_CLOCK_CUTOVER_SRC 1u
#define VDOG_CLOCK_CUTOVER_JUMP 2u
#define VDOG_CLOCK_CUTOVER_UNC 3u

/* Drift policy (Q1 ruling): 50 ppm default, caller-only, capped so the
 * q/r split in §4.3 can never overflow. */
#define VDOG_CLOCK_DRIFT_PPM_DEFAULT 50u
#define VDOG_CLOCK_DRIFT_PPM_MAX 1000000u

/* Calendar bounds: [1970-01-01T00:00:00.000Z, 9999-12-31T23:59:59.999Z].
 * 10000-01-01T00:00:00.000Z is 253402300800000 and is REFUSED. */
#define VDOG_CLOCK_EPOCH_MS_MIN 0x0ull
#define VDOG_CLOCK_EPOCH_MS_MAX 253402300799999ull

/* Two clock codes, exactly (§8.2). They join the pairwise-distinctness
 * case in test_vdog_segment_contract.c. */
#define VDOG_ERR_CLOCK_FMT (-158)
#define VDOG_ERR_CLOCK_JUMP (-159)

/* The whole instance is plain caller-owned data: no .bss, no singleton,
 * init twice is legal (D-1). sizeof <= 256 B is asserted by a case (T-A3).
 */
typedef struct {
    uint32_t magic, inited;
    uint32_t drift_ppm;        /* 1..VDOG_CLOCK_DRIFT_PPM_MAX               */
    uint64_t max_unc_ms;       /* 1..VDOG_SEG_UINT53_MAX (V2-H1: uint64,
                                * else the > UINT53_MAX guard is dead code) */
    uint32_t have_floor, have_anchor;
    uint64_t floor_boot_us;    /* last accepted now_us() (monotonic floor)  */
    vdog_seg_clock_src_t src;  /* PHONE or SNTP once anchored (D-4)         */
    uint64_t anchor_boot_us;   /* floor value at accept                     */
    uint64_t anchor_utc_ms;    /* B1: the PARSED epoch-ms of the anchor     */
    uint64_t anchor_unc_ms;    /* uncertainty claimed at the anchor         */
    uint64_t last_accepted_ms; /* previous accepted epoch-ms (dedupe)       */
    uint64_t accepted_count;   /* accept() calls that applied               */
    uint64_t refused_count;    /* accept() calls refused pre-mutation       */
    uint64_t monotonic_clamps; /* answered now_us() samples running BACKWARD*/
    uint64_t clock_failures;   /* now_us() calls that REFUSED (V2-B4)       */
    int err_code;              /* last refusal, 0 = none                    */
} vdog_clock_t;

/* H1: RETURNS int. NULL -> VDOG_ERR_INVALID_ARG (zero writes).
 * drift_ppm == 0 selects VDOG_CLOCK_DRIFT_PPM_DEFAULT (50, Q1);
 * drift_ppm > 1000000 -> VDOG_ERR_INVALID_ARG; max_unc_ms == 0 or
 * > VDOG_SEG_UINT53_MAX -> VDOG_ERR_INVALID_ARG (domain violations are
 * argument violations; the clock adds NO third code, §8.2). On success
 * have_floor = 0, have_anchor = 0 (UNKNOWN, D-4), all counters zero,
 * magic/inited stamped. */
int vdog_clock_init(vdog_clock_t *c, uint32_t drift_ppm,
                    uint64_t max_unc_ms);

/* D-2/D-3: now_us < floor -> monotonic_clamps++, floor UNCHANGED, returns
 * VDOG_ERR_CLOCK_JUMP, and every field OTHER than that counter untouched;
 * now_us >= floor -> floor = now_us, VDOG_OK. */
int vdog_clock_advance_floor(vdog_clock_t *c, uint64_t now_us);

/* §4.4 — the only door UTC can enter. now_us is the shipped
 * vdog_sd_now_us_fn face (V2-B4: an int return can carry a refusal).
 * src must be PHONE or SNTP (UNKNOWN input -> INVALID_ARG: one cannot
 * "accept" an absence). NULL clock/utc/now_us/out_* -> INVALID_ARG
 * (H4-5), counters untouched. Malformed/underivable UTC ->
 * VDOG_ERR_CLOCK_FMT, zero mutations. out_applied is the portable
 * change-dedupe flag, explicitly NOT the TimeResponse.applied wire field
 * (contracts/device-v1.yaml:1300 freezes that const: true; H4-1). */
int vdog_clock_accept(vdog_clock_t *c, const char *utc, uint64_t unc_ms,
                      vdog_seg_clock_src_t src, vdog_sd_now_us_fn now_us,
                      void *ctx, int *out_applied, int *out_changed,
                      int *out_jump);

/* PURE (H3): never calls now_us(), reads NOTHING mutable, mutates
 * nothing. UNKNOWN answers VDOG_OK with the validate-LEGAL absent pair
 * (§4.3); the shipped vdog_segment_validate_clock stays the only
 * opinion about validity (D-9). */
int vdog_clock_snapshot_at(const vdog_clock_t *c, uint64_t at_boot_us,
                           vdog_seg_clock_t *out);

/* THE writer seam: install as cfg.map_clock (vdog_segment.h:239-247).
 * ctx is a vdog_clock_t*. UNKNOWN maps to the absent pair with VDOG_OK —
 * an absent clock must never stop the recorder. Anchored maps to
 * source/has_utc/rendered start_utc/has_uncertainty/uncertainty_ms via
 * §4.3's pure math at start_boot_us. VDOG_OK on both faces; only a NULL
 * arg refuses (INVALID_ARG), and then out is untouched. */
int vdog_clock_map_hook(void *ctx, uint64_t start_boot_us,
                        vdog_seg_clock_t *out);

/* PURE (H3): the single arithmetic heart of §4.3. No now_us, no I/O, no
 * mutation; NULL c/out_utc_ms/out_unc_ms/out_known -> INVALID_ARG.
 * V2-H2: UNKNOWN is ANSWERED, never refused — have_anchor == 0 ->
 * VDOG_OK with *out_known = 0 and BOTH value outs UNTOUCHED; anchored ->
 * *out_known = 1 plus both values. */
int vdog_clock_map(const vdog_clock_t *c, uint64_t at_boot_us,
                   uint64_t *out_utc_ms, uint64_t *out_unc_ms,
                   uint8_t *out_known);

/* Q11 ruling + amendment: mutates NOTHING. active is the RESOLVED
 * snapshot the ACTIVE segment was begun with (vdog_segment_final_t.clock,
 * vdog_segment.h:267) and active_start_boot_us its start_boot_us
 * (:266) — which may PREDATE anchor_boot_us, so every delta is SIGNED
 * (B1/Q11), §4.5. A refused now_us() asks nothing: -159, reason
 * unwritten, NO counter moves. */
int vdog_clock_cutover_ask(const vdog_clock_t *c,
                           const vdog_seg_clock_t *active,
                           uint64_t active_start_boot_us,
                           vdog_sd_now_us_fn now_us, void *ctx,
                           uint32_t *out_reason);

/* §4.2 integer-only renderer; NULL out -> INVALID_ARG; out of
 * [EPOCH_MS_MIN, EPOCH_MS_MAX] -> VDOG_ERR_CLOCK_FMT, buffer untouched. */
int vdog_clock_render_utc(uint64_t epoch_ms,
                          char out[VDOG_SEG_CLOCK_UTC_CHARS + 1u]);

/* §4.2 strict inverse of the renderer: EXACTLY 24 canonical characters
 * YYYY-MM-DDTHH:MM:SS.mmmZ, leap-valid, in-bounds. NULL utc or NULL
 * out_epoch_ms -> VDOG_ERR_INVALID_ARG (§4.1); a non-canonical shape or
 * an underivable value -> VDOG_ERR_CLOCK_FMT. *out_epoch_ms is untouched
 * on refusal. */
int vdog_clock_parse_utc(const char *utc, uint64_t *out_epoch_ms);

/* Last refusal of THIS instance (0 = none). NULL c or code_out ->
 * INVALID_ARG. */
int vdog_clock_error(const vdog_clock_t *c, int *code_out);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_CLOCK_H */
