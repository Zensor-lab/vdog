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
int esp_sd_stub_f_mkdir_rc;  /* stage 1.5 scripted faces (0 = off)           */
int esp_sd_stub_f_rename_rc;
int esp_sd_stub_f_opendir_rc, esp_sd_stub_f_readdir_rc,
    esp_sd_stub_f_closedir_rc, esp_sd_stub_f_stat_rc; /* stage 1.6 faces    */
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
static FATFS s_foreign_volume;   /* an UNRELATED healthy volume (R2-1)      */
static int s_registered_pdrv = -1;
static int s_ctx_alive;          /* save_ctx step landed (get_sd_ctx truth) */
static sdmmc_card_t *s_ctx_card; /* the card the live ctx belongs to         */
static int s_ctx_count;          /* live SD contexts (R3-3 leak evidence)    */
static int s_ctx_overflow;       /* save_ctx hit the bounded ctx array       */
static int s_path_alive;         /* the /sdcard vfs registration is up       */
#define STUB_CTX_MAX 4           /* pinned s_ctx[] is bounded by FF_VOLUMES  */

/* ---- pinned ff_diskio registry model (reviews 1.4 R2-1 + R3-2) ---------- *
 * TWO tables, exactly as pinned: diskio_sdmmc.c keeps s_cards[] (the card
 * pointer ff_diskio_get_pdrv_card scans), diskio.c keeps the callback
 * impls[] that ff_diskio_register(d, NULL) frees. The pinned unregister
 * clears ONLY the impls entry — s_cards[] is NEVER cleared, so a stale
 * card binding can outlive its registration and alias a future card
 * allocation. The model reproduces that (clearing it here masked the two
 * ownership defects the Reviewer found): a stale match makes
 * ff_diskio_get_pdrv_card unsafe alone, so the adapter must tie cleanup to
 * the registration ACQUIRED BY THE CURRENT MOUNT ATTEMPT (drive from
 * ff_diskio_get_drive + a registration count delta), which is what the
 * tests below pin. */
#define STUB_FF_VOLUMES 16
static sdmmc_card_t *s_diskio_card[STUB_FF_VOLUMES]; /* pinned s_cards[]     */
static int s_impl_alive[STUB_FF_VOLUMES];            /* pinned diskio impls[]*/
static int s_vol_alive[STUB_FF_VOLUMES];     /* FatFs volume registered     */
/* Review 1.4 R6-1 fidelity: the pinned esp_vfs_fat_register calloc's ONE
 * fat_ctx per mount and the FatFs volume object is EMBEDDED in it
 * (vfs_fat.c:60); esp_vfs_fat_unregister_path frees it (vfs_fat.c:265).
 * A FatFs[] entry still pointing into a freed fat_ctx is a use-after-
 * free the moment ff.c:3766-3782 touches it (reads cfs->win, ff_memfree
 * on it, writes cfs->fs_type = 0). The round-6 model used a STATIC
 * s_volume, which made that UAF invisible; the stub now separates the
 * BINDING from the BACKING STORE liveness and COUNTS every dereference
 * of a dangling FatFs[] entry.                                            */
static int s_fatfs_bound[STUB_FF_VOLUMES];   /* FatFs[d] != NULL            */
static int s_fatfs_dangling[STUB_FF_VOLUMES];/* ... and its fat_ctx is GONE */
static int s_ctxfs_alive[STUB_FF_VOLUMES];   /* this mount's fat_ctx alive  */
static int s_path_owner = -1;                /* drive whose path owns the ctx */
static int s_uaf_faults;                     /* ff.c-dereferences-freed ops */
int esp_sd_stub_uaf_faults(void) { return s_uaf_faults; }
void esp_sd_stub_reset_uaf(void) { s_uaf_faults = 0; }

/* pinned esp_vfs_fat_unregister_path's free(fat_ctx) as the FatFs[]
 * table experiences it: the embedded volume object becomes dangling
 * while the entry stays non-NULL (ff.c only clears it on f_mount).    */
static void stub_free_fat_ctx(int d)
{
    if (d < 0 || d >= STUB_FF_VOLUMES || !s_ctxfs_alive[d]) {
        return; /* double unregister_path is a no-op (pinned s_fat_ctxs)   */
    }
    s_ctxfs_alive[d] = 0;
    if (s_fatfs_bound[d]) {
        s_fatfs_dangling[d] = 1; /* FatFs[d] now names freed heap           */
    }
}

/* ff.c:3765-3782 f_mount(NULL, "d:",0): a NULL entry is skipped (safe);
 * a LIVE one is released cleanly; a DANGLING one is a UAF — counted.   */
static void stub_fatfs_unregister(BYTE d)
{
    if (d >= STUB_FF_VOLUMES || !s_fatfs_bound[d]) {
        return; /* pinned: if (cfs) { ... } — NULL is a safe no-op         */
    }
    if (s_fatfs_dangling[d] || !s_ctxfs_alive[d]) {
        s_uaf_faults++; /* reading/freeing cfs->win in freed memory        */
    }
    s_fatfs_bound[d] = 0;
    s_fatfs_dangling[d] = 0;
}
static int s_force_unmount[STUB_FF_VOLUMES]; /* f_mount(NULL,"d:",.) calls  */
static int s_diskio_unreg[STUB_FF_VOLUMES];  /* ff_diskio_register(d,NULL)  */
static int s_foreign_drv = -1;               /* drive of the unrelated vol  */

int esp_sd_stub_mount_fail_mid;   /* mount_internal-style self-clean fail   */
/* Review 1.4 R5-1 injection: non-zero makes esp_vfs_fat_sdcard_unmount
 * run the COMPLETE pinned body — including the count-1 card free and
 * host deinit — and then return THIS value, exactly like the pinned
 * esp_vfs_fat_unregister_path status arriving AFTER the free
 * (vfs_fat_sdmmc.c:468-474). The adapter must not free the card again. */
int esp_sd_stub_unmount_path_rc;
/* Review 1.4 R5-2a fidelity: pinned spi_bus_free answers
 * ESP_ERR_INVALID_STATE while an SDSPI device is still attached. The
 * stub tracks the attach pair so a leaked device wedges the bus in the
 * emulation exactly as it does on hardware.                             */
