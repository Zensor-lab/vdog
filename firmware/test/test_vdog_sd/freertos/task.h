#ifndef VDOG_HOST_STUB_TASK_H
#define VDOG_HOST_STUB_TASK_H
#ifndef ESP_PLATFORM
#include "FreeRTOS.h"
typedef void (*TaskFunction_t)(void *);
typedef void *TaskHandle_t;
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name,
                       uint32_t stack_depth, void *param, uint32_t prio,
                       TaskHandle_t *out);
void vTaskDelay(TickType_t ticks);
void vTaskDelete(TaskHandle_t task);
uint32_t uxTaskStackHighWaterMark(TaskHandle_t task, uint32_t *idle);
BaseType_t xTaskNotifyGive(TaskHandle_t task);
uint32_t ulTaskNotifyTake(BaseType_t clear_on_exit, TickType_t ticks_to_wait);
#endif
#endif
