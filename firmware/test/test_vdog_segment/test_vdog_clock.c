/*
 * Stage 1.9 WP-1 clock battery (docs/plans/1.9-assignment.md §10
 * families A..I). ONE registered case per row, host-only: the whole
 * body sits under #ifndef ESP_PLATFORM (§3.2 M2), so every embedded
 * object of this file is an empty TU and the 13-suite embedded
 * qualification compiles exactly what it already compiled.
 *
 * Every figure below is a HAND-COMPUTED literal from §4.3's arithmetic
 * (d_us SIGNED, aus = |d_us|, q = aus / 1e9, r = aus % 1e9,
 * inc = q * drift_ppm + ceil(r * drift_ppm / 1e9)), never read back
 * out of the code under test.
 */
#ifndef ESP_PLATFORM

#include <string.h>

#include "fake_fs.h"
#include "unity.h"
#include "vdog_catalog.h"
#include "vdog_clock.h"
#include "vdog_pub_fixture.h"
#include "vdog_segment.h"

/* ---- hand-computed calendar literals (§4.2) --------------------------- */

#define CLK_T0 "2026-12-22T10:30:00.000Z" /* 1 797 935 400 000 ms        */
#define CLK_T0_MS 1797935400000ull
#define CLK_T1 "2026-12-22T10:30:01.000Z" /* T0 + 1 000 ms               */
#define CLK_T1_MS 1797935401000ull
#define CLK_T5 "2026-12-22T10:30:05.000Z" /* T0 + 5 000 ms               */
#define CLK_T5_MS 1797935405000ull
#define CLK_FAR "2026-12-22T10:31:01.000Z" /* T0 + 61 000 ms (T-H3)      */
#define CLK_FAR_MS 1797935461000ull
#define CLK_FAR_A "2026-12-22T10:31:03.000Z" /* FAR + 2 000 ms           */
#define CLK_FAR_A_MS 1797935463000ull
#define CLK_FAR_B "2026-12-22T10:31:03.001Z" /* FAR + 2 001 ms           */
#define CLK_BACK "2026-12-22T10:29:56.000Z" /* T0 - 4 000 ms (T-H4)      */
#define CLK_PRE_A "2026-12-22T10:30:05.002Z" /* T0 + 5 002 ms (T-H4 leg) */
#define CLK_PRE_B "2026-12-22T10:30:05.003Z" /* T0 + 5 003 ms (T-H4 leg) */
#define CLK_EARLY "2026-12-22T10:29:50.000Z" /* T0 - 10 000 ms           */
#define CLK_LEAP "2024-02-29T23:59:59.900Z" /* 1 709 251 199 900 ms      */
#define CLK_LEAP_MS 1709251199900ull
#define CLK_LEAP_NEXT "2024-03-01T00:00:00.000Z" /* exactly + 100 ms     */
#define CLK_LEAP_NEXT_MS 1709251200000ull
#define CLK_YEND "2026-12-31T23:59:59.999Z" /* 1 798 761 599 999 ms      */
#define CLK_YEND_MS 1798761599999ull
#define CLK_YSTART "2027-01-01T00:00:00.000Z" /* exactly + 1 ms          */
#define CLK_YSTART_MS 1798761600000ull
#define CLK_WALL_MAX "9999-12-31T23:59:59.999Z" /* 253 402 300 799 999   */
#define CLK_WALL_MS 253402300799999ull /* the calendar's upper wall      */
#define CLK_WALL_NEXT "10000-01-01T00:00:00.000Z" /* 253 402 300 800 000 */
#define CLK_EPOCH0 "1970-01-01T00:00:00.000Z" /* 0 ms                    */

#define CLK_UNC_SMALL 60000ull /* a roomy max_unc_ms for the physics rows */

/* The sentinel that proves a refusal writes nothing. */
#define CLK_SENT 0xEEu

/* ---- the injected monotonic floor (the shipped face, vdog_sd.h:382) --- */

static uint64_t s_now_us;   /* what the thunk answers                     */
static int s_now_refuse;    /* nonzero -> the int return carries a refusal */
static int s_now_calls;     /* every thunk call, mapping or not           */

static int clk_now(void *ctx, uint64_t *out_us)
{
    (void)ctx;
    s_now_calls++;
    if (s_now_refuse != 0) {
        return VDOG_ERR_DRIVER;
    }
    *out_us = s_now_us;
    return VDOG_OK;
}

static void clk_floor_at(uint64_t us)
{
    s_now_us = us;
    s_now_refuse = 0;
    s_now_calls = 0;
}

static void clk_zero(void *p, size_t n)
{
    memset(p, 0, n);
}

/* Whole-instance byte identity: the counter law and the non-mutation
 * faces (T-B4, T-C2, T-D5, T-D7, T-G2, T-H6) all judge BYTES.        */
static void clk_same(const vdog_clock_t *was, const vdog_clock_t *nowv,
                     const char *msg)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(was, nowv, sizeof(*was)), msg);
}

/* The validate-LEGAL ABSENT PAIR, built here and compared byte-for-byte
 * so the clock cannot pass by shipping extra bytes (§4.3).            */
static void clk_absent_pair(vdog_seg_clock_t *want)
{
    clk_zero(want, sizeof(*want));
    want->source = VDOG_SEG_CLOCK_UNKNOWN;
}

static void clk_is_absent(const vdog_seg_clock_t *got, const char *msg)
{
    vdog_seg_clock_t want;
    clk_absent_pair(&want);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(got, &want, sizeof(want)), msg);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_segment_validate_clock(got),
                                  "the absent pair is validate-LEGAL");
}

/* A clock anchored at (boot, utc, unc) through the ONLY door UTC can
 * enter; returns nothing, every face is asserted by the rows.          */
static void clk_anchor_at(vdog_clock_t *c, const char *utc, uint64_t unc,
                          vdog_seg_clock_src_t src, uint64_t at_boot_us)
{
    int applied = -1;
    int changed = -1;
    int jump = -1;

    clk_floor_at(at_boot_us);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_clock_accept(c, utc, unc, src, clk_now, NULL,
                                            &applied, &changed, &jump));
    TEST_ASSERT_EQUAL_INT(1, applied);
    TEST_ASSERT_EQUAL_INT(1, changed);
    TEST_ASSERT_EQUAL_INT(0, jump);
}

/* ---- A: module shape -------------------------------------------------- */

/* T-A1 (D) init on a fresh instance: zeroes everything but the stamp and
 * the caller's own policy numbers. */
void test_clk_a1_init_zeroes_the_instance_except_its_stamp(void)
{
    vdog_clock_t c;

    memset(&c, 0xA5, sizeof(c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 0u, CLK_UNC_SMALL));
    TEST_ASSERT_EQUAL_UINT(1u, c.inited);
    TEST_ASSERT_NOT_EQUAL(0u, c.magic);
    TEST_ASSERT_EQUAL_UINT(VDOG_CLOCK_DRIFT_PPM_DEFAULT, c.drift_ppm);
    TEST_ASSERT_EQUAL_UINT64(CLK_UNC_SMALL, c.max_unc_ms);
    TEST_ASSERT_EQUAL_UINT(0u, c.have_floor);
    TEST_ASSERT_EQUAL_UINT(0u, c.have_anchor);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.floor_boot_us);
    TEST_ASSERT_EQUAL_UINT((uint32_t)VDOG_SEG_CLOCK_UNKNOWN, (uint32_t)c.src);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.anchor_boot_us);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.anchor_utc_ms);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.anchor_unc_ms);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.last_accepted_ms);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.accepted_count);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.refused_count);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.monotonic_clamps);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.clock_failures);
    TEST_ASSERT_EQUAL_INT(0, c.err_code);
}

/* T-A2 (C) init twice on the same instance is legal and the SECOND
 * init's defaults stand: no singleton, no hidden state (D-1). */
void test_clk_a2_init_twice_leaves_the_second_inits_policy(void)
{
    vdog_clock_t c;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 100u, 1000ull));
    clk_anchor_at(&c, CLK_T0, 500ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    TEST_ASSERT_EQUAL_UINT64(1ull, c.accepted_count);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 200u, 2000ull));
    TEST_ASSERT_EQUAL_UINT(200u, c.drift_ppm);
    TEST_ASSERT_EQUAL_UINT64(2000ull, c.max_unc_ms);
    TEST_ASSERT_EQUAL_UINT(0u, c.have_anchor);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.anchor_boot_us);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.accepted_count);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.refused_count);
}

/* T-A3 (C) the frozen size budget plus every field reachable through the
 * public struct. */
void test_clk_a3_the_instance_fits_the_frozen_budget(void)
{
    vdog_clock_t c;

    TEST_ASSERT_TRUE_MESSAGE(sizeof(vdog_clock_t) <= 256u,
                             "vdog_clock_t fits the 256-byte budget");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, 4096ull));
    c.drift_ppm = 51u;
    c.have_floor = 1u;
    c.floor_boot_us = 7ull;
    c.src = VDOG_SEG_CLOCK_SNTP;
    c.last_accepted_ms = 9ull;
    TEST_ASSERT_EQUAL_UINT(51u, c.drift_ppm);
    TEST_ASSERT_EQUAL_UINT64(7ull, c.floor_boot_us);
    TEST_ASSERT_EQUAL_UINT((uint32_t)VDOG_SEG_CLOCK_SNTP, (uint32_t)c.src);
    TEST_ASSERT_EQUAL_UINT64(9ull, c.last_accepted_ms);
}

/* T-A4 (D) two instances never alias: A's whole life is invisible to B. */
void test_clk_a4_two_instances_never_alias(void)
{
    vdog_clock_t a;
    vdog_clock_t b;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&a, 50u, CLK_UNC_SMALL));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&b, 75u, 1234ull));
    clk_anchor_at(&a, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    TEST_ASSERT_EQUAL_UINT(1u, a.have_anchor);
    TEST_ASSERT_EQUAL_UINT(0u, b.have_anchor);
    TEST_ASSERT_EQUAL_UINT64(0ull, b.accepted_count);
    TEST_ASSERT_EQUAL_UINT(75u, b.drift_ppm);
    TEST_ASSERT_EQUAL_UINT64(1234ull, b.max_unc_ms);
    TEST_ASSERT_EQUAL_UINT64(0ull, b.floor_boot_us);
}

/* ---- B: init domain refusals (H1/H4) ---------------------------------- */

/* T-B1 (D) NULL on every face is INVALID_ARG and writes NOTHING: the
 * sentinel-filled witness buffer proves it. */
