#ifndef ESP_PLATFORM
/* Real supervisor adapter suite (Stage 1.10 WP-2, plan
 * family N: T-N1..T-N5). Compiles the TARGET adapter
 * components/vdog_sd/vdog_supervisor_idf.c over the host
 * stubs, driven by fake_supervisor_idf doubles. Bodies
 * compile out under ESP_PLATFORM; #else empty stubs keep
 * ALL_SD_TESTS() linkable on the embedded side. */
#include <unity.h>

#include "../../components/vdog_sd/vdog_supervisor_idf.h"

#include <string.h>

#include "driver/gpio.h"
#include "esp_sd_stub.h"
#include "fake_sd.h"
#include "fake_supervisor_idf.h"
#include "../../components/vdog_sd/vdog_sd_idf.h"
#include "vdog_indication.h"
#include "vdog_straps.h"

#include "../../components/vdog_sd/vdog_supervisor_idf.c"

static int r1_led_begin(void *ctx, vdog_sd_led_effect_t effect,
                        uint32_t *out_token)
{
    (void)ctx;
    (void)effect;
    *out_token = 7u;
    return VDOG_OK;
}

static int r1_led_write(void *ctx, uint32_t token, int level)
{
    (void)ctx;
    (void)token;
    (void)level;
    return VDOG_OK;
}

static int r1_led_end(void *ctx, uint32_t token)
{
    (void)ctx;
    (void)token;
    return VDOG_OK;
}

static vdog_sd_idf_t A;

static void sup_idf_adapter_up(void)
{
    memset(&A, 0, sizeof(A));
    (void)vdog_sd_idf_shutdown(&A); /* best effort: owner may be NULL */
    fake_sd_reset();
    esp_sd_stub_reset();
    sup_idf_reset();
    vdog_supervisor_idf_host_reset();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_setup(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_supervisor_idf_bind(&A));
}

static int64_t timer_negative(void)
{
    return -42;
}

static int64_t timer_positive(void)
{
    return 987654321;
}

void test_sup_idf_n1_timer_negative_maps_minus_170(void)
{
    uint64_t out = 777ull;

    sup_idf_reset();
    esp_sd_stub_set_timer_override(timer_negative);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_STATE,
                          vdog_supervisor_idf_now_us(NULL, &out));
    TEST_ASSERT_EQUAL_UINT64(777ull, out);
    esp_sd_stub_set_timer_override(NULL);
    esp_sd_stub_set_now_us(1234567ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_supervisor_idf_now_us(NULL, &out));
    TEST_ASSERT_EQUAL_UINT64(1234567ull, out);
}

void test_sup_idf_n1_timer_positive_passes_through(void)
{
    uint64_t out = 0;

    esp_sd_stub_set_timer_override(timer_positive);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_supervisor_idf_now_us(NULL, &out));
    TEST_ASSERT_EQUAL_UINT64(987654321ull, out);
    esp_sd_stub_set_timer_override(NULL);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_supervisor_idf_now_us(NULL, NULL));
}

void test_sup_idf_n2_entropy_bracket_order(void)
{
    uint8_t bytes[16];
    uint32_t i;

    sup_idf_reset();
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_supervisor_idf_entropy(NULL, bytes));
    TEST_ASSERT_EQUAL_UINT32(3, sup_idf_log_len);
    TEST_ASSERT_EQUAL_INT(SUP_IDF_LOG_ENABLE, sup_idf_log[0]);
    TEST_ASSERT_EQUAL_INT(SUP_IDF_LOG_FILL, sup_idf_log[1]);
    TEST_ASSERT_EQUAL_INT(SUP_IDF_LOG_DISABLE, sup_idf_log[2]);
    for (i = 0u; i < 16u; ++i) {
        TEST_ASSERT_EQUAL_UINT8(sup_idf_entropy_bytes[i], bytes[i]);
    }
}

void test_sup_idf_n2_all_zero_entropy_refuses_minus_176(void)
{
    uint8_t zeros[16];
    uint8_t bytes[16];

    memset(zeros, 0, sizeof(zeros));
    sup_idf_reset();
    sup_idf_set_entropy_bytes(zeros);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_BOOT_ID,
                          vdog_supervisor_idf_entropy(NULL, bytes));
    TEST_ASSERT_EQUAL_UINT32(3, sup_idf_log_len);
}

