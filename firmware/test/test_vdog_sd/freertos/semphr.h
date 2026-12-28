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
#include "../fake_sd.h" /* scripted mutex-creation OOM (R2-2)          */

typedef void *SemaphoreHandle_t;
typedef int BaseType_t;
#define pdTRUE  1
#define pdFALSE 0
#ifndef portMAX_DELAY
#define portMAX_DELAY ((unsigned)0xFFFFFFFFu)
#endif

typedef struct {
    int held;   /* nesting depth of the owner; 0 = free. The real target
                 * lock is a RECURSIVE mutex (lifecycle wrappers nest with
                 * the raw bring-up), so the model counts depth (R2-2).   */
    int takes;  /* lifetime counters                                       */
    int gives;
} stub_semaphore_t;

#ifdef __cplusplus
extern "C" {
#endif

/* The host build is single-threaded: "same holder" is always true, so a
 * recursive take is a depth bump and never blocks. Give pops one level;
 * the lock frees at depth 0. Mirrors xSemaphoreCreateRecursiveMutex /
 * TakeRecursive / GiveRecursive on the target. */
static inline SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void)
{
    stub_semaphore_t *s;
    if (FAKE_SD.mutex_create_fail) {
        return NULL; /* scripted OOM: lifecycle steps must REFUSE (R2-2)   */
    }
    s = (stub_semaphore_t *)calloc(1u, sizeof(*s));
    return (stub_semaphore_t *)s ? (SemaphoreHandle_t)s : NULL;
}

/* Injectable deterministic timeouts (Round 3 H8): defined in
 * fake_recorder_idf.c; fr_sem_fail_next(n) makes the next n takes
 * return pdFALSE without touching held depth. */
extern int fr_sem_fail_next_count;
/* Capture-mutex-only failures (Round 4 B2): defined in
 * fake_recorder_idf.c. fr_cap_mutex_handle identifies the adapter's
 * capture mutex; the next fr_cap_fail_next_count takes of ONLY that
 * handle fail, leaving the telemetry mutex unaffected. */
extern int fr_cap_fail_next_count;
extern int fr_cap_fail_delay_count;
extern void *fr_cap_mutex_handle;

static inline BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t h,
                                                 unsigned t)
{
    stub_semaphore_t *s = (stub_semaphore_t *)h;
    (void)t;
    if (s == NULL) {
        return pdFALSE;
    }
    if (fr_cap_mutex_handle != NULL && (void *)h == fr_cap_mutex_handle &&
        fr_cap_fail_delay_count > 0) {
        fr_cap_fail_delay_count--;
    } else if (fr_cap_fail_next_count > 0 && fr_cap_mutex_handle != NULL &&
               (void *)h == fr_cap_mutex_handle) {
        fr_cap_fail_next_count--;
        return pdFALSE;
    }
    if (fr_sem_fail_next_count > 0) {
        fr_sem_fail_next_count--;
        return pdFALSE;
    }
    s->held++;
    s->takes++;
    return pdTRUE;
}

static inline BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t h)
{
    stub_semaphore_t *s = (stub_semaphore_t *)h;
    if (s == NULL || s->held == 0) {
        return pdFALSE;
    }
    s->held--;
    s->gives++;
    return pdTRUE;
}

/* Non-recursive spellings kept as thin aliases so no other host call site
 * breaks while the adapter's pad lock migrates to the recursive API.     */
static inline SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    return xSemaphoreCreateRecursiveMutex();
}

static inline BaseType_t xSemaphoreTake(SemaphoreHandle_t h, unsigned t)
{
    return xSemaphoreTakeRecursive(h, t);
}

static inline BaseType_t xSemaphoreGive(SemaphoreHandle_t h)
{
    return xSemaphoreGiveRecursive(h);
}

void vdog_sd_stub_pad_lock_stats(int *held, int *takes, int *gives);

#ifdef __cplusplus
}
#endif
#endif /* !ESP_PLATFORM */
#endif /* VDOG_HOST_STUB_SEMPHR_H */
