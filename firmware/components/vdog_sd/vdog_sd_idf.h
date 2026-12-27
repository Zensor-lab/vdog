/*
 * vdog ESP-IDF SD adapter (package 1.4, plan A3).
 *
 * Target-side component only: it implements the portable qualification
 * core's driver vtable (firmware/core/vdog_sd.h) on top of the pinned
 * IDF SD-over-SPI + FAT filesystem stack, and nothing else. ALL policy —
 * pin/claim gate, MBR/BPB classification, no-format invariant, capacity
 * sanity, recording gate, chunking, handle ownership, latency telemetry,
 * GPIO21 CS/user-LED arbitration — lives in the portable core and is
 * HOST-tested; this file holds no policy, only configuration assembly
 * and lifecycle plumbing (the components/vdog_camera precedent).
 *
 * The raw-card half is deliberately split from the filesystem half
 * (plan v2 F2): probe/read_blocks/card_deinit drive the raw card path
 * (bus init, device attach, card init, raw sector reads), while fs_mount
 * only ever runs the FAT mount on an already-probed card with
 * format_if_mount_failed = false. That ordering is what lets the core
 * classify exFAT/unformatted/corrupt cards from raw reads BEFORE any
 * mount tears the session down — and it never, ever formats.
 *
 * PART A STATUS: link-only. main.c does not include or call this
 * component (exactly the 0.2/1.3 precedent), so NO pin is claimed and NO
 * hardware is initialized by any boot path. The only call sites arrive
 * with the GATED plan §8 device session.
 *
 * CALLER CONTRACT (the pinned sdspi host calls are documented NOT thread
 * safe, and this adapter holds one process-wide card/files context):
 *  - ALL SD calls (mount/unmount/file ops/notify_card_removed/shutdown)
 *    run from ONE owner task, sequentially. No other task may touch the
 *    SPI2 bus or esp_vfs_fat layer while an SD call is in flight.
 *    GPIO21 WRITE AUTHORIZATION (review 1.4 R2-2): vdog_sd_idf_allow_
 *    led_effect is an ADVISORY peek on the owner's pad state and
 *    authorizes NOTHING — it even refuses on a non-owner handle. The ONLY
 *    sanctioned road to a GPIO21 write while this adapter exists is
 *    vdog_sd_idf_led_effect_begin / _end: the reservation is taken under
 *    the same recursive pad mutex that serializes mount/unmount/shutdown
 *    (both sides of the physical ownership transition), so a checked pad
 *    cannot be undercut by SD acquiring CS mid-effect. shutdown REFUSES
 *    (VDOG_ERR_SD_LED_OWNED) while a reservation is live: reservations
 *    survive across owner handoff until ended, so no second adapter can
 *    take the socket underneath one. A lifecycle step whose mutex cannot
 *    be created/taken returns VDOG_ERR_SD_LOCK instead of running
 *    unsynchronized.
 *  - vdog_sd_idf_notify_card_removed() is only honest when called from
 *    that same owner task (or deferred onto it): a pull detected elsewhere
 *    must not race an in-flight file operation. FatFs-side detection is
 *    enabled (disk_status_check_enable), so a physically pulled card
 *    also surfaces as FR_NOT_READY => NO_CARD on the next file op.
 *  - Task stack budget: mount() runs the raw classification plus the
 *    qualification sequence with 512-byte sector locals plus the FatFs
 *    per-FATFS/per-FIL caches. Give the owner task at least 8 kB and
 *    measure high-water in Part B before trusting anything smaller.
 *  - cid_name carries the SD 5-char product name only (char name[8] in
 *    the pinned CID; longer MMC names truncate). allocation_unit_size=0
 *    and max_files mirror the vfs layer's own mount behavior (they size
 *    its registration, not our bounded file table).
 */
#ifndef VDOG_SD_IDF_H
#define VDOG_SD_IDF_H

#include "esp_err.h"

#include "vdog_sd.h"
#include "vdog_sd_led.h"

