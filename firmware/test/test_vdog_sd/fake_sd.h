/*
 * Shared scripted card model for the package 1.4 SD host suites
 * (plan A4). ONE model backs BOTH driver surfaces:
 *   - the portable core's vtable fake (fake_sd.c), used by the pure-core
 *     suites, and
 *   - the SDK emulation (esp_sd_stub.c) that the REAL target adapter
 *     (components/vdog_sd/vdog_sd_idf.c) is host-compiled against,
 * so every "zero writes / zero opens / zero mount calls" assertion below
 * counts the same physical calls the device path would make.
 */
#ifndef FAKE_SD_H
#define FAKE_SD_H

#include <stdint.h>

#include "vdog_sd.h"

#define FAKE_SD_MAX_FILES 12u
#define FAKE_SD_FILE_CAP  16384u

/* fsd_file_open result when CREATE met an existing path: exclusive-new
 * semantics (review 1.4 R1-4) — the incumbent keeps every byte. */
#define FSFD_EXISTS (-2)

#define FAKE_SD_MAX_EXTRA 8 /* installed-sector table slots (R2-4)  */

typedef enum {
    FSD_IMG_EMPTY = 0,      /* nothing meaningful at LBA 0                  */
    FSD_IMG_SUPERFLOPPY,    /* BPB (or exFAT VBR) directly at LBA 0         */
    FSD_IMG_MBR             /* MBR at LBA 0 + optional VBR at part_lba      */
} fsd_image_t;

typedef struct {
    uint8_t data[FAKE_SD_FILE_CAP];
    uint32_t size;
    uint8_t exists;
    uint8_t was_created;    /* proved a create actually happened            */
    uint32_t open_opts;     /* VDOG_SD_OF_* of the last open (for f_lseek
                             * clipping semantics, like FA_WRITE in FatFs)  */
    char name[128];
    /* Stage 1.5 additions (dirs + rename over the SAME table): */
    uint8_t is_dir;         /* directory node: no data, path key            */
    uint8_t open_cnt;       /* live driver-side opens (rename/remove guard) */
} fsd_file_t;

/* Directory/rename primitives shared by the vtable fake and the SDK
 * emulation (stage 1.5, plan v2 D1): one model, both surfaces. */
typedef enum {
    FSD_OP_OK = 0,
    FSD_OP_EXISTS,   /* name already taken (mkdir / rename-onto)            */
    FSD_OP_NOENT,    /* source name absent                                   */
    FSD_OP_NOPATH,   /* parent directory missing (mkdir is NOT recursive)   */
    FSD_OP_DENIED    /* non-empty dir remove, dir rename, open-file rename  */
} fsd_op_r;

fsd_op_r fsd_dir_make(const char *path);
fsd_op_r fsd_rename(const char *from, const char *to);
fsd_op_r fsd_remove_entry(const char *path);
int fake_sd_seed_dir(const char *path);
int fake_sd_dir_exists(const char *path);
/* Stage 1.6 (this plan D2): enumeration/stat helpers over the same table,
 * backing the host FatFs mirror's f_opendir/f_readdir/f_stat. */
unsigned fsd_dir_child_count(const char *dir);
int fsd_dir_child_at(const char *dir, unsigned idx, char *nm, size_t cap,
                     uint64_t *size, uint8_t *is_dir);
int fsd_stat_any(const char *path, uint8_t *is_dir, uint64_t *size);
unsigned fake_sd_count_under(const char *dir_prefix);/* entries under dir   */
int fake_sd_file_is_open_test(const char *path); /* open_cnt>0 observability */
int fake_sd_file_exists(const char *path);   /* file node present           */

