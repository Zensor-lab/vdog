/*
 * Host-build stub of esp_heap_caps.h (package 1.3 Part A, reviewer round 4).
 * Only the two queries the adapter's allocator facts / heap facts use.
 */
#ifndef VDOG_HOST_STUB_ESP_HEAP_CAPS_H
#define VDOG_HOST_STUB_ESP_HEAP_CAPS_H

#ifndef ESP_PLATFORM   /* target always uses the real IDF header */

#include <stddef.h>
#include <stdint.h>

#define MALLOC_CAP_INTERNAL  (1u << 10)
#define MALLOC_CAP_SPIRAM    (1u << 11)

uint32_t heap_caps_get_free_size(size_t cap);
uint32_t heap_caps_get_minimum_free_size(size_t cap);
uint32_t heap_caps_get_largest_free_block(size_t cap);

#endif /* !ESP_PLATFORM */

#endif /* VDOG_HOST_STUB_ESP_HEAP_CAPS_H */
