/*
 * Host SDK emulation for the REAL target adapter (package 1.4, plan A4).
 *
 * components/vdog_sd/vdog_sd_idf.c is compiled verbatim into the native
 * binary against these entry points, so the adapter's production code —
 * raw-init rollback, the split raw/filesystem mount, the FatFs file ops,
 * the truncate shrink/extend logic — runs on the host, and every call the
 * device path would make is counted in the SAME fsd_t counters the pure-core
 * suite asserts on. Like the pinned driver surface, this emulation has NO
 * raw-sector write and NO format entry point at all.
 */
#ifndef ESP_PLATFORM /* host-only: the embedded battery has no SDK to emulate */

#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_sd_stub.h"
#include "esp_vfs_fat.h"
#include "fake_sd.h"
#include "ff.h"
#include "sdmmc_cmd.h"
#include "vfs_fat_internal.h"

int esp_sd_stub_f_open_rc, esp_sd_stub_f_write_rc, esp_sd_stub_f_read_rc,
    esp_sd_stub_f_sync_rc, esp_sd_stub_f_truncate_rc, esp_sd_stub_f_close_rc,
    esp_sd_stub_f_unlink_rc, esp_sd_stub_f_lseek_rc, esp_sd_stub_getfree_rc;
int esp_sd_stub_fat_info_rc;      /* esp_vfs_fat_info outcome post-mount    */
int esp_sd_stub_f_write_short;    /* >0: FR_OK + short *bw (pinned ff.c)    */
int esp_sd_stub_f_lseek_clip;     /* >0: read-only handles clip at EOF      */
int esp_sd_stub_f_lseek_extend;   /* >0: writing handles EXTEND at EOF (ff.c) */
int esp_sd_stub_get_status_rc;    /* scripted sdmmc_get_status() (0=ESP_OK)   */
int esp_sd_stub_mount_fail_after_reg; /* >0: mount fails AFTER ctx registration */

#define STUB_BASE "/sdcard"
#define STUB_MAX_OPEN 12

static uint64_t s_now;
static int s_open_slots[STUB_MAX_OPEN]; /* FIL.slot -> fsd file slot        */
static int s_card_sectors = 62500000;
static const char *s_card_name = "SD32G";
#ifndef STUB_VOLUMES
#define STUB_VOLUMES 4 /* >= CONFIG_FATFS_VOLUME_COUNT's default of 2      */
#endif
static FATFS s_volume;
static int s_registered_pdrv = -1;

void esp_sd_stub_reset(void)
{
    esp_sd_stub_f_open_rc = 0;
    esp_sd_stub_f_write_rc = 0;
    esp_sd_stub_f_read_rc = 0;
    esp_sd_stub_f_sync_rc = 0;
    esp_sd_stub_f_truncate_rc = 0;
    esp_sd_stub_f_close_rc = 0;
    esp_sd_stub_f_unlink_rc = 0;
    esp_sd_stub_f_lseek_rc = 0;
    esp_sd_stub_getfree_rc = 0;
    esp_sd_stub_fat_info_rc = 0;
    esp_sd_stub_f_write_short = 0;
    esp_sd_stub_f_lseek_clip = 0;
    esp_sd_stub_f_lseek_extend = 0;
    esp_sd_stub_get_status_rc = 0;
    esp_sd_stub_mount_fail_after_reg = 0;
    s_now = 0ull;
    memset(s_open_slots, 0xFF, sizeof(s_open_slots));
    s_volume.fs_type = FAKE_SD.sdk_fs_type;
}

void esp_sd_stub_card_geometry(int capacity_sectors, const char *name5)
{
    s_card_sectors = capacity_sectors;
    s_card_name = name5;
}

uint64_t esp_sd_stub_now_us_value(void)
{
    return s_now;
}

void esp_sd_stub_set_now_us(uint64_t us)
{
    s_now = us;
}