typedef struct {
    /* ---- card geometry / presence ---- */
    uint8_t present;
    uint8_t read_only;      /* physical WP: refuses writes                  */
    uint32_t ocr;
    char cid_name[6];
    uint64_t total_sectors;

    /* ---- boot-sector image ---- */
    fsd_image_t image;
    uint8_t lba0[512];
    uint8_t vbr[512];
    uint8_t vbr_valid;
    uint32_t part_lba;      /* where partition-entry-0 starts (MBR)         */
    uint8_t part_boot;      /* boot flag written at entry 0                 */
    /* Independently-formatted extra sectors (review 1.4 R2-4): any LBA —
     * partition VBRs beyond entry 0, counterexample EBRs — served by BOTH
     * read surfaces (core vtable fake and SDK emulation) so the stub's
     * ff.c-faithful find_volume and the core's classifier see the SAME
     * bytes the tests install. */
    struct {
        uint64_t lba;
        uint8_t sec[512];
        uint8_t valid;
    } extra[FAKE_SD_MAX_EXTRA];
    uint64_t last_expect_volbase; /* fs_mount's R2-4 confirmation target    */
    int expect_volbase_valid;

    /* ---- scripted vtable outcomes (0 = VDOG_SD_DRV_OK) ---- */
    int probe_rc;
    int read_rc;
    int fs_mount_rc;
    vdog_sd_fs_kind_t fs_hint;
    uint64_t fs_total, fs_free;
    /* Stage 1.8 [H5] (plan 1.8 §6.1): the OPTIONAL volume re-read.
     * fs_cap_rc != 0 answers THAT vdog_sd_drv_t face instead of the
     * figures; fs_cap_calls counts every entry into the entry point, so
     * "refused without asking the card" is a measured 0, never an
     * assumption.  A driver that lies is posed with fs_total/fs_free.   */
    int fs_cap_rc;
    unsigned fs_cap_calls;
    int file_open_rc, file_write_rc, file_read_rc, file_sync_rc,
        file_truncate_rc, file_close_rc, file_remove_rc;
    int dir_make_rc, file_rename_rc; /* scripted 1.5 faces (0 = OK)         */
    int dir_open_rc, dir_read_rc, dir_close_rc, stat_rc; /* 1.6 faces       */
    int dir_read_raw_overlong; /* >0: the Nth dir_read fills the whole name
                                * buffer WITHOUT a NUL (hostile-volume face
                                * proving the CORE's skip+count [M4])       */
    int require_dirs;      /* 1: CREATE under a missing parent refuses      */
    unsigned rename_open_violations; /* rename-of-OPEN reached the driver:
                                      * structural [v2 B2] — must stay 0    */
    unsigned remove_open_violations; /* remove-of-OPEN reached the driver   */
    int remove_mid_file_ops;   /* nth file op "removes" the card (0 = off)  */
    int corrupt_writes;      /* writes are silently dropped (media lie)   */
    int quiesce_calls;         /* session_quiesce hook invocations (R3-4)  */
    int quiesce_release;       /* 1 (default): the hook releases the SD pad
                                * token like the real adapter's does; 0:
                                * keep the reservation (fail-closed face)  */
    int quiesce_pad_was_sd;    /* 1 if the pad was SD-owned at LAST hook    */
    int quiesce_open_handles;  /* core handle slots checked out at hook time */
    int closes_before_quiesce; /* file_closes the core ran BEFORE quiesce    */
    int write_silent_oos;      /* >0: vtable f_write reports media-full and
                                * says NOTHING (committed_out untouched —
                                * the driver-refuses-to-speak face, R4-5)  */
    int write_committed_override; /* >=0: OUT_OF_SPACE reports THIS as the
                                   * committed count (0 = nothing landed),
                                   * whatever actually hit the fake medium  */
    int write_partial_commit;  /* >0 && len > value: vtable f_write commits
                                * exactly this many bytes then answers
                                * OUT_OF_SPACE (media-full mid-chunk, R1-8) */
    int mutex_create_fail;   /* >0: recursive mutex creation fails     */
    int stall_us;              /* make the clock jump this much per op (0=off)*/
    int now_fail_at;           /* >0: the Nth clock call returns an error    */
    unsigned now_calls;          /* clock samples taken (baseline marker)   */
    int now_fail_after_rel;      /* >=0: fail any sample after NOW_MARK+N   */
    int read_fail_after;       /* >0: reads AFTER this many succeed->IO      */

    /* ---- counters (the evidence; shared by both surfaces) ---- */
    unsigned probe_calls, read_blocks_calls, fs_mount_calls,
             fs_unmount_calls, card_deinit_calls, file_open_calls,
             file_write_calls, file_read_calls, file_sync_calls,
             file_truncate_calls, file_close_calls, file_remove_calls,
             dir_make_calls, file_rename_calls;
    /* Stage 1.6 (this plan D2): enumeration/probe evidence. */
    unsigned dir_open_calls, dir_read_calls, dir_close_calls, stat_calls;
    unsigned dir_overlong_skipped; /* entries the driver skipped (adapter-
                                    * side face); core-side skips count in
                                    * vdog_sd_stats_t.dir_bad_names         */
    unsigned file_op_total;    /* running count of file ops                 */
    unsigned file_exist_hits;  /* exclusive CREATE met an incumbent (R1-4)  */
    unsigned getfree_calls;    /* f_getfree probes (rollback drive hunt)    */

    /* ---- opened files + content ---- */
    fsd_file_t files[FAKE_SD_MAX_FILES];
    char last_open_path[128];
    uint32_t last_open_opts;
    unsigned open_count;       /* currently open                            */

    /* ---- SDK-emulation mirror (observability for the real adapter) ---- */
    int sdk_spi_bus_init_calls, sdk_spi_bus_free_calls;
    int sdk_host_init_calls, sdk_host_deinit_calls;
    int sdk_dev_init_calls, sdk_dev_remove_calls;
    int sdk_card_init_calls, sdk_read_sectors_calls;
    int sdk_vfs_mount_calls, sdk_vfs_unmount_calls, sdk_fat_info_calls;
    char sdk_fat_info_base[40]; /* base_path the adapter actually asked for */
    int sdk_card_init_rc;      /* inject raw-init failure (esp_err_t)       */
    int sdk_bus_init_rc;       /* spi_bus_initialize outcome (esp_err_t)    */
    int sdk_host_init_rc;      /* sdspi_host_init outcome                   */
    int sdk_dev_init_rc;       /* sdspi_host_init_device outcome            */
    int sdk_mount_rc;          /* esp_vfs_fat_mount_initialized outcome     */
    int sdk_format_flag;       /* what mount_config.format_if_mount_failed was */
    int sdk_max_files;         /* what mount_config.max_files was           */
    int sdk_fs_type;           /* f_getfree's reported volume type          */
    int sdk_mounted;
    int sdk_spi_hz_bus, sdk_spi_mode_unused; /* bus wiring probe reads back */
    int sdk_bus_mosi, sdk_bus_miso, sdk_bus_sclk, sdk_bus_cs;
    /* applied-bus + drive-path + sequencing captures (reviewer rounds)    */
    int sdk_host_max_freq_khz;    /* sdmmc_host_t.max_freq_khz at card init */
    int sdk_host_io_voltage_milli;/* io_voltage * 1000                      */
    int sdk_host_slot;            /* host.slot handed to card init          */
    int sdk_dev_cd_nc, sdk_dev_wp_nc; /* gpio_cd/gpio_wp were GPIO_NUM_NC   */
    int sdk_disk_status_check;    /* mount_config.disk_status_check_enable  */
    int sdk_pullup_calls, sdk_pullup_pin, sdk_pullup_mode;
    int sdk_truncate_at_pos;      /* fp->pos when f_truncate ran            */
    int sdk_last_lseek_target;    /* last f_lseek ofs (order proof)         */
    char sdk_last_open_full[160]; /* FULL path handed to f_open (drive-prefixed) */
    char sdk_last_unlink_full[160];
    int sdk_ctx_registered;       /* card registered with the vfs layer     */
    int sdk_fatfs_unmount_calls;  /* esp_vfs_fat_unregister_path (R1-6)     */
    int sdk_diskio_unreg_calls;   /* ff_diskio_unregister (R2-1)            */
    int fs_force_unmount_foreign_calls; /* f_mount(NULL) on the FOREIGN drive
                                         * — must stay 0 (R2-1)              */
    int sdk_get_status_calls;     /* sdmmc_get_status (CMD13, probe half)   */
    int fs_force_unmount_calls;   /* f_mount(NULL,...) forced volume drops  */
    int sdk_f_mount_null_calls;   /* f_mount(NULL,...) volume force-out     */
    int sdk_last_f_mount_drive;   /* drive of the last f_mount(NULL,...)    */
} fsd_t;

