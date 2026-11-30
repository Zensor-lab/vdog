/*
 * Host (native) tests for the vdog GPIO21 SD-CS / user-LED arbitration
 * module (package 1.4, plan A1/A4). The Seeed XIAO ESP32S3 Sense wires the
 * user LED and the SD chip select to the SAME pad, so the pad must have
 * exactly one owner at a time and every blink/heartbeat/PWM path has to
 * pass a gate it cannot skip. This suite pins that model: single ownership,
 * no preemption, generation tokens that cannot be forged or replayed, and
 * measured refusals. Run with: pio test -d firmware -e native
 */
#include <string.h>

#include "unity.h"

#include "vdog_sd_led.h"

extern int vdog_sd_led_cpp_smoke(void);

static vdog_sd_led_t ST;

void setUp(void) { vdog_sd_led_init(&ST); }
void tearDown(void) {}

static vdog_sd_led_token_t take_sd(void)
{
    vdog_sd_led_token_t tok = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_acquire_sd(&ST, &tok));
    TEST_ASSERT_NOT_EQUAL(0u, tok);
    return tok;
}

static vdog_sd_led_token_t take_led(void)
{
    vdog_sd_led_token_t tok = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_acquire_led(&ST, &tok));
    TEST_ASSERT_NOT_EQUAL(0u, tok);
    return tok;
}

void test_init_is_free(void)
{
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&ST));
    TEST_ASSERT_EQUAL_UINT(0u, ST.handoffs);
    TEST_ASSERT_EQUAL_UINT(0u, ST.led_refusals);
    /* a zeroed instance is already a valid FREE pad */
    {
        vdog_sd_led_t zero;
        memset(&zero, 0, sizeof(zero));
        TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&zero));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
            vdog_sd_led_allow_effect(&zero, VDOG_SD_LED_EFFECT_BLINK));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(NULL));
    vdog_sd_led_init(NULL); /* must not crash                              */
}

void test_acquire_and_release_sd(void)
{
    vdog_sd_led_token_t tok = take_sd();
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_SD, vdog_sd_led_owner(&ST));
    TEST_ASSERT_EQUAL_UINT(1u, ST.handoffs);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_release(&ST, VDOG_SD_LED_SD, tok));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&ST));
}

void test_acquire_and_release_led(void)
{
    vdog_sd_led_token_t tok = take_led();
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_LED, vdog_sd_led_owner(&ST));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_release(&ST, VDOG_SD_LED_LED, tok));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&ST));
}

void test_no_preemption_either_way(void)
{
    vdog_sd_led_token_t tok = 0u;
    /* SD holds the pad: the blink path cannot take it away */
    (void)take_sd();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_OWNED, vdog_sd_led_acquire_led(&ST, &tok));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_SD, vdog_sd_led_owner(&ST));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_OWNED, vdog_sd_led_acquire_sd(&ST, &tok));
    /* an LED session holds the pad: the card side cannot start underneath */
    ST.owner = VDOG_SD_LED_FREE;
    ST.token = 0u;
    (void)take_led();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_OWNED, vdog_sd_led_acquire_sd(&ST, &tok));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_LED, vdog_sd_led_owner(&ST));
}

void test_acquire_rejects_null_and_free(void)
{
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_led_acquire_sd(NULL, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_led_acquire_sd(&ST, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_led_acquire_led(&ST, NULL));
}

void test_tokens_are_generations_not_booleans(void)
{
    vdog_sd_led_token_t a, b, c;
    a = take_sd();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_release(&ST, VDOG_SD_LED_SD, a));
    b = take_led();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_release(&ST, VDOG_SD_LED_LED, b));
    c = take_sd();
    TEST_ASSERT_TRUE(a != b && b != c && a != c);   /* fresh every acquire  */
    TEST_ASSERT_EQUAL_UINT(3u, ST.handoffs);
    TEST_ASSERT_EQUAL_UINT(3u, ST.generation);
    /* the exhausted token space stops instead of recycling */
    ST.generation = 0xFFFFFFFFu - 1u;
    ST.owner = VDOG_SD_LED_FREE;
    {
        vdog_sd_led_token_t tok = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_acquire_sd(&ST, &tok));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_release(&ST, VDOG_SD_LED_SD, tok));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_STATE,
                              vdog_sd_led_acquire_sd(&ST, &tok));
        TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&ST));
    }
}

void test_forged_and_stale_tokens_refused(void)
{
    const vdog_sd_led_token_t tok = take_sd();
    /* wrong token */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_TOKEN,
                          vdog_sd_led_release(&ST, VDOG_SD_LED_SD, tok + 1u));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_SD, vdog_sd_led_owner(&ST));
    /* token zero is never valid */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_TOKEN,
                          vdog_sd_led_release(&ST, VDOG_SD_LED_SD, 0u));
    /* right token, wrong owner identity (an LED session claiming the CS) */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_TOKEN,
                          vdog_sd_led_release(&ST, VDOG_SD_LED_LED, tok));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_SD, vdog_sd_led_owner(&ST));
    TEST_ASSERT_EQUAL_UINT(3u, ST.refused_forged);
    /* the live token still works exactly once */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_release(&ST, VDOG_SD_LED_SD, tok));
    /* replaying it is a double release, not a success */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_STATE,
                          vdog_sd_led_release(&ST, VDOG_SD_LED_SD, tok));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&ST));
    /* a stale token from a previous owner can never release a new owner */
    {
        const vdog_sd_led_token_t first = take_sd();
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_release(&ST, VDOG_SD_LED_SD, first));
        const vdog_sd_led_token_t second = take_sd();
        TEST_ASSERT_NOT_EQUAL(first, second);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_TOKEN,
                              vdog_sd_led_release(&ST, VDOG_SD_LED_SD, first));
        TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_SD, vdog_sd_led_owner(&ST));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_release(&ST, VDOG_SD_LED_SD, second));
    }
}

