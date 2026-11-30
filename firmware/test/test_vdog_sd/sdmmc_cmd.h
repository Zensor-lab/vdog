/* Host-build stub of sdmmc_cmd.h (package 1.4 Part A): card types + the
 * raw card entry points the adapter's RAW half uses. Mirrors the pinned
 * field types (uint32 ocr, char cid.name[8], int csd.capacity, size_t
 * sector arguments). NO raw write entry point is exposed: the adapter has
 * no way to write a sector even here. */
#ifndef VDOG_HOST_STUB_SDMMC_CMD_H
#define VDOG_HOST_STUB_SDMMC_CMD_H
#ifndef ESP_PLATFORM
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "driver/sdspi_host.h"
#include "esp_err.h"

typedef struct {
    int mfg_id;
    int oem_id;
    char name[8];
    int revision;
    int serial;
    int date;
} sdmmc_cid_t;

typedef struct {
    int csd_ver;
    int mmc_ver;
    int capacity;
    int sector_size;
    int read_block_len;
    int card_command_class;
    int tr_speed;
} sdmmc_csd_t;

typedef struct {
    sdmmc_host_t host;
    uint32_t ocr;
    sdmmc_cid_t cid;
    sdmmc_csd_t csd;
    int bus_width;
    int timing;
    bool is_initialized;
} sdmmc_card_t;

esp_err_t sdmmc_get_status(sdmmc_card_t *card); /* pinned sdmmc_cmd.h:51  */
esp_err_t sdmmc_card_init(const sdmmc_host_t *host, sdmmc_card_t *out_card);
esp_err_t sdmmc_read_sectors(sdmmc_card_t *card, void *dst,
                             size_t start_sector, size_t sector_count);
#endif
#endif