extern fsd_t FAKE_SD;

/* scripted monotonic clock (the core's ONLY latency source) */
extern uint64_t FAKE_NOW;
extern uint64_t FAKE_STEP_US;      /* per-op delta (default 1000)           */

void fake_sd_reset(void);              /* clean slate: FAT32 MBR 32 GB card */
/* Fill a portable-core configuration with the reviewed pin map, the
 * scripted clock and the fake vtable (chunk_max varies per suite). */
void fake_sd_fill_config(vdog_sd_config_t *cfg, uint16_t chunk_max);

/* Value-semantics handles (1.4 review): every open must land in its own
 * caller-owned cell, so a closed handle can never alias the next file
 * opened in the same core slot. The suite hands out fresh cells from a
 * rotating arena. */
vdog_sd_handle_t *fake_sd_hcell(void);
const vdog_sd_driver_t *fake_sd_driver(void);
/* Same driver minus the session_quiesce hook (review 1.4 R4-3): exercises
 * the core's plain-release fallback and proves the hook is load-bearing. */
const vdog_sd_driver_t *fake_sd_driver_no_quiesce(void);
/* Stage 1.8 [H5]: the SAME driver WITHOUT the optional fs_capacity entry
 * (the pre-1.8 shape).  The core must answer VDOG_ERR_SD_NO_ENTRY with
 * zero driver calls and invent no volume figure of its own.             */
const vdog_sd_driver_t *fake_sd_driver_no_capacity(void);
/* Bind the handle whose pad token the hook releases (mirrors the real
 * adapter's ownership of its core handle). */
