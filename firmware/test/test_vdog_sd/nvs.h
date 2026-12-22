/*
 * Host-build stub of the PINNED IDF v6.1.0 nvs.h face used by the
 * settings adapter (plan docs/plans/1.9-assignment.md §7.2, B3): the
 * types, the constants §7 names, and the real nvs_* prototypes, so
 * components/vdog_sd/vdog_settings_idf.c compiles and links into the
 * NATIVE test binary against nvs_stub.c and is exercised on the host,
 * not modeled. Codes carry the pinned values (0x1100 family, nvs.h
 * line refs as §7.2 cites); the pinned header has NO aggregate
 * full-space code - only the three §7.2 names exist - and the
 * banned word appears nowhere in the diff (§9.6 greps it to zero).
 * Under ESP_PLATFORM the WHOLE content compiles out, so the embedded
 * compile-only battery never shadows the real IDF header (V2-B1).
 */
#ifndef VDOG_HOST_STUB_NVS_H
#define VDOG_HOST_STUB_NVS_H

#ifndef ESP_PLATFORM /* target always uses the real IDF header */

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Pinned nvs.h error family (nvs.h:29-:42 as §7.2 cites). */
#define ESP_ERR_NVS_BASE                0x1100
#define ESP_ERR_NVS_NOT_FOUND           (ESP_ERR_NVS_BASE + 0x01)
#define ESP_ERR_NVS_TYPE_MISMATCH       (ESP_ERR_NVS_BASE + 0x02)
#define ESP_ERR_NVS_READ_ONLY           (ESP_ERR_NVS_BASE + 0x03)
#define ESP_ERR_NVS_NOT_ENOUGH_SPACE    (ESP_ERR_NVS_BASE + 0x04) /* :33 */
#define ESP_ERR_NVS_INVALID_NAME        (ESP_ERR_NVS_BASE + 0x05)
#define ESP_ERR_NVS_INVALID_HANDLE      (ESP_ERR_NVS_BASE + 0x06)
#define ESP_ERR_NVS_REMOVE_FAILED       (ESP_ERR_NVS_BASE + 0x07)
#define ESP_ERR_NVS_KEY_TOO_LONG        (ESP_ERR_NVS_BASE + 0x08)
#define ESP_ERR_NVS_PAGE_FULL           (ESP_ERR_NVS_BASE + 0x09)
#define ESP_ERR_NVS_INVALID_STATE       (ESP_ERR_NVS_BASE + 0x0A)
#define ESP_ERR_NVS_INVALID_LENGTH      (ESP_ERR_NVS_BASE + 0x0B) /* :40 */
#define ESP_ERR_NVS_NO_FREE_PAGES       (ESP_ERR_NVS_BASE + 0x0C) /* :41 */
#define ESP_ERR_NVS_VALUE_TOO_LONG      (ESP_ERR_NVS_BASE + 0x0D) /* :42 */
#define ESP_ERR_NVS_NOT_INITIALIZED     (ESP_ERR_NVS_BASE + 0x0E) /* :29 */

/* Pinned name limits (nvs.h:60-61, both 16). */
#define NVS_KEY_NAME_MAX_SIZE 16
#define NVS_NS_NAME_MAX_SIZE  16

typedef uint32_t nvs_handle_t;

typedef enum {
    NVS_READONLY = 0,
    NVS_READWRITE = 1
} nvs_open_mode_t;

esp_err_t nvs_open(const char *namespace_name, nvs_open_mode_t open_mode,
                   nvs_handle_t *out_handle);
esp_err_t nvs_get_str(nvs_handle_t handle, const char *key, char *out_value,
                      size_t *length);
esp_err_t nvs_set_str(nvs_handle_t handle, const char *key,
                      const char *value);
esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key);
esp_err_t nvs_commit(nvs_handle_t handle);
void nvs_close(nvs_handle_t handle);

#endif /* !ESP_PLATFORM */
#endif /* VDOG_HOST_STUB_NVS_H */
