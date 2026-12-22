/*
 * vdog_clock - Stage 1.9 wall-clock authority (docs/plans/1.9-assignment.md
 * §4). Pure integer arithmetic only (L1): no C-library calendar or
 * clock facility is ever consulted — both directions are Howard
 * Hinnant's civil-calendar algorithms transcribed to int64_t/uint64_t
 * (§4.2). Zero file-scope mutable state (§9.2); the instance is
 * caller-owned.
 */
#include <string.h>

#include "vdog_clock.h"

#define CLOCK_MAGIC 0x434C4B31u /* "CLK1" */

/* ---- §4.2 calendar core: integer-only, both directions ---------------- */

static int64_t clk_days_from_civil(int64_t y, int64_t m, int64_t d)
{
    int64_t era;
    int64_t yoe;
    int64_t doy;
    int64_t doe;

    y -= (m <= 2);
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (doe - 719468);
}

static void clk_civil_from_days(int64_t z, int64_t *out_y, int64_t *out_m,
                                int64_t *out_d)
{
    int64_t era;
    int64_t doe;
    int64_t yoe;
    int64_t y;
    int64_t doy;
    int64_t mp;

    z += 719468;
    /* V2-B3: the DIVISOR is 146097 (days per 400-year era); ONLY the
     * negative-floor adjustment subtracts 146096. */
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *out_d = doy - (153 * mp + 2) / 5 + 1;
    *out_m = mp + (mp < 10 ? 3 : -9);
    y += (*out_m <= 2);
    *out_y = y;
}

/* Floor division toward MINUS infinity (§4.2): C truncates toward zero,
 * so a negative numerator needs the sign correction. At delta_us = -1
 * this yields -1 ms, never 0 — the stale-anchor stamping bug B1 cannot
 * be reproduced (T-H2/T-I4). */
static int64_t clk_floor_div(int64_t a, int64_t b)
{
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) {
        q -= 1;
    }
    return q;
}

/* Digits-only helper: parse n decimal digits at s, refusing any non-digit
 * and reporting the value. Returns 1 on success. */
static int clk_digits(const char *s, size_t n, uint64_t *out)
{
    uint64_t v = 0;
    size_t i;

    for (i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return 0;
        }
        v = v * 10u + (uint64_t)(s[i] - '0');
    }
    *out = v;
    return 1;
}

/* ---- §4.2 strict parser: EXACTLY "YYYY-MM-DDTHH:MM:SS.mmmZ" ------------ */

