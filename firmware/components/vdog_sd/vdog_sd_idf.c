/*
 * vdog ESP-IDF SD adapter (package 1.4, plan A3). See vdog_sd_idf.h.
 * Zero policy here: the portable core (core/vdog_sd.c) decides everything;
 * this file only translates the vtable onto the pinned IDF stack with the
 * reviewed CONFIGURED values, and keeps the raw-card path strictly apart
 * from the filesystem path (plan v2 F2).
 *
 * No format call exists in this file: the mount config pins
 * format_if_mount_failed = false (host-asserted), and neither f_mkfs nor
 * the filesystem formatting helper is ever referenced. The raw half only
 * READS sectors.
 */
#include "vdog_sd_idf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "sdmmc_cmd.h"
#include "vfs_fat_internal.h" /* pinned IDF 6.1 split: mount on a probed card */

/* One physical SD socket on this board: one process-wide driver context
 * (mirrors the single frame-source precedent from 1.3). */
typedef struct {
    sdmmc_card_t *card;          /* raw card (non-NULL after probe)        */
    sdspi_dev_handle_t slot;     /* SPI device attach handle               */
    uint8_t bus_inited;          /* spi_bus_initialize outstanding         */
    uint8_t host_inited;         /* sdspi_host_init outstanding            */
    uint8_t slot_inited;         /* sdspi_host_init_device outstanding     */
    uint8_t mounted;             /* esp_vfs_fat_mount_initialized ok       */
} vdog_sd_hw_t;

static vdog_sd_hw_t s_hw;
static vdog_sd_idf_diag_t s_diag;

typedef struct {
    FIL file;
    uint8_t used;
    uint32_t gen;                /* file ids are (slot+1, generation)     */
} vdog_sd_file_slot_t;

static vdog_sd_file_slot_t s_files[VDOG_SD_IDF_MAX_FILES];

/* ---- CONFIGURED profile (pin-map.csv rows; Part B measures the pads) --- */

static const vdog_sd_pin_map_t s_configured_pins = {
    7u, 8u, 9u, 21u /* SCK, MISO, MOSI, CS — the reviewed Sense SD map    */
};