void test_clk_b1_null_arguments_refuse_and_write_nothing(void)
{
    vdog_clock_t c;
    vdog_clock_t was;
    vdog_seg_clock_t out;
    uint64_t utc = 0xDEADBEEFull;
    uint64_t unc = 0xDEADBEEFull;
    uint8_t known = 0xEEu;
    uint32_t reason = 0xEEEEu;
    int code = 0xEE;
    int ap = 0xEE;
    int ch = 0xEE;
    int jm = 0xEE;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    memcpy(&was, &c, sizeof(was)); /* [R2-F12] byte image: struct         */
                                   /* assignment leaves padding           */
                                   /* unspecified, memcmp must see BYTES  */
    clk_floor_at(5000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_clock_init(NULL, 50u,
                                                                 1000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_advance_floor(NULL, 1ull));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_accept(NULL, CLK_T0, 1000ull,
                                            VDOG_SEG_CLOCK_PHONE, clk_now,
                                            NULL, &ap, &ch, &jm));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_accept(&c, NULL, 1000ull,
                                            VDOG_SEG_CLOCK_PHONE, clk_now,
                                            NULL, &ap, &ch, &jm));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_accept(&c, CLK_T0, 1000ull,
                                            VDOG_SEG_CLOCK_PHONE, NULL, NULL,
                                            &ap, &ch, &jm));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_accept(&c, CLK_T0, 1000ull,
                                            VDOG_SEG_CLOCK_PHONE, clk_now,
                                            NULL, NULL, &ch, &jm));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_accept(&c, CLK_T0, 1000ull,
                                            VDOG_SEG_CLOCK_PHONE, clk_now,
                                            NULL, &ap, NULL, &jm));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_accept(&c, CLK_T0, 1000ull,
                                            VDOG_SEG_CLOCK_PHONE, clk_now,
                                            NULL, &ap, &ch, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_snapshot_at(NULL, 1ull, &out));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_snapshot_at(&c, 1ull, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_map_hook(&c, 1ull, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_map(NULL, 1ull, &utc, &unc, &known));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_map(&c, 1ull, NULL, &unc, &known));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_map(&c, 1ull, &utc, NULL, &known));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_map(&c, 1ull, &utc, &unc, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_cutover_ask(NULL, &out, 1ull, clk_now,
                                                 NULL, &reason));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_cutover_ask(&c, NULL, 1ull, clk_now,
                                                 NULL, &reason));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_cutover_ask(&c, &out, 1ull, NULL, NULL,
                                                 &reason));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_cutover_ask(&c, &out, 1ull, clk_now,
                                                 NULL, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_render_utc(1000ull, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_parse_utc(NULL, &utc));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_parse_utc(CLK_T0, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_clock_error(NULL, &code));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_clock_error(&c, NULL));

    /* No face above may touch the instance or its own out-arguments.
     * R1: the witness self-compare proved nothing about the INSTANCE
     * every non-NULL call below received - this is the whole-instance
     * byte compare the row asks for.                                    */
    clk_same(&was, &c, "the instance itself moved no byte");
    TEST_ASSERT_EQUAL_UINT64(0xDEADBEEFull, utc);
    TEST_ASSERT_EQUAL_UINT64(0xDEADBEEFull, unc);
    TEST_ASSERT_EQUAL_UINT(0xEEu, known);
    TEST_ASSERT_EQUAL_UINT(0xEEEEu, reason);
    TEST_ASSERT_EQUAL_INT(0xEE, code);
    TEST_ASSERT_EQUAL_INT(0xEE, ap);
    TEST_ASSERT_EQUAL_INT(0xEE, ch);
    TEST_ASSERT_EQUAL_INT(0xEE, jm);
}

/* T-B2 (D) domain violations are ARGUMENT violations: drift_ppm over the
 * cap, max_unc_ms zero or above UINT53 -> INVALID_ARG, instance unmoved.
 * V2-H1: max_unc_ms is uint64_t, so the upper guard is live code. */
void test_clk_b2_init_domain_refusals_leave_the_instance_unmoved(void)
{
    vdog_clock_t c;
    vdog_clock_t was;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    memcpy(&was, &c, sizeof(was)); /* [R2-F12] byte image */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_init(&c, VDOG_CLOCK_DRIFT_PPM_MAX + 1u,
                                          CLK_UNC_SMALL));
    clk_same(&was, &c, "a refused init moves no byte (drift cap)");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_clock_init(&c, 50u, 0ull));
    clk_same(&was, &c, "a refused init moves no byte (zero max_unc)");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_init(&c, 50u, VDOG_SEG_UINT53_MAX + 1ull));
    clk_same(&was, &c, "a refused init moves no byte (max_unc cap)");
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_clock_init(&c, VDOG_CLOCK_DRIFT_PPM_MAX,
                                          VDOG_SEG_UINT53_MAX));
    TEST_ASSERT_EQUAL_UINT(VDOG_CLOCK_DRIFT_PPM_MAX, c.drift_ppm);
}

/* T-B3 (D) drift_ppm == 0 selects the 50 ppm default (Q1 ruling), and a
 * stated ppm is honoured exactly. */
void test_clk_b3_zero_drift_selects_the_fifty_ppm_default(void)
{
    vdog_clock_t c;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 0u, CLK_UNC_SMALL));
    TEST_ASSERT_EQUAL_UINT(50u, c.drift_ppm);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 1u, CLK_UNC_SMALL));
    TEST_ASSERT_EQUAL_UINT(1u, c.drift_ppm);
}

/* T-B4 (D) every INVALID_ARG refusal path leaves ALL counters unmoved
 * (H4-5): whole-instance compare, not a field tour. */
void test_clk_b4_argument_refusals_move_no_counters(void)
{
    vdog_clock_t c;
    vdog_clock_t was;
    int ap;
    int ch;
    int jm;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_floor_at(5000000ull);
    memcpy(&was, &c, sizeof(was)); /* [R2-F12] byte image */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_accept(&c, CLK_T0, 1000ull,
                                            VDOG_SEG_CLOCK_UNKNOWN, clk_now,
                                            NULL, &ap, &ch, &jm));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_accept(&c, CLK_T0, 1000ull,
                                            (vdog_seg_clock_src_t)9, clk_now,
                                            NULL, &ap, &ch, &jm));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_accept(&c, CLK_T0,
                                            VDOG_SEG_UINT53_MAX + 1ull,
                                            VDOG_SEG_CLOCK_PHONE, clk_now,
                                            NULL, &ap, &ch, &jm));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_clock_init(&c, 2000001u,
                                                                1000ull));
    clk_same(&was, &c, "no argument refusal moves a single byte");
    TEST_ASSERT_EQUAL_UINT64(0ull, c.accepted_count);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.refused_count);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.monotonic_clamps);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.clock_failures);
    TEST_ASSERT_EQUAL_UINT(0u, c.have_anchor);
}

/* ---- C: the monotonic floor (D-2/D-3, V2-B4) -------------------------- */

/* T-C1 (D) a forward sample advances the floor and moves no counter. */
void test_clk_c1_a_forward_sample_advances_the_floor(void)
{
    vdog_clock_t c;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_advance_floor(&c, 1000ull));
    TEST_ASSERT_EQUAL_UINT64(1000ull, c.floor_boot_us);
    TEST_ASSERT_EQUAL_UINT(1u, c.have_floor);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_advance_floor(&c, 1000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_advance_floor(&c, 4000ull));
    TEST_ASSERT_EQUAL_UINT64(4000ull, c.floor_boot_us);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.monotonic_clamps);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.clock_failures);
}

/* T-C2 (D) a regressed sample is a CLAMP, never a refusal: exactly one
 * counter moves, the floor stays, and the answer is -159. */
void test_clk_c2_a_regressed_sample_clamps_and_moves_one_counter(void)
{
    vdog_clock_t c;
    vdog_clock_t was;
    uint64_t clamps;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_advance_floor(&c, 9000ull));
    memcpy(&was, &c, sizeof(was)); /* [R2-F12] byte image */
    clamps = c.monotonic_clamps;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_JUMP,
                          vdog_clock_advance_floor(&c, 8999ull));
    TEST_ASSERT_EQUAL_UINT64(clamps + 1ull, c.monotonic_clamps);
    c.monotonic_clamps = was.monotonic_clamps; /* the ONLY legal delta     */
    clk_same(&was, &c, "a clamp moves monotonic_clamps and nothing else");
    TEST_ASSERT_EQUAL_UINT64(9000ull, c.floor_boot_us);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.clock_failures);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.refused_count);
}

/* T-C3 (D) a REFUSED now_us is a failure, not a clamp: clock_failures++
 * and monotonic_clamps stays 0 (V2-B4). */
void test_clk_c3_a_refused_read_is_a_failure_never_a_clamp(void)
{
    vdog_clock_t c;
    int ap = -1;
    int ch = -1;
    int jm = -1;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_advance_floor(&c, 1000ull));
    clk_floor_at(2000ull);
    s_now_refuse = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_JUMP,
                          vdog_clock_accept(&c, CLK_T0, 1000ull,
                                            VDOG_SEG_CLOCK_PHONE, clk_now,
                                            NULL, &ap, &ch, &jm));
    TEST_ASSERT_EQUAL_UINT64(1ull, c.clock_failures);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.monotonic_clamps);
    TEST_ASSERT_EQUAL_UINT64(1000ull, c.floor_boot_us);
    TEST_ASSERT_EQUAL_UINT(0u, c.have_anchor);
    TEST_ASSERT_EQUAL_INT(-1, ap); /* H4-5: no out is written on refusal   */
    TEST_ASSERT_EQUAL_INT(-1, ch);
    TEST_ASSERT_EQUAL_INT(-1, jm);
    s_now_refuse = 0;
}

/* T-C4 (C) a thousand counted clamps are a FACT, never a lockout: the
 * clock still anchors on the next honest accept. */
void test_clk_c4_a_thousand_clamps_never_lock_the_clock_out(void)
{
    vdog_clock_t c;
    unsigned i;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_advance_floor(&c, 5000000ull));
    for (i = 0u; i < 1000u; ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_JUMP,
                              vdog_clock_advance_floor(&c, 4999999ull));
    }
    TEST_ASSERT_EQUAL_UINT64(1000ull, c.monotonic_clamps);
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    TEST_ASSERT_EQUAL_UINT(1u, c.have_anchor);
    TEST_ASSERT_EQUAL_UINT64(1ull, c.accepted_count);
    TEST_ASSERT_EQUAL_UINT64(1000ull, c.monotonic_clamps);
}

/* ---- D: accept(), the anchor, saturation and source authority --------- */

/* T-D1 (D) the first honest accept anchors every field exactly. */
void test_clk_d1_the_first_accept_anchors_exactly(void)
{
    vdog_clock_t c;
    int ap = 0;
    int ch = 0;
    int jm = 9;
    uint64_t parsed = 0ull;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_floor_at(5000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_T0, 1000ull,
                                                     VDOG_SEG_CLOCK_PHONE,
                                                     clk_now, NULL, &ap, &ch,
                                                     &jm));
    TEST_ASSERT_EQUAL_INT(1, ap);
    TEST_ASSERT_EQUAL_INT(1, ch);  /* establishing is a change (H4-3)      */
    TEST_ASSERT_EQUAL_INT(0, jm);  /* establishing is not jumping (T-D1)   */
    TEST_ASSERT_EQUAL_UINT(1u, c.have_anchor);
    TEST_ASSERT_EQUAL_UINT(1u, c.have_floor);
    TEST_ASSERT_EQUAL_UINT64(5000000ull, c.anchor_boot_us);
    TEST_ASSERT_EQUAL_UINT64(5000000ull, c.floor_boot_us);
    TEST_ASSERT_EQUAL_UINT((uint32_t)VDOG_SEG_CLOCK_PHONE, (uint32_t)c.src);
    TEST_ASSERT_EQUAL_UINT64(1000ull, c.anchor_unc_ms);
    TEST_ASSERT_EQUAL_UINT64(1ull, c.accepted_count);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.refused_count);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_parse_utc(CLK_T0, &parsed));
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS, parsed);
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS, c.anchor_utc_ms);
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS, c.last_accepted_ms);
    TEST_ASSERT_EQUAL_UINT(1u, c.inited);
}

/* T-D2 (D) accept twice with different text: LAST wins, and the ledger
 * moves exactly once per accepted accept. */
void test_clk_d2_the_last_accept_wins(void)
{
    vdog_clock_t c;
    int ap;
    int ch;
    int jm;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    clk_floor_at(6000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_T5, 1000ull,
                                                     VDOG_SEG_CLOCK_SNTP,
                                                     clk_now, NULL, &ap, &ch,
                                                     &jm));
    TEST_ASSERT_EQUAL_UINT64(2ull, c.accepted_count);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.refused_count);
    TEST_ASSERT_EQUAL_UINT64(CLK_T5_MS, c.anchor_utc_ms);
    TEST_ASSERT_EQUAL_UINT64(6000000ull, c.anchor_boot_us);
    TEST_ASSERT_EQUAL_UINT((uint32_t)VDOG_SEG_CLOCK_SNTP, (uint32_t)c.src);
    TEST_ASSERT_EQUAL_INT(1, ch); /* 5 s of drift moved proj_ms: a jump    */
    TEST_ASSERT_EQUAL_INT(0, jm); /* forward, so not backward              */
}


