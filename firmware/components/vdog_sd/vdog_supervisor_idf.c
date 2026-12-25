/*
 * vdog_supervisor_idf implementation (plan Sec. 6.6).
 * Exactly two file-scope words: s_bound and s_sd_idf.
 * No policy, no nvs_flash_init(), no GPIO0 claim.
 */
#include "vdog_supervisor_idf.h"

#include <string.h>

#ifdef ESP_PLATFORM
#include "bootloader_random.h"
#include "driver/gpio.h"
#include "esp_random.h"
#include "esp_timer.h"
#else
#include "bootloader_random.h"
#include "driver/gpio.h"
#include "esp_random.h"
#include "esp_timer.h"
#endif

static int s_bound;
static vdog_sd_idf_t *s_sd_idf;

int vdog_supervisor_idf_bind(vdog_sd_idf_t *sd_idf)
{
    if (sd_idf == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    s_sd_idf = sd_idf;
    s_bound = 1;
    return VDOG_OK;
}

int vdog_supervisor_idf_now_us(void *ctx, uint64_t *out)
{
    int64_t v;

    (void)ctx;
    if (out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    v = esp_timer_get_time();
    if (v < 0) {
        return VDOG_ERR_SUP_STATE;
    }
    *out = (uint64_t)v;
    return VDOG_OK;
}

int vdog_supervisor_idf_entropy(void *ctx, uint8_t out[16])
{
    uint32_t i;

    (void)ctx;
    if (out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    bootloader_random_enable();
    esp_fill_random(out, 16);
    bootloader_random_disable();
    for (i = 0u; i < 16u; ++i) {
        if (out[i] != 0u) {
            return VDOG_OK;
        }
    }
    return VDOG_ERR_SUP_BOOT_ID;
}

int vdog_supervisor_idf_power_sample(void *ctx, vdog_power_sample_t *out)
{
    (void)ctx;
    if (out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    return VDOG_OK;
}

int vdog_supervisor_idf_button_poll(void *ctx, uint8_t *level,
                                    uint64_t *now_us)
{
    (void)ctx;
    if (level == NULL || now_us == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (vdog_supervisor_idf_now_us(NULL, now_us) != VDOG_OK) {
        return VDOG_ERR_SUP_STATE;
    }
    *level = 0;
    return VDOG_OK;
}

int vdog_supervisor_idf_led_begin(void *ctx,
                                  vdog_sd_led_effect_t effect,
                                  uint32_t *out_token)
{
    (void)ctx;
    if (!s_bound || s_sd_idf == NULL || out_token == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    return vdog_sd_idf_led_effect_begin(s_sd_idf, effect, out_token);
}

int vdog_supervisor_idf_led_write(void *ctx, uint32_t token, int level)
{
    (void)ctx;
    (void)token;
    if (!s_bound || s_sd_idf == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Active-low USER_LED (fold-in 5): logical level 1
     * (on) drives the pad low, logical 0 drives it high.
     * Polarity lives only in this callback. */
    (void)gpio_set_level(VDOG_SD_LED_GPIO, level ? 0u : 1u);
    return VDOG_OK;
}

int vdog_supervisor_idf_led_end(void *ctx, uint32_t token)
{
    (void)ctx;
    if (!s_bound || s_sd_idf == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    return vdog_sd_idf_led_effect_end(s_sd_idf, token);
}

#ifndef ESP_PLATFORM
void vdog_supervisor_idf_host_reset(void)
{
    s_bound = 0;
    s_sd_idf = NULL;
}
#endif