#ifdef __cplusplus
extern "C" {
#endif

/* CONFIGURED (never MEASURED until Part B) bus facts, per the reviewed
 * pin-map rows sd,SPI_* and docs/specs/firmware.md §4. */
#define VDOG_SD_IDF_SPI_HZ        10000000u /* post-init clock, CONFIGURED */
#define VDOG_SD_IDF_SPI_MODE      0u        /* MODE 0, CONFIGURED          */
#define VDOG_SD_IDF_CS_PULL_UP    1u        /* CS21 pull reviewed, Part B verifies */
#define VDOG_SD_IDF_CHUNK         2048u     /* bounded driver chunk        */
#define VDOG_SD_IDF_STALL_US      500000u   /* bounded slow-card tolerance */
#define VDOG_SD_IDF_MAX_FILES     8u
#define VDOG_SD_IDF_BASE_PATH     "/sdcard"

/* Adapter diagnostics (host suite + Part B bench inspect these; they
 * mirror driver facts, they fabricate nothing). */
typedef struct {
    int last_probe_err;        /* raw esp_err from the last probe step     */
    int last_mount_err;        /* raw esp_err from the last mount attempt  */
    int last_file_err;         /* raw FatFs result of the last file op     */
    int last_capacity_err;     /* [1.8] raw esp_err of the last volume     */
                               /* re-read (esp_vfs_fat_info); a separate    */
                               /* slot so a refresh can never overwrite the */
                               /* mount answer a lifecycle test is reading  */
    int last_mount_config_format_if_mount_failed; /* must stay 0          */
    int last_mount_config_max_files;               /* bounded             */
    int last_mount_config_disk_status_check;       /* must be 1: medium
                                                    * state queried before
                                                    * file ops (card pull
                                                    * => FR_NOT_READY)     */
} vdog_sd_idf_diag_t;

typedef struct {
    vdog_sd_t core;        /* the portable qualification core instance     */
    uint8_t setup_done;    /* vdog_sd_idf_setup ran against this handle    */
} vdog_sd_idf_t;

/* Fill the CONFIGURED profile and bring the portable core to READY
 * (pin/claim gate included — it refuses anything but SCK7/MISO8/MOSI9/
 * CS21). Performs no driver calls at all. */
int vdog_sd_idf_setup(vdog_sd_idf_t *a);

/* Stage 1.12 B1 additive: retarget the record prefix before any mount
 * (e.g. "/vdog/v1/"). setup() alone hardcodes NULL -> "/recordings/",
 * which the segment writer refuses. Only from READY, before mount. */
int vdog_sd_idf_setup_prefix(vdog_sd_idf_t *a, const char *record_prefix);

/* The vtable the core runs on (stable, process-wide; one SD socket). */
const vdog_sd_driver_t *vdog_sd_idf_driver(void);

/* Thin lifecycle forwards to the portable core (policy lives there). */
int vdog_sd_idf_mount(vdog_sd_idf_t *a);
int vdog_sd_idf_unmount(vdog_sd_idf_t *a);
int vdog_sd_idf_shutdown(vdog_sd_idf_t *a);
int vdog_sd_idf_notify_card_removed(vdog_sd_idf_t *a);

/* Pad gate forward: NO blink/heartbeat/PWM/direct LED effect may proceed
 * while SD owns GPIO21 (plan A1; the refusal is enforced in the core). */
int vdog_sd_idf_allow_led_effect(vdog_sd_idf_t *a,
                                 vdog_sd_led_effect_t effect);

/* Reserve-through-write pair (review 1.4 R1-5): reserve the pad for an
 * effect AND serialize it against driver pad operations on the pad
 * mutex, so the effect's actual GPIO21 write can never have SD drop CS
 * underneath it mid-write. begin hands out a token; end demands it
 * (forged/stale tokens return VDOG_ERR_SD_LED_TOKEN). Only the LIVE,
 * configured adapter owner (handle == owner AND set up, checked INSIDE
 * the pad window — review 1.4 R3-4) may drive the shared pad; a
 * memset-fresh or shut-down handle is refused VDOG_ERR_SD_STATE. While a
 * session is mounted the pad token is SD-owned and begin is refused
 * THROUGH the write gate — and during a fatal teardown the token stays
 * SD-owned through the LAST hardware operation (close flushes, unmount,
 * card de-init), coming down only inside the quiesce hook (review 1.4
 * R4-3): an effect cannot mint a token mid-flush. */
int vdog_sd_idf_led_effect_begin(vdog_sd_idf_t *a,
                                 vdog_sd_led_effect_t effect,
                                 vdog_sd_led_token_t *out_token);
int vdog_sd_idf_led_effect_end(vdog_sd_idf_t *a, vdog_sd_led_token_t token);

#ifndef ESP_PLATFORM
/* Host-only: pad mutex observability (held flag + take/give counters).   */
void vdog_sd_idf_pad_lock_stats(int *held, int *takes, int *gives);
/* Host-only: registration-ledger occupancy — card buffers PINNED because
 * a stale s_cards[] binding could still alias their address (reviews 1.4
 * R3-2 + R4-2; pinned buffers recycle automatically once the binding
 * provably vanishes), plus a reset hook so each test case starts from a
 * clean process-wide adapter.                                             */
int vdog_sd_idf_card_quarantine_count(void);
void vdog_sd_idf_host_reset_quarantine(void);
#endif

const vdog_sd_idf_diag_t *vdog_sd_idf_diag(void);
/* Most recent completed SD op class in completion order (classes as in
 * vdog_rec_sd_stats_view_t: 0=mount, 1=read, 2=write, 3=sync,
 * 4=truncate). Only the class is tracked here: the duration is read
 * from the vdog_sd core's stats.<class>.last_us, never from a single
 * driver sub-call. Returns 1 when a completion has been stamped,
 * else 0. */
int vdog_sd_idf_last_completed(uint32_t *cls);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_SD_IDF_H */