/* The fields an accept refusal may NEVER move. accept()'s own ledger
 * face (refused_count + err_code) is asserted separately per class.   */
static void clk_anchor_same(const vdog_clock_t *was, const vdog_clock_t *n,
                            const char *why)
{
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)was->have_anchor,
                                   (unsigned)n->have_anchor,
                                   why); /* the anchor exists              */
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(was->anchor_utc_ms, n->anchor_utc_ms,
                                     why); /* the instant                  */
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(was->anchor_boot_us, n->anchor_boot_us,
                                     why); /* the boot base                */
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(was->anchor_unc_ms, n->anchor_unc_ms,
                                     why); /* the band                     */
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)was->src, (unsigned)n->src, why);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(was->accepted_count, n->accepted_count,
                                     why);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(was->monotonic_clamps,
                                     n->monotonic_clamps, why);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(was->clock_failures, n->clock_failures,
                                     why);
    TEST_ASSERT_EQUAL_UINT_MESSAGE((unsigned)was->have_floor,
                                   (unsigned)n->have_floor, why);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(was->floor_boot_us, n->floor_boot_us,
                                     why);
}

/* T-D3 (D) twelve non-canonical shapes each refuse -158 and move NOTHING
 * but the refusal ledger itself (§4.4 step 0, T-D3's nine named faces
 * plus three calendar lies). */
void test_clk_d3_non_canonical_text_refuses_minus_158(void)
{
    static const char *const bad[] = {
        "2026-12-2aT10:30:00.000Z",      /* a non-digit in the year       */
        "2026/12/22T10:30:00.000Z",      /* punctuation is not '-'        */
        "2026-12-22T10:30:00.00Z",       /* 23 characters                 */
        "2026-12-22T10:30:00.0000Z",     /* 25 characters                 */
        "2026-12-22T10:30:00.000z",      /* a lowercase z is not canon    */
        "2026-12-22T10:30:00.000+00:01", /* a local offset                */
        "2026-12-22T10:30:00,000Z",      /* a comma decimal point         */
        "2026-12-22T10:30:00.000Z ",     /* a trailing space              */
        "2026-12-22T23:59:60.000Z",      /* a leap second is not a sec    */
        "2023-02-29T12:00:00.000Z",      /* 2023 has no 29 February       */
        "2026-13-01T00:00:00.000Z",      /* month 13                      */
        "2026-12-22T24:00:00.000Z"       /* hour 24                       */
    };
    vdog_clock_t c;
    vdog_clock_t was;
    unsigned i;
    int ap;
    int ch;
    int jm;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_floor_at(5000000ull);
    for (i = 0u; i < (sizeof(bad) / sizeof(bad[0])); ++i) {
        uint64_t refused_before = c.refused_count;

        ap = -1;
        ch = -1;
        jm = -1;
        memcpy(&was, &c, sizeof(was)); /* [R2-F12] byte image */
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_CLOCK_FMT,
                                      vdog_clock_accept(&c, bad[i], 1000ull,
                                                        VDOG_SEG_CLOCK_PHONE,
                                                        clk_now, NULL, &ap,
                                                        &ch, &jm),
                                      bad[i]);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_CLOCK_FMT, c.err_code,
                                      "the ledger names the refusal class");
        TEST_ASSERT_EQUAL_UINT64(refused_before + 1ull, c.refused_count);
        TEST_ASSERT_EQUAL_INT(-1, ap); /* the OUTS are untouched too      */
        TEST_ASSERT_EQUAL_INT(-1, ch);
        TEST_ASSERT_EQUAL_INT(-1, jm);
        clk_anchor_same(&was, &c, "a refused accept mutates nothing");
    }
    TEST_ASSERT_EQUAL_UINT(0u, c.have_anchor); /* nothing was ever stored */
    TEST_ASSERT_EQUAL_UINT64(0ull, c.accepted_count);
}

/* T-D4 (D) the argument gate is a PRE-READ gate: it fires before the
 * monotonic thunk is ever asked, so a refused argument also spends zero
 * clock samples. */
void test_clk_d4_the_argument_gate_fires_before_any_sample(void)
{
    vdog_clock_t c;
    vdog_clock_t was;
    int ap;
    int ch;
    int jm;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_floor_at(5000000ull);
    memcpy(&was, &c, sizeof(was)); /* [R2-F12] byte image */
    ap = -1;
    ch = -1;
    jm = -1;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_accept(&c, CLK_T0,
                                            VDOG_SEG_UINT53_MAX + 1ull,
                                            VDOG_SEG_CLOCK_PHONE, clk_now,
                                            NULL, &ap, &ch, &jm));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_accept(&c, CLK_T0, 1000ull,
                                            VDOG_SEG_CLOCK_UNKNOWN, clk_now,
                                            NULL, &ap, &ch, &jm));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_accept(&c, CLK_T0, 1000ull,
                                            (vdog_seg_clock_src_t)44u,
                                            clk_now, NULL, &ap, &ch, &jm));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, s_now_calls,
                                  "an argument refusal asks no clock");
    clk_same(&was, &c, "and moves no byte of the instance");
}

/* T-D5 (D) the init admission boundary: BOTH endpoints are legal, the
 * step outside each refuses, and a NULL instance refuses. */
void test_clk_d5_init_admits_exactly_its_closed_bounds(void)
{
    vdog_clock_t c;

    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_clock_init(NULL, 50u,
                                                                1000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 1u, 1ull));
    TEST_ASSERT_EQUAL_UINT(1u, c.drift_ppm);
    TEST_ASSERT_EQUAL_UINT64(1ull, c.max_unc_ms);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_clock_init(&c, VDOG_CLOCK_DRIFT_PPM_MAX,
                                          VDOG_SEG_UINT53_MAX));
    TEST_ASSERT_EQUAL_UINT(VDOG_CLOCK_DRIFT_PPM_MAX, c.drift_ppm);
    TEST_ASSERT_EQUAL_UINT64(VDOG_SEG_UINT53_MAX, c.max_unc_ms);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_init(&c, VDOG_CLOCK_DRIFT_PPM_MAX + 1u,
                                          VDOG_SEG_UINT53_MAX));
    TEST_ASSERT_EQUAL_UINT(VDOG_CLOCK_DRIFT_PPM_MAX, c.drift_ppm);
}

/* T-D6 (D) drift physics at the worst admitted ppm is exactly linear:
 * one hour of boot at 1 000 000 ppm grows the band by 3 600 000 ms and
 * moves the mapping by 3 600 000 ms — integer arithmetic only. */
void test_clk_d6_the_worst_admitted_drift_is_linear(void)
{
    vdog_clock_t c;
    uint64_t utc = 9ull;
    uint64_t unc = 9ull;
    uint8_t known = 9u;

    /* the cap must clear the linear proof: 3 600 000 ms of honest
     * growth at the worst admitted ppm over one hour.                    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c,
                                                   VDOG_CLOCK_DRIFT_PPM_MAX,
                                                   4000000ull));
    clk_anchor_at(&c, CLK_T0, 0ull, VDOG_SEG_CLOCK_PHONE, 0ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 3600000000ull, &utc,
                                                  &unc, &known));
    TEST_ASSERT_EQUAL_UINT(1u, known);
    /* q = 3 600 000 000 / 1e9 = 3, r = 6e8:
     * inc = 3 * 1e6 + ceil(6e8 * 1e6 / 1e9) = 3 600 000 ms.              */
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS + 3600000ull, utc);
    TEST_ASSERT_EQUAL_UINT64(3600000ull, unc);
    /* one second at the same drift is 1 000 ms on both faces */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 1000000ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS + 1000ull, utc);
    TEST_ASSERT_EQUAL_UINT64(1000ull, unc);
    /* R1-F9 (D) teeth: an absurd boot-to-boot distance saturates the
     * signed distance and dies at the calendar wall with -158 and
     * ZERO mutation. The naive (int64_t) cast of the unsigned
     * difference reads the magnitude as a one-millisecond drift in
     * the OPPOSITE direction and answers a bogus time: elapsed
     * UINT64_MAX must project saturating, never wrap to -1.          */
    utc = 7777ull;
    unc = 8888ull;
    known = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_FMT,
                          vdog_clock_map(&c, UINT64_MAX, &utc, &unc,
                                         &known));
    TEST_ASSERT_EQUAL_UINT64(7777ull, utc); /* outs untouched [T-F5]  */
    TEST_ASSERT_EQUAL_UINT64(8888ull, unc);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, known,
                                   "anchored is known: the shipped "
                                   "T-F5 keeps known = 1 past a wall "
                                   "refusal");
    /* the mirror: the ANCHOR stamp itself is the absurd one, so the
     * sample reads BACKWARD by ~292 years - same bar both
     * directions (T-I3), never a forward misread.                    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u,
                                                   VDOG_SEG_UINT53_MAX));
    clk_anchor_at(&c, CLK_T0, 0ull, VDOG_SEG_CLOCK_PHONE, UINT64_MAX);
    utc = 7777ull;
    unc = 8888ull;
    known = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_FMT,
                          vdog_clock_map(&c, 0ull, &utc, &unc, &known));
    TEST_ASSERT_EQUAL_UINT64(7777ull, utc);
    TEST_ASSERT_EQUAL_UINT64(8888ull, unc);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, known,
                                   "same T-F5 semantics on the mirror");
    /* (D continued) uncertainty saturates, it never wraps past
     * UINT53: an anchor 1 ms under the cap plus the worst admitted
     * hour of growth lands exactly ON the cap. Disclosed as a
     * behavioural lock: here the saturation and the max_unc clamp
     * answer the same number.                                        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c,
                                                   VDOG_CLOCK_DRIFT_PPM_MAX,
                                                   VDOG_SEG_UINT53_MAX));
    clk_anchor_at(&c, CLK_T0, VDOG_SEG_UINT53_MAX - 1ull,
                  VDOG_SEG_CLOCK_PHONE, 0ull);
    utc = 9ull;
    unc = 9ull;
    known = 9u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 3600000000ull, &utc,
                                                  &unc, &known));
    TEST_ASSERT_EQUAL_UINT64(VDOG_SEG_UINT53_MAX, unc);
}

/* T-D7 (D) a backward accept WIDENS the band and NEVER rewrites the
 * instant it just admitted; the mirror-image forward accept is not a
 * jump. */