void fake_sd_bind_core(vdog_sd_t *sd);
int fake_sd_now_us(void *ctx, uint64_t *out_us);

/* ---- scenario builders ---- */
void fake_sd_card(uint8_t present);
void fake_sd_write_protect(uint8_t ro);
void fake_sd_bpb(uint8_t *sec, uint32_t byts_per_sec, uint8_t sec_per_clus,
                 uint32_t rsvd, uint8_t num_fats, uint32_t root_ent,
                 uint32_t tot16, uint32_t fatsz16, uint32_t tot32,
                 uint32_t fatsz32, const char *oem8);
void fake_sd_bpb_fat32(uint8_t *sec, uint32_t tot_sec, const char *oem8);
void fake_sd_exfat_vbr(uint8_t *sec);
void fake_sd_mbr_entry(uint8_t *sec, unsigned idx, uint8_t boot, uint8_t type,
                       uint32_t start_lba, uint32_t sector_count);
/* BPB_HiddSec written into every builder-produced boot sector (spec
 * offsets: HiddSec 28..31, TotSec32 32..35, FATSz32 36..39 — R1-1).
 * Reset to 0; honest values are 0 (partition-relative) or part_lba
 * (disk-absolute); anything else is a geometry lie the core must refuse. */
void fake_sd_set_hiddsec(uint32_t hidd);
/* Installed-sector table (R2-4): last write to an LBA wins; both read
 * surfaces (fv_read_blocks and sdmmc_read_sectors) answer from it.      */
void fake_sd_clock_mark(void); /* reset the RELATIVE clock-fault baseline */
void fake_sd_install_sector(uint64_t lba, const uint8_t *sec);
/* Independently-generated FAT32 fixtures (R3-1): every boot-sector field
 * written literally, BS_DrvNum32 (byte 64) settable — healthy media that a
 * byte-64-as-version parser would refuse. */
void fake_sd_fixture_indep_mbr_fat32(uint32_t tot_sec, uint32_t part_lba,
                                     uint8_t drvnum);
void fake_sd_fixture_indep_superfloppy_fat32(uint32_t tot_sec,
                                             uint8_t drvnum);
int fake_sd_lookup_sector(uint64_t lba, uint8_t *out); /* 1 = served     */

void fake_sd_scenario_superfloppy_fat32(uint32_t tot_sec, const char *oem8);
void fake_sd_scenario_superfloppy_fat32_hidd(uint32_t tot_sec, uint32_t hidd);
void fake_sd_scenario_mbr_fat32(uint32_t tot_sec, uint32_t part_lba,
                                const char *oem8);
/* Independent MBR+FAT32 image (R1-1/R1-2): partition start AND length AND
 * the VBR's HiddSec are all under test control, so no builder assumption
 * can hide a parser offset bug. */
void fake_sd_scenario_mbr_fat32_geom(uint32_t tot_sec, uint32_t part_lba,
                                     uint32_t part_len, uint32_t hidd);
void fake_sd_scenario_mbr_type(uint8_t type);   /* 0x07/0xEE/0x06/0x01/0x0B  */
void fake_sd_scenario_fat16_superfloppy(void);
void fake_sd_scenario_fat12_superfloppy(void);
void fake_sd_scenario_exfat_superfloppy(void);  /* VBR + zeroed bytes 11..63 */
void fake_sd_scenario_unformatted(void);        /* no 0x55AA anywhere        */
void fake_sd_scenario_garbage_bpb(void);        /* sig present, geometry junk*/
void fake_sd_set_capacity(uint64_t total_bytes, uint64_t free_bytes);
void fake_sd_remove_mid_file_ops(int nth);      /* 0 disables                */

/* content seeding + inspection */
int fake_sd_seed_file(const char *name, const uint8_t *data, uint32_t len);
const fsd_file_t *fake_sd_find_file(const char *name);
int fake_sd_exists(const char *name);
void fake_sd_clear_files(void);

/* shared file model used by BOTH surfaces (vtable fake + SDK emulation) */
int fsd_file_lookup(const char *name);              /* -1 when absent       */
int fsd_file_open(const char *name, uint32_t opts); /* -> slot or -1        */
int fsd_file_write(int slot, uint64_t off, const uint8_t *src, uint32_t len);
int fsd_file_read(int slot, uint64_t off, uint8_t *dst, uint32_t want,
                  uint32_t *got);
int fsd_file_size(int slot, uint64_t *out);
int fsd_file_truncate(int slot, uint64_t size);
int fsd_file_remove(const char *name);
int fsd_media_gone(void);                           /* present && !mid-op   */

#endif /* FAKE_SD_H */