int vdog_sd_idf_setup(vdog_sd_idf_t *a)
{
    vdog_sd_config_t cfg;
    int rc;

    if (a == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (a->setup_done != 0u) {
        return VDOG_ERR_SD_STATE; /* a second setup would discard the live
                                   * mount/probe/GPIO21-token state        */
    }
    memset(&cfg, 0, sizeof(cfg));
    cfg.pins = s_configured_pins;
    cfg.spi_hz = VDOG_SD_IDF_SPI_HZ;        /* CONFIGURED until Part B     */
    cfg.spi_mode = VDOG_SD_IDF_SPI_MODE;    /* CONFIGURED                  */
    cfg.cs_pull_up = VDOG_SD_IDF_CS_PULL_UP;/* CONFIGURED (reviewed pulls) */
    cfg.chunk_max = VDOG_SD_IDF_CHUNK;
    cfg.stall_timeout_us = VDOG_SD_IDF_STALL_US;
    cfg.qualify_path = NULL;   /* core defaults to VDOG_SD_QUALIFY_PATH    */
    cfg.record_prefix = NULL;  /* core defaults to VDOG_SD_RECORD_PREFIX   */
    cfg.now_us = NULL;         /* filled below (esp_timer_get_time)        */
    cfg.now_ctx = NULL;
    cfg.drv = vdog_sd_idf_driver();
    /* The clock hook lives in this translation unit; wire it explicitly. */
    {
        extern int vdog_sd_idf_now_us(void *ctx, uint64_t *out_us);
        cfg.now_us = vdog_sd_idf_now_us;
    }
    rc = vdog_sd_init(&a->core, &cfg);
    if (rc == VDOG_OK) {
        a->setup_done = 1u; /* the ONLY way to become "set up"              */
    }
    return rc;
}

/* Monotonic microsecond clock: the ONLY latency source the core sees. */
int vdog_sd_idf_now_us(void *ctx, uint64_t *out_us)
{
    (void)ctx;
    if (out_us == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out_us = (uint64_t)esp_timer_get_time();
    return VDOG_OK;
}

/* ---- raw sector read helper (the ONLY place raw sectors are touched) --- */

/* Card-bring-up failures: a card that never answered CMD0/CMD8/ACMD41 is
 * "absent". Only the PROBE half may conclude NO_CARD. */
static int map_raw_err(esp_err_t err)
{
    switch (err) {
        case ESP_OK:
            return VDOG_SD_DRV_OK;
        case ESP_ERR_TIMEOUT:
        case ESP_ERR_NOT_FOUND:
        case ESP_ERR_INVALID_RESPONSE:
        case ESP_ERR_INVALID_CRC:
            return VDOG_SD_DRV_NO_CARD;
        case ESP_ERR_NO_MEM:
            return VDOG_SD_DRV_NO_MEM;
        default:
            return VDOG_SD_DRV_IO;
    }
}

/* A sector read that fails AFTER the card answered init is a transport
 * fault (marginal contact, CRC error), NOT evidence the card vanished:
 * reporting NO_CARD there would make a good card look pulled. */
static int map_read_err(esp_err_t err)
{
    if (err == ESP_OK) {
        return VDOG_SD_DRV_OK;
    }
    if (err == ESP_ERR_NO_MEM) {
        return VDOG_SD_DRV_NO_MEM;
    }
    return VDOG_SD_DRV_IO;
}

static void raw_rollback_partial(void)
{
    if (s_hw.card != NULL) {
        free(s_hw.card);
        s_hw.card = NULL;
    }
    if (s_hw.slot_inited) {
        (void)sdspi_host_remove_device(s_hw.slot);
        s_hw.slot_inited = 0u;
    }
    if (s_hw.host_inited) {
        (void)sdspi_host_deinit();
        s_hw.host_inited = 0u;
    }
    if (s_hw.bus_inited) {
        (void)spi_bus_free(SPI2_HOST);
        s_hw.bus_inited = 0u;
    }
}

/* ---- vtable: raw half --------------------------------------------------- */

static int drv_probe(void *ctx, vdog_sd_card_info_t *out)
{
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    spi_bus_config_t bus;
    esp_err_t err;

    (void)ctx;
    if (out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (s_hw.card != NULL) { /* already probed: re-report facts            */
        out->present = 1u;
        out->read_only = 0u; /* no WP pin on this socket; writes prove it  */
        out->ocr = s_hw.card->ocr;
        out->total_sectors = (s_hw.card->csd.capacity > 0)
                                 ? (uint64_t)s_hw.card->csd.capacity
                                 : 0u;
        memcpy(out->cid_name, s_hw.card->cid.name, 5u);
        out->cid_name[5] = '\0';
        return VDOG_SD_DRV_OK;
    }

    memset(&bus, 0, sizeof(bus));
    bus.mosi_io_num = (gpio_num_t)s_configured_pins.mosi;   /* 9            */
    bus.miso_io_num = (gpio_num_t)s_configured_pins.miso;   /* 8            */
    bus.sclk_io_num = (gpio_num_t)s_configured_pins.sck;    /* 7            */
    bus.quadwp_io_num = GPIO_NUM_NC;
    bus.quadhd_io_num = GPIO_NUM_NC;
    bus.max_transfer_sz = (int)(VDOG_SD_IDF_CHUNK * 2u);

    err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        s_diag.last_probe_err = (int)err;
        return VDOG_SD_DRV_IO;
    }
    s_hw.bus_inited = 1u;

    err = sdspi_host_init();
    if (err != ESP_OK) {
        s_diag.last_probe_err = (int)err;
        raw_rollback_partial();
        return VDOG_SD_DRV_IO;
    }
    s_hw.host_inited = 1u;

    slot_config.host_id = SPI2_HOST;
    slot_config.gpio_cs = (gpio_num_t)s_configured_pins.cs; /* 21, aliased  */
    slot_config.gpio_cd = GPIO_NUM_NC;  /* no CD line: removal = I/O truth */
    slot_config.gpio_wp = GPIO_NUM_NC;  /* no WP line: writes prove RO     */
    slot_config.gpio_int = GPIO_NUM_NC;
    err = sdspi_host_init_device(&slot_config, &s_hw.slot);
    if (err != ESP_OK) {
        s_diag.last_probe_err = (int)err;
        raw_rollback_partial();
        return VDOG_SD_DRV_IO;
    }
    s_hw.slot_inited = 1u;
    /* The pinned sdspi attach configures CS as a plain output with no
     * pull-up; the reviewed map says CS21 idles HIGH through a pull, so
     * apply it explicitly instead of letting the CONFIGURED tag lie. */
    (void)gpio_set_pull_mode((gpio_num_t)s_configured_pins.cs,
                             GPIO_PULLUP_ONLY);
    host.slot = s_hw.slot;
    /* Apply the CONFIGURED bus clock: the SDK default is 20 MHz, and
     * reporting "<= 10 MHz CONFIGURED" must mean the driver really runs
     * there (Part B measures at exactly this clock). */
    if (VDOG_SD_IDF_SPI_MODE != 0u) {
        s_diag.last_probe_err = -1; /* MODE 0 is what sdspi actually runs */
        raw_rollback_partial();
        return VDOG_SD_DRV_STATE;
    }
    host.max_freq_khz = VDOG_SD_IDF_SPI_HZ / 1000u;

    s_hw.card = (sdmmc_card_t *)calloc(1u, sizeof(sdmmc_card_t));
    if (s_hw.card == NULL) {
        s_diag.last_probe_err = (int)ESP_ERR_NO_MEM;
        raw_rollback_partial();
        return VDOG_SD_DRV_NO_MEM;
    }
    err = sdmmc_card_init(&host, s_hw.card);
    if (err != ESP_OK) { /* absent/unanswered card lands here              */
        s_diag.last_probe_err = (int)err;
        raw_rollback_partial();
        return map_raw_err(err);
    }

    memset(out, 0, sizeof(*out));
    out->present = 1u;
    out->read_only = 0u; /* write attempts are the honest write-protect test */
    out->ocr = s_hw.card->ocr;
    out->total_sectors = (s_hw.card->csd.capacity > 0)
                             ? (uint64_t)s_hw.card->csd.capacity
                             : 0u;
    memcpy(out->cid_name, s_hw.card->cid.name, 5u);
    out->cid_name[5] = '\0';
    return VDOG_SD_DRV_OK;
}

static int drv_read_blocks(void *ctx, uint64_t sector, uint32_t count,
                           uint8_t *dst)
{
    esp_err_t err;

    (void)ctx;
    if (s_hw.card == NULL || dst == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if ((s_hw.card->csd.capacity > 0) &&
        (count > (uint32_t)s_hw.card->csd.capacity ||
         sector + count > (uint64_t)s_hw.card->csd.capacity)) {
        /* A crafted/rotten table can never push a read command past the
         * card's own capacity (plan v2 F4). */
        return VDOG_SD_DRV_STATE;
    }
    err = sdmmc_read_sectors(s_hw.card, dst, (size_t)sector, (size_t)count);
    if (err != ESP_OK) {
        s_diag.last_probe_err = (int)err;
    }
    return map_read_err(err);
}

static int drv_fs_unmount(void *ctx);

static int drv_card_deinit(void *ctx)
{
    (void)ctx;
    if (s_hw.mounted) {
        /* Belt and braces: a half-abandoned session must never wedge the
         * socket. The vfs unmount owns the card free + device release in
         * this state, so take that path rather than refusing forever. */
        (void)drv_fs_unmount(ctx);
    }
    if (s_hw.card != NULL) {
        if (s_hw.slot_inited) {
            (void)sdspi_host_remove_device(s_hw.slot);
            s_hw.slot_inited = 0u;
        }
        free(s_hw.card);
        s_hw.card = NULL;
    }
    if (s_hw.host_inited) {
        (void)sdspi_host_deinit();
        s_hw.host_inited = 0u;
    }
    if (s_hw.bus_inited) {
        (void)spi_bus_free(SPI2_HOST);
        s_hw.bus_inited = 0u;
    }
    return VDOG_SD_DRV_OK;
}

/* Raw FatFs calls take a FatFs VOLUME path ("<pdrv>:/dir/file"), never a
 * VFS path: the pinned build has FF_STR_VOLUME_ID 0 and FF_FS_RPATH 0, so
 * "/sdcard/x" would resolve as a directory INSIDE the card root and every
 * open would fail FR_NO_PATH. The mounted context tells us which drive
 * number our card's volume registered under — this mirrors exactly how
 * the pinned esp_vfs_fat layer builds paths for the same volume. */
static int fat_path(const char *path, char *out, size_t n)
{
    vfs_fat_sd_ctx_t *c;

    if (s_hw.card == NULL || path == NULL) {
        return -1;
    }
    c = get_vfs_fat_get_sd_ctx(s_hw.card);
    if (c == NULL) {
        return -1; /* not registered with the vfs layer: refuse, no guess */
    }
    if (snprintf(out, n, "%u:%s", (unsigned)c->pdrv, path) >= (int)n) {
        return -1;
    }
    return 0;
}

/* ---- vtable: filesystem half (mount only after classification) ---------- */

static int drv_fs_mount(void *ctx, vdog_sd_fs_info_t *out)
{
    esp_vfs_fat_mount_config_t mc;

    (void)ctx;
    if (out == NULL || s_hw.card == NULL || s_hw.mounted) {
        return VDOG_SD_DRV_STATE;
    }
    memset(&mc, 0, sizeof(mc));
    mc.format_if_mount_failed = false;   /* the invariant, host-asserted   */
    mc.max_files = (int)VDOG_SD_IDF_MAX_FILES;
    mc.allocation_unit_size = 0u;        /* sector-size allocation unit    */
    /* Let FatFs query the medium before file operations, so a physically
     * pulled card surfaces as FR_NOT_READY (=> NO_CARD) instead of only a
     * bare disk error; the board has no card-detect pin of its own. */
    mc.disk_status_check_enable = true;
    s_diag.last_mount_config_format_if_mount_failed =
        mc.format_if_mount_failed ? 1 : 0;
    s_diag.last_mount_config_max_files = mc.max_files;
    s_diag.last_mount_config_disk_status_check =
        mc.disk_status_check_enable ? 1 : 0;

    {
        esp_err_t err = esp_vfs_fat_mount_initialized(s_hw.card,
                                                      VDOG_SD_IDF_BASE_PATH,
                                                      &mc);
        s_diag.last_mount_err = (int)err;
        if (err != ESP_OK) {
            /* A failed mount must never have formatted anything: the flag
             * above is false and no format helper exists in this file.
             * The raw classification already refused unformatted media,
             * so a mount failure here reads as transport, not corruption. */
            return (err == ESP_ERR_NO_MEM) ? VDOG_SD_DRV_NO_MEM
                                           : VDOG_SD_DRV_IO;
        }
    }
    s_hw.mounted = 1u;

    /* MEASURED volume facts. esp_vfs_fat_info gives 64-bit totals; the
     * FatFs fs_type cross-check comes from the mounted volume object. */
    {
        uint64_t total = 0u;
        uint64_t freeb = 0u;
        vfs_fat_sd_ctx_t *c;
        esp_err_t err = esp_vfs_fat_info(VDOG_SD_IDF_BASE_PATH, &total, &freeb);
        if (err != ESP_OK) {
            s_diag.last_mount_err = (int)err;
            /* Roll the mount back HERE or the volume, VFS registration,
             * SPI bus and card would leak until reboot: the core only
             * unmounts what it SAW succeed, and it never sees this step. */
            (void)drv_fs_unmount(NULL);
            return VDOG_SD_DRV_IO;
        }
        out->total_bytes = total;
        out->free_bytes = freeb;
        /* The FatFs fs_type cross-check comes from the mounted volume
         * object itself — never from a hard-coded drive string (a second
         * FatFs volume registered first would move ours elsewhere). */
        out->fs_hint = VDOG_SD_FS_UNKNOWN;
        c = get_vfs_fat_get_sd_ctx(s_hw.card);
        if ((c != NULL) && (c->fs != NULL)) {
            switch (c->fs->fs_type) {
                case FS_FAT32: out->fs_hint = VDOG_SD_FS_FAT32; break;
                case FS_FAT16: out->fs_hint = VDOG_SD_FS_FAT16; break;
                case FS_FAT12: out->fs_hint = VDOG_SD_FS_FAT12; break;
                default:       out->fs_hint = VDOG_SD_FS_UNKNOWN; break;
            }
        }
    }
    return VDOG_SD_DRV_OK;
}

static int drv_fs_unmount(void *ctx)
{
    (void)ctx;
    if (!s_hw.mounted) {
        return VDOG_SD_DRV_OK; /* idempotent                                 */
    }
    /* Owns FatFs unmount, diskio unregister, host device release and the
     * card free for the mounted case (pinned vfs unmount contract). */
    (void)esp_vfs_fat_sdcard_unmount(VDOG_SD_IDF_BASE_PATH, s_hw.card);
    s_hw.mounted = 0u;
    s_hw.card = NULL;
    s_hw.slot_inited = 0u; /* released by the unmount path                   */
    return VDOG_SD_DRV_OK;
}

/* ---- vtable: file half (explicit offsets, bounded ops) ------------------ */

#define FILE_ID_MAKE(slot, gen) (((uint32_t)(gen) << 8) | (uint32_t)((slot) + 1))
#define FILE_ID_SLOT(id) ((int)(((id) & 0xFFu) - 1u))
#define FILE_ID_GEN(id) ((uint32_t)((id) >> 8))

static vdog_sd_file_slot_t *file_slot(vdog_sd_file_id_t id)
{
    int slot;
    if (id == 0u) {
        return NULL;
    }
    slot = FILE_ID_SLOT(id);
    if (slot < 0 || slot >= (int)VDOG_SD_IDF_MAX_FILES) {
        return NULL;
    }
    if (!s_files[slot].used || s_files[slot].gen != FILE_ID_GEN(id)) {
        return NULL;
    }
    return &s_files[slot];
}

static int map_fr_open(FRESULT fr)
{
    switch (fr) {
        case FR_OK:            return VDOG_SD_DRV_OK;
        case FR_DISK_ERR:
        case FR_INT_ERR:       return VDOG_SD_DRV_IO;
        case FR_NOT_READY:     return VDOG_SD_DRV_NO_CARD;
        case FR_DENIED:        return VDOG_SD_DRV_READ_ONLY;
        case FR_NO_FILESYSTEM: return VDOG_SD_DRV_CORRUPT_FS;
        case FR_NO_FILE:
        case FR_NO_PATH:
        case FR_EXIST:
        case FR_INVALID_NAME:  return VDOG_SD_DRV_NOT_FOUND; /* ordinary
                                     * "not on the volume": bounded, the
                                     * session stays QUALIFIED             */
        default:               return VDOG_SD_DRV_IO;
    }
}

/* Volume-full has ONE honest face on the pinned stack: f_write returns
 * FR_OK with *bw < btw when the cluster chain cannot extend (ff.c breaks
 * out of the write loop). A failed FRESULT is a transport/state fault. */
static int map_fr_write(FRESULT fr)
{
    return map_fr_open(fr);
}

static int drv_file_open(void *ctx, const char *path, uint32_t opts,
                         vdog_sd_file_id_t *out)
{
    unsigned i;
    BYTE mode = 0u;
    FRESULT fr;
    char full[VDOG_SD_PATH_MAX + 16u];

    (void)ctx;
    if (path == NULL || out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (fat_path(path, full, sizeof(full)) != 0) {
        return VDOG_SD_DRV_STATE;
    }
    for (i = 0u; i < VDOG_SD_IDF_MAX_FILES; ++i) {
        if (!s_files[i].used) {
            break;
        }
    }
    if (i == VDOG_SD_IDF_MAX_FILES) {
        return VDOG_SD_DRV_NO_MEM;
    }
    /* The core's contract: CREATE is ONLY ever set for the qualification
     * scratch path (paired with WRITE). Recording opens never create —
     * "create without write access" could only truncate someone else's
     * recording, so it is refused outright, and a write-open never
     * conjures a phantom empty file. */
    if ((opts & VDOG_SD_OF_CREATE) != 0u) {
        if ((opts & VDOG_SD_OF_WRITE) == 0u) {
            return VDOG_SD_DRV_STATE;
        }
        mode = FA_READ | FA_WRITE | FA_CREATE_ALWAYS; /* scratch recreate */
    } else if ((opts & VDOG_SD_OF_WRITE) != 0u) {
        mode = FA_READ | FA_WRITE | FA_OPEN_EXISTING; /* never phantom    */
    } else {
        mode = FA_READ | FA_OPEN_EXISTING;
    }
    fr = f_open(&s_files[i].file, full, mode);
    s_diag.last_file_err = (int)fr;
    if (fr != FR_OK) {
        return map_fr_open(fr);
    }
    s_files[i].used = 1u;
    s_files[i].gen += 1u;
    *out = FILE_ID_MAKE(i, s_files[i].gen);
    return VDOG_SD_DRV_OK;
}

static int drv_file_read(void *ctx, vdog_sd_file_id_t id, uint64_t offset,
                         uint8_t *dst, uint32_t want, uint32_t *got)
{
    vdog_sd_file_slot_t *s = file_slot(id);
    FRESULT fr;
    UINT br = 0u;

    (void)ctx;
    if (s == NULL || dst == NULL || got == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (offset > VDOG_SD_FAT32_MAX_BYTES) {
        return VDOG_SD_DRV_STATE;
    }
    fr = f_lseek(&s->file, (FSIZE_t)offset);
    if (fr != FR_OK) {
        s_diag.last_file_err = (int)fr;
        return map_fr_open(fr);
    }
    fr = f_read(&s->file, dst, (UINT)want, &br);
    s_diag.last_file_err = (int)fr;
    *got = (uint32_t)br;
    return (fr == FR_OK) ? VDOG_SD_DRV_OK : map_fr_open(fr);
}

static int drv_file_write(void *ctx, vdog_sd_file_id_t id, uint64_t offset,
                          const uint8_t *src, uint32_t len)
{
    vdog_sd_file_slot_t *s = file_slot(id);
    FRESULT fr;
    UINT bw = 0u;

    (void)ctx;
    if (s == NULL || src == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (offset > VDOG_SD_FAT32_MAX_BYTES) {
        return VDOG_SD_DRV_STATE; /* never narrowed to FSIZE_t (v2 F3)     */
    }
    fr = f_lseek(&s->file, (FSIZE_t)offset);
    if (fr != FR_OK) {
        s_diag.last_file_err = (int)fr;
        return map_fr_open(fr);
    }
    fr = f_write(&s->file, src, (UINT)len, &bw);
    s_diag.last_file_err = (int)fr;
    if (fr != FR_OK) {
        return map_fr_write(fr);
    }
    if (bw != (UINT)len) {
        /* FR_OK + short count: the volume ran out of clusters (the pinned
         * ff.c breaks the write loop when create_chain yields 0). This is
         * the bounded media-full signal — never an I/O fault. */
        return VDOG_SD_DRV_OUT_OF_SPACE;
    }
    return VDOG_SD_DRV_OK;
}

static int drv_file_size(void *ctx, vdog_sd_file_id_t id, uint64_t *out)
{
    vdog_sd_file_slot_t *s = file_slot(id);
    (void)ctx;
    if (s == NULL || out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    *out = (uint64_t)f_size(&s->file);
    return VDOG_SD_DRV_OK;
}

static int drv_file_sync(void *ctx, vdog_sd_file_id_t id)
{
    vdog_sd_file_slot_t *s = file_slot(id);
    FRESULT fr;
    (void)ctx;
    if (s == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    fr = f_sync(&s->file);
    s_diag.last_file_err = (int)fr;
    return (fr == FR_OK) ? VDOG_SD_DRV_OK : map_fr_write(fr);
}

/* Shrink via seek+truncate (FatFs truncates AT the pointer and never
 * extends); extend-zero pads from the MEASURED end, in bounded chunks,
 * instead of trusting a seek to fill blocks. */
static int drv_file_truncate(void *ctx, vdog_sd_file_id_t id, uint64_t size)
{
    vdog_sd_file_slot_t *s = file_slot(id);
    uint8_t zeros[VDOG_SD_IDF_CHUNK];
    uint64_t cur;
    FRESULT fr;

    (void)ctx;
    if (s == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (size > VDOG_SD_FAT32_MAX_BYTES) {
        return VDOG_SD_DRV_STATE;
    }
    cur = (uint64_t)f_size(&s->file);
    if (size <= cur) {
        fr = f_lseek(&s->file, (FSIZE_t)size);
        s_diag.last_file_err = (int)fr;
        if (fr != FR_OK) {
            return map_fr_write(fr);
        }
        fr = f_truncate(&s->file); /* drop everything past the pointer     */
        s_diag.last_file_err = (int)fr;
        if (fr != FR_OK) {
            return map_fr_write(fr);
        }
    } else {
        memset(zeros, 0, sizeof(zeros));
        fr = f_lseek(&s->file, (FSIZE_t)cur);
        s_diag.last_file_err = (int)fr;
        if (fr != FR_OK) {
            return map_fr_write(fr);
        }
        while ((uint64_t)f_tell(&s->file) < size) {
            UINT bw = 0u;
            const uint64_t tell = (uint64_t)f_tell(&s->file);
            const uint32_t remaining = (uint32_t)(size - tell);
            const uint32_t n = (remaining < VDOG_SD_IDF_CHUNK)
                                   ? remaining
                                   : (uint32_t)VDOG_SD_IDF_CHUNK;
            fr = f_write(&s->file, zeros, (UINT)n, &bw);
            s_diag.last_file_err = (int)fr;
            if (fr != FR_OK) {
                return map_fr_write(fr);
            }
            if (bw == 0u) {
                return VDOG_SD_DRV_IO; /* no forward progress: stop        */
            }
        }
    }
    /* leave the object pointer at the new end (every core I/O call still
     * passes an explicit offset, so this is tidiness, not correctness) */
    (void)f_lseek(&s->file, (FSIZE_t)size);
    return VDOG_SD_DRV_OK;
}

static int drv_file_close(void *ctx, vdog_sd_file_id_t id)
{
    vdog_sd_file_slot_t *s = file_slot(id);
    FRESULT fr;
    (void)ctx;
    if (s == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    fr = f_close(&s->file);
    s_diag.last_file_err = (int)fr;
    s->used = 0u; /* slot always frees: no leak, id poisons on reuse       */
    return (fr == FR_OK) ? VDOG_SD_DRV_OK : map_fr_write(fr);
}

static int drv_file_remove(void *ctx, const char *path)
{
    char full[VDOG_SD_PATH_MAX + 16u];
    FRESULT fr;
    (void)ctx;
    if (path == NULL || fat_path(path, full, sizeof(full)) != 0) {
        return VDOG_SD_DRV_STATE;
    }
    fr = f_unlink(full);
    s_diag.last_file_err = (int)fr;
    return (fr == FR_OK) ? VDOG_SD_DRV_OK : map_fr_open(fr);
}

/* ---- vtable object + thin forwards -------------------------------------- */

static const vdog_sd_driver_t s_driver = {
    NULL,          /* ctx: process-wide singleton state above               */
    drv_probe,
    drv_read_blocks,
    drv_fs_mount,
    drv_fs_unmount,
    drv_card_deinit,
    drv_file_open,
    drv_file_read,
    drv_file_write,
    drv_file_size,
    drv_file_sync,
    drv_file_truncate,
    drv_file_close,
    drv_file_remove,
};

const vdog_sd_driver_t *vdog_sd_idf_driver(void)
{
    return &s_driver;
}

int vdog_sd_idf_mount(vdog_sd_idf_t *a)
{
    return (a == NULL) ? VDOG_ERR_INVALID_ARG : vdog_sd_mount(&a->core);
}

int vdog_sd_idf_unmount(vdog_sd_idf_t *a)
{
    return (a == NULL) ? VDOG_ERR_INVALID_ARG : vdog_sd_unmount(&a->core);
}

int vdog_sd_idf_shutdown(vdog_sd_idf_t *a)
{
    int rc;
    if (a == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = vdog_sd_shutdown(&a->core);
    /* Belt and braces: whatever the portable core released is gone, and
     * anything it did not (a half-mounted session, a forgotten handle)
     * still cannot outlive a shutdown. Every step is flag-gated, so this
     * is idempotent and never double-frees. */
    if (s_hw.mounted) {
        (void)esp_vfs_fat_sdcard_unmount(VDOG_SD_IDF_BASE_PATH, s_hw.card);
        s_hw.mounted = 0u;
        s_hw.card = NULL;
        s_hw.slot_inited = 0u;
    }
    {
        unsigned i;
        for (i = 0u; i < VDOG_SD_IDF_MAX_FILES; ++i) {
            if (s_files[i].used) {
                (void)f_close(&s_files[i].file);
                s_files[i].used = 0u;
            }
        }
    }
    raw_rollback_partial();
    memset(s_files, 0, sizeof(s_files));
    a->setup_done = 0u;
    return rc;
}

int vdog_sd_idf_notify_card_removed(vdog_sd_idf_t *a)
{
    return (a == NULL) ? VDOG_ERR_INVALID_ARG
                       : vdog_sd_notify_card_removed(&a->core);
}

int vdog_sd_idf_allow_led_effect(vdog_sd_idf_t *a,
                                 vdog_sd_led_effect_t effect)
{
    return (a == NULL) ? VDOG_ERR_INVALID_ARG
                       : vdog_sd_allow_led_effect(&a->core, effect);
}

const vdog_sd_idf_diag_t *vdog_sd_idf_diag(void)
{
    return &s_diag;
}