void test_clk_d7_a_backward_accept_widens_and_never_rewrites(void)
{
    vdog_clock_t c;
    uint64_t utc = 9ull;
    uint64_t unc = 9ull;
    uint8_t known = 9u;
    int ap;
    int ch;
    int jm;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 0ull, VDOG_SEG_CLOCK_SNTP, 0ull);
    /* the phone now claims T0 - 5 000 ms admitted with only 2 000 ms */
    ap = ch = jm = -1;
    clk_floor_at(10000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_EARLY, 2000ull,
                                                     VDOG_SEG_CLOCK_SNTP,
                                                     clk_now, NULL, &ap, &ch,
                                                     &jm));
    TEST_ASSERT_EQUAL_INT(1, ap);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, ch, "20 000 ms cannot hide in a "
                                  "1 ms band");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, jm, "the correction was BACKWARD");
    /* the floor advanced 10 000 ms while the phone claimed T0 - 10 000,
     * so the projection sits 20 000 ms ahead of the record: the band is
     * adelta + proj_unc = 20 000 + 1, and the 2 000 ms claim is a
     * (dominated) floor too: §4.4 step 5.                                */
    TEST_ASSERT_EQUAL_UINT64(20001ull, c.anchor_unc_ms);
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS - 10000ull, c.anchor_utc_ms);
    TEST_ASSERT_EQUAL_UINT64(2ull, c.accepted_count);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 10000000ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS - 10000ull, utc);
    TEST_ASSERT_EQUAL_UINT64(20001ull, unc);

    /* the forward mirror: same distance, no jump verdict */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 0ull, VDOG_SEG_CLOCK_SNTP, 0ull);
    ap = ch = jm = -1;
    clk_floor_at(10000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_FAR, 2000ull,
                                                     VDOG_SEG_CLOCK_SNTP,
                                                     clk_now, NULL, &ap, &ch,
                                                     &jm));
    TEST_ASSERT_EQUAL_INT(1, ap);
    TEST_ASSERT_EQUAL_INT(1, ch);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, jm, "a forward correction is no jump");
    TEST_ASSERT_EQUAL_UINT64(CLK_FAR_MS, c.anchor_utc_ms);
}

/* T-D8 (D) accept can NEVER narrow honest uncertainty, and the three
 * verdicts (no-op / in-band / changed) are decided against the
 * PROJECTION at this sample, never the stored text (H4-2, H4-3). */
void test_clk_d8_the_band_never_narrows_and_three_verdicts_are_made(void)
{
    vdog_clock_t c;
    int ap;
    int ch;
    int jm;

    /* (a) the SAME twenty-four characters five seconds later: the
     * projection has moved 5 000 ms, so this is NOT the no-op case, and
     * the 1 000 ms claim cannot shrink the band below the distance.     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 3ull, VDOG_SEG_CLOCK_PHONE, 0ull);
    ap = ch = jm = -1;
    clk_floor_at(5000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_T0, 1000ull,
                                                     VDOG_SEG_CLOCK_PHONE,
                                                     clk_now, NULL, &ap, &ch,
                                                     &jm));
    TEST_ASSERT_EQUAL_INT(1, ap);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, ch,
                                  "the same text is a jump once the clock "
                                  "has projected past it");
    /* distance 5 000 + prior band (3 + 1 ms of drift) = 5 004, which
     * beats the claimed 1 000: the WIDENED band is what is stored.      */
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(5004ull, c.anchor_unc_ms,
                                     "accept never narrows honest doubt");

    /* (b) an IN-BAND record: the instant the clock already admits at
     * this sample with a claim at least as wide.                        */
    ap = ch = jm = -1;
    clk_floor_at(5000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_PRE_A, 9000ull,
                                                     VDOG_SEG_CLOCK_PHONE,
                                                     clk_now, NULL, &ap, &ch,
                                                     &jm));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, ap, "in-band is STILL applied");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, ch, "but nothing left the admitted band");
    TEST_ASSERT_EQUAL_INT(0, jm);

    /* (c) the true no-op: identical text at the instant it names, same
     * source, claim at least as wide -> zero counters move.             */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 3ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    ap = ch = jm = -1;
    clk_floor_at(5000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_T0, 6000ull,
                                                     VDOG_SEG_CLOCK_PHONE,
                                                     clk_now, NULL, &ap, &ch,
                                                     &jm));
    TEST_ASSERT_EQUAL_INT(0, ap);
    TEST_ASSERT_EQUAL_INT(0, ch);
    TEST_ASSERT_EQUAL_INT(0, jm);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, c.accepted_count,
                                     "the no-op is not an accept");
}

/* T-D9 (D) every counter belongs to its own face and NONE of them locks
 * the clock out. */
void test_clk_d9_counters_are_attributable(void)
{
    vdog_clock_t c;
    int ap;
    int ch;
    int jm;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    ap = ch = jm = -1;
    clk_floor_at(5000000ull);
    s_now_refuse = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_JUMP,
                          vdog_clock_accept(&c, CLK_T0, 1000ull,
                                            VDOG_SEG_CLOCK_PHONE, clk_now,
                                            NULL, &ap, &ch, &jm));
    s_now_refuse = 0;
    TEST_ASSERT_EQUAL_UINT64(1ull, c.clock_failures);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, c.monotonic_clamps,
                                     "a refusal is never a clamp");
    TEST_ASSERT_EQUAL_UINT64(0ull, c.accepted_count);

    clk_anchor_at(&c, CLK_T0, 0ull, VDOG_SEG_CLOCK_PHONE, 9000000ull);
    ap = ch = jm = -1;
    s_now_us = 8000000ull; /* below the floor the accept just advanced   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_JUMP,
                          vdog_clock_accept(&c, CLK_T5, 1000ull,
                                            VDOG_SEG_CLOCK_PHONE, clk_now,
                                            NULL, &ap, &ch, &jm));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, c.monotonic_clamps,
                                     "the clamp belongs to the regression");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, c.clock_failures,
                                     "the earlier refusal stays where it is");

    ap = ch = jm = -1;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_FMT,
                          vdog_clock_accept(&c, "nope", 1000ull,
                                            VDOG_SEG_CLOCK_PHONE, clk_now,
                                            NULL, &ap, &ch, &jm));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_FMT, c.err_code);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, c.monotonic_clamps,
                                     "a bad string is not a clamp either");

    /* and the clock still accepts afterwards: counters are facts, never
     * lockouts (T-C4's rule at the accept face).                        */
    ap = ch = jm = -1;
    clk_floor_at(12000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_T5, 1000ull,
                                                     VDOG_SEG_CLOCK_PHONE,
                                                     clk_now, NULL, &ap, &ch,
                                                     &jm));
    TEST_ASSERT_EQUAL_INT(1, ap);
    TEST_ASSERT_EQUAL_UINT64(2ull, c.accepted_count);
    TEST_ASSERT_EQUAL_INT(0, c.err_code);
    /* R1 (same-epoch, different source): the identical 24 characters
     * from the OTHER source are NOT the NO-OP face (step 3 needs the
     * SAME src as well as the same projection), and the LAST accept
     * owns the source - both faces report the new owner.               */
    TEST_ASSERT_EQUAL_UINT(VDOG_SEG_CLOCK_PHONE, (unsigned)c.src);
    ap = ch = jm = -1;
    clk_floor_at(12000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_T5, 60000ull,
                                                     VDOG_SEG_CLOCK_SNTP,
                                                     clk_now, NULL, &ap,
                                                     &ch, &jm));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, ap, "another src is never a NO-OP");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_SEG_CLOCK_SNTP, (unsigned)c.src,
                                   "the last accept owns the source");
    TEST_ASSERT_EQUAL_UINT64(3ull, c.accepted_count);
    /* same text, SAME source now, band already admitted: THAT is the
     * NO-OP face - zero mutation, counters included (H4-2).            */
    ap = ch = jm = -1;
    clk_floor_at(12000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_T5, 60000ull,
                                                     VDOG_SEG_CLOCK_SNTP,
                                                     clk_now, NULL, &ap,
                                                     &ch, &jm));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, ap, "same src + same projection");
    TEST_ASSERT_EQUAL_INT(0, ch);
    TEST_ASSERT_EQUAL_INT(0, jm);
    TEST_ASSERT_EQUAL_UINT64(3ull, c.accepted_count);
    TEST_ASSERT_EQUAL_UINT(VDOG_SEG_CLOCK_SNTP, (unsigned)c.src);
}

/* T-D9b [R2-F11] The mirror source order of D9's same-epoch flip (D9
 * proved PHONE-first-then-SNTP): the identical 24 characters go in
 * SNTP first, then PHONE. BOTH orders: the flip is an ACT (ap = 1,
 * never the NO-OP face) and the LAST accept owns the source.         */
void test_clk_d9b_the_same_epoch_sntp_then_phone_order_owns_the_source(void)
{
    vdog_clock_t c;
    int ap;
    int ch;
    int jm;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    ap = ch = jm = -1;
    clk_floor_at(5000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_T5, 60000ull,
                                                     VDOG_SEG_CLOCK_SNTP,
                                                     clk_now, NULL, &ap,
                                                     &ch, &jm));
    TEST_ASSERT_EQUAL_INT(1, ap);
    TEST_ASSERT_EQUAL_UINT(VDOG_SEG_CLOCK_SNTP, (unsigned)c.src);
    TEST_ASSERT_EQUAL_UINT64(1ull, c.accepted_count);
    /* same epoch, same projection, the OTHER source: an ACT — step 3
     * needs the SAME src as well as the same projection.              */
    ap = ch = jm = -1;
    clk_floor_at(12000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_T5, 60000ull,
                                                     VDOG_SEG_CLOCK_PHONE,
                                                     clk_now, NULL, &ap,
                                                     &ch, &jm));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, ap, "another src is never a NO-OP");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_SEG_CLOCK_PHONE, (unsigned)c.src,
                                   "the last accept owns the source");
    TEST_ASSERT_EQUAL_UINT64(2ull, c.accepted_count);
    /* and the same text from the SAME source now IS the NO-OP face:
     * zero mutation, counters included (H4-2).                        */
    ap = ch = jm = -1;
    clk_floor_at(12000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_T5, 60000ull,
                                                     VDOG_SEG_CLOCK_PHONE,
                                                     clk_now, NULL, &ap,
                                                     &ch, &jm));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, ap, "same src + same projection");
    TEST_ASSERT_EQUAL_INT(0, ch);
    TEST_ASSERT_EQUAL_INT(0, jm);
    TEST_ASSERT_EQUAL_UINT(VDOG_SEG_CLOCK_PHONE, (unsigned)c.src);
    TEST_ASSERT_EQUAL_UINT64(2ull, c.accepted_count);
}

/* T-D10 (D) init is idempotent: re-initing a running instance is a
 * fresh UNKNOWN boot that asks the card NOTHING and keeps no anchor. */
void test_clk_d10_reinitialising_a_running_instance_is_a_clean_boot(void)
{
    vdog_clock_t c;
    uint64_t utc = 9ull;
    uint64_t unc = 9ull;
    uint8_t known = 9u;
    unsigned i;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 7ull, VDOG_SEG_CLOCK_SNTP, 5000000ull);
    s_now_calls = 0;
    for (i = 0u; i < 3u; ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 25u,
                                                       CLK_UNC_SMALL));
    }
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0, s_now_calls,
                                   "a boot asks the card nothing");
    TEST_ASSERT_EQUAL_UINT(0u, c.have_anchor);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.accepted_count);
    TEST_ASSERT_EQUAL_UINT(25u, c.drift_ppm);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 5000000ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT(0u, known); /* the anchor did not survive      */
}

/* T-E1 (D) five reservations across TWO reboots with the clock never
 * anchored are STRICTLY increasing: the journal's watermark is the
 * durable authority; the writer's RAM counters die with the boot. */
void test_clk_e1_orders_never_reissue_across_reboots_while_unknown(void)
{
    vdog_clock_t c;
    vdog_catalog_t cat;
    uint64_t o[5];
    unsigned i;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    /* boot 1 */
    seg_up_card_mode(PUB_ROOT_PREFIX);
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    for (i = 0u; i < 3u; ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat,
                                                                  &o[i]));
    }
    /* boot 2: the SAME card bytes with a fresh sd core and a fresh
     * catalog instance — that is what a reboot is to this module.       */
    seg_up_card_mode(PUB_ROOT_PREFIX);
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    for (i = 3u; i < 5u; ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat,
                                                                  &o[i]));
    }
    for (i = 1u; i < 5u; ++i) {
        TEST_ASSERT_TRUE_MESSAGE(o[i] > o[i - 1u],
                                 "an order is never reissued");
    }
    /* and the clock stayed UNKNOWN the whole way: ordering never asked
     * it a single question.                                             */
    TEST_ASSERT_EQUAL_UINT(0u, c.have_anchor);
    TEST_ASSERT_EQUAL_UINT64(0ull, c.accepted_count);
}

