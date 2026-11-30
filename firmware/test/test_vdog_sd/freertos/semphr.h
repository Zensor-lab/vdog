/* Host-build stub of freertos/semphr.h (package 1.4 Part A, review R1-5).
 * The real adapter serializes the shared SPI CS pad with a FreeRTOS
 * mutex; the host test build is single-threaded, so this models exactly
 * the API with a plain counter — take/give never block, counts are
 * observable for leak assertions. Host-only. */
#ifndef VDOG_HOST_STUB_SEMPHR_H
#define VDOG_HOST_STUB_SEMPHR_H
#ifndef ESP_PLATFORM
#include <stdint.h>
#include <stdlib.h>

typedef void *SemaphoreHandle_t;
typedef int BaseType_t;
#define pdTRUE  1
#define pdFALSE 0
#define portMAX_DELAY ((unsigned)0xFFFFFFFFu)

typedef struct {
    int held;   /* 1 while taken; observable by tests for leak checks      */
    int takes;  /* lifetime counters                                       */
    int gives;
} stub_semaphore_t;

#ifdef __cplusplus
extern "C" {
#endif

static inline SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    stub_semaphore_t *s = (stub_semaphore_t *)calloc(1u, sizeof(*s));
    return (SemaphoreHandle_t)s;
}

static inline BaseType_t xSemaphoreTake(SemaphoreHandle_t h, unsigned t)
{
    stub_semaphore_t *s = (stub_semaphore_t *)h;
    (void)t;
    if (s == NULL) {
        return pdFALSE;
    }
    s->held = 1;
    s->takes++;
    return pdTRUE;
}

static inline BaseType_t xSemaphoreGive(SemaphoreHandle_t h)
{
    stub_semaphore_t *s = (stub_semaphore_t *)h;
    if (s == NULL || s->held == 0) {
        return pdFALSE;
    }
    s->held = 0;
    s->gives++;
    return pdTRUE;
}

void vdog_sd_stub_pad_lock_stats(int *held, int *takes, int *gives);

#ifdef __cplusplus
}
#endif
#endif /* !ESP_PLATFORM */
#endif /* VDOG_HOST_STUB_SEMPHR_H */