/* "/sdcard/recordings/a.bin" -> "/recordings/a.bin" */
/* The pinned build has FF_STR_VOLUME_ID 0 and FF_FS_RPATH 0: a raw f_*
 * path is "<drive>:/dir/file" — there is no volume string and no working
 * directory, so the ONLY spelling that reaches our card's volume is the
 * drive-prefixed one its context registered under. Anything else (a bare
 * "/", a "/sdcard/..." VFS path, a malformed prefix) must resolve the way
 * FatFs resolves it, not the way the caller hoped. */
static const char *strip_drive(const char *path, int *drive)
{
    if (path == NULL || drive == NULL) {
        return NULL;
    }
    if (path[0] < '0' || path[0] > '0' + (STUB_VOLUMES - 1) ||
        path[1] != ':' || path[2] != '/') {
        return NULL; /* unresolvable as a volume path                        */
    }
    *drive = path[0] - '0';
    return path + 2; /* keep the leading '/', like ff.c's tcl=1             */
}



static int file_slot_of(const FIL *fp)
{
    int i;
    if (fp == NULL || fp->slot <= 0 || fp->slot > STUB_MAX_OPEN) {
        return -1;
    }
    i = s_open_slots[fp->slot - 1];
    return (i < 0) ? -1 : i;
}

/* ---- bus + SD-over-SPI device (raw half) -------------------------------- */

esp_err_t spi_bus_initialize(spi_host_device_t host_id,
                             const spi_bus_config_t *bus_config,
                             spi_dma_chan_t dma_chan)
{
    (void)host_id;
    (void)dma_chan;
    FAKE_SD.sdk_spi_bus_init_calls++;
    if (FAKE_SD.sdk_bus_init_rc != 0) {
        return (esp_err_t)FAKE_SD.sdk_bus_init_rc; /* ladder step 1 fails   */
    }
    if (bus_config != NULL) {
        FAKE_SD.sdk_bus_mosi = (int)bus_config->mosi_io_num;
        FAKE_SD.sdk_bus_miso = (int)bus_config->miso_io_num;
        FAKE_SD.sdk_bus_sclk = (int)bus_config->sclk_io_num;
        FAKE_SD.sdk_bus_cs = -2; /* CS arrives via sdspi_host_init_device   */
    }
    return ESP_OK;
}

esp_err_t spi_bus_free(spi_host_device_t host_id)
{
    (void)host_id;
    FAKE_SD.sdk_spi_bus_free_calls++;
    return ESP_OK;
}

esp_err_t sdspi_host_init(void)
{
    FAKE_SD.sdk_host_init_calls++;
    if (FAKE_SD.sdk_host_init_rc != 0) {
        return (esp_err_t)FAKE_SD.sdk_host_init_rc; /* ladder step 2 fails */
    }
    return ESP_OK;
}