/* T-E2 (D) the same across forward AND backward clock jumps with a
 * reboot in the middle: the clock never feeds ordering. */
void test_clk_e2_orders_survive_clock_jumps_and_a_reboot(void)
{
    vdog_clock_t c;
    vdog_catalog_t cat;
    uint64_t o[5];
    unsigned i;
    int ap = 0;
    int ch = 0;
    int jm = 0;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    seg_up_card_mode(PUB_ROOT_PREFIX);
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    /* forward jump */
    clk_anchor_at(&c, CLK_FAR, 1000ull, VDOG_SEG_CLOCK_SNTP, 1000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o[0]));
    /* backward jump: the accept WIDENS the band, ordering is unmoved */
    clk_floor_at(2000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_EARLY, 1000ull,
                                                     VDOG_SEG_CLOCK_SNTP,
                                                     clk_now, NULL, &ap, &ch,
                                                     &jm));
    TEST_ASSERT_EQUAL_UINT64(2ull, c.accepted_count);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat, &o[1]));
    /* the reboot with the clock mid-jump */
    seg_up_card_mode(PUB_ROOT_PREFIX);
    memset(&cat, 0, sizeof(cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(&cat, seg_sd(), PUB_ROOT_PREFIX));
    for (i = 2u; i < 5u; ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_reserve_order(&cat,
                                                                  &o[i]));
    }
    for (i = 1u; i < 5u; ++i) {
        TEST_ASSERT_TRUE_MESSAGE(o[i] > o[i - 1u],
                                 "a jump or a reboot reissues nothing");
    }
}

/* ---- F: projection and UNKNOWN honesty (V2-H2/H3) --------------------- */

/* T-F1 (D) the projection at the anchor IS the accepted instant. */
void test_clk_f1_at_the_anchor_the_projection_is_the_instant(void)
{
    vdog_clock_t c;
    uint64_t utc = 9ull;
    uint64_t unc = 9ull;
    uint8_t known = 9u;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 4000ull, VDOG_SEG_CLOCK_SNTP, 7000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 7000000ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT(1u, known);
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS, utc);
    TEST_ASSERT_EQUAL_UINT64(4000ull, unc);
}

/* T-F2 (D) UNKNOWN is ANSWERED, not refused: VDOG_OK, known = 0, the
 * byte-exact absent pair, and BOTH value outs untouched. */
void test_clk_f2_unknown_is_answered_and_the_value_outs_stay(void)
{
    vdog_clock_t c;
    vdog_seg_clock_t got;
    uint64_t utc = 0xABCDull;
    uint64_t unc = 0xDCBAull;
    uint8_t known = 9u;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    memset(&got, CLK_SENT, sizeof(got));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 1234ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT(0u, known);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0xABCDull, utc,
                                     "the epoch out is not the clock's to "
                                     "write when it knows nothing");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0xDCBAull, unc,
                                     "the band out is not the clock's to "
                                     "write when it knows nothing");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_snapshot_at(&c, 1234ull, &got));
    clk_is_absent(&got, "the absent pair is byte-exact");

    /* the hook face answers the same thing (the recorder must not stall) */
    memset(&got, CLK_SENT, sizeof(got));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map_hook(&c, 987654321ull, &got));
    clk_is_absent(&got, "the hook's absent pair is byte-exact too");
}

/* T-F3 (D) drift physics, integer-only: 10^6 us of boot at 50 ppm does
 * NOT move the UTC mapping by a single millisecond (floor(1 000) = 1 ms
 * of BOOT is the only shift) and grows the band by the honest ceil of
 * 0.05 ms = 1 ms; at 10^9 us (1 000 s) 50 ppm is EXACTLY 50 ms.
 *
 * DISCLOSED PLAN ERRATUM: §10's F3 row says "50 ppm over 10^6 us ...
 * grows UNCERTAINTY by 50 ms". The normative §4.3 pseudocode —
 * inc = q*ppm + ceil(r*ppm/1e9) with q = aus/1e9 — gives 1 ms there and
 * 50 ms at 10^9 us, which is the physically right figure (50 ppm x 1 s
 * = 0.05 ms, 50 ppm x 1 000 s = 50 ms). Both faces are pinned: the
 * pseudocode is the spec, and the row's scale slip is reported rather
 * than reproduced. */
void test_clk_f3_drift_grows_the_band_and_never_shifts_utc(void)
{
    vdog_clock_t c;
    uint64_t utc = 9ull;
    uint64_t unc = 9ull;
    uint8_t known = 9u;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 0ull, VDOG_SEG_CLOCK_PHONE, 0ull);

    /* 1 000 000 us = 1 s: the calendar's own +1 000 ms shift (floor
     * 1e6/1000), and 1 ms of honest band growth (ceil(1e6*50/1e9)).
     * §10 rows T-F3/T-I3 print these two figures swapped by 1000x; the
     * normative §4.3 arithmetic is what is pinned here and beside it.   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 1000000ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT(1u, known);
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS + 1000ull, utc);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, unc,
                                     "50 ppm over one second is 0.05 ms, "
                                     "admitted as 1 ms and never as 50");

    /* 1 000 000 000 us = 1 000 s: EXACTLY 50 ms of growth, and the UTC
     * shift is the calendar's own 1 000 000 ms — drift never moves it.  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 1000000000ull, &utc,
                                                  &unc, &known));
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS + 1000000ull, utc);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(50ull, unc, "50 ppm x 1 000 s = 50 ms");

    /* the sub-ms floor both ways (T-I4): 999 us floors to ZERO ms of
     * UTC and still grows 1 ms (a ceil is a ceil)...                     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 999ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS, utc);
    TEST_ASSERT_EQUAL_UINT64(1ull, unc);
    /* ...and 999 999 us floors to 999 ms, never rounding up to 1 000.   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 999999ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS + 999ull, utc);
    TEST_ASSERT_EQUAL_UINT64(1ull, unc);
    /* and with drift_ppm == 0 ... a zero ppm is the 50 default, so ask
     * the smallest admitted ppm instead: 1 ppm over 10^9 us = 1 ms.     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 1u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 0ull, VDOG_SEG_CLOCK_PHONE, 0ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 1000000000ull, &utc,
                                                  &unc, &known));
    TEST_ASSERT_EQUAL_UINT64(1ull, unc);
}

/* T-F4 (D) the band grows with elapsed boot but NEVER past the caller's
 * max_unc_ms. */
void test_clk_f4_the_band_grows_but_stops_at_the_cap(void)
{
    vdog_clock_t c;
    uint64_t utc = 9ull;
    uint64_t unc = 9ull;
    uint8_t known = 9u;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 1000000u, 25ull));
    clk_anchor_at(&c, CLK_T0, 1ull, VDOG_SEG_CLOCK_PHONE, 0ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 1000000ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT64(1000ull > 25ull ? 25ull : 1000ull, unc);
    TEST_ASSERT_EQUAL_UINT64(25ull, unc);
    /* a day of boot at the worst ppm: still the cap, and the UTC shift
     * is still the calendar's own.                                      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 86400000000ull, &utc,
                                                  &unc, &known));
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS + 86400000ull, utc);
    TEST_ASSERT_EQUAL_UINT64(25ull, unc);
    /* and a cap that is not binding grows normally */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 0ull, VDOG_SEG_CLOCK_PHONE, 0ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 86400000000ull, &utc,
                                                  &unc, &known));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(4320ull, unc,
                                     "50 ppm over a day = 4 320 ms");
}

/* T-F5 (D) a projection outside [0, 253402300799999] refuses -158 at the
 * map face and writes neither value out. */
void test_clk_f5_a_projection_past_the_calendar_walls_refuses(void)
{
    vdog_clock_t c;
    uint64_t utc = 0xABCDull;
    uint64_t unc = 0xDCBAull;
    uint8_t known = 9u;

    /* the low wall: anchored at the epoch, projected BEFORE it */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_EPOCH0, 10ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_FMT,
                          vdog_clock_map(&c, 4999999ull - 1500ull, &utc, &unc,
                                         &known));
    TEST_ASSERT_EQUAL_UINT64(0xABCDull, utc);
    TEST_ASSERT_EQUAL_UINT64(0xDCBAull, unc);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, known,
                                   "the clock knows an instant; the "
                                   "calendar refuses to name this one");

    /* the high wall: anchored one ms below the year-9999 boundary */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_WALL_MAX, 10ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    utc = 0xABCDull;
    unc = 0xDCBAull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_FMT,
                          vdog_clock_map(&c, 5001000ull, &utc, &unc, &known));
    TEST_ASSERT_EQUAL_UINT64(0xABCDull, utc);
    TEST_ASSERT_EQUAL_UINT64(0xDCBAull, unc);
    /* one ms inside the wall is the same arithmetic and ANSWERS */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 5000999ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT(1u, known);
    TEST_ASSERT_EQUAL_UINT64(CLK_WALL_MS, utc);
}

/* T-F6 (D) render/parse round trip over eight fixed vectors, including
 * both calendar extremes and the leap day at its last millisecond. */
void test_clk_f6_render_parse_round_trip_on_eight_vectors(void)
{
    static const char *const vec[] = {
        "1970-01-01T00:00:00.000Z",
        "1970-01-01T00:00:00.001Z",
        "2000-02-29T12:00:00.000Z",
        "2024-02-29T23:59:59.999Z",
        CLK_T0,
        CLK_YEND,
        "2100-03-01T00:00:00.000Z",
        CLK_WALL_MAX
    };
    static const uint64_t ms[] = {
        0ull, 1ull, 951825600000ull, 1709251199999ull, CLK_T0_MS,
        CLK_YEND_MS, 4107542400000ull, CLK_WALL_MS
    };
    char buf[VDOG_SEG_CLOCK_UTC_CHARS + 1u];
    uint64_t got = 9ull;
    unsigned i;

    for (i = 0u; i < 8u; ++i) {
        memset(buf, (int)('X'), sizeof(buf));
        buf[sizeof(buf) - 1u] = '\0';
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                      vdog_clock_parse_utc(vec[i], &got),
                                      vec[i]);
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(ms[i], got, vec[i]);
        memset(buf, (int)('X'), sizeof(buf));
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                      vdog_clock_render_utc(ms[i], buf),
                                      vec[i]);
        TEST_ASSERT_EQUAL_STRING_MESSAGE(vec[i], buf, vec[i]);
        /* and it round trips back to the same millisecond */
        got = 9ull;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_parse_utc(buf, &got));
        TEST_ASSERT_EQUAL_UINT64(ms[i], got);
    }
}

/* T-F7 (D) the renderer's own overflow pose: UINT64_MAX refuses -158 and
 * the caller's buffer keeps every byte it had. */
void test_clk_f7_the_renderer_refuses_overflow_and_writes_nothing(void)
{
    char buf[VDOG_SEG_CLOCK_UTC_CHARS + 1u];
    char want[VDOG_SEG_CLOCK_UTC_CHARS + 1u];
    uint64_t bad[4];
    unsigned i;

    bad[0] = CLK_WALL_MS + 1ull;
    bad[1] = UINT64_MAX;
    bad[2] = (uint64_t)INT64_MAX + 1ull;
    bad[3] = 0x8000000000000000ull;
    memset(want, (int)('#'), sizeof(want));
    want[sizeof(want) - 1u] = '\0';
    for (i = 0u; i < 4u; ++i) {
        memset(buf, (int)('#'), sizeof(buf));
        buf[sizeof(buf) - 1u] = '\0';
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_FMT,
                              vdog_clock_render_utc(bad[i], buf));
        TEST_ASSERT_EQUAL_STRING_MESSAGE(want, buf,
                                         "a refused render touches no byte");
    }
    /* the two NULL faces answer the argument gate, also writing nothing */
    memset(buf, (int)('#'), sizeof(buf));
    buf[sizeof(buf) - 1u] = '\0';
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_render_utc(CLK_T0_MS, NULL));
    {
        uint64_t sink = 7ull;

        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                              vdog_clock_parse_utc(NULL, &sink));
    }
}

