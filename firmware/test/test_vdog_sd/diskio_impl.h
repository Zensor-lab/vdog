/* Host stub of the fatfs component's diskio/diskio_impl.h (review 1.4
 * R2-1). Same macro shape as the pinned header: unregistering a drive is
 * registering it with a NULL implementation. Host-only. */
#ifndef VDOG_HOST_STUB_DISKIO_IMPL_H
#define VDOG_HOST_STUB_DISKIO_IMPL_H
#ifndef ESP_PLATFORM
#include "ff.h"

#ifdef __cplusplus
extern "C" {
#endif

void ff_diskio_register(BYTE pdrv, const void *impl);
#define ff_diskio_unregister(pdrv_) ff_diskio_register((pdrv_), NULL)

#ifdef __cplusplus
}
#endif
#endif /* !ESP_PLATFORM */
#endif /* VDOG_HOST_STUB_DISKIO_IMPL_H */
