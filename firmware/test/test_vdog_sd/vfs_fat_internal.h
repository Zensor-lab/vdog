/* Host-build stub of the pinned IDF split-mount pair (fatfs/vfs/
 * vfs_fat_internal.h, package 1.4 Part A, plan v2 F2): the adapter mounts a
 * filesystem on an ALREADY-PROBED card, which is what lets the portable
 * core classify the card from raw reads BEFORE any mount happens. */
#ifndef VDOG_HOST_STUB_VFS_FAT_INTERNAL_H
#define VDOG_HOST_STUB_VFS_FAT_INTERNAL_H
#ifndef ESP_PLATFORM
#include <stdint.h>
#include "esp_err.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "sdmmc_cmd.h"

/* Mirrors the pinned struct in fatfs/vfs/vfs_fat_internal.h: the mounted
 * volume context the adapter reads its REAL drive number + FATFS object
 * from (raw f_* calls need "<pdrv>:" paths, never "/"). */
typedef struct {
    uint8_t pdrv;             /* Drive number that is mounted               */
    esp_vfs_fat_mount_config_t mount_config;
    FATFS *fs;                /* Registered volume object                   */
    sdmmc_card_t *card;       /* Card info                                  */
    char *base_path;          /* VFS base path the volume was registered at */
} vfs_fat_sd_ctx_t;

esp_err_t esp_vfs_fat_mount_initialized(sdmmc_card_t *card,
                                        const char *base_path,
                                        const esp_vfs_fat_mount_config_t *cfg);
vfs_fat_sd_ctx_t *get_vfs_fat_get_sd_ctx(const sdmmc_card_t *card);
#endif
#endif
