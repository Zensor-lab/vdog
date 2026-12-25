/*
 * vdog_supervisor_idf - Stage 1.10 target adapter (plan
 * Sec. 6.6). Target-side only: implements the portable
 * supervisor's time, entropy, power, button, and LED
 * faces on the pinned ESP-IDF v6.1.0 stack. Holds no
 * policy. Never calls nvs_flash_init() (Stage 1.12
 * owns it); firmware/src/main.c is untouched.
 *
 * Exactly two file-scope words live in the .c file: a
 * bound flag and the vdog_sd_idf_t * handle.
 */
#ifndef VDOG_SUPERVISOR_IDF_H
#define VDOG_SUPERVISOR_IDF_H

#include <stdint.h>

#include "vdog_sd_idf.h"
#include "vdog_supervisor.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef VDOG_OK
#define VDOG_OK 0
#endif
#ifndef VDOG_ERR_INVALID_ARG
#define VDOG_ERR_INVALID_ARG (-1)
#endif
#ifndef VDOG_ERR_SUP_STATE
#define VDOG_ERR_SUP_STATE (-170)
#endif
#ifndef VDOG_ERR_SUP_BOOT_ID
#define VDOG_ERR_SUP_BOOT_ID (-176)
#endif

/* Bind the adapter to the live SD adapter handle that
 * owns GPIO21 arbitration. NULL handle -> invalid arg.
 * Returns VDOG_OK on bind. */
int vdog_supervisor_idf_bind(vdog_sd_idf_t *sd_idf);

/* Hook face: esp_timer_get_time(); < 0 maps to
 * VDOG_ERR_SUP_STATE with *out untouched. */
int vdog_supervisor_idf_now_us(void *ctx, uint64_t *out);

/* Hook face: bracketed bootloader_random_enable() +
 * esp_fill_random(out, 16) + bootloader_random_disable().
 * All-zero 16 bytes -> VDOG_ERR_SUP_BOOT_ID. */
int vdog_supervisor_idf_entropy(void *ctx, uint8_t out[16]);

/* Hook face: absent power sample (has_mv = 0,
 * has_external = 0, calibrated = 0). Never calls an
 * ADC API. */
int vdog_supervisor_idf_power_sample(void *ctx,
                                     vdog_power_sample_t *out);

/* Button face: unbound in Part A - returns level 0
 * (active-high released/inactive) and makes no GPIO
 * call. Any GPIO inversion lives in a Stage 2.2 pin
 * adapter, never in this face. */
int vdog_supervisor_idf_button_poll(void *ctx, uint8_t *level,
                                    uint64_t *now_us);

/* LED adapter faces for vdog_led_adapter_t. All pad
 * traffic routes through vdog_sd_idf_led_effect_begin /
 * _end. Polarity (active-low) lives in pad_write only. */
int vdog_supervisor_idf_led_begin(void *ctx,
                                  vdog_sd_led_effect_t effect,
                                  uint32_t *out_token);
int vdog_supervisor_idf_led_write(void *ctx, uint32_t token,
                                  int level);
int vdog_supervisor_idf_led_end(void *ctx, uint32_t token);

#ifndef ESP_PLATFORM
/* Host-only test isolation: clears the two static words. */
void vdog_supervisor_idf_host_reset(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* VDOG_SUPERVISOR_IDF_H */
