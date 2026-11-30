/* Host stub of the fatfs component's diskio.h (package 1.4 Part A, review
 * 1.4 R3-2). The adapter asks which drive THIS mount attempt will take —
 * the pinned ff_diskio_get_drive is the same call mount_prepare_mem uses,
 * which is what makes cleanup safely attributable. Host-only. */
#ifndef VDOG_HOST_STUB_DISKIO_H
#define VDOG_HOST_STUB_DISKIO_H
#ifndef ESP_PLATFORM
#include <stdint.h>
#include "esp_err.h"
#include "ff.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t ff_diskio_get_drive(BYTE *out_pdrv);

#ifdef __cplusplus
}
#endif
#endif /* !ESP_PLATFORM */
#endif /* VDOG_HOST_STUB_DISKIO_H */