void test_release_of_unowned_pad(void)
{
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_STATE,
                          vdog_sd_led_release(&ST, VDOG_SD_LED_SD, 42u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_STATE,
                          vdog_sd_led_release(&ST, VDOG_SD_LED_LED, 42u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_led_release(NULL, VDOG_SD_LED_SD, 1u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_led_release(&ST, VDOG_SD_LED_FREE, 1u));
}

void test_allow_effect_matrix(void)
{
    const vdog_sd_led_effect_t effects[] = {
        VDOG_SD_LED_EFFECT_BLINK, VDOG_SD_LED_EFFECT_HEARTBEAT,
        VDOG_SD_LED_EFFECT_PWM, VDOG_SD_LED_EFFECT_DIRECT
    };
    size_t i;
    /* FREE: every effect may proceed */
    for (i = 0u; i < sizeof(effects) / sizeof(effects[0]); ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_allow_effect(&ST, effects[i]));
    }
    /* SD owns the CS: EVERY effect is refused, unconditionally */
    const vdog_sd_led_token_t sd = take_sd();
    for (i = 0u; i < sizeof(effects) / sizeof(effects[0]); ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_REFUSE,
                              vdog_sd_led_allow_effect(&ST, effects[i]));
    }
    TEST_ASSERT_EQUAL_UINT(4u, ST.led_refusals);      /* the refusal is measured */
    /* releasing the CS hands the pad back, and the LED's own session may
     * then drive it */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_release(&ST, VDOG_SD_LED_SD, sd));
    (void)take_led();
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_led_allow_effect(&ST, VDOG_SD_LED_EFFECT_HEARTBEAT));
    /* out-of-range enumerators are argument errors, not "allowed" */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_led_allow_effect(&ST, (vdog_sd_led_effect_t)-1));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_led_allow_effect(&ST, VDOG_SD_LED_EFFECT_COUNT));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sd_led_allow_effect(NULL, VDOG_SD_LED_EFFECT_BLINK));
}

void test_pad_survives_repeated_handoffs(void)
{
    unsigned i;
    for (i = 0u; i < 64u; ++i) {
        const vdog_sd_led_token_t sd_tok = take_sd();
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_REFUSE,
            vdog_sd_led_allow_effect(&ST, VDOG_SD_LED_EFFECT_BLINK));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_release(&ST, VDOG_SD_LED_SD, sd_tok));
        const vdog_sd_led_token_t led_tok = take_led();
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
            vdog_sd_led_allow_effect(&ST, VDOG_SD_LED_EFFECT_PWM));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_sd_led_release(&ST, VDOG_SD_LED_LED, led_tok));
    }
    TEST_ASSERT_EQUAL_UINT(128u, ST.handoffs);
    TEST_ASSERT_EQUAL_UINT(64u, ST.led_refusals);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&ST));
}

void test_pad_is_just_gpio21(void)
{
    /* The model owns exactly one pad, and it is the aliased one from
     * hardware/prototype-a/pin-map.csv. */
    TEST_ASSERT_EQUAL_UINT(21u, (unsigned)VDOG_SD_LED_GPIO);
}

void test_cpp_smoke_linkage(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_sd_led_cpp_smoke());
}

#define ALL_SD_LED_TESTS()                                                      \
    RUN_TEST(test_init_is_free);                                                \
    RUN_TEST(test_acquire_and_release_sd);                                      \
    RUN_TEST(test_acquire_and_release_led);                                     \
    RUN_TEST(test_no_preemption_either_way);                                    \
    RUN_TEST(test_acquire_rejects_null_and_free);                               \
    RUN_TEST(test_tokens_are_generations_not_booleans);                         \
    RUN_TEST(test_forged_and_stale_tokens_refused);                             \
    RUN_TEST(test_release_of_unowned_pad);                                      \
    RUN_TEST(test_allow_effect_matrix);                                         \
    RUN_TEST(test_pad_survives_repeated_handoffs);                              \
    RUN_TEST(test_pad_is_just_gpio21);                                          \
    RUN_TEST(test_cpp_smoke_linkage);

#ifdef CONFIG_IDF_TARGET_ESP32S3
void app_main(void)
{
    UNITY_BEGIN();
    ALL_SD_LED_TESTS()
    UNITY_END();
}
#else
int main(void)
{
    UNITY_BEGIN();
    ALL_SD_LED_TESTS()
    return UNITY_END();
}
#endif