/* T-F8 (C) the clock family is EXACTLY two codes: the literals are
 * pinned here, and the pairwise-distinctness extension lives in
 * test_vdog_segment_contract.c (the shipped registrar). */
void test_clk_f8_the_clock_family_is_exactly_two_codes(void)
{
    TEST_ASSERT_EQUAL_INT(-158, VDOG_ERR_CLOCK_FMT);
    TEST_ASSERT_EQUAL_INT(-159, VDOG_ERR_CLOCK_JUMP);
    TEST_ASSERT_TRUE(VDOG_ERR_CLOCK_FMT != VDOG_ERR_CLOCK_JUMP);
    TEST_ASSERT_TRUE(VDOG_ERR_CLOCK_FMT != VDOG_ERR_INVALID_ARG);
    TEST_ASSERT_TRUE(VDOG_ERR_CLOCK_JUMP != VDOG_ERR_INVALID_ARG);
    /* UNKNOWN is NOT a code: it is the successful absent pair (§4.3) */
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)VDOG_SEG_CLOCK_UNKNOWN);
    /* and both really are what the two faces answer */
    {
        vdog_clock_t c;
        char buf[VDOG_SEG_CLOCK_UTC_CHARS + 1u];

        TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_FMT,
                              vdog_clock_render_utc(UINT64_MAX, buf));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u,
                                                       CLK_UNC_SMALL));
        clk_floor_at(10ull);
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_clock_advance_floor(&c, 20ull));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_JUMP,
                              vdog_clock_advance_floor(&c, 15ull));
    }
}

/* ---- G: the map hook as cfg.map_clock (H3) ---------------------------- */

/* T-G1 (D) the hook on a REAL writer: an un-anchored boot resolves the
 * absent pair and an anchored boot resolves the projection, byte for
 * byte, and the writer mutates the resolved snapshot not at all. */
void test_clk_g1_the_writer_publishes_what_the_hook_answered(void)
{
    vdog_clock_t c;
    vdog_segment_t w;
    vdog_segment_config_t cfg;
    vdog_segment_final_t rec;
    vdog_seg_clock_t want;
    vdog_seg_clock_t probe;
    uint8_t *frame = seg_frame_buf();
    uint8_t cut = 9u;

    /* (a) UNKNOWN through the whole clip: the record carries the
     * absent pair and the recorder never stalled.                       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    pub_up_root(NULL);
    seg_default_cfg(&cfg);
    cfg.map_clock = vdog_clock_map_hook;
    cfg.map_clock_ctx = &c;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&w));
    seg_mkframe(frame, 400u, 5u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(&w, frame, 400u,
                                                       6000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(0u, cut);
    memset(&probe, CLK_SENT, sizeof(probe));
    clk_absent_pair(&want);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map_hook(&c, 6000000ull, &probe));
    TEST_ASSERT_EQUAL_INT(0, memcmp(&probe, &want, sizeof(want)));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(&w, VDOG_SEG_CLOSE_DURATION));
    memset(&rec, CLK_SENT, sizeof(rec));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&w, &rec));
    TEST_ASSERT_EQUAL_INT(0, memcmp(&rec.clock, &want, sizeof(rec.clock)));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_segment_validate_clock(&rec.clock),
                                  "an un-anchored boot still records");

    /* (b) anchored: the record IS the pure projection at frame 0's
     * boot, and the writer changed not one byte of it.                  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    pub_up_root(NULL);
    seg_default_cfg(&cfg);
    cfg.map_clock = vdog_clock_map_hook;
    cfg.map_clock_ctx = &c;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&w));
    seg_mkframe(frame, 400u, 6u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(&w, frame, 400u,
                                                       9000000ull, &cut));
    memset(&probe, CLK_SENT, sizeof(probe));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map_hook(&c, 9000000ull, &probe));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(&w, VDOG_SEG_CLOSE_DURATION));
    memset(&rec, CLK_SENT, sizeof(rec));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&w, &rec));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(&rec.clock, &probe,
                                            sizeof(rec.clock)),
                                  "the record is the hook's answer verbatim");
    TEST_ASSERT_EQUAL_STRING("2026-12-22T10:30:04.000Z",
                             rec.clock.start_utc); /* T0 + 4 000 ms of
                                                    * boot (§4.3 floor)  */
    TEST_ASSERT_EQUAL_UINT((uint32_t)VDOG_SEG_CLOCK_PHONE,
                           (uint32_t)rec.clock.source);
    TEST_ASSERT_EQUAL_UINT64(1001ull, rec.clock.uncertainty_ms);
}

/* T-G2 (D) the hook mutates NOTHING of the clock: fifty writer-side hook
 * calls leave the instance byte-identical. */
void test_clk_g2_fifty_hook_calls_leave_the_clock_byte_identical(void)
{
    vdog_clock_t c;
    vdog_clock_t was;
    vdog_seg_clock_t out;
    unsigned i;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    memcpy(&was, &c, sizeof(was)); /* [R2-F12] byte image */
    for (i = 0u; i < 50u; ++i) {
        memset(&out, CLK_SENT, sizeof(out));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_clock_map_hook(&c, 5000000ull +
                                                  (uint64_t)i * 137000ull,
                                                  &out));
        TEST_ASSERT_EQUAL_UINT(1u, out.has_utc);
    }
    clk_same(&was, &c, "the mapping face is READ-ONLY (H3)");
}

/* T-G3 (D) the hook is PURE: the same instant twice answers identically
 * and the monotonic thunk is asked NOTHING on the whole mapping path. */
void test_clk_g3_the_hook_is_pure_and_never_samples_the_clock(void)
{
    vdog_clock_t c;
    vdog_seg_clock_t a;
    vdog_seg_clock_t b;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    s_now_calls = 0;
    memset(&a, CLK_SENT, sizeof(a));
    memset(&b, 0, sizeof(b));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map_hook(&c, 12345678ull, &a));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map_hook(&c, 12345678ull, &b));
    TEST_ASSERT_EQUAL_INT(0, memcmp(&a, &b, sizeof(a)));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0, s_now_calls,
                                   "a mapping is arithmetic, never a sample");
    /* and the same holds un-anchored */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    memset(&a, CLK_SENT, sizeof(a));
    memset(&b, 0, sizeof(b));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map_hook(&c, 999ull, &a));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map_hook(&c, 999ull, &b));
    TEST_ASSERT_EQUAL_INT(0, memcmp(&a, &b, sizeof(a)));
    TEST_ASSERT_EQUAL_UINT(0, s_now_calls);
}

/* T-G4 (C) regression lock: the shipped NULL-hook contract still holds —
 * a static phone/sntp pair is good for ONE segment and refuses the
 * next, while UNKNOWN keeps recording forever. */
void test_clk_g4_a_writer_without_a_hook_never_reuses_a_stale_pair(void)
{
    vdog_clock_t c;
    vdog_segment_t w;
    vdog_segment_config_t cfg;
    uint8_t *frame = seg_frame_buf();
    uint8_t cut = 9u;
    uint32_t s;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);

    pub_up_root(NULL);
    seg_default_cfg(&cfg);
    cfg.map_clock = NULL;
    cfg.clock.source = VDOG_SEG_CLOCK_PHONE;
    strcpy(cfg.clock.start_utc, CLK_T0);
    cfg.clock.has_utc = 1u;
    cfg.clock.uncertainty_ms = 1000ull;
    cfg.clock.has_uncertainty = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    for (s = 0u; s < 2u; ++s) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&w));
        seg_mkframe(frame, 400u, s);
        if (s == 0u) {
            TEST_ASSERT_EQUAL_INT(VDOG_OK,
                                  vdog_segment_append(&w, frame, 400u,
                                                      1000000ull +
                                                      (uint64_t)s *
                                                      1000000ull, &cut));
            TEST_ASSERT_EQUAL_INT(VDOG_OK,
                                  vdog_segment_close(&w,
                                                     VDOG_SEG_CLOSE_DURATION));
        } else {
            /* the second segment's frame 0 is where the stale pair dies */
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SEG_CLOCK,
                                          vdog_segment_append(&w, frame, 400u,
                                                              2000000ull,
                                                              &cut),
                                          "a stale static mapping is a lie");
        }
    }

    /* UNKNOWN needs no hook at all and records forever */
    pub_up_root(NULL);
    seg_default_cfg(&cfg);
    cfg.map_clock = NULL;
    clk_absent_pair(&cfg.clock);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    for (s = 0u; s < 3u; ++s) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&w));
        seg_mkframe(frame, 400u, s);
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_append(&w, frame, 400u,
                                                  3000000ull +
                                                  (uint64_t)s * 1000000ull,
                                                  &cut));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_close(&w, VDOG_SEG_CLOSE_DURATION));
    }
}

/* ---- H: cutover_ask (Q11 + its amendment) ----------------------------- */

/* T-H1 (D) same source, overlapping bands: the answer is NONE and the
 * ask asked the clock's own sample exactly once. */
void test_clk_h1_overlapping_bands_are_no_cutover(void)
{
    vdog_clock_t c;
    vdog_seg_clock_t active;
    uint32_t reason = 0xEEEEu;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    memset(&active, 0, sizeof(active));
    active.source = VDOG_SEG_CLOCK_PHONE;
    strcpy(active.start_utc, CLK_T1); /* the projection at boot 6 s     */
    active.has_utc = 1u;
    active.uncertainty_ms = 1001ull;
    active.has_uncertainty = 1u;
    s_now_calls = 0;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active,
                                                          6000000ull, clk_now,
                                                          NULL, &reason));
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint32_t)VDOG_CLOCK_CUTOVER_NONE, reason,
                                   "both bands admit the same instant");
    TEST_ASSERT_EQUAL_UINT(1u, (uint32_t)s_now_calls); /* exactly one ask */
}

/* T-H2 (D) the first-hit order is pinned: a different source answers SRC
 * even when the same pose would otherwise be a JUMP, and an un-anchored
 * clock answers SRC against an anchored active (the source gate runs
 * before the anchor gate). */
void test_clk_h2_the_source_gate_is_answered_first(void)
{
    vdog_clock_t c;
    vdog_seg_clock_t active;
    uint32_t reason = 0u;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    /* SNTP active, 60 s away, a band of nothing: SRC, not JUMP */
    memset(&active, 0, sizeof(active));
    active.source = VDOG_SEG_CLOCK_SNTP;
    strcpy(active.start_utc, "2026-12-22T10:31:00.000Z");
    active.has_utc = 1u;
    active.uncertainty_ms = 0ull;
    active.has_uncertainty = 1u;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active,
                                                          5000000ull, clk_now,
                                                          NULL, &reason));
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint32_t)VDOG_CLOCK_CUTOVER_SRC, reason,
                                   "the source gate is the FIRST hit");

    /* same pose with the source MATCHING is a JUMP: SRC's priority is
     * proven by contrast, not asserted.                                 */
    active.source = VDOG_SEG_CLOCK_PHONE;
    reason = 0u;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active,
                                                          5000000ull, clk_now,
                                                          NULL, &reason));
    TEST_ASSERT_EQUAL_UINT((uint32_t)VDOG_CLOCK_CUTOVER_JUMP, reason);

    /* an un-anchored clock vs an anchored active: SRC before the
     * anchor gate (the UNKNOWN clock owns no band).                     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    reason = 0u;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active,
                                                          5000000ull, clk_now,
                                                          NULL, &reason));
    TEST_ASSERT_EQUAL_UINT((uint32_t)VDOG_CLOCK_CUTOVER_SRC, reason);
    /* and UNKNOWN against UNKNOWN is honest silence: NONE */
    memset(&active, 0, sizeof(active));
    active.source = VDOG_SEG_CLOCK_UNKNOWN;
    reason = 0u;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active,
                                                          5000000ull, clk_now,
                                                          NULL, &reason));
    TEST_ASSERT_EQUAL_UINT((uint32_t)VDOG_CLOCK_CUTOVER_NONE, reason);
}

