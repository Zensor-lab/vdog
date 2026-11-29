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
 * reported honestly as zero, never fabricated into a plausible number. */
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

/* Map a driver return onto (core error, resulting state). OUT_OF_SPACE is
 * deliberately NOT a storage fault: it is bounded media feedback and the
 * caller may delete material and continue (Stage 1.5+ owns that policy). */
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
        case VDOG_SD_DRV_DENIED:
            *state_out = VDOG_SD_READ_ONLY;
            return VDOG_ERR_SD_READ_ONLY;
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

    for (i = 0u; i < VDOG_SD_MAX_HANDLES; ++i) {
        if (sd->slots[i].used) {
            const vdog_sd_file_id_t fid = sd->slots[i].fid;
            sd->slots[i].used = 0u;
            sd->slots[i].gen += 1u;
            sd->slots[i].offset = 0u;
            sd->slots[i].writable = 0u;
            if (sd->cfg.drv != NULL && sd->cfg.drv->file_close != NULL) {
                (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, fid);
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
    if (vdog_sd_led_owner(&sd->led) == VDOG_SD_LED_SD) {
        (void)vdog_sd_led_release(&sd->led, VDOG_SD_LED_SD, sd->led_token);
    }
    sd->led_token = 0u;
    sd->cap.valid = 0u;
    sd->cap.total_bytes = 0u;
    sd->cap.free_bytes = 0u;
    sd->cap.allocated_bytes = 0u;
    sd->cap.usable_bytes = 0u;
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
 * OEM-name bytes are never consulted for FAT-type inference (plan v2 F1). */
static int classify_bpb(const uint8_t *sec, vdog_sd_fs_detail_t *detail)
{
    uint32_t byts_per_sec, sec_per_clus, rsvd, num_fats, root_ent;
    uint32_t fatsz16, fatsz32, tot16, tot32, tot_sec, fat_sz;
    uint32_t root_dir_secs;
    uint64_t used, clusters;

    *detail = VDOG_SD_FS_NONE;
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
    tot32 = sd_le32(sec + 28u);
    fatsz32 = sd_le16(sec + 32u);

    if (byts_per_sec != 512u) {
        return VDOG_ERR_SD_CORRUPT;
    }
    if (sec_per_clus == 0u || (sec_per_clus & (sec_per_clus - 1u)) != 0u ||
        sec_per_clus > 128u) {
        return VDOG_ERR_SD_CORRUPT;
    }
    if (rsvd < 1u || num_fats < 1u) {
        return VDOG_ERR_SD_CORRUPT;
    }

    if (root_ent == 0u && fatsz16 == 0u && fatsz32 != 0u) {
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
    if (tot_sec == 0u) {
        return VDOG_ERR_SD_CORRUPT;
    }
    used = (uint64_t)rsvd + ((uint64_t)num_fats * (uint64_t)fat_sz) +
           (uint64_t)root_dir_secs;
    if (used > tot_sec) {
        return VDOG_ERR_SD_CORRUPT;
    }
    clusters = (((uint64_t)tot_sec - used) / (uint64_t)sec_per_clus);
    if (clusters < 4085u) {
        *detail = VDOG_SD_FS_FAT12;
        return VDOG_ERR_SD_UNSUPPORTED;
    }
    if (clusters <= 65524u) {
        *detail = VDOG_SD_FS_FAT16;
        return VDOG_ERR_SD_UNSUPPORTED;
    }
    *detail = VDOG_SD_FS_FAT32;
    return VDOG_OK;
}

/* Inspect LBA 0: superfloppy BPB, or MBR + partition VBR (plan v2 F1).
 * Only raw read_blocks is used — zero writes, opens or mounts. */
/* One raw classification read, timed with the INJECTED clock so a read
 * that stalls on a marginal card shows up in the mount stats (stalls are
 * counted, never fabricated; a regressing clock reports zero elapsed). */
static int classify_read(vdog_sd_t *sd, uint64_t lba, uint8_t *sector)
{
    uint64_t t0 = 0u;
    uint64_t t1 = 0u;
    int timed = (clock_now(sd, &t0) == VDOG_OK);
    int rc;

    rc = sd->cfg.drv->read_blocks(sd->cfg.drv->ctx, lba, 1u, sector);
    if (timed && (clock_now(sd, &t1) == VDOG_OK)) {
        record_op(sd, SD_OP_MOUNT, t0, t1);
    }
    if (rc != VDOG_SD_DRV_OK) {
        sd->last_error = (uint8_t)rc; /* the driver's own verdict survives  */
    }
    return rc;
}

static int classify_card(vdog_sd_t *sd, uint64_t total_sectors,
                         vdog_sd_fs_detail_t *detail)
{
    uint8_t sector[512];
    const uint8_t *table;
    unsigned i;
    int any_entry = 0;

    *detail = VDOG_SD_FS_NONE;
    memset(sector, 0, sizeof(sector));
    if (sd->cfg.drv->read_blocks == NULL) {
        return VDOG_ERR_DRIVER;
    }
    if (total_sectors == 0ull) {
        /* A card that reports itself present with zero capacity is a
         * capacity lie: refuse BEFORE reading (plan v2 F4). */
        return VDOG_ERR_SD_CAPACITY;
    }
    if (classify_read(sd, 0u, sector) != VDOG_SD_DRV_OK) {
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
            memset(vbr, 0, sizeof(vbr));
            if (lba == 0u) {
                return VDOG_ERR_SD_CORRUPT; /* self-referential MBR */
            }
            if ((uint64_t)lba >= total_sectors) {
                /* MBR points past the card: a crafted/rotten table must
                 * never send a read command to an absurd LBA. */
                return VDOG_ERR_SD_CORRUPT;
            }
            if (classify_read(sd, (uint64_t)lba, vbr) != VDOG_SD_DRV_OK) {
                return VDOG_ERR_SD_IO;
            }
            return classify_bpb(vbr, detail);
        }
        /* Unknown partition type: never mounted, never written. */
        return VDOG_ERR_SD_CORRUPT;
    }

    if (any_entry) {
        return VDOG_ERR_SD_CORRUPT; /* entries existed but none usable */
    }
    /* Superfloppy: BPB (or exFAT VBR) directly at LBA 0. */
    return classify_bpb(sector, detail);
}

/* ---- path hygiene (plan v2 F4) ------------------------------------------ */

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
    /* Element scan: reject empty, "." and ".." elements (traversal). */
    elem_start = 1u;
    for (i = 1u; i <= len; ++i) {
        if (i == len || path[i] == '/') {
            const size_t elen = i - elem_start;
            if (elen == 0u) {
                return 0;                       /* empty element / //    */
            }
            if (elen == 1u && path[elem_start] == '.') {
                return 0;                       /* "." element           */
            }
            if (elen == 2u && path[elem_start] == '.' &&
                path[elem_start + 1u] == '.') {
                return 0;                       /* ".." traversal        */
            }
            elem_start = i + 1u;
        }
    }
    /* The qualification scratch file is never a recording target. */
    if (sd_str_ieq(path, sd->cfg.qualify_path)) {
        return 0;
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
    if (!sd->slots[h->slot].used || sd->slots[h->slot].gen != h->gen) {
        sd->stats.handle_rejects += 1u;
        return VDOG_ERR_SD_HANDLE; /* closed or recycled slot               */
    }
    if (need_write && !sd->slots[h->slot].writable) {
        return VDOG_ERR_SD_HANDLE; /* read-only handle asked to write       */
    }
    return VDOG_OK;
}

/* Classify an op failure as fatal-to-session vs bounded/returnable. */
static int driver_failure_is_fatal(int drv_rc)
{
    switch (drv_rc) {
        case VDOG_SD_DRV_NO_CARD:
        case VDOG_SD_DRV_UNSUPPORTED_FS:
        case VDOG_SD_DRV_CORRUPT_FS:
        case VDOG_SD_DRV_READ_ONLY:
        case VDOG_SD_DRV_DENIED:
        case VDOG_SD_DRV_IO:
        case VDOG_SD_DRV_TIMEOUT:
            return 1;
        default: /* OUT_OF_SPACE, NO_MEM: bounded, retryable          */
            return 0;
    }
}

/* Decide what a failed QUALIFICATION write step MEANS. This board has no
 * write-protect pin and the pinned SD-over-SPI stack never reports a
 * write-protect state to the filesystem layer, so the qualification
 * write itself is the only honest WP test: if the medium still answers
 * reads, it is refusing WRITES (READ_ONLY, the plan's acceptance row);
 * if it cannot even serve a read, it is a transport fault. */
static int qualification_write_fault(vdog_sd_t *sd, int rc, uint8_t *probe)
{
    if ((rc == VDOG_SD_DRV_IO) && (sd->cfg.drv->read_blocks != NULL) &&
        (sd->cfg.drv->read_blocks(sd->cfg.drv->ctx, 0u, 1u, probe) ==
         VDOG_SD_DRV_OK)) {
        return fail_session(sd, VDOG_SD_DRV_READ_ONLY);
    }
    return fail_session(sd, rc);
}

/* Map a BOUNDED (non-session-ending) driver failure to its public error.
 * Media-full counts the bounded out_of_space stat; "not found" is an
 * ordinary answer (the session stays QUALIFIED); anything else stays a
 * plain driver error. */
static int bounded_drv_err(vdog_sd_t *sd, int rc)
{
    if (rc == VDOG_SD_DRV_OUT_OF_SPACE) {
        sd->stats.out_of_space += 1u;
        return VDOG_ERR_SD_OUT_OF_SPACE;
    }
    if (rc == VDOG_SD_DRV_NOT_FOUND) {
        return VDOG_ERR_SD_NOT_FOUND;
    }
    return VDOG_ERR_DRIVER;
}

/* ---- lifecycle (plan v2 F2 ordering) ------------------------------------ */

int vdog_sd_init(vdog_sd_t *sd, const vdog_sd_config_t *cfg)
{
    const char *reason = NULL;
    const vdog_sd_driver_t *d;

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
    if (sd->cfg.qualify_path == NULL) {
        sd->cfg.qualify_path = VDOG_SD_QUALIFY_PATH;
    }
    if (sd->cfg.record_prefix == NULL) {
        sd->cfg.record_prefix = VDOG_SD_RECORD_PREFIX;
    }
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
    int crc;
    uint64_t t0 = 0u;
    uint64_t t1 = 0u;
    uint64_t size = 0u;
    uint64_t off;
    uint32_t got;
    unsigned i;
    int rc;
    uint8_t health[512];


    if (sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (sd->state != VDOG_SD_READY) {
        return VDOG_ERR_SD_STATE; /* error states require unmount first    */
    }
    sd->fs_detail = VDOG_SD_FS_NONE;
    sd->last_error = 0u;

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
    if (clock_now(sd, &t1) != VDOG_OK) {
        return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
    }
    record_op(sd, SD_OP_MOUNT, t0, t1);
    if (rc == VDOG_SD_DRV_NO_CARD) {
        sd->stats.no_card_events += 1u;
    }
    if (rc != VDOG_SD_DRV_OK) {
        return fail_session(sd, rc);
    }
    sd->probed = 1u;
    if (!card.present) {
        sd->stats.no_card_events += 1u;
        return fail_session(sd, VDOG_SD_DRV_NO_CARD);
    }

    /* 2. MBR/BPB classification from RAW reads — zero writes/opens/mounts
     *    on refusal (the host suite counts every call). */
    crc = classify_card(sd, card.total_sectors, &detail);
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
    rc = sd->cfg.drv->fs_mount(sd->cfg.drv->ctx, &info);
    if (clock_now(sd, &t1) != VDOG_OK) {
        return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
    }
    record_op(sd, SD_OP_MOUNT, t0, t1);
    if (rc != VDOG_SD_DRV_OK) {
        return fail_session(sd, rc);
    }
    sd->mounted = 1u;
    if (info.fs_hint == VDOG_SD_FS_FAT16 || info.fs_hint == VDOG_SD_FS_FAT12 ||
        info.fs_hint == VDOG_SD_FS_EXFAT) {
        sd->fs_detail = info.fs_hint;
        return fail_state(sd, VDOG_ERR_SD_UNSUPPORTED,
                          VDOG_SD_UNSUPPORTED_FS);
    }
    if (info.fs_hint == VDOG_SD_FS_NONE) {
        return fail_state(sd, VDOG_ERR_SD_CORRUPT, VDOG_SD_CORRUPT_FS);
    }

    /* 4. Capacity sanity — never unsigned-underflows allocated_bytes. */
    if (info.total_bytes == 0u || info.free_bytes > info.total_bytes) {
        return fail_state(sd, VDOG_ERR_SD_CAPACITY, VDOG_SD_CAP_FAIL);
    }
    sd->cap.total_bytes = info.total_bytes;
    sd->cap.free_bytes = info.free_bytes;
    sd->cap.allocated_bytes = info.total_bytes - info.free_bytes;
    sd->cap.usable_bytes = vdog_sd_usable_pool_bytes(info.total_bytes);
    sd->cap.valid = 1u;

    /* 5. Bounded read-write qualification on the scratch file. */
    if (clock_now(sd, &t0) != VDOG_OK) {
        return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
    }
    rc = sd->cfg.drv->file_open(sd->cfg.drv->ctx, sd->cfg.qualify_path,
                                VDOG_SD_OF_READ | VDOG_SD_OF_WRITE |
                                VDOG_SD_OF_CREATE, &qfid);
    if (clock_now(sd, &t1) != VDOG_OK) {
        return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
    }
    record_op(sd, SD_OP_MOUNT, t0, t1);
    if (rc == VDOG_SD_DRV_READ_ONLY || rc == VDOG_SD_DRV_DENIED) {
        return fail_session(sd, VDOG_SD_DRV_READ_ONLY);
    }
    if (rc != VDOG_SD_DRV_OK) {
        return fail_session(sd, rc);
    }

    /* Write the qualification pattern in bounded chunks. */
    for (off = 0u; off < VDOG_SD_QUALIFY_BYTES; off += sd->cfg.chunk_max) {
        uint8_t pattern[VDOG_SD_CHUNK_MAX];
        const uint32_t n = (uint32_t)(((uint64_t)sd->cfg.chunk_max >
                                       (VDOG_SD_QUALIFY_BYTES - off))
                                      ? (VDOG_SD_QUALIFY_BYTES - off)
                                      : sd->cfg.chunk_max);
        for (i = 0u; i < n; ++i) {
            pattern[i] = (uint8_t)(((off + i) * 31u) + 7u);
        }
        if (clock_now(sd, &t0) != VDOG_OK) {
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
        }
        rc = sd->cfg.drv->file_write(sd->cfg.drv->ctx, qfid, off, pattern, n);
        if (clock_now(sd, &t1) != VDOG_OK) {
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return fail_state(sd, VDOG_ERR_DRIVER, VDOG_SD_IO_FAULT);
        }
        record_op(sd, SD_OP_WRITE, t0, t1);
        if (rc == VDOG_SD_DRV_READ_ONLY || rc == VDOG_SD_DRV_DENIED) {
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return fail_session(sd, VDOG_SD_DRV_READ_ONLY);
        }
        if (rc != VDOG_SD_DRV_OK) {
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return qualification_write_fault(sd, rc, health);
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
    record_op(sd, SD_OP_SYNC, t0, t1);
    if (rc != VDOG_SD_DRV_OK) {
        (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
        /* FatFs defers, so a write-protected card can surface only here */
        return qualification_write_fault(sd, rc, health);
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
        record_op(sd, SD_OP_READ, t0, t1);
        if (rc != VDOG_SD_DRV_OK || got != n) {
            (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
            return fail_session(sd, (rc != VDOG_SD_DRV_OK) ? rc
                                                           : VDOG_SD_DRV_IO);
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
    record_op(sd, SD_OP_TRUNCATE, t0, t1);
    if (rc != VDOG_SD_DRV_OK) {
        (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
        return fail_session(sd, rc);
    }
    (void)sd->cfg.drv->file_close(sd->cfg.drv->ctx, qfid);
    if (sd->cfg.drv->file_remove(sd->cfg.drv->ctx, sd->cfg.qualify_path) !=
        VDOG_SD_DRV_OK) {
        /* "scratch removed cleanly" is part of qualification. */
        return fail_state(sd, VDOG_ERR_SD_IO, VDOG_SD_IO_FAULT);
    }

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
    sd->slots[i].offset = 0u;
    sd->slots[i].writable = (write_access != 0u) ? 1u : 0u;
    out_handle->magic = VDOG_SD_HANDLE_MAGIC;
    out_handle->gen = sd->slots[i].gen;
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
    if (len != 0u &&
        (off > VDOG_SD_FAT32_MAX_BYTES ||
         (off + (uint64_t)len - 1u) > VDOG_SD_FAT32_MAX_BYTES)) {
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
        if (clock_now(sd, &t0) != VDOG_OK) {
            sd->slots[h->slot].offset = off;
            return VDOG_ERR_DRIVER;
        }
        rc = sd->cfg.drv->file_write(sd->cfg.drv->ctx,
                                     sd->slots[h->slot].fid, off,
                                     src + done, n);
        if (clock_now(sd, &t1) != VDOG_OK) {
            sd->slots[h->slot].offset = off;
            return VDOG_ERR_DRIVER;
        }
        record_op(sd, SD_OP_WRITE, t0, t1);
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
        done += n;
        off += n;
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
        if (clock_now(sd, &t0) != VDOG_OK) {
            sd->slots[h->slot].offset = off;
            return VDOG_ERR_DRIVER;
        }
        rc = sd->cfg.drv->file_read(sd->cfg.drv->ctx, sd->slots[h->slot].fid,
                                    off, dst + done, n, &got);
        if (clock_now(sd, &t1) != VDOG_OK) {
            sd->slots[h->slot].offset = off;
            return VDOG_ERR_DRIVER;
        }
        record_op(sd, SD_OP_READ, t0, t1);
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
    if (clock_now(sd, &t1) != VDOG_OK) {
        return VDOG_ERR_DRIVER;
    }
    record_op(sd, SD_OP_SYNC, t0, t1);
    if (rc != VDOG_SD_DRV_OK) {
        if (driver_failure_is_fatal(rc)) {
            return fail_session(sd, rc);
        }
        return bounded_drv_err(sd, rc);
    }
    return VDOG_OK;
}

int vdog_sd_truncate(vdog_sd_t *sd, const vdog_sd_handle_t *h, uint64_t size)
{
    uint64_t t0 = 0u;
    uint64_t t1 = 0u;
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
    if (clock_now(sd, &t1) != VDOG_OK) {
        return VDOG_ERR_DRIVER;
    }
    record_op(sd, SD_OP_TRUNCATE, t0, t1);
    if (rc != VDOG_SD_DRV_OK) {
        if (driver_failure_is_fatal(rc)) {
            return fail_session(sd, rc);
        }
        return bounded_drv_err(sd, rc);
    }
    if (sd->slots[h->slot].offset > size) {
        sd->slots[h->slot].offset = size; /* clamp stream past new EOF      */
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
    if (drc != VDOG_SD_DRV_OK) {
        if (driver_failure_is_fatal(drc)) {
            return fail_session(sd, drc);
        }
        return bounded_drv_err(sd, drc);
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
