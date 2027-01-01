#ifndef ESP_PLATFORM

#include <string.h>

#include "unity.h"

#include "vdog_indication.h"

typedef struct {
    int begin_rc;
    uint32_t begin_calls;
    uint32_t writes;
    uint32_t end_calls;
    uint32_t last_token;
    int last_level;
    int levels[32];
    uint32_t level_count;
    vdog_sd_led_t *pad; /* A-11: real ownership when wired */
} fake_led_t;

static int fake_led_begin(void *ctx, vdog_sd_led_effect_t effect,
                          uint32_t *out_token)
{
    fake_led_t *f = (fake_led_t *)ctx;
    int rc;
    f->begin_calls += 1u;
    if (f->pad != NULL) {
        /* Query the real pad: SD ownership refuses the effect. */
        rc = vdog_sd_led_begin_effect(f->pad, effect, out_token);
        if (rc == VDOG_OK) {
            f->last_token = *out_token;
        }
        return rc;
    }
    if (f->begin_rc != 0) {
        return f->begin_rc;
    }
    *out_token = 42u;
    f->last_token = 42u;
    return VDOG_OK;
}

static int fake_led_write(void *ctx, uint32_t token, int level)
{
    fake_led_t *f = (fake_led_t *)ctx;
    f->writes += 1u;
    f->last_token = token;
    f->last_level = level;
    if (f->level_count < 32u) {
        f->levels[f->level_count++] = level;
    }
    return VDOG_OK;
}

static int fake_led_end(void *ctx, uint32_t token)
{
    fake_led_t *f = (fake_led_t *)ctx;
    int rc = VDOG_OK;
    f->end_calls += 1u;
    if (f->pad != NULL) {
        rc = vdog_sd_led_end_effect(f->pad, token);
    }
    return rc;
}

typedef struct {
    uint8_t level;
    uint64_t now_us;
    int rc;
    uint32_t calls;
} fake_button_t;

static int fake_button_poll(void *ctx, uint8_t *level, uint64_t *now_us)
{
    fake_button_t *f = (fake_button_t *)ctx;
    f->calls += 1u;
    if (f->rc != 0) {
        return f->rc;
    }
    *level = f->level;
    *now_us = f->now_us;
    return VDOG_OK;
}

static void make_ind(vdog_indication_t *ind, fake_led_t *led,
                     fake_button_t *btn)
{
    vdog_led_adapter_t la;
    vdog_button_adapter_t ba;

    memset(led, 0, sizeof(*led));
    memset(btn, 0, sizeof(*btn));
    btn->level = 0; /* Active-high: released is the resting level. */
    la.begin_effect = fake_led_begin;
    la.pad_write = fake_led_write;
    la.end_effect = fake_led_end;
    la.ctx = led;
    ba.poll = fake_button_poll;
    ba.ctx = btn;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_indication_init(
                               ind, &la, &ba, VDOG_IND_DEBOUNCE_DEFAULT_US,
                               VDOG_IND_LONG_PRESS_DEFAULT_US));
}

static vdog_sup_snapshot_t snap_for(uint8_t state, uint32_t persisted)
{
    vdog_sup_snapshot_t s;
    memset(&s, 0, sizeof(s));
    s.state = state;
    s.persisted = persisted;
    return s;
}

