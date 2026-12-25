#ifndef FAKE_SUPERVISOR_IDF_H
#define FAKE_SUPERVISOR_IDF_H

#ifndef ESP_PLATFORM

#include <stdint.h>

/* Scripted entropy/GPIO doubles for the supervisor
 * adapter suite. Log entries: 1 = bootloader_random_enable,
 * 2 = esp_fill_random, 3 = bootloader_random_disable. */
#define SUP_IDF_LOG_ENABLE 1
#define SUP_IDF_LOG_FILL 2
#define SUP_IDF_LOG_DISABLE 3

extern int sup_idf_log[16];
extern uint32_t sup_idf_log_len;
extern uint8_t sup_idf_entropy_bytes[16];
extern uint32_t sup_idf_gpio_set_level_calls;
extern uint32_t sup_idf_gpio_last_level;
extern uint32_t sup_idf_gpio_last_pin;
extern int sup_idf_gpio_level_value;

void sup_idf_reset(void);
void sup_idf_set_entropy_bytes(const uint8_t bytes[16]);

#endif /* ESP_PLATFORM */
#endif /* FAKE_SUPERVISOR_IDF_H */
