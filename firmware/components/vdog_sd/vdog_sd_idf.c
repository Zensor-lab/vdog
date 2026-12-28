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
#include "freertos/semphr.h"
#include "sdmmc_cmd.h"
#include "vfs_fat_internal.h" /* pinned IDF 6.1 split: mount on a probed card */
#include "diskio_sdmmc.h"   /* ff_diskio_get_pdrv_card (review 1.4 R2-1)     */
#include "diskio.h"        /* ff_diskio_get_drive: THIS attempt's drive (R3-2)*/
#include "diskio_impl.h"    /* ff_diskio_unregister = ff_diskio_register(x,0)*/

/* The pinned RAM-only card-binding counter (diskio_sdmmc.c:148) is
 * declared in the fatfs component's PRIVATE header, which an application
 * include path does not carry — declare the exact pinned prototype here
 * so the board build never relies on an implicit declaration (the host
 * stub header repeats the same line; duplicate compatible declarations
 * are legal).  */
extern BYTE ff_diskio_get_pdrv_cnt_card(const sdmmc_card_t *card);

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

/* Review 1.4 R1-5 — single live adapter owner for the physical socket.
 * s_hw/s_files are process-wide (one socket), so a SECOND vdog_sd_idf_t
 * with its own core/LED-gate/token must never mount over, unmount or
 * shut down the first handle's live session. setup() claims ownership;
 * every lifecycle forward from a non-owner handle is refused. */
static vdog_sd_idf_t *s_owner;

/* Review 1.4 R1-5 — pad serialization. The pinned sdspi host is NOT
 * thread safe, and the CS pad is the same wire the user LED drives: the
 * mutex spans the whole raw bring-up (bus init through the CS pull-up)
 * and every lifecycle teardown step, so a pad check made under this lock
 * cannot have an SD mount race its GPIO effect (see the
 * vdog_sd_idf_led_effect_begin/end pair, which takes the same lock
 * around the reserve + the effect's GPIO window). */
static SemaphoreHandle_t s_pad_lock;
static int s_pad_takes; /* observable: prove no lock/unlock imbalance      */
static int s_pad_gives;

/* Review 1.4 R2-2: RECURSIVE (the raw bring-up and the lifecycle wrappers
 * nest on this same lock) and FAILURE-PROPAGATING — a lifecycle step that
 * cannot serialize the pad must fail, never run unprotected. Creation is
 * eager in setup() on the owner task; the lazy branch below stays only as
 * defence in depth and reports failure instead of continuing. */
static int pad_lock(void)
{
    if (s_pad_lock == NULL) {
        s_pad_lock = xSemaphoreCreateRecursiveMutex();
        if (s_pad_lock == NULL) {
            return -1;
        }
    }
    if (xSemaphoreTakeRecursive(s_pad_lock, portMAX_DELAY) != pdTRUE) {
        return -1;
    }
    s_pad_takes++;
    return 0;
}

static void pad_unlock(void)
{
    if (s_pad_lock != NULL) {
        if (xSemaphoreGiveRecursive(s_pad_lock) == pdTRUE) {
            s_pad_gives++;
        }
    }
}

#ifndef ESP_PLATFORM
/* Host-test observability (single-threaded model): the mutex wrapper's
 * counters prove every pad_lock() is matched by a pad_unlock(). */
void vdog_sd_idf_pad_lock_stats(int *held, int *takes, int *gives)
{
    stub_semaphore_t *st = (stub_semaphore_t *)s_pad_lock;
    if (held != NULL) {
        *held = (st != NULL) ? st->held : 0; /* nesting depth of the owner */
    }
    if (takes != NULL) {
        *takes = s_pad_takes;
    }
    if (gives != NULL) {
        *gives = s_pad_gives;
    }
}
#endif /* !ESP_PLATFORM */

typedef struct {
    FIL file;
    uint8_t used;
    uint8_t wrote;               /* opened FA_WRITE: close must f_sync     */
    uint32_t gen;                /* file ids are (slot+1, generation)     */
} vdog_sd_file_slot_t;

static vdog_sd_file_slot_t s_files[VDOG_SD_IDF_MAX_FILES];

/* Stage 1.6 (this plan D2): open-directory slots + open-stat probe, on
 * the SAME stamped (slot+1, generation) id discipline as s_files so the
 * core's open-dir ledger can never alias a recycled enumeration. Bounded:
 * the catalog opens at most one dir at a time; the table is generous. */
#define VDOG_SD_IDF_MAX_DIRS 4u
typedef struct {
    FF_DIR dir;   /* pinned IDF ff.h names the dir object FF_DIR */
    uint8_t used;
    uint32_t gen;                /* dir ids are (slot+1, generation)       */
} vdog_sd_dir_slot_t;

static vdog_sd_dir_slot_t s_dirs[VDOG_SD_IDF_MAX_DIRS];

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
    /* Review 1.4 R1-5: one live adapter per physical socket. A second
     * handle has its own core/LED gate but shares s_hw and s_files, so
     * its mount/unmount/shutdown could tear down the live owner's mount
     * and mount over it. Only the un-owned socket accepts a new owner. */
    if (s_owner != NULL) {
        return VDOG_ERR_SD_STATE;
    }
    /* Review 1.4 R2-2: create the pad mutex HERE, on the single owner
     * task, before any other task can reach pad_lock() — first-use
     * creation across tasks races (two creators, one winner, one leak).
     * Without the lock no lifecycle proceeds. */
    if (s_pad_lock == NULL) {
        s_pad_lock = xSemaphoreCreateRecursiveMutex();
        if (s_pad_lock == NULL) {
            return VDOG_ERR_SD_LOCK;
        }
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
        s_owner = a;        /* claims the physical socket (single owner)    */
    }
    return rc;
}