void test_ind_h1_every_state_has_distinct_pattern(void)
{
    vdog_sup_snapshot_t s;

    s = snap_for(SUP_BOOTING, 0);
    TEST_ASSERT_EQUAL_INT(VDOG_IND_BOOT_DOUBLE,
                          vdog_indication_pattern_for(&s));
    s = snap_for(SUP_RECOVERING, 0);
    TEST_ASSERT_EQUAL_INT(VDOG_IND_RECOVER_SLOW,
                          vdog_indication_pattern_for(&s));
    s = snap_for(SUP_RECORDING, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_IND_RECORD_HEARTBEAT,
                          vdog_indication_pattern_for(&s));
    s = snap_for(SUP_STORAGE_FAULT, 0);
    TEST_ASSERT_EQUAL_INT(VDOG_IND_STORAGE_TRIPLE,
                          vdog_indication_pattern_for(&s));
    s = snap_for(SUP_CAM_FAULT, 0);
    TEST_ASSERT_EQUAL_INT(VDOG_IND_CAM_QUAD,
                          vdog_indication_pattern_for(&s));
    s = snap_for(SUP_STORAGE_FULL, 0);
    TEST_ASSERT_EQUAL_INT(VDOG_IND_FULL_TRIPLE_LONG,
                          vdog_indication_pattern_for(&s));
    s = snap_for(SUP_SHUTTING_DOWN, 0);
    TEST_ASSERT_EQUAL_INT(VDOG_IND_SHUTDOWN_SINGLE,
                          vdog_indication_pattern_for(&s));
    s = snap_for(SUP_FAULT, 0);
    TEST_ASSERT_EQUAL_INT(VDOG_IND_FAULT_FIVE,
                          vdog_indication_pattern_for(&s));
}

void test_ind_h2_unpersisted_recording_is_off(void)
{
    vdog_sup_snapshot_t s = snap_for(SUP_RECORDING, 0);

    TEST_ASSERT_EQUAL_INT(VDOG_IND_OFF, vdog_indication_pattern_for(&s));
}

void test_ind_h3_update_recomputes_each_tick(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_sup_snapshot_t s = snap_for(SUP_RECORDING, 0);

    make_ind(&ind, &led, &btn);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_indication_update(&ind, &s));
    TEST_ASSERT_EQUAL_UINT32(0, led.begin_calls);
    s = snap_for(SUP_RECORDING, 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_indication_update(&ind, &s));
    TEST_ASSERT_EQUAL_UINT32(1, led.begin_calls);
    TEST_ASSERT_EQUAL_UINT32(1, led.writes);
    TEST_ASSERT_EQUAL_UINT32(1, led.end_calls);
}

void test_ind_h4_begin_refusal_suppresses(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_sup_snapshot_t s = snap_for(SUP_STORAGE_FAULT, 0);

    make_ind(&ind, &led, &btn);
    led.begin_rc = VDOG_ERR_SD_LED_REFUSE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_REFUSE,
                          vdog_indication_update(&ind, &s));
    TEST_ASSERT_EQUAL_UINT32(0, led.writes);
    TEST_ASSERT_EQUAL_UINT64(1, ind.suppressed_count);
}

void test_ind_h5_sd_owned_pad_suppresses_write(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_sup_snapshot_t s = snap_for(SUP_RECORDING, 1);
    vdog_sd_led_t pad;
    vdog_sd_led_token_t sd_token = 0;

    vdog_sd_led_init(&pad);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_acquire_sd(&pad, &sd_token));
    make_ind(&ind, &led, &btn);
    /* A-11: no hardcoded begin_rc - the fake queries &pad and
     * the SD-owned pad refuses the effect itself. */
    led.pad = &pad;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_REFUSE,
                          vdog_indication_update(&ind, &s));
    TEST_ASSERT_EQUAL_UINT32(0, led.writes);
    TEST_ASSERT_EQUAL_UINT64(1, ind.suppressed_count);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_SD, vdog_sd_led_owner(&pad));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_led_release(&pad, VDOG_SD_LED_SD,
                                              sd_token));
}

void test_ind_h6_no_direct_acquire_led(void)
{
    /* Grep gate in Sec. 9.6 covers the source; here pin
     * that update only ever uses the adapter bracket. */
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_sup_snapshot_t s = snap_for(SUP_BOOTING, 0);

    make_ind(&ind, &led, &btn);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_indication_update(&ind, &s));
    TEST_ASSERT_EQUAL_UINT32(1, led.begin_calls);
    TEST_ASSERT_EQUAL_UINT32(1, led.end_calls);
}