/* T-H3 (D) the band-computation boundary, EXACT: the same boot and the
 * same admitted band differ by one millisecond of distance, and that one
 * millisecond is the whole verdict (touching bands still overlap). */
void test_clk_h3_the_band_boundary_is_exact_to_the_millisecond(void)
{
    vdog_clock_t c;
    vdog_seg_clock_t active;
    uint32_t reason = 0u;

    /* clock: anchored at boot 5 s with T0 and 1 000 ms; at boot 9 s it
     * projects T0 + 4 000 ms with a band of 1 001 ms.                   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    memset(&active, 0, sizeof(active));
    active.source = VDOG_SEG_CLOCK_PHONE;
    active.has_utc = 1u;
    active.has_uncertainty = 1u;
    active.uncertainty_ms = 1001ull; /* so NONE is reachable            */

    /* active begun at boot 5 s projects parse + 4 000 ms. Distance =
     * |parse - T0|. Sum of bands = 1 001 + 1 001 = 2 002 ms: at exactly
     * 2 002 ms of distance the bands still TOUCH -> NONE.               */
    strcpy(active.start_utc, "2026-12-22T10:30:02.002Z");
    reason = 0u;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active,
                                                          5000000ull, clk_now,
                                                          NULL, &reason));
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint32_t)VDOG_CLOCK_CUTOVER_NONE, reason,
                                   "touching bands still overlap");

    /* one millisecond further and they do not -> JUMP */
    strcpy(active.start_utc, "2026-12-22T10:30:02.003Z");
    reason = 0u;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active,
                                                          5000000ull, clk_now,
                                                          NULL, &reason));
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint32_t)VDOG_CLOCK_CUTOVER_JUMP, reason,
                                   "one ms past the admitted overlap is a "
                                   "real correction");
}

/* T-H4 (D) a grown band answers UNC; and the pre-anchor active (a
 * segment begun BEFORE the accept) takes the SIGNED path with
 * active_start_boot_us as its OWN argument — the same snapshot and the
 * same boot base answered JUMP without the signed shift. */
void test_clk_h4_a_grown_band_is_unc_and_a_pre_anchor_start_is_signed(void)
{
    vdog_clock_t c;
    vdog_seg_clock_t active;
    uint32_t reason = 0u;

    /* (a) UNCERTAINTY: same source, same instant, but the segment was
     * begun under a much narrower claim than the clock now admits.      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    memset(&active, 0, sizeof(active));
    active.source = VDOG_SEG_CLOCK_PHONE;
    strcpy(active.start_utc, CLK_T1); /* boot 6 s -> the projection     */
    active.has_utc = 1u;
    active.uncertainty_ms = 3ull; /* far narrower than 1 001 ms         */
    active.has_uncertainty = 1u;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active,
                                                          6000000ull, clk_now,
                                                          NULL, &reason));
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint32_t)VDOG_CLOCK_CUTOVER_UNC, reason,
                                   "the band grew past what the segment "
                                   "was begun under");

    /* (b) the SIGNED pre-anchor path: the active began at boot 1 s, the
     * clock was accepted at boot 5 s. Its text names T0 - 4 000 ms, so
     * projected forward 8 000 ms it lands exactly where the clock is ->
     * NONE. The very same snapshot with the POST-anchor boot base
     * (5 s, so only 4 000 ms of forward shift) is 3 999 ms away -> JUMP:
     * the two arms differ by the signed delta alone (B1/Q11).           */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    memset(&active, 0, sizeof(active));
    active.source = VDOG_SEG_CLOCK_PHONE;
    strcpy(active.start_utc, CLK_BACK); /* T0 - 4 000 ms                */
    active.has_utc = 1u;
    active.uncertainty_ms = 1001ull;
    active.has_uncertainty = 1u;
    reason = 0u;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active,
                                                          1000000ull, clk_now,
                                                          NULL, &reason));
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint32_t)VDOG_CLOCK_CUTOVER_NONE, reason,
                                   "the pre-anchor seconds are projected "
                                   "forward, not treated as doubt");
    reason = 0u;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active,
                                                          5000000ull, clk_now,
                                                          NULL, &reason));
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint32_t)VDOG_CLOCK_CUTOVER_JUMP, reason,
                                   "the same text at the anchor's own boot "
                                   "is 4 000 ms away");
}

/* T-H5 (D) a refused ask asks NOTHING: the reason out keeps the byte the
 * caller left in it and no counter moves anywhere in the instance. */
void test_clk_h5_a_refused_ask_writes_no_reason_and_moves_nothing(void)
{
    vdog_clock_t c;
    vdog_clock_t was;
    vdog_seg_clock_t active;
    uint32_t reason;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    memset(&active, 0, sizeof(active));
    active.source = VDOG_SEG_CLOCK_PHONE;
    strcpy(active.start_utc, CLK_T1);
    active.has_utc = 1u;
    active.uncertainty_ms = 1001ull;
    active.has_uncertainty = 1u;
    memcpy(&was, &c, sizeof(was)); /* [R2-F12] byte image */

    s_now_refuse = 1;
    reason = 0xA5A5A5A5u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_JUMP,
                          vdog_clock_cutover_ask(&c, &active, 6000000ull,
                                                 clk_now, NULL, &reason));
    s_now_refuse = 0;
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0xA5A5A5A5u, reason,
                                   "a refused ask leaves the verdict alone");
    clk_same(&was, &c, "and moves no counter, because it asked nothing");

    /* the argument gate refuses too, still writing nothing */
    reason = 0x5A5A5A5Au;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_cutover_ask(NULL, &active, 6000000ull,
                                                 clk_now, NULL, &reason));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_cutover_ask(&c, NULL, 6000000ull,
                                                 clk_now, NULL, &reason));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_cutover_ask(&c, &active, 6000000ull,
                                                 NULL, NULL, &reason));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_clock_cutover_ask(&c, &active, 6000000ull,
                                                 clk_now, NULL, NULL));
    TEST_ASSERT_EQUAL_UINT(0x5A5A5A5Au, reason);
    clk_same(&was, &c, "the whole instance is untouched by every refusal");
}

/* T-H6 (D) the ask mutates NOTHING and the caller's close reason travels
 * verbatim while the module's accepted instant stays exactly as accept()
 * stored it: a real clip, the module's own verdict, the record as the
 * writer wrote it. */
void test_clk_h6_the_ask_is_read_only_and_the_verdict_travels(void)
{
    vdog_clock_t c;
    vdog_clock_t was;
    vdog_segment_t w;
    vdog_segment_config_t cfg;
    vdog_segment_final_t rec;
    vdog_seg_clock_t active;
    uint8_t *frame = seg_frame_buf();
    uint8_t cut = 9u;
    uint32_t reason = 0u;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);

    pub_up_root(NULL);
    seg_default_cfg(&cfg);
    cfg.map_clock = vdog_clock_map_hook;
    cfg.map_clock_ctx = &c;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&w));
    seg_mkframe(frame, 400u, 3u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(&w, frame, 400u,
                                                       7000000ull, &cut));
    /* what the writer resolved at frame 0 (the hook is pure, so asking
     * it directly is what the ACTIVE segment was begun with).           */
    memset(&active, 0, sizeof(active));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map_hook(&c, 7000000ull,
                                                       &active));
    /* a second frame, then the close question */
    seg_mkframe(frame, 401u, 4u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(&w, frame, 401u,
                                                       7100000ull, &cut));
    memcpy(&was, &c, sizeof(was)); /* [R2-F12] byte image */
    reason = 0u;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active,
                                                          7000000ull, clk_now,
                                                          NULL, &reason));
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint32_t)VDOG_CLOCK_CUTOVER_NONE, reason,
                                   "an honest segment is not a cutover");
    clk_same(&was, &c, "the ask is READ-ONLY (Q11)");
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(&w, VDOG_SEG_CLOSE_DURATION));
    memset(&rec, CLK_SENT, sizeof(rec));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&w, &rec));
    TEST_ASSERT_EQUAL_INT(0, memcmp(&rec.clock, &active, sizeof(rec.clock)));
    TEST_ASSERT_EQUAL_UINT64(7000000ull, rec.start_boot_us);

    /* and a caller who IS told JUMP closes for the clock: the reason
     * reaches the record verbatim while the instant is still exactly
     * what accept() admitted (the E-family pins the UTC, this pins the
     * reason is not the instant).                                        */
    active.uncertainty_ms = 0ull; /* now the bands cannot overlap       */
    strcpy(active.start_utc, "2026-12-22T10:31:00.000Z");
    reason = 0u;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active,
                                                          7000000ull, clk_now,
                                                          NULL, &reason));
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint32_t)VDOG_CLOCK_CUTOVER_JUMP, reason,
                                   "a real correction is a cutover");
    clk_same(&was, &c, "even the JUMP verdict asks nothing to be stored");
    TEST_ASSERT_EQUAL_UINT64(1ull, c.accepted_count); /* accept answered
                                                       * nothing new      */
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS, c.anchor_utc_ms);
}

/* T-H7 (D) [R2-F9] a wrapped boot pair is REFUSED, not judged: the
 * active's boot stamp sits at UINT64_MAX while `now` is early, so the
 * raw two's-complement difference WRAPS to a small positive elapsed and
 * the parent answers a legal JUMP inside the walls. The shared
 * unsigned-first, INT64_MAX-saturating delta turns that pair into the
 * honest enormous BACKWARD distance, which dies at the low calendar
 * wall with -158 — reason untouched, instance unmoved. */
void test_clk_h7_a_wrapped_boot_pair_refuses_instead_of_judging(void)
{
    vdog_clock_t c;
    vdog_clock_t was;
    vdog_seg_clock_t active;
    uint32_t reason;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    memset(&active, 0, sizeof(active));
    active.source = VDOG_SEG_CLOCK_PHONE;
    strcpy(active.start_utc, CLK_T1);
    active.has_utc = 1u;
    active.uncertainty_ms = 3ull;
    active.has_uncertainty = 1u;
    memcpy(&was, &c, sizeof(was)); /* [R2-F12] byte image */

    /* (a) the wrapped pair: UINT64_MAX start beside an early `now`.
     * The parent WRAPS (rc OK, JUMP); the shared rule saturates the
     * magnitude, keeps the honest backward direction, and the
     * projection passes the LOW calendar wall check -> -158.         */
    reason = 0xA5A5A5A5u;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_CLOCK_FMT,
                                  vdog_clock_cutover_ask(&c, &active,
                                                         UINT64_MAX, clk_now,
                                                         NULL, &reason),
                                  "a wrapped boot pair is not a verdict");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0xA5A5A5A5u, reason,
                                   "a refusal writes no reason (T-H5 face)");
    clk_same(&was, &c, "the refusal asks nothing to be stored");

    /* (b) the same ask with a LARGE BUT LEGAL delta (start at boot 0,
     * below the saturation bar) keeps answering the verdict the raw
     * difference answered on the parent: the rule is saturation, NOT
     * a new refusal door. GREEN-at-parent lock.                       */
    reason = 0u;
    clk_floor_at(9000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active, 0ull,
                                                          clk_now, NULL,
                                                          &reason));
    TEST_ASSERT_EQUAL_UINT_MESSAGE((uint32_t)VDOG_CLOCK_CUTOVER_JUMP, reason,
                                   "a legal large distance still JUMPs");
    clk_same(&was, &c, "and even the verdict is READ-ONLY");

    /* (c) the FORWARD full-width pair: `now` itself at UINT64_MAX
     * beside a legal active start. The shared saturating rule kills
     * the ask's OWN projection at the high calendar wall with -158
     * before any verdict (GREEN-at-parent: Round-1's clk_project
     * saturation already answers here — a lock for the shared
     * helper, [R2-F9]).                                               */
    reason = 0xA5A5A5A5u;
    clk_floor_at(UINT64_MAX);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_CLOCK_FMT,
                                  vdog_clock_cutover_ask(&c, &active,
                                                         6000000ull, clk_now,
                                                         NULL, &reason),
                                  "a full-width forward delta dies at the wall");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0xA5A5A5A5u, reason,
                                   "the wall refusal writes no reason");
    clk_same(&was, &c, "and stores nothing");
}

