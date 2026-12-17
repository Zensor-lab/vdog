/*
 * vdog portable SD storage qualification core (package 1.4, plan A2 —
 * docs/plans/1.4-assignment.md). Pure C11, host-tested; the identical
 * sources build in the host `native` test environment and for the target
 * through components/vdog_sd. The runtime card is reached ONLY through
 * the injected vtable below, so this module links no SDK, claims no pin
 * and knows no driver names: the target-side adapter implements the
 * vtable over the pinned IDF SD-over-SPI + FAT filesystem stack, the
 * host fake driver does the same against scripted card images.
 *
 * Hard policy (docs/specs/firmware.md §2/§4, implementation-plan §1.4 —
 * every rule below is HOST-tested):
 *   - NO FORMAT, EVER: the vtable has no format entry and the core has
 *     no format path. Unsupported/corrupt cards are classified from RAW
 *     reads before any filesystem mount, and those paths perform ZERO
 *     driver writes, ZERO file opens and ZERO mount calls (plan v2 F2).
 *   - MOUNT GATE: creating/opening/writing any recording file is refused
 *     until the card passed pin/arbitration check + raw probe + MBR/BPB
 *     FAT32 classification + FAT32 mount + 64-bit capacity sanity +
 *     bounded read-write qualification; the gate re-locks immediately on
 *     unmount, card removal or fatal storage fault.
 *   - GPIO21: SD CS and the user LED share one pad (plan A1 /
 *     vdog_sd_led.h): SD takes single ownership at mount and every
 *     blink/heartbeat/PWM/direct LED path is refused while it holds.
 *   - 64-BIT TRUTH: capacity counters are uint64 end to end (32 GB
 *     decimal and 32 GiB geometries both handled); the retention pool is
 *     floor(total*0.85) computed without overflow; invalid geometry
 *     (total 0, free > total) fails closed and never underflows.
 *   - MEASURED, never fabricated: per-op latencies (mount/read/write/
 *     sync/truncate: min/max/last/total + stall counters) derive solely
 *     from the injected monotonic microsecond clock.
 */
#ifndef VDOG_SD_H
#define VDOG_SD_H

#include <stddef.h>
#include <stdint.h>

#include "vdog_sd_led.h"
#include "vdog_straps.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef VDOG_OK
#define VDOG_OK 0
#endif
#ifndef VDOG_ERR_INVALID_ARG
#define VDOG_ERR_INVALID_ARG (-1)
#endif

/* Module-specific status codes (portable range -64..-82; the led
 * arbitration module owns -60..-63). All public codes are PAIRWISE
 * DISTINCT — an error-code collision (VDOG_ERR_DRIVER and
 * VDOG_ERR_SD_NOT_FOUND both answered -77 through round 5, review
 * 1.4 R5-3) lets a bounded NOT_FOUND masquerade as a contract fault at
 * the call site. A host test asserts uniqueness of every code below.  */
#define VDOG_ERR_SD_STATE         (-64) /* wrong lifecycle state            */
#define VDOG_ERR_SD_NOT_QUALIFIED (-65) /* file op before QUALIFIED         */
#define VDOG_ERR_SD_HANDLE        (-66) /* forged/stale/closed handle       */
#define VDOG_ERR_SD_PINMAP        (-67) /* pin map failed the claim gate    */
#define VDOG_ERR_SD_RANGE         (-68) /* offset/size beyond FAT32 4 GiB-1 */
#define VDOG_ERR_SD_CAPACITY      (-69) /* capacity sanity refused          */
#define VDOG_ERR_SD_NO_CARD       (-70) /* probe: card absent               */
#define VDOG_ERR_SD_UNSUPPORTED   (-71) /* exFAT / FAT16 / FAT12 card       */
#define VDOG_ERR_SD_CORRUPT       (-72) /* no valid boot sector / GPT       */
#define VDOG_ERR_SD_READ_ONLY     (-73) /* write-protected card             */
#define VDOG_ERR_SD_IO            (-74) /* driver I/O error                 */
#define VDOG_ERR_SD_STALL         (-75) /* driver exceeded stall timeout    */
#define VDOG_ERR_SD_OUT_OF_SPACE  (-76) /* media full (bounded, not fatal)  */
#define VDOG_ERR_SD_NOT_FOUND     (-77) /* path not on the volume
                                                 * (bounded, not fatal)   */
#define VDOG_ERR_DRIVER           (-82) /* driver misbehaved (contract) —
                                                 * DISTINCT from every
                                                 * bounded answer above,
                                                 * esp. NOT_FOUND (-77)
                                                 * (review 1.4 R5-3)      */
#define VDOG_ERR_SD_EXISTS        (-78) /* exclusive create hit an existing
                                                 * file (bounded, never
                                                 * truncates the incumbent) */
#define VDOG_ERR_SD_DENIED        (-79) /* filesystem refused the operation
                                                 * at file level (dir full,
                                                 * target is a directory) —
                                                 * bounded; distinct from a
                                                 * confirmed write-protect
                                                 * verdict (READ_ONLY)     */
#define VDOG_ERR_SD_LOCK          (-80) /* the pad mutex could not be taken
                                                 * or created: the physical
                                                 * GPIO21 window cannot be
                                                 * serialized, so the step
                                                 * refuses instead of
                                                 * running unprotected
                                                 * (review 1.4 R2-2)       */

/* Stage 1.5 (plan 1.5 D1): an OPTIONAL directory/rename driver entry
 * was asked for but the injected driver does not provide it. Bounded,
 * zero driver calls: the core never fakes a filesystem primitive the
 * driver did not supply. */
#define VDOG_ERR_SD_NO_ENTRY (-83)

/* FAT32 single-file limit: every offset/size beyond this is refused
 * cleanly with VDOG_ERR_SD_RANGE, never narrowed to 32 bits (plan v2 F3). */
#define VDOG_SD_FAT32_MAX_BYTES 0xFFFFFFFFull /* 4 GiB - 1                   */

/* Chunked I/O bounds (configurable within these). */
#define VDOG_SD_CHUNK_MIN 1u
#define VDOG_SD_CHUNK_MAX 4096u