void test_sup_idf_n3_led_routes_through_sd_idf_pair(void)
{
    uint32_t token = 0;
    int held = 0, takes = 0, gives = 0;

    sup_idf_adapter_up();
    vdog_sd_idf_pad_lock_stats(&held, &takes, &gives);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_supervisor_idf_led_begin(
                               NULL, VDOG_SD_LED_EFFECT_BLINK, &token));
    TEST_ASSERT_TRUE(token != 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_supervisor_idf_led_write(NULL, token, 1));
    TEST_ASSERT_EQUAL_UINT32(21u, sup_idf_gpio_last_pin);
    TEST_ASSERT_EQUAL_UINT32(0u, sup_idf_gpio_last_level);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_supervisor_idf_led_end(NULL, token));
    vdog_sd_idf_pad_lock_stats(&held, &takes, &gives);
    TEST_ASSERT_EQUAL_INT(0, held);
    TEST_ASSERT_TRUE(takes >= 2);
    TEST_ASSERT_EQUAL_INT(takes, gives);
    /* Release the socket for the rest of the suite. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_shutdown(&A));
}

void test_sup_idf_n3_unbound_led_refuses(void)
{
    uint32_t token = 0;

    vdog_supervisor_idf_host_reset();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_supervisor_idf_led_begin(
                              NULL, VDOG_SD_LED_EFFECT_BLINK, &token));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_supervisor_idf_bind(NULL));
}

void test_sup_idf_n4_button_unbound_returns_zero(void)
{
    uint8_t level = 9;
    uint64_t now = 0;

    sup_idf_reset();
    esp_sd_stub_set_timer_override(timer_positive);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_supervisor_idf_button_poll(NULL, &level,
                                                          &now));
    TEST_ASSERT_EQUAL_UINT8(0, level);
    TEST_ASSERT_EQUAL_UINT64(987654321ull, now);
    esp_sd_stub_set_timer_override(NULL);
    /* GPIO0 is a strap: a claim must be rejected, and the
     * adapter makes no such claim. */
    TEST_ASSERT_EQUAL_INT(VDOG_STRAPS_REJECT,
                          vdog_straps_check_claim(0, VDOG_STRAPS_CLAIM_GENERAL,
                                                  NULL));
}

void test_sup_idf_n5_power_face_absent(void)
{
    vdog_power_sample_t s;

    memset(&s, 0xAB, sizeof(s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_supervisor_idf_power_sample(NULL, &s));
    TEST_ASSERT_EQUAL_UINT8(0, s.has_mv);
    TEST_ASSERT_EQUAL_UINT8(0, s.has_external);
    TEST_ASSERT_EQUAL_UINT8(0, s.calibrated);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_supervisor_idf_power_sample(NULL, NULL));
}

void test_sup_idf_r1_unbound_button_no_long_event(void)
{
    vdog_indication_t ind;
    vdog_led_adapter_t la;
    vdog_button_adapter_t ba;
    vdog_gesture_t g = VDOG_GESTURE_NONE;
    uint32_t i;

    sup_idf_reset();
    esp_sd_stub_reset();
    esp_sd_stub_set_now_us(0ull);
    FAKE_STEP_US = 300000u;
    memset(&la, 0, sizeof(la));
    la.begin_effect = r1_led_begin;
    la.pad_write = r1_led_write;
    la.end_effect = r1_led_end;
    memset(&ba, 0, sizeof(ba));
    ba.poll = vdog_supervisor_idf_button_poll;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_indication_init(
                               &ind, &la, &ba, 20000ull, 1000000ull));
    for (i = 0u; i < 5u; ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_indication_poll_button(&ind, &g));
        TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
    }
    TEST_ASSERT_EQUAL_UINT32(0, sup_idf_gpio_set_level_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_STRAPS_REJECT,
                          vdog_straps_check_claim(0,
                                                  VDOG_STRAPS_CLAIM_GENERAL,
                                                  NULL));
    FAKE_STEP_US = 1000u;
}

#else /* ESP_PLATFORM */
void test_sup_idf_r1_unbound_button_no_long_event(void) {}
void test_sup_idf_n1_timer_negative_maps_minus_170(void) {}
void test_sup_idf_n1_timer_positive_passes_through(void) {}
void test_sup_idf_n2_entropy_bracket_order(void) {}
void test_sup_idf_n2_all_zero_entropy_refuses_minus_176(void) {}
void test_sup_idf_n3_led_routes_through_sd_idf_pair(void) {}
void test_sup_idf_n3_unbound_led_refuses(void) {}
void test_sup_idf_n4_button_unbound_returns_zero(void) {}
void test_sup_idf_n5_power_face_absent(void) {}
#endif /* ESP_PLATFORM */
