#ifndef VDOG_HOST_STUB_ESP_MAC_H
#define VDOG_HOST_STUB_ESP_MAC_H
#ifndef ESP_PLATFORM
#include <stdint.h>
#include "esp_err.h"
#define ESP_MAC_BASE 0
esp_err_t esp_read_mac(uint8_t mac[6], int type);
#endif
#endif