/* Qualification scratch: the ONLY file the core may create before
 * QUALIFIED, and never through vdog_sd_open_recording() (plan v2 F4). */
#define VDOG_SD_QUALIFY_PATH "/vdog_sd_qual.tmp"
#define VDOG_SD_RECORD_PREFIX "/recordings/"
#define VDOG_SD_PATH_MAX 96u
#define VDOG_SD_QUALIFY_BYTES 1024u

/* Driver return codes (neutral contract; adapter + host fake map their
 * own failures onto these). */
typedef enum {
    VDOG_SD_DRV_OK = 0,
    VDOG_SD_DRV_NO_CARD,        /* card gone / never answered              */
    VDOG_SD_DRV_UNSUPPORTED_FS, /* fs mount hint: not FAT32                */
    VDOG_SD_DRV_CORRUPT_FS,     /* no recognizable filesystem              */
    VDOG_SD_DRV_READ_ONLY,      /* media refuses writes: the driver's OWN
                                 * write-protect verdict (there is no WP pin
                                 * on this board — only a driver that truly
                                 * knows the medium refused writes may say
                                 * so; a generic transport failure must
                                 * report DRV_IO and stay classified as one) */
    VDOG_SD_DRV_IO,             /* transport / device error                */
    VDOG_SD_DRV_TIMEOUT,        /* device stalled past its own timeout     */
    VDOG_SD_DRV_OUT_OF_SPACE,   /* bounded media-full signal               */
    VDOG_SD_DRV_DENIED,         /* file-level refusal by the filesystem
                                 * (FatFs FR_DENIED: directory full, file
                                 * is a directory, permission) — distinct
                                 * from a media write-protect verdict      */
    VDOG_SD_DRV_NO_MEM,         /* driver allocation failure               */
    VDOG_SD_DRV_STATE,          /* driver called out of contract order     */
    VDOG_SD_DRV_NOT_FOUND,      /* path not present on the mounted volume  */
    VDOG_SD_DRV_EXISTS          /* exclusive create hit an existing path   */
} vdog_sd_drv_t;

/* Filesystem type classification (plan v2 F1 — geometry, never OEM
 * bytes; the hint comes from the mounted-volume driver, the verdict is
 * computed by the portable BPB parser and gates the mount). */
typedef enum {
    VDOG_SD_FS_NONE = 0,   /* nothing mountable observed                   */
    VDOG_SD_FS_UNKNOWN,    /* driver does not report a type                */
    VDOG_SD_FS_FAT32,
    VDOG_SD_FS_FAT16,
    VDOG_SD_FS_FAT12,
    VDOG_SD_FS_EXFAT,
    VDOG_SD_FS_GPT         /* protective MBR: rejected, never touched      */
} vdog_sd_fs_kind_t;

/* Why a card was refused (queryable after VDOG_ERR_SD_UNSUPPORTED /
 * VDOG_ERR_SD_CORRUPT for explicit surfacing). */
typedef vdog_sd_fs_kind_t vdog_sd_fs_detail_t;

typedef struct {
    uint8_t sck;   /* reviewed 7  (pin-map sd,SPI_SCK)                      */
    uint8_t miso;  /* reviewed 8  (pin-map sd,SPI_MISO)                     */
    uint8_t mosi;  /* reviewed 9  (pin-map sd,SPI_MOSI)                     */
    uint8_t cs;    /* reviewed 21 (pin-map sd,SPI_CS / indicator,USER_LED)  */
} vdog_sd_pin_map_t;

/* The one reviewed Sense map (hardware/prototype-a/pin-map.csv). Any
 * other assignment — including the classic HS-SD/MMC default pin block —
 * fails the claim gate. */
extern const vdog_sd_pin_map_t vdog_sd_reviewed_map;

typedef struct {
    uint8_t present;       /* 0 => card absent (probe reports NO_CARD)     */
    uint8_t read_only;     /* host-reported physical write-protect         */
    uint32_t ocr;          /* raw OCR, informational (MEASURED)            */
    char cid_name[6];      /* 5-char product name + NUL, informational     */
    uint64_t total_sectors;/* raw card capacity in 512-byte sectors        */
} vdog_sd_card_info_t;

typedef struct {
    uint64_t total_bytes;  /* volume capacity (MEASURED, uint64)           */
    uint64_t free_bytes;   /* free capacity    (MEASURED, uint64)          */
    vdog_sd_fs_kind_t fs_hint; /* mounted-volume type hint (cross-check)   */
} vdog_sd_fs_info_t;

/* Driver file handle (opaque id; the core owns the lifecycle and passes
 * it back unchanged). */
typedef uint32_t vdog_sd_file_id_t;

/* ---- Stage 1.6 additive types (this plan D2; all OPTIONAL-ops) --------
 * Directory-enumeration and path-probe identities, mirroring the file
 * id discipline. The core owns the open-dir table; these ids are the
 * driver-side opaque tokens returned by dir_open. */
typedef uint32_t vdog_sd_dir_id_t;

#define VDOG_SD_NAME_MAX 64u /* one path element, NUL-terminated; longer
                              * names (LFN reaches 255) are FLAGGED and
                              * SKIPPED by the core, never truncated    */

typedef struct {
    char name[VDOG_SD_NAME_MAX]; /* NUL-terminated entry name; the driver
                                  * MUST NOT yield "." or ".." (the core
                                  * filters them defensively anyway)      */
    uint8_t is_dir;              /* 1 directory, 0 regular file           */
    uint8_t overlong;            /* [R1-14] 1 = the volume's name does not
                                  * fit name[] (LFN reaches 255): the name
                                  * bytes are NOT authoritative, the core
                                  * counts the entry into stats.dir_bad_names
                                  * and skips it — a driver that never
                                  * truncates sets 0 and leaves the count to
                                  * the core's own length check           */
    uint64_t size;               /* file bytes; 0 for directories         */
} vdog_sd_dirent_t;

typedef struct {
    uint8_t exists;              /* 0 => absent path, other fields void;
                                  * a MISS is a successful stat, NOT an
                                  * error (enumeration probes manifests
                                  * this way)                             */
    uint8_t is_dir;
    uint64_t size;               /* file bytes; 0 for directories         */
} vdog_sd_stat_t;