/* ---- I: UTC progression through the calendar (V2-B3/B8) --------------- */

/* T-I1 (C) a full recorder cycle with the clock NEVER anchored: every
 * finalized record carries the byte-exact absent pair and the recorder
 * never stalls on UNKNOWN. */
void test_clk_i1_an_unanchored_boot_records_clip_after_clip(void)
{
    vdog_clock_t c;
    vdog_segment_t w;
    vdog_segment_config_t cfg;
    vdog_segment_final_t rec;
    vdog_seg_clock_t want;
    uint8_t *frame = seg_frame_buf();
    uint8_t cut = 9u;
    uint32_t s;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    pub_up_root(NULL);
    seg_default_cfg(&cfg);
    cfg.map_clock = vdog_clock_map_hook;
    cfg.map_clock_ctx = &c;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    clk_absent_pair(&want);
    for (s = 0u; s < 4u; ++s) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&w));
        seg_mkframe(frame, 400u, s);
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_append(&w, frame, 400u,
                                                  (uint64_t)s * 500000ull,
                                                  &cut));
        seg_mkframe(frame, 404u, s + 1u);
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_append(&w, frame, 404u,
                                                  (uint64_t)s * 500000ull +
                                                  100000ull,
                                                  &cut));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_close(&w, VDOG_SEG_CLOSE_DURATION));
        memset(&rec, CLK_SENT, sizeof(rec));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&w, &rec));
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(&rec.clock, &want,
                                                sizeof(rec.clock)),
                                      "every record carries the absent pair");
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(2u, rec.frame_count,
                                         "and the recorder never stalled");
    }
    TEST_ASSERT_EQUAL_UINT(0u, c.have_anchor);
    {
        vdog_segment_metrics_t met;

        memset(&met, CLK_SENT, sizeof(met));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&w, &met));
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(4ull, met.begins,
                                         "four begins, four records");
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(8ull, met.frames_retained,
                                         "two frames kept in each of four");
    }
}

/* T-I2 (D) forward progression THROUGH both calendar walls: the leap
 * day's last tenth of a second rolls into 1 March, and the year's last
 * millisecond rolls into the next year — the /146096 bug dies here. */
void test_clk_i2_progression_crosses_the_leap_day_and_the_year_wall(void)
{
    vdog_clock_t c;
    uint64_t utc = 9ull;
    uint64_t unc = 9ull;
    uint8_t known = 9u;
    char buf[VDOG_SEG_CLOCK_UTC_CHARS + 1u];
    uint64_t back = 9ull;

    /* (a) 2024-02-29T23:59:59.900Z + 100 000 us == exactly 1 March */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_LEAP, 0ull, VDOG_SEG_CLOCK_PHONE, 1000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 1100000ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT(1u, known);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(CLK_LEAP_NEXT_MS, utc,
                                     "the leap day rolls into March");
    TEST_ASSERT_EQUAL_UINT64(1ull, unc); /* one ms of honest drift growth */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_render_utc(utc, buf));
    TEST_ASSERT_EQUAL_STRING(CLK_LEAP_NEXT, buf);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_parse_utc(buf, &back));
    TEST_ASSERT_EQUAL_UINT64(CLK_LEAP_NEXT_MS, back); /* re-parse is exact */

    /* (b) 2026-12-31T23:59:59.999Z + 1 000 us == exactly the new year */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_YEND, 0ull, VDOG_SEG_CLOCK_PHONE, 1000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 1001000ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(CLK_YSTART_MS, utc,
                                     "the year rolls over at its own wall");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_render_utc(utc, buf));
    TEST_ASSERT_EQUAL_STRING(CLK_YSTART, buf);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_parse_utc(buf, &back));
    TEST_ASSERT_EQUAL_UINT64(CLK_YSTART_MS, back);
}

/* T-I3 (D) a pre-anchor snapshot takes the SIGNED delta path: the same
 * |delta| on either side of the anchor grows the band IDENTICALLY
 * (symmetric, never an unsigned underflow) and shifts the projection the
 * other way. */
void test_clk_i3_a_pre_anchor_projection_is_signed_and_symmetric(void)
{
    vdog_clock_t fwd;
    vdog_clock_t bwd;
    uint64_t utc_f = 9ull;
    uint64_t unc_f = 9ull;
    uint64_t utc_b = 9ull;
    uint64_t unc_b = 9ull;
    uint8_t known = 9u;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&fwd, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&fwd, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&bwd, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&bwd, CLK_T0, 1000ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);

    /* +1 000 000 us after the anchor: the calendar's own +1 000 ms */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&fwd, 6000000ull, &utc_f,
                                                  &unc_f, &known));
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS + 1000ull, utc_f);
    /* -1 000 000 us before it: the SAME distance, the calendar's -1 000
     * ms (floor toward -infinity), never a wrap.                        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&bwd, 4000000ull, &utc_b,
                                                  &unc_b, &known));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(CLK_T0_MS - 1000ull, utc_b,
                                     "the pre-anchor second is projected "
                                     "BACKWARD, not underflowed");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(unc_f, unc_b,
                                     "growth is |delta| symmetric (H4-4)");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1001ull, unc_b,
                                     "1 000 ms claimed + 1 ms of honest "
                                     "drift growth on both sides");
}

/* T-I4 (D) the sub-millisecond floor is asserted BOTH sides: +1 500 us
 * floors to +1 ms (never +2, never rounded up) and -500 us floors to
 * -1 ms. */
void test_clk_i4_the_sub_millisecond_floor_is_pinned_both_ways(void)
{
    vdog_clock_t c;
    uint64_t utc = 9ull;
    uint64_t unc = 9ull;
    uint8_t known = 9u;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_anchor_at(&c, CLK_T0, 10ull, VDOG_SEG_CLOCK_PHONE, 5000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 5001500ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(CLK_T0_MS + 1ull, utc,
                                     "1.5 ms of boot is 1 ms of UTC");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 4999500ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(CLK_T0_MS - 1ull, utc,
                                     "half a ms before the anchor is -1 ms "
                                     "per the documented floor");
    /* and exactly one full millisecond is one, not two */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 5001000ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS + 1ull, utc);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map(&c, 4999000ull, &utc, &unc,
                                                  &known));
    TEST_ASSERT_EQUAL_UINT64(CLK_T0_MS - 1ull, utc);
}

/* T-I5 (D) the calendar's own walls at the EXACT millisecond: the
 * year-9999 extreme accepts, the millisecond past it refuses -158 with
 * ZERO mutation, and so do the two below-epoch poses. */
void test_clk_i5_the_calendar_walls_are_the_exact_millisecond(void)
{
    vdog_clock_t c;
    vdog_clock_t was;
    char buf[VDOG_SEG_CLOCK_UTC_CHARS + 1u];
    uint64_t got = 9ull;
    int ap;
    int ch;
    int jm;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, CLK_UNC_SMALL));
    clk_floor_at(5000000ull);
    ap = ch = jm = -1;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_WALL_MAX, 5ull,
                                                     VDOG_SEG_CLOCK_SNTP,
                                                     clk_now, NULL, &ap, &ch,
                                                     &jm));
    TEST_ASSERT_EQUAL_UINT64(CLK_WALL_MS, c.anchor_utc_ms);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_render_utc(CLK_WALL_MS, buf));
    TEST_ASSERT_EQUAL_STRING(CLK_WALL_MAX, buf);

    memcpy(&was, &c, sizeof(was)); /* [R2-F12] byte image */
    ap = ch = jm = -1;
    clk_floor_at(5000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_FMT,
                          vdog_clock_accept(&c, CLK_WALL_NEXT, 5ull,
                                            VDOG_SEG_CLOCK_SNTP, clk_now,
                                            NULL, &ap, &ch, &jm));
    /* the counter law keeps its ledger even on a refused accept
     * (§4.4): refused_count and err_code move, NOTHING else does.       */
    TEST_ASSERT_EQUAL_UINT64(was.anchor_utc_ms, c.anchor_utc_ms);
    TEST_ASSERT_EQUAL_UINT64(was.anchor_unc_ms, c.anchor_unc_ms);
    TEST_ASSERT_EQUAL_UINT64(was.anchor_boot_us, c.anchor_boot_us);
    TEST_ASSERT_EQUAL_UINT64(was.accepted_count, c.accepted_count);
    TEST_ASSERT_EQUAL_UINT64(was.refused_count + 1ull, c.refused_count);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_FMT, c.err_code);

    /* the epoch itself is legal, and both faces refuse below it */
    ap = ch = jm = -1;
    clk_floor_at(5000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&c, CLK_EPOCH0, 5ull,
                                                     VDOG_SEG_CLOCK_SNTP,
                                                     clk_now, NULL, &ap, &ch,
                                                     &jm));
    TEST_ASSERT_EQUAL_UINT64(0ull, c.anchor_utc_ms);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_FMT,
                          vdog_clock_parse_utc("1969-12-31T23:59:59.999Z",
                                               &got));
    TEST_ASSERT_EQUAL_UINT64(9ull, got); /* the sink is untouched        */
    memset(buf, (int)('%'), sizeof(buf));
    buf[sizeof(buf) - 1u] = '\0';
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_FMT,
                          vdog_clock_render_utc(0ull - 1ull, buf));
    TEST_ASSERT_EQUAL_CHAR('%', buf[0]);
    /* map-face below the epoch: the calendar's wall, not a jump (the
     * monotonic floor is a different fact, and -159 is reserved for
     * it: §8.2).                                                        */
    {
        uint64_t utc = 0xABCDull;
        uint64_t unc = 0xDCBAull;
        uint8_t kn = 9u;

        TEST_ASSERT_EQUAL_INT(VDOG_ERR_CLOCK_FMT,
                              vdog_clock_map(&c, 4999999ull - 999ull, &utc,
                                             &unc, &kn));
        TEST_ASSERT_EQUAL_UINT64(0xABCDull, utc);
        TEST_ASSERT_EQUAL_UINT64(0xDCBAull, unc);
    }
}

/* The C++ consumption smoke (docs/plans/1.9-assignment.md §3.2): the
 * seam the later status route uses must compile as C++ and quote the
 * same frozen numbers. */
extern int vdog_clock_cpp_smoke(void);

void test_clk_cpp_smoke_links_the_clock_surface_for_c(void)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, vdog_clock_cpp_smoke(),
                                  "the C++ seam sees the clock's frozen face");
}

#endif /* ESP_PLATFORM */
