/* Host-build stub of esp_timer.h (package 1.4 Part A): the monotonic
 * microsecond clock the adapter feeds to the portable core. */
#ifndef VDOG_HOST_STUB_ESP_TIMER_H
#define VDOG_HOST_STUB_ESP_TIMER_H
#ifndef ESP_PLATFORM
#include <stdint.h>
int64_t esp_timer_get_time(void);
#endif
#endif