static int s_dev_attached;
int esp_sd_stub_bus_free_last_rc;
int esp_sd_stub_dev_attached(void) { return s_dev_attached; }
int esp_sd_stub_leak_registration; /* 1: the unmount leaves the pinned stale
                                    * s_cards[] binding in place (R3-2 face:
                                    * a leaked registration aliasing a card
                                    * address that gets reallocated)        */
/* Review 1.4 R4-3 windows: callbacks run INSIDE the pinned cleanup ops so
 * a test can grab the pad mid-flush / right at the hardware release.     */
void (*esp_sd_stub_f_sync_cb)(void);        /* every f_sync                */
void (*esp_sd_stub_host_deinit_cb)(void);   /* host release in unmount     */
/* R5-2c window: runs inside esp_vfs_fat_mount_initialized AFTER the
 * registration lands and BEFORE the (injectable) late save_ctx failure —
 * lets a test plant a foreign s_cards[] binding on the attempt's card.  */
void (*esp_sd_stub_mount_mid_cb)(sdmmc_card_t *card);
static int s_binding_clear[STUB_FF_VOLUMES];/* register_sdmmc(d, NULL) hits */
int esp_sd_stub_mount_fail_early; /* mount_prepare fail: NOTHING registered */

/* pinned diskio.c ff_diskio_get_drive: the LOWEST drive with no callback
 * impl — the exact algorithm mount_prepare_mem uses to choose the drive,
 * so an adapter that asks here learns which drive THIS attempt will take. */
int esp_sd_stub_registered_pdrv(void) { return s_registered_pdrv; }
int esp_sd_stub_vol_alive(int drv)
{
    return (drv >= 0 && drv < STUB_FF_VOLUMES) ? s_vol_alive[drv] : 0;
}

int esp_sd_stub_drv_alive(int drv) /* pinned: does drive d hold callbacks?  */
{
    return (drv >= 0 && drv < STUB_FF_VOLUMES) ? s_impl_alive[drv] : 0;
}