void test_ind_h7_bracket_is_per_write(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_sup_snapshot_t s = snap_for(SUP_BOOTING, 0);

    make_ind(&ind, &led, &btn);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_indication_update(&ind, &s));
    TEST_ASSERT_EQUAL_UINT32(1, led.begin_calls);
    TEST_ASSERT_EQUAL_UINT32(1, led.writes);
    TEST_ASSERT_EQUAL_UINT32(1, led.end_calls);
}

static void press_at(vdog_indication_t *ind, fake_button_t *btn,
                     uint8_t level, uint64_t now, vdog_gesture_t *out)
{
    btn->level = level;
    btn->now_us = now;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_indication_poll_button(ind, out));
}

void test_ind_i1_bounce_yields_no_event(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_gesture_t g = VDOG_GESTURE_NONE;

    make_ind(&ind, &led, &btn);
    press_at(&ind, &btn, 1, 1000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
    press_at(&ind, &btn, 0, 2000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
}

void test_ind_i2_short_press_on_release(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_gesture_t g = VDOG_GESTURE_NONE;

    make_ind(&ind, &led, &btn);
    press_at(&ind, &btn, 1, 1000ull, &g);
    press_at(&ind, &btn, 1, 30000ull, &g);
    press_at(&ind, &btn, 0, 40000ull, &g);
    press_at(&ind, &btn, 0, 70000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_SHORT, g);
}

void test_ind_i3_long_press_once(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_gesture_t g = VDOG_GESTURE_NONE;

    make_ind(&ind, &led, &btn);
    press_at(&ind, &btn, 1, 1000ull, &g);
    press_at(&ind, &btn, 1, 30000ull, &g);
    press_at(&ind, &btn, 1, 1100000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_LONG, g);
    press_at(&ind, &btn, 1, 1200000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
}

void test_ind_i4_no_pin_claim(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_gesture_t g = VDOG_GESTURE_NONE;

    make_ind(&ind, &led, &btn);
    press_at(&ind, &btn, 0, 1000ull, &g);
    TEST_ASSERT_EQUAL_UINT32(1, btn.calls);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
}

void test_ind_i5_release_after_long_is_release(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_gesture_t g = VDOG_GESTURE_NONE;

    make_ind(&ind, &led, &btn);
    press_at(&ind, &btn, 1, 1000ull, &g);
    press_at(&ind, &btn, 1, 30000ull, &g);
    press_at(&ind, &btn, 1, 1100000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_LONG, g);
    press_at(&ind, &btn, 0, 1200000ull, &g);
    press_at(&ind, &btn, 0, 1300000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_RELEASE, g);
}

void test_ind_i6_invalid_config_and_non_monotonic(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_led_adapter_t la;
    vdog_button_adapter_t ba;
    vdog_gesture_t g = VDOG_GESTURE_NONE;

    memset(&led, 0, sizeof(led));
    memset(&btn, 0, sizeof(btn));
    la.begin_effect = fake_led_begin;
    la.pad_write = fake_led_write;
    la.end_effect = fake_led_end;
    la.ctx = &led;
    ba.poll = fake_button_poll;
    ba.ctx = &btn;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INDICATION,
                          vdog_indication_init(&ind, &la, &ba, 0ull,
                                               1000000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INDICATION,
                          vdog_indication_init(&ind, &la, &ba, 20000ull,
                                               20000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_indication_init(
                               &ind, &la, &ba, 20000ull, 1000000ull));
    btn.level = 0;
    btn.now_us = 5000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_indication_poll_button(&ind, &g));
    btn.now_us = 4000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_INDICATION,
                          vdog_indication_poll_button(&ind, &g));
}

static void update_at(vdog_indication_t *ind, fake_led_t *led,
                      uint8_t state, uint32_t persisted, uint64_t ms)
{
    vdog_sup_snapshot_t s = snap_for(state, persisted);
    s.uptime_ms = ms;
    (void)led;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_indication_update(ind, &s));
}

void test_ind_r1_fault_five_waveform(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    uint32_t i;

    make_ind(&ind, &led, &btn);
    update_at(&ind, &led, SUP_FAULT, 0, 0ull);
    update_at(&ind, &led, SUP_FAULT, 0, 150ull);
    update_at(&ind, &led, SUP_FAULT, 0, 250ull);
    update_at(&ind, &led, SUP_FAULT, 0, 350ull);
    update_at(&ind, &led, SUP_FAULT, 0, 450ull);
    update_at(&ind, &led, SUP_FAULT, 0, 550ull);
    update_at(&ind, &led, SUP_FAULT, 0, 650ull);
    update_at(&ind, &led, SUP_FAULT, 0, 750ull);
    update_at(&ind, &led, SUP_FAULT, 0, 850ull);
    update_at(&ind, &led, SUP_FAULT, 0, 950ull);
    TEST_ASSERT_EQUAL_UINT32(10, led.level_count);
    for (i = 0u; i < 10u; ++i) {
        TEST_ASSERT_EQUAL_INT(i % 2u == 0u ? 1 : 0, led.levels[i]);
    }
}

void test_ind_r1_shutdown_pulse_is_finite_and_off_writes(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;

    make_ind(&ind, &led, &btn);
    update_at(&ind, &led, SUP_SHUTTING_DOWN, 0, 1000ull);
    TEST_ASSERT_EQUAL_UINT32(1, led.level_count);
    TEST_ASSERT_EQUAL_INT(1, led.levels[0]);
    update_at(&ind, &led, SUP_SHUTTING_DOWN, 0, 1150ull);
    TEST_ASSERT_EQUAL_UINT32(1, led.level_count);
    update_at(&ind, &led, SUP_SHUTTING_DOWN, 0, 1250ull);
    TEST_ASSERT_EQUAL_UINT32(2, led.level_count);
    TEST_ASSERT_EQUAL_INT(0, led.levels[1]);
    update_at(&ind, &led, SUP_SHUTTING_DOWN, 0, 3000ull);
    TEST_ASSERT_EQUAL_UINT32(2, led.level_count);
    update_at(&ind, &led, SUP_RECORDING, 0, 3100ull);
    TEST_ASSERT_EQUAL_UINT32(2, led.level_count);
}

void test_ind_r1_distinct_counts_and_cadences(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;

    make_ind(&ind, &led, &btn);
    update_at(&ind, &led, SUP_BOOTING, 0, 0ull);
    update_at(&ind, &led, SUP_BOOTING, 0, 150ull);
    update_at(&ind, &led, SUP_BOOTING, 0, 250ull);
    update_at(&ind, &led, SUP_BOOTING, 0, 350ull);
    TEST_ASSERT_EQUAL_UINT32(4, led.level_count);
    TEST_ASSERT_EQUAL_INT(1, led.levels[0]);
    TEST_ASSERT_EQUAL_INT(0, led.levels[1]);
    TEST_ASSERT_EQUAL_INT(1, led.levels[2]);
    TEST_ASSERT_EQUAL_INT(0, led.levels[3]);
    make_ind(&ind, &led, &btn);
    update_at(&ind, &led, SUP_RECOVERING, 0, 0ull);
    update_at(&ind, &led, SUP_RECOVERING, 0, 250ull);
    update_at(&ind, &led, SUP_RECOVERING, 0, 1100ull);
    TEST_ASSERT_EQUAL_UINT32(3, led.level_count);
    TEST_ASSERT_EQUAL_INT(1, led.levels[0]);
    TEST_ASSERT_EQUAL_INT(0, led.levels[1]);
    TEST_ASSERT_EQUAL_INT(1, led.levels[2]);
}

void test_ind_r1_interrupted_press_candidate_resets(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_gesture_t g = VDOG_GESTURE_NONE;

    make_ind(&ind, &led, &btn);
    press_at(&ind, &btn, 1, 0ull, &g);
    press_at(&ind, &btn, 0, 1000ull, &g);
    press_at(&ind, &btn, 1, 2000ull, &g);
    /* Stale deadline (0 + 20000) has passed but the
     * restarted deadline (2000 + 20000) has not: the
     * stale timestamp must not accept the press. */
    press_at(&ind, &btn, 1, 21000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
    TEST_ASSERT_EQUAL_UINT8(0, ind.accepted_level);
    TEST_ASSERT_EQUAL_UINT8(0, ind.pressed);
    press_at(&ind, &btn, 1, 21999ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
    TEST_ASSERT_EQUAL_UINT8(0, ind.accepted_level);
    TEST_ASSERT_EQUAL_UINT8(0, ind.pressed);
    /* Restarted deadline reached: accept exactly now. */
    press_at(&ind, &btn, 1, 22000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
    TEST_ASSERT_EQUAL_UINT8(1, ind.accepted_level);
    TEST_ASSERT_EQUAL_UINT8(1, ind.pressed);
    press_at(&ind, &btn, 0, 40000ull, &g);
    press_at(&ind, &btn, 0, 70000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_SHORT, g);
}

void test_ind_r1_interrupted_release_candidate_resets(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_gesture_t g = VDOG_GESTURE_NONE;

    make_ind(&ind, &led, &btn);
    press_at(&ind, &btn, 1, 1000ull, &g);
    press_at(&ind, &btn, 1, 30000ull, &g);
    press_at(&ind, &btn, 0, 40000ull, &g);
    press_at(&ind, &btn, 1, 41000ull, &g);
    press_at(&ind, &btn, 0, 50000ull, &g);
    /* Stale deadline (40000 + 20000) has passed but
     * the restarted deadline (50000 + 20000) has not:
     * the stale timestamp must not accept the release. */
    press_at(&ind, &btn, 0, 61000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
    TEST_ASSERT_EQUAL_UINT8(1, ind.accepted_level);
    TEST_ASSERT_EQUAL_UINT8(1, ind.pressed);
    press_at(&ind, &btn, 0, 69999ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
    TEST_ASSERT_EQUAL_UINT8(1, ind.accepted_level);
    TEST_ASSERT_EQUAL_UINT8(1, ind.pressed);
    /* Restarted deadline reached: release exactly now. */
    press_at(&ind, &btn, 0, 70000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_SHORT, g);
    TEST_ASSERT_EQUAL_UINT8(0, ind.accepted_level);
    TEST_ASSERT_EQUAL_UINT8(0, ind.pressed);
}

void test_ind_r2_sparse_release_below_long_is_short(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_gesture_t g = VDOG_GESTURE_NONE;

    make_ind(&ind, &led, &btn);
    press_at(&ind, &btn, 1, 1000ull, &g);
    press_at(&ind, &btn, 1, 30000ull, &g);
    TEST_ASSERT_EQUAL_UINT8(1, ind.pressed);
    /* No intermediate poll: release candidate, then
     * acceptance at elapsed 999999 (< 1000000). */
    press_at(&ind, &btn, 0, 1009999ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
    press_at(&ind, &btn, 0, 1029999ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_SHORT, g);
    press_at(&ind, &btn, 0, 1039999ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
}

void test_ind_r2_sparse_release_at_long_is_long(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_gesture_t g = VDOG_GESTURE_NONE;

    make_ind(&ind, &led, &btn);
    press_at(&ind, &btn, 1, 1000ull, &g);
    press_at(&ind, &btn, 1, 30000ull, &g);
    press_at(&ind, &btn, 0, 1010000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
    press_at(&ind, &btn, 0, 1030000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_LONG, g);
    press_at(&ind, &btn, 0, 1040000ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
}

void test_ind_r2_sparse_release_above_long_is_long(void)
{
    vdog_indication_t ind;
    fake_led_t led;
    fake_button_t btn;
    vdog_gesture_t g = VDOG_GESTURE_NONE;

    make_ind(&ind, &led, &btn);
    press_at(&ind, &btn, 1, 1000ull, &g);
    press_at(&ind, &btn, 1, 30000ull, &g);
    press_at(&ind, &btn, 0, 1010001ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
    press_at(&ind, &btn, 0, 1030001ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_LONG, g);
    press_at(&ind, &btn, 0, 1040001ull, &g);
    TEST_ASSERT_EQUAL_INT(VDOG_GESTURE_NONE, g);
}

#endif /* ESP_PLATFORM */
