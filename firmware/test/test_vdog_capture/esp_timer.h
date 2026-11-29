/*
 * Host-build stub of esp_timer.h (package 1.3 Part A, reviewer round 4).
 * Only the timestamp fallback clock the adapter uses.
 */
#ifndef VDOG_HOST_STUB_ESP_TIMER_H
#define VDOG_HOST_STUB_ESP_TIMER_H

#ifndef ESP_PLATFORM   /* target always uses the real IDF header */

#include <stdint.h>

int64_t esp_timer_get_time(void);

#endif /* !ESP_PLATFORM */

#endif /* VDOG_HOST_STUB_ESP_TIMER_H */
