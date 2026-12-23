/* Host-build stub of driver/gpio.h (package 1.4 Part A): only the CS
 * pull-mode call the adapter makes. Values mirror the pinned gpio_types.h
 * so a host script can assert WHICH pull was requested. */
#ifndef VDOG_HOST_STUB_GPIO_H
#define VDOG_HOST_STUB_GPIO_H
#ifndef ESP_PLATFORM
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/spi_master.h" /* gpio_num_t                                 */

typedef enum {
    GPIO_PULLDOWN_ONLY = 1,
    GPIO_PULLUP_ONLY = 2,
    GPIO_PULLUP_DOWN = 3
} gpio_pullup_t;

esp_err_t gpio_set_pull_mode(gpio_num_t gpio, gpio_pullup_t pull);
esp_err_t gpio_set_level(gpio_num_t gpio_num, uint32_t level);
int gpio_get_level(gpio_num_t gpio_num);
#endif
#endif
