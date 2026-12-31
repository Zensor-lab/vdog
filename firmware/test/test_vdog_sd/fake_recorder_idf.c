#ifndef ESP_PLATFORM
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "fake_recorder_idf.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "../../components/vdog_camera/vdog_camera_idf.h"
#include "esp_heap_caps.h"

fr_idf_state_t FR_IDF;
int fr_sem_fail_next_count;
void fr_sem_fail_next(int n) { fr_sem_fail_next_count = n; }
int fr_cap_fail_next_count;
int fr_cap_fail_delay_count;
void *fr_cap_mutex_handle;
void fr_cap_fail_next(int n) { fr_cap_fail_next_count = n; }
void fr_cap_fail_delay(int n) { fr_cap_fail_delay_count = n; }
void fr_cap_mutex_set(void *h) { fr_cap_mutex_handle = h; }

void fr_idf_reset(void)
{
    memset(&FR_IDF, 0, sizeof(FR_IDF));
    FR_IDF.psram_free = 4000000u;
    FR_IDF.psram_free_min = 1000000u;
    FR_IDF.int_free = 200000u;
    FR_IDF.int_free_min = 150000u;
    FR_IDF.psram_largest = 3000000u;
    FR_IDF.int_largest = 180000u;
    FR_IDF.queue_send_rc = 1;
    fr_sem_fail_next_count = 0;
    fr_cap_fail_next_count = 0;
    fr_cap_fail_delay_count = 0;
    fr_cap_mutex_handle = NULL;
}

/* FreeRTOS stubs: record, never run task bodies. */
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name,
                       uint32_t stack_depth, void *param, uint32_t prio,
                       TaskHandle_t *out)
{
    unsigned i = (unsigned)FR_IDF.task_create_calls;
    if (i < 4u) { FR_IDF.last_fn[i] = (void *)fn; }
    if (i < 4u) {
        FR_IDF.last_prio[i] = prio;
        FR_IDF.last_stack[i] = stack_depth;
        FR_IDF.last_param[i] = param;
        if (name != NULL) {
            strncpy(FR_IDF.last_name[i], name, sizeof(FR_IDF.last_name[i]) - 1u);
        }
    }
    FR_IDF.task_create_calls++;
    if (FR_IDF.task_fail_at != 0 &&
        FR_IDF.task_create_calls == FR_IDF.task_fail_at) {
        return pdFALSE;
    }
    if (out != NULL) {
        *out = (TaskHandle_t)((uintptr_t)0x1000u *
                              (uintptr_t)(FR_IDF.task_create_calls));
        if (FR_IDF.task_create_calls <= 4) {
            FR_IDF.created_handle[FR_IDF.task_create_calls - 1] = *out;
        }
    }
    if (FR_IDF.run_task_on_create && fn != NULL && param != NULL) {
        /* Schedule the task up to its host barrier exactly once:
         * the entry subscribes to the TWDT, one writer/producer
         * step runs (host_task_stop_after_one), then it stops. */
        fn(param);
    }
    return pdTRUE;
}

void vTaskDelete(TaskHandle_t task)
{
    FR_IDF.task_delete_calls++;
    FR_IDF.last_deleted_task = task;
    FR_IDF.event_seq += 1u;
    FR_IDF.task_delete_seq = FR_IDF.event_seq;
}

void vTaskDelay(TickType_t ticks)
{
    (void)ticks;
}

uint32_t uxTaskStackHighWaterMark(TaskHandle_t task, uint32_t *idle)
{
    (void)task;
    (void)idle;
    return 1000u;
}

typedef struct {
    uint32_t depth;
    size_t item_size;
    void *items[8];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
} fr_queue_t;

QueueHandle_t xQueueCreate(uint32_t depth, size_t item_size)
{
    fr_queue_t *q = (fr_queue_t *)calloc(1u, sizeof(*q));
    if (q == NULL) {
        return NULL;
    }
    q->depth = depth;
    q->item_size = item_size;
    FR_IDF.queue_create_calls++;
    return (QueueHandle_t)q;
}

BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t timeout)
{
    fr_queue_t *qq = (fr_queue_t *)q;
    (void)timeout;
    FR_IDF.queue_send_calls++;
    if (qq == NULL || FR_IDF.queue_send_rc != 1 ||
        qq->count >= qq->depth || qq->count >= 8u) {
        return pdFALSE;
    }
    qq->items[qq->tail] = malloc(qq->item_size);
    if (qq->items[qq->tail] == NULL) {
        return pdFALSE;
    }
    memcpy(qq->items[qq->tail], item, qq->item_size);
    qq->tail = (qq->tail + 1u) % 8u;
    qq->count++;
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t timeout)
{
    fr_queue_t *qq = (fr_queue_t *)q;
    (void)timeout;
    if (qq == NULL || qq->count == 0u) {
        return pdFALSE;
    }
    memcpy(item, qq->items[qq->head], qq->item_size);
    free(qq->items[qq->head]);
    qq->items[qq->head] = NULL;
    qq->head = (qq->head + 1u) % 8u;
    qq->count--;
    return pdTRUE;
}

BaseType_t xTaskNotifyGive(TaskHandle_t task)
{
    (void)task;
    FR_IDF.notify_calls++;
    return pdTRUE;
}

uint32_t ulTaskNotifyTake(BaseType_t clear_on_exit, TickType_t ticks_to_wait)
{
    (void)clear_on_exit;
    FR_IDF.notify_take_calls++;
    FR_IDF.last_notify_wait = ticks_to_wait;
    return 0u;
}

esp_err_t esp_task_wdt_add(void *task)
{
    (void)task;
    FR_IDF.wdt_add_calls++;
    return 0;
}

esp_err_t esp_task_wdt_delete(void *task)
{
    FR_IDF.wdt_delete_calls++;
    FR_IDF.last_wdt_deleted = task;
    FR_IDF.event_seq += 1u;
    FR_IDF.wdt_delete_seq = FR_IDF.event_seq;
    return 0;
}

esp_err_t esp_task_wdt_reset(void)
{
    if (FR_IDF.wdt_reset_calls < (int)(sizeof(FR_IDF.wdt_reset_times) /
                                       sizeof(FR_IDF.wdt_reset_times[0]))) {
        FR_IDF.wdt_reset_times[FR_IDF.wdt_reset_calls] =
            FR_IDF.wdt_clock_us;
    }
    FR_IDF.wdt_reset_calls++;
    return 0;
}

uint32_t heap_caps_get_free_size(size_t cap)
{
    FR_IDF.heap_calls++;
    return (cap == MALLOC_CAP_SPIRAM) ? FR_IDF.psram_free : FR_IDF.int_free;
}

uint32_t heap_caps_get_minimum_free_size(size_t cap)
{
    return (cap == MALLOC_CAP_SPIRAM) ? FR_IDF.psram_free_min
                                      : FR_IDF.int_free_min;
}

uint32_t heap_caps_get_largest_free_block(size_t cap)
{
    return (cap == MALLOC_CAP_SPIRAM) ? FR_IDF.psram_largest
                                      : FR_IDF.int_largest;
}

esp_err_t nvs_flash_init(void)
{
    FR_IDF.nvs_init_calls++;
    return FR_IDF.nvs_init_rc;
}

esp_err_t esp_read_mac(uint8_t mac[6], int type)
{
    (void)type;
    FR_IDF.mac_calls++;
    mac[0] = 0x11; mac[1] = 0x22; mac[2] = 0x33;
    mac[3] = 0x44; mac[4] = 0x55; mac[5] = 0x66;
    return 0;
}

