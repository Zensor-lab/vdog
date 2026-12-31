#ifndef FAKE_RECORDER_IDF_H
#define FAKE_RECORDER_IDF_H
#ifndef ESP_PLATFORM
#include <stdint.h>
typedef struct {
    int task_create_calls;
    int task_fail_at; /* 1-based call index to fail; 0 = never */
    int run_task_on_create; /* run fn once on successful create */
    int wdt_delete_calls;
    void *last_wdt_deleted;
    int task_delete_calls;
    void *last_deleted_task;
    void *created_handle[4];
    unsigned event_seq; /* monotonic order stamp for wdt/task deletes */
    unsigned wdt_delete_seq;
    unsigned task_delete_seq;
    uint32_t last_prio[4];
    uint32_t last_stack[4];
    char last_name[4][16];
    void *last_param[4];
    void *last_fn[4]; /* retained task entry points (Round 3 H8) */
    int camera_state; /* 0 uninit, 1 inited, 2 started */
    int wdt_add_calls;
    int wdt_reset_calls;
    /* R1-01 host instrumentation: fake-clock value recorded at
     * each esp_task_wdt_reset() (wdt_clock_us is the single
     * source the test's timer override returns), so a test can
     * measure the maximum inter-feed interval. */
    uint64_t wdt_clock_us;
    uint64_t wdt_reset_times[128];
    int heap_calls;
    uint32_t psram_free;
    uint32_t psram_free_min;
    uint32_t int_free;
    uint32_t int_free_min;
    uint32_t psram_largest;
    uint32_t int_largest;
    int nvs_init_calls;
    int nvs_init_rc;
    int mac_calls;
    int camera_init_once_calls;
    int camera_init_once_rc;
    uint32_t camera_last_quality;
    uint8_t camera_last_queue;
    int camera_probe_calls;
    int camera_probe_rc;
    int camera_start_calls;
    int camera_start_rc;
    int camera_step_calls;
    int camera_shutdown_calls;
    int notify_calls;
    int notify_take_calls;
    uint32_t last_notify_wait;
    uint64_t camera_frames_dropped;
    int queue_create_calls;
    int queue_send_calls;
    int queue_send_rc; /* 1 => pdTRUE */
    int mutex_create_calls;
} fr_idf_state_t;
extern fr_idf_state_t FR_IDF;
void fr_idf_reset(void);
/* Make the next n semaphore takes (any mutex) fail deterministically. */
void fr_sem_fail_next(int n);
/* Make the next n takes of only the capture mutex fail. */
void fr_cap_fail_next(int n);
/* Let the next n successful capture-mutex takes pass, then fail
 * the following fr_cap_fail_next() takes. */
void fr_cap_fail_delay(int n);
void fr_cap_mutex_set(void *h);
#endif
#endif