/* The driver boundary. NO raw write and NO format entry exists at all —
 * their absence is the mechanical no-format invariant (plan v2 F3). File
 * reads/writes carry EXPLICIT uint64 offsets (no hidden driver position);
 * truncate targets <= VDOG_SD_FAT32_MAX_BYTES are guaranteed by core
 * before any call. */
typedef struct vdog_sd_driver {
    void *ctx;
    /* Raw card bring-up + facts. Must NOT mount any filesystem. */
    int (*probe)(void *ctx, vdog_sd_card_info_t *out);
    /* Raw sector reads (MBR/BPB inspection before any fs involvement). */
    int (*read_blocks)(void *ctx, uint64_t sector, uint32_t count,
                       uint8_t *dst);
    /* FAT filesystem mount on the probed card; NEVER formats.
     * expect_volbase (review 1.4 R2-4): the volume-start LBA the raw
     * classifier VALIDATED (partition start, or 0 for a superfloppy BPB).
     * FatFs picks its own volume (LBA 0 first, then raw partition-entry
     * scan — no boot-flag/type filter, pinned ff.c find_volume), so the
     * driver must confirm the MOUNTED volume's fs->volbase equals this
     * value before any file I/O, and refuse (CORRUPT_FS, fully rolled
     * back) if FatFs landed on a different volume than the one classified.
     */
    int (*fs_mount)(void *ctx, vdog_sd_fs_info_t *out,
                    uint64_t expect_volbase);
    int (*fs_unmount)(void *ctx);
    /* Undo of probe (raw card + bus teardown). */
    int (*card_deinit)(void *ctx);
    /* File ops (opts: VDOG_SD_OF_* below). Explicit offsets. */
    int (*file_open)(void *ctx, const char *path, uint32_t opts,
                     vdog_sd_file_id_t *out);
    int (*file_read)(void *ctx, vdog_sd_file_id_t id, uint64_t offset,
                     uint8_t *dst, uint32_t want, uint32_t *got);
    /* committed_out (reviews 1.4 R2-5 + R3-6): the driver reports the
     * byte count it ACTUALLY committed — the pinned ff.c *bw, never an
     * estimate. Required whenever the op does not complete: OUT_OF_SPACE
     * must carry the real short count, INCLUDING 0 when truly nothing
     * landed. The core pre-fills the out-param with VDOG_SD_COMMIT_
     * UNKNOWN; a driver that writes any other value (even 0) has SPOKEN,
     * and the core consumes that verdict as-is, capped at the request
     * size. (Treating 0 as "unknown" was the round-3 defect: a truthful
     * zero-commit overwrite reported the whole file as written.) A
     * driver that leaves the sentinel untouched on OUT_OF_SPACE has NOT
     * spoken: the core does NOT guess from the file size (an overwrite
     * never moves the size — the round-4 defect), and instead returns
     * the bounded VDOG_ERR_SD_WRITE_UNKNOWN with the offset unadvanced
     * past the chunk (review 1.4 R4-5). */
    int (*file_write)(void *ctx, vdog_sd_file_id_t id, uint64_t offset,
                      const uint8_t *src, uint32_t len,
                      uint32_t *committed_out);
    int (*file_size)(void *ctx, vdog_sd_file_id_t id, uint64_t *out);
    int (*file_sync)(void *ctx, vdog_sd_file_id_t id);
    int (*file_truncate)(void *ctx, vdog_sd_file_id_t id, uint64_t size);
    int (*file_close)(void *ctx, vdog_sd_file_id_t id);
    /* Remove the qualification scratch file after qualification. */
    int (*file_remove)(void *ctx, const char *path);
    /* Session quiesce (review 1.4 R3-4): called by the core BEFORE any
     * file handle is closed or the volume/card is released, on EVERY
     * session teardown path (fatal I/O included). The adapter takes its
     * pad mutex here and releases the SD pad token INSIDE that window,
     * so a reservation can never be dropped underneath the pad while a
     * driver task still holds internal file locks — and never races the
     * LED reservation pair's ownership/token assignments. Optional: a
     * driver without a shared pad leaves it NULL and the core's plain
     * token release (below the hook) stays the fallback.                */
    void (*session_quiesce)(void *ctx);
    /* ---- Stage 1.5 additive primitives (plan 1.5 D1) ------------------
     * Both OPTIONAL (NULL allowed): a driver that predates package 1.5
     * leaves them zero-initialised and the core wrappers below answer
     * VDOG_ERR_SD_NO_ENTRY with ZERO driver calls — no existing
     * behaviour changes. Like every other path-taking entry they get
     * volume-qualified paths only after the core's hygiene + QUALIFIED
     * gates have passed; case-insensitive collisions follow the volume
     * rules. dir_make creates ONE directory (the pinned target's
     * primitive is NOT recursive: a missing parent must fail bounded
     * with NOT_FOUND, and an existing path must fail with EXISTS — the
     * core never silently proceeds past either). file_rename moves
     * path_old to path_new on the same volume and must fail bounded
     * with EXISTS when path_new already exists; renaming or removing
     * an OPEN file is driver contract corruption the core refuses
     * before the call (flush + close first — the pinned target builds
     * with no file-lock enforcement). */
    int (*dir_make)(void *ctx, const char *path);
    int (*file_rename)(void *ctx, const char *path_old, const char *path_new);
    /* ---- Stage 1.6 additive enumeration/probe primitives (this plan D2)
     * ALL OPTIONAL (NULL allowed → the core wrappers answer
     * VDOG_ERR_SD_NO_ENTRY with ZERO driver calls; pre-1.6 drivers keep
     * working byte-for-byte). [R1-12] They are PAIRED: dir_open, dir_read
     * and dir_close must ALL be present or vdog_sd_dir_open refuses with
     * VDOG_ERR_SD_NO_ENTRY and zero calls — an openable-but-uncloseable
     * handle would strand a slot for the session. Same rules as every
     * path-taking entry: volume-qualified paths only, after the core's
     * hygiene + prefix + QUALIFIED gates. dir_open yields a driver-side
     * id; dir_read fills ONE entry per call and answers *out_found = 0 at
     * end of listing (repeatable after EOF); "." / ".." must not be
     * yielded; [R1-14] a name too long for vdog_sd_dirent_t is yielded
     * with overlong = 1 (never silently dropped, never truncated into a
     * WRONG name) so the core counts it into stats.dir_bad_names; the
     * core RE-VALIDATES every yielded name (canonical charset, < NAME_MAX)
     * and skips + counts refusals — a hostile foreign card degrades,
     * never bricks. dir_close releases the id and answers like
     * file_close. file_stat on an absent path is a SUCCESS with
     * exists = 0, and a FATAL stat face must surface as a fatal driver
     * answer, never as a miss [R1-13]. Opening/closing dirs never holds a
     * file lock (the pinned target builds with none), so the core
     * additionally refuses rename/remove of any path that IS or lives
     * UNDER a live-open dir. */
    int (*dir_open)(void *ctx, const char *path, vdog_sd_dir_id_t *out_id);
    int (*dir_read)(void *ctx, vdog_sd_dir_id_t id,
                    vdog_sd_dirent_t *out_entry, uint8_t *out_found);
    int (*dir_close)(void *ctx, vdog_sd_dir_id_t id);
    int (*file_stat)(void *ctx, const char *path, vdog_sd_stat_t *out);
    /* ---- Stage 1.8 additive volume re-read (plan 1.8 §6.1) -------------
     * OPTIONAL (NULL allowed): the core wrapper answers
     * VDOG_ERR_SD_NO_ENTRY with ZERO driver calls, so a pre-1.8 driver
     * keeps working byte-for-byte and the storage-policy caller refuses
     * instead of estimating. It reports the SAME two volume figures
     * fs_mount reported (64-bit, MEASURED, never derived from a file
     * length), and nothing else: geometry is NOT re-read here — the
     * allocation unit is established once from the boot record at
     * qualification and is preserved across every refresh. A caller that
     * deletes files uses this to learn what the volume ACTUALLY gave
     * back, which is the only reclaim credit this project takes.        */
    int (*fs_capacity)(void *ctx, vdog_sd_fs_info_t *out);
} vdog_sd_driver_t;

