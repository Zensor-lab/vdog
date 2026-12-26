#ifndef VDOG_HOST_STUB_ESP_HEAP_CAPS_SD_H
#define VDOG_HOST_STUB_ESP_HEAP_CAPS_SD_H
#ifndef ESP_PLATFORM
#include <stddef.h>
#include <stdint.h>
#define MALLOC_CAP_INTERNAL (1u << 10)
#define MALLOC_CAP_SPIRAM (1u << 11)
uint32_t heap_caps_get_free_size(size_t cap);
uint32_t heap_caps_get_minimum_free_size(size_t cap);
uint32_t heap_caps_get_largest_free_block(size_t cap);
#endif
#endif
