/* Host-build stub of driver/sdspi_host.h (package 1.4 Part A): the SD-over-
 * SPI device surface the adapter's RAW half uses. Field names and the
 * default-config macro mirror the pinned IDF header. */
#ifndef VDOG_HOST_STUB_SDSPI_HOST_H
#define VDOG_HOST_STUB_SDSPI_HOST_H
#ifndef ESP_PLATFORM
#include <stdbool.h>
#include "driver/spi_master.h"
#include "esp_err.h"

typedef int sdspi_dev_handle_t;

typedef struct {
    spi_host_device_t host_id;
    gpio_num_t gpio_cs;
    gpio_num_t gpio_cd;
    gpio_num_t gpio_wp;
    gpio_num_t gpio_int;
    bool gpio_wp_polarity;
    bool gpio_cd_polarity;
} sdspi_device_config_t;

#define SDSPI_DEVICE_CONFIG_DEFAULT() \
    { .host_id = SPI2_HOST, .gpio_cs = GPIO_NUM_NC, .gpio_cd = GPIO_NUM_NC, \
      .gpio_wp = GPIO_NUM_NC, .gpio_int = GPIO_NUM_NC, \
      .gpio_wp_polarity = false, .gpio_cd_polarity = false }

/* Mirrors the pinned sdmmc_host_t (sdmmc/sd_protocol_types.h) fields the
 * SD SPI path carries, and the pinned SDSPI_HOST_DEFAULT() STARTING point:
 * the SDK default clock is 20 MHz — the adapter must explicitly apply its
 * CONFIGURED value, and the host suite asserts what card_init received. */
typedef struct {
    uint32_t flags;
    uint32_t ocr;
    uint32_t max_freq_khz;
    float io_voltage;
    int slot;
} sdmmc_host_t;

#define SDSPI_HOST_DEFAULT() \
    { .flags = 0x000F0300u, .ocr = 0x40000000u, .max_freq_khz = 20000u, \
      .io_voltage = 3.3f, .slot = -1 }

esp_err_t sdspi_host_init(void);
esp_err_t sdspi_host_init_device(const sdspi_device_config_t *slot_config,
                                 sdspi_dev_handle_t *out_handle);
esp_err_t sdspi_host_remove_device(sdspi_dev_handle_t handle);
esp_err_t sdspi_host_deinit(void);
#endif
#endif