/* The committed-byte verdict could not be established: the driver left
 * the VDOG_SD_COMMIT_UNKNOWN sentinel in place while reporting
 * OUT_OF_SPACE. The core then stops progress at the last verified byte,
 * does NOT advance the stream offset over the unverified chunk, and
 * reports this bounded (non-fatal) outcome — it never guesses from the
 * file size (review 1.4 R4-5). */
#define VDOG_ERR_SD_WRITE_UNKNOWN (-81)

/* Scratch ownership (reviews 1.4 R3-5 + R4-4): qualification walks a
 * bounded list of candidate paths — "<qualify_path>.NNN" with a
 * session-rotated 3-digit tag — starting near the configured path. A
 * file is OURS only if we exclusively created it THIS mount, and only
 * that file is ever unlinked. There is NO content-based sweep: an
 * incumbent at any candidate (empty, foreign, or byte-for-byte matching
 * the public qualification pattern) is preserved untouched and the walk
 * moves on. Recording opens refuse the whole family. */
#define VDOG_SD_SCRATCH_CANDIDATES 8u

/* file_write committed_out pre-fill (review 1.4 R3-6, see the vtable
 * contract): a driver that leaves this value untouched did not speak. */
#define VDOG_SD_COMMIT_UNKNOWN 0xFFFFFFFFu

/* file_open options. CREATE is EXCLUSIVE-NEW (the driver must map it to
 * FatFs FA_CREATE_NEW, never FA_CREATE_ALWAYS): opening with CREATE on a
 * path that already exists fails bounded with VDOG_SD_DRV_EXISTS and the
 * incumbent file keeps every byte. Qualification scratch creation and
 * recording creation both rely on this: nothing this core opens can ever
 * silently truncate someone else's file. */
#define VDOG_SD_OF_READ   0x1u
#define VDOG_SD_OF_WRITE  0x2u
#define VDOG_SD_OF_CREATE 0x4u

/* Monotonic microsecond clock (the ONLY latency source; tests inject a
 * scripted one). Returns 0 on success. */
typedef int (*vdog_sd_now_us_fn)(void *ctx, uint64_t *out_us);

typedef struct {
    vdog_sd_pin_map_t pins;      /* validated against the claim gate       */
    uint32_t spi_hz;             /* CONFIGURED (never a measured fact)     */
    uint8_t spi_mode;            /* CONFIGURED                             */
    uint8_t cs_pull_up;          /* CONFIGURED (reviewed CS pulls)         */
    uint16_t chunk_max;          /* VDOG_SD_CHUNK_MIN..VDOG_SD_CHUNK_MAX   */
    uint32_t stall_timeout_us;   /* measured op whose elapsed EXCEEDS (not
                                 * equals) this bound counts toward the
                                 * per-class stall stats. Counting NEVER
                                 * retroactively faults a completed op:
                                 * IO_STALL is reached only through the
                                 * DRIVER's own DRV_TIMEOUT report. On the
                                 * pinned IDF 6.1 target that verdict is
                                 * producible by the RAW sector layer alone
                                 * (the sector-read command's own timeout
                                 * verdict); the file layer collapses every
                                 * host-driver error into RES_ERROR (pinned
                                 * diskio glue), so a slow file
                                 * op surfaces as IO until it returns.
                                 * 0 disables counting.                   */
    const char *qualify_path;    /* NULL => VDOG_SD_QUALIFY_PATH           */
    const char *record_prefix;   /* NULL => VDOG_SD_RECORD_PREFIX          */
    vdog_sd_now_us_fn now_us;    /* required                               */
    void *now_ctx;
    const vdog_sd_driver_t *drv; /* required                               */
} vdog_sd_config_t;