esp_err_t ff_diskio_get_drive(BYTE *out_pdrv)
{
    int d;
    if (out_pdrv == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    for (d = 0; d < STUB_FF_VOLUMES; ++d) {
        if (!s_impl_alive[d]) {
            *out_pdrv = (BYTE)d;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND; /* FF_DRV_NOT_USED: mount_prepare fails      */
}

static int stub_first_free_drv(void)
{
    BYTE d = 0xFFu;
    return (ff_diskio_get_drive(&d) == ESP_OK) ? (int)d : -1;
}

/* pinned ff_diskio_register_sdmmc: binds the card pointer AND the impls
 * entry together (diskio_sdmmc.c:124-136). */
static void stub_register_sdmmc(int d, sdmmc_card_t *card)
{
    if (d >= 0 && d < STUB_FF_VOLUMES) {
        if (s_diskio_card[d] != NULL && card == NULL) {
            s_binding_clear[d]++;
        }
        s_diskio_card[d] = card;   /* never cleared again — pinned          */
        s_impl_alive[d] = 1;
    }
}

/* Public pinned entry (diskio_sdmmc.h): the ADAPTER blanks a stale binding
 * on its OWN drive via ff_diskio_register_sdmmc(d, NULL) — the pinned
 * write is unconditional (diskio_sdmmc.c:133) and installs the sdmmc
 * callback, which the adapter's next ff_diskio_unregister blanks again.  */
void ff_diskio_register_sdmmc(unsigned char pdrv, sdmmc_card_t *card)
{
    stub_register_sdmmc((int)pdrv, card);
}

/* How often the adapter blanked a live binding on THIS drive (R4-2). */
int esp_sd_stub_binding_clear_calls(int drv)
{
    return (drv >= 0 && drv < STUB_FF_VOLUMES) ? s_binding_clear[drv] : 0;
}

BYTE ff_diskio_get_pdrv_card(const sdmmc_card_t *card)
{
    int d;
    if (card != NULL) {
        for (d = 0; d < STUB_FF_VOLUMES; ++d) {
            if (s_diskio_card[d] == (sdmmc_card_t *)card) {
                return (BYTE)d; /* pinned diskio_sdmmc.c semantics          */
            }
        }
    }
    return (BYTE)0xff;
}

BYTE ff_diskio_get_pdrv_cnt_card(const sdmmc_card_t *card)
{
    int d;
    BYTE n = 0;
    if (card != NULL) {
        for (d = 0; d < STUB_FF_VOLUMES; ++d) {
            if (s_diskio_card[d] == (sdmmc_card_t *)card) {
                n++;
            }
        }
    }
    return n;
}

void ff_diskio_register(BYTE pdrv, const void *impl)
{
    /* Pinned diskio.c:67 + diskio_impl.h: unregistering frees ONLY the
     * callback impls[] entry; s_cards[] keeps the (now stale) card pointer
     * forever — the pinned behavior the adapter must be robust against. */
    if (pdrv >= STUB_FF_VOLUMES) {
        return;
    }
    if (impl == NULL) {
        if (s_impl_alive[pdrv]) {
            s_diskio_unreg[pdrv]++;
            FAKE_SD.sdk_diskio_unreg_calls++;
        }
        s_impl_alive[pdrv] = 0;
        return;
    }
    /* registration with a card binding happens only via the mount path */
}

/* ---- R3-2 / R3-3 test surfaces ---------------------------------------- */
int esp_sd_stub_ctx_count(void)      { return s_ctx_count; }
int esp_sd_stub_ctx_overflow(void)   { return s_ctx_overflow; }
int esp_sd_stub_impl_alive(int drv)
{
    return (drv >= 0 && drv < STUB_FF_VOLUMES) ? s_impl_alive[drv] : 0;
}
/* Plant a stale s_cards[] binding (simulates a previous session's leaked
 * registration aliasing a card address; the adapter must ignore it). */
void esp_sd_stub_plant_stale_card(int drv, const sdmmc_card_t *p)
{
    if (drv >= 0 && drv < STUB_FF_VOLUMES) {
        s_diskio_card[drv] = (sdmmc_card_t *)p;
    }
}

void esp_sd_stub_clear_planted(int drv)
{
    if (drv >= 0 && drv < STUB_FF_VOLUMES) {
        s_diskio_card[drv] = NULL;
    }
}

/* Drive count for a card pointer — the RAW pinned s_cards[] scan answer
 * (it counts stale bindings too; tests use it to prove what the scan
 * would have said). */
unsigned char esp_sd_stub_drv_cnt_card(const sdmmc_card_t *card)
{
    return (unsigned char)ff_diskio_get_pdrv_cnt_card(card);
}

/* Give a drive live callback impls whose card binding is `p` — simulates
 * a FOREIGN filesystem that owns the drive while a stale binding (or no
 * binding) sits in s_cards[], so drive assignment shifts and the stale
 * scan answer points at a live neighbor (R3-2). */
void esp_sd_stub_set_stale_impl(int drv, const sdmmc_card_t *p)
{
    if (drv >= 0 && drv < STUB_FF_VOLUMES) {
        s_impl_alive[drv] = (p != NULL) ? 1 : 0;
        s_diskio_card[drv] = (sdmmc_card_t *)p;
    }
}

/* Drive whose f_mount(NULL, ...) calls the tests must watch (R2-1). */
int esp_sd_stub_open_slots_in_use(void)
{
    int i, n = 0;
    for (i = 0; i < STUB_MAX_OPEN; ++i) {
        if (s_open_slots[i] >= 0) {
            n++;
        }
    }
    return n;
}

/* The drive the single-volume file model lives on: OUR registered drive
 * while mounted (an unrelated volume shifts it off 0, R2-1), else 0. */
static int stub_file_drive(void)
{
    return (s_registered_pdrv >= 0) ? s_registered_pdrv : 0;
}

int esp_sd_stub_force_unmount_calls(int drv)
{
    return (drv >= 0 && drv < STUB_FF_VOLUMES) ? s_force_unmount[drv] : 0;
}
int esp_sd_stub_diskio_unreg_calls(int drv)
{
    return (drv >= 0 && drv < STUB_FF_VOLUMES) ? s_diskio_unreg[drv] : 0;
}

/* Install an UNRELATED healthy FatFs volume (flash FATFS, second socket…)
 * on drive 0 before any SD mount: the rollback under test must never
 * touch it (f_getfree keeps succeeding there, force-unmount stays 0).  */
void esp_sd_stub_mount_foreign_volume(void)
{
    s_foreign_drv = 0;
    s_vol_alive[0] = 1;
    s_impl_alive[0] = 1; /* its callbacks are live: get_drive skips drive 0 */
    s_foreign_volume.fs_type = 3;
    s_foreign_volume.volbase = 0u;
    s_fatfs_bound[0] = 1;      /* its own FatFs entry over its own fat_ctx */
    s_ctxfs_alive[0] = 1;
}
int esp_sd_stub_foreign_alive(void)
{
    return (s_foreign_drv >= 0) ? s_vol_alive[s_foreign_drv] : 0;
}

void esp_sd_stub_reset(void)
{
    esp_sd_stub_f_open_rc = 0;
    esp_sd_stub_f_write_rc = 0;
    esp_sd_stub_f_read_rc = 0;
    esp_sd_stub_f_sync_rc = 0;
    esp_sd_stub_f_truncate_rc = 0;
    esp_sd_stub_f_close_rc = 0;
    esp_sd_stub_f_mkdir_rc = 0;
    esp_sd_stub_f_rename_rc = 0;
    esp_sd_stub_f_opendir_rc = 0;
    esp_sd_stub_f_readdir_rc = 0;
    esp_sd_stub_f_closedir_rc = 0;
    esp_sd_stub_f_stat_rc = 0;
    esp_sd_stub_f_unlink_rc = 0;
    esp_sd_stub_f_lseek_rc = 0;
    esp_sd_stub_getfree_rc = 0;
    esp_sd_stub_fat_info_rc = 0;
    esp_sd_stub_f_write_short = 0;
    esp_sd_stub_f_lseek_clip = 0;
    esp_sd_stub_f_lseek_extend = 0;
    esp_sd_stub_get_status_rc = 0;
    esp_sd_stub_mount_fail_after_reg = 0;
    esp_sd_stub_mount_fail_mid = 0;
    esp_sd_stub_mount_fail_early = 0;
    esp_sd_stub_leak_registration = 0;
    esp_sd_stub_unmount_path_rc = 0;
    s_dev_attached = 0;
    esp_sd_stub_bus_free_last_rc = 0;
    s_now = 0ull;
    memset(s_open_slots, 0xFF, sizeof(s_open_slots));
    s_volume.fs_type = FAKE_SD.sdk_fs_type;
    s_volume.volbase = 0u;
    /* the whole registration world resets with the socket (R2-1)          */
    s_registered_pdrv = -1;
    s_ctx_alive = 0;
    s_ctx_card = NULL;
    s_ctx_count = 0;
    s_ctx_overflow = 0;
    s_path_alive = 0;
    s_foreign_drv = -1;
    memset(s_impl_alive, 0, sizeof(s_impl_alive));
    memset(s_diskio_card, 0, sizeof(s_diskio_card));
    memset(s_vol_alive, 0, sizeof(s_vol_alive));
    memset(s_force_unmount, 0, sizeof(s_force_unmount));
    memset(s_diskio_unreg, 0, sizeof(s_diskio_unreg));
    memset(s_fatfs_bound, 0, sizeof(s_fatfs_bound));
    memset(s_fatfs_dangling, 0, sizeof(s_fatfs_dangling));
    memset(s_ctxfs_alive, 0, sizeof(s_ctxfs_alive));
    s_path_owner = -1;
    s_uaf_faults = 0;
    memset(s_binding_clear, 0, sizeof(s_binding_clear));
    esp_sd_stub_f_sync_cb = NULL;
    esp_sd_stub_host_deinit_cb = NULL;
    esp_sd_stub_mount_mid_cb = NULL;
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
    /* Pinned driver/spi_master.c: the bus refuses to free while any
     * device is still attached (review 1.4 R5-2a: an adapter that
     * forgets sdspi_host_remove_device wedges SPI2_HOST on hardware —
     * the emulation must fail the same way).                           */
    if (s_dev_attached > 0) {
        esp_sd_stub_bus_free_last_rc = (int)ESP_ERR_INVALID_STATE;
        return ESP_ERR_INVALID_STATE;
    }
    esp_sd_stub_bus_free_last_rc = 0;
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
    s_dev_attached++; /* attached until sdspi_host_remove_device            */
    *out_handle = 7; /* arbitrary live handle                                */
    return ESP_OK;
}

esp_err_t sdspi_host_remove_device(sdspi_dev_handle_t handle)
{
    (void)handle;
    FAKE_SD.sdk_dev_remove_calls++;
    if (s_dev_attached > 0) {
        s_dev_attached--;
    }
    return ESP_OK; /* pinned signature returns esp_err_t                     */
}

esp_err_t sdspi_host_deinit(void)
{
    FAKE_SD.sdk_host_deinit_calls++;
    if (esp_sd_stub_host_deinit_cb != NULL) {
        esp_sd_stub_host_deinit_cb(); /* R4-3: right at the hw release        */
    }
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
    if (sector_count == 1u) {
        uint8_t installed[512];
        if (fake_sd_lookup_sector((uint64_t)start_sector, installed)) {
            memcpy(dst, installed, 512u); /* R2-4 installed-sector table    */
            return ESP_OK;
        }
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

/* ---- review 1.4 R2-4: the mount DECISION is derived from the installed
 * bytes with a port of the pinned ff.c check_fs + find_volume + the
 * mount_fat32 geometry block (ff.c 3369-3660). The old model let a preset
 * "mount result" hide fixtures real FatFs rejects, and let FatFs land on a
 * different volume than the core had classified. No presets here: LBA 0 is
 * checked first as SFD, then the four partition STARTS in table order with
 * NO boot-flag and NO type filter — exactly ff.c's (and deliberately NOT
 * the core classifier's boot/type discipline). */
static uint16_t st_le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t st_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int stub_read_image(uint64_t lba, uint8_t *out)
{
    if (lba == 0ull) {
        memcpy(out, FAKE_SD.lba0, 512u);
        return 1;
    }
    if (FAKE_SD.image == FSD_IMG_MBR && FAKE_SD.vbr_valid &&
        lba == (uint64_t)FAKE_SD.part_lba) {
        memcpy(out, FAKE_SD.vbr, 512u);
        return 1;
    }
    return fake_sd_lookup_sector(lba, out);
}

/* ff.c check_fs: 0 FAT VBR, 2 not-FAT valid BS, 3 not-FAT invalid BS,
 * 4 unreadable (disk error). exFAT is compiled out (CONFIG_FATFS_FS_EXFAT
 * n in the pinned SDK), exactly like the target build. */
static unsigned stub_check_fs(const uint8_t *w)
{
    const uint16_t sign = st_le16(w + 510u);
    const uint8_t b = w[0];

    if (b == 0xEBu || b == 0xE9u || b == 0xE8u) {
        if (sign == 0xAA55u && memcmp(w + 82u, "FAT32   ", 8u) == 0) {
            return 0u; /* It is an FAT32 VBR — the marker ff.c REQUIRES */
        }
        {
            const uint16_t ws = st_le16(w + 11u);
            const uint8_t spc = w[13u];
            if ((ws & (ws - 1u)) == 0u && ws >= 512u && ws <= 4096u &&
                spc != 0u && (spc & (spc - 1u)) == 0u &&
                st_le16(w + 14u) != 0u &&
                (unsigned)w[16u] - 1u <= 1u &&
                st_le16(w + 17u) != 0u &&
                (st_le16(w + 19u) >= 4u || st_le32(w + 32u) >= 0x10000u) &&
                st_le16(w + 22u) != 0u) {
                return 0u; /* presumable legacy FAT VBR (FAT12/16)          */
            }
        }
    }
    return (sign == 0xAA55u) ? 2u : 3u;
}

/* ff.c mount_fat32 geometry block: returns FS_FAT12/16/32 (1/2/3) or 0. */
static int stub_fat_geometry(const uint8_t *w)
{
    uint32_t fasize, tsect, nclst;
    uint64_t fas, sysect, used;
    uint8_t nf, spc;
    uint16_t root, nrsv;

    if (st_le16(w + 11u) != 512u) {
        return 0;
    }
    fasize = st_le16(w + 22u);
    if (fasize == 0u) {
        fasize = st_le32(w + 36u);
    }
    nf = w[16u];
    if (nf != 1u && nf != 2u) {
        return 0;
    }
    if (nf == 2u && fasize > 0xFFFFFFFFu / 2u) {
        return 0; /* CVE-hardening guard in the pinned ff.c               */
    }
    fas = (uint64_t)fasize * nf;
    spc = w[13u];
    if (spc == 0u || (spc & (spc - 1u))) {
        return 0;
    }
    root = st_le16(w + 17u);
    if (root % 16u) {
        return 0;
    }
    tsect = st_le16(w + 19u);
    if (tsect == 0u) {
        tsect = st_le32(w + 32u);
    }
    nrsv = st_le16(w + 14u);
    if (nrsv == 0u) {
        return 0;
    }
    sysect = (uint64_t)nrsv + fas + (uint64_t)(root / 16u);
    if (tsect < sysect) {
        return 0;
    }
    nclst = (uint32_t)(((uint64_t)tsect - sysect) / spc);
    if (nclst == 0u) {
        return 0;
    }
    if (nclst > 65524u) {
        /* FAT32: revision 0.0, root dir in the cluster heap at a REAL
         * cluster, and the FAT must cover its entry table (szbfat).    */
        uint32_t rootclus = st_le32(w + 44u);
        uint64_t need = (((uint64_t)nclst + 2ull) * 4ull + 511ull) / 512ull;
        if (st_le16(w + 42u) != 0u) { /* BPB_FSVer32 (ff.c:121), not 64    */
            return 0;
        }
        if (root != 0u) {
            return 0;
        }
        if (rootclus < 2u || (uint64_t)rootclus >= (uint64_t)nclst + 2ull) {
            return 0;
        }
        if ((uint64_t)fasize < need) {
            return 0;
        }
        (void)used;
        return 3;
    }
    return (nclst <= 4085u) ? 1 : 2;
}

struct stub_vol {
    int found;    /* an FAT VBR was selected                              */
    int fmt;      /* 1/2/3 = FAT12/16/32                                  */
    uint32_t volbase;
};

static struct stub_vol stub_find_volume(void)
{
    struct stub_vol v;
    uint8_t w[512];
    unsigned fmt, i;
    uint32_t mbr_pt[4];

    memset(&v, 0, sizeof(v));
    fmt = stub_check_fs(FAKE_SD.lba0);          /* SFD check on LBA 0      */
    if (fmt != 2u) {
        if (fmt == 0u) {
            if (stub_read_image(0ull, w) &&
                (v.fmt = stub_fat_geometry(w)) != 0) {
                v.found = 1;
                v.volbase = 0u;
            }
        }
        return v; /* fmt 0 handled above; 2 falls through to the scan;
                   * 3 (or geometry-refused SFD after the pinned
                   * FR_NO_FILESYSTEM) = not mounted                       */
    }
    for (i = 0u; i < 4u; ++i) {
        mbr_pt[i] = st_le32(FAKE_SD.lba0 + 446u + i * 16u + 8u);
    }
    i = 0u;
    do {
        if (mbr_pt[i] == 0u) {
            fmt = 3u;
        } else if (!stub_read_image((uint64_t)mbr_pt[i], w)) {
            fmt = 4u; /* disk error: ff.c returns 4 -> mount fails         */
        } else {
            fmt = stub_check_fs(w);
        }
    } while (fmt >= 2u && ++i < 4u);
    if (fmt == 0u) {
        v.fmt = stub_fat_geometry(w);
        if (v.fmt != 0) {
            v.found = 1;
            v.volbase = mbr_pt[i];
        }
    }
    return v;
}

esp_err_t esp_vfs_fat_mount_initialized(sdmmc_card_t *card,
                                        const char *base_path,
                                        const esp_vfs_fat_mount_config_t *cfg)
{
    struct stub_vol v;
    int pdrv;

    FAKE_SD.sdk_vfs_mount_calls++;
    FAKE_SD.fs_mount_calls++;
    if (card == NULL || base_path == NULL || cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    FAKE_SD.sdk_format_flag = cfg->format_if_mount_failed ? 1 : 0;
    FAKE_SD.sdk_max_files = cfg->max_files;
    FAKE_SD.sdk_disk_status_check = cfg->disk_status_check_enable ? 1 : 0;
    if (esp_sd_stub_mount_fail_early != 0) {
        /* mount_prepare_mem failure (no free drive / strdup OOM): the
         * pinned code returns BEFORE any registration — nothing here is
         * registered and NOTHING may be unwound (R2-1 early face).       */
        return ESP_ERR_NO_MEM;
    }
    if (FAKE_SD.sdk_mount_rc != 0) {
        return (esp_err_t)FAKE_SD.sdk_mount_rc;
    }
    if (!FAKE_SD.present) {
        return ESP_ERR_NOT_FOUND;
    }
    /* mount_prepare_mem: claim the first free drive (an unrelated mounted
     * volume shifts ours — the R2-1 counterexample).                     */
    pdrv = stub_first_free_drv();
    if (pdrv < 0) {
        return ESP_ERR_NO_MEM;
    }
    /* esp_vfs_fat_mount_internal step 1: bind the disk I/O to THIS card
     * (pinned ff_diskio_register_sdmmc: card table + callback table).    */
    stub_register_sdmmc(pdrv, card);
    /* The mount DECISION from the installed bytes (R2-4). */
    v = stub_find_volume();
    if (!v.found) {
        /* ff.c f_mount FR_NO_FILESYSTEM -> pinned mount_internal's fail
         * label calls ff_diskio_unregister(pdrv): the CALLBACK entry dies,
         * but s_cards[] keeps the pointer forever (pinned) — a stale
         * alias the adapter must not trust (R3-2).                        */
        (void)ff_diskio_register((BYTE)pdrv, NULL);
        return ESP_FAIL;
    }
    if (esp_sd_stub_mount_fail_mid != 0) {
        /* esp_vfs_fat_mount_internal failure (vfs register / f_mount):
         * same pinned self-clean — impl dropped, card table entry stale. */
        (void)ff_diskio_register((BYTE)pdrv, NULL);
        return ESP_FAIL;
    }
    s_vol_alive[pdrv] = 1;
    s_path_alive = 1; /* esp_vfs_fat_register claimed the vfs path          */
    s_volume.fs_type = (FAKE_SD.sdk_fs_type >= 0) ? FAKE_SD.sdk_fs_type
                                                  : v.fmt;
    s_volume.volbase = v.volbase;
    s_registered_pdrv = pdrv;
    s_fatfs_bound[pdrv] = 1;   /* f_mount registered the embedded object   */
    s_ctxfs_alive[pdrv] = 1;   /* mount_prepare calloc'd the fat_ctx       */
    s_fatfs_dangling[pdrv] = 0;
    s_path_owner = pdrv;       /* the VFS path owns THIS mount's fat_ctx   */
    FAKE_SD.sdk_mounted = 1;
    if (esp_sd_stub_mount_mid_cb != NULL) {
        esp_sd_stub_mount_mid_cb(card); /* R5-2c: plant a foreign binding  */
    }
    if (esp_sd_stub_mount_fail_after_reg > 0) {
        /* Pinned esp_vfs_fat_save_ctx calloc OOM (vfs_fat_sdmmc.c:425):
         * volume + VFS path + diskio binding STAY registered (its cleanup
         * only frees dup_path) while get_sd_ctx(card) answers NULL. The
         * adapter must unwind exactly THIS drive — diskio included, or
         * the registration outlives the card (R2-1 late face).           */
        FAKE_SD.sdk_ctx_registered = 0;
        s_ctx_alive = 0;
        return ESP_FAIL;
    }
    /* esp_vfs_fat_save_ctx: the ctx lives in its OWN bounded array
     * (vfs_fat_sdmmc.c:195-221), independent of the volume/path/diskio
     * registrations — unregistering the path must never drop it (R3-3). */
    if (s_ctx_count >= STUB_CTX_MAX) {
        s_ctx_overflow = 1; /* pinned assert(ctx_id != FF_VOLUMES) face    */
        FAKE_SD.sdk_ctx_registered = 0;
        s_ctx_alive = 0;
        s_ctx_card = NULL;
        return ESP_ERR_NO_MEM;
    }
    FAKE_SD.sdk_ctx_registered = 1;
    s_ctx_alive = 1;
    s_ctx_card = card;
    s_ctx_count++;
    return ESP_OK;
}

vfs_fat_sd_ctx_t *get_vfs_fat_get_sd_ctx(const sdmmc_card_t *card)
{
    static vfs_fat_sd_ctx_t s_ctx;
    if (s_registered_pdrv < 0 || card == NULL || !s_ctx_alive ||
        s_ctx_card != card) {
        return NULL; /* never mounted, ctx gone, or the ctx is another card */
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
    /* [1.8] record WHICH volume was asked for: the adapter must question
     * its own mount point, never another volume that happens to be mounted. */
    if (base_path != NULL) {
        size_t bn = strlen(base_path);
        if (bn >= sizeof(FAKE_SD.sdk_fat_info_base)) {
            bn = sizeof(FAKE_SD.sdk_fat_info_base) - 1u;
        }
        memcpy(FAKE_SD.sdk_fat_info_base, base_path, bn);
        FAKE_SD.sdk_fat_info_base[bn] = '\0';
    }
    *out_total_bytes = FAKE_SD.fs_total;
    *out_free_bytes = FAKE_SD.fs_free;
    return ESP_OK;
}

esp_err_t esp_vfs_fat_unregister_path(const char *base_path)
{
    /* Pinned split-half rollback primitive: drops ONLY OUR FatFs volume
     * registration + vfs mapping (ctx freed); the bus and card stay. An
     * unclaimed path answers NOT_FOUND harmlessly — it can never reach
     * across to another volume's registration (R2-1).                    */
    (void)base_path;
    if (!s_path_alive) {
        return ESP_ERR_NOT_FOUND; /* no /sdcard registration of OURS to drop */
    }
    FAKE_SD.sdk_fatfs_unmount_calls++;
    FAKE_SD.sdk_mounted = 0;
    stub_free_fat_ctx(s_path_owner); /* pinned free(fat_ctx), vfs_fat.c:265 */
    if (s_path_owner == s_registered_pdrv) {
        /* f_mount(NULL) has not cleared the binding? FatFs[owner] is now
         * DANGLING — the exact R6-1 state; the next f_mount on it is a
         * counted UAF.                                                    */
    }
    s_path_owner = -1;
    s_path_alive = 0;
    if (s_registered_pdrv >= 0) {
        s_vol_alive[s_registered_pdrv] = 0;
        s_registered_pdrv = -1;
    }
    /* The SD context (vfs_fat_sdmmc.c's own s_ctx[] array) is NOT dropped
     * here: pinned esp_vfs_fat_unregister_path never touches it (R3-3). */
    return ESP_OK;
}

esp_err_t esp_vfs_fat_sdcard_unmount(const char *base_path, sdmmc_card_t *card)
{
    /* Pinned esp_vfs_fat_sdcard_unmount (vfs_fat_sdmmc.c:477): the CTX is
     * checked and freed FIRST (get_context_id_by_card; a stranger card or
     * a dead ctx answers INVALID_ARG and nothing comes down), then
     * unmount_card_core takes the volume + callback entry (never the
     * s_cards[] binding — pinned) and, for a lone registration, the host
     * device and the card itself. */
    BYTE pdrv;
    BYTE cnt;
    int reg_drv;
    (void)base_path;
    if (card == NULL || !s_ctx_alive || s_ctx_card != card) {
        return ESP_ERR_INVALID_ARG;
    }
    reg_drv = s_path_owner; /* the mount's fat_ctx — freed at the end of
                             * unmount_card_core via unregister_path       */
    s_ctx_alive = 0;
    s_ctx_card = NULL;
    if (s_ctx_count > 0) {
        s_ctx_count--;
    }
    FAKE_SD.sdk_ctx_registered = 0;
    cnt = ff_diskio_get_pdrv_cnt_card(card);
    if (cnt == 0u) {
        return ESP_ERR_INVALID_ARG;
    }
    pdrv = ff_diskio_get_pdrv_card(card);
    FAKE_SD.sdk_vfs_unmount_calls++;
    FAKE_SD.fs_unmount_calls++;
    FAKE_SD.sdk_mounted = 0;
    if (s_registered_pdrv == (int)pdrv) {
        s_registered_pdrv = -1;
    }
    s_vol_alive[pdrv] = 0;
    s_path_alive = 0;
    FAKE_SD.sdk_fatfs_unmount_calls++;
    FAKE_SD.fs_force_unmount_calls++; /* pinned calls f_mount(0, drv, 0)    */
    s_force_unmount[pdrv]++;
    stub_fatfs_unregister(pdrv); /* ff.c unregisters THAT drive's object —
                                  * the LOWEST binding, possibly not ours  */
    /* Pinned unmount_card_core calls ff_diskio_unregister(pdrv) — which
     * clears the CALLBACK table ONLY. s_cards[] keeps its binding here
     * forever (diskio_sdmmc.c clears it nowhere): blanking it is the
     * ADAPTER's job on a drive it owns (review 1.4 R4-2). The leak knob
     * models a foreign component that never even released the callbacks. */
    if (!esp_sd_stub_leak_registration) {
        (void)ff_diskio_register(pdrv, NULL); /* callback table only        */
    }
    if (cnt == 1u) {
        /* pinned: call_host_deinit + free(card) for a lone registration    */
        FAKE_SD.sdk_dev_remove_calls++;
        if (s_dev_attached > 0) {
            s_dev_attached--; /* pinned call_host_deinit -> remove_device   */
        }
        free(card);
    }
    /* unmount_card_core's LAST step is esp_vfs_fat_unregister_path ->
     * free(fat_ctx) (vfs_fat.c:265), whatever drive it unmounted. Any
     * FatFs[] entry still bound to it becomes DANGLING (R6-1).          */
    stub_free_fat_ctx(reg_drv);
    if (s_path_owner == reg_drv) {
        s_path_owner = -1;
    }
    /* Review 1.4 R5-1: the pinned wrapper's status comes from
     * esp_vfs_fat_unregister_path INSIDE unmount_card_core — i.e. AFTER
     * the card free above. The knob injects exactly that face.          */
    if (esp_sd_stub_unmount_path_rc != 0) {
        return (esp_err_t)esp_sd_stub_unmount_path_rc;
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
    if (fp == NULL || vol == NULL || drive != stub_file_drive()) {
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
    if (esp_sd_stub_f_sync_cb != NULL) {
        esp_sd_stub_f_sync_cb(); /* R4-3: pad window probe mid-flush         */
    }
    if (file_slot_of(fp) < 0) {
        return FR_INT_ERR;
    }
    if (!FAKE_SD.present) {
        return FR_DISK_ERR; /* dead medium: the pinned diskio cannot sync  */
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
    if (!FAKE_SD.present) {
        return FR_DISK_ERR; /* dead medium: f_truncate's IO step fails     */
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
    {
        const int slot = s_open_slots[i]; /* before the release below      */
        if (esp_sd_stub_f_close_rc != 0) {
            s_open_slots[i] = -1; /* FatFs releases the object even on error    */
            return (FRESULT)esp_sd_stub_f_close_rc;
        }
        s_open_slots[i] = -1;
        if (FAKE_SD.open_count > 0u) {
            FAKE_SD.open_count--;
        }
        /* [R1-M3] The per-file open count must balance f_open's
         * fsd_file_open increment: an object that is CLOSED is not OPEN,
         * and the faithful f_unlink/f_rename below answer DENIED while a
         * file is live.                                                  */
        if (slot >= 0 && FAKE_SD.files[slot].open_cnt > 0u) {
            FAKE_SD.files[slot].open_cnt--;
        }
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
    if (drive != stub_file_drive()) {
        return FR_INVALID_DRIVE;
    }
    if (esp_sd_stub_f_unlink_rc != 0) {
        return (FRESULT)esp_sd_stub_f_unlink_rc;
    }
    /* [R1-M3] Same model entry the driver face uses: refuses open files
     * and non-empty directories like a real volume, and COUNTS a
     * remove-of-OPEN that reached the driver — structural evidence.      */
    {
        const fsd_op_r r = fsd_remove_entry(vol);
        if (r == FSD_OP_DENIED) {
            if (fake_sd_file_is_open_test(vol)) {
                FAKE_SD.remove_open_violations++;
            }
            return FR_DENIED;
        }
        if (r == FSD_OP_NOENT) {
            return FR_NO_FILE;
        }
        return FR_OK;
    }
}

FRESULT f_mount(FATFS *fs, const char *path, BYTE opt)
{
    /* ff.c f_mount: fs==NULL releases THE DRIVE's volume — keyed by the
     * path's drive letter, so the adapter's tracked rollback can only
     * ever drop the volume its own pdrv names. A call landing on the
     * FOREIGN drive is counted separately and must stay at zero.       */
    int d;
    (void)opt;
    if (path == NULL) {
        return FR_INT_ERR;
    }
    FAKE_SD.fs_force_unmount_calls++;
    if (path[0] < '0' || path[0] > '9') {
        return FR_INT_ERR;
    }
    d = path[0] - '0';
    if (fs == NULL) {
        s_force_unmount[d]++; /* per-drive evidence for the R2-1 asserts   */
        stub_fatfs_unregister((BYTE)d); /* ff.c:3766-3782; DANGLING binds
                                         * are COUNTED UAFs (review R6-1)  */
        if (d == s_registered_pdrv) {
            s_registered_pdrv = -1;
            s_vol_alive[d] = 0;
            FAKE_SD.sdk_mounted = 0;
        } else if (d == s_foreign_drv) {
            s_vol_alive[d] = 0;
            FAKE_SD.fs_force_unmount_foreign_calls++; /* R2-1 evidence    */
        }
    }
    return FR_OK;
}

FRESULT f_getfree(const char *path, DWORD *nclst, FATFS **fat)
{
    int d;
    if (path == NULL || path[0] < '0' || path[0] > '9') {
        return FR_NOT_READY;
    }
    d = path[0] - '0';
    if (d == s_foreign_drv && s_vol_alive[d]) {
        /* The unrelated healthy volume: always answers (the R2-1
         * counterexample must stay getfree-healthy while our card dies). */
        if (nclst != NULL) {
            *nclst = 999u;
        }
        if (fat != NULL) {
            *fat = &s_foreign_volume;
        }
        return FR_OK;
    }
    if (esp_sd_stub_getfree_rc != 0) {
        return (FRESULT)esp_sd_stub_getfree_rc;
    }
    /* Faithful to ff.c: a drive answers only while ITS volume object is
     * registered on it. Medium-dead cleanup scripts this to fail — the
     * old scan-based rollback could not even FIND its own volume then;
     * the tracked rollback does not care (R2-1). */
    if (s_registered_pdrv < 0 || d != s_registered_pdrv ||
        !s_vol_alive[d]) {
        return FR_NOT_READY; /* no volume mounted on that drive            */
    }
    if (nclst != NULL) {
        *nclst = 1000u;
    }
    if (fat != NULL) {
        *fat = &s_volume;
    }
    return FR_OK;
}

/* ---- the monotonic clock the adapter reads ------------------------------ */

static esp_sd_stub_timer_fn s_timer_override;

void esp_sd_stub_set_timer_override(esp_sd_stub_timer_fn fn)
{
    s_timer_override = fn;
}

int64_t esp_timer_get_time(void)
{
    uint64_t v;

    if (s_timer_override != NULL) {
        return s_timer_override();
    }
    v = s_now;
    s_now += FAKE_STEP_US;
    return (int64_t)v;
}


/* ---- stage 1.5 SDK-emulation additions (NEW symbols only: the frozen
 * f_open/f_read/f_write/f_sync/f_truncate/f_close/f_unlink above are the
 * 1.4 suite's, byte for byte) --------------------------------------------- */

FRESULT f_mkdir(const char *path)
{
    fsd_op_r r;
    int drive = -1;
    const char *vol;
    FAKE_SD.dir_make_calls++;
    if (path == NULL) {
        return FR_INT_ERR;
    }
    if (!FAKE_SD.present) {
        return FR_DISK_ERR;
    }
    if (FAKE_SD.read_only) {
        return FR_WRITE_PROTECTED;
    }
    /* [R1-M3] Same face-honesty as f_unlink above: the SDK path is the
     * drive-prefixed spelling and a path on ANOTHER volume must never
     * land on our card's model.                                            */
    vol = strip_drive(path, &drive);
    if (vol == NULL) {
        return FR_NO_PATH;
    }
    if (drive != stub_file_drive()) {
        return FR_INVALID_DRIVE;
    }
    if (esp_sd_stub_f_mkdir_rc != 0) {
        return (FRESULT)esp_sd_stub_f_mkdir_rc;
    }
    r = fsd_dir_make(vol);
    switch (r) {
        case FSD_OP_OK:     return FR_OK;
        case FSD_OP_EXISTS: return FR_EXIST;
        case FSD_OP_NOPATH: return FR_NO_PATH;
        case FSD_OP_DENIED: return FR_DENIED;
        default:            return FR_DISK_ERR;
    }
}

FRESULT f_rename(const char *path_old, const char *path_new)
{
    fsd_op_r r;
    int d_old = -1, d_new = -1;
    const char *vol_old;
    const char *vol_new;
    FAKE_SD.file_rename_calls++;
    if (path_old == NULL || path_new == NULL) {
        return FR_INT_ERR;
    }
    if (!FAKE_SD.present) {
        return FR_DISK_ERR;
    }
    if (FAKE_SD.read_only) {
        return FR_WRITE_PROTECTED;
    }
    /* [R1-M3] Drive hygiene identical to f_unlink: both operands must
     * resolve ON OUR volume, or the rename belongs to somebody else.    */
    vol_old = strip_drive(path_old, &d_old);
    vol_new = strip_drive(path_new, &d_new);
    if (vol_old == NULL || vol_new == NULL) {
        return FR_NO_PATH;
    }
    if (d_old != stub_file_drive() || d_new != stub_file_drive()) {
        return FR_INVALID_DRIVE;
    }
    if (esp_sd_stub_f_rename_rc != 0) {
        return (FRESULT)esp_sd_stub_f_rename_rc;
    }
    /* [R1-M3] A rename of an OPEN file counted here is a structural bug
     * in the caller (the core owns that refusal): count it exactly like
     * the driver-face fv_file_rename so either face can prove 0.         */
    if (fake_sd_file_is_open_test(vol_old) || fake_sd_file_is_open_test(vol_new)) {
        FAKE_SD.rename_open_violations++;
    }
    r = fsd_rename(vol_old, vol_new);
    switch (r) {
        case FSD_OP_OK:     return FR_OK;
        case FSD_OP_EXISTS: return FR_EXIST;
        case FSD_OP_NOENT:  return FR_NO_FILE;
        case FSD_OP_DENIED: return FR_DENIED;
        default:            return FR_DISK_ERR;
    }
}

/* ---- stage 1.6 SDK-emulation additions (this plan D2): the enumeration
 * surface. f_opendir is ff.c-faithful (lines 4791-4811 pinned by the
 * plan check): FR_NO_PATH answers for BOTH a missing path AND a regular
 * file; f_readdir never yields "." / ".." (the model has no such nodes). */

FRESULT f_opendir(FF_DIR *dp, const char *path)
{
    int drive = -1;
    uint8_t is_dir = 0u;
    uint64_t size = 0ull;
    const char *vol;

    FAKE_SD.dir_open_calls++;
    if (dp == NULL || path == NULL) {
        return FR_INT_ERR;
    }
    dp->dir_slot = -1;
    dp->idx = 0u;
    if (!FAKE_SD.present) {
        return FR_DISK_ERR;
    }
    vol = strip_drive(path, &drive);
    if (vol == NULL) {
        return FR_NO_PATH;
    }
    if (drive != stub_file_drive()) {
        return FR_INVALID_DRIVE;
    }
    if (esp_sd_stub_f_opendir_rc != 0) {
        return (FRESULT)esp_sd_stub_f_opendir_rc;
    }
    if (fsd_stat_any(vol, &is_dir, &size) != 0 || is_dir == 0u) {
        return FR_NO_PATH; /* missing OR a regular file — both [H1]       */
    }
    dp->dir_slot = 0; /* host model: enumeration needs no live slot       */
    dp->idx = 0u;
    strncpy(dp->path, vol, sizeof(dp->path) - 1u);
    dp->path[sizeof(dp->path) - 1u] = '\0';
    return FR_OK;
}

FRESULT f_readdir(FF_DIR *dp, FILINFO *fp)
{
    char nm[260];
    uint8_t is_dir = 0u;
    uint64_t size = 0ull;

    FAKE_SD.dir_read_calls++;
    if (dp == NULL || fp == NULL || dp->dir_slot < 0) {
        return FR_INVALID_OBJECT;
    }
    if (!FAKE_SD.present) {
        return FR_DISK_ERR;
    }
    if (esp_sd_stub_f_readdir_rc != 0) {
        return (FRESULT)esp_sd_stub_f_readdir_rc;
    }
    /* The directory path was captured at open; one DIR enumerates one
     * path and is closed before any rename/remove (the core owns that
     * ordering — FF_FS_LOCK = 0 mirror). */
    if (fsd_dir_child_at(dp->path, dp->idx, nm, sizeof(nm), &size,
                         &is_dir) != 0) {
        fp->fname[0] = '\0'; /* repeatable EOF (ff.c semantics)            */
        fp->fsize = 0;
        fp->fattrib = 0;
        return FR_OK;
    }
    dp->idx++;
    fp->fname[sizeof(fp->fname) - 1u] = '\0';
    {
        size_t k = 0u;
        while (k + 1u < sizeof(fp->fname) && nm[k] != '\0') {
            fp->fname[k] = nm[k];
            k++;
        }
        fp->fname[k] = '\0';
        if (nm[k] != '\0') {
            return FR_INT_ERR; /* overlong even for FILINFO: never truncate */
        }
    }
    fp->fattrib = (is_dir != 0u) ? AM_DIR : 0u;
    fp->fsize = (FSIZE_t)size;
    return FR_OK;
}

FRESULT f_closedir(FF_DIR *dp)
{
    FAKE_SD.dir_close_calls++;
    if (dp == NULL || dp->dir_slot < 0) {
        return FR_INVALID_OBJECT;
    }
    if (esp_sd_stub_f_closedir_rc != 0) {
        return (FRESULT)esp_sd_stub_f_closedir_rc;
    }
    dp->dir_slot = -1;
    dp->idx = 0u;
    return FR_OK;
}

FRESULT f_stat(const char *path, FILINFO *fp)
{
    int drive = -1;
    uint8_t is_dir = 0u;
    uint64_t size = 0ull;
    const char *vol;

    FAKE_SD.stat_calls++;
    if (path == NULL || fp == NULL) {
        return FR_INT_ERR;
    }
    if (!FAKE_SD.present) {
        return FR_DISK_ERR;
    }
    vol = strip_drive(path, &drive);
    if (vol == NULL) {
        return FR_NO_PATH;
    }
    if (drive != stub_file_drive()) {
        return FR_INVALID_DRIVE;
    }
    if (esp_sd_stub_f_stat_rc != 0) {
        return (FRESULT)esp_sd_stub_f_stat_rc;
    }
    if (fsd_stat_any(vol, &is_dir, &size) != 0) {
        return FR_NO_FILE;
    }
    fp->fattrib = (is_dir != 0u) ? AM_DIR : 0u;
    fp->fsize = (FSIZE_t)size;
    fp->fname[0] = '\0';
    return FR_OK;
}

#endif /* !ESP_PLATFORM */
