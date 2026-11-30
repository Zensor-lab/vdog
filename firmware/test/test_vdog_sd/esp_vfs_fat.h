/* Host-build stub of esp_vfs_fat.h (package 1.4 Part A): the mount-config
 * type and the VFS entry points the adapter's FILESYSTEM half uses. There
 * is deliberately no f_mkfs / esp_vfs_fat_sdcard_format here: the host
 * mirror of the driver stack has no format entry point at all, so the
 * "never formats" invariant is mechanical on both sides of the boundary. */
#ifndef VDOG_HOST_STUB_ESP_VFS_FAT_H
#define VDOG_HOST_STUB_ESP_VFS_FAT_H
#ifndef ESP_PLATFORM
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdmmc_cmd.h"

typedef struct {
    bool format_if_mount_failed;
    int max_files;
    size_t allocation_unit_size;      /* pinned type: size_t                */
    bool disk_status_check_enable;    /* pinned: query medium before ops    */
} esp_vfs_fat_mount_config_t;

esp_err_t esp_vfs_fat_info(const char *base_path, uint64_t *out_total_bytes,
                           uint64_t *out_free_bytes);
esp_err_t esp_vfs_fat_unregister_path(const char *base_path);
esp_err_t esp_vfs_fat_sdcard_unmount(const char *base_path,
                                     sdmmc_card_t *card);
#endif
#endif