typedef enum {
    VDOG_SD_UNINIT = 0, /* no configuration; LED side may own GPIO21      */
    VDOG_SD_READY,      /* configured, pin gate passed, nothing mounted   */
    VDOG_SD_MOUNTED,    /* FAT32 volume mounted, not yet qualified        */
    VDOG_SD_QUALIFIED,  /* fully qualified: recording opens permitted     */
    VDOG_SD_NO_CARD,
    VDOG_SD_UNSUPPORTED_FS,
    VDOG_SD_CORRUPT_FS,
    VDOG_SD_CAP_FAIL,   /* capacity sanity refused (never underflowed)    */
    VDOG_SD_READ_ONLY,  /* driver's explicit write-protect verdict ONLY.
                         * The pinned IDF 6.1 SD-over-SPI stack CANNOT
                         * produce it (diskio_sdmmc status returns 0 or
                         * STA_NOINIT; no CTRL_GET_WP handler), so on this
                         * board a physically write-protected card
                         * observably lands as IO_FAULT while reads keep
                         * working — READ_ONLY is reserved for a driver
                         * with real WP evidence (see toolchain record).  */
    VDOG_SD_IO_FAULT,
    VDOG_SD_IO_STALL    /* driver-reported DRV_TIMEOUT only (raw layer on
                         * the pinned target); measured-slow ops COUNT    */
} vdog_sd_state_t;

typedef struct {
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint64_t allocated_bytes;   /* total - free, never underflowed         */
    uint64_t usable_bytes;      /* floor(total * 0.85), overflow-free      */
    uint8_t valid;              /* 0 until capacity sanity passed          */
    /* Stage 1.8 [Q4][H5]: the volume's ALLOCATION UNIT in bytes, read once
     * from the boot record the classifier already validated during
     * qualification (sectors-per-cluster x 512, so always a power of two in
     * 512..65536 — the classifier refuses anything else). It is GEOMETRY,
     * not a volume figure: vdog_sd_capacity_refresh() PRESERVES it (a free
     * space change is not a format change) and teardown_resources() ZEROES
     * it, so an unmounted handle can never report a stale unit. Zero means
     * "never established": a caller that needs the unit REFUSES, it never
     * assumes 4 KiB. */
    uint32_t bytes_per_cluster;
} vdog_sd_capacity_t;

/* One measured op class (every value derives from the injected clock). */
typedef struct {
    uint32_t ops;
    uint64_t min_us;
    uint64_t max_us;
    uint64_t last_us;
    uint64_t total_us;
    uint32_t stalls;            /* ops that exceeded stall_timeout_us      */
} vdog_sd_op_stats_t;

typedef struct {
    vdog_sd_op_stats_t mount;   /* mount sequence incl. probe/classify/qualify */
    vdog_sd_op_stats_t read;    /* every bounded driver read chunk         */
    vdog_sd_op_stats_t write;   /* every bounded driver write chunk (incl.
                                   qualification writes)                   */
    vdog_sd_op_stats_t sync;
    vdog_sd_op_stats_t truncate;
    uint32_t card_removals;     /* notify_card_removed events              */
    uint32_t no_card_events;    /* probe-absent outcomes                   */
    uint32_t out_of_space;      /* bounded media-full signals              */
    uint32_t refused_prequal;   /* recording opens refused pre-QUALIFIED   */
    uint32_t handle_rejects;    /* forged/stale/closed handle attempts     */
    uint32_t mounts_ok;         /* successful qualifications               */
    /* Stage 1.6 [M4]: dir_read entries refused by the core re-validation
     * (overlong or non-canonical names) — skip-and-count, never fatal. */
    uint32_t dir_bad_names;
    /* [R3-3] EVERY raw entry the driver yielded through dir_read — filtered
     * or accepted, including "." / ".." and the entries refused above. This
     * is the WORK a scan actually did, so a caller that budgets an
     * enumeration (the catalog's active.json seed) can bound the raw reads
     * and not merely the entries it was allowed to see. */
    uint32_t dir_entries;
} vdog_sd_stats_t;

/* Public handle: a VALUE the core stamps and the caller keeps. The core
 * never hands out a pointer into its own table, so a close (or unmount)
 * bumps the slot generation and poisons EVERY copy of the handle — an
 * old handle can never silently alias a file opened later in the same
 * slot. Validation is magic + slot bound + liveness + generation against
 * the live table; writable-ness is read from the live slot, never from
 * the (caller-owned) copy. */
#define VDOG_SD_HANDLE_MAGIC 0x53444831u /* "SDH1" */
typedef struct {
    uint32_t magic;
    uint32_t gen;
    /* Session stamp (review 1.4 R1-10): init() re-zeroes the slot table,
     * so a slot+gen pair from a PREVIOUS session could otherwise collide
     * with the first handles of a fresh init. The session id comes from a
     * monotonic seed that is never reset, so a handle from any earlier
     * session is refused against the live table with zero driver calls. */
    uint32_t session;
    uint16_t slot;
    uint16_t _reserved;   /* always zero; part of the forged-copy net     */
} vdog_sd_handle_t;

#define VDOG_SD_MAX_HANDLES 8u

/* Stage 1.6 open-dir handles [H6]: the same stamped VALUE discipline as
 * vdog_sd_handle_t — magic/slot/gen/session validated against the LIVE
 * dir table, so a close (or unmount/teardown) bumps the generation and
 * poisons every outstanding copy; a forged/stale answer is
 * VDOG_ERR_SD_HANDLE with zero driver calls. */
#define VDOG_SD_DIR_MAGIC 0x53444431u /* "SDD1" */
typedef struct {
    uint32_t magic;
    uint32_t gen;
    uint32_t session;
    uint16_t slot;
    uint16_t _reserved;   /* always zero; part of the forged-copy net     */
} vdog_sd_dir_t;

#define VDOG_SD_MAX_DIRS 8u

