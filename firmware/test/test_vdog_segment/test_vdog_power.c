#ifndef ESP_PLATFORM

#include <string.h>

#include "unity.h"

#include "vdog_power.h"

static vdog_power_sample_t absent_sample(void)
{
    vdog_power_sample_t s;
    memset(&s, 0, sizeof(s));
    return s;
}

void test_pow_f1_absent_stays_absent(void)
{
    vdog_power_sample_t s = absent_sample();
    vdog_power_status_t st;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_power_to_status(&s, &st));
    TEST_ASSERT_EQUAL_UINT8(0, st.has_mv);
    TEST_ASSERT_EQUAL_UINT8(0, st.has_external);
}

void test_pow_f2_mv_domain_refused(void)
{
    vdog_power_sample_t s = absent_sample();
    vdog_power_t p;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_power_init(&p));
    s.has_mv = 1;
    s.mv = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_power_validate_sample(&s));
    s.mv = 5001u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_power_record(&p, &s));
    s.mv = 3700u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_power_record(&p, &s));
}

void test_pow_f3_external_is_supply_only(void)
{
    vdog_power_sample_t s = absent_sample();
    vdog_power_status_t st;

    s.has_external = 1;
    s.external = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_power_to_status(&s, &st));
    TEST_ASSERT_EQUAL_UINT8(1, st.has_external);
    TEST_ASSERT_EQUAL_UINT8(1, st.external);
    TEST_ASSERT_EQUAL_UINT8(0, st.has_mv);
}

void test_pow_f4_uncalibrated_never_low(void)
{
    vdog_power_sample_t s = absent_sample();

    s.has_mv = 1;
    s.mv = 1000u;
    s.calibrated = 0;
    TEST_ASSERT_EQUAL_INT(0, vdog_power_is_low_power(&s, 3600u));
}

void test_pow_f5_calibrated_at_threshold(void)
{
    vdog_power_sample_t s = absent_sample();

    s.has_mv = 1;
    s.mv = 3600u;
    s.calibrated = 1;
    TEST_ASSERT_EQUAL_INT(1, vdog_power_is_low_power(&s, 3600u));
    s.mv = 3601u;
    TEST_ASSERT_EQUAL_INT(0, vdog_power_is_low_power(&s, 3600u));
}

void test_pow_f6_no_percent_surface(void)
{
    /* Compile-time shape: the status type carries no
     * percentage member; the API surface has no
     * percentage function (grep gate, Sec. 9.6). */
    vdog_power_status_t st;
    memset(&st, 0, sizeof(st));
    TEST_ASSERT_TRUE(sizeof(vdog_power_status_t) <= 16u);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_power_validate_sample(NULL));
}

void test_pow_f7_calibrated_without_mv_not_low(void)
{
    vdog_power_sample_t s = absent_sample();

    s.calibrated = 1;
    TEST_ASSERT_EQUAL_INT(0, vdog_power_is_low_power(&s, 3600u));
    s.has_mv = 1;
    s.mv = 1000u;
    TEST_ASSERT_EQUAL_INT(0, vdog_power_is_low_power(&s, 0u));
}

#endif /* ESP_PLATFORM */