int vdog_clock_parse_utc(const char *utc, uint64_t *out_epoch_ms)
{
    uint64_t y;
    uint64_t mo;
    uint64_t d;
    uint64_t hh;
    uint64_t mi;
    uint64_t ss;
    uint64_t mmm;
    int64_t days;
    int64_t epoch;
    int64_t ry;
    int64_t rm;
    int64_t rd;

    if (utc == NULL || out_epoch_ms == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Exactly 24 canonical characters: strlen bounds every fixed-position
     * read below (a short string refuses, it is never read past its NUL).
     */
    if (strlen(utc) != VDOG_SEG_CLOCK_UTC_CHARS) {
        return VDOG_ERR_CLOCK_FMT;
    }
    if (utc[4] != '-' || utc[7] != '-' || utc[10] != 'T' || utc[13] != ':' ||
        utc[16] != ':' || utc[19] != '.' || utc[23] != 'Z') {
        return VDOG_ERR_CLOCK_FMT;
    }
    if (!clk_digits(&utc[0], 4, &y) || !clk_digits(&utc[5], 2, &mo) ||
        !clk_digits(&utc[8], 2, &d) || !clk_digits(&utc[11], 2, &hh) ||
        !clk_digits(&utc[14], 2, &mi) || !clk_digits(&utc[17], 2, &ss) ||
        !clk_digits(&utc[20], 3, &mmm)) {
        return VDOG_ERR_CLOCK_FMT;
    }
    if (mo < 1u || mo > 12u || d < 1u || d > 31u || hh > 23u || mi > 59u ||
        ss > 59u) { /* second 60 refused (T-D3) */
        return VDOG_ERR_CLOCK_FMT;
    }
    days = clk_days_from_civil((int64_t)y, (int64_t)mo, (int64_t)d);
    /* Leap-aware day-in-month: re-materialise the date from the day
     * number; any drift (2023-02-29, month-length lies) is damage. */
    clk_civil_from_days(days, &ry, &rm, &rd);
    if (ry != (int64_t)y || rm != (int64_t)mo || rd != (int64_t)d) {
        return VDOG_ERR_CLOCK_FMT;
    }
    /* Every product in int64_t before the range check; the days bound
     * keeps overflow unreachable and is still guarded. */
    if (days < 0 || days > 2932896) {
        return VDOG_ERR_CLOCK_FMT;
    }
    epoch = days * 86400000 + (int64_t)hh * 3600000 +
            (int64_t)mi * 60000 + (int64_t)ss * 1000 + (int64_t)mmm;
    if (epoch < (int64_t)VDOG_CLOCK_EPOCH_MS_MIN ||
        epoch > (int64_t)VDOG_CLOCK_EPOCH_MS_MAX) {
        return VDOG_ERR_CLOCK_FMT;
    }
    *out_epoch_ms = (uint64_t)epoch;
    return VDOG_OK;
}

/* ---- §4.2 exact inverse renderer ---------------------------------------- */

int vdog_clock_render_utc(uint64_t epoch_ms,
                          char out[VDOG_SEG_CLOCK_UTC_CHARS + 1u])
{
    int64_t secs;
    int64_t rem;
    int64_t days;
    int64_t y;
    int64_t mo;
    int64_t d;
    int64_t hh;
    int64_t mi;
    int64_t ss;
    char buf[VDOG_SEG_CLOCK_UTC_CHARS + 1u];
    size_t i;

    if (out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* VDOG_CLOCK_EPOCH_MS_MIN is 0 and epoch_ms is uint64_t: a value
     * below it cannot exist, so only the upper wall can refuse (xtensa
     * -Werror=type-limits makes the tautology itself an error).          */
    if (epoch_ms > VDOG_CLOCK_EPOCH_MS_MAX) {
        return VDOG_ERR_CLOCK_FMT; /* buffer untouched (T-F7) */
    }
    days = (int64_t)(epoch_ms / 86400000ull);
    rem = (int64_t)(epoch_ms % 86400000ull);
    clk_civil_from_days(days, &y, &mo, &d);
    hh = rem / 3600000;
    rem %= 3600000;
    mi = rem / 60000;
    rem %= 60000;
    ss = rem / 1000;
    secs = rem % 1000; /* the .mmm field */
    /* Hand-rendered fixed-width digits: no printf dependency in core. */
    for (i = 0; i < VDOG_SEG_CLOCK_UTC_CHARS; i++) {
        buf[i] = '0';
    }
    buf[4] = '-';
    buf[7] = '-';
    buf[10] = 'T';
    buf[13] = ':';
    buf[16] = ':';
    buf[19] = '.';
    buf[23] = 'Z';
    buf[VDOG_SEG_CLOCK_UTC_CHARS] = '\0';
#define CLK_PUT(v, w, at)                                                    \
    do {                                                                     \
        int64_t v_ = (v);                                                    \
        size_t at_ = (at) + (w);                                             \
        while (at_-- > (at)) {                                               \
            buf[at_] = (char)('0' + (int)(v_ % 10));                         \
            v_ /= 10;                                                        \
        }                                                                    \
    } while (0)
    CLK_PUT(y, 4, 0);
    CLK_PUT(mo, 2, 5);
    CLK_PUT(d, 2, 8);
    CLK_PUT(hh, 2, 11);
    CLK_PUT(mi, 2, 14);
    CLK_PUT(ss, 2, 17);
    CLK_PUT(secs, 3, 20);
#undef CLK_PUT
    memcpy(out, buf, VDOG_SEG_CLOCK_UTC_CHARS + 1u);
    return VDOG_OK;
}

/* ---- §4.3 the single arithmetic heart (pure, H3) ------------------------ */

/* Signed boot delta (now_us - base_us) as an unsigned magnitude plus a
 * direction, saturating the magnitude at INT64_MAX in BOTH directions so
 * no pair of monotonic clocks can make the difference wrap [R2-F9].
 * Returns 1 when now_us >= base_us (forward) and 0 when it ran back. */
static int clk_delta_us(uint64_t now_us, uint64_t base_us, uint64_t *mag_us)
{
    uint64_t mag = (now_us >= base_us) ? (now_us - base_us)
                                       : (base_us - now_us);
    *mag_us = (mag > (uint64_t)INT64_MAX) ? (uint64_t)INT64_MAX : mag;
    return (now_us >= base_us) ? 1 : 0;
}

static int clk_project(const vdog_clock_t *c, uint64_t at_boot_us,
                       uint64_t *out_utc_ms, uint64_t *out_unc_ms)
{
    int64_t d_us;
    uint64_t mag;
    int64_t shift_ms;
    uint64_t aus;
    uint64_t q;
    uint64_t r;
    uint64_t inc;
    uint64_t unc;
    int64_t utc;

    /* R1-F9 (shared face [R2-F9]): DIRECTION decided unsigned-first in
     * clk_delta_us. Casting the wrapped uint64 difference to int64_t
     * directly could flip sign for a magnitude over INT64_MAX (elapsed
     * UINT64_MAX read as -1), which then projected BACKWARD one
     * millisecond instead of saturating.  The magnitude saturates at
     * INT64_MAX (~292 years - no real boot pair spans it), so the
     * calendar-wall check below answers the absurd elapsed with -158
     * and ZERO mutation (T-D6), never a wrapped value. */
    if (clk_delta_us(at_boot_us, c->anchor_boot_us, &mag)) {
        d_us = (int64_t)mag;
    } else {
        d_us = -(int64_t)mag; /* symmetric (T-I3): the bar runs both ways  */
    }
    shift_ms = clk_floor_div(d_us, 1000); /* floor toward -infinity (§4.2) */
    utc = (int64_t)c->anchor_utc_ms + shift_ms;
    if (utc < (int64_t)VDOG_CLOCK_EPOCH_MS_MIN ||
        utc > (int64_t)VDOG_CLOCK_EPOCH_MS_MAX) {
        return VDOG_ERR_CLOCK_FMT; /* outs untouched (T-F5)                 */
    }
    aus = (d_us < 0) ? (0ull - (uint64_t)d_us) : (uint64_t)d_us; /* SYM    */
    q = aus / 1000000000ull;
    r = aus % 1000000000ull;
    /* H4-4: r * drift_ppm <= (1e9-1) * 1e6 < 2^53; every intermediate
     * stays < 2^64 with the bound aus <= UINT64_MAX. */
    inc = q * (uint64_t)c->drift_ppm +
          (r * (uint64_t)c->drift_ppm + 999999999ull) / 1000000000ull;
    unc = c->anchor_unc_ms + inc; /* cannot wrap: both < 2^63 (§H4-4 bound) */
    if (unc > VDOG_SEG_UINT53_MAX) {
        unc = VDOG_SEG_UINT53_MAX; /* saturate, never wrap (T-D6)           */
    }
    if (unc > c->max_unc_ms) {
        unc = c->max_unc_ms;
    }
    *out_utc_ms = (uint64_t)utc;
    *out_unc_ms = unc;
    return VDOG_OK;
}

int vdog_clock_map(const vdog_clock_t *c, uint64_t at_boot_us,
                   uint64_t *out_utc_ms, uint64_t *out_unc_ms,
                   uint8_t *out_known)
{
    if (c == NULL || out_utc_ms == NULL || out_unc_ms == NULL ||
        out_known == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (c->have_anchor == 0u) {
        /* V2-H2: UNKNOWN is ANSWERED, never refused. Value outs stay
         * UNTOUCHED (T-F2 sentinel-pins this). */
        *out_known = 0u;
        return VDOG_OK;
    }
    *out_known = 1u;
    return clk_project(c, at_boot_us, out_utc_ms, out_unc_ms);
}

int vdog_clock_snapshot_at(const vdog_clock_t *c, uint64_t at_boot_us,
                           vdog_seg_clock_t *out)
{
    uint64_t utc_ms;
    uint64_t unc_ms;
    uint8_t known;
    int rc;
    vdog_seg_clock_t staged;

    if (c == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = vdog_clock_map(c, at_boot_us, &utc_ms, &unc_ms, &known);
    if (rc != VDOG_OK) {
        return rc; /* out untouched (T-H5 discipline)                       */
    }
    memset(&staged, 0, sizeof(staged));
    if (known == 0u) {
        staged.source = VDOG_SEG_CLOCK_UNKNOWN; /* byte-exact absent pair   */
        *out = staged;
        return VDOG_OK;
    }
    rc = vdog_clock_render_utc(utc_ms, staged.start_utc);
    if (rc != VDOG_OK) {
        return rc;
    }
    staged.source = c->src;
    staged.has_utc = 1u;
    staged.uncertainty_ms = unc_ms;
    staged.has_uncertainty = 1u;
    *out = staged;
    return VDOG_OK;
}

int vdog_clock_map_hook(void *ctx, uint64_t start_boot_us,
                        vdog_seg_clock_t *out)
{
    return vdog_clock_snapshot_at((const vdog_clock_t *)ctx, start_boot_us,
                                  out);
}

/* ---- §4.1 instance doors ------------------------------------------------ */

int vdog_clock_init(vdog_clock_t *c, uint32_t drift_ppm, uint64_t max_unc_ms)
{
    if (c == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (drift_ppm > VDOG_CLOCK_DRIFT_PPM_MAX || max_unc_ms == 0ull ||
        max_unc_ms > VDOG_SEG_UINT53_MAX) {
        return VDOG_ERR_INVALID_ARG; /* instance unmoved (T-B2/T-B4)        */
    }
    memset(c, 0, sizeof(*c));
    c->magic = CLOCK_MAGIC;
    c->inited = 1u;
    c->drift_ppm = (drift_ppm == 0u) ? VDOG_CLOCK_DRIFT_PPM_DEFAULT
                                     : drift_ppm;
    c->max_unc_ms = max_unc_ms;
    /* have_floor = 0, have_anchor = 0: UNKNOWN until an accept (D-4). */
    return VDOG_OK;
}

int vdog_clock_advance_floor(vdog_clock_t *c, uint64_t now_us)
{
    if (c == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (now_us < c->floor_boot_us) {
        /* D-3: a regressed sample is a CLAMP, never a refusal (V2-B4):
         * every field OTHER than that one counter is untouched (T-C2). */
        c->monotonic_clamps++;
        return VDOG_ERR_CLOCK_JUMP;
    }
    c->floor_boot_us = now_us;
    c->have_floor = 1u;
    return VDOG_OK;
}

/* ---- §4.4 accept(): the only door UTC can enter ------------------------- */

int vdog_clock_accept(vdog_clock_t *c, const char *utc, uint64_t unc_ms,
                      vdog_seg_clock_src_t src, vdog_sd_now_us_fn now_us,
                      void *ctx, int *out_applied, int *out_changed,
                      int *out_jump)
{
    uint64_t new_ms;
    uint64_t now;
    int rc;
    uint64_t proj_ms;
    uint64_t proj_unc;
    uint64_t adelta;
    int64_t delta_ms;
    uint64_t band;
    int had_anchor;

    /* Preconditions: VDOG_ERR_INVALID_ARG, ZERO writes to the whole
     * instance, counters untouched (H1/H4-5; T-B1/T-D4). */
    if (c == NULL || utc == NULL || now_us == NULL || out_applied == NULL ||
        out_changed == NULL || out_jump == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (src != VDOG_SEG_CLOCK_PHONE && src != VDOG_SEG_CLOCK_SNTP) {
        return VDOG_ERR_INVALID_ARG; /* cannot "accept" an absence (T-D4)   */
    }
    if (unc_ms > VDOG_SEG_UINT53_MAX) {
        return VDOG_ERR_INVALID_ARG; /* V2-H1: uint64 field, guard LIVE     */
    }
    rc = vdog_clock_parse_utc(utc, &new_ms);
    if (rc == VDOG_ERR_INVALID_ARG) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (rc != VDOG_OK) {
        c->refused_count++; /* refused pre-mutation (the ledger's own face) */
        c->err_code = VDOG_ERR_CLOCK_FMT;
        return VDOG_ERR_CLOCK_FMT; /* zero mutations otherwise (T-D3)       */
    }

    /* Step 1: the shipped vdog_sd_now_us_fn face (V2-B4). */
    rc = now_us(ctx, &now);
    if (rc != VDOG_OK) {
        /* A REFUSED read is a failure, never a clamp: clock_failures++
         * and monotonic_clamps stays 0 (T-C3/T-D7). */
        c->clock_failures++;
        c->refused_count++;
        c->err_code = VDOG_ERR_CLOCK_JUMP;
        return VDOG_ERR_CLOCK_JUMP;
    }
    if (now < c->floor_boot_us) {
        c->monotonic_clamps++; /* regressed sample: clamp only (T-C2)       */
        c->refused_count++;
        c->err_code = VDOG_ERR_CLOCK_JUMP;
        return VDOG_ERR_CLOCK_JUMP;
    }
    /* Step 2: the B1 "stale anchor" killer — the comparison base is the
     * PROJECTION at this very sample, never the stored anchor text. */
    proj_ms = 0ull;
    proj_unc = 0ull;
    had_anchor = (c->have_anchor != 0u);
    if (had_anchor) {
        rc = clk_project(c, now, &proj_ms, &proj_unc);
        if (rc != VDOG_OK) {
            c->refused_count++;
            c->err_code = rc; /* projected epoch outside the calendar walls
                               * (T-H5 half at this face): zero mutation    */
            return rc;
        }
    }

    /* Step 3: the NO-OP rule (H4-2). Receiving the SAME 24 characters
     * five seconds later is NOT this case: proj_ms has moved, so it is a
     * jump. Zero mutation, counters included. */
    if (had_anchor && (uint32_t)src == (uint32_t)c->src &&
        new_ms == proj_ms && unc_ms >= proj_unc) {
        *out_applied = 0;
        *out_changed = 0;
        *out_jump = 0;
        return VDOG_OK;
    }

    /* Step 4: jump bookkeeping on the signed distance from the
     * projection. */
    if (had_anchor) {
        delta_ms = (int64_t)new_ms - (int64_t)proj_ms;
        adelta = (delta_ms < 0) ? (uint64_t)(-delta_ms)
                                : (uint64_t)delta_ms;
        *out_jump = (delta_ms < 0) ? 1 : 0;
        if (adelta > 0ull && adelta <= proj_unc) {
            *out_applied = 1; /* in-band (H4-3): record moved inside the
                               * band the clock already admitted             */
            *out_changed = 0;
        } else {
            *out_applied = 1; /* out-of-band: the §6 close trigger          */
            *out_changed = 1;
        }
    } else {
        /* Establishing is not jumping (T-D1). */
        *out_jump = 0;
        *out_applied = 1;
        *out_changed = 1;
        adelta = 0ull;
        proj_unc = 0ull;
    }

    /* Step 5: STORE, single-writer, all-or-nothing. D-7: accept can
     * never NARROW honest uncertainty — the prior band plus the jump
     * distance is the floor, the CLAIMED unc_ms is the other (H4-4's
     * prev_anchor_unc inclusion): anchor_unc_ms is
     * min(max(unc_ms, |delta_ms| + proj_unc), max_unc_ms). */
    band = had_anchor ? (adelta + proj_unc) : 0ull;
    if (band < unc_ms) {
        band = unc_ms; /* the record's own claim is a floor too (T-D8)    */
    }
    if (band > c->max_unc_ms) {
        band = c->max_unc_ms;
    }
    c->anchor_boot_us = now;
    c->floor_boot_us = now;
    c->have_floor = 1u;
    c->anchor_utc_ms = new_ms;
    c->anchor_unc_ms = band;
    c->src = src;
    c->last_accepted_ms = new_ms;
    c->have_anchor = 1u;
    c->accepted_count++; /* applied == 1 bumps accepted_count (V2-B4)       */
    c->err_code = 0;
    return VDOG_OK;
}

/* ---- §4.5 cutover_ask(): the writer's only question (Q11) --------------- */

int vdog_clock_cutover_ask(const vdog_clock_t *c,
                           const vdog_seg_clock_t *active,
                           uint64_t active_start_boot_us,
                           vdog_sd_now_us_fn now_us, void *ctx,
                           uint32_t *out_reason)
{
    uint64_t now;
    uint64_t proj_ms;
    uint64_t proj_unc;
    uint64_t active_proj;
    uint64_t dist;
    uint64_t sum_bands;
    uint64_t parse_ms;
    uint64_t amag;
    int64_t d_us;
    int rc;

    if (c == NULL || active == NULL || now_us == NULL ||
        out_reason == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Step 1: a refused ask asks nothing — NO counter moves (T-H6). */
    rc = now_us(ctx, &now);
    if (rc != VDOG_OK) {
        return VDOG_ERR_CLOCK_JUMP; /* reason unwritten (T-H5)              */
    }

    /* Step 4 order is fixed: SRC first. */
    if ((uint32_t)active->source != (uint32_t)c->src) {
        *out_reason = VDOG_CLOCK_CUTOVER_SRC;
        return VDOG_OK;
    }

    /* Step 2: the clock's own band at now. An UNKNOWN clock owns no
     * band: the only honest verdict is NONE against an equally silent
     * active (any anchored active already answered SRC). */
    if (c->have_anchor == 0u) {
        *out_reason = VDOG_CLOCK_CUTOVER_NONE;
        return VDOG_OK;
    }
    rc = clk_project(c, now, &proj_ms, &proj_unc);
    if (rc != VDOG_OK) {
        return rc;
    }

    /* Step 3: project the ACTIVE snapshot with the SAME signed math; the
     * ruler stays active->uncertainty_ms exactly as Q11 ruled, and
     * active_start_boot_us is its OWN argument (may predate the anchor —
     * the delta SIGNED-shifts, T-H4). Past the SRC gate with an anchored
     * clock the source is PHONE/SNTP, so a text-less claim is not the
     * grammar's own record: it answers nothing (nullity pairing). */
    if (active->has_utc == 0u) {
        return VDOG_ERR_CLOCK_FMT;
    }
    rc = vdog_clock_parse_utc(active->start_utc, &parse_ms);
    if (rc != VDOG_OK) {
        return rc;
    }
    /* [R2-F9] The active projection takes the SAME unsigned-first,
     * INT64_MAX-saturating rule as clk_project: a wrapped boot pair
     * (now far below active_start_boot_us) must never masquerade as a
     * forward elapsed and land a legal verdict inside the walls. */
    if (clk_delta_us(now, active_start_boot_us, &amag)) {
        d_us = (int64_t)amag;
    } else {
        d_us = -(int64_t)amag;
    }
    {
        int64_t ap = (int64_t)parse_ms + clk_floor_div(d_us, 1000);
        if (ap < (int64_t)VDOG_CLOCK_EPOCH_MS_MIN ||
            ap > (int64_t)VDOG_CLOCK_EPOCH_MS_MAX) {
            return VDOG_ERR_CLOCK_FMT; /* outside the calendar walls       */
        }
        active_proj = (uint64_t)ap;
    }

    /* Step 4 continued: JUMP when the two admitted bands no longer
     * overlap — a real correction (strictly greater; touching bands
     * still overlap, T-H3's boundary). The band sum SATURATES: an
     * active snapshot is caller-supplied and may claim UINT64_MAX;
     * saturation only ever makes the JUMP test harder, never fabricates
     * one (H4-4 discipline). */
    dist = (proj_ms >= active_proj) ? (proj_ms - active_proj)
                                    : (active_proj - proj_ms);
    sum_bands = (active->uncertainty_ms >
                 (0xFFFFFFFFFFFFFFFFull - proj_unc))
                    ? 0xFFFFFFFFFFFFFFFFull
                    : (active->uncertainty_ms + proj_unc);
    if (dist > sum_bands) {
        *out_reason = VDOG_CLOCK_CUTOVER_JUMP;
        return VDOG_OK;
    }
    /* UNC: the band grew past what the segment was begun under. */
    if (proj_unc > active->uncertainty_ms) {
        *out_reason = VDOG_CLOCK_CUTOVER_UNC;
        return VDOG_OK;
    }
    *out_reason = VDOG_CLOCK_CUTOVER_NONE;
    return VDOG_OK;
}

/* ---- last refusal -------------------------------------------------------- */

int vdog_clock_error(const vdog_clock_t *c, int *code_out)
{
    if (c == NULL || code_out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    *code_out = c->err_code;
    return VDOG_OK;
}
