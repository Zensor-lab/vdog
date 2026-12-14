/*
 * vdog portable SD storage qualification core (package 1.4, plan A2).
 * See vdog_sd.h for the contract. Everything policy-bearing lives here
 * and is HOST-tested; the driver vtable is the only external surface.
 *
 * Vocabulary discipline (core-purity gate): this file speaks of the bus
 * as "SD SPI"/"SD-over-SPI" and the medium as "card"/"volume"; driver
 * names, raw-sector writes and format entry points simply do not exist,
 * which is what makes the no-format invariant mechanical rather than a
 * promise.
 */
#include "vdog_sd.h"

#include <stddef.h>
#include <string.h>

const vdog_sd_pin_map_t vdog_sd_reviewed_map = { 7u, 8u, 9u, 21u };

/* ---- small pure helpers ------------------------------------------------ */

static uint16_t sd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t sd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int sd_str_ieq(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    while (*a != '\0' && *b != '\0') {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'Z') {
            ca = (char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

uint64_t vdog_sd_usable_pool_bytes(uint64_t total_bytes)
{
    /* floor(total * 0.85) = 17q + floor(17r/20) with total = 20q + r:
     * exact floor, and no term can overflow a uint64 (plan v2 F4). */
    const uint64_t q = total_bytes / 20u;
    const uint64_t r = total_bytes % 20u;
    return (17u * q) + ((17u * r) / 20u);
}

/* ---- measured op plumbing (latency comes ONLY from the clock) ---------- */

typedef enum {
    SD_OP_MOUNT = 0,
    SD_OP_READ,
    SD_OP_WRITE,
    SD_OP_SYNC,
    SD_OP_TRUNCATE
} sd_op_class_t;

static vdog_sd_op_stats_t *op_stats(vdog_sd_t *sd, int cls)
{
    switch (cls) {
        case SD_OP_MOUNT:    return &sd->stats.mount;
        case SD_OP_READ:     return &sd->stats.read;
        case SD_OP_WRITE:    return &sd->stats.write;
        case SD_OP_SYNC:     return &sd->stats.sync;
        case SD_OP_TRUNCATE: return &sd->stats.truncate;
        default:             return NULL;
    }
}

/* One reading from the injected monotonic microsecond clock. */
static int clock_now(vdog_sd_t *sd, uint64_t *out)
{
    if (sd->cfg.now_us == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    return sd->cfg.now_us(sd->cfg.now_ctx, out);
}

/* Record one measured op. t0/t1 both come from the injected clock; a
 * clock that regresses is a driver lie — elapsed clamps to zero and is
 * reported honestly as zero, never fabricated into a plausible number.
 * A measured elapsed strictly-greater than the configured stall bound
 * counts as a stall (a threshold of 0 disables counting). Stalls are
 * MEASUREMENT: they never retroactively fail an op that the driver
 * completed — the session reaches IO_STALL through the state machine
 * only when the DRIVER itself reports DRV_TIMEOUT. On the pinned IDF 6.1
 * target that verdict is producible by the RAW sector layer alone (the
 * sector-read command's own timeout; the file layer collapses every
 * host-driver error into RES_ERROR, pinned diskio glue). A stalled op
 * is still counted, never hidden. */
static void record_op(vdog_sd_t *sd, int cls, uint64_t t0, uint64_t t1)
{
    vdog_sd_op_stats_t *st = op_stats(sd, cls);
    uint64_t elapsed = 0u;

    if (st == NULL) {
        return;
    }
    if (t1 >= t0) {
        elapsed = t1 - t0;
    }
    st->ops += 1u;
    if (st->ops == 1u || elapsed < st->min_us) {
        st->min_us = elapsed;
    }
    if (elapsed > st->max_us) {
        st->max_us = elapsed;
    }
    st->last_us = elapsed;
    st->total_us += elapsed;
    if (sd->cfg.stall_timeout_us != 0u &&
        elapsed > (uint64_t)sd->cfg.stall_timeout_us) {
        st->stalls += 1u;
    }
}

/* Count one ATTEMPTED op without touching any duration field: the op ran,
 * but the injected clock died before the second sample, so its elapsed is
 * UNKNOWN — recording 0 there would be a fabricated measurement. The
 * driver's own outcome is applied independently (review 1.4 R2-6). */
static void record_op_count(vdog_sd_t *sd, int cls)
{
    vdog_sd_op_stats_t *st = op_stats(sd, cls);
    if (st != NULL) {
        st->ops += 1u;
    }
}

/* Map a driver return onto (core error, resulting state). OUT_OF_SPACE is
 * deliberately NOT a storage fault: it is bounded media feedback and the
 * caller may delete material and continue (Stage 1.5+ owns that policy).
 * DENIED is the same kind of answer (a filesystem refusal — dir full,
 * target is a dir): bounded, state untouched, and NEVER a write-protect
 * claim (review 1.4 R2-8 — an ordinary scratch-directory refusal must not
 * report as a write-protected card). */
static int map_drv_error(vdog_sd_t *sd, int rc, vdog_sd_state_t *state_out)
{
    sd->last_error = (uint8_t)rc;
    switch (rc) {
        case VDOG_SD_DRV_NO_CARD:
            *state_out = VDOG_SD_NO_CARD;
            return VDOG_ERR_SD_NO_CARD;
        case VDOG_SD_DRV_UNSUPPORTED_FS:
            *state_out = VDOG_SD_UNSUPPORTED_FS;
            if (sd->fs_detail == VDOG_SD_FS_NONE) {
                sd->fs_detail = VDOG_SD_FS_UNKNOWN;
            }
            return VDOG_ERR_SD_UNSUPPORTED;
        case VDOG_SD_DRV_CORRUPT_FS:
            *state_out = VDOG_SD_CORRUPT_FS;
            return VDOG_ERR_SD_CORRUPT;
        case VDOG_SD_DRV_READ_ONLY:
            *state_out = VDOG_SD_READ_ONLY; /* driver's OWN verdict, the
                                             * only honest road here      */
            return VDOG_ERR_SD_READ_ONLY;
        case VDOG_SD_DRV_DENIED:
            *state_out = sd->state; /* filesystem refusal: bounded, the
                                     * media is alive (review 1.4 R2-8)   */
            return VDOG_ERR_SD_DENIED;
        case VDOG_SD_DRV_TIMEOUT:
            *state_out = VDOG_SD_IO_STALL;
            return VDOG_ERR_SD_STALL;
        case VDOG_SD_DRV_OUT_OF_SPACE:
            sd->stats.out_of_space += 1u;
            *state_out = sd->state; /* bounded: state untouched */
            return VDOG_ERR_SD_OUT_OF_SPACE;
        case VDOG_SD_DRV_NO_MEM:
            *state_out = sd->state; /* transient: state untouched */
            return VDOG_ERR_DRIVER;
        default:
            *state_out = VDOG_SD_IO_FAULT;
            return VDOG_ERR_SD_IO;
    }
}

/* ---- resource teardown (one place, used by every failure path) --------- */

/* Close every handle best-effort, unmount if mounted, de-init the card
 * if probed, release GPIO21 exactly once. Never fails; idempotent. */
static void teardown_resources(vdog_sd_t *sd)
{
    unsigned i;

    /* Review 1.4 R4-3: SD pad ownership is retained THROUGH the last
     * hardware operation. Every handle close (each may flush dirty bytes
     * to the medium), the filesystem unmount, and the card de-init run
     * while the session still owns the shared CS/LED pad, so an LED
     * effect can never be granted the pad mid-flush and toggle CS under
     * an in-flight transfer. Only then does the token come down — and
     * only inside the driver's serialized window (the hook).        */
    for (i = 0u; i < VDOG_SD_MAX_HANDLES; ++i) {
        if (sd->slots[i].used) {
            const vdog_sd_file_id_t fid = sd->slots[i].fid;
            sd->slots[i].used = 0u;
            sd->slots[i].gen += 1u;
            sd->slots[i].offset = 0u;
            sd->slots[i].writable = 0u;
            sd->slots[i].path[0] = '\0'; /* stage 1.5 open-path ledger */
            if (sd->cfg.drv != NULL && sd->cfg.drv->file_close != NULL) {
                (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, fid);
            }
        }
    }
    /* Stage 1.6 [H6]: every OPEN directory is closed and poisoned BEFORE
     * the filesystem unmount — a dangling enumeration id across an unmount
     * is driver contract corruption the pinned target never objects to,
     * so the core owns the guarantee. */
    for (i = 0u; i < VDOG_SD_MAX_DIRS; ++i) {
        if (sd->dirs[i].used) {
            const vdog_sd_dir_id_t did = sd->dirs[i].did;
            sd->dirs[i].used = 0u;
            sd->dirs[i].gen += 1u;
            sd->dirs[i].path[0] = '\0'; /* open-dir ledger cleared        */
            if (sd->cfg.drv != NULL && sd->cfg.drv->dir_close != NULL) {
                (void)sd->cfg.drv->dir_close(sd->cfg.drv->ctx, did);
            }
        }
    }
    if (sd->mounted && sd->cfg.drv != NULL &&
        sd->cfg.drv->fs_unmount != NULL) {
        (void)sd->cfg.drv->fs_unmount(sd->cfg.drv->ctx);
    }
    sd->mounted = 0u;
    if (sd->probed && sd->cfg.drv != NULL && sd->cfg.drv->card_deinit != NULL) {
        (void)sd->cfg.drv->card_deinit(sd->cfg.drv->ctx);
    }
    sd->probed = 0u;
    /* Review 1.4 R4-3 (cont.): after the final hardware op, the pad token
     * drops inside the driver's own pad mutex (the session_quiesce hook,
     * called LAST). A driver without the hook gets the plain release.
     * If the hook cannot take its lock it KEEPS the reservation (fail-
     * closed: the next lifecycle step retries) rather than dropping it
     * unsynchronized — the core never releases over a live hook.       */
    if (sd->cfg.drv != NULL && sd->cfg.drv->session_quiesce != NULL) {
        sd->cfg.drv->session_quiesce(sd->cfg.drv->ctx);
    } else if (vdog_sd_led_owner(&sd->led) == VDOG_SD_LED_SD) {
        (void)vdog_sd_led_release(&sd->led, VDOG_SD_LED_SD, sd->led_token);
        sd->led_token = 0u;
    }
    sd->cap.valid = 0u;
    sd->cap.total_bytes = 0u;
    sd->cap.free_bytes = 0u;
    sd->cap.allocated_bytes = 0u;
    sd->cap.usable_bytes = 0u;
    /* [1.8] an unmounted handle reports NO geometry either: a stale unit
     * would let a later reader round a demand to a card it no longer has. */
    sd->cap.bytes_per_cluster = 0u;
}

/* Driver said the session is dead: tear everything down (including the
 * GPIO21 token) and land in the mapped state. */
static int fail_session(vdog_sd_t *sd, int drv_rc)
{
    vdog_sd_state_t next;
    const int err = map_drv_error(sd, drv_rc, &next);
    teardown_resources(sd);
    sd->state = next;
    return err;
}

/* Same, for refusals the core itself computed (classification, sanity). */
static int fail_state(vdog_sd_t *sd, int core_err, vdog_sd_state_t next)
{
    teardown_resources(sd);
    sd->state = next;
    return core_err;
}

/* ---- pin/claim gate (plan A1) ------------------------------------------- */

static int claim_one(uint8_t gpio, const char *expect_role,
                     const char **out_reason)
{
    const char *role = NULL;
    const vdog_straps_claim_t verdict =
        vdog_straps_check_claim(gpio, VDOG_STRAPS_CLAIM_SD, &role);

    if (verdict == VDOG_STRAPS_REJECT) {
        if (out_reason != NULL) {
            *out_reason = (role != NULL) ? role : "pin rejected by strap table";
        }
        return VDOG_ERR_SD_PINMAP;
    }
    if (verdict != VDOG_STRAPS_PROVISIONAL) {
        if (out_reason != NULL) {
            *out_reason = "pin is not a reviewed SD candidate row";
        }
        return VDOG_ERR_SD_PINMAP;
    }
    if (role == NULL || strcmp(role, expect_role) != 0) {
        if (out_reason != NULL) {
            *out_reason = "pin role does not match its reviewed role";
        }
        return VDOG_ERR_SD_PINMAP;
    }
    return VDOG_OK;
}

int vdog_sd_check_pin_map(const vdog_sd_pin_map_t *map,
                          const char **out_reason)
{
    if (out_reason != NULL) {
        *out_reason = NULL;
    }
    if (map == NULL) {
        if (out_reason != NULL) {
            *out_reason = "missing pin map";
        }
        return VDOG_ERR_SD_PINMAP;
    }
    /* The reviewed Sense SD SPI map, exactly (pin-map.csv rows): any
     * other assignment — classic default blocks included — is refused
     * BEFORE any claim lookup. */
    if (map->sck != vdog_sd_reviewed_map.sck ||
        map->miso != vdog_sd_reviewed_map.miso ||
        map->mosi != vdog_sd_reviewed_map.mosi ||
        map->cs != vdog_sd_reviewed_map.cs) {
        if (out_reason != NULL) {
            *out_reason = "pins are not the reviewed SCK7/MISO8/MOSI9/CS21 map";
        }
        return VDOG_ERR_SD_PINMAP;
    }
    /* Pairwise uniqueness (the exact-match above already implies it for
     * the reviewed values, but the check stays as a mechanical guard). */
    if (map->sck == map->miso || map->sck == map->mosi ||
        map->sck == map->cs || map->miso == map->mosi ||
        map->miso == map->cs || map->mosi == map->cs) {
        if (out_reason != NULL) {
            *out_reason = "duplicate pin in the SD map";
        }
        return VDOG_ERR_SD_PINMAP;
    }
    /* Every pin through the shared claim gate, with the EXACT expected
     * role — provisional honesty preserved (0.3/E07 owns sign-off). */
    if (claim_one(map->sck, VDOG_STRAPS_ROLE_SD_SPI, out_reason) != VDOG_OK ||
        claim_one(map->miso, VDOG_STRAPS_ROLE_SD_SPI, out_reason) != VDOG_OK ||
        claim_one(map->mosi, VDOG_STRAPS_ROLE_SD_SPI, out_reason) != VDOG_OK ||
        claim_one(map->cs, VDOG_STRAPS_ROLE_UNCLAIMED, out_reason) != VDOG_OK) {
        return VDOG_ERR_SD_PINMAP;
    }
    return VDOG_OK;
}

/* ---- MBR / BPB classification (plan v2 F1) ------------------------------ */

#define SD_SIG_OFF 510u
#define SD_PART_OFF 446u
#define SD_PART_ENT 16u
#define SD_PART_COUNT 4u

static int has_sig55(const uint8_t *sec)
{
    return sec[SD_SIG_OFF] == 0x55u && sec[SD_SIG_OFF + 1u] == 0xAAu;
}

/* exFAT volume boot record: "EXFAT   " at bytes 3..10 AND bytes 11..63
 * all zero (only exFAT reserves that region; no OEM-name inference —
 * real FAT volumes carry MSDOS5.0/mkfs.fat/BSD  4.4 there). */
static int is_exfat_vbr(const uint8_t *sec)
{
    unsigned i;
    if (memcmp(sec + 3u, "EXFAT   ", 8u) != 0) {
        return 0;
    }
    for (i = 11u; i <= 63u; ++i) {
        if (sec[i] != 0u) {
            return 0;
        }
    }
    return 1;
}

/* Microsoft FAT32-spec geometry classification of one boot sector.
 * Returns VDOG_OK only for a genuine FAT32 volume; otherwise the core
 * refusal code with *detail set. Classification is GEOMETRY-BASED: the
 * OEM-name bytes are never consulted for FAT-type inference (plan v2 F1).
 *
 * Review 1.4 R1-1: the 32-bit fields live at their SPEC offsets —
 * BPB_HiddSec at 28..31, BPB_TotSec32 at 32..35, BPB_FATSz32 at 36..39.
 * (The first implementation read HiddSec as TotSec32 and took only 16
 * bits of FATSz32, refusing valid FAT32 media.) The volume's extents are
 * validated against the medium: base_lba/part_len describe the MBR
 * partition (0/0 for a superfloppy, where the whole card is the extent),
 * so a BPB claiming more sectors than the partition or the card actually
 * has is CORRUPT, not mountable. */
/* Stage 1.8 [Q4]: `out_bytes_per_cluster` (may be NULL) receives the
 * volume's ALLOCATION UNIT the moment the BPB has been ACCEPTED below —
 * sectors-per-cluster times the 512-byte sector this function already
 * enforces. Every path that does not return VDOG_OK leaves it at zero, so a
 * refused classification can never leave a geometry behind for a later reader
 * to trust. The value is a pure function of an already-validated field (a
 * power of two in 1..128 times 512), so no NEW verdict lives here. */
static int classify_bpb(const uint8_t *sec, vdog_sd_fs_detail_t *detail,
                        uint32_t base_lba, uint32_t part_len,
                        uint64_t total_sectors, int is_partition,
                        uint32_t *out_bytes_per_cluster)
{
    uint32_t byts_per_sec, sec_per_clus, rsvd, num_fats, root_ent;
    uint32_t fatsz16, fatsz32, tot16, tot32, hidd, fat_sz, tot_sec;
    uint32_t root_dir_secs;
    int fat32_shape; /* BPB layout is FAT32-shaped (R5-5)    */
    uint64_t used, clusters, vol_first, vol_last;

    *detail = VDOG_SD_FS_NONE;
    if (out_bytes_per_cluster != NULL) {
        *out_bytes_per_cluster = 0u; /* refused: no geometry survives [1.8] */
    }
    if (!has_sig55(sec)) {
        return VDOG_ERR_SD_CORRUPT;
    }
    if (is_exfat_vbr(sec)) {
        *detail = VDOG_SD_FS_EXFAT;
        return VDOG_ERR_SD_UNSUPPORTED;
    }
    byts_per_sec = sd_le16(sec + 11u);
    sec_per_clus = sec[13u];
    rsvd = sd_le16(sec + 14u);
    num_fats = sec[16u];
    root_ent = sd_le16(sec + 17u);
    tot16 = sd_le16(sec + 19u);
    fatsz16 = sd_le16(sec + 22u);
    hidd = sd_le32(sec + 28u);   /* BPB_HiddSec   (32-bit LE at 28)       */
    tot32 = sd_le32(sec + 32u);  /* BPB_TotSec32  (32-bit LE at 32)       */
    fatsz32 = sd_le32(sec + 36u);/* BPB_FATSz32   (32-bit LE at 36)       */

    if (byts_per_sec != 512u) {
        return VDOG_ERR_SD_CORRUPT;
    }
    if (sec_per_clus == 0u || (sec_per_clus & (sec_per_clus - 1u)) != 0u ||
        sec_per_clus > 128u) {
        return VDOG_ERR_SD_CORRUPT;
    }
    if (rsvd < 1u || num_fats < 1u || num_fats > 2u) {
        /* pinned ff.c mount_volume: the number of FATs must be 1 or 2 */
        return VDOG_ERR_SD_CORRUPT;
    }

    /* Review 1.4 R5-5: RECORD which shape the BPB actually has. The
     * round-5 classifier dropped this fact on the floor, so a corrupt
     * FAT16-SHAPED BPB (root entries present, fatsz16 carrying the FAT
     * size) could count >= 65525 clusters, sail through every FAT32
     * extended-record check below and be ACCEPTED as FAT32. The shape
     * test is not cosmetic: only a root_ent == 0 && fatsz16 == 0 &&
     * fatsz32 != 0 layout may ever be classified FAT32.                */
    fat32_shape = (root_ent == 0u && fatsz16 == 0u && fatsz32 != 0u);
    if (fat32_shape) {
        /* FAT32-shaped: CountOfClusters decides (>= 65525 is FAT32). */
        fat_sz = fatsz32;
        tot_sec = (tot32 != 0u) ? tot32 : tot16;
        root_dir_secs = 0u;
    } else {
        /* FAT12/FAT16 shape; classify, always refused. */
        fat_sz = (fatsz16 != 0u) ? fatsz16 : fatsz32;
        tot_sec = (tot16 != 0u) ? tot16 : tot32;
        root_dir_secs = ((root_ent * 32u) + 511u) / 512u;
    }
    if (fat_sz == 0u) {
        /* No FAT table occupies a single sector: not FAT12, not FAT16,
         * not FAT32 — a corrupt BPB (review 1.4 R5-5: round 5 counted
         * it as FAT12/FAT16 and answered UNSUPPORTED, calling a corrupt
         * table a merely-wrong-format card).                            */
        return VDOG_ERR_SD_CORRUPT;
    }
    if (tot_sec == 0u) {
        return VDOG_ERR_SD_CORRUPT;
    }
    used = (uint64_t)rsvd + ((uint64_t)num_fats * (uint64_t)fat_sz) +
           (uint64_t)root_dir_secs;
    if (used > tot_sec) {
        return VDOG_ERR_SD_CORRUPT;
    }

    /* Geometry inside the medium (review 1.4 R1-2): the volume must lie
     * inside its partition (MBR) or inside the card (superfloppy). The
     * arithmetic is uint64 end to end: no wrap can hide an overrun. */
    if (is_partition) {
        if (part_len == 0u) {
            return VDOG_ERR_SD_CORRUPT; /* zero-length partition entry    */
        }
        /* Spec: HiddSec counts sectors from the start of the DISK to the
         * volume, i.e. it names the partition start. Some formatters
         * write 0 relative to the partition; both are honest, anything
         * else is a lie about where the volume lives. */
        if (hidd != 0u && hidd != base_lba) {
            return VDOG_ERR_SD_CORRUPT;
        }
        vol_first = ((hidd != 0u) && (hidd >= base_lba)) ? (uint64_t)hidd
                                                         : (uint64_t)base_lba;
        vol_last = vol_first + (uint64_t)tot_sec;
        if (vol_first < (uint64_t)base_lba ||
            vol_last > total_sectors ||
            (uint64_t)tot_sec > (uint64_t)part_len) {
            return VDOG_ERR_SD_CORRUPT;
        }
    } else {
        if ((uint64_t)hidd + (uint64_t)tot_sec > total_sectors) {
            return VDOG_ERR_SD_CORRUPT;
        }
    }

    clusters = (((uint64_t)tot_sec - used) / (uint64_t)sec_per_clus);
    if (clusters == 0ull) {
        /* No cluster heap at all: the FAT table (or the reserved region)
         * swallows the whole volume. Not a tiny FAT12 — a shape no
         * ff.c mount can serve (R6 polish).                              */
        return VDOG_ERR_SD_CORRUPT;
    }
    if (clusters > 0x0FFFFFF5ull) {
        /* Pinned ff.c:3628 MAX_FAT32: beyond this the FAT table cannot
         * address its own cluster heap; no real card is shaped this
         * way (review 1.4 R5-5).                                        */
        return VDOG_ERR_SD_CORRUPT;
    }
    if (!fat32_shape && clusters >= 65525u) {
        /* A FAT16-shaped BPB claiming a FAT32 cluster heap is CORRUPT,
         * not UNSUPPORTED — the FAT32 extended-record checks below must
         * never see a layout that lacks those fields (R5-5).           */
        return VDOG_ERR_SD_CORRUPT;
    }
    if (clusters < 4085u) {
        *detail = VDOG_SD_FS_FAT12;
        return VDOG_ERR_SD_UNSUPPORTED;
    }
    if (clusters <= 65524u) {
        *detail = VDOG_SD_FS_FAT16;
        return VDOG_ERR_SD_UNSUPPORTED;
    }
    /* FAT32 extended boot record (review 1.4 R1-2 + R2-4), offsets per
     * the pinned FatFs (ff.c BPB_RootClus32=44, BPB_FSInfo32=48,
     * BPB_BkBootSec32=50, BPB_FSVer32 = the WORD at 42): the root
     * directory must start
     * at a REAL usable cluster — ff.c mounts dirbase = RootClus32, so it
     * must lie in [2, clusters+2) — FSInfo / backup-boot must be absent
     * (0) or sit inside the reserved region, the FAT revision must be 0.0
     * (pinned mount_fat32: BPB_FSVer32 != 0 is FR_NO_FILESYSTEM), and the
     * FAT table must COVER its cluster heap (ff.c szbfat check): per-FAT
     * sectors >= ceil((clusters+2)*4 / 512). Deliberately NOT consulted:
     * the cosmetic bytes (volume ID, label, FilSysType) — random on real
     * cards; a check there would reject healthy media, the exact class of
     * bug R1-1 was. */
    if (sd_le32(sec + 44u) < 2u || sd_le32(sec + 44u) >= clusters + 2u) {
        return VDOG_ERR_SD_CORRUPT;    /* root cluster not a real cluster  */
    }
    /* Pinned ff.c:119/3639: BPB_FSVer32 is the WORD at 42 (Must be FAT32
     * revision 0.0). Byte 64 is BS_DrvNum32 — the BIOS drive number
     * (ordinarily 0x80 on real media); reading IT as the version rejects
     * every healthy card (review 1.4 R3-1) and is never consulted.      */
    if (sd_le16(sec + 42u) != 0u) {
        return VDOG_ERR_SD_CORRUPT;            /* BPB_FSVer32 must be 0.0  */
    }
    if ((uint64_t)fat_sz < (((clusters + 2u) * 4u) + 511u) / 512u) {
        return VDOG_ERR_SD_CORRUPT; /* FAT shorter than its own entry table */
    }
    {
        const uint32_t fsinfo = sd_le16(sec + 48u);
        const uint32_t bkboot = sd_le16(sec + 50u);
        if (fsinfo != 0u && (fsinfo == 0xFFFFu || fsinfo >= rsvd)) {
            return VDOG_ERR_SD_CORRUPT;      /* FSInfo outside reserved    */
        }
        if (bkboot != 0u && (bkboot == 0xFFFFu || bkboot >= rsvd)) {
            return VDOG_ERR_SD_CORRUPT;      /* backup boot outside region */
        }
    }
    *detail = VDOG_SD_FS_FAT32;
    /* Accepted: the allocation unit is now a PROVEN fact (512 *
     * sec_per_clus, and sec_per_clus is a power of two in 1..128 by the
     * check above), so the caller may use it as the rounding unit for its
     * own capacity arithmetic [1.8 Q4]. */
    if (out_bytes_per_cluster != NULL) {
        *out_bytes_per_cluster = (uint32_t)sec_per_clus * 512u;
    }
    return VDOG_OK;
}

/* Inspect LBA 0: superfloppy BPB, or MBR + partition VBR (plan v2 F1).
 * Only raw read_blocks is used — zero writes, opens or mounts. */
/* One raw classification read, timed with the INJECTED clock so a read
 * that stalls on a marginal card shows up in the mount stats AND takes
 * the planned stall transition (returned as VDOG_SD_DRV_TIMEOUT so mount
 * lands the session in IO_STALL; stalls are counted, never fabricated; a
 * regressing clock reports zero elapsed and never stalls). */
static int classify_read(vdog_sd_t *sd, uint64_t lba, uint8_t *sector)
{
    uint64_t t0 = 0u;
    uint64_t t1 = 0u;
    int timed = (clock_now(sd, &t0) == VDOG_OK);
    int rc;

    rc = sd->cfg.drv->read_blocks(sd->cfg.drv->ctx, lba, 1u, sector);
    if (timed && (clock_now(sd, &t1) == VDOG_OK)) {
        if (rc == VDOG_SD_DRV_OK) {
            record_op(sd, SD_OP_MOUNT, t0, t1);
        }
    }
    if (rc != VDOG_SD_DRV_OK) {
        sd->last_error = (uint8_t)rc; /* the driver's own verdict survives  */
    }
    return rc;
}

static int classify_card(vdog_sd_t *sd, uint64_t total_sectors,
                         vdog_sd_fs_detail_t *detail,
                         uint64_t *vol_base_out,
                         uint32_t *bytes_per_cluster_out)
{
    uint8_t sector[512];
    const uint8_t *table;
    unsigned i;
    int any_entry = 0;
    int rc;

    *detail = VDOG_SD_FS_NONE;
    *vol_base_out = 0ull;
    if (bytes_per_cluster_out != NULL) {
        *bytes_per_cluster_out = 0u; /* nothing is proven until accepted    */
    }
    memset(sector, 0, sizeof(sector));
    if (sd->cfg.drv->read_blocks == NULL) {
        return VDOG_ERR_DRIVER;
    }
    if (total_sectors == 0ull) {
        /* A card that reports itself present with zero capacity is a
         * capacity lie: refuse BEFORE reading (plan v2 F4). */
        return VDOG_ERR_SD_CAPACITY;
    }
    rc = classify_read(sd, 0u, sector);
    if (rc == VDOG_SD_DRV_TIMEOUT) {
        return VDOG_ERR_SD_STALL;
    }
    if (rc != VDOG_SD_DRV_OK) {
        return VDOG_ERR_SD_IO;
    }
    if (!has_sig55(sector)) {
        return VDOG_ERR_SD_CORRUPT;
    }

    table = sector + SD_PART_OFF;
    for (i = 0u; i < SD_PART_COUNT; ++i) {
        const uint8_t *ent = table + (i * SD_PART_ENT);
        const uint8_t boot = ent[0u];
        const uint8_t type = ent[4u];
        if (type == 0u) {
            continue;
        }
        if (boot != 0x00u && boot != 0x80u) {
            continue; /* malformed entry: ignore, keep scanning    */
        }
        any_entry = 1;
        if (type == 0xEEu) {
            *detail = VDOG_SD_FS_GPT;    /* protective MBR: refuse */
            return VDOG_ERR_SD_CORRUPT;
        }
        if (type == 0x07u) {
            *detail = VDOG_SD_FS_EXFAT;  /* exFAT partition       */
            return VDOG_ERR_SD_UNSUPPORTED;
        }
        if (type == 0x01u) {
            *detail = VDOG_SD_FS_FAT12;  /* always refused        */
            return VDOG_ERR_SD_UNSUPPORTED;
        }
        if (type == 0x04u || type == 0x06u || type == 0x0Eu) {
            *detail = VDOG_SD_FS_FAT16;  /* always refused        */
            return VDOG_ERR_SD_UNSUPPORTED;
        }
        if (type == 0x0Bu || type == 0x0Cu) {
            uint8_t vbr[512];
            const uint32_t lba = sd_le32(ent + 8u);
            const uint32_t len = sd_le32(ent + 12u); /* partition length  */
            memset(vbr, 0, sizeof(vbr));
            if (lba == 0u) {
                return VDOG_ERR_SD_CORRUPT; /* self-referential MBR */
            }
            if ((uint64_t)lba >= total_sectors) {
                /* MBR points past the card: a crafted/rotten table must
                 * never send a read command to an absurd LBA. */
                return VDOG_ERR_SD_CORRUPT;
            }
            /* The partition itself must fit on the card (review 1.4
             * R1-2): start + length beyond capacity is corrupt geometry,
             * refused BEFORE any read of the claimed VBR. */
            if (len == 0u ||
                (uint64_t)lba + (uint64_t)len > total_sectors) {
                return VDOG_ERR_SD_CORRUPT;
            }
            rc = classify_read(sd, (uint64_t)lba, vbr);
            if (rc == VDOG_SD_DRV_TIMEOUT) {
                        return VDOG_ERR_SD_STALL;
            }
            if (rc != VDOG_SD_DRV_OK) {
                return VDOG_ERR_SD_IO;
            }
            rc = classify_bpb(vbr, detail, lba, len, total_sectors, 1,
                              bytes_per_cluster_out);
            if (rc == VDOG_OK) {
                /* ff.c find_volume sets volbase to the PARTITION START it
                 * scanned (whatever HiddSec claims): that is the value
                 * fs_mount must confirm after the mount (R2-4).          */
                *vol_base_out = (uint64_t)lba;
            }
            return rc;
        }
        /* Unknown partition type: never mounted, never written. */
        return VDOG_ERR_SD_CORRUPT;
    }

    if (any_entry) {
        return VDOG_ERR_SD_CORRUPT; /* entries existed but none usable */
    }
    /* Superfloppy: BPB (or exFAT VBR) directly at LBA 0; the whole card
     * is the extent the BPB must fit inside. */
    rc = classify_bpb(sector, detail, 0u, 0u, total_sectors, 0,
                      bytes_per_cluster_out);
    if (rc == VDOG_OK) {
        *vol_base_out = 0ull; /* FatFs lands on the same LBA 0 it checked */
    }
    return rc;
}

/* The qualification pattern, defined ONCE: chunk at logical position
 * `pos` holds qualify_byte(pos). Qualification writes and read-backs use
 * this generator exclusively. It establishes CONTENT of our own fresh
 * file only — never ownership of files we did not create (review 1.4
 * R4-4: ownership is exclusive creation, not pattern matching).       */
static uint8_t qualify_byte(uint32_t pos)
{
    return (uint8_t)((pos * 31u) + 7u);
}

/* Candidate scratch names (review 1.4 R4-4): the configured path with a
 * fixed-width session tag, "<qualify_path>.NNN" where NNN =
 * (session + candidate) % 1000. Every name is a DISTINCT file we can
 * exclusively create; a stranger at one name moves us to the next, and
 * only the file THIS attempt created is ever unlinked. The session start
 * rotates the window so power-loss leftovers from earlier sessions are
 * left exactly as found, and mount survives any bounded number of them
 * (there is no content-based sweep anymore). All names stay within the
 * path-is-clean element rules (plain basename, single extension).    */
static void scratch_candidate(const vdog_sd_t *sd, unsigned i,
                              char *out, size_t cap)
{
    size_t n;
    unsigned v;
    if (cap < 5u) {
        out[0] = '\0';
        return;
    }
    n = strlen(sd->cfg.qualify_path);
    if (n + 5u > cap) {
        n = cap - 5u; /* keep room for ".NNN\0" even for a long base    */
    }
    memcpy(out, sd->cfg.qualify_path, n);
    v = (unsigned)(((unsigned long)sd->session + (unsigned long)i) % 1000ul);
    out[n] = '.';
    out[n + 1u] = (char)('0' + (char)(v / 100u));
    out[n + 2u] = (char)('0' + (char)((v / 10u) % 10u));
    out[n + 3u] = (char)('0' + (char)(v % 10u));
    out[n + 4u] = '\0';
}

/* Case-insensitive "is this the scratch family?" test: "<base>.NNN" with
 * exactly three digits (the qualification path itself matches separately
 * via exact compare). Recording opens refuse the WHOLE family, so no
 * session's scratch can ever be opened as a recording target.         */
static int scratch_family_match(const char *path, const char *base)
{
    size_t k = 0u;
    char a, b;
    if (path == NULL || base == NULL) {
        return 0;
    }
    for (; base[k] != '\0'; ++k) {
        a = path[k];
        b = base[k];
        if (a >= 'A' && a <= 'Z') { a = (char)(a + 32); }
        if (b >= 'A' && b <= 'Z') { b = (char)(b + 32); }
        if (a != b) {
            return 0;
        }
    }
    if (path[k] != '.') {
        return 0;
    }
    ++k;
    if (path[k] < '0' || path[k] > '9' ||
        path[k + 1u] < '0' || path[k + 1u] > '9' ||
        path[k + 2u] < '0' || path[k + 2u] > '9') {
        return 0;
    }
    return path[k + 3u] == '\0';
}

/* ---- path hygiene (plan v2 F4) ------------------------------------------ */

/* [R5-2] ONE canonical-name rule set, shared by path_is_clean AND the
 * configured-prefix walk so no entry point is looser than another. The
 * pinned ff.c normalizes a path component BEFORE it looks the entry up:
 * "Snip off trailing spaces and dots if exist" (ff.c:2940-2942) and
 * "Remove leading spaces" (ff.c:2949), while IsTerminator() treats every
 * byte below ' ' as end-of-name (ff.c:53/2915) and the generated 8.3 form
 * folds "FOO~1EXT" onto the same entry (ff.c:2934/3034). So all of
 * "foo", "foo.", "foo  ", " foo", "foo\tx" and "FOO~1TXT" resolve to the
 * SAME directory entry — and with FF_FS_LOCK = 0 the open-path ledger and
 * the self-rename guard are the only protection, both of which compare
 * case-folded STRINGS. An alias that reaches the driver could therefore
 * rename or remove an OPEN recording past those guards, so every alias
 * spelling is refused at hygiene with zero driver calls, and every name
 * the volume can resolve stays distinct in the ledger. */
static int name_elem_is_canonical(const char *s, size_t start, size_t end)
{
    const size_t elen = end - start;
    size_t k;

    if (elen == 0u) {
        return 0;                                  /* empty element / "//" */
    }
    if (elen == 1u && s[start] == '.') {
        return 0;                                                  /* "."  */
    }
    if (elen == 2u && s[start] == '.' && s[start + 1u] == '.') {
        return 0;                                                 /* ".." */
    }
    if (s[start] == ' ' || s[end - 1u] == ' ' || s[end - 1u] == '.') {
        return 0;                    /* leading space / trailing space|dot */
    }
    for (k = start; k < end; ++k) {
        if ((unsigned char)s[k] < (unsigned char)' ' ||
            (unsigned char)s[k] > (unsigned char)0x7E) {
            return 0; /* [R6-3] non-printable ASCII (control bytes end a
                       * FatFs name; >= 0x7F — DEL and the OEM/CP437 face
                       * the pinned volume uppercases through Unicode —
                       * leaves the ASCII-folding open-path ledger unable
                       * to recognise a later alias of the same entry)   */
        }
        if (s[k] == '~') {
            return 0;                         /* "FOO~1EXT" 8.3 alias      */
        }
    }
    return 1;
}

static int path_is_clean(const vdog_sd_t *sd, const char *path)
{
    size_t len = 0u;
    size_t elem_start;
    size_t i;

    if (path == NULL) {
        return 0;
    }
    while (path[len] != '\0' && len <= VDOG_SD_PATH_MAX) {
        if (path[len] == '\\') {
            return 0; /* backslash is not a valid separator here       */
        }
        len++;
    }
    if (len == 0u || len > VDOG_SD_PATH_MAX) {
        return 0;
    }
    if (path[0] != '/') {
        return 0; /* absolute in-volume paths only                     */
    }
    /* Element scan: every component must answer the SAME canonical-name
     * rules the pinned FatFs applies before it resolves a path [R5-2]. */
    elem_start = 1u;
    for (i = 1u; i <= len; ++i) {
        if (i == len || path[i] == '/') {
            if (!name_elem_is_canonical(path, elem_start, i)) {
                return 0;
            }
            elem_start = i + 1u;
        }
    }
    /* The qualification scratch file — and its whole candidate family
     * (review 1.4 R4-4) — is never a recording target. */
    if (sd_str_ieq(path, sd->cfg.qualify_path) ||
        scratch_family_match(path, sd->cfg.qualify_path)) {
        return 0;
    }
    return 1;
}

/* [R1-9] The CONFIGURED prefix gets the SAME canonical-name hygiene every
 * caller-supplied path gets: a component the pinned FatFs normalizes
 * ("vdog ", "vdog.", " vdog", "FOO~1", a control byte) is a CONFIGURATION
 * alias, and the prefix-EQUALITY fast paths of dir_open/stat compare
 * strings — without this check a malformed config would hand the driver a
 * name the open-path ledger could not recognise later. vdog_sd_ensure_prefix
 * runs the identical walk before it creates anything [R1-M1]. */
static int prefix_is_canonical(const char *pfx)
{
    size_t n;

    if (pfx == NULL || pfx[0] != '/') {
        return 0;
    }
    for (n = 0u; pfx[n] != '\0'; ++n) {
        if (pfx[n] == '\\') {
            return 0; /* no backslash faces */
        }
    }
    if (n > (size_t)VDOG_SD_PATH_MAX) {
        return 0;
    }
    n = 0u;
    while (pfx[n] != '\0') {
        size_t start;

        if (pfx[n] != '/') {
            return 0; /* absolute only */
        }
        if (pfx[n + 1u] == '\0') {
            break; /* trailing separator: the walk is complete */
        }
        if (pfx[n + 1u] == '/') {
            return 0; /* empty element "//" */
        }
        start = n + 1u;
        while (pfx[n + 1u] != '\0' && pfx[n + 1u] != '/') {
            n++;
        }
        if (!name_elem_is_canonical(pfx, start, n + 1u)) {
            return 0;
        }
        n++; /* step over the separator (or finish) */
    }
    return 1;
}

static int path_under_prefix(const vdog_sd_t *sd, const char *path)
{
    const char *pfx = sd->cfg.record_prefix;
    size_t n = 0u;

    if (pfx == NULL || path == NULL) {
        return 0;
    }
    while (pfx[n] != '\0') {
        char a = pfx[n];
        char b = path[n];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = (char)(b - 'A' + 'a');
        }
        if (a != b) {
            return 0;
        }
        n++;
    }
    return path[n] != '\0'; /* strictly UNDER the prefix, not equal to it */
}

/* ---- handle validation --------------------------------------------------- */

/* Magic, slot bound, reserved-zero, slot liveness and generation, all
 * checked against the LIVE slot table — never against the caller's copy
 * beyond its stamped values. Handles are values, so a close (which bumps
 * the generation) poisons every outstanding copy; a handle cannot alias a
 * later file in the same slot. On refusal, handle_rejects counts it and
 * the driver is NEVER touched. */
static int validate_handle(vdog_sd_t *sd, const vdog_sd_handle_t *h,
                           int need_write)
{
    if (sd == NULL || h == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (h->magic != VDOG_SD_HANDLE_MAGIC || h->slot >= VDOG_SD_MAX_HANDLES ||
        h->_reserved != 0u) {
        sd->stats.handle_rejects += 1u;
        return VDOG_ERR_SD_HANDLE; /* forged or corrupted value             */
    }
    if (!sd->slots[h->slot].used || sd->slots[h->slot].gen != h->gen ||
        sd->slots[h->slot].session != h->session) {
        sd->stats.handle_rejects += 1u; /* closed, recycled, or from an
                                         * earlier session (R1-10)          */
        return VDOG_ERR_SD_HANDLE;
    }
    if (need_write && !sd->slots[h->slot].writable) {
        return VDOG_ERR_SD_HANDLE; /* read-only handle asked to write       */
    }
    return VDOG_OK;
}

/* Classify an op failure as fatal-to-session vs bounded/returnable.
 * DRV_DENIED is file-level refusal (the medium itself still answers):
 * bounded — a recording op refused by the filesystem does not reclassify
 * the card, and never tears the session down. True media write-protection
 * is DRV_READ_ONLY, the driver's own verdict, and stays fatal. */
static int driver_failure_is_fatal(int drv_rc)
{
    switch (drv_rc) {
        case VDOG_SD_DRV_NO_CARD:
        case VDOG_SD_DRV_UNSUPPORTED_FS:
        case VDOG_SD_DRV_CORRUPT_FS:
        case VDOG_SD_DRV_READ_ONLY:
        case VDOG_SD_DRV_IO:
        case VDOG_SD_DRV_TIMEOUT:
            return 1;
        default: /* OUT_OF_SPACE, NO_MEM, DENIED, EXISTS, NOT_FOUND:
                  * bounded, retryable, and state-preserving            */
            return 0;
    }
}

/* Decide what a failed QUALIFICATION write step MEANS. Review 1.4 R1-11:
 * a readable LBA 0 does NOT prove write protection, so the core no longer
 * reclassifies a generic transport failure as READ_ONLY from a lone read
 * probe. The three honest faces stay distinct:
 *   - DRV_READ_ONLY: the driver's own write-protect verdict (this board
 *     has no WP pin — only a driver that truly knows it may say so);
 *   - DRV_DENIED anywhere (open/write/sync/truncate of the scratch):
 *     a FILESYSTEM refusal, never a write-protect claim — it ends the
 *     session as a bounded IO fault (reviews 1.4 R2-8 + R5-4);
 *   - anything else (DRV_IO, timeouts that are not the driver's stall
 *     verdict): a storage fault, landed as IO_FAULT like any other. */
static int qualification_write_fault(vdog_sd_t *sd, int rc)
{
    return fail_session(sd, rc);
}

/* Map a BOUNDED (non-session-ending) driver failure to its public error.
 * Media-full counts the bounded out_of_space stat; "not found" and
 * "already exists" are ordinary answers (the session stays QUALIFIED);
 * file-level DENIED reports the refusal without reclassifying the medium;
 * anything else stays a plain driver error. */
static int bounded_drv_err(vdog_sd_t *sd, int rc)
{
    if (rc == VDOG_SD_DRV_OUT_OF_SPACE) {
        sd->stats.out_of_space += 1u;
        return VDOG_ERR_SD_OUT_OF_SPACE;
    }
    if (rc == VDOG_SD_DRV_NOT_FOUND) {
        return VDOG_ERR_SD_NOT_FOUND;
    }
    if (rc == VDOG_SD_DRV_EXISTS) {
        return VDOG_ERR_SD_EXISTS;
    }
    if (rc == VDOG_SD_DRV_DENIED) {
        return VDOG_ERR_SD_DENIED; /* bounded file-level refusal — NOT a
                                    * write-protect claim (reviews R1-11
                                    * + R5-4): READ_ONLY is ONLY ever the
                                    * driver's own DRV_READ_ONLY verdict  */
    }
    return VDOG_ERR_DRIVER;
}

/* ---- lifecycle (plan v2 F2 ordering) ------------------------------------ */

/* Session ids come from a monotonic seed that no init() ever resets, so
 * slot+gen values from a previous session can never collide with the
 * first handles handed out after a fresh init (review 1.4 R1-10). */
static uint32_t s_vdog_sd_session_seed;

int vdog_sd_init(vdog_sd_t *sd, const vdog_sd_config_t *cfg)
{
    const char *reason = NULL;
    const vdog_sd_driver_t *d;
    unsigned i;

    if (sd == NULL || cfg == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    d = cfg->drv;
    if (d == NULL || d->probe == NULL || d->read_blocks == NULL ||
        d->fs_mount == NULL || d->fs_unmount == NULL ||
        d->card_deinit == NULL || d->file_open == NULL ||
        d->file_read == NULL || d->file_write == NULL ||
        d->file_size == NULL || d->file_sync == NULL ||
        d->file_truncate == NULL || d->file_close == NULL ||
        d->file_remove == NULL || cfg->now_us == NULL) {
        return VDOG_ERR_INVALID_ARG; /* broken contract: refuse to start    */
    }
    if (cfg->chunk_max < VDOG_SD_CHUNK_MIN || cfg->chunk_max > VDOG_SD_CHUNK_MAX) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (vdog_sd_check_pin_map(&cfg->pins, &reason) != VDOG_OK) {
        (void)reason; /* surfaced through the pinned reason string in tests */
        return VDOG_ERR_SD_PINMAP;
    }

    memset(sd, 0, sizeof(*sd));
    sd->cfg = *cfg;
    sd->session = ++s_vdog_sd_session_seed; /* never rewound by any init   */
    for (i = 0u; i < VDOG_SD_MAX_HANDLES; ++i) {
        sd->slots[i].session = sd->session;
    }
    if (sd->cfg.qualify_path == NULL) {
        sd->cfg.qualify_path = VDOG_SD_QUALIFY_PATH;
    }
    if (sd->cfg.record_prefix == NULL) {
        sd->cfg.record_prefix = VDOG_SD_RECORD_PREFIX;
    }
    /* [R1-9] ONE pure verdict per session: every driver-facing path that
     * could otherwise be answered by prefix EQUALITY (dir_open, stat)
     * requires it, so a malformed configured prefix never reaches the
     * driver. A malformed prefix still configures (the [R1-M1] pinned
     * contract: it refuses at USE with zero side effects), it simply gets
     * no fast path. */
    sd->prefix_clean =
        (uint8_t)(prefix_is_canonical(sd->cfg.record_prefix) != 0 ? 1u : 0u);
    vdog_sd_led_init(&sd->led);
    sd->state = VDOG_SD_READY;
    return VDOG_OK;
}

int vdog_sd_mount(vdog_sd_t *sd)
{
    vdog_sd_card_info_t card;
    vdog_sd_fs_info_t info;
    vdog_sd_fs_detail_t detail = VDOG_SD_FS_NONE;
    vdog_sd_file_id_t qfid = 0u;
    uint32_t bpc = 0u; /* allocation unit proven by the accepted BPB [1.8]  */
    int crc;
    uint64_t t0 = 0u;
    uint64_t t1 = 0u;
    uint64_t size = 0u;
    uint64_t off;
    uint32_t got;
    unsigned i;
    int rc;
    uint8_t qfid_valid = 0u;


    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (sd->state != VDOG_SD_READY) {
        return VDOG_ERR_SD_STATE; /* error states require unmount first    */
    }
    sd->fs_detail = VDOG_SD_FS_NONE;
    sd->last_error = 0u;
    sd->vol_base = 0ull;

    /* GPIO21 single ownership BEFORE anything can touch the pad. */
    if (vdog_sd_led_acquire_sd(&sd->led, &sd->led_token) != VDOG_OK) {
        sd->led_token = 0u;
        return VDOG_ERR_SD_LED_OWNED; /* an LED effect holds the pad       */
    }

    /* 1. Raw card probe (no filesystem involved, ever). */
    memset(&card, 0, sizeof(card));
    if (clock_now(sd, &t0) != VDOG_OK) {
        return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
    }
    rc = sd->cfg.drv->probe(sd->cfg.drv->ctx, &card);
    /* Register the acquired resource BEFORE the second clock sample
     * (review 1.4 R1-9): when that sample fails, the rollback must see
     * the card as probed and really de-init it. */
    if (rc == VDOG_SD_DRV_OK && card.present) {
        sd->probed = 1u;
    }
    if (clock_now(sd, &t1) != VDOG_OK) {
        return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
    }
    if (rc == VDOG_SD_DRV_OK) {
        record_op(sd, SD_OP_MOUNT, t0, t1);
    }
    if (rc == VDOG_SD_DRV_NO_CARD) {
        sd->stats.no_card_events += 1u;
    }
    if (rc != VDOG_SD_DRV_OK) {
        return fail_session(sd, rc);
    }
    if (!card.present) {
        sd->stats.no_card_events += 1u;
        return fail_session(sd, VDOG_SD_DRV_NO_CARD);
    }

    /* 2. MBR/BPB classification from RAW reads — zero writes/opens/mounts
     *    on refusal (the host suite counts every call). */
    crc = classify_card(sd, card.total_sectors, &detail, &sd->vol_base, &bpc);
    if (crc != VDOG_OK) {
        sd->fs_detail = detail;
        if (crc == VDOG_ERR_SD_UNSUPPORTED) {
            if (detail == VDOG_SD_FS_NONE) {
                sd->fs_detail = VDOG_SD_FS_UNKNOWN;
            }
            return fail_state(sd, VDOG_ERR_SD_UNSUPPORTED,
                              VDOG_SD_UNSUPPORTED_FS);
        }
        if (crc == VDOG_ERR_SD_IO) {
            return fail_state(sd, VDOG_ERR_SD_IO, VDOG_SD_IO_FAULT);
        }
        if (crc == VDOG_ERR_SD_STALL) {
            /* A classification read measured past the stall bound: the
             * planned state-machine row is IO_STALL, with full rollback. */
            return fail_session(sd, VDOG_SD_DRV_TIMEOUT);
        }
        if (crc == VDOG_ERR_SD_CAPACITY) {
            return fail_state(sd, VDOG_ERR_SD_CAPACITY, VDOG_SD_CAP_FAIL);
        }
        if (crc == VDOG_ERR_DRIVER) {
            return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
        }
        return fail_state(sd, VDOG_ERR_SD_CORRUPT, VDOG_SD_CORRUPT_FS);
    }
    sd->fs_detail = VDOG_SD_FS_FAT32;

    /* 3. Filesystem mount (never formats) + type cross-check. */
    memset(&info, 0, sizeof(info));
    info.fs_hint = VDOG_SD_FS_UNKNOWN;
    if (clock_now(sd, &t0) != VDOG_OK) {
        return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
    }
    /* The driver must confirm FatFs mounted the SAME volume the raw
     * classifier validated (R2-4): ff.c picks LBA 0 first and then scans
     * partition starts with no boot-flag/type filter, so a crafted or
     * rotten table can land it somewhere else entirely. */
    rc = sd->cfg.drv->fs_mount(sd->cfg.drv->ctx, &info, sd->vol_base);
    if (rc == VDOG_SD_DRV_OK) {
        sd->mounted = 1u; /* registered before the second clock sample     */
    }
    if (clock_now(sd, &t1) != VDOG_OK) {
        return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
    }
    if (rc == VDOG_SD_DRV_OK) {
        record_op(sd, SD_OP_MOUNT, t0, t1);
    }
    if (rc != VDOG_SD_DRV_OK) {
        return fail_session(sd, rc);
    }
    if (info.fs_hint == VDOG_SD_FS_FAT16 || info.fs_hint == VDOG_SD_FS_FAT12 ||
        info.fs_hint == VDOG_SD_FS_EXFAT) {
        sd->fs_detail = info.fs_hint;
        return fail_state(sd, VDOG_ERR_SD_UNSUPPORTED,
                          VDOG_SD_UNSUPPORTED_FS);
    }
    if (info.fs_hint == VDOG_SD_FS_NONE) {
        return fail_state(sd, VDOG_ERR_SD_CORRUPT, VDOG_SD_CORRUPT_FS);
    }
    if (info.fs_hint != VDOG_SD_FS_FAT32) {
        /* Review 1.4 R1-2: scratch I/O is only ever run against a
         * CONFIRMED FAT32 mount. An unconfirmed (unknown) mount type is
         * not confirmation: refuse before a single file op, never after. */
        sd->fs_detail = VDOG_SD_FS_UNKNOWN;
        return fail_state(sd, VDOG_ERR_SD_UNSUPPORTED,
                          VDOG_SD_UNSUPPORTED_FS);
    }

    /* 4. Capacity sanity — never unsigned-underflows allocated_bytes. */
    if (info.total_bytes == 0u || info.free_bytes > info.total_bytes) {
        return fail_state(sd, VDOG_ERR_SD_CAPACITY, VDOG_SD_CAP_FAIL);
    }
    sd->cap.total_bytes = info.total_bytes;
    sd->cap.free_bytes = info.free_bytes;
    sd->cap.allocated_bytes = info.total_bytes - info.free_bytes;
    sd->cap.usable_bytes = vdog_sd_usable_pool_bytes(info.total_bytes);
    /* [1.8 Q4] The allocation unit is the BPB's, proven during the
     * classification that landed us here (bpc is zero on every refused
     * classification, and this line is only reachable past it). Geometry
     * from the boot record, never from a volume re-read.                  */
    sd->cap.bytes_per_cluster = bpc;
    sd->cap.valid = 1u;

    /* 5. Bounded read-write qualification on the scratch file. The
     * scratch is created EXCLUSIVELY (review 1.4 R1-4): FA_CREATE_ALWAYS
     * semantics could clobber a pre-existing file at that path, so the
     * driver must answer exclusive-create here. Collision semantics are
     * clean and bounded (review 1.4 R4-4): ANY incumbent at a candidate
     * name is a stranger — we move to the next candidate untouched and
     * never remove what we did not create. */
    {
        const uint32_t qopts = VDOG_SD_OF_READ | VDOG_SD_OF_WRITE |
                               VDOG_SD_OF_CREATE;
        unsigned cand;
        if (clock_now(sd, &t0) != VDOG_OK) {
            return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
        }
        /* Review 1.4 R3-5 + R4-4: a scratch is OURS exactly when we
         * exclusively created it THIS mount — never by content-guessing
         * ownership of a file we did not create. Walk bounded candidate
         * names; a collision with ANY incumbent (empty, foreign,
         * half-written, or a perfect lookalike of the public qualify
         * pattern) moves to the next candidate untouched. NO sweep: the
         * only file ever unlinked is the one we created below.        */
        sd->scratch_n = 0u;
        sd->scratch_mine = -1;
        rc = VDOG_SD_DRV_EXISTS;
        for (cand = 0u; cand < VDOG_SD_SCRATCH_CANDIDATES; ++cand) {
            scratch_candidate(sd, cand, sd->scratch[cand],
                              sizeof(sd->scratch[cand]));
            sd->scratch_n = cand + 1u;
            rc = sd->cfg.drv->file_open(sd->cfg.drv->ctx,
                                        sd->scratch[cand], qopts, &qfid);
            if (rc == VDOG_SD_DRV_OK) {
                sd->scratch_mine = (int)cand; /* ownership = creation      */
                break;
            }
            if (rc != VDOG_SD_DRV_EXISTS) {
                break; /* genuine fault: honest session failure below     */
            }
            /* Review 1.4 R4-4: NO content-based sweep anywhere. An
             * incumbent at ANY candidate — empty, foreign, or a perfect
             * byte-for-byte lookalike of the public qualification
             * pattern — is a STRANGER: a fixed pattern establishes
             * content, never ownership. We move to the next candidate
             * untouched; the only file ever unlinked is the one THIS
             * attempt exclusively created (removed at the end of
             * qualification below).                                    */
        }
        if (rc == VDOG_SD_DRV_OK) {
            qfid_valid = 1u; /* registered before the second clock sample   */
        }
        if (clock_now(sd, &t1) != VDOG_OK) {
            if (qfid_valid != 0u) {
                (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            }
            return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
        }
        if (rc == VDOG_SD_DRV_OK) {
        record_op(sd, SD_OP_MOUNT, t0, t1);
    }
        if (rc == VDOG_SD_DRV_READ_ONLY) {
            return fail_session(sd, VDOG_SD_DRV_READ_ONLY);
        }
        if (rc == VDOG_SD_DRV_DENIED) {
            /* Review 1.4 R2-8: FR_DENIED is a FILESYSTEM refusal (root
             * dir full, path is a directory, permissions) — the media
             * itself may be perfectly writable. A WRITE-PROTECT claim
             * belongs to a driver's OWN verdict (DRV_READ_ONLY / the
             * pinned ff.c's FR_WRITE_PROTECTED for STA_PROTECT), never
             * to a guess from a generic refusal: honest landing here is
             * an IO fault, not READ_ONLY. */
            return fail_session(sd, VDOG_SD_DRV_IO);
        }
        if (rc != VDOG_SD_DRV_OK) {
            return fail_session(sd, rc);
        }
    }

    /* Write the qualification pattern in bounded chunks. */
    for (off = 0u; off < VDOG_SD_QUALIFY_BYTES; off += sd->cfg.chunk_max) {
        uint8_t pattern[VDOG_SD_CHUNK_MAX];
        const uint32_t n = (uint32_t)(((uint64_t)sd->cfg.chunk_max >
                                       (VDOG_SD_QUALIFY_BYTES - off))
                                      ? (VDOG_SD_QUALIFY_BYTES - off)
                                      : sd->cfg.chunk_max);
        for (i = 0u; i < n; ++i) {
            pattern[i] = qualify_byte(off + i);
        }
        if (clock_now(sd, &t0) != VDOG_OK) {
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
        }
        rc = sd->cfg.drv->file_write(sd->cfg.drv->ctx, qfid, off, pattern,
                                     n, NULL);
        if (clock_now(sd, &t1) != VDOG_OK) {
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
        }
        if (rc == VDOG_SD_DRV_OK) {
        record_op(sd, SD_OP_WRITE, t0, t1);
    }
        if (rc == VDOG_SD_DRV_READ_ONLY) {
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return fail_session(sd, VDOG_SD_DRV_READ_ONLY);
        }
        if (rc == VDOG_SD_DRV_DENIED) {
            /* Review 1.4 R5-4: same rule as the scratch OPEN (R2-8) —
             * a FILE-level refusal on the qualification write is NOT a
             * write-protect claim (that verdict belongs to the driver
             * alone). It ends the session as a bounded IO fault.       */
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return fail_session(sd, VDOG_SD_DRV_IO);
        }
        if (rc != VDOG_SD_DRV_OK) {
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return qualification_write_fault(sd, rc);
        }
    }

    /* Sync, verify size, read back every byte, truncate to zero. */
    if (clock_now(sd, &t0) != VDOG_OK) {
        (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
        return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
    }
    rc = sd->cfg.drv->file_sync(sd->cfg.drv->ctx, qfid);
    if (clock_now(sd, &t1) != VDOG_OK) {
        (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
        return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
    }
    if (rc == VDOG_SD_DRV_OK) {
        record_op(sd, SD_OP_SYNC, t0, t1);
    }
    if (rc == VDOG_SD_DRV_READ_ONLY) {
        (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
        return fail_session(sd, VDOG_SD_DRV_READ_ONLY);
    }
    if (rc == VDOG_SD_DRV_DENIED) {
        /* Review 1.4 R5-4: the sync half of qualification follows the
         * same rule as open/write — a file-level refusal never minted
         * the READ_ONLY state (it lands as IO_FAULT).                 */
        (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
        return fail_session(sd, VDOG_SD_DRV_IO);
    }
    if (rc != VDOG_SD_DRV_OK) {
        (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
        /* A sync fault that is not a write-refusal verdict is a storage
         * fault (review 1.4 R1-11): it lands as IO_FAULT, never as a
         * reclassified READ_ONLY guess. */
        return qualification_write_fault(sd, rc);
    }
    if (sd->cfg.drv->file_size(sd->cfg.drv->ctx, qfid, &size) !=
            VDOG_SD_DRV_OK ||
        size != VDOG_SD_QUALIFY_BYTES) {
        (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
        return fail_state(sd, VDOG_ERR_SD_IO, VDOG_SD_IO_FAULT);
    }
    for (off = 0u; off < VDOG_SD_QUALIFY_BYTES; off += sd->cfg.chunk_max) {
        uint8_t rb[VDOG_SD_CHUNK_MAX];
        const uint32_t n = (uint32_t)(((uint64_t)sd->cfg.chunk_max >
                                       (VDOG_SD_QUALIFY_BYTES - off))
                                      ? (VDOG_SD_QUALIFY_BYTES - off)
                                      : sd->cfg.chunk_max);
        got = 0u;
        if (clock_now(sd, &t0) != VDOG_OK) {
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
        }
        rc = sd->cfg.drv->file_read(sd->cfg.drv->ctx, qfid, off, rb, n, &got);
        if (clock_now(sd, &t1) != VDOG_OK) {
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
        }
        if (rc == VDOG_SD_DRV_OK) {
        record_op(sd, SD_OP_READ, t0, t1);
    }
        if (rc != VDOG_SD_DRV_OK) {
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return fail_session(sd, rc);
        }
        if (got != n) {
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return fail_session(sd, VDOG_SD_DRV_IO);
        }
        for (i = 0u; i < n; ++i) {
            if (rb[i] != (uint8_t)(((off + i) * 31u) + 7u)) {
                (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
                return fail_state(sd, VDOG_ERR_SD_IO, VDOG_SD_IO_FAULT);
            }
        }
    }
    if (clock_now(sd, &t0) != VDOG_OK) {
        (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
        return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
    }
    rc = sd->cfg.drv->file_truncate(sd->cfg.drv->ctx, qfid, 0u);
    if (clock_now(sd, &t1) != VDOG_OK) {
        (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
        return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
    }
    if (rc == VDOG_SD_DRV_OK) {
        record_op(sd, SD_OP_TRUNCATE, t0, t1);
    }
    if (rc != VDOG_SD_DRV_OK) {
        (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
        /* Review 1.4 R5-4: DRV_DENIED through fail_session would map to
         * a BOUNDED refusal and LEAVE sd->state == READY while the
         * qualification scratch stays half-alive — mid-qualification a
         * refusal is a session-ending storage fault like every other
         * step, and never a write-protect claim.                       */
        return fail_session(sd,
                            (rc == VDOG_SD_DRV_DENIED) ? VDOG_SD_DRV_IO
                                                       : rc);
    }
    (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
    /* Remove exactly the scratch THIS mount created (R3-5) — never a
     * path we merely probed and never owned. */
    if (sd->scratch_mine < 0 ||
        sd->cfg.drv->file_remove(sd->cfg.drv->ctx,
                                 sd->scratch[sd->scratch_mine]) !=
            VDOG_SD_DRV_OK) {
        /* "scratch removed cleanly" is part of qualification. */
        return fail_state(sd, VDOG_ERR_SD_IO, VDOG_SD_IO_FAULT);
    }
    sd->scratch_mine = -1;

    sd->state = VDOG_SD_QUALIFIED;
    sd->stats.mounts_ok += 1u;
    return VDOG_OK;
}

int vdog_sd_unmount(vdog_sd_t *sd)
{
    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (sd->state == VDOG_SD_UNINIT) {
        return VDOG_OK; /* nothing was ever taken                            */
    }
    teardown_resources(sd);
    sd->fs_detail = VDOG_SD_FS_NONE;
    sd->state = VDOG_SD_READY;
    return VDOG_OK;
}

int vdog_sd_shutdown(vdog_sd_t *sd)
{
    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Review 1.4 R2-2: a live LED reservation SURVIVES shutdown — the
     * pad stays claimed by the effect until vdog_sd_led_end_effect (or
     * release) hands it back, so shutdown while an effect holds the pad
     * is refused outright. That is what keeps the next adapter from
     * taking the socket (and the pad) underneath a live reservation.  */
    if (vdog_sd_led_owner(&sd->led) == VDOG_SD_LED_LED) {
        return VDOG_ERR_SD_LED_OWNED;
    }
    if (sd->state != VDOG_SD_UNINIT) {
        teardown_resources(sd);
    }
    sd->fs_detail = VDOG_SD_FS_NONE;
    sd->state = VDOG_SD_UNINIT;
    return VDOG_OK;
}

int vdog_sd_notify_card_removed(vdog_sd_t *sd)
{
    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (sd->state == VDOG_SD_UNINIT) {
        return VDOG_OK;
    }
    teardown_resources(sd); /* best-effort close/invalidation of handles   */
    sd->stats.card_removals += 1u;
    sd->last_error = (uint8_t)VDOG_SD_DRV_NO_CARD;
    sd->fs_detail = VDOG_SD_FS_NONE;
    sd->state = VDOG_SD_NO_CARD;
    return VDOG_OK;
}

/* ---- recording files (the §1.4 pre-validation gate) --------------------- */

int vdog_sd_open_recording(vdog_sd_t *sd, const char *path, uint8_t create,
                           uint8_t write_access,
                           vdog_sd_handle_t *out_handle)
{
    unsigned i;
    uint32_t opts;
    int rc;

    if (sd == NULL || out_handle == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(out_handle, 0, sizeof(*out_handle)); /* never a live value      */
    /* Hygiene FIRST, before even the state gate (plan v2 F4): refused
     * with zero driver calls from ANY state. */
    if (!path_is_clean(sd, path) || !path_under_prefix(sd, path)) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        sd->stats.refused_prequal += 1u; /* the §1.4 gate, measured        */
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    for (i = 0u; i < VDOG_SD_MAX_HANDLES; ++i) {
        if (!sd->slots[i].used) {
            break;
        }
    }
    if (i == VDOG_SD_MAX_HANDLES) {
        return VDOG_ERR_SD_HANDLE; /* table full: bounded, no leak          */
    }
    opts = VDOG_SD_OF_READ |
           (write_access != 0u ? VDOG_SD_OF_WRITE : 0u) |
           (create != 0u ? VDOG_SD_OF_CREATE : 0u);
    rc = sd->cfg.drv->file_open(sd->cfg.drv->ctx, path, opts,
                                &sd->slots[i].fid);
    if (rc != VDOG_SD_DRV_OK) {
        sd->last_error = (uint8_t)rc;
        if (driver_failure_is_fatal(rc)) {
            return fail_session(sd, rc);
        }
        return bounded_drv_err(sd, rc);
    }
    sd->slots[i].used = 1u;
    sd->slots[i].gen += 1u;
    sd->slots[i].session = sd->session;
    sd->slots[i].offset = 0u;
    sd->slots[i].writable = (write_access != 0u) ? 1u : 0u;
    /* Open-path ledger (stage 1.5 B2): the hygiene gate already proved
     * len <= VDOG_SD_PATH_MAX, so this copy always fits with the NUL. */
    memcpy(sd->slots[i].path, path, strlen(path) + 1u);
    out_handle->magic = VDOG_SD_HANDLE_MAGIC;
    out_handle->gen = sd->slots[i].gen;
    out_handle->session = sd->session;
    out_handle->slot = (uint16_t)i;
    out_handle->_reserved = 0u;
    return VDOG_OK;
}

int vdog_sd_seek(vdog_sd_t *sd, const vdog_sd_handle_t *h, uint64_t offset)
{
    int rc;
    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = validate_handle(sd, h, 0);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    if (offset > VDOG_SD_FAT32_MAX_BYTES) {
        return VDOG_ERR_SD_RANGE; /* never narrowed to 32 bits             */
    }
    sd->slots[h->slot].offset = offset;
    return VDOG_OK;
}

int vdog_sd_write(vdog_sd_t *sd, const vdog_sd_handle_t *h,
                  const uint8_t *src, uint32_t len, uint32_t *written_out)
{
    uint64_t off;
    uint32_t done = 0u;
    int rc;

    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = validate_handle(sd, h, 1);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    if (src == NULL && len != 0u) {
        return VDOG_ERR_INVALID_ARG;
    }
    off = sd->slots[h->slot].offset;
    if (len != 0u && (off + (uint64_t)len) > VDOG_SD_FAT32_MAX_BYTES) {
        /* A FAT32 file cannot reach 4 GiB: the pinned ff.c clips a write
         * whose END hits 4 GiB (fptr-wrap guard in the file-write loop)
         * into FR_OK
         * + short count, which would masquerade as media-full. Refuse
         * honestly BEFORE any driver call (review 1.4 R2-5).              */
        return VDOG_ERR_SD_RANGE; /* plan v2 F3: zero driver calls          */
    }
    while (done < len) {
        const uint32_t n =
            (uint32_t)(((uint64_t)sd->cfg.chunk_max >
                        ((uint64_t)len - done))
                           ? ((uint64_t)len - done)
                           : sd->cfg.chunk_max);
        uint64_t t0 = 0u;
        uint64_t t1 = 0u;
        uint32_t committed = VDOG_SD_COMMIT_UNKNOWN;
        int timed;
        if (clock_now(sd, &t0) != VDOG_OK) {
            /* telemetry died BEFORE the driver ran: nothing new landed    */
            sd->slots[h->slot].offset = off;
            if (written_out != NULL) {
                *written_out = done;
            }
            return VDOG_ERR_DRIVER;
        }
        rc = sd->cfg.drv->file_write(sd->cfg.drv->ctx,
                                     sd->slots[h->slot].fid, off,
                                     src + done, n, &committed);
        timed = (clock_now(sd, &t1) == VDOG_OK);
        if (timed) {
            if (rc == VDOG_SD_DRV_OK) {
                record_op(sd, SD_OP_WRITE, t0, t1);
            }
        } else {
            record_op_count(sd, SD_OP_WRITE); /* attempt counted, elapsed
                                               * UNKNOWN — never fake a 0 */
        }
        if (rc == VDOG_SD_DRV_OUT_OF_SPACE) {
            /* Media-full mid-chunk (reviews 1.4 R1-8 + R2-5): advance by
             * the byte count the DRIVER reports committed — the pinned
             * ff.c *bw carried through the vtable. A size-delta estimate
             * is WRONG for overwrites (the existing size stays put while
             * only part of the new request lands), so it is used only
             * when the driver could not say, and even then never claims
             * 0 after bytes landed or trails the medium's own end.       */
            const uint64_t room = (uint64_t)len - (uint64_t)done;
            uint64_t landed;
            if (committed == VDOG_SD_COMMIT_UNKNOWN) {
                /* Review 1.4 R4-5: a SILENT portable driver gets no
                 * size-based guess. An overwrite never moves the file
                 * size, so the old size fallback could report a whole
                 * existing file as written when the driver admitted
                 * nothing. The honest bounded answer: progress stops
                 * where certainty ends — the stream offset does NOT
                 * advance past this chunk, the caller already-completed
                 * bytes stand, and the chunk outcome surfaces as
                 * unverified. Not fatal: media-full stays recoverable. */
                sd->slots[h->slot].offset = off; /* chunk start           */
                if (written_out != NULL) {
                    *written_out = done;
                }
                return VDOG_ERR_SD_WRITE_UNKNOWN;
            }
            /* The driver SPOKE (review 1.4 R3-6): its word — even zero —
             * outranks any estimate, capped at this chunk.              */
            landed = (uint64_t)committed;
            if (landed > (uint64_t)n) {
                landed = (uint64_t)n;
            }
            if (landed > room) {
                landed = room;
            }
            done += (uint32_t)landed;
            off += landed;
            sd->slots[h->slot].offset = off; /* partial progress is honest  */
            if (written_out != NULL) {
                *written_out = done;
            }
            return bounded_drv_err(sd, rc);
        }
        if (rc != VDOG_SD_DRV_OK) {
            sd->slots[h->slot].offset = off; /* partial progress is honest  */
            if (written_out != NULL) {
                *written_out = done;
            }
            if (driver_failure_is_fatal(rc)) {
                return fail_session(sd, rc);
            }
            return bounded_drv_err(sd, rc);
        }
        /* DRV_OK contract: the driver committed the whole chunk. */
        done += n;
        off += n;
        if (!timed) {
            /* The op COMPLETED on the medium (review 1.4 R2-6): telemetry
             * loss never swallows that fact — progress is applied FIRST,
             * then the clock failure surfaces, so a retry resumes from
             * the honest offset instead of re-issuing accepted bytes.    */
            sd->slots[h->slot].offset = off;
            if (written_out != NULL) {
                *written_out = done;
            }
            return VDOG_ERR_DRIVER;
        }
    }
    sd->slots[h->slot].offset = off;
    if (written_out != NULL) {
        *written_out = done;
    }
    return VDOG_OK;
}

int vdog_sd_read(vdog_sd_t *sd, const vdog_sd_handle_t *h,
                 uint8_t *dst, uint32_t want, uint32_t *got_out)
{
    uint64_t off;
    uint32_t done = 0u;
    int rc;

    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = validate_handle(sd, h, 0);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    if (dst == NULL && want != 0u) {
        return VDOG_ERR_INVALID_ARG;
    }
    off = sd->slots[h->slot].offset;
    if (want != 0u &&
        (off > VDOG_SD_FAT32_MAX_BYTES ||
         (off + (uint64_t)want - 1u) > VDOG_SD_FAT32_MAX_BYTES)) {
        return VDOG_ERR_SD_RANGE;
    }
    while (done < want) {
        const uint32_t n =
            (uint32_t)(((uint64_t)sd->cfg.chunk_max >
                        ((uint64_t)want - done))
                           ? ((uint64_t)want - done)
                           : sd->cfg.chunk_max);
        uint32_t got = 0u;
        uint64_t t0 = 0u;
        uint64_t t1 = 0u;
        int timed;
        if (clock_now(sd, &t0) != VDOG_OK) {
            sd->slots[h->slot].offset = off;
            if (got_out != NULL) {
                *got_out = done;
            }
            return VDOG_ERR_DRIVER;
        }
        rc = sd->cfg.drv->file_read(sd->cfg.drv->ctx, sd->slots[h->slot].fid,
                                    off, dst + done, n, &got);
        timed = (clock_now(sd, &t1) == VDOG_OK);
        if (timed) {
            if (rc == VDOG_SD_DRV_OK) {
                record_op(sd, SD_OP_READ, t0, t1);
            }
        } else {
            record_op_count(sd, SD_OP_READ);
        }
        if (rc != VDOG_SD_DRV_OK) {
            sd->slots[h->slot].offset = off;
            if (got_out != NULL) {
                *got_out = done;
            }
            if (driver_failure_is_fatal(rc)) {
                return fail_session(sd, rc);
            }
            return bounded_drv_err(sd, rc);
        }
        done += got;
        off += got;
        if (!timed) {
            /* bytes landed; only the telemetry died (review 1.4 R2-6).
             * Review 1.4 R5 cleanup: this check comes BEFORE the EOF
             * break — a dead clock on the chunk that happens to end the
             * stream must still surface VDOG_ERR_DRIVER, never a silent
             * VDOG_OK that hides the fault for one lucky EOF.           */
            sd->slots[h->slot].offset = off;
            if (got_out != NULL) {
                *got_out = done;
            }
            return VDOG_ERR_DRIVER;
        }
        if (got < n) {
            break; /* EOF: short chunk ends the stream honestly             */
        }
    }
    sd->slots[h->slot].offset = off;
    if (got_out != NULL) {
        *got_out = done;
    }
    return VDOG_OK;
}

int vdog_sd_flush(vdog_sd_t *sd, const vdog_sd_handle_t *h)
{
    uint64_t t0 = 0u;
    uint64_t t1 = 0u;
    int timed;
    int rc = validate_handle(sd, h, 1);

    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    if (clock_now(sd, &t0) != VDOG_OK) {
        return VDOG_ERR_DRIVER;
    }
    rc = sd->cfg.drv->file_sync(sd->cfg.drv->ctx, sd->slots[h->slot].fid);
    timed = (clock_now(sd, &t1) == VDOG_OK);
    if (timed) {
        if (rc == VDOG_SD_DRV_OK) {
            record_op(sd, SD_OP_SYNC, t0, t1);
        }
    } else {
        record_op_count(sd, SD_OP_SYNC);
    }
    /* The driver's verdict is applied whether or not the clock survived
     * (review 1.4 R2-6): a removal or timeout reported by file_sync must
     * reach the state machine, never be masked by a telemetry failure.  */
    if (rc != VDOG_SD_DRV_OK) {
        if (driver_failure_is_fatal(rc)) {
            return fail_session(sd, rc);
        }
        return bounded_drv_err(sd, rc);
    }
    if (!timed) {
        return VDOG_ERR_DRIVER; /* the flush landed; only telemetry died   */
    }
    return VDOG_OK;
}

int vdog_sd_truncate(vdog_sd_t *sd, const vdog_sd_handle_t *h, uint64_t size)
{
    uint64_t t0 = 0u;
    uint64_t t1 = 0u;
    int timed;
    int rc = validate_handle(sd, h, 1);

    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    if (size > VDOG_SD_FAT32_MAX_BYTES) {
        return VDOG_ERR_SD_RANGE; /* zero driver calls (plan v2 F3)         */
    }
    if (clock_now(sd, &t0) != VDOG_OK) {
        return VDOG_ERR_DRIVER;
    }
    rc = sd->cfg.drv->file_truncate(sd->cfg.drv->ctx,
                                    sd->slots[h->slot].fid, size);
    timed = (clock_now(sd, &t1) == VDOG_OK);
    if (timed) {
        if (rc == VDOG_SD_DRV_OK) {
            record_op(sd, SD_OP_TRUNCATE, t0, t1);
        }
    } else {
        record_op_count(sd, SD_OP_TRUNCATE);
    }
    if (rc != VDOG_SD_DRV_OK) {
        /* A full volume turning truncate-extent short is bounded: the
         * caller gets OUT_OF_SPACE and the session stays QUALIFIED
         * (review 1.4 R1-8) — never a session fault. Driver verdicts win
         * over telemetry failures (review 1.4 R2-6). */
        if (driver_failure_is_fatal(rc)) {
            return fail_session(sd, rc);
        }
        return bounded_drv_err(sd, rc);
    }
    if (sd->slots[h->slot].offset > size) {
        sd->slots[h->slot].offset = size; /* clamp stream past new EOF      */
    }
    if (!timed) {
        return VDOG_ERR_DRIVER; /* the truncate landed; only telemetry died */
    }
    return VDOG_OK;
}

int vdog_sd_size(vdog_sd_t *sd, const vdog_sd_handle_t *h, uint64_t *out)
{
    int rc = validate_handle(sd, h, 0);

    if (sd == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    rc = sd->cfg.drv->file_size(sd->cfg.drv->ctx, sd->slots[h->slot].fid,
                                out);
    if (rc != VDOG_SD_DRV_OK) {
        if (driver_failure_is_fatal(rc)) {
            return fail_session(sd, rc);
        }
        return bounded_drv_err(sd, rc);
    }
    return VDOG_OK;
}

int vdog_sd_close(vdog_sd_t *sd, const vdog_sd_handle_t *h)
{
    int rc = validate_handle(sd, h, 0);
    int drc;

    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (rc != VDOG_OK) {
        return rc; /* double close lands here: slot already free            */
    }
    drc = sd->cfg.drv->file_close(sd->cfg.drv->ctx, sd->slots[h->slot].fid);
    /* The slot ALWAYS frees — no handle leak even when the driver grumbles;
     * the generation bump then poisons any copy of this ref. */
    sd->slots[h->slot].used = 0u;
    sd->slots[h->slot].gen += 1u;
    sd->slots[h->slot].offset = 0u;
    sd->slots[h->slot].writable = 0u;
    sd->slots[h->slot].path[0] = '\0'; /* open-path ledger cleared */
    if (drc != VDOG_SD_DRV_OK) {
        if (driver_failure_is_fatal(drc)) {
            return fail_session(sd, drc);
        }
        return bounded_drv_err(sd, drc);
    }
    return VDOG_OK;
}

/* ---- Stage 1.5 additive directory/rename/remove (plan 1.5 D1) ----------
 * Every entry mirrors the open_recording discipline EXACTLY: hygiene
 * FIRST (refused from ANY state with zero driver calls), then the
 * QUALIFIED gate (counted), then one driver call mapped through the
 * same bounded/fatal rules. The OPTIONAL vtable entries make the whole
 * surface a no-op with VDOG_ERR_SD_NO_ENTRY on pre-1.5 drivers.      */

/* Stage 1.6 helpers defined in the §3 block below the queries; forward
 * declared so rename/remove can consult the open-dir ledger [H6]. */
static int path_strict_under_ici(const char *anc, const char *desc);
static int any_dir_overlaps(const vdog_sd_t *sd, const char *path);

/* Any live-open slot whose path equals `path` (case-insensitively, as
 * the volume compares names)? */
static int any_slot_has_path(const vdog_sd_t *sd, const char *path)
{
    unsigned i;

    for (i = 0u; i < VDOG_SD_MAX_HANDLES; ++i) {
        if (sd->slots[i].used && sd->slots[i].path[0] != '\0' &&
            sd_str_ieq(sd->slots[i].path, path)) {
            return 1;
        }
    }
    return 0;
}

/* [R6-3] Any live-open path that lives STRICTLY UNDER `anc` — case-folded
 * `slot_path` starts with `anc` + '/'? Exact equality alone (the ledger
 * check above) lets a rename of a CONTAINING directory slip past: the
 * volume moves the directory entry, every file beneath it silently
 * changes absolute path, and the open-path ledger keeps a name nothing
 * can resolve any more — while FF_FS_LOCK = 0 means the volume itself
 * never objects. rename/remove therefore refuse ANY candidate that is an
 * ancestor directory of a live recording, with zero driver calls. */
static int any_slot_under_path(const vdog_sd_t *sd, const char *anc)
{
    size_t alen = 0u;
    unsigned i;

    if (anc == NULL) {
        return 0;
    }
    while (anc[alen] != '\0' && alen <= VDOG_SD_PATH_MAX) {
        alen++;
    }
    if (alen == 0u || alen > VDOG_SD_PATH_MAX) {
        return 0;
    }
    for (i = 0u; i < VDOG_SD_MAX_HANDLES; ++i) {
        const char *p;
        size_t k;
        if (!sd->slots[i].used || sd->slots[i].path[0] == '\0') {
            continue;
        }
        p = sd->slots[i].path;
        for (k = 0u; k < alen; ++k) {
            char a = anc[k];
            char b = p[k];
            if (a >= 'A' && a <= 'Z') {
                a = (char)(a - 'A' + 'a');
            }
            if (b >= 'A' && b <= 'Z') {
                b = (char)(b - 'A' + 'a');
            }
            if (a != b) {
                break;
            }
        }
        if (k == alen && p[k] == '/') {
            return 1; /* strict descendant: anc is a parent of an OPEN file */
        }
    }
    return 0;
}

int vdog_sd_mkdir(vdog_sd_t *sd, const char *path)
{
    int rc;

    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (!path_is_clean(sd, path) || !path_under_prefix(sd, path)) {
        return VDOG_ERR_INVALID_ARG; /* zero driver calls, any state    */
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        sd->stats.refused_prequal += 1u; /* the §1.4 gate, measured     */
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    if (sd->cfg.drv->dir_make == NULL) {
        return VDOG_ERR_SD_NO_ENTRY; /* no faked filesystem primitive   */
    }
    rc = sd->cfg.drv->dir_make(sd->cfg.drv->ctx, path);
    if (rc != VDOG_SD_DRV_OK) {
        sd->last_error = (uint8_t)rc;
        if (driver_failure_is_fatal(rc)) {
            return fail_session(sd, rc);
        }
        return bounded_drv_err(sd, rc); /* EXISTS/NOT_FOUND/... bounded  */
    }
    return VDOG_OK;
}

int vdog_sd_rename(vdog_sd_t *sd, const char *path_old, const char *path_new)
{
    int rc;

    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* BOTH paths pass the full gate (plan v2 F4 discipline), and a
     * case-insensitive self-rename is caller confusion the volume
     * would answer as EXISTS anyway — refuse it up front [v2 M5].    */
    if (!path_is_clean(sd, path_old) || !path_under_prefix(sd, path_old) ||
        !path_is_clean(sd, path_new) || !path_under_prefix(sd, path_new)) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (sd_str_ieq(path_old, path_new)) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        sd->stats.refused_prequal += 1u;
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    /* Renaming a live-open file is silent corruption on a volume with
     * no file-lock enforcement: flush + close first (plan 1.5 B2).
     * [R6-3] So is renaming INTO or OUT OF a directory that CONTAINS a
     * live recording: the ledger tracks absolute paths, and moving the
     * parent strands every open child under an unresolvable name. */
    if (any_slot_has_path(sd, path_old) || any_slot_has_path(sd, path_new) ||
        any_slot_under_path(sd, path_old) ||
        any_slot_under_path(sd, path_new) ||
        any_dir_overlaps(sd, path_old) ||
        any_dir_overlaps(sd, path_new)) {
        return VDOG_ERR_INVALID_ARG; /* [H6]: or collides with a live-open
                                      * directory (FF_FS_LOCK = 0 discipline) */
    }
    if (sd->cfg.drv->file_rename == NULL) {
        return VDOG_ERR_SD_NO_ENTRY;
    }
    rc = sd->cfg.drv->file_rename(sd->cfg.drv->ctx, path_old, path_new);
    if (rc != VDOG_SD_DRV_OK) {
        sd->last_error = (uint8_t)rc;
        if (driver_failure_is_fatal(rc)) {
            return fail_session(sd, rc);
        }
        return bounded_drv_err(sd, rc);
    }
    return VDOG_OK;
}

int vdog_sd_remove(vdog_sd_t *sd, const char *path)
{
    int rc;

    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (!path_is_clean(sd, path) || !path_under_prefix(sd, path)) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        sd->stats.refused_prequal += 1u;
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    if (any_slot_has_path(sd, path) || any_slot_under_path(sd, path) ||
        any_dir_overlaps(sd, path)) {
        return VDOG_ERR_INVALID_ARG; /* remove of a live-open file, of a
                                      * directory CONTAINING one [R6-3], or
                                      * colliding with a live-open dir [H6] */
    }
    rc = sd->cfg.drv->file_remove(sd->cfg.drv->ctx, path);
    if (rc != VDOG_SD_DRV_OK) {
        sd->last_error = (uint8_t)rc;
        if (driver_failure_is_fatal(rc)) {
            return fail_session(sd, rc);
        }
        return bounded_drv_err(sd, rc);
    }
    return VDOG_OK;
}

int vdog_sd_ensure_prefix(vdog_sd_t *sd)
{
    char walk[VDOG_SD_PATH_MAX + 1u];
    const char *pfx;
    size_t n = 0u;
    size_t w = 0u;
    int rc;

    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    pfx = sd->cfg.record_prefix;
    if (pfx == NULL || pfx[0] == '\0') {
        return VDOG_ERR_INVALID_ARG; /* unconfigured: nothing to ensure   */
    }
    /* [R1-M1] The ENTIRE prefix is validated in a pure pass FIRST —
     * before the QUALIFIED gate and before a single dir_make: a
     * malformed config refuses with the same code and ZERO side
     * effects whether or not the session is live. A backslash is never
     * a path separator on this volume and is refused outright.       */
    {
        size_t k;
        if (pfx[0] != '/') {
            return VDOG_ERR_INVALID_ARG; /* must be absolute            */
        }
        for (k = 0u; pfx[k] != '\0'; ++k) {
            if (pfx[k] == '\\') {
                return VDOG_ERR_INVALID_ARG; /* no backslash faces       */
            }
        }
    }
    while (pfx[n] != '\0') {
        size_t start;
        size_t elen;
        if (pfx[n] != '/') {
            return VDOG_ERR_INVALID_ARG; /* must be absolute            */
        }
        if (pfx[n + 1u] == '\0') {
            break; /* trailing separator: the walk is complete          */
        }
        if (pfx[n + 1u] == '/') {
            return VDOG_ERR_INVALID_ARG; /* empty element "//"          */
        }
        start = n + 1u;
        while (pfx[n + 1u] != '\0' && pfx[n + 1u] != '/') {
            n++;
        }
        elen = (n + 1u) - start;
        /* [R5-2] The SAME canonical-name rules as every other entry
         * point: a prefix component that FatFs would normalize is a
         * CONFIGURATION alias (it could name the very directory an open
         * recording lives in), so the pure pass refuses it with zero
         * driver calls exactly like path_is_clean does for a path. */
        if (!name_elem_is_canonical(pfx, start, n + 1u) ||
            w + 1u + elen > VDOG_SD_PATH_MAX) {
            return VDOG_ERR_INVALID_ARG; /* traversal / overflow / alias   */
        }
        walk[w] = '/';
        memcpy(walk + w + 1u, pfx + start, elen);
        w += 1u + elen;
        walk[w] = '\0';
        if (sd_str_ieq(walk, sd->cfg.qualify_path) ||
            scratch_family_match(walk, sd->cfg.qualify_path)) {
            return VDOG_ERR_INVALID_ARG; /* scratch collision refused    */
        }
        n++; /* step over the separator (or finish) */
    }

    /* Validated: only now the session gates (same verdicts as before). */
    if (sd->state != VDOG_SD_QUALIFIED) {
        sd->stats.refused_prequal += 1u;
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    if (sd->cfg.drv->dir_make == NULL) {
        return VDOG_ERR_SD_NO_ENTRY;
    }
    /* Execution walk: every component already passed the pure pass.
     * EXISTS at any step means the component is already there — OK,
     * not an error [v2 B3].                                            */
    n = 0u;
    w = 0u;
    while (pfx[n] != '\0') {
        size_t start;
        size_t elen;
        if (pfx[n + 1u] == '\0') {
            break;
        }
        start = n + 1u;
        while (pfx[n + 1u] != '\0' && pfx[n + 1u] != '/') {
            n++;
        }
        elen = (n + 1u) - start;
        walk[w] = '/';
        memcpy(walk + w + 1u, pfx + start, elen);
        w += 1u + elen;
        walk[w] = '\0';
        n++;
        rc = sd->cfg.drv->dir_make(sd->cfg.drv->ctx, walk);
        if (rc != VDOG_SD_DRV_OK && rc != VDOG_SD_DRV_EXISTS) {
            sd->last_error = (uint8_t)rc;
            if (driver_failure_is_fatal(rc)) {
                return fail_session(sd, rc);
            }
            return bounded_drv_err(sd, rc);
        }
    }
    return VDOG_OK;
}

/* ---- queries ------------------------------------------------------------- */

vdog_sd_state_t vdog_sd_state(const vdog_sd_t *sd)
{
    return (sd == NULL) ? VDOG_SD_UNINIT : sd->state;
}

vdog_sd_fs_detail_t vdog_sd_last_fs_detail(const vdog_sd_t *sd)
{
    return (sd == NULL) ? VDOG_SD_FS_NONE : sd->fs_detail;
}

int vdog_sd_last_error(const vdog_sd_t *sd)
{
    return (sd == NULL) ? 0 : (int)sd->last_error;
}

uint8_t vdog_sd_open_count(const vdog_sd_t *sd)
{
    uint8_t n = 0u;
    unsigned i;
    if (sd == NULL) {
        return 0u;
    }
    for (i = 0u; i < VDOG_SD_MAX_HANDLES; ++i) {
        if (sd->slots[i].used) {
            n++;
        }
    }
    return n;
}

int vdog_sd_capacity(const vdog_sd_t *sd, vdog_sd_capacity_t *out)
{
    if (sd == NULL) {
        return 0;
    }
    if (out != NULL) {
        *out = sd->cap;
    }
    return sd->cap.valid != 0u;
}

/* Stage 1.8 [H5]: the ONLY way a volume figure changes in this project —
 * ask the driver, believe what it answers, update nothing it did not answer.
 * The three refusal rows make zero driver calls; a legal-but-impossible
 * answer makes exactly one and updates nothing (see the header table). */
int vdog_sd_capacity_refresh(vdog_sd_t *sd)
{
    vdog_sd_fs_info_t info;
    int rc;

    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        sd->stats.refused_prequal += 1u;
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    if (sd->cfg.drv->fs_capacity == NULL) {
        /* Pre-1.8 driver: the core never invents a volume figure. */
        return VDOG_ERR_SD_NO_ENTRY;
    }
    memset(&info, 0, sizeof(info));
    rc = sd->cfg.drv->fs_capacity(sd->cfg.drv->ctx, &info);
    if (rc != VDOG_SD_DRV_OK) {
        sd->last_error = (uint8_t)rc;
        if (driver_failure_is_fatal(rc)) {
            return fail_session(sd, rc);
        }
        return bounded_drv_err(sd, rc);
    }
    /* The same sanity bar qualification applies (step 4 of vdog_sd_mount):
     * an impossible pair is a capacity lie, refused with the snapshot
     * EXACTLY as it was — a pruner must never evict against a lie. */
    if (info.total_bytes == 0u || info.free_bytes > info.total_bytes) {
        /* Core-computed refusal (like the classification refusals): it
         * reports no driver verdict, so last_error keeps its meaning.    */
        return VDOG_ERR_SD_CAPACITY;
    }
    sd->cap.total_bytes = info.total_bytes;
    sd->cap.free_bytes = info.free_bytes;
    sd->cap.allocated_bytes = info.total_bytes - info.free_bytes;
    sd->cap.usable_bytes = vdog_sd_usable_pool_bytes(info.total_bytes);
    /* bytes_per_cluster deliberately UNTOUCHED: geometry is established
     * from the boot record at qualification, and a free-space change is not
     * a format change. */
    sd->cap.valid = 1u;
    return VDOG_OK;
}

int vdog_sd_stats(const vdog_sd_t *sd, vdog_sd_stats_t *out)
{
    if (sd == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out = sd->stats;
    return VDOG_OK;
}

int vdog_sd_allow_led_effect(vdog_sd_t *sd, vdog_sd_led_effect_t effect)
{
    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    return vdog_sd_led_allow_effect(&sd->led, effect);
}

int vdog_sd_led_effect_begin(vdog_sd_t *sd, vdog_sd_led_effect_t effect,
                             vdog_sd_led_token_t *out_token)
{
    if (sd == NULL || out_token == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    return vdog_sd_led_begin_effect(&sd->led, effect, out_token);
}

int vdog_sd_led_effect_end(vdog_sd_t *sd, vdog_sd_led_token_t token)
{
    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    return vdog_sd_led_end_effect(&sd->led, token);
}

/* ==== Stage 1.6 additive enumeration/probe (this plan §3) ================
 * Same discipline as every path-taking entry above: hygiene + prefix gate
 * FIRST (zero driver calls from ANY state), then the QUALIFIED gate
 * (measured), then exactly one OPTIONAL driver entry. [B3-1]: dir_open
 * and stat ALSO accept the EXACT prefix directory (the catalog lists the
 * clips tree and stats its journal there), while every MUTATING op keeps
 * the strict-under rule — no gate weakening for destructive paths.     */

#define VDOG_SD_DIR_SCAN_GUARD 4096u /* driver contract: the listing must
                                      * answer EOF within a bounded number
                                      * of yields; one is a corruption
                                      * caught, not hung on.               */
/* [R3-3] The same bound applied to a WHOLE enumeration, not one call. The
 * per-call guard alone lets a hostile card hide work: every call may spend
 * nearly GUARD yields on entries the core filters internally (overlong or
 * non-canonical names), so a directory with millions of such names costs
 * unbounded driver work while the caller counts almost nothing. A
 * legitimate caller bounds itself far below this (the catalog's clips
 * enumeration stops at VDOG_CATALOG_ACTIVE_SCAN_MAX), so only a card that
 * hides work in refused names can ever reach it.                          */
#define VDOG_SD_DIR_SCAN_TOTAL (2u * VDOG_SD_DIR_SCAN_GUARD)

/* `path` case-insensitively equals the configured prefix minus its
 * trailing '/'? ("/vdog/v1" for "/vdog/v1/", "/vdog/v1/clips" for
 * "/vdog/v1/clips/"). */
static int path_eq_prefix(const vdog_sd_t *sd, const char *path)
{
    const char *pfx;
    size_t a, b;

    if (sd == NULL || sd->cfg.record_prefix == NULL || path == NULL) {
        return 0;
    }
    /* [B3-1] EXACT prefix directory, WITH or WITHOUT trailing separators,
     * case-insensitive — canonicalise both sides by stripping trailing
     * '/' and compare the whole string (an early stop at '/' would make
     * every absolute prefix match only the empty path).                    */
    if (sd->prefix_clean == 0u) {
        return 0; /* [R1-9] a malformed configured prefix gets NO
                   * prefix-equality fast path: it falls through to the
                   * strict hygiene + descendant gate and refuses there.  */
    }
    pfx = sd->cfg.record_prefix;
    a = strlen(pfx);
    while (a > 0u && pfx[a - 1u] == '/') {
        a--;
    }
    b = strlen(path);
    while (b > 0u && path[b - 1u] == '/') {
        b--;
    }
    if (a != b) {
        return 0;
    }
    while (a > 0u) {
        char ca = pfx[a - 1u];
        char cb = path[a - 1u];
        if (ca >= 'A' && ca <= 'Z') {
            ca = (char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return 0;
        }
        a--;
    }
    return 1;
}

/* Case-folded strict-ancestor test: `desc` begins with `anc` + '/'? */
static int path_strict_under_ici(const char *anc, const char *desc)
{
    size_t n = 0u;

    for (; anc[n] != '\0'; ++n) {
        char a = anc[n];
        char b = desc[n];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = (char)(b - 'A' + 'a');
        }
        if (a != b) {
            return 0;
        }
    }
    return desc[n] == '/';
}

/* [H6] Does `path` collide with a live-open directory — IS it, lives
 * UNDER it, or CONTAINS it? Any yes is silent enumeration corruption on
 * a volume with no lock enforcement, so rename/remove refuse with zero
 * driver calls (the same no-open-during-mutation rule that keeps the
 * writer's renames honest). */
static int any_dir_overlaps(const vdog_sd_t *sd, const char *path)
{
    unsigned i;

    for (i = 0u; i < VDOG_SD_MAX_DIRS; ++i) {
        if (!sd->dirs[i].used || sd->dirs[i].path[0] == '\0') {
            continue;
        }
        if (sd_str_ieq(sd->dirs[i].path, path) ||
            path_strict_under_ici(sd->dirs[i].path, path) ||
            path_strict_under_ici(path, sd->dirs[i].path)) {
            return 1;
        }
    }
    return 0;
}

static int validate_dir(vdog_sd_t *sd, const vdog_sd_dir_t *d)
{
    if (sd == NULL || d == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (d->magic != VDOG_SD_DIR_MAGIC || d->slot >= VDOG_SD_MAX_DIRS ||
        d->_reserved != 0u) {
        sd->stats.handle_rejects += 1u;
        return VDOG_ERR_SD_HANDLE; /* forged or corrupted value             */
    }
    if (!sd->dirs[d->slot].used || sd->dirs[d->slot].gen != d->gen ||
        sd->dirs[d->slot].session != d->session) {
        sd->stats.handle_rejects += 1u; /* closed, recycled, or from an
                                         * earlier session                 */
        return VDOG_ERR_SD_HANDLE;
    }
    return VDOG_OK;
}

int vdog_sd_dir_open(vdog_sd_t *sd, const char *path, vdog_sd_dir_t *out)
{
    vdog_sd_dir_id_t did = 0u;
    char canon[VDOG_SD_PATH_MAX + 1u];
    size_t cl;
    unsigned i;
    int rc;

    if (sd == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out)); /* never a live value on refusal         */
    /* The EXACT prefix (any trailing-slash spelling) is the configured
     * root itself: hygiene-tested against the config, not the element
     * scan (a trailing '/' would otherwise read as an empty element).
     * Everything else must be a CLEAN strict descendant. [B3-1]           */
    if (path_eq_prefix(sd, path)) {
        /* FatFs treats the trailing separators as equivalent; canonicalise
         * to the separator-free spelling BEFORE the driver call AND the
         * ledger copy, so one root never exists under two spellings.      */
        cl = strlen(path);
        if (cl > VDOG_SD_PATH_MAX) {
            return VDOG_ERR_INVALID_ARG;
        }
        while (cl > 0u && path[cl - 1u] == '/') {
            cl--;
        }
        memcpy(canon, path, cl);
        canon[cl] = '\0';
        path = canon;
    } else if (!(path_is_clean(sd, path) && path_under_prefix(sd, path))) {
        return VDOG_ERR_INVALID_ARG; /* zero driver calls, ANY state       */
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        sd->stats.refused_prequal += 1u;
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    if (sd->cfg.drv->dir_open == NULL || sd->cfg.drv->dir_read == NULL ||
        sd->cfg.drv->dir_close == NULL) {
        /* [R1-12] Enumeration is PAIRED: opening a handle the driver can
         * never close would strand a slot (and its ledger path, which
         * blocks rename/remove) for the rest of the session. Zero driver
         * calls, and the table stays untouched.                          */
        return VDOG_ERR_SD_NO_ENTRY; /* no faked enumeration primitive     */
    }
    for (i = 0u; i < VDOG_SD_MAX_DIRS; ++i) {
        if (!sd->dirs[i].used) {
            break;
        }
    }
    if (i == VDOG_SD_MAX_DIRS) {
        return VDOG_ERR_SD_HANDLE; /* table full: bounded, no leak          */
    }
    rc = sd->cfg.drv->dir_open(sd->cfg.drv->ctx, path, &did);
    if (rc != VDOG_SD_DRV_OK) {
        sd->last_error = (uint8_t)rc;
        if (driver_failure_is_fatal(rc)) {
            return fail_session(sd, rc);
        }
        return bounded_drv_err(sd, rc); /* NOT_FOUND family stays bounded;
                                         * a regular file the volume reports
                                         * as no-path answers NOT_FOUND too
                                         * [H1] — never INVALID_ARG post-gate */
    }
    sd->dirs[i].used = 1u;
    sd->dirs[i].gen += 1u;
    sd->dirs[i].session = sd->session;
    sd->dirs[i].did = did;
    sd->dirs[i].raw = 0u; /* [R3-3] this enumeration has done no work yet  */
    memcpy(sd->dirs[i].path, path, strlen(path) + 1u); /* proven <= MAX   */
    out->magic = VDOG_SD_DIR_MAGIC;
    out->gen = sd->dirs[i].gen;
    out->session = sd->session;
    out->slot = (uint16_t)i;
    out->_reserved = 0u;
    return VDOG_OK;
}

/* [R11-3] Shared body of the two enumeration entry points. `max_raw_reads`
 * bounds how many RAW driver entries THIS call may examine (filtered ones
 * included); 0 = no caller cap. `out_capped`, when non-NULL, distinguishes
 * the two answers that both leave *out_found == 0: 1 = the caller's bound
 * was reached and the enumeration is PAUSED at the driver position, 0 = the
 * directory really is exhausted (the repeatable EOF). A bound can therefore
 * never be mistaken for the end of a directory [R3-3].                    */
static int dir_read_run(vdog_sd_t *sd, const vdog_sd_dir_t *d,
                        vdog_sd_dirent_t *out_entry, uint8_t *out_found,
                        uint32_t max_raw_reads, uint8_t *out_capped)
{
    vdog_sd_dirent_t e;
    uint8_t found = 0u;
    uint32_t used = 0u; /* raw driver entries examined by THIS call [R11-3] */
    unsigned guard;
    size_t n;
    int rc;

    if (out_entry == NULL || out_found == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = validate_dir(sd, d);
    if (rc != VDOG_OK) {
        return rc; /* forged/stale: driver never touched                    */
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        sd->stats.refused_prequal += 1u;
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    if (sd->cfg.drv->dir_read == NULL) {
        return VDOG_ERR_SD_NO_ENTRY;
    }
    /* [R12-6] The flag belongs to an ANSWER, not to a refusal. Everything
     * above refused without enumerating (and the wrapper refuses a bound of
     * zero before this runs), so the caller's own value is still in place
     * for every one of them. From here the call really does enumerate, and
     * it clears the flag first and then reports: cleared = an EOF or a real
     * entry, set = PAUSED at the caller's bound.                        */
    if (out_capped != NULL) {
        *out_capped = 0u;
    }
    /* [R4-3][R5-1] A handle that has spent its total is DEAD until it is
     * closed, and the bound is checked before EVERY driver invocation -
     * inside the loop, not just at entry: if the entry that takes a handle
     * to VDOG_SD_DIR_SCAN_TOTAL is one the core filters away, THIS same
     * public call fails with VDOG_ERR_DRIVER instead of touching the driver
     * once more or — the shape that matters — handing back a false EOF from
     * a scan it never completed. `raw` only ever rises, so the latch cannot
     * be lost; dir_open arms a fresh handle, dir_close retires the slot.  */
    *out_found = 0u;
    for (guard = 0u; guard < VDOG_SD_DIR_SCAN_GUARD; ++guard) {
        if (max_raw_reads != 0u && used >= max_raw_reads) {
            /* [R11-3] The caller's prepaid allowance is spent: STOP before
             * touching the driver and say PAUSED. The handle keeps its
             * driver position, so the next call continues the same scan and
             * pays again — raw work can never outrun what was prepaid.   */
            if (out_capped != NULL) {
                *out_capped = 1u;
            }
            return VDOG_OK;
        }
        if (sd->dirs[d->slot].raw >= VDOG_SD_DIR_SCAN_TOTAL) {
            return VDOG_ERR_DRIVER; /* latched: the driver is not called    */
        }
        ++used; /* this driver call is charged to THIS call's bound        */
        memset(&e, 0, sizeof(e));
        rc = sd->cfg.drv->dir_read(sd->cfg.drv->ctx, sd->dirs[d->slot].did,
                                   &e, &found);
        if (rc != VDOG_SD_DRV_OK) {
            sd->last_error = (uint8_t)rc;
            if (driver_failure_is_fatal(rc)) {
                return fail_session(sd, rc);
            }
            return bounded_drv_err(sd, rc);
        }
        if (found == 0u) {
            return VDOG_OK; /* repeatable EOF                                 */
        }
        /* [R3-3] The raw entry was EXAMINED, whether or not the filters below
         * let the caller see it: this is the counter a bounded scan budgets
         * against, so hostile names cannot hide work. And one handle may not
         * spend unbounded work on them: the per-call guard above bounds a
         * single call, this bounds the whole enumeration. Either way the
         * answer is the same bounded driver error — never a hang, and never
         * the false EOF a spinning scan would hand out.                    */
        sd->stats.dir_entries += 1u;
        if (++sd->dirs[d->slot].raw > VDOG_SD_DIR_SCAN_TOTAL) {
            return VDOG_ERR_DRIVER; /* belt: the in-loop check above makes
                                     * this unreachable, but a bound is
                                     * worth two sentinels [R5-1]            */
        }
        /* Core re-validation [M4][Q6]: bound the name BEFORE measuring it
         * (a driver that forgot the NUL cannot overrun), drop "." / "..",
         * then the SAME canonical-element rule the path hygiene gate uses
         * — a foreign card's hostile names degrade to skip-and-count.    */
        if (e.overlong != 0u) {
            /* [R1-14] The adapter/volume could not represent this entry's
             * name in name[] (LFN reaches 255). The bytes are NOT
             * authoritative, so they are never matched, returned or
             * truncated into a WRONG name — but the entry still counts:
             * the card is hostile, and the count is the evidence.        */
            sd->stats.dir_bad_names += 1u;
            continue;
        }
        n = 0u;
        while (n < VDOG_SD_NAME_MAX && e.name[n] != '\0') {
            n++;
        }
        if (n >= VDOG_SD_NAME_MAX) {
            sd->stats.dir_bad_names += 1u; /* overlong, NEVER truncated    */
            continue;
        }
        if (n == 0u || (n == 1u && e.name[0] == '.') ||
            (n == 2u && e.name[0] == '.' && e.name[1] == '.')) {
            continue; /* "." / ".." (driver contract forbids; belt)        */
        }
        if (!name_elem_is_canonical(e.name, 0u, n)) {
            sd->stats.dir_bad_names += 1u;
            continue;
        }
        *out_entry = e;
        *out_found = 1u;
        return VDOG_OK;
    }
    return VDOG_ERR_DRIVER; /* never yields EOF: contract corruption        */
}

int vdog_sd_dir_read(vdog_sd_t *sd, const vdog_sd_dir_t *d,
                     vdog_sd_dirent_t *out_entry, uint8_t *out_found)
{
    /* Unchanged behaviour: no caller cap, core guard only, EOF answer.    */
    return dir_read_run(sd, d, out_entry, out_found, 0u, NULL);
}

int vdog_sd_dir_read_bounded(vdog_sd_t *sd, const vdog_sd_dir_t *d,
                             vdog_sd_dirent_t *out_entry, uint8_t *out_found,
                             uint32_t max_raw_reads, uint8_t *out_capped)
{
    if (max_raw_reads == 0u) {
        return VDOG_ERR_INVALID_ARG; /* a bound of zero asks for no progress */
    }
    return dir_read_run(sd, d, out_entry, out_found, max_raw_reads,
                        out_capped);
}

int vdog_sd_dir_close(vdog_sd_t *sd, const vdog_sd_dir_t *d)
{
    vdog_sd_dir_id_t did;
    int rc = validate_dir(sd, d);
    int drc;

    if (rc != VDOG_OK) {
        return rc; /* double close lands here: slot already free            */
    }
    if (sd->cfg.drv->dir_close == NULL) {
        return VDOG_ERR_SD_NO_ENTRY;
    }
    did = sd->dirs[d->slot].did;
    /* [R3-F4] The driver ANSWERS FIRST, and the ledger only follows a YES.
     * Freeing the slot BEFORE asking made every refused close permanent: the
     * handle stayed live in the driver, this module's own count said zero, so
     * no door could ever put the listing down again - and the live-ancestor
     * rule then refused every remove under that directory for the rest of the
     * mount. Keeping the slot AND its generation on refusal is what makes
     * "close it again" an instruction with an effect; the pool being bounded
     * is honest, because the handle really is still open.                   */
    drc = sd->cfg.drv->dir_close(sd->cfg.drv->ctx, did);
    if (drc != VDOG_SD_DRV_OK) {
        sd->last_error = (uint8_t)drc;
        if (driver_failure_is_fatal(drc)) {
            return fail_session(sd, drc);
        }
        return bounded_drv_err(sd, drc);
    }
    sd->dirs[d->slot].used = 0u;
    sd->dirs[d->slot].gen += 1u;
    sd->dirs[d->slot].path[0] = '\0';
    return VDOG_OK;
}

/* [R5-#4] ONE question every holder of a directory handle must ask before it
 * decides what a refused close MEANS, so that the core, the IDF adapter, the
 * salvage pass and the pruner all answer it the same way:
 *
 *   VDOG_OK                 the listing is down: clear the claim;
 *   retryable (this says 1) the card kept the listing OPEN, so the ledger
 *                           slot, its generation and the CALLER'S claim all
 *                           stay: "put this down" is an instruction with an
 *                           effect only while the same handle can be handed
 *                           back and asked again [R3-F4][R4-F3];
 *   anything else (0)       the close is NOT retryable. Either the handle was
 *                           never ours to close (validate_dir refused a
 *                           forged, already-freed or earlier-session handle
 *                           before any driver call) or the session that owned
 *                           it has been torn down - every fatal driver verdict
 *                           runs teardown_resources(), which invalidates every
 *                           ledger slot. A claim kept past that point names a
 *                           handle no call can ever close, and after a remount
 *                           it is a stale name for a slot that may belong to
 *                           somebody else, so the holder must FORGET it and let
 *                           the next mount enumerate fresh.
 *
 * The test is the session's STATE, not the number: a bounded refusal leaves
 * the card QUALIFIED and every fatal face takes that away, which is exactly
 * when the ledger stops existing. */
int vdog_sd_close_is_retryable(const vdog_sd_t *sd, int rc)
{
    if (rc == VDOG_OK || sd == NULL) {
        return 0; /* released, or nobody to ask                              */
    }
    if (rc == VDOG_ERR_SD_HANDLE || rc == VDOG_ERR_INVALID_ARG ||
        rc == VDOG_ERR_SD_NO_ENTRY) {
        return 0; /* never ours to close, or no session to close it in       */
    }
    return (vdog_sd_state(sd) == VDOG_SD_QUALIFIED) ? 1 : 0;
}

int vdog_sd_stat(vdog_sd_t *sd, const char *path, vdog_sd_stat_t *out)
{
    vdog_sd_stat_t st;
    char canon[VDOG_SD_PATH_MAX + 1u];
    size_t cl;
    int rc;

    if (sd == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    /* prefix-exact OR clean strict descendant — the dir_open gate; the
     * prefix spelling is canonicalised like the driver would. [B3-1]      */
    if (path_eq_prefix(sd, path)) {
        cl = strlen(path);
        if (cl > VDOG_SD_PATH_MAX) {
            return VDOG_ERR_INVALID_ARG;
        }
        while (cl > 0u && path[cl - 1u] == '/') {
            cl--;
        }
        memcpy(canon, path, cl);
        canon[cl] = '\0';
        path = canon;
    } else if (!(path_is_clean(sd, path) && path_under_prefix(sd, path))) {
        return VDOG_ERR_INVALID_ARG; /* zero driver calls, ANY state       */
    }
    if (sd->state != VDOG_SD_QUALIFIED) {
        sd->stats.refused_prequal += 1u;
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    if (sd->cfg.drv->file_stat == NULL) {
        return VDOG_ERR_SD_NO_ENTRY;
    }
    memset(&st, 0, sizeof(st));
    rc = sd->cfg.drv->file_stat(sd->cfg.drv->ctx, path, &st);
    if (rc != VDOG_SD_DRV_OK) {
        sd->last_error = (uint8_t)rc;
        if (driver_failure_is_fatal(rc)) {
            return fail_session(sd, rc);
        }
        return bounded_drv_err(sd, rc);
    }
    if (st.exists == 0u) {
        return VDOG_OK; /* a MISS is a successful probe, not an error      */
    }
    out->exists = 1u;
    out->is_dir = (st.is_dir != 0u) ? 1u : 0u;
    out->size = st.size;
    return VDOG_OK;
}

uint8_t vdog_sd_dir_open_count(const vdog_sd_t *sd)
{
    uint8_t n = 0u;
    unsigned i;

    if (sd == NULL) {
        return 0u;
    }
    for (i = 0u; i < VDOG_SD_MAX_DIRS; ++i) {
        if (sd->dirs[i].used) {
            n += 1u;
        }
    }
    return n;
}
