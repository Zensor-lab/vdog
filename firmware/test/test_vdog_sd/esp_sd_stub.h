/* Controls/observability for the host SDK emulation (package 1.4 Part A).
 * The emulation implements every SDK entry point the REAL adapter calls
 * against the shared fsd_t model, so the adapter suite counts the same
 * physical calls the device path would make. Host-only. */
#ifndef VDOG_ESP_SD_STUB_H
#define VDOG_ESP_SD_STUB_H
#ifndef ESP_PLATFORM

#include <stdint.h>

#include "ff.h"
#include "sdmmc_cmd.h" /* sdmmc_card_t for the R3-2 stale-binding knob */

/* Scripted FRESULT outcomes for the file surface (0 = FR_OK). */
extern int esp_sd_stub_f_open_rc;
extern int esp_sd_stub_f_write_rc;
extern int esp_sd_stub_f_read_rc;
extern int esp_sd_stub_f_sync_rc;
extern int esp_sd_stub_f_truncate_rc;
extern int esp_sd_stub_f_close_rc;
extern int esp_sd_stub_f_mkdir_rc; /* stage 1.5 scripted faces (0 = off)  */
extern int esp_sd_stub_f_rename_rc;
extern int esp_sd_stub_f_opendir_rc; /* stage 1.6 scripted faces (0=off)   */
extern int esp_sd_stub_f_readdir_rc;
extern int esp_sd_stub_f_closedir_rc;
extern int esp_sd_stub_f_stat_rc;
extern int esp_sd_stub_f_unlink_rc;
extern int esp_sd_stub_f_lseek_rc;
extern int esp_sd_stub_getfree_rc;

/* esp_vfs_fat_info outcome after an otherwise-successful mount (esp_err_t
 * int; 0 = ESP_OK). Models a marginal-contact failure of the 64-bit
 * capacity query — the adapter must roll the mount back, not wedge.     */
/* >0: f_lseek on a non-FA_WRITE handle clips at EOF, like ff.c.          */
extern int esp_sd_stub_f_lseek_clip;

/* >0: f_lseek on a handle opened FA_WRITE EXTENDS the file to the sought
 * offset with a zero-filled hole, exactly like ff.c (ensure_alloc_tp +
 * move_write). The adapter must never seek a READ this way (R1-3).      */
extern int esp_sd_stub_f_lseek_extend;

/* Scripted sdmmc_get_status() (CMD13) answer (R1-7): nonzero is the
 * esp_err_t returned (e.g. ESP_ERR_NOT_FOUND = card gone from the bus);
 * 0 keeps the default ESP_OK while the card is present.                 */
extern int esp_sd_stub_get_status_rc;

/* >0: esp_vfs_fat_mount_initialized registers the FatFs volume/context and
 * THEN fails on a later step (ESP_FAIL), like the pinned ctx/critical-lock
 * allocation failure after ff_diskio_register (R1-6: rollback must clear
 * the registration so a retry can succeed).                             */
extern int esp_sd_stub_mount_fail_after_reg;

/* >0: fail like the pinned esp_vfs_fat_mount_internal (self-cleaning: the
 * pinned fail label unwinds diskio+volume+path) — nothing stays claimed. */
extern int esp_sd_stub_mount_fail_mid;
/* >0: fail like mount_prepare_mem (BEFORE any registration).            */
extern int esp_sd_stub_leak_registration; /* unmount keeps stale s_cards */
/* R5-1: non-zero => unmount runs the full pinned body (card free at count
 * 1) then returns THIS error (unregister_path status after the free).    */
extern int esp_sd_stub_unmount_path_rc;
extern int esp_sd_stub_mount_fail_early;

/* Unrelated healthy FatFs volume on drive 0 (R2-1 counterexample): the
 * adapter's rollback must leave it mounted and untouched.                */
void esp_sd_stub_mount_foreign_volume(void);
int esp_sd_stub_foreign_alive(void);
int esp_sd_stub_force_unmount_calls(int drv); /* f_mount(NULL,"d:",..)     */
int esp_sd_stub_open_slots_in_use(void);  /* FIL slots still checked out   */

/* ---- R3-2 / R3-3 model surfaces ---------------------------------------- */
int esp_sd_stub_ctx_count(void);      /* live SD contexts (vfs ctx array)    */
int esp_sd_stub_ctx_overflow(void);   /* save_ctx exceeded its bounded array */
int esp_sd_stub_dev_attached(void);   /* SDSPI devices still attached      */
int esp_sd_stub_uaf_faults(void);     /* ff.c dereferences of freed fat_ctx */
void esp_sd_stub_reset_uaf(void);     /* zero the UAF counter                */
extern int esp_sd_stub_bus_free_last_rc; /* last spi_bus_free verdict       */
int esp_sd_stub_impl_alive(int drv);  /* diskio callback table entry         */
/* Plant a stale s_cards[] binding (a leaked registration from a previous
 * session aliasing a card address): the adapter must not act on it.       */
void esp_sd_stub_plant_stale_card(int drv, const sdmmc_card_t *p);
/* Drop a planted binding (models the owner finally releasing, R4-2). */
void esp_sd_stub_clear_planted(int drv);
/* How often the adapter blanked a live binding on THIS drive (R4-2). */
int esp_sd_stub_binding_clear_calls(int drv);
/* R4-3 window probes: run inside the pinned cleanup ops. */
extern void (*esp_sd_stub_f_sync_cb)(void);
extern void (*esp_sd_stub_host_deinit_cb)(void);
/* R5-2c: runs inside mount_initialized post-registration (pre late-fail). */
extern void (*esp_sd_stub_mount_mid_cb)(sdmmc_card_t *card);
int esp_sd_stub_registered_pdrv(void);
int esp_sd_stub_vol_alive(int drv);
int esp_sd_stub_drv_alive(int drv);  /* pinned diskio impls[] entry alive  */
unsigned char esp_sd_stub_drv_cnt_card(const sdmmc_card_t *card);
void esp_sd_stub_set_stale_impl(int drv, const sdmmc_card_t *p);
int esp_sd_stub_open_slots_in_use(void);  /* FIL slots still checked out   */
int esp_sd_stub_diskio_unreg_calls(int drv);  /* ff_diskio_unregister(d)   */

extern int esp_sd_stub_fat_info_rc;

/* Short-write model of a FULL volume (pinned ff.c behavior): when >0 and
 * btw exceeds it, f_write lands (btw - this) bytes, reports FR_OK with
 * that short *bw — the only honest media-full signal.                   */
extern int esp_sd_stub_f_write_short;

void esp_sd_stub_reset(void);              /* clear scripted outcomes       */
void esp_sd_stub_card_geometry(int capacity_sectors, const char *name5);
uint64_t esp_sd_stub_now_us_value(void);   /* last esp_timer_get_time value */
void esp_sd_stub_set_now_us(uint64_t us);
/* Stage 1.10 WP-2: scripted override for esp_timer_get_time.
 * When set, esp_timer_get_time() returns the override's
 * value instead of the advancing s_now clock; NULL clears
 * it. Never redefines esp_timer_get_time itself. */
typedef int64_t (*esp_sd_stub_timer_fn)(void);
void esp_sd_stub_set_timer_override(esp_sd_stub_timer_fn fn);

#endif /* !ESP_PLATFORM */
#endif /* VDOG_ESP_SD_STUB_H */
