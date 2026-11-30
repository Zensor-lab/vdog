/* Host stub of the fatfs component's diskio_sdmmc.h (package 1.4 Part A,
 * review 1.4 R2-1). The adapter asks the diskio layer WHICH drive its own
 * card pointer is bound to — the pinned API (ff_diskio_get_pdrv_card,
 * 0xff when unbound) is what makes rollback tracking possible without
 * scanning other volumes' health. Host-only. */
#ifndef VDOG_HOST_STUB_DISKIO_SDMMC_H
#define VDOG_HOST_STUB_DISKIO_SDMMC_H
#ifndef ESP_PLATFORM
#include "ff.h"
#include "sdmmc_cmd.h"

#ifdef __cplusplus
extern "C" {
#endif

void ff_diskio_register_sdmmc(unsigned char pdrv, sdmmc_card_t *card);
BYTE ff_diskio_get_pdrv_card(const sdmmc_card_t *card);
BYTE ff_diskio_get_pdrv_cnt_card(const sdmmc_card_t *card);

#ifdef __cplusplus
}
#endif
#endif /* !ESP_PLATFORM */
#endif /* VDOG_HOST_STUB_DISKIO_SDMMC_H */
