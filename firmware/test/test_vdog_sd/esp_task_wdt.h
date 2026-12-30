#ifndef VDOG_HOST_STUB_ESP_TASK_WDT_H
#define VDOG_HOST_STUB_ESP_TASK_WDT_H
#ifndef ESP_PLATFORM
#include "esp_err.h"
esp_err_t esp_task_wdt_add(void *task);
esp_err_t esp_task_wdt_delete(void *task);
esp_err_t esp_task_wdt_reset(void);
#endif
#endif