esp_err_t sdspi_host_init_device(const sdspi_device_config_t *slot_config,
                                 sdspi_dev_handle_t *out_handle)
{
    FAKE_SD.sdk_dev_init_calls++;
    if (slot_config == NULL || out_handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (FAKE_SD.sdk_dev_init_rc != 0) {
        return (esp_err_t)FAKE_SD.sdk_dev_init_rc;  /* ladder step 3 fails */
    }
    FAKE_SD.sdk_bus_cs = (int)slot_config->gpio_cs;
    FAKE_SD.sdk_dev_cd_nc = (slot_config->gpio_cd == GPIO_NUM_NC) ? 1 : 0;
    FAKE_SD.sdk_dev_wp_nc = (slot_config->gpio_wp == GPIO_NUM_NC) ? 1 : 0;
    *out_handle = 7; /* arbitrary live handle                                */
    return ESP_OK;
}

esp_err_t sdspi_host_remove_device(sdspi_dev_handle_t handle)
{
    (void)handle;
    FAKE_SD.sdk_dev_remove_calls++;
    return ESP_OK; /* pinned signature returns esp_err_t                     */
}

esp_err_t sdspi_host_deinit(void)
{
    FAKE_SD.sdk_host_deinit_calls++;
    return ESP_OK;
}

esp_err_t sdmmc_card_init(const sdmmc_host_t *host, sdmmc_card_t *out_card)
{
    FAKE_SD.sdk_card_init_calls++;
    if (host != NULL) {
        /* The suite asserts the CONFIGURED clock/voltage/slot actually
         * reached the driver — the SDK default is 20 MHz, so this is the
         * only place that can prove the adapter applied its own value.    */
        FAKE_SD.sdk_host_max_freq_khz = (int)host->max_freq_khz;
        FAKE_SD.sdk_host_io_voltage_milli = (int)(host->io_voltage * 1000.0f);
        FAKE_SD.sdk_host_slot = host->slot;
    }
    if (!FAKE_SD.present) {
        return ESP_ERR_NOT_FOUND;
    }
    if (FAKE_SD.sdk_card_init_rc != 0) {
        return (esp_err_t)FAKE_SD.sdk_card_init_rc;
    }
    if (out_card == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    out_card->ocr = FAKE_SD.ocr;
    out_card->csd.capacity = s_card_sectors;
    out_card->csd.sector_size = 512;
    memset(out_card->cid.name, 0, sizeof(out_card->cid.name));
    memcpy(out_card->cid.name, s_card_name, 5u);
    out_card->is_initialized = true;
    return ESP_OK;
}

esp_err_t sdmmc_get_status(sdmmc_card_t *card)
{
    /* Pinned sdmmc_cmd.c: one CMD13. Scriptable so the post-fault probe
     * can be told "card answers status" (ESP_OK) or "card is gone"
     * (ESP_ERR_NOT_FOUND) independently of the data path (read_rc).    */
    FAKE_SD.sdk_get_status_calls++;
    if (card == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!FAKE_SD.present) {
        return ESP_ERR_NOT_FOUND;
    }
    if (esp_sd_stub_get_status_rc != 0) {
        return (esp_err_t)esp_sd_stub_get_status_rc;
    }
    return ESP_OK;
}

esp_err_t sdmmc_read_sectors(sdmmc_card_t *card, void *dst,
                             size_t start_sector, size_t sector_count)
{
    (void)card;
    FAKE_SD.sdk_read_sectors_calls++;
    FAKE_SD.read_blocks_calls++;       /* same counter the vtable fake uses */
    if (!FAKE_SD.present) {
        return ESP_ERR_NOT_FOUND;
    }
    if (FAKE_SD.read_rc == VDOG_SD_DRV_TIMEOUT) {
        return ESP_ERR_TIMEOUT;
    }
    if (FAKE_SD.read_rc != 0) {
        return ESP_FAIL;
    }
    if (dst == NULL || sector_count == 0u) {
        return ESP_ERR_INVALID_ARG;
    }
    if (start_sector == 0ull) {
        memcpy(dst, FAKE_SD.lba0, 512u);
        return ESP_OK;
    }
    if (FAKE_SD.image == FSD_IMG_MBR && FAKE_SD.vbr_valid &&
        start_sector == (size_t)FAKE_SD.part_lba && sector_count == 1u) {
        memcpy(dst, FAKE_SD.vbr, 512u);
        return ESP_OK;
    }
    /* Anywhere else: a per-command timeout is what a real SD SPI read of
     * a nonsense/absent sector reports (and map_read_err must call it a
     * transport fault, never "card absent").                               */
    return ESP_ERR_TIMEOUT;
}

esp_err_t gpio_set_pull_mode(gpio_num_t gpio, gpio_pullup_t pull)
{
    FAKE_SD.sdk_pullup_calls++;
    FAKE_SD.sdk_pullup_pin = (int)gpio;
    FAKE_SD.sdk_pullup_mode = (int)pull;
    return ESP_OK;
}

/* ---- filesystem half (mount on an already-probed card) ------------------ */

esp_err_t esp_vfs_fat_mount_initialized(sdmmc_card_t *card,
                                        const char *base_path,
                                        const esp_vfs_fat_mount_config_t *cfg)
{
    FAKE_SD.sdk_vfs_mount_calls++;
    FAKE_SD.fs_mount_calls++;
    if (card == NULL || base_path == NULL || cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    FAKE_SD.sdk_format_flag = cfg->format_if_mount_failed ? 1 : 0;
    FAKE_SD.sdk_max_files = cfg->max_files;
    FAKE_SD.sdk_disk_status_check = cfg->disk_status_check_enable ? 1 : 0;
    s_volume.fs_type = FAKE_SD.sdk_fs_type;
    if (FAKE_SD.sdk_mount_rc != 0) {
        return (esp_err_t)FAKE_SD.sdk_mount_rc;
    }
    if (!FAKE_SD.present) {
        return ESP_ERR_NOT_FOUND;
    }
    /* Mirror the pinned registration: the volume gets the first free drive
     * number and a context the adapter must read its real path from.      */
    s_registered_pdrv = 0;
    FAKE_SD.sdk_ctx_registered = 1;
    FAKE_SD.sdk_mounted = 1;
    if (esp_sd_stub_mount_fail_after_reg > 0) {
        /* Pinned esp_vfs_fat_mount_initialized can still fail AFTER
         * ff_diskio_register + context alloc (vfs registration,
         * critical-lock creation) while the FatFs volume stays claimed. */
        return ESP_FAIL;
    }
    return ESP_OK;
}

vfs_fat_sd_ctx_t *get_vfs_fat_get_sd_ctx(const sdmmc_card_t *card)
{
    static vfs_fat_sd_ctx_t s_ctx;
    if (s_registered_pdrv < 0 || card == NULL) {
        return NULL; /* never mounted: nothing to look up                   */
    }
    s_ctx.pdrv = (uint8_t)s_registered_pdrv;
    s_ctx.fs = &s_volume;
    s_ctx.card = (sdmmc_card_t *)card;
    s_ctx.base_path = (char *)STUB_BASE;
    memset(&s_ctx.mount_config, 0, sizeof(s_ctx.mount_config));
    return &s_ctx;
}

esp_err_t esp_vfs_fat_info(const char *base_path, uint64_t *out_total_bytes,
                           uint64_t *out_free_bytes)
{
    (void)base_path;
    FAKE_SD.sdk_fat_info_calls++;
    if (out_total_bytes == NULL || out_free_bytes == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (esp_sd_stub_fat_info_rc != 0) {
        /* post-mount capacity-query failure: the adapter must roll the
         * mount back rather than leak the volume/bus/card.                 */
        return (esp_err_t)esp_sd_stub_fat_info_rc;
    }
    *out_total_bytes = FAKE_SD.fs_total;
    *out_free_bytes = FAKE_SD.fs_free;
    return ESP_OK;
}

esp_err_t esp_vfs_fat_unregister_path(const char *base_path)
{
    /* Pinned split-half rollback primitive: drops ONLY the FatFs volume
     * registration + vfs mapping (ctx freed); the bus and card stay.    */
    (void)base_path;
    FAKE_SD.sdk_fatfs_unmount_calls++;
    FAKE_SD.sdk_mounted = 0;
    s_registered_pdrv = -1;
    FAKE_SD.sdk_ctx_registered = 0;
    return ESP_OK;
}

esp_err_t esp_vfs_fat_sdcard_unmount(const char *base_path, sdmmc_card_t *card)
{
    (void)base_path;
    FAKE_SD.sdk_vfs_unmount_calls++;
    FAKE_SD.fs_unmount_calls++;
    FAKE_SD.sdk_mounted = 0;
    s_registered_pdrv = -1;
    FAKE_SD.sdk_ctx_registered = 0;
    if (card != NULL) {
        /* mirrors the pinned unmount path: device release + card free      */
        FAKE_SD.sdk_dev_remove_calls++;
        free(card);
    }
    return ESP_OK;
}

/* ---- FatFs file surface -------------------------------------------------- */

FRESULT f_open(FIL *fp, const char *path, BYTE mode)
{
    int drive = -1;
    const char *vol = strip_drive(path, &drive);
    int slot;
    uint32_t opts = VDOG_SD_OF_READ;
    unsigned i;

    FAKE_SD.file_open_calls++;
    FAKE_SD.file_op_total++;
    if (path != NULL) {
        strncpy(FAKE_SD.sdk_last_open_full, path,
                sizeof(FAKE_SD.sdk_last_open_full) - 1u);
        FAKE_SD.sdk_last_open_full[sizeof(FAKE_SD.sdk_last_open_full) - 1u] =
            '\0';
    }
    if (fp == NULL || vol == NULL || drive != 0) {
        return (vol == NULL) ? FR_NO_PATH : FR_INVALID_DRIVE;
    }
    if (!FAKE_SD.present) {
        return FR_NOT_READY;
    }
    if (esp_sd_stub_f_open_rc != 0) {
        return (FRESULT)esp_sd_stub_f_open_rc;
    }
    if ((mode & FA_WRITE) != 0u && FAKE_SD.read_only) {
        /* pinned ff.c: STA_PROTECT (disk_ioctl GET_WP) -> FR_WRITE_
         * PROTECTED — the driver's own write-protect verdict, distinct
         * from a file-level FR_DENIED (review R1-11)                */
        return FR_WRITE_PROTECTED;
    }
    if ((mode & FA_WRITE) != 0u) {
        opts |= VDOG_SD_OF_WRITE;
    }
    if ((mode & (FA_CREATE_ALWAYS | FA_OPEN_ALWAYS | FA_CREATE_NEW)) != 0u) {
        opts |= VDOG_SD_OF_CREATE;
    }
    if ((mode & FA_OPEN_EXISTING) == 0u && fsd_file_lookup(vol) < 0 &&
        (opts & VDOG_SD_OF_CREATE) == 0u) {
        return FR_NO_FILE;
    }
    slot = fsd_file_open(vol, opts);
    if (slot == FSFD_EXISTS) {
        return FR_EXIST; /* pinned ff.c: CREATE_NEW met the incumbent      */
    }
    if (slot < 0) {
        return FR_DENIED;
    }
    for (i = 0u; i < STUB_MAX_OPEN; ++i) {
        if (s_open_slots[i] < 0) {
            break;
        }
    }
    if (i == STUB_MAX_OPEN) {
        return FR_DENIED;
    }
    s_open_slots[i] = slot;
    fp->slot = (int)i + 1;
    fp->pos = 0u;
    FAKE_SD.files[slot].open_opts = opts;
    strncpy(FAKE_SD.last_open_path, vol, sizeof(FAKE_SD.last_open_path) - 1u);
    FAKE_SD.last_open_opts = opts;
    return FR_OK;
}

FRESULT f_read(FIL *fp, void *buff, UINT btr, UINT *br)
{
    uint32_t got = 0u;
    int slot = file_slot_of(fp);

    FAKE_SD.file_read_calls++;
    FAKE_SD.file_op_total++;
    if (br != NULL) {
        *br = 0u;
    }
    if (slot < 0 || buff == NULL || br == NULL) {
        return FR_INT_ERR;
    }
    if (!FAKE_SD.present) {
        return FR_NOT_READY;
    }
    if (esp_sd_stub_f_read_rc != 0) {
        return (FRESULT)esp_sd_stub_f_read_rc;
    }
    if (fsd_file_read(slot, (uint64_t)fp->pos, (uint8_t *)buff, btr, &got) != 0) {
        return FR_DISK_ERR;
    }
    fp->pos += got;
    *br = got;
    return FR_OK;
}

FRESULT f_write(FIL *fp, const void *buff, UINT btw, UINT *bw)
{
    int slot = file_slot_of(fp);

    FAKE_SD.file_write_calls++;
    FAKE_SD.file_op_total++;
    if (bw != NULL) {
        *bw = 0u;
    }
    if (slot < 0 || buff == NULL || bw == NULL) {
        return FR_INT_ERR;
    }
    if (!FAKE_SD.present) {
        return FR_NOT_READY;
    }
    if (FAKE_SD.read_only) {
        return FR_WRITE_PROTECTED; /* medium-level WP verdict (ff.c)       */
    }
    if (esp_sd_stub_f_write_rc != 0) {
        return (FRESULT)esp_sd_stub_f_write_rc;
    }
    if (FAKE_SD.corrupt_writes != 0) {
        static uint8_t scrambled[FAKE_SD_FILE_CAP];
        memset(scrambled, 0xFFu, btw);
        if (fsd_file_write(slot, (uint64_t)fp->pos, scrambled, btw) != 0) {
            return FR_DISK_ERR;
        }
        fp->pos += btw;
        *bw = btw;               /* reported success, wrong bytes landed     */
        return FR_OK;
    }
    if (esp_sd_stub_f_write_short != 0 && btw > (UINT)esp_sd_stub_f_write_short) {
        /* Volume full: the pinned f_write breaks out of its loop when
         * create_chain() yields 0 and reports FR_OK with a SHORT count.   */
        UINT land = btw - (UINT)esp_sd_stub_f_write_short;
        if (fsd_file_write(slot, (uint64_t)fp->pos,
                           (const uint8_t *)buff, land) != 0) {
            return FR_DISK_ERR;
        }
        fp->pos += land;
        *bw = land;
        return FR_OK;
    }
    if (fsd_file_write(slot, (uint64_t)fp->pos, (const uint8_t *)buff, btw) != 0) {
        return FR_DISK_ERR;
    }
    fp->pos += btw;
    *bw = btw;
    return FR_OK;
}

FRESULT f_lseek(FIL *fp, FSIZE_t ofs)
{
    int slot = file_slot_of(fp);
    if (slot < 0) {
        return FR_INT_ERR;
    }
    if (esp_sd_stub_f_lseek_rc != 0) {
        return (FRESULT)esp_sd_stub_f_lseek_rc;
    }
    {
        uint64_t sz = 0ull;
        const int writable =
            (FAKE_SD.files[slot].open_opts & VDOG_SD_OF_WRITE) != 0u;
        if (fsd_file_size(slot, &sz) == 0 && (uint64_t)ofs > sz) {
            if (!writable) {
                if (esp_sd_stub_f_lseek_clip != 0) {
                    ofs = (FSIZE_t)sz; /* ff.c clips read-only seeks to EOF */
                }
            } else if (esp_sd_stub_f_lseek_extend != 0) {
                /* ff.c f_lseek() on a WRITING object calls ensure_alloc_tp
                 * and EXTENDS the file with a zero-filled hole (move_write
                 * fills it). The stub models exactly that, because the
                 * adapter must prove it never lets a READ do this (R1-3). */
                uint64_t gap = (uint64_t)ofs - sz;
                static uint8_t zero[512];
                while (gap > 0ull) {
                    uint32_t n = (gap > 512ull) ? 512u : (uint32_t)gap;
                    if (fsd_file_write(slot, sz, zero, n) != 0) {
                        return FR_DISK_ERR;
                    }
                    sz += n;
                    gap -= n;
                }
            }
        }
    }
    FAKE_SD.sdk_last_lseek_target = (int)ofs;
    fp->pos = (UINT)ofs;
    return FR_OK;
}

FSIZE_t f_size(const FIL *fp)
{
    uint64_t sz = 0ull;
    int slot = file_slot_of(fp);
    if (slot < 0 || fsd_file_size(slot, &sz) != 0) {
        return 0ull;
    }
    return (FSIZE_t)sz;
}

FSIZE_t f_tell(const FIL *fp)
{
    return (fp == NULL) ? 0ull : (FSIZE_t)fp->pos;
}

FRESULT f_sync(FIL *fp)
{
    FAKE_SD.file_sync_calls++;
    FAKE_SD.file_op_total++;
    if (file_slot_of(fp) < 0) {
        return FR_INT_ERR;
    }
    if (esp_sd_stub_f_sync_rc != 0) {
        return (FRESULT)esp_sd_stub_f_sync_rc;
    }
    return FR_OK;
}

FRESULT f_truncate(FIL *fp)
{
    int slot = file_slot_of(fp);
    FAKE_SD.file_truncate_calls++;
    FAKE_SD.file_op_total++;
    if (slot < 0) {
        return FR_INT_ERR;
    }
    if (FAKE_SD.read_only) {
        return FR_WRITE_PROTECTED; /* medium-level WP verdict (ff.c)       */
    }
    if (esp_sd_stub_f_truncate_rc != 0) {
        return (FRESULT)esp_sd_stub_f_truncate_rc;
    }
    /* ff.c truncates AT the file pointer and never extends; the suite
     * asserts the adapter positioned first.                               */
    FAKE_SD.sdk_truncate_at_pos = (int)fp->pos;
    return (fsd_file_truncate(slot, (uint64_t)fp->pos) == 0) ? FR_OK
                                                             : FR_DISK_ERR;
}

FRESULT f_close(FIL *fp)
{
    int i;
    FAKE_SD.file_close_calls++;
    FAKE_SD.file_op_total++;
    if (fp == NULL || fp->slot <= 0 || fp->slot > STUB_MAX_OPEN) {
        return FR_INT_ERR;
    }
    i = fp->slot - 1;
    if (esp_sd_stub_f_close_rc != 0) {
        s_open_slots[i] = -1; /* FatFs releases the object even on error    */
        return (FRESULT)esp_sd_stub_f_close_rc;
    }
    s_open_slots[i] = -1;
    if (FAKE_SD.open_count > 0u) {
        FAKE_SD.open_count--;
    }
    fp->slot = 0;
    return FR_OK;
}

FRESULT f_unlink(const char *path)
{
    int drive = -1;
    const char *vol = strip_drive(path, &drive);
    FAKE_SD.file_remove_calls++;
    FAKE_SD.file_op_total++;
    if (path != NULL) {
        strncpy(FAKE_SD.sdk_last_unlink_full, path,
                sizeof(FAKE_SD.sdk_last_unlink_full) - 1u);
        FAKE_SD.sdk_last_unlink_full[sizeof(FAKE_SD.sdk_last_unlink_full) -
                                     1u] = '\0';
    }
    if (vol == NULL) {
        return FR_NO_PATH;
    }
    if (drive != 0) {
        return FR_INVALID_DRIVE;
    }
    if (esp_sd_stub_f_unlink_rc != 0) {
        return (FRESULT)esp_sd_stub_f_unlink_rc;
    }
    return (fsd_file_remove(vol) == 0) ? FR_OK : FR_NO_FILE;
}

FRESULT f_mount(FATFS *fs, const char *path, BYTE opt)
{
    /* ff.c f_mount: fs==NULL + opt=1 FORCE-unmounts the drive's volume —
     * exactly what the adapter's partial-registration rollback needs.  */
    (void)opt;
    FAKE_SD.fs_force_unmount_calls++;
    if (path == NULL) {
        return FR_INT_ERR;
    }
    if (fs == NULL && s_registered_pdrv >= 0) {
        s_registered_pdrv = -1;
        FAKE_SD.sdk_mounted = 0;
    }
    return FR_OK;
}

FRESULT f_getfree(const char *path, DWORD *nclst, FATFS **fat)
{
    if (esp_sd_stub_getfree_rc != 0) {
        return (FRESULT)esp_sd_stub_getfree_rc;
    }
    /* Faithful to ff.c: a drive answers only while a volume object is
     * mounted on it (this stub registers at most one, pdrv 0). The
     * adapter's rollback scan therefore sees reality, not a free pass. */
    if (s_registered_pdrv < 0 || path == NULL || path[0] != '0') {
        return FR_NOT_READY; /* no volume mounted on that drive            */
    }
    s_volume.fs_type = FAKE_SD.sdk_fs_type;
    if (nclst != NULL) {
        *nclst = 1000u;
    }
    if (fat != NULL) {
        *fat = &s_volume;
    }
    return FR_OK;
}

/* ---- the monotonic clock the adapter reads ------------------------------ */

int64_t esp_timer_get_time(void)
{
    uint64_t v = s_now;
    s_now += FAKE_STEP_US;
    return (int64_t)v;
}

#endif /* !ESP_PLATFORM */
