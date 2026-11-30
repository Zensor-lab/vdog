/* Host-build stub of driver/spi_master.h (package 1.4 Part A): exactly the
 * surface the SD adapter uses, never used by any boot path. */
#ifndef VDOG_HOST_STUB_SPI_MASTER_H
#define VDOG_HOST_STUB_SPI_MASTER_H
#ifndef ESP_PLATFORM
#include <stdint.h>
#include "esp_err.h"

typedef enum { SPI1_HOST = 0, SPI2_HOST, SPI3_HOST } spi_host_device_t;
typedef int gpio_num_t;
#define GPIO_NUM_NC (-1)

typedef enum { SPI_DMA_CH_AUTO = 1 } spi_dma_chan_t;

typedef struct {
    gpio_num_t mosi_io_num;
    gpio_num_t miso_io_num;
    gpio_num_t sclk_io_num;
    gpio_num_t quadwp_io_num;
    gpio_num_t quadhd_io_num;
    int max_transfer_sz;
} spi_bus_config_t;

esp_err_t spi_bus_initialize(spi_host_device_t host_id,
                             const spi_bus_config_t *bus_config,
                             spi_dma_chan_t dma_chan);
esp_err_t spi_bus_free(spi_host_device_t host_id);
#endif
#endif
