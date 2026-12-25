#ifndef ESP_PLATFORM

#include "fake_supervisor_idf.h"

#include <stddef.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_err.h"

int sup_idf_log[16];
uint32_t sup_idf_log_len;
uint8_t sup_idf_entropy_bytes[16];
uint32_t sup_idf_gpio_set_level_calls;
uint32_t sup_idf_gpio_last_level;
uint32_t sup_idf_gpio_last_pin;
int sup_idf_gpio_level_value;

static void sup_idf_log_push(int entry)
{
    if (sup_idf_log_len < 16u) {
        sup_idf_log[sup_idf_log_len++] = entry;
    }
}

void sup_idf_reset(void)
{
    uint32_t i;
    memset(sup_idf_log, 0, sizeof(sup_idf_log));
    sup_idf_log_len = 0;
    sup_idf_gpio_set_level_calls = 0;
    sup_idf_gpio_last_level = 0;
    sup_idf_gpio_last_pin = 0;
    sup_idf_gpio_level_value = 0;
    for (i = 0u; i < 16u; ++i) {
        sup_idf_entropy_bytes[i] = (uint8_t)(0x21u + i * 0x11u);
    }
}

void sup_idf_set_entropy_bytes(const uint8_t bytes[16])
{
    memcpy(sup_idf_entropy_bytes, bytes, 16);
}

void bootloader_random_enable(void)
{
    sup_idf_log_push(SUP_IDF_LOG_ENABLE);
}

void bootloader_random_disable(void)
{
    sup_idf_log_push(SUP_IDF_LOG_DISABLE);
}

uint32_t esp_random(void)
{
    return 0x12345678u;
}

void esp_fill_random(void *buf, size_t len)
{
    size_t i;

    sup_idf_log_push(SUP_IDF_LOG_FILL);
    if (len > 16u) {
        len = 16u;
    }
    for (i = 0u; i < len; ++i) {
        ((uint8_t *)buf)[i] = sup_idf_entropy_bytes[i];
    }
}

esp_err_t gpio_set_level(gpio_num_t gpio_num, uint32_t level)
{
    sup_idf_gpio_set_level_calls += 1u;
    sup_idf_gpio_last_pin = (uint32_t)gpio_num;
    sup_idf_gpio_last_level = level;
    return 0;
}

int gpio_get_level(gpio_num_t gpio_num)
{
    (void)gpio_num;
    return sup_idf_gpio_level_value;
}

#endif /* ESP_PLATFORM */
