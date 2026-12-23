/* Host stub of the pinned ESP-IDF v6.1.0 esp_random.h
 * face (components/esp_hw_support/include/esp_random.h):
 * esp_fill_random is void (no short-fill face). EMPTY
 * under ESP_PLATFORM so the real header is used. */
#ifndef VDOG_HOST_STUB_ESP_RANDOM_H
#define VDOG_HOST_STUB_ESP_RANDOM_H
#ifndef ESP_PLATFORM
#include <stddef.h>
#include <stdint.h>

uint32_t esp_random(void);
void esp_fill_random(void *buf, size_t len);
#endif /* ESP_PLATFORM */
#endif /* VDOG_HOST_STUB_ESP_RANDOM_H */
