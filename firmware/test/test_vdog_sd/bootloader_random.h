/* Host stub of the pinned ESP-IDF v6.1.0
 * bootloader_random.h face (components/bootloader_support/
 * include/bootloader_random.h): the entropy-source
 * bracket used when RF is off. EMPTY under
 * ESP_PLATFORM so the real header is used. */
#ifndef VDOG_HOST_STUB_BOOTLOADER_RANDOM_H
#define VDOG_HOST_STUB_BOOTLOADER_RANDOM_H
#ifndef ESP_PLATFORM

void bootloader_random_enable(void);
void bootloader_random_disable(void);
#endif /* ESP_PLATFORM */
#endif /* VDOG_HOST_STUB_BOOTLOADER_RANDOM_H */
