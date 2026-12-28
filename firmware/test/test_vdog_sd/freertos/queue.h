#ifndef VDOG_HOST_STUB_QUEUE_H
#define VDOG_HOST_STUB_QUEUE_H
#ifndef ESP_PLATFORM
#include <stddef.h>
#include "FreeRTOS.h"
typedef void *QueueHandle_t;
QueueHandle_t xQueueCreate(uint32_t depth, size_t item_size);
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t timeout);
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t timeout);
#endif
#endif