int vdog_sd_idf_setup_prefix(vdog_sd_idf_t *a, const char *record_prefix)
{
    size_t n;
    if (a == NULL || record_prefix == NULL || record_prefix[0] == '\0') {
        return VDOG_ERR_INVALID_ARG;
    }
    if (a->setup_done == 0u || vdog_sd_state(&a->core) != VDOG_SD_READY) {
        return VDOG_ERR_SD_STATE;
    }
    n = 0u;
    while (record_prefix[n] != '\0') {
        n++;
    }
    if (n > VDOG_SD_PATH_MAX || record_prefix[0] != '/') {
        return VDOG_ERR_INVALID_ARG;
    }
    a->core.cfg.record_prefix = record_prefix;
    a->core.prefix_clean =
        (record_prefix[n - 1u] == '/') ? 1u : 0u;
    return VDOG_OK;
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

/* Completion-order stamp for telemetry: recorded at the FatFs op
 * boundary, so the most recent completed class is exact even when
 * several classes advance between telemetry polls. Only the class
 * (and that a stamp exists) is tracked; durations come from the
 * vdog_sd core's per-class stats, so a multi-chunk op reports the
 * core's whole-op last_us, not one driver sub-call. */
static uint32_t s_sd_last_class;
static uint8_t s_sd_have_last;
static void sd_note_completed(uint32_t cls, int64_t t0)
{
    /* t0 is read at the op boundary (as before) so the core's
     * measured elapsed includes this driver call; only the class
     * is stored — the duration comes from the core's stats. */
    (void)t0;
    (void)esp_timer_get_time();
    s_sd_last_class = cls;
    s_sd_have_last = 1u;
}
int vdog_sd_idf_last_completed(uint32_t *cls)
{
    if (cls == NULL || !s_sd_have_last) {
        return 0;
    }
    *cls = s_sd_last_class;
    return 1;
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
 * reporting NO_CARD there would make a good card look pulled. A TIMEOUT
 * is its own honest face (review 1.4 R1-11): it must reach the core as
 * DRV_TIMEOUT so the planned IO_STALL row is reachable on target — the
 * measured-clock stall transition is the host-side twin of this path. */
static int map_read_err(esp_err_t err)
{
    if (err == ESP_OK) {
        return VDOG_SD_DRV_OK;
    }
    if (err == ESP_ERR_NO_MEM) {
        return VDOG_SD_DRV_NO_MEM;
    }
    if (err == ESP_ERR_TIMEOUT) {
        return VDOG_SD_DRV_TIMEOUT;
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

static int probe_locked(void *ctx, vdog_sd_card_info_t *out)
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

static int drv_probe(void *ctx, vdog_sd_card_info_t *out)
{
    int rc;
    if (out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    /* The whole raw bring-up — including the CS pull-up and the sdspi
     * attach that starts driving GPIO21 — is one pad-ownership window
     * (review 1.4 R1-5): no LED effect that was checked under this lock
     * can have its write raced by these calls. Serialized or refused
     * (review 1.4 R2-2). */
    if (pad_lock() != 0) {
        /* sd_note_completed re-reads the clock itself. */
        sd_note_completed(0u, 0);
        return VDOG_SD_DRV_NO_MEM;
    }
    rc = probe_locked(ctx, out);
    /* Round 8: the core times probe into stats.mount, so stamp the
     * mount class on every completion, success or refusal alike. */
    sd_note_completed(0u, 0);
    pad_unlock();
    return rc;
}

static int drv_read_blocks(void *ctx, uint64_t sector, uint32_t count,
                           uint8_t *dst)
{
    esp_err_t err;

    (void)ctx;
    if (s_hw.card == NULL || dst == NULL) {
        /* Round 8: classification reads are timed into stats.mount. */
        sd_note_completed(0u, 0);
        return VDOG_SD_DRV_STATE;
    }
    if (s_hw.card->csd.capacity > 0 && /* positive BEFORE any uint64 cast
                                        * (R6 polish: a negative int would
                                        * otherwise look enormous).        */
        (sector >= (uint64_t)s_hw.card->csd.capacity ||
         (uint64_t)count >
             (uint64_t)s_hw.card->csd.capacity - sector)) {
        /* A crafted/rotten table can never push a read command past the
         * card's own capacity (plan v2 F4). Review 1.4 R5 cleanup: the
         * subtraction is guarded by the sector < capacity test, so the
         * uint64 sum can never wrap past the check.                    */
        sd_note_completed(0u, 0);
        return VDOG_SD_DRV_STATE;
    }
    err = sdmmc_read_sectors(s_hw.card, dst, (size_t)sector, (size_t)count);
    if (err != ESP_OK) {
        s_diag.last_probe_err = (int)err;
    }
    /* Round 8: stamp the mount class on every classification read,
     * including refusals the core then rejects before fs_mount. */
    sd_note_completed(0u, 0);
    return map_read_err(err);
}

static int drv_fs_unmount(void *ctx);

static int card_deinit_locked(void *ctx)
{
    (void)ctx;
    if (s_hw.mounted) {
        /* Belt and braces: a half-abandoned session must never wedge the
         * socket. The vfs unmount owns the card free + device release in
         * this state, so take that path rather than refusing forever. */
        (void)drv_fs_unmount(ctx);
    }
    /* Review 1.4 R5-2c: the device release is NOT nested under the
     * card pointer. A parked buffer (card == NULL by design: a stale
     * s_cards[] binding still names the address) or a card the pinned
     * unmount refused to free must never strand the SDSPI device —
     * real IDF spi_bus_free() answers ESP_ERR_INVALID_STATE while a
     * device is attached, wedging SPI2_HOST until reboot.              */
    if (s_hw.slot_inited) {
        (void)sdspi_host_remove_device(s_hw.slot);
        s_hw.slot_inited = 0u;
    }
    if (s_hw.card != NULL) {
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

static int drv_card_deinit(void *ctx)
{
    int rc;
    if (pad_lock() != 0) {
        /* the teardown window must be serialized too (review 1.4 R2-2)   */
        return VDOG_SD_DRV_NO_MEM;
    }
    rc = card_deinit_locked(ctx);
    pad_unlock();
    return rc;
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

/* Registration ledger (reviews 1.4 R3-2 + R4-1 + R4-2).
 * The pinned diskio layer (diskio_sdmmc.c) writes s_cards[] ONLY from
 * ff_diskio_register_sdmmc and clears it NEVER: not ff_diskio_unregister
 * (which frees only the callback table), not the pinned mount self-clean,
 * not the pinned normal unmount (which additionally frees the card itself
 * for a lone registration). A freed card buffer therefore stays named by a
 * stale binding forever — and when the heap hands that address to the NEXT
 * card, the pinned card-pointer scans answer for the stale (lower) drive:
 * the next esp_vfs_fat_sdcard_unmount decrements the wrong count, skips
 * the host + card release, and leaves the real callbacks live.
 *
 * The ledger keeps the adapter's OWN record, in RAM and independent of the
 * medium: which drive the pinned ff_diskio_get_drive handed each attempt
 * (an exclusive hand-off while the pad lock is held), and which card
 * buffers must stay pinned because a stale binding could still alias the
 * address. A pinned buffer is freed the moment the last binding naming it
 * provably vanishes (the RAM scan ff_diskio_get_pdrv_cnt_card answers 0),
 * so transient failures RECYCLE slots — there is no lifetime quota that
 * can disable mounting until reboot. A buffer that must be pinned with no
 * slot left is leaked on purpose: an honest bounded leak beats freeing a
 * buffer a live binding still names.                                    */
#define VDOG_SD_IDF_REG_MAX 8u
typedef struct {
    sdmmc_card_t *card; /* pinned buffer kept away from the heap            */
    BYTE pdrv;          /* drive the binding named this buffer under        */
    uint8_t pinned;     /* buffer alive on purpose: stale binding possible  */
} vdog_sd_reg_t;
static vdog_sd_reg_t s_reg[VDOG_SD_IDF_REG_MAX];
static BYTE s_live_pdrv = 0xFFu; /* drive of the CURRENT live mount         */
static BYTE s_mine[16];          /* drives ever handed to THIS adapter only */
static unsigned s_mine_n;

static int reg_drive_is_mine(BYTE d)
{
    unsigned i;
    for (i = 0u; i < s_mine_n; ++i) {
        if (s_mine[i] == d) {
            return 1;
        }
    }
    return 0;
}

static void reg_mark_mine(BYTE d)
{
    if (!reg_drive_is_mine(d) &&
        s_mine_n < (sizeof(s_mine) / sizeof(s_mine[0]))) {
        s_mine[s_mine_n++] = d;
    }
}

/* Return pinned buffers to the heap once NO s_cards[] binding names the
 * address anymore (pure RAM scan): by pinned scan semantics nothing can
 * ever answer for that address again, so reuse aliases nothing.          */
static void reg_sweep(void)
{
    unsigned i;
    for (i = 0u; i < VDOG_SD_IDF_REG_MAX; ++i) {
        if (s_reg[i].pinned && s_reg[i].card != NULL &&
            ff_diskio_get_pdrv_cnt_card(s_reg[i].card) == 0u) {
            free(s_reg[i].card);
            s_reg[i].card = NULL;
            s_reg[i].pinned = 0u;
            s_reg[i].pdrv = 0xFFu;
        }
    }
}

static int reg_park(sdmmc_card_t *card, BYTE pdrv)
{
    unsigned i;
    if (card == NULL) {
        return 0;
    }
    reg_sweep();
    for (i = 0u; i < VDOG_SD_IDF_REG_MAX; ++i) {
        if (s_reg[i].card == NULL) {
            s_reg[i].card = card;
            s_reg[i].pdrv = pdrv;
            s_reg[i].pinned = 1u;
            return 0;
        }
    }
    return -1; /* caller LEAKS the buffer rather than free an aliased one   */
}

int vdog_sd_idf_card_quarantine_count(void)
{
    unsigned i;
    int n = 0;
    for (i = 0u; i < VDOG_SD_IDF_REG_MAX; ++i) {
        if (s_reg[i].pinned && s_reg[i].card != NULL) {
            n++;
        }
    }
    return n;
}

#ifndef ESP_PLATFORM
void vdog_sd_idf_host_reset_quarantine(void)
{
    /* Host suites share one process: drop the ledger wholesale (the cases
     * own the buffers' fates; never free from here).                     */
    memset(s_reg, 0, sizeof(s_reg));
    s_live_pdrv = 0xFFu;
    s_mine_n = 0u;
}
#endif

/* Take down the registration THIS attempt left on OUR drive (review 1.4
 * R4-2): volume down, VFS path out, callback table out — AND the one
 * piece the pinned layer never clears, the s_cards[] binding. The pinned
 * ff_diskio_register_sdmmc(pdrv, NULL) blanks the binding (its write is
 * unconditional, diskio_sdmmc.c:133) and installs the sdmmc callback,
 * which the immediately-following ff_diskio_unregister blanks again.
 * Every step is RAM bookkeeping — none of it can fail or be fooled by a
 * dead or removed medium (the review 1.4 R4-1 requirement) — and the
 * whole take-down only ever runs on a drive ff_diskio_get_drive handed to
 * THIS adapter: a foreign drive's tables are never touched.              */
static void fs_take_down_registration(BYTE pdrv)
{
    char drv[3];
    if (pdrv == 0xFFu || !reg_drive_is_mine(pdrv)) {
        return;
    }
    drv[0] = (char)('0' + (int)pdrv);
    drv[1] = ':';
    drv[2] = 0;
    (void)f_mount(NULL, drv, 0u);         /* the pinned cleanup's own call   */
    (void)esp_vfs_fat_unregister_path(VDOG_SD_IDF_BASE_PATH);
    (void)ff_diskio_unregister(pdrv);     /* callback table (not s_cards)    */
    ff_diskio_register_sdmmc(pdrv, NULL); /* blanks the s_cards[] binding    */
    (void)ff_diskio_unregister(pdrv);     /* ... and the callback again      */
}

/* Roll back a HALF-registered mount (reviews 1.4 R1-6 + R2-1 + R3-2 +
 * R4-1). Attribution is pure RAM: does the drive ff_diskio_get_drive
 * handed THIS attempt still hold callbacks (re-ask get_drive: it must NOT
 * answer `want` again), and does any s_cards[] binding name our card (the
 * RAM scan ff_diskio_get_pdrv_cnt_card)? The medium is NEVER consulted:
 * the pinned f_getfree checks card status inside find_volume and can even
 * scan the FAT, so on a removed or failing card it reports failure for a
 * volume that IS registered — gating the take-down on it (round-4 design)
 * left live callbacks plus a mounted-volume flag naming a card the core
 * had already freed (the Reviewer's FR_NOT_READY injection).
 * Nothing registered and nothing bound — the early/mid face: nothing is
 * touched, and an unrelated lower-numbered healthy volume stays exactly
 * as it was. The buffer may only return to the heap when NO binding names
 * it; otherwise it is PINNED (registry) and recycled by reg_sweep once
 * the binding provably vanishes.                                         */
static void fs_rollback_partial_volume(BYTE want, int ours)
{
    BYTE again = 0xFFu;
    int impl_held;
    int bindings;

    if (ours && want != 0xFFu) {
        impl_held = (ff_diskio_get_drive(&again) != ESP_OK) || (again != want);
        bindings = (s_hw.card != NULL)
                       ? (int)ff_diskio_get_pdrv_cnt_card(s_hw.card)
                       : 0;
        if (impl_held || bindings > 0) {
            fs_take_down_registration(want);
        }
    }
    if (s_hw.card != NULL &&
        ff_diskio_get_pdrv_cnt_card(s_hw.card) != 0u) {
        if (reg_park(s_hw.card, want) == 0) {
            s_hw.card = NULL; /* pinned: the release path must not free it   */
        } else {
            s_hw.card = NULL; /* pool full: leak rather than alias (R4-2)    */
        }
    }
    s_hw.mounted = 0u; /* nothing survives for the core's rollback to free  */
}

static int drv_fs_mount(void *ctx, vdog_sd_fs_info_t *out,
                        uint64_t expect_volbase)
{
    esp_vfs_fat_mount_config_t mc;
    vfs_fat_sd_ctx_t *c;
    BYTE want = 0xFFu;  /* the drive THIS attempt takes (R3-2)              */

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
        esp_err_t err;

        reg_sweep(); /* recycle buffers whose bindings provably vanished    */
        /* Review 1.4 R4-2: a card buffer a LEAKED binding still names is
         * radioactive — the pinned card-pointer scans would answer for the
         * stale drive over ours. Refuse THIS attempt; transient by nature
         * (the next attempt gets a fresh address, slots recycle), never a
         * lockout-until-reboot.                                            */
        if (s_hw.card != NULL &&
            ff_diskio_get_pdrv_cnt_card(s_hw.card) != 0u) {
            s_diag.last_mount_err = (int)ESP_ERR_NO_MEM;
            sd_note_completed(0u, esp_timer_get_time());
            return VDOG_SD_DRV_NO_MEM; /* aliased address: refuse, retry ok */
        }
        /* Which drive will THIS attempt take — the pinned mount_prepare_mem
         * picks via this very call, so the answer is attributable (R3-2).
         * The hand-off is exclusive while the pad lock is held.           */
        if (ff_diskio_get_drive(&want) != ESP_OK) {
            want = 0xFFu; /* no free drive: early-failure face             */
        } else {
            reg_mark_mine(want);
        }
        {
            int64_t mount_t0 = esp_timer_get_time();
            err = esp_vfs_fat_mount_initialized(s_hw.card,
                                                VDOG_SD_IDF_BASE_PATH,
                                                &mc);
            /* M11: record mount completions (success AND failure) in
             * completion order so a newer mount is never masked by
             * an older file op. */
            sd_note_completed(0u, mount_t0);
        }
        s_diag.last_mount_err = (int)err;
        if (err != ESP_OK) {
            /* A failed mount must never have formatted anything: the flag
             * above is false and no format helper exists in this file.
             * The raw classification already refused unformatted media,
             * so a mount failure here reads as transport, not corruption.
             * Reviews 1.4 R1-6/R2-1/R3-2/R4-1: the pinned mount_initialized
             * can fail AFTER registration (late save_ctx face), so unwind
             * ONLY what THIS attempt left behind — attributed in RAM,
             * never by touching the medium.                              */
            fs_rollback_partial_volume(want, 1);
            return (err == ESP_ERR_NO_MEM) ? VDOG_SD_DRV_NO_MEM
                                           : VDOG_SD_DRV_IO;
        }
        /* Success: the volume is mounted and registered on `want`. Record
         * the live registration for the unmount take-down (RAM only).   */
        s_live_pdrv = want;
    }
    s_hw.mounted = 1u;

    /* Review 1.4 R3-3: the SD context (pinned vfs_fat_sdmmc.c's own
     * bounded s_ctx[] array, allocated by save_ctx) must be CHECKED AND
     * RELEASED CORRECTLY before anything else runs — and once a context
     * exists, only the COMPLETE mounted teardown (esp_vfs_fat_sdcard_
     * unmount: ctx freed, volume down, path out, callbacks out, host +
     * card released when the card owns the lone registration) may take
     * the mount down. The partial trio leaves the ctx alive holding the
     * card the core is about to free; repeated refusals would then
     * exhaust the ctx array and hit the SDK allocation assert. Capacity
     * is queried LAST, only after the mount is known trustworthy. */
    c = get_vfs_fat_get_sd_ctx(s_hw.card);
    if (c == NULL || c->fs == NULL) {
        /* Late ctx failure AFTER mount reported success (reviews 1.4
         * R1-6 + R3-2): no ctx ever landed, so the ordinary unmount
         * cannot route through it — unwind exactly what THIS attempt
         * acquired (drive `want`, attributed in pure RAM: get_drive
         * re-ask + the s_cards[] binding count — never the medium,
         * review 1.4 R4-1). */
        s_diag.last_mount_err = (int)ESP_ERR_NOT_FOUND;
        sd_note_completed(0u, esp_timer_get_time());
        fs_rollback_partial_volume(want, 1); /* RAM-attributed take-down     */
        return VDOG_SD_DRV_IO;
    }
    /* Review 1.4 R2-4: FatFs picked its volume by its own rules —
     * check_fs(LBA 0) first, then a raw scan of the four partition
     * STARTS in table order, with no boot-flag and no type filter
     * (pinned ff.c find_volume). A crafted or rotten MBR can land it
     * on a volume the raw classifier never validated. fs->volbase is
     * the LBA ff.c actually mounted; a mismatch means those bytes were
     * never classified — refuse with the FULL mounted teardown (the ctx
     * is alive: R3-3) before a single file op. */
    if ((uint64_t)c->fs->volbase != expect_volbase) {
        s_diag.last_mount_err = (int)ESP_ERR_NOT_FOUND;
        /* The ctx is alive: the COMPLETE mounted teardown, including the
         * post-unmount s_cards[] take-down the pinned layer never does
         * (R4-2) — one code path with drv_fs_unmount, review 1.4 R3-3.  */
        sd_note_completed(0u, esp_timer_get_time());
        (void)drv_fs_unmount(NULL);
        return VDOG_SD_DRV_CORRUPT_FS;
    }
    /* The FatFs fs_type cross-check comes from the mounted volume object
     * itself — never from a hard-coded drive string (a second FatFs volume
     * registered first would move ours elsewhere). */
    out->fs_hint = VDOG_SD_FS_UNKNOWN;
    switch (c->fs->fs_type) {
        case FS_FAT32: out->fs_hint = VDOG_SD_FS_FAT32; break;
        case FS_FAT16: out->fs_hint = VDOG_SD_FS_FAT16; break;
        case FS_FAT12: out->fs_hint = VDOG_SD_FS_FAT12; break;
        default:       out->fs_hint = VDOG_SD_FS_UNKNOWN; break;
    }
    /* MEASURED volume facts (esp_vfs_fat_info: 64-bit totals) — last. */
    {
        uint64_t total = 0u;
        uint64_t freeb = 0u;
        esp_err_t err = esp_vfs_fat_info(VDOG_SD_IDF_BASE_PATH, &total, &freeb);
        if (err != ESP_OK) {
            s_diag.last_mount_err = (int)err;
            sd_note_completed(0u, esp_timer_get_time());
            /* The ctx EXISTS here: complete mounted teardown, or the
             * context, volume, VFS registration, SPI bus and card leak
             * until reboot (the core never saw this step). */
            (void)drv_fs_unmount(NULL);
            return VDOG_SD_DRV_IO;
        }
        out->total_bytes = total;
        out->free_bytes = freeb;
    }
    return VDOG_SD_DRV_OK;
}

static int drv_fs_unmount(void *ctx)
{
    BYTE pdrv = s_live_pdrv; /* the drive recorded at mount success          */
    BYTE cnt_pre;
    int had_ctx;
    int sdk_freed;
    esp_err_t uret;
    (void)ctx;
    if (!s_hw.mounted) {
        return VDOG_SD_DRV_OK; /* idempotent                                 */
    }
    cnt_pre = (s_hw.card != NULL)
                  ? ff_diskio_get_pdrv_cnt_card(s_hw.card)
                  : 0u;
    /* Review 1.4 R5-1: the free decision is the CONTEXT + binding count
     * seen BEFORE the call, NEVER the returned status. Pinned
     * esp_vfs_fat_sdcard_unmount frees the ctx, then unmount_card_core
     * frees the card AND calls call_host_deinit at count 1 — and only
     * THEN esp_vfs_fat_unregister_path's status comes back
     * (vfs_fat_sdmmc.c:454-492). A non-OK uret with had_ctx && count 1
     * therefore describes an ALREADY-FREED card: freeing it again here
     * (the round-5 else-branch) was a double free.                       */
    had_ctx = (s_hw.card != NULL &&
               get_vfs_fat_get_sd_ctx(s_hw.card) != NULL);
    /* Review 1.4 R6-1 (the R5-2b UAF): tear down OUR OWN drive's FatFs
     * entry HERE, while the fat_ctx that object lives inside is still
     * ALIVE. The pinned unmount_card_core unmounts
     * ff_diskio_get_pdrv_card(card) — the LOWEST binding naming the
     * card — and then esp_vfs_fat_unregister_path frees the fat_ctx
     * (vfs_fat.c:265; the FATFS object is EMBEDDED in fat_ctx at :60).
     * With a lower stale alias the core unmounts the WRONG drive, so
     * calling f_mount(NULL,"N:") only afterwards dereferences the
     * freed object: ff.c:3766-3782 reads cfs->win, ff_memfree()s it
     * (double free of the dynamic window) and writes cfs->fs_type = 0
     * into freed heap. Clearing ours first is exactly safe: ff.c:3765
     * skips a drive whose FatFs entry is already NULL, so the core's
     * own f_mount(0, drv, 0) — and every later take-down step — become
     * no-ops on our drive.                                              */
    if (pdrv != 0xFFu && reg_drive_is_mine(pdrv)) {
        char pre[3];
        pre[0] = (char)('0' + (int)pdrv);
        pre[1] = ':';
        pre[2] = 0;
        (void)f_mount(NULL, pre, 0u);
    }
    uret = esp_vfs_fat_sdcard_unmount(VDOG_SD_IDF_BASE_PATH, s_hw.card);
    s_hw.mounted = 0u;
    s_live_pdrv = 0xFFu;
    sdk_freed = (had_ctx && cnt_pre == 1u);
    if (sdk_freed) {
        /* The pinned path freed the card AND released the host device
         * (count was exactly 1, so the drive it took down is OURS).
         * Blank the s_cards[] binding it leaves behind so the freed
         * address comes back COLD (R4-2); if the wrapper still refused
         * (unregister_path status arrived after the free), finish the
         * take-down ourselves — same single code path, idempotent.    */
        if (uret != ESP_OK) {
            fs_take_down_registration(pdrv);
        } else if (pdrv != 0xFFu && reg_drive_is_mine(pdrv)) {
            ff_diskio_register_sdmmc(pdrv, NULL);
            (void)ff_diskio_unregister(pdrv);
        }
        s_hw.card = NULL;
        s_hw.slot_inited = 0u; /* call_host_deinit really ran            */
    } else if (s_hw.card != NULL) {
        /* The pinned path released NOTHING: no ctx (INVALID_ARG before
         * the core), count 0, or count > 1 — the ALIASED face where a
         * stale binding stole the count so the card free AND the host
         * deinit were skipped. Take OUR drive fully down through the
         * same take-down as the rollback: f_mount(NULL) FIRST so
         * FatFs[s_live_pdrv] cannot dangle — with a lower stale alias
         * the pinned core unmounted the WRONG (lowest) drive and freed
         * the volume object our FatFs slot still pointed at (review
         * 1.4 R5-2b) — then unregister + blank our binding. Decide the
         * buffer by what STILL names it: any surviving (foreign)
         * binding means PIN (leak over alias; the sweep recycles once
         * it provably vanishes); provably-unbound buffers are parked
         * too (R5 cleanup: a hot address goes through the ledger, not
         * straight back to the allocator). The SDSPI device was NOT
         * released by the pinned path in this face, so slot_inited
         * STAYS 1 and card_deinit_locked removes it (R5-2a: clearing
         * it here wedged SPI2_HOST forever).                            */
        fs_take_down_registration(pdrv);
        if (reg_park(s_hw.card, pdrv) != 0 &&
            ff_diskio_get_pdrv_cnt_card(s_hw.card) == 0u) {
            free(s_hw.card); /* provably unbound AND no ledger slot: safe */
        }
        s_hw.card = NULL;
    } else {
        /* Mounted flag without a card buffer: still take our
         * registration down through the attributed path.                 */
        fs_take_down_registration(pdrv);
    }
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

/* One FRESULT map for every file op. Review 1.4 R1-4/R1-7/R1-11:
 * FR_EXIST is "exclusive create met the incumbent" (EXISTS), NOT a
 * not-found; FR_INVALID_OBJECT is a handle invalidated by card removal
 * (NO_CARD — the honest pull-under-open-handle answer); FR_DENIED is a
 * file-level refusal (directory full, file is a dir) — NOT the media's
 * write-protect verdict, which only a driver that truly knows may give
 * (this board has no WP pin). */
static int map_fr_open(FRESULT fr)
{
    switch (fr) {
        case FR_OK:            return VDOG_SD_DRV_OK;
        case FR_DISK_ERR:
        case FR_INT_ERR:       return VDOG_SD_DRV_IO;
        case FR_NOT_READY:
        case FR_INVALID_OBJECT:return VDOG_SD_DRV_NO_CARD;
        case FR_WRITE_PROTECTED:
                               return VDOG_SD_DRV_READ_ONLY; /* the pinned
                                  * ff.c answer for STA_PROTECT (disk-level
                                  * GET_WP): the driver's OWN write-protect
                                  * verdict — the only honest source of
                                  * READ_ONLY (review R1-11)              */
        case FR_DENIED:        return VDOG_SD_DRV_DENIED;
        case FR_EXIST:         return VDOG_SD_DRV_EXISTS;
        case FR_NO_FILESYSTEM: return VDOG_SD_DRV_CORRUPT_FS;
        case FR_NO_FILE:
        case FR_NO_PATH:
        case FR_INVALID_NAME:  return VDOG_SD_DRV_NOT_FOUND; /* ordinary
                                     * "not on the volume": bounded, the
                                     * session stays QUALIFIED             */
        default:               return VDOG_SD_DRV_IO;
    }
}

/* Review 1.4 R1-7 — post-fault diagnosis. On marginal contact a card can
 * die UNDER an open handle: FatFs then reports FR_DISK_ERR/FR_INT_ERR
 * (disk layer) which a naive map turns into a bare IO fault, leaving the
 * NO_CARD condition undiagnosed until reboot. One BOUNDED probe resolves
 * it: one CMD13 (the pinned sdmmc_get_status, sdmmc_cmd.h:51) and at
 * most ONE raw sector read. A card that answers neither is gone: NO_CARD,
 * which the core turns into the honest
 * FAULTED/NO_CARD session state so recovery() re-mounts. A card that
 * still answers data is a real transport fault and stays IO. The probe
 * never loops, never retries the failed op, and touches nothing else. */
static int card_answers_after_fault(void)
{
    uint8_t sector[512];
    esp_err_t err;

    if (!s_hw.mounted || s_hw.card == NULL) {
        return 0; /* nothing was ever live on the wire                      */
    }
    /* Pinned IDF 6.1 sdmmc_cmd.h:51 — one CMD13 status query. A card that
     * no longer answers status is gone; no point trying data.            */
    err = sdmmc_get_status(s_hw.card);
    if (err != ESP_OK) {
        return 0;
    }
    /* A card that answers CMD13 must still serve data. One bounded sector
     * read settles "claims alive but never serves" (unusable media =
     * NO_CARD); a card that serves it is a real transport fault staying
     * IO. Two host transactions MAXIMUM, no retries, no loops.           */
    err = sdmmc_read_sectors(s_hw.card, sector, 0ull, 1u);
    return (err == ESP_OK) ? 1 : 0;
}

/* One map for FILE ops while a handle is open (R1-7): a disk-layer fault
 * gets the bounded probe before it is allowed to masquerade as plain IO. */
static int map_fr_file(FRESULT fr)
{
    int rc = map_fr_open(fr);
    if (rc == VDOG_SD_DRV_IO &&
        (fr == FR_DISK_ERR || fr == FR_INT_ERR || fr == FR_NOT_READY)) {
        if (!card_answers_after_fault()) {
            return VDOG_SD_DRV_NO_CARD;
        }
    }
    return rc;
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
    /* The core's contract: CREATE is EXCLUSIVE-NEW (review 1.4 R1-4) —
     * FA_CREATE_ALWAYS could truncate a pre-existing recording (or any
     * pre-existing file at the scratch path) to zero bytes underneath the
     * session. FA_CREATE_NEW leaves the incumbent untouched and answers
     * FR_EXIST, which the core maps to the bounded EXISTS error.
     * "create without write access" could only ever be a mistake and is
     * refused outright; a write-open never conjures a phantom file. */
    if ((opts & VDOG_SD_OF_CREATE) != 0u) {
        if ((opts & VDOG_SD_OF_WRITE) == 0u) {
            return VDOG_SD_DRV_STATE;
        }
        mode = FA_READ | FA_WRITE | FA_CREATE_NEW; /* exclusive create     */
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
    s_files[i].wrote = ((opts & VDOG_SD_OF_WRITE) != 0u) ? 1u : 0u;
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
    int64_t t0 = esp_timer_get_time();

    (void)ctx;
    if (s == NULL || dst == NULL || got == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (offset > VDOG_SD_FAT32_MAX_BYTES) {
        return VDOG_SD_DRV_STATE;
    }
    /* Review 1.4 R1-3: ask the SIZE before seeking. On the pinned ff.c a
     * writable file's f_lseek PAST EOF extends it (undefined pad), so a
     * stream read must never probe past the end by seeking — answer the
     * legitimate EOF short read (zero bytes) instead. The clamp below
     * also keeps every read seek target strictly inside EOF, so the
     * writable-expansion path stays unreachable from the read side. */
    {
        FSIZE_t sz = f_size(&s->file);
        if ((uint64_t)sz <= offset) {
            *got = 0u; /* at/past EOF: honest zero bytes, size untouched   */
            sd_note_completed(1u, t0);
            return VDOG_SD_DRV_OK;
        }
        if ((uint64_t)want > ((uint64_t)sz - offset)) {
            want = (uint32_t)((uint64_t)sz - offset);
        }
    }
    fr = f_lseek(&s->file, (FSIZE_t)offset);
    if (fr != FR_OK) {
        s_diag.last_file_err = (int)fr;
        sd_note_completed(1u, t0);
        return map_fr_file(fr);
    }
    /* Post-seek verification (review 1.4 R1-8): FatFs can clip a seek to
     * the volume's real geometry; a silently-clipped read position would
     * mis-serve wrong-window bytes as if they were at the offset. */
    if ((uint64_t)f_tell(&s->file) != offset) {
        s_diag.last_file_err = (int)FR_INT_ERR;
        sd_note_completed(1u, t0);
        return VDOG_SD_DRV_IO;
    }
    fr = f_read(&s->file, dst, (UINT)want, &br);
    sd_note_completed(1u, t0);
    s_diag.last_file_err = (int)fr;
    *got = (uint32_t)br;
    return (fr == FR_OK) ? VDOG_SD_DRV_OK : map_fr_file(fr);
}

static int drv_file_write(void *ctx, vdog_sd_file_id_t id, uint64_t offset,
                          const uint8_t *src, uint32_t len,
                          uint32_t *committed_out)
{
    vdog_sd_file_slot_t *s = file_slot(id);
    FRESULT fr;
    UINT bw = 0u;
    int64_t t0 = esp_timer_get_time();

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
        sd_note_completed(2u, t0);
        return map_fr_file(fr);
    }
    /* Review 1.4 R1-8: a write that lands after a CLIPPED seek would put
     * recording bytes into the wrong cluster window while the core's
     * stream offset claims otherwise. The lseek return alone does not
     * prove the position — verify f_tell before committing a single byte
     * (extending writes legitimately seek past EOF; what must never
     * happen is the pointer disagreeing with the requested offset). */
    if ((uint64_t)f_tell(&s->file) != offset) {
        s_diag.last_file_err = (int)FR_INT_ERR;
        sd_note_completed(2u, t0);
        return VDOG_SD_DRV_IO;
    }
    fr = f_write(&s->file, src, (UINT)len, &bw);
    sd_note_completed(2u, t0);
    s_diag.last_file_err = (int)fr;
    if (committed_out != NULL) {
        /* Review 1.4 R2-5: ff.c's REAL *bw — reported whatever actually
         * landed, before any mapping decision. The core advances by this
         * number, never by a file-size estimate. */
        *committed_out = (uint32_t)bw;
    }
    if (fr != FR_OK) {
        return map_fr_file(fr);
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
    int64_t t0 = esp_timer_get_time();
    (void)ctx;
    if (s == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    fr = f_sync(&s->file);
    sd_note_completed(3u, t0);
    s_diag.last_file_err = (int)fr;
    return (fr == FR_OK) ? VDOG_SD_DRV_OK : map_fr_file(fr);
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
    int64_t t0 = esp_timer_get_time();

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
            sd_note_completed(4u, t0);
            return map_fr_file(fr); /* R2-7: same open-handle diagnosis (probe) */
        }
        if ((uint64_t)f_tell(&s->file) != size) {
            /* Review 1.4 R5 cleanup: same position proof as
             * drv_file_read/drv_file_write — truncate cuts at the
             * POINTER, so a lseek that "succeeded" without moving it
             * must never reach f_truncate.                              */
            s_diag.last_file_err = (int)FR_INT_ERR;
            sd_note_completed(4u, t0);
            return VDOG_SD_DRV_IO;
        }
        fr = f_truncate(&s->file); /* drop everything past the pointer     */
        sd_note_completed(4u, t0);
        s_diag.last_file_err = (int)fr;
        if (fr != FR_OK) {
            return map_fr_file(fr); /* R2-7: same open-handle diagnosis (probe) */
        }
    } else {
        memset(zeros, 0, sizeof(zeros));
        fr = f_lseek(&s->file, (FSIZE_t)cur);
        s_diag.last_file_err = (int)fr;
        if (fr != FR_OK) {
            sd_note_completed(4u, t0);
            return map_fr_file(fr); /* R2-7: same open-handle diagnosis (probe) */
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
                sd_note_completed(4u, t0);
                return map_fr_file(fr); /* R2-7: same open-handle diagnosis (probe) */
            }
            if (bw < (UINT)n) {
                /* Full volume turning truncate-extend short (review 1.4
                 * R1-8): FR_OK + short count is the pinned ff.c's media-
                 * full face (create_chain yields 0 and the write loop
                 * breaks) — the SAME bounded signal drv_file_write gives.
                 * The caller gets OUT_OF_SPACE and the session stays
                 * QUALIFIED; claiming IO here would fatal a healthy card
                 * merely because the volume ran out of clusters. */
                sd_note_completed(4u, t0);
                return VDOG_SD_DRV_OUT_OF_SPACE;
            }
        }
    }
    /* leave the object pointer at the new end (every core I/O call still
     * passes an explicit offset, so this is tidiness, not correctness) */
    (void)f_lseek(&s->file, (FSIZE_t)size);
    sd_note_completed(4u, t0);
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
    /* Review 1.4 R1-4: a writing handle must be f_sync'ed BEFORE close.
     * f_close alone syncs only when FatFs thinks the object is dirty; an
     * explicit f_sync first surfaces a flush fault (FR_DISK_ERR) as an
     * error the caller can act on, instead of a silently-lost tail when
     * close's internal sync fails after the slot is already released.
     * The slot ALWAYS frees afterwards: a stuck file slot is a leak, and
     * the poisoned file id keeps every later use of it bounded. */
    if (s->wrote != 0u) {
        fr = f_sync(&s->file);
        s_diag.last_file_err = (int)fr;
        if (fr != FR_OK) {
            (void)f_close(&s->file);
            s->used = 0u;
            s->wrote = 0u;
            return map_fr_file(fr);
        }
    }
    fr = f_close(&s->file);
    s_diag.last_file_err = (int)fr;
    s->used = 0u; /* slot always frees: no leak, id poisons on reuse       */
    s->wrote = 0u;
    return (fr == FR_OK) ? VDOG_SD_DRV_OK : map_fr_file(fr);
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

/* Stage 1.5 (plan 1.5 D1): ONE directory per call — the pinned FatFs
 * f_mkdir is NOT recursive (FF_FS_MINIMIZE 0 keeps it; a missing parent
 * answers FR_NO_PATH, mapped bounded NOT_FOUND, exactly as the core's
 * ensure_prefix walk expects), and an existing path answers FR_EXIST
 * mapped bounded EXISTS so the writer can refuse ID collisions. The
 * core has already passed path hygiene; fat_path adds the volume id. */
static int drv_dir_make(void *ctx, const char *path)
{
    char full[VDOG_SD_PATH_MAX + 16u];
    FRESULT fr;
    (void)ctx;
    if (path == NULL || fat_path(path, full, sizeof(full)) != 0) {
        return VDOG_SD_DRV_STATE;
    }
    fr = f_mkdir(full);
    s_diag.last_file_err = (int)fr;
    return (fr == FR_OK) ? VDOG_SD_DRV_OK : map_fr_open(fr);
}

/* Stage 1.5 (plan 1.5 D1/B2): same-volume rename. The pinned ff.c
 * refuses an existing destination (FR_EXIST → bounded EXISTS) and the
 * core has ALREADY refused any rename touching a live-open path (the
 * pinned FF_FS_LOCK is 0: no enforcement below, so the flush-CLOSE-
 * then-rename order is the contract and the core owns it). */
static int drv_file_rename(void *ctx, const char *path_old,
                           const char *path_new)
{
    char old_full[VDOG_SD_PATH_MAX + 16u];
    char new_full[VDOG_SD_PATH_MAX + 16u];
    FRESULT fr;
    (void)ctx;
    if (path_old == NULL || path_new == NULL ||
        fat_path(path_old, old_full, sizeof(old_full)) != 0 ||
        fat_path(path_new, new_full, sizeof(new_full)) != 0) {
        return VDOG_SD_DRV_STATE;
    }
    fr = f_rename(old_full, new_full);
    s_diag.last_file_err = (int)fr;
    return (fr == FR_OK) ? VDOG_SD_DRV_OK : map_fr_open(fr);
}

/* Stage 1.6 (this plan D2): the enumeration/probe surface. f_opendir is
 * ff.c-faithful (pinned lines 4791-4811): FR_NO_PATH answers for BOTH a
 * missing path AND a regular file — so on FR_NO_PATH we probe ONE stat to
 * tell the two apart (a regular file is a bounded DENIED refusal, a miss
 * stays NOT_FOUND; never INVALID_ARG post-gate, [H1]). f_readdir never
 * yields "." / ".."; names too long for vdog_sd_dirent_t are SKIPPED and
 * counted here (the volume carries up to _MAX_LFN) so no overlong name
 * can reach the core — which re-validates defensively anyway [M4]. The
 * dir table follows the stamped (slot+1, generation) id discipline.  */

#define DIR_ID_MAKE(slot, gen)                                               \
    (((uint32_t)(gen) << 8) | (uint32_t)((slot) + 1))
#define DIR_ID_SLOT(id) ((int)(((id) & 0xFFu) - 1u))
#define DIR_ID_GEN(id) ((uint32_t)((id) >> 8))

static vdog_sd_dir_slot_t *dir_slot(vdog_sd_dir_id_t id)
{
    int slot = DIR_ID_SLOT(id);

    if (slot < 0 || slot >= (int)VDOG_SD_IDF_MAX_DIRS) {
        return NULL;
    }
    if (!s_dirs[slot].used || s_dirs[slot].gen != DIR_ID_GEN(id)) {
        return NULL;
    }
    return &s_dirs[slot];
}

static int drv_dir_open(void *ctx, const char *path, vdog_sd_dir_id_t *out_id)
{
    char full[VDOG_SD_PATH_MAX + 16u];
    FILINFO info;
    FRESULT fr;
    unsigned i;
    (void)ctx;
    if (path == NULL || out_id == NULL ||
        fat_path(path, full, sizeof(full)) != 0) {
        return VDOG_SD_DRV_STATE;
    }
    for (i = 0u; i < VDOG_SD_IDF_MAX_DIRS; ++i) {
        if (!s_dirs[i].used) {
            break;
        }
    }
    if (i == VDOG_SD_IDF_MAX_DIRS) {
        return VDOG_SD_DRV_DENIED; /* table full: bounded, no leak          */
    }
    fr = f_opendir(&s_dirs[i].dir, full);
    s_diag.last_file_err = (int)fr;
    if (fr == FR_NO_PATH) {
        /* ff.c collapses missing-path AND regular-file to FR_NO_PATH for
         * opendir; ONE bounded stat tells them apart [H1]. [R1-13] That
         * stat's OWN verdict is load-bearing: a fatal face (disk layer,
         * transport, write-protect, corrupt FS) must surface as the fault
         * it is and may NEVER be laundered into NOT_FOUND — "the clips
         * tree is not here" is exactly the lie that lets a page report an
         * EMPTY card while the volume is actually dying. Only an honest
         * second "also not there" keeps the opendir answer.            */
        const FRESULT sfr = f_stat(full, &info);

        s_diag.last_file_err = (int)sfr;
        if (sfr != FR_OK) {
            const int src = map_fr_file(sfr);

            if (src != VDOG_SD_DRV_NOT_FOUND) {
                return src; /* fatal / refused: the core's fail-closed path */
            }
        } else if ((info.fattrib & AM_DIR) == 0u) {
            return VDOG_SD_DRV_DENIED; /* a file, not a directory          */
        }
    }
    if (fr != FR_OK) {
        return map_fr_open(fr);
    }
    s_dirs[i].used = 1u;
    s_dirs[i].gen += 1u;
    *out_id = DIR_ID_MAKE(i, s_dirs[i].gen);
    return VDOG_SD_DRV_OK;
}

static int drv_dir_read(void *ctx, vdog_sd_dir_id_t id,
                        vdog_sd_dirent_t *out_entry, uint8_t *out_found)
{
    vdog_sd_dir_slot_t *s;
    FILINFO info;
    FRESULT fr;
    unsigned guard;
    (void)ctx;
    s = dir_slot(id);
    if (s == NULL || out_entry == NULL || out_found == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    /* Skip-and-continue over "." / ".." and overlong LFN names: none can
     * be represented in vdog_sd_dirent_t (name[64]) without truncation,
     * and truncation would fabricate a WRONG name. Bounded guard so a
     * pathological listing cannot spin here. */
    for (guard = 0u; guard < 4096u; ++guard) {
        memset(&info, 0, sizeof(info));
        fr = f_readdir(&s->dir, &info);
        s_diag.last_file_err = (int)fr;
        if (fr != FR_OK) {
            return map_fr_file(fr);
        }
        if (info.fname[0] == '\0') {
            *out_found = 0u; /* repeatable EOF (ff.c)                       */
            return VDOG_SD_DRV_OK;
        }
        if (info.fname[0] == '.' &&
            (info.fname[1] == '\0' ||
             (info.fname[1] == '.' && info.fname[2] == '\0'))) {
            continue; /* the pinned ff.c never yields these anyway          */
        }
        if (strlen(info.fname) >= (size_t)VDOG_SD_NAME_MAX) {
            /* [R1-14] An LFN this struct cannot hold (FatFs reaches 255):
             * the name bytes are NOT authoritative, so they are never
             * handed out as a usable name — but the entry IS real and the
             * core must be able to COUNT it. Yield it with overlong = 1
             * (a truncated prefix, NUL-terminated, never matched by the
             * core) instead of swallowing the evidence of a hostile card. */
            size_t k;

            for (k = 0u; k + 1u < (size_t)VDOG_SD_NAME_MAX; ++k) {
                if (info.fname[k] == '\0') {
                    break;
                }
                out_entry->name[k] = info.fname[k];
            }
            out_entry->name[k] = '\0';
            out_entry->overlong = 1u;
            out_entry->is_dir = ((info.fattrib & AM_DIR) != 0u) ? 1u : 0u;
            out_entry->size = (uint64_t)info.fsize;
            s_diag.last_file_err = -1; /* skipped-overlong (observability) */
            *out_found = 1u;
            return VDOG_SD_DRV_OK;
        }
        strcpy(out_entry->name, info.fname); /* fits: length proved above   */
        out_entry->overlong = 0u;
        out_entry->is_dir = ((info.fattrib & AM_DIR) != 0u) ? 1u : 0u;
        out_entry->size = (uint64_t)info.fsize;
        *out_found = 1u;
        return VDOG_SD_DRV_OK;
    }
    return VDOG_SD_DRV_STATE; /* pathological listing: bounded refusal      */
}

/* [R4-F3] ONE directory-close convention across core, adapter and salvage:
 * the slot frees when and only when FatFs says the object is down.
 *
 * The pinned ff.c (framework-espidf/components/fatfs/src/ff.c, f_closedir)
 * clears dp->obj.fs ONLY on the FR_OK path: on every refusal - a failing
 * validate(), or FF_FS_LOCK's dec_share() - the directory object is left
 * EXACTLY as it was, so asking f_closedir again is not a formality, it is a
 * second chance to put a live enumeration down. Round 3 freed the slot and
 * bumped the generation BEFORE looking at the answer, on the reasoning that a
 * grumble should not cost a slot. It cost more than that:
 *
 *   - the FatFs DIR object stayed open, and the adapter lost the only handle
 *     on it, so that enumeration can never be closed for the rest of the
 *     mount;
 *   - the core's ledger - which keeps its own slot on a refused close, the
 *     [R3-F4] rule - calls dir_close again with the SAME id, and this table
 *     now answered VDOG_SD_DRV_STATE forever. "Close it" stopped being an
 *     instruction with an effect, which is the exact failure [R3-F4] was
 *     written against, one layer down;
 *   - a listing the driver still holds but nobody can release keeps the
 *     live-ancestor rule armed, so every remove under that directory is
 *     refused until the card is remounted - and salvage, which refuses to
 *     quarantine while a remove may be refused, stops converging too.
 *
 * So the slot is REAL while the object is open, and a bounded table that
 * reports its own occupancy honestly is worth more than a slot that was never
 * free to take. A leaked slot dies with the mount: the setup/teardown path
 * blanks s_dirs[] (:1720), and a fatal close answer takes the session down
 * through the core, which reaches that same rollback.                    */
static int drv_dir_close(void *ctx, vdog_sd_dir_id_t id)
{
    vdog_sd_dir_slot_t *s;
    FRESULT fr;
    (void)ctx;
    s = dir_slot(id);
    if (s == NULL) {
        return VDOG_SD_DRV_STATE; /* already closed / forged: idempotent-OK */
    }
    fr = f_closedir(&s->dir);
    s_diag.last_file_err = (int)fr;
    if (fr != FR_OK) {
        return map_fr_file(fr); /* refusal: the slot AND its generation    */
                                 /* stay, so the caller's retry reaches the  */
                                 /* still-live FatFs object [R4-F3]          */
    }
    s->used = 0u; /* the object answered "down": the slot is truly free      */
    s->gen += 1u;
    return VDOG_SD_DRV_OK;
}

static int drv_file_stat(void *ctx, const char *path, vdog_sd_stat_t *out)
{
    char full[VDOG_SD_PATH_MAX + 16u];
    FILINFO info;
    FRESULT fr;
    (void)ctx;
    if (path == NULL || out == NULL ||
        fat_path(path, full, sizeof(full)) != 0) {
        return VDOG_SD_DRV_STATE;
    }
    memset(&info, 0, sizeof(info));
    fr = f_stat(full, &info);
    s_diag.last_file_err = (int)fr;
    if (fr == FR_NO_FILE || fr == FR_NO_PATH || fr == FR_INVALID_NAME) {
        out->exists = 0u; /* a MISS is a successful probe [§3.3]            */
        out->is_dir = 0u;
        out->size = 0ull;
        return VDOG_SD_DRV_OK;
    }
    if (fr != FR_OK) {
        return map_fr_file(fr);
    }
    out->exists = 1u;
    out->is_dir = ((info.fattrib & AM_DIR) != 0u) ? 1u : 0u;
    out->size = (uint64_t)info.fsize;
    return VDOG_SD_DRV_OK;
}

/* Session quiesce (reviews 1.4 R3-4 + R4-3): the core calls this LAST on
 * every session teardown — after every handle close (each may flush dirty
 * bytes to the medium), after the filesystem unmount, and after the card
 * de-init. SD pad ownership is retained THROUGH the final hardware
 * operation, so an LED effect can never be granted the pad while the SDK
 * still reports the card mounted or mid-sync (begin refuses THROUGH the
 * write gate while the token is ours). The token comes down INSIDE the
 * pad mutex, serialized against led_effect_begin/end. Recursive lock: a
 * teardown already running under the pad (shutdown) re-enters safely. If
 * the lock cannot be taken the reservation is KEPT (fail-closed: the next
 * lifecycle step retries) — never dropped unsynchronized, and the core
 * does not release over a live hook. */
static void drv_session_quiesce(void *ctx)
{
    vdog_sd_t *sd;
    (void)ctx;
    if (pad_lock() != 0) {
        return; /* cannot serialize: leave the token to the core's release */
    }
    sd = (s_owner != NULL) ? &s_owner->core : NULL;
    if (sd != NULL && vdog_sd_led_owner(&sd->led) == VDOG_SD_LED_SD) {
        (void)vdog_sd_led_release(&sd->led, VDOG_SD_LED_SD,
                                  sd->led_token);
        sd->led_token = 0u;
    }
    pad_unlock();
}

/* ---- vtable object + thin forwards -------------------------------------- */

/* Stage 1.8 (plan 1.8 §6.1) — the OPTIONAL volume re-read. ONE SDK call,
 * and it is the SAME entry drv_fs_mount already uses for its measured
 * volume facts, so no new FatFs/IDF surface appears anywhere.
 *
 * The honest cost of asking (pinned by a host case, not glossed over):
 * esp_vfs_fat_info runs f_getfree, whose mount_volume() consults the drive
 * status (ff.c mount_volume: "If the volume has been mounted ...
 * stat = disk_status(fs->pdrv)"), and our mount config sets
 * disk_status_check_enable = true (§1.4), so that consultation is a real
 * card-status command. A card that has been pulled therefore answers
 * FR_NOT_READY here and FatFs invalidates its own volume object exactly as
 * it would on the next file operation this pass attempted. The driver
 * reports that as VDOG_SD_DRV_IO — a FATAL answer, so the core performs
 * the same full rollback every other fatal op performs. What this entry
 * never does is report a stale figure as if it were fresh. */
static int drv_fs_capacity(void *ctx, vdog_sd_fs_info_t *out)
{
    uint64_t total = 0u;
    uint64_t freeb = 0u;
    esp_err_t err;

    (void)ctx;
    if (out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    err = esp_vfs_fat_info(VDOG_SD_IDF_BASE_PATH, &total, &freeb);
    s_diag.last_capacity_err = (int)err;
    if (err != ESP_OK) {
        /* The same bounded two-transaction probe every other post-mount op
         * gets before it is allowed to call a fault plain IO (§6.1): a card
         * that no longer answers CMD13, or answers it and then refuses to
         * serve data, is GONE — the core's NO_CARD row runs the complete
         * mounted teardown. A card that serves data stays IO (also fatal,
         * a different state row). */
        if (!card_answers_after_fault()) {
            return VDOG_SD_DRV_NO_CARD;
        }
        return VDOG_SD_DRV_IO;
    }
    out->total_bytes = total;
    out->free_bytes = freeb;
    return VDOG_SD_DRV_OK;
}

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
    drv_session_quiesce,
    drv_dir_make,    /* stage 1.5 optional entries (plan 1.5 D1)            */
    drv_file_rename,
    /* stage 1.6 (this plan D2): enumeration/probe entries — completing the
     * vtable also ends the 4 -Wmissing-field-initializers warnings the
     * partial 1.5 initializers produced (embedded _test links now).     */
    drv_dir_open,
    drv_dir_read,
    drv_dir_close,
    drv_file_stat,
    drv_fs_capacity,  /* stage 1.8 (plan 1.8 §6.1): optional volume re-read */
};

const vdog_sd_driver_t *vdog_sd_idf_driver(void)
{
    return &s_driver;
}

int vdog_sd_idf_mount(vdog_sd_idf_t *a)
{
    int rc;

    if (a == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (s_owner != NULL && s_owner != a) {
        return VDOG_ERR_SD_STATE; /* another handle owns the live socket    */
    }
    /* Review 1.4 R2-2: the core's vdog_sd_led_acquire_sd happens INSIDE
     * vdog_sd_mount, outside any adapter lock, so its check-and-take of
     * the pad raced the reserve-through-write pair. The whole transition
     * now runs on the same recursive mutex as begin/end_effect (raw
     * bring-up nests on it); a checked-under-lock LED reservation can no
     * longer be undercut by a concurrent mount. */
    if (pad_lock() != 0) {
        return VDOG_ERR_SD_LOCK; /* pad unserializable: refuse (R2-2)      */
    }
    rc = vdog_sd_mount(&a->core);
    pad_unlock();
    return rc;
}

int vdog_sd_idf_unmount(vdog_sd_idf_t *a)
{
    if (a == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (s_owner != NULL && s_owner != a) {
        return VDOG_ERR_SD_STATE; /* must not tear down the live owner      */
    }
    if (pad_lock() != 0) {
        return VDOG_ERR_SD_LOCK; /* release must be serialized too (R2-2)  */
    }
    {
        int rc = vdog_sd_unmount(&a->core); /* releases the SD pad token    */
        pad_unlock();
        return rc;
    }
}

int vdog_sd_idf_shutdown(vdog_sd_idf_t *a)
{
    int rc;
    if (a == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (s_owner != NULL && s_owner != a) {
        return VDOG_ERR_SD_STATE; /* the live owner's socket is not yours   */
    }
    if (pad_lock() != 0) {
        return VDOG_ERR_SD_LOCK; /* handoff must be serialized too (R2-2)  */
    }
    rc = vdog_sd_shutdown(&a->core);
    if (rc != VDOG_OK) {
        /* Review 1.4 R2-2: the core refuses shutdown while an LED effect
         * holds the pad — the reservation survives the socket's owner by
         * design, and so must the refusal: nothing is released, and the
         * next adapter CANNOT claim the socket underneath a live
         * reservation (the exact race the Reviewer reproduced).        */
        pad_unlock();
        return rc;
    }
    /* Belt and braces: whatever the portable core released is gone, and
     * anything it did not (a half-mounted session, a forgotten handle)
     * still cannot outlive a shutdown. Every step is flag-gated, so this
     * is idempotent and never double-frees. */
    if (s_hw.mounted) {
        /* Review 1.4 R5 cleanup: shutdown takes the SAME take-down as
         * the ordinary unmount — the s_cards[] blanking, the s_live_pdrv
         * reset and the aliased-face decisions are never bypassed.    */
        (void)drv_fs_unmount(NULL);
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
    memset(s_dirs, 0, sizeof(s_dirs)); /* 1.6: no enumeration survives a
                                        * setup rollback either             */
    a->setup_done = 0u;
    if (s_owner == a) {
        s_owner = NULL; /* releases the physical socket for the next owner  */
    }
    pad_unlock();
    return rc;
}

int vdog_sd_idf_notify_card_removed(vdog_sd_idf_t *a)
{
    if (a == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (s_owner != NULL && s_owner != a) {
        return VDOG_ERR_SD_STATE; /* only the live owner may drive the card */
    }
    if (pad_lock() != 0) {
        return VDOG_ERR_SD_LOCK; /* teardown releases the pad too (R2-2)   */
    }
    {
        int rc = vdog_sd_notify_card_removed(&a->core);
        pad_unlock();
        return rc;
    }
}

/* Review 1.4 R1-5 — reserve-through-write pair. The pad check and the
 * pad reservation happen as ONE state transition under the adapter mutex,
 * so no SD mount/acquire can slip between "may I blink?" and the actual
 * GPIO21 write; while the reservation is live the SD side cannot take
 * the pad (core vdog_sd_led_acquire_sd refuses), and end_effect demands
 * the live token. Refusals are counted by the core gate. */
int vdog_sd_idf_led_effect_begin(vdog_sd_idf_t *a,
                                 vdog_sd_led_effect_t effect,
                                 vdog_sd_led_token_t *out_token)
{
    int rc;
    if (a == NULL || out_token == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (pad_lock() != 0) {
        return VDOG_ERR_SD_LOCK; /* no serialized window: refuse (R2-2)    */
    }
    /* Review 1.4 R3-4: the LIVE adapter owner only — INSIDE the pad
     * window (an owner hand-off cannot slip between check and claim).
     * A memset-fresh handle (never setup, or already shut down) is
     * refused even while no owner exists: it has no configured core to
     * carry the reservation. */
    if (s_owner == NULL || s_owner != a || a->setup_done == 0u) {
        pad_unlock();
        return VDOG_ERR_SD_STATE;
    }
    rc = vdog_sd_led_begin_effect(&a->core.led, effect, out_token);
    pad_unlock();
    return rc;
}

int vdog_sd_idf_led_effect_end(vdog_sd_idf_t *a, vdog_sd_led_token_t token)
{
    int rc;
    if (a == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (pad_lock() != 0) {
        return VDOG_ERR_SD_LOCK; /* release must be serialized too (R2-2)  */
    }
    /* Same live-owner gate as begin (review 1.4 R3-4): a stranger or an
     * unconfigured handle never reaches the token check. */
    if (s_owner == NULL || s_owner != a || a->setup_done == 0u) {
        pad_unlock();
        return VDOG_ERR_SD_STATE;
    }
    rc = vdog_sd_led_end_effect(&a->core.led, token);
    pad_unlock();
    return rc;
}

/* Review 1.4 R2-2: this call AUTHORIZES NOTHING. It is an advisory peek
 * at the owner's pad state for UI decisions only; the ONLY sanctioned way
 * to write GPIO21 while an SD adapter exists is the reserve-through-write
 * pair (vdog_sd_idf_led_effect_begin/end), whose reservation is serialized
 * against every SD lifecycle transition. The peek on a FOREIGN handle was
 * the reproduced bug — it consulted that handle's core while a different
 * adapter owned the socket, and answered "yes, blink" through a live
 * mount. Refused. */
int vdog_sd_idf_allow_led_effect(vdog_sd_idf_t *a,
                                 vdog_sd_led_effect_t effect)
{
    if (a == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (s_owner != NULL && s_owner != a) {
        return VDOG_ERR_SD_STATE; /* a stranger's view of the pad is a lie  */
    }
    return vdog_sd_allow_led_effect(&a->core, effect);
}

const vdog_sd_idf_diag_t *vdog_sd_idf_diag(void)
{
    return &s_diag;
}
