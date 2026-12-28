#ifndef VDOG_HOST_STUB_NVS_FLASH_H
#define VDOG_HOST_STUB_NVS_FLASH_H
#ifndef ESP_PLATFORM
#include "esp_err.h"
esp_err_t nvs_flash_init(void);
#endif
#endif