typedef struct {
    vdog_sd_config_t cfg;
    vdog_sd_state_t state;
    vdog_sd_fs_detail_t fs_detail;
    vdog_sd_led_t led;                 /* GPIO21 arbitration (plan A1)     */
    vdog_sd_led_token_t led_token;     /* live token while SD owns the pad */
    vdog_sd_capacity_t cap;
    vdog_sd_stats_t stats;
    uint8_t probed;                    /* raw card bring-up outstanding    */
    uint8_t mounted;                   /* fs_mount outstanding             */
    uint64_t vol_base;                 /* classifier-validated volume-start
                                        * LBA handed to fs_mount (R2-4)    */
    char scratch[VDOG_SD_SCRATCH_CANDIDATES][VDOG_SD_PATH_MAX + 1];
    unsigned scratch_n;                /* candidates probed THIS mount     */
    int scratch_mine;                  /* index we exclusively created     */
    uint8_t last_error;                /* last vdog_sd_drv_t seen          */
    uint8_t prefix_clean;              /* [R1-9] the CONFIGURED recording
                                        * prefix passed the canonical-name
                                        * rules at init: the prefix-equality
                                        * fast paths of dir_open/stat answer
                                        * ONLY while this is set, so a
                                        * malformed configured prefix can
                                        * never reach the driver          */
    uint32_t session;                  /* monotonic id from init (see the
                                        * handle stamp in vdog_sd_handle_t) */
    struct {
        uint8_t used;
        uint32_t gen;
        uint32_t session;              /* session the slot was opened in   */
        vdog_sd_file_id_t fid;
        uint64_t offset;
        uint8_t writable;
        /* Stage 1.5 (plan 1.5 B2): the path this slot has OPEN, so the
         * core can refuse rename/remove of a live-open file BEFORE any
         * driver call (the pinned target has no file-lock enforcement;
         * flush + close first is the contract). Empty while unused.    */
        char path[VDOG_SD_PATH_MAX + 1u];
    } slots[VDOG_SD_MAX_HANDLES];
    /* Stage 1.6 open-dir table [H6]: mirrors the file-handle slot
     * discipline. `used` + gen + session stamp the live entry; the
     * driver-side id is remembered so teardown can release it; `path`
     * backs the rename/remove ancestor guard (a mutation touching this
     * path or anything under it is refused while the dir is open). */
    struct {
        uint8_t used;
        uint32_t gen;
        uint32_t session;
        vdog_sd_dir_id_t did;
        /* [R3-3] RAW entries this enumeration has taken from the driver —
         * filtered ones included. The per-call scan guard bounds ONE call;
         * this bounds the WHOLE handle, so a card that hides work in names
         * the core refuses cannot make an enumeration run forever.          */
        uint32_t raw;
        char path[VDOG_SD_PATH_MAX + 1u];
    } dirs[VDOG_SD_MAX_DIRS];
} vdog_sd_t;

/* ---- pin/claim gate (plan A1, vdog_straps.h claim API) ---------------- */

/* Names the reviewed four pins, validates pairwise uniqueness, then runs
 * EVERY pin through vdog_straps_check_claim(..., VDOG_STRAPS_CLAIM_SD):
 * sck/miso/mosi must come back PROVISIONAL naming the SD_SPI candidate
 * role, cs(21) PROVISIONAL naming the UNCLAIMED sharing; any REJECT
 * (straps, USB, absent, flash/PSRAM bus, camera, mic 41/42, unassigned,
 * gpio > 48) or role/position mismatch is refused naming pin + role.
 * Returns VDOG_OK or VDOG_ERR_SD_PINMAP (out_reason may be NULL). */
int vdog_sd_check_pin_map(const vdog_sd_pin_map_t *map,
                          const char **out_reason);

/* ---- lifecycle --------------------------------------------------------- */

/* Validate config (driver + clock present, chunk bounds, pin gate), then
 * sit in READY. GPIO21 ownership is taken by mount(), not here, so an
 * idle-but-configured core never blocks the LED. */
int vdog_sd_init(vdog_sd_t *sd, const vdog_sd_config_t *cfg);

/* Full qualification sequence (plan v2 F2 ordering — mount() ONLY from
 * READY): acquire GPIO21 → raw probe → read sector 0 → MBR/BPB classify
 * (zero writes/opens/mounts on refusal) → fs_mount (never formats) +
 * type cross-check → capacity sanity → bounded RW scratch qualification
 * (scratch removed) → QUALIFIED. Every failure path rolls back
 * completely (handles closed, fs unmounted, card de-inited, GPIO21
 * released exactly once) and lands in the matching error state. */
int vdog_sd_mount(vdog_sd_t *sd);

/* Universal recovery + teardown from ANY state: drain/close all handles,
 * unmount if mounted, de-init the card if probed, release GPIO21 →
 * READY. Idempotent. */
int vdog_sd_unmount(vdog_sd_t *sd);

/* unmount + forget the configuration → UNINIT (LED side may own the pad
 * again). */
int vdog_sd_shutdown(vdog_sd_t *sd);

/* Best-effort card-removal close (docs/specs/firmware.md §2): invalidate
 * every handle, tear the card/fs down as far as it goes, land in
 * NO_CARD, release GPIO21. Reinsertion requires a fresh unmount→mount
 * (full re-qualification) before any I/O. */
int vdog_sd_notify_card_removed(vdog_sd_t *sd);

/* ---- recording files (refused until QUALIFIED — the §1.4 gate) -------- */

/* Path hygiene FIRST (plan v2 F4, zero driver calls always): non-NULL
 * NUL-terminated path, 1..VDOG_SD_PATH_MAX bytes, starts with '/', no
 * backslash, no empty/'.'/'..' element, must sit under the configured
 * recording prefix, and must never be the qualification scratch path
 * (case-insensitive — FAT volumes are). Then the QUALIFIED gate: any
 * pre-QUALIFIED refusal returns VDOG_ERR_SD_NOT_QUALIFIED with the
 * measured refused_prequal counter incremented and ZERO driver file
 * calls. create selects create-vs-open semantics for the driver. */
int vdog_sd_open_recording(vdog_sd_t *sd, const char *path, uint8_t create,
                           uint8_t write_access,
                           vdog_sd_handle_t *out_handle);

/* All handle ops validate magic/gen/slot (forged/stale/closed refuse
 * with VDOG_ERR_SD_HANDLE + the measured handle_rejects counter, zero
 * driver calls) and require QUALIFIED. Offsets advance implicitly
 * (sequential stream) and every bounded chunk is measured. */