/* Camera adapter stubs (not linked into this suite otherwise). */
int vdog_camera_init_once(vdog_camera_handle_t *h,
                          const vdog_sensor_config_t *config,
                          const vdog_capture_pin_map_t *map,
                          uint8_t queue_capacity,
                          uint32_t jpeg_quality)
{
    (void)config; (void)map;
    FR_IDF.camera_init_once_calls++;
    FR_IDF.camera_last_quality = jpeg_quality;
    FR_IDF.camera_last_queue = queue_capacity;
    /* Lifecycle model: re-init while started (driver still owned,
     * capture-only shutdown) is VDOG_ERR_CAMERA_OWNED (-52). */
    if (FR_IDF.camera_state == 2) {
        if (h != NULL) { h->driver_ready = 1u; }
        return VDOG_ERR_CAMERA_OWNED;
    }
    if (FR_IDF.camera_init_once_rc != 0) {
        FR_IDF.camera_state = 0;
        if (h != NULL) { h->driver_ready = 0u; }
        return FR_IDF.camera_init_once_rc;
    }
    FR_IDF.camera_state = 1;
    if (h != NULL) { h->driver_ready = 1u; }
    return VDOG_OK;
}

int vdog_camera_probe_identity(vdog_camera_handle_t *h,
                               vdog_sensor_id_t *out, int *compare_out)
{
    (void)h; (void)out; (void)compare_out;
    FR_IDF.camera_probe_calls++;
    return FR_IDF.camera_probe_rc;
}

int vdog_camera_start(vdog_camera_handle_t *h)
{
    (void)h;
    FR_IDF.camera_start_calls++;
    if (FR_IDF.camera_start_rc != 0) {
        return FR_IDF.camera_start_rc;
    }
    if (FR_IDF.camera_state == 0) {
        return VDOG_ERR_CAPTURE_SHUTDOWN; /* -40: start after shutdown */
    }
    FR_IDF.camera_state = 2;
    return VDOG_OK;
}

int vdog_camera_step(vdog_camera_handle_t *h)
{
    (void)h;
    FR_IDF.camera_step_calls++;
    return 0;
}

int vdog_camera_pop(vdog_camera_handle_t *h, vdog_capture_frame_t *out)
{
    (void)h; (void)out;
    return -43;
}

int vdog_camera_release(vdog_camera_handle_t *h,
                        const vdog_capture_frame_t *frame)
{
    (void)h; (void)frame;
    return 0;
}

int vdog_camera_shutdown(vdog_camera_handle_t *h)
{
    (void)h;
    FR_IDF.camera_shutdown_calls++;
    FR_IDF.camera_state = 0; /* full deinit: re-init/start recover */
    return 0;
}

int vdog_camera_metrics(const vdog_camera_handle_t *h,
                        vdog_capture_metrics_t *out)
{
    (void)h;
    if (out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->frames_dropped = FR_IDF.camera_frames_dropped;
    return 0;
}

void vdog_camera_heap_facts(const vdog_camera_handle_t *h,
                            uint32_t *psram_free, uint32_t *psram_free_min,
                            uint32_t *int_free, uint32_t *int_free_min)
{
    (void)h;
    if (psram_free != NULL) {
        *psram_free = FR_IDF.psram_free;
    }
    if (psram_free_min != NULL) {
        *psram_free_min = FR_IDF.psram_free_min;
    }
    if (int_free != NULL) {
        *int_free = FR_IDF.int_free;
    }
    if (int_free_min != NULL) {
        *int_free_min = FR_IDF.int_free_min;
    }
}

void vdog_camera_heap_largest_free(const vdog_camera_handle_t *h,
                                   uint32_t *psram_largest_free,
                                   uint32_t *int_largest_free)
{
    (void)h;
    if (psram_largest_free != NULL) {
        *psram_largest_free = FR_IDF.psram_largest;
    }
    if (int_largest_free != NULL) {
        *int_largest_free = FR_IDF.int_largest;
    }
}
#endif