int vdog_sd_seek(vdog_sd_t *sd, const vdog_sd_handle_t *h, uint64_t offset);
int vdog_sd_write(vdog_sd_t *sd, const vdog_sd_handle_t *h,
                  const uint8_t *src, uint32_t len, uint32_t *written_out);
int vdog_sd_read(vdog_sd_t *sd, const vdog_sd_handle_t *h,
                 uint8_t *dst, uint32_t want, uint32_t *got_out);
int vdog_sd_flush(vdog_sd_t *sd, const vdog_sd_handle_t *h);
/* The largest writable FAT32 file is VDOG_SD_FAT32_MAX_BYTES bytes
 * (4 GiB-1): the pinned ff.c clips any write whose END reaches 4 GiB
 * (fptr-wrap guard), and that clipped FR_OK+short-count would masquerade
 * as media-full — so writes with offset+len > VDOG_SD_FAT32_MAX_BYTES and
 * truncate sizes above it refuse with VDOG_ERR_SD_RANGE, zero driver
 * calls (review 1.4 R2-5); the driver guarantees shrink / extend-zero /
 * zero-length semantics; the handle offset clamps to size. */
int vdog_sd_truncate(vdog_sd_t *sd, const vdog_sd_handle_t *h, uint64_t size);
int vdog_sd_size(vdog_sd_t *sd, const vdog_sd_handle_t *h, uint64_t *out);
int vdog_sd_close(vdog_sd_t *sd, const vdog_sd_handle_t *h);

/* ---- Stage 1.5 additive directory/rename/remove (plan 1.5 D1) ----------
 * Same discipline as vdog_sd_open_recording: path hygiene FIRST (zero
 * driver calls from ANY state), then the QUALIFIED gate (refused
 * operations count toward the measured refused_prequal counter), then
 * exactly one driver entry. All refuse VDOG_ERR_SD_NO_ENTRY (zero
 * driver calls) when the injected driver lacks the OPTIONAL entry. */

/* Create ONE directory under the recording prefix (the pinned target
 * primitive is non-recursive and must fail EXISTS on an existing
 * path; the wrapper maps both onto the bounded core answers). */
int vdog_sd_mkdir(vdog_sd_t *sd, const char *path);

/* Same-volume rename: BOTH paths pass full hygiene, and a
 * case-insensitive self-rename is refused up front (a volume treats
 * them as the same file — a "rename" to it is caller confusion).
 * Renaming a path any live handle has OPEN is refused (flush + close
 * first). The driver must refuse an existing destination bounded. */
int vdog_sd_rename(vdog_sd_t *sd, const char *path_old, const char *path_new);

/* Remove a file (or empty directory) under the recording prefix.
 * Removal of the qualification scratch family is refused, as for
 * opens; removing a path any live handle has OPEN is refused. NOT_FOUND
 * is the ordinary bounded answer for an absent path. */
int vdog_sd_remove(vdog_sd_t *sd, const char *path);

/* Walk the CONFIGURED recording prefix component-by-component and
 * create each directory once (each step's EXISTS answer is OK, every
 * other answer maps through the same bounded/fatal rules as mkdir).
 * Lets the clip writer live above a non-recursive driver primitive.
 * The prefix may never collide with the qualification scratch family
 * (refused before any driver call). Requires QUALIFIED. */
int vdog_sd_ensure_prefix(vdog_sd_t *sd);

/* ---- Stage 1.6 additive enumeration/probe (this plan §3) ---------------
 * Same discipline as every other path-taking entry: hygiene + prefix gate
 * FIRST (zero driver calls from ANY state), then the QUALIFIED gate
 * (counted), then exactly one OPTIONAL driver entry (NULL →
 * VDOG_ERR_SD_NO_ENTRY, zero calls). Unlike the MUTATING ops (mkdir/
 * rename/remove, which demand a STRICT descendant of the prefix),
 * dir_open and stat ALSO accept the prefix directory itself (with or
 * without a trailing '/'), so the catalog can enumerate `<prefix>clips/`
 * and stat `<prefix>catalog.jsonl` without any gate weakening [B3-1].
 * [R1-9] That prefix-equality answer requires the CONFIGURED prefix itself
 * to pass the canonical-name hygiene: a malformed configured prefix (a
 * trailing space, a control byte, an 8.3 tilde alias…) reaches NEITHER the
 * driver nor the volume — it answers VDOG_ERR_INVALID_ARG with zero calls,
 * exactly like a malformed path.
 * [R1-12] Enumeration is a PAIRED capability: vdog_sd_dir_open refuses
 * with VDOG_ERR_SD_NO_ENTRY and zero driver calls unless the driver
 * supplies dir_open, dir_read AND dir_close — a handle that could be
 * opened but never closed would strand a slot for the session.
 * The dir handle is a stamped VALUE (magic/gen/slot/session) validated
 * against the live dir table; a forged/stale copy is VDOG_ERR_SD_HANDLE
 * with zero driver calls. While a dir is open, rename/remove of that
 * path or anything under it is refused (open-dir ledger, [H6]) — the
 * enumeration closes before the publish pipeline mutates [§3.3]. */
int vdog_sd_dir_open(vdog_sd_t *sd, const char *path, vdog_sd_dir_t *out);
int vdog_sd_dir_read(vdog_sd_t *sd, const vdog_sd_dir_t *d,
                     vdog_sd_dirent_t *out_entry, uint8_t *out_found);

/* [R11-3]/[R12-6] THE SAME STEP, WITH THIS CALL'S RAW DRIVER WORK BOUNDED BY
 * THE CALLER. `max_raw_reads` is how many RAW driver entries this one call may
 * examine, filtered ones included, and MUST be >= 1: 0 is refused with
 * VDOG_ERR_INVALID_ARG without touching the driver, because a bound of zero
 * asks for a call that can make no progress. (The internal shared body uses 0
 * to mean "no caller cap" — that is what vdog_sd_dir_read() passes, so that
 * entry point is unchanged and every existing caller is unaffected; it is NOT
 * reachable through this public entry.)
 *
 * WHY A CALLER NEEDS IT. The core's guard bounds a call at 4092 raw entries.
 * A caller that budgets its own allowance in units of ONE CALL — which is
 * what a bounded, resumable pass must do — can still be outrun by a hostile
 * card: one call whose leading 300 entries are refused names performs 300
 * driver reads while the caller prepaid for a handful, and no accounting
 * done AFTER the call can take that work back. Bounding the raw work INSIDE
 * the wrapper is what makes "one call, prepaid allowance" mean what it says.
 *
 * POINTERS. `out_entry` and `out_found` are REQUIRED: either one NULL is
 * VDOG_ERR_INVALID_ARG with zero driver calls. `out_capped` is OPTIONAL
 * (NULL allowed) but SHOULD be given: it is the only thing that separates
 * the two answers that both leave *out_found == 0.
 *
 * ANSWERS. Cap reached without an entry: VDOG_OK, *out_found == 0 and
 * *out_capped == 1 — the enumeration is PAUSED, not finished; calling again
 * continues at the driver position and pays again. A real, repeatable EOF
 * answers the same way with *out_capped == 0, so a caller can never mistake
 * a bound for the end of a directory (the false-EOF class [R3-3]).
 *
 * [R12-6] WHO WRITES THE FLAG. An ACCEPTED call writes *out_capped before it
 * reports (cleared first, then set only for a paused bound), so a caller can
 * never read back the previous call's verdict. A REFUSED call — NULL
 * out_entry or out_found, max_raw_reads == 0, a forged handle, a
 * pre-QUALIFIED card or a vanished entry — writes NOTHING AT ALL: it made no
 * enumeration, so it has no verdict to report, and the caller's own value
 * stands. Never read the flag after a refusal. Any other verdict is the same
 * bounded/fatal mapping vdog_sd_dir_read() uses, and those refusals take
 * ZERO driver calls.                                                       */
int vdog_sd_dir_read_bounded(vdog_sd_t *sd, const vdog_sd_dir_t *d,
                             vdog_sd_dirent_t *out_entry, uint8_t *out_found,
                             uint32_t max_raw_reads, uint8_t *out_capped);
int vdog_sd_dir_close(vdog_sd_t *sd, const vdog_sd_dir_t *d);

/* [R5-#4] Is a refused vdog_sd_dir_close() still RETRYABLE? 1 = the card kept
 * the listing open: keep the handle AND your own claim on it and ask again.
 * 0 = released, or the handle was never yours, or the session that owned it is
 * gone: forget the claim. Every holder of a parked listing asks THIS instead of
 * inventing its own rule (core, IDF adapter, salvage, pruner). */
int vdog_sd_close_is_retryable(const vdog_sd_t *sd, int rc);
int vdog_sd_stat(vdog_sd_t *sd, const char *path, vdog_sd_stat_t *out);
/* Live open-dir count (a value query; never touches the driver). */
uint8_t vdog_sd_dir_open_count(const vdog_sd_t *sd);

/* ---- queries ------------------------------------------------------------ */

vdog_sd_state_t vdog_sd_state(const vdog_sd_t *sd);
vdog_sd_fs_detail_t vdog_sd_last_fs_detail(const vdog_sd_t *sd);
int vdog_sd_last_error(const vdog_sd_t *sd);   /* last vdog_sd_drv_t       */
uint8_t vdog_sd_open_count(const vdog_sd_t *sd);
/* Copies when out non-NULL; returns 0/1 validity of the record. */
int vdog_sd_capacity(const vdog_sd_t *sd, vdog_sd_capacity_t *out);
/* Stage 1.8 [H5]: re-read the VOLUME figures through the driver's OPTIONAL
 * fs_capacity entry and update the snapshot. The error map is this file's
 * existing convention, not a new one — each row's driver-call count is
 * pinned by a host case:
 *   sd == NULL                        VDOG_ERR_INVALID_ARG       0 calls
 *   state != VDOG_SD_QUALIFIED        VDOG_ERR_SD_NOT_QUALIFIED  0 calls
 *   driver->fs_capacity == NULL       VDOG_ERR_SD_NO_ENTRY       0 calls
 *     (the snapshot is left exactly as it was: the core never invents a
 *      volume figure the driver did not supply)
 *   driver reports a fatal face       that mapped code           1 call
 *     (fail_session(): the same teardown + state landing every other op
 *      performs on a fatal driver answer)
 *   total == 0 or free > total        VDOG_ERR_SD_CAPACITY       1 call
 *     (sd->cap left EXACTLY as it was: a capacity lie updates nothing)
 *   a legal answer                    VDOG_OK                    1 call
 *     (total/free/allocated/usable updated, bytes_per_cluster PRESERVED:
 *      geometry is established at qualification, not here)                */
int vdog_sd_capacity_refresh(vdog_sd_t *sd);
int vdog_sd_stats(const vdog_sd_t *sd, vdog_sd_stats_t *out);

/* Delegates to the pad gate: ONLY when the SD side does not own GPIO21
 * may any blink/heartbeat/PWM/direct LED effect proceed (plan A1). */
int vdog_sd_allow_led_effect(vdog_sd_t *sd, vdog_sd_led_effect_t effect);

/* Reserve-through-write pair (review 1.4 R1-5): begin reserves the pad
 * for the LED side AND gates in ONE transition, handing out a token that
 * keeps vdog_sd_led_acquire_sd() refused for the whole effect — so the
 * caller's actual GPIO21 write can never have mount drop CS underneath
 * it mid-write. end releases with the live token. On the target, go
 * through the adapter pair (vdog_sd_idf_led_effect_begin/end), which
 * additionally serializes the transition against driver pad operations
 * with the pad mutex. */
int vdog_sd_led_effect_begin(vdog_sd_t *sd, vdog_sd_led_effect_t effect,
                             vdog_sd_led_token_t *out_token);
int vdog_sd_led_effect_end(vdog_sd_t *sd, vdog_sd_led_token_t token);

/* Overflow-free floor(total * 0.85) = 17*(total/20) + (17*(total%20))/20
 * — exposed for tests and the retention-pool consumer (Stage 1.5+). */
uint64_t vdog_sd_usable_pool_bytes(uint64_t total_bytes);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_SD_H */
