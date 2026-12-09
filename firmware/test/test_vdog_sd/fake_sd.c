/*
 * Shared scripted card model (package 1.4, plan A4). See fake_sd.h.
 *
 * Two rules make the "never formats / never writes raw sectors" claims
 * mechanical instead of rhetorical:
 *   1. there is NO raw write path anywhere in this model — the only way
 *      bytes reach a file is the file model, and the only way bytes reach
 *      a sector is a test scenario builder constructing the image up front;
 *   2. every entry point counts itself, so a refusal path can be asserted
 *      to have made ZERO mount calls, ZERO opens and ZERO writes.
 */
#include "fake_sd.h"

#include <string.h>

static vdog_sd_t *s_qcore; /* handle whose pad token the hook drops (R4-3) */

fsd_t FAKE_SD;
uint64_t FAKE_NOW;
uint64_t FAKE_STEP_US = 1000u;

#define FSD_DEFAULT_SECTORS 62500000ull /* 32 GB decimal card              */


static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* BPB_HiddSec baked into builder-produced boot sectors (review 1.4 R1-1:
 * the fixture used to encode the SAME wrong offsets as the defective
 * parser, so a correct parser failed against it). Honest values: 0 or
 * the partition start; reset() clears it. */
static uint32_t s_bpb_hidd;

/* ---- shared file model (used by the vtable fake AND the SDK emulation) -- */

int fsd_media_gone(void)
{
    if (!FAKE_SD.present) {
        return 1;
    }
    if (FAKE_SD.remove_mid_file_ops > 0 &&
        FAKE_SD.file_op_total >= (unsigned)FAKE_SD.remove_mid_file_ops) {
        return 1;
    }
    return 0;
}

int fsd_file_lookup(const char *name)
{
    unsigned i;
    if (name == NULL) {
        return -1;
    }
    for (i = 0u; i < FAKE_SD_MAX_FILES; ++i) {
        if (FAKE_SD.files[i].exists && !FAKE_SD.files[i].is_dir &&
            strcmp(FAKE_SD.files[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int fsd_dir_lookup(const char *name)
{
    unsigned i;
    if (name == NULL) {
        return -1;
    }
    for (i = 0u; i < FAKE_SD_MAX_FILES; ++i) {
        if (FAKE_SD.files[i].exists && FAKE_SD.files[i].is_dir &&
            strcmp(FAKE_SD.files[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

int fsd_file_open(const char *name, uint32_t opts)
{
    int slot = fsd_file_lookup(name);
    unsigned i;

    if (fsd_dir_lookup(name) >= 0) {
        /* a directory owns that name: FatFs answers DENIED, never a file */
        return FSFD_EXISTS;
    }
    if (slot >= 0) {
        if ((opts & VDOG_SD_OF_CREATE) != 0u) {
            /* EXCLUSIVE NEW (review 1.4 R1-4): CREATE never truncates the
             * incumbent — the driver answers EXISTS and every byte of the
             * existing file survives. (The truncated-CREATE_ALWAYS world
             * is modeled where FatFs actually has it: the SDK-stub
             * f_open's FA_CREATE_ALWAYS branch, not here.)             */
            FAKE_SD.file_exist_hits++;
            return FSFD_EXISTS;
        }
        FAKE_SD.open_count++;
        FAKE_SD.files[slot].open_cnt++;
        return slot;
    }
    if ((opts & VDOG_SD_OF_CREATE) == 0u) {
        return -1;                            /* open-existing of a gap     */
    }
    for (i = 0u; i < FAKE_SD_MAX_FILES; ++i) {
        if (!FAKE_SD.files[i].exists) {
            break;
        }
    }
    if (i == FAKE_SD_MAX_FILES) {
        return -1;                            /* file table full            */
    }
    memset(&FAKE_SD.files[i], 0, sizeof(FAKE_SD.files[i]));
    FAKE_SD.files[i].exists = 1u;
    FAKE_SD.files[i].was_created = 1u;
    strncpy(FAKE_SD.files[i].name, name, sizeof(FAKE_SD.files[i].name) - 1u);
    FAKE_SD.open_count++;
    FAKE_SD.files[i].open_cnt++;
    return (int)i;
}

int fsd_file_write(int slot, uint64_t off, const uint8_t *src, uint32_t len)
{
    fsd_file_t *f;
    uint64_t end = off + (uint64_t)len;

    if (slot < 0 || slot >= (int)FAKE_SD_MAX_FILES || !FAKE_SD.files[slot].exists) {
        return -1;
    }
    f = &FAKE_SD.files[slot];
    if (end > FAKE_SD_FILE_CAP) {
        return -1;                            /* scripted media is bounded  */
    }
    if (end > (uint64_t)f->size) {
        /* extend-zero padding semantics (matches the adapter contract)   */
        memset(f->data + f->size, 0, (size_t)(end - (uint64_t)f->size));
        f->size = (uint32_t)end;
    }
    if (src != NULL && len != 0u) {
        memcpy(f->data + off, src, len);
    }
    return 0;
}

int fsd_file_read(int slot, uint64_t off, uint8_t *dst, uint32_t want,
                  uint32_t *got)
{
    const fsd_file_t *f;
    uint32_t n;

    if (slot < 0 || slot >= (int)FAKE_SD_MAX_FILES || !FAKE_SD.files[slot].exists ||
        dst == NULL || got == NULL) {
        return -1;
    }
    f = &FAKE_SD.files[slot];
    if (off >= (uint64_t)f->size) {
        *got = 0u;                            /* EOF                        */
        return 0;
    }
    n = want;
    if (off + n > (uint64_t)f->size) {
        n = (uint32_t)((uint64_t)f->size - off);
    }
    memcpy(dst, f->data + off, n);
    *got = n;
    return 0;
}

int fsd_file_size(int slot, uint64_t *out)
{
    if (slot < 0 || slot >= (int)FAKE_SD_MAX_FILES || !FAKE_SD.files[slot].exists ||
        out == NULL) {
        return -1;
    }
    *out = (uint64_t)FAKE_SD.files[slot].size;
    return 0;
}

int fsd_file_truncate(int slot, uint64_t size)
{
    fsd_file_t *f;

    if (slot < 0 || slot >= (int)FAKE_SD_MAX_FILES || !FAKE_SD.files[slot].exists) {
        return -1;
    }
    f = &FAKE_SD.files[slot];
    if (size < (uint64_t)f->size) {
        memset(f->data + size, 0, (size_t)(f->size - size));
        f->size = (uint32_t)size;             /* shrink                     */
    } else if (size > (uint64_t)f->size) {
        if (size > FAKE_SD_FILE_CAP) {
            return -1;
        }
        memset(f->data + f->size, 0, (size_t)(size - (uint64_t)f->size));
        f->size = (uint32_t)size;             /* extend with zeros          */
    }
    return 0;
}

int fsd_file_remove(const char *name)
{
    int slot = fsd_file_lookup(name);
    if (slot < 0) {
        return -1;
    }
    memset(&FAKE_SD.files[slot], 0, sizeof(FAKE_SD.files[slot]));
    return 0;
}

/* ---- scenario builders --------------------------------------------------- */

void fake_sd_bpb(uint8_t *sec, uint32_t byts_per_sec, uint8_t sec_per_clus,
                 uint32_t rsvd, uint8_t num_fats, uint32_t root_ent,
                 uint32_t tot16, uint32_t fatsz16, uint32_t tot32,
                 uint32_t fatsz32, const char *oem8)
{
    memset(sec, 0, 512u);
    sec[0] = 0xEBu; /* jmp boot      */
    sec[1] = 0x3Cu;
    sec[2] = 0x90u;
    if (oem8 != NULL) {
        memcpy(sec + 3u, oem8, 8u);           /* OEM name: NEVER consulted  */
    } else {
        memcpy(sec + 3u, "MSDOS5.0", 8u);
    }
    put16(sec + 11u, byts_per_sec);
    sec[13] = sec_per_clus;
    put16(sec + 14u, rsvd);
    sec[16] = num_fats;
    put16(sec + 17u, root_ent);
    put16(sec + 19u, tot16);
    put16(sec + 21u, 0u);                     /* media descriptor           */
    put16(sec + 22u, fatsz16);
    put16(sec + 24u, 63u);                    /* sectors/track (geometry)   */
    put16(sec + 26u, 255u);                   /* heads (geometry)           */
    /* SPEC offsets (review 1.4 R1-1): BPB_HiddSec 28..31, BPB_TotSec32
     * 32..35, BPB_FATSz32 36..39 — the original fixture wrote TotSec32
     * at 28 and FATSz32 (16-bit!) at 32, the same bug the parser had. */
    put32(sec + 28u, s_bpb_hidd);             /* BPB_HiddSec                */
    put32(sec + 32u, tot32);                  /* BPB_TotSec32               */
    put32(sec + 36u, fatsz32);                /* BPB_FATSz32                */
    if (root_ent == 0u && fatsz16 == 0u && fatsz32 != 0u) {
        /* FAT32 extended-boot-record fields the core cross-checks:
         * RootClus32 must be 2; FSInfo/BkBootSec honest only inside the
         * reserved region (healthy SD-Association geometry).            */
        put32(sec + 44u, 2u);                 /* BPB_RootClus32             */
        put16(sec + 42u, 0u);                 /* BPB_FSVer32: rev 0.0        */
        sec[64u] = 0x80u;                     /* BS_DrvNum32: the ORDINARY
                                               * BIOS drive number real media
                                               * carry — a classifier that
                                               * rejects it fails R3-1      */
        if (rsvd > 6u) {
            put16(sec + 48u, 1u);             /* BPB_FSInfo32               */
            put16(sec + 50u, 6u);             /* BPB_BkBootSec32            */
        }
        /* Review 1.4 R2-4: the pinned ff.c check_fs identifies a FAT32
         * VBR by this very string (BS_FilSysType32, ff.c:3388) — without
         * it find_volume SKIPS the volume, so an encoder that omits it
         * silently tests a filesystem the real FatFs would never mount. */
        memcpy(sec + 82u, "FAT32   ", 8u);    /* BS_FilSysType32            */
    }
    sec[510] = 0x55u;
    sec[511] = 0xAAu;
}

/* Honest per-FAT size for a FAT32 volume: entries must cover clusters+2
 * (4 bytes each) and the whole FAT area must still fit the volume — the
 * SAME szbfat bound the pinned ff.c mount_fat32 enforces (review 1.4
 * R2-4: the old fixed 3,079-sector FAT was a filesystem no real FatFs
 * would mount at tens of millions of sectors). Fixed-point iteration. */
uint32_t fake_sd_fat32_fatsz(uint32_t tot_sec, uint32_t rsvd,
                             uint8_t n_fats, uint8_t spc)
{
    uint32_t fat_sz = 1u;
    unsigned pass;

    for (pass = 0u; pass < 8u; ++pass) {
        const uint64_t data = (uint64_t)tot_sec - (uint64_t)rsvd -
                              ((uint64_t)n_fats * fat_sz);
        const uint64_t clusters = data / spc;
        const uint64_t need =
            ((clusters + 2ull) * 4ull + 511ull) / 512ull;
        if (need <= fat_sz) {
            break;
        }
        fat_sz = (uint32_t)need;
    }
    return fat_sz;
}

void fake_sd_bpb_fat32(uint8_t *sec, uint32_t tot_sec, const char *oem8)
{
    fake_sd_bpb(sec, 512u, 8u, 32u, 2u, 0u, 0u, 0u, tot_sec,
                fake_sd_fat32_fatsz(tot_sec, 32u, 2u, 8u), oem8);
}

void fake_sd_exfat_vbr(uint8_t *sec)
{
    memset(sec, 0, 512u);
    sec[0] = 0xEBu;
    sec[1] = 0x58u;
    sec[2] = 0x90u;
    memcpy(sec + 3u, "EXFAT   ", 8u);         /* bytes 11..63 stay ZERO     */
    sec[510] = 0x55u;
    sec[511] = 0xAAu;
}

void fake_sd_mbr_entry(uint8_t *sec, unsigned idx, uint8_t boot, uint8_t type,
                       uint32_t start_lba, uint32_t sector_count)
{
    uint8_t *ent = sec + 446u + (idx * 16u);
    memset(ent, 0, 16u);
    ent[0] = boot;
    ent[4] = type;
    put32(ent + 8u, start_lba);
    put32(ent + 12u, sector_count);           /* partition length (R1-2)    */
    sec[510] = 0x55u;
    sec[511] = 0xAAu;
}

void fake_sd_set_hiddsec(uint32_t hidd)
{
    s_bpb_hidd = hidd;
}

/* R2-4: independently-formatted extra sectors (partition VBRs at entries
 * 1..3, counterexample EBRs…). Last install to an LBA wins. Both read
 * surfaces serve them, so the core classifier, the ff.c-faithful stub
 * mount decision and any raw probe all see the same installed bytes.   */
void fake_sd_install_sector(uint64_t lba, const uint8_t *sec)
{
    unsigned i, free_i = FAKE_SD_MAX_EXTRA;
    for (i = 0u; i < FAKE_SD_MAX_EXTRA; ++i) {
        if (FAKE_SD.extra[i].valid && FAKE_SD.extra[i].lba == lba) {
            free_i = i; /* overwrite in place                                */
            break;
        }
        if (!FAKE_SD.extra[i].valid && free_i == FAKE_SD_MAX_EXTRA) {
            free_i = i;
        }
    }
    if (free_i == FAKE_SD_MAX_EXTRA) {
        free_i = 0u; /* table full: recycle slot 0 (test-scale table)         */
    }
    FAKE_SD.extra[free_i].lba = lba;
    memcpy(FAKE_SD.extra[free_i].sec, sec, 512u);
    FAKE_SD.extra[free_i].valid = 1u;
}

int fake_sd_lookup_sector(uint64_t lba, uint8_t *out)
{
    unsigned i;
    for (i = 0u; i < FAKE_SD_MAX_EXTRA; ++i) {
        if (FAKE_SD.extra[i].valid && FAKE_SD.extra[i].lba == lba) {
            memcpy(out, FAKE_SD.extra[i].sec, 512u);
            return 1;
        }
    }
    return 0;
}

static void mbr_bootstrap(uint8_t *sec)
{
    memset(sec, 0, 512u);
    memset(sec + 200u, 0xC3u, 100u);          /* "boot code" noise          */
    sec[510] = 0x55u;
    sec[511] = 0xAAu;
}

/* ---- independently-generated FAT32 fixtures (review 1.4 R3-1) ----------
 * Every field is written LITERALLY here (no shared encoder), so a field
 * offset bug can never hide as agreement between fixture and classifier.
 * Carries BS_DrvNum32 = 0x80 (the ordinary BIOS drive number real media
 * ship with) and BPB_FSVer32 = 0.0 at 42 — the healthy shapes a
 * byte-64-as-version classifier rejected. Returns nothing: install and
 * script the card image completely. */
static void indep_bpb(uint8_t *sec, uint32_t tot_sec, uint32_t hidd,
                      uint8_t drvnum)
{
    uint32_t fat_sz = 1u;
    unsigned pass;
    for (pass = 0u; pass < 8u; ++pass) {
        const uint64_t data = (uint64_t)tot_sec - 32ull - (2ull * fat_sz);
        const uint64_t clusters = data / 8ull;
        const uint64_t need = ((clusters + 2ull) * 4ull + 511ull) / 512ull;
        if (need <= fat_sz) {
            break;
        }
        fat_sz = (uint32_t)need;
    }
    memset(sec, 0, 512u);
    sec[0] = 0xEBu; sec[1] = 0x3Cu; sec[2] = 0x90u;   /* jmp boot           */
    memcpy(sec + 3u, "MSDOS5.1", 8u);                  /* OEM (cosmetic)     */
    sec[11] = 0x00u; sec[12] = 0x02u;                  /* BytesPerSec 512    */
    sec[13] = 8u;                                      /* SecPerClus 8       */
    sec[14] = 0x20u; sec[15] = 0x00u;                  /* RsvdSecCnt 32      */
    sec[16] = 2u;                                      /* NumFats 2          */
    sec[17] = 0u;  sec[18] = 0u;                       /* RootEntCnt 0       */
    sec[19] = 0u;  sec[20] = 0u;                       /* TotSec16 0         */
    sec[21] = 0xF8u;                                   /* Media              */
    sec[22] = 0u;  sec[23] = 0u;                       /* FATSz16 0          */
    sec[24] = 63u; sec[25] = 0u;                       /* SecPerTrk 63       */
    sec[26] = 0xFFu; sec[27] = 0u;                     /* NumHeads 255       */
    sec[28] = (uint8_t)(hidd & 0xFFu);                 /* HiddenSectors      */
    sec[29] = (uint8_t)((hidd >> 8) & 0xFFu);
    sec[30] = (uint8_t)((hidd >> 16) & 0xFFu);
    sec[31] = (uint8_t)((hidd >> 24) & 0xFFu);
    sec[32] = (uint8_t)(tot_sec & 0xFFu);              /* TotalSectors32     */
    sec[33] = (uint8_t)((tot_sec >> 8) & 0xFFu);
    sec[34] = (uint8_t)((tot_sec >> 16) & 0xFFu);
    sec[35] = (uint8_t)((tot_sec >> 24) & 0xFFu);
    sec[36] = (uint8_t)(fat_sz & 0xFFu);               /* FATSz32 (covers    */
    sec[37] = (uint8_t)((fat_sz >> 8) & 0xFFu);        /*  clusters+2 at     */
    sec[38] = (uint8_t)((fat_sz >> 16) & 0xFFu);       /*  4B/entry)         */
    sec[39] = (uint8_t)((fat_sz >> 24) & 0xFFu);
    sec[40] = 0u; sec[41] = 0u;                        /* ExtFlags 0         */
    sec[42] = 0u; sec[43] = 0u;                        /* FSVer32 = 0.0      */
    sec[44] = 2u; sec[45] = 0u; sec[46] = 0u; sec[47] = 0u; /* RootClus 2    */
    sec[48] = 1u; sec[49] = 0u;                        /* FSInfo 1           */
    sec[50] = 6u; sec[51] = 0u;                        /* BKBootSec 6        */
    sec[64] = drvnum;                                  /* BS_DrvNum32 (NEVER */
    sec[66] = 0x29u;                                   /*  a version check)  */
    memcpy(sec + 82u, "FAT32   ", 8u);                 /* BS_FilSysType32    */
    sec[510] = 0x55u; sec[511] = 0xAAu;
}

void fake_sd_fixture_indep_mbr_fat32(uint32_t tot_sec, uint32_t part_lba,
                                     uint8_t drvnum)
{
    uint8_t mbr[512];
    uint8_t vbr[512];
    fake_sd_reset();
    FAKE_SD.image = FSD_IMG_MBR;
    FAKE_SD.part_lba = part_lba;
    FAKE_SD.vbr_valid = 0u; /* served from the installed-sector table only */
    memset(mbr, 0, 512u);
    memset(mbr + 200u, 0xC3u, 100u);
    mbr[446u] = 0x80u;                        /* bootable                   */
    mbr[446u + 4u] = 0x0Cu;                   /* 0x0C: LBA FAT32            */
    mbr[446u + 8u] = (uint8_t)(part_lba & 0xFFu);
    mbr[446u + 9u] = (uint8_t)((part_lba >> 8) & 0xFFu);
    mbr[446u + 10u] = (uint8_t)((part_lba >> 16) & 0xFFu);
    mbr[446u + 11u] = (uint8_t)((part_lba >> 24) & 0xFFu);
    {
        const uint32_t sects = (uint32_t)((uint64_t)FAKE_SD.total_sectors -
                                          (uint64_t)part_lba);
        mbr[446u + 12u] = (uint8_t)(sects & 0xFFu);
        mbr[446u + 13u] = (uint8_t)((sects >> 8) & 0xFFu);
        mbr[446u + 14u] = (uint8_t)((sects >> 16) & 0xFFu);
        mbr[446u + 15u] = (uint8_t)((sects >> 24) & 0xFFu);
    }
    mbr[510] = 0x55u; mbr[511] = 0xAAu;
    indep_bpb(vbr, tot_sec, part_lba, drvnum); /* HiddSec = partition start */
    memcpy(FAKE_SD.lba0, mbr, 512u);
    fake_sd_install_sector((uint64_t)part_lba, vbr);
}

void fake_sd_fixture_indep_superfloppy_fat32(uint32_t tot_sec, uint8_t drvnum)
{
    fake_sd_reset();
    FAKE_SD.image = FSD_IMG_SUPERFLOPPY;
    FAKE_SD.vbr_valid = 0u;
    indep_bpb(FAKE_SD.lba0, tot_sec, 0u, drvnum); /* no partition to hide   */
}

void fake_sd_scenario_superfloppy_fat32(uint32_t tot_sec, const char *oem8)
{
    fake_sd_reset();
    FAKE_SD.image = FSD_IMG_SUPERFLOPPY;
    fake_sd_bpb_fat32(FAKE_SD.lba0, tot_sec, oem8);
    FAKE_SD.vbr_valid = 0u;
}

void fake_sd_scenario_mbr_fat32(uint32_t tot_sec, uint32_t part_lba,
                                const char *oem8)
{
    fake_sd_reset();
    FAKE_SD.image = FSD_IMG_MBR;
    FAKE_SD.part_lba = part_lba;
    FAKE_SD.part_boot = 0x80u;
    mbr_bootstrap(FAKE_SD.lba0);
    fake_sd_mbr_entry(FAKE_SD.lba0, 0u, 0x80u, 0x0Bu, part_lba,
                      (uint32_t)(FAKE_SD.total_sectors - part_lba));
    fake_sd_bpb_fat32(FAKE_SD.vbr, tot_sec, oem8);
    FAKE_SD.vbr_valid = 1u;
}

void fake_sd_scenario_superfloppy_fat32_hidd(uint32_t tot_sec, uint32_t hidd)
{
    /* Superfloppy with a scripted BPB_HiddSec: 0 is the only honest value
     * (no partition to hide behind), so the core must refuse a nonzero one
     * that would place the volume off the card. */
    fake_sd_scenario_superfloppy_fat32(tot_sec, "MSDOS5.0");
    fake_sd_set_hiddsec(hidd);
    fake_sd_bpb_fat32(FAKE_SD.lba0, tot_sec, "MSDOS5.0");
}

void fake_sd_scenario_mbr_fat32_geom(uint32_t tot_sec, uint32_t part_lba,
                                     uint32_t part_len, uint32_t hidd)
{
    /* Fully operator-controlled MBR+FAT32 geometry (review 1.4 R1-1/R1-2):
     * partition start, partition length and the VBR's HiddSec are each
     * independent, so a fixture can never mask a parser offset bug again. */
    fake_sd_reset();
    FAKE_SD.image = FSD_IMG_MBR;
    FAKE_SD.part_lba = part_lba;
    FAKE_SD.part_boot = 0x80u;
    mbr_bootstrap(FAKE_SD.lba0);
    fake_sd_mbr_entry(FAKE_SD.lba0, 0u, 0x80u, 0x0Bu, part_lba, part_len);
    fake_sd_set_hiddsec(hidd);
    fake_sd_bpb_fat32(FAKE_SD.vbr, tot_sec, "MSDOS5.0");
    FAKE_SD.vbr_valid = 1u;
}

void fake_sd_scenario_mbr_type(uint8_t type)
{
    fake_sd_reset();
    FAKE_SD.image = FSD_IMG_MBR;
    FAKE_SD.part_lba = 8192u;
    mbr_bootstrap(FAKE_SD.lba0);
    fake_sd_mbr_entry(FAKE_SD.lba0, 0u, 0x80u, type, 8192u,
                      (uint32_t)(FAKE_SD.total_sectors - 8192u));
    fake_sd_bpb_fat32(FAKE_SD.vbr, 62491808u, "MSDOS5.0");
    FAKE_SD.vbr_valid = (type == 0x0Bu || type == 0x0Cu) ? 1u : 0u;
}

void fake_sd_scenario_fat16_superfloppy(void)
{
    fake_sd_reset();
    FAKE_SD.image = FSD_IMG_SUPERFLOPPY;
    fake_sd_bpb(FAKE_SD.lba0, 512u, 8u, 1u, 2u, 512u, 64161u, 64u, 0u, 0u,
                "MSDOS5.0");
}

void fake_sd_scenario_fat12_superfloppy(void)
{
    fake_sd_reset();
    FAKE_SD.image = FSD_IMG_SUPERFLOPPY;
    fake_sd_bpb(FAKE_SD.lba0, 512u, 1u, 1u, 2u, 224u, 4030u, 7u, 0u, 0u,
                "MSDOS5.0");
}

void fake_sd_scenario_exfat_superfloppy(void)
{
    fake_sd_reset();
    FAKE_SD.image = FSD_IMG_SUPERFLOPPY;
    fake_sd_exfat_vbr(FAKE_SD.lba0);
}

void fake_sd_scenario_unformatted(void)
{
    unsigned i;
    fake_sd_reset();
    FAKE_SD.image = FSD_IMG_EMPTY;
    for (i = 0u; i < 512u; ++i) {
        FAKE_SD.lba0[i] = (uint8_t)(i * 7u + 3u);
    }
    FAKE_SD.lba0[510] = 0x00u;
    FAKE_SD.lba0[511] = 0x00u;                /* no boot signature          */
}

void fake_sd_scenario_garbage_bpb(void)
{
    fake_sd_reset();
    FAKE_SD.image = FSD_IMG_SUPERFLOPPY;
    memset(FAKE_SD.lba0, 0, sizeof(FAKE_SD.lba0));
    memcpy(FAKE_SD.lba0 + 3u, "MSDOS5.0", 8u);
    FAKE_SD.lba0[510] = 0x55u;
    FAKE_SD.lba0[511] = 0xAAu;
    /* signature present, geometry nonsense: BytesPerSector = 0 */
}

void fake_sd_card(uint8_t present)
{
    FAKE_SD.present = present;
}

void fake_sd_write_protect(uint8_t ro)
{
    FAKE_SD.read_only = ro;
}

void fake_sd_set_capacity(uint64_t total_bytes, uint64_t free_bytes)
{
    FAKE_SD.fs_total = total_bytes;
    FAKE_SD.fs_free = free_bytes;
}

void fake_sd_remove_mid_file_ops(int nth)
{
    FAKE_SD.remove_mid_file_ops = nth;
    FAKE_SD.file_op_total = 0u;
}

/* ---- stage 1.5: directory + rename model (shared by both faces) --------- */

static int fsd_parent_dir_exists(const char *path)
{
    char buf[128];
    size_t n = 0u, i;
    if (path == NULL || path[0] != '/') {
        return 0;
    }
    for (i = 1u; path[i] != '\0'; ++i) {
        if (path[i] == '/') {
            n = i; /* last separator seen so far */
        }
    }
    if (n == 0u) {
        return 1; /* lives at the root: always exists                       */
    }
    if (n >= sizeof(buf)) {
        return 0;
    }
    memcpy(buf, path, n);
    buf[n] = '\0';
    return fsd_dir_lookup(buf) >= 0;
}

static int fsd_file_is_open(const char *path)
{
    int s = fsd_file_lookup(path);
    return (s >= 0 && FAKE_SD.files[s].open_cnt > 0u) ? 1 : 0;
}

static int fsd_dir_nonempty(const char *path)
{
    size_t n;
    unsigned i;
    if (path == NULL) {
        return 0;
    }
    n = strlen(path);
    for (i = 0u; i < FAKE_SD_MAX_FILES; ++i) {
        if (!FAKE_SD.files[i].exists) {
            continue;
        }
        if (strncmp(FAKE_SD.files[i].name, path, n) == 0 &&
            FAKE_SD.files[i].name[n] == '/' &&
            FAKE_SD.files[i].name[n + 1u] != '\0') {
            return 1;
        }
    }
    return 0;
}

fsd_op_r fsd_dir_make(const char *path)
{
    unsigned i;
    if (path == NULL || path[0] != '/') {
        return FSD_OP_DENIED;
    }
    if (fsd_file_lookup(path) >= 0 || fsd_dir_lookup(path) >= 0) {
        return FSD_OP_EXISTS;
    }
    if (!fsd_parent_dir_exists(path)) {
        return FSD_OP_NOPATH; /* FatFs f_mkdir is NOT recursive              */
    }
    for (i = 0u; i < FAKE_SD_MAX_FILES; ++i) {
        if (!FAKE_SD.files[i].exists) {
            break;
        }
    }
    if (i == FAKE_SD_MAX_FILES) {
        return FSD_OP_DENIED;
    }
    memset(&FAKE_SD.files[i], 0, sizeof(FAKE_SD.files[i]));
    FAKE_SD.files[i].exists = 1u;
    FAKE_SD.files[i].is_dir = 1u;
    strncpy(FAKE_SD.files[i].name, path, sizeof(FAKE_SD.files[i].name) - 1u);
    return FSD_OP_OK;
}

fsd_op_r fsd_rename(const char *from, const char *to)
{
    int src, dst;
    unsigned i;
    if (from == NULL || to == NULL) {
        return FSD_OP_DENIED;
    }
    src = fsd_file_lookup(from);
    if (src < 0) {
        return FSD_OP_NOENT;
    }
    if (FAKE_SD.files[src].open_cnt > 0u) {
        return FSD_OP_DENIED; /* FatFs FR_DENIED on an open object           */
    }
    dst = fsd_file_lookup(to);
    if (dst >= 0 || fsd_dir_lookup(to) >= 0) {
        return FSD_OP_EXISTS; /* never clobbers the incumbent                */
    }
    if (!fsd_parent_dir_exists(to)) {
        return FSD_OP_NOPATH;
    }
    for (i = 0u; i < FAKE_SD_MAX_FILES; ++i) {
        if (!FAKE_SD.files[i].exists) {
            FAKE_SD.files[i] = FAKE_SD.files[src];
            memset(&FAKE_SD.files[src], 0, sizeof(FAKE_SD.files[src]));
            strncpy(FAKE_SD.files[i].name, to,
                    sizeof(FAKE_SD.files[i].name) - 1u);
            return FSD_OP_OK;
        }
    }
    return FSD_OP_DENIED;
}

fsd_op_r fsd_remove_entry(const char *path)
{
    int slot = fsd_file_lookup(path);
    int dir;
    if (slot >= 0) {
        if (FAKE_SD.files[slot].open_cnt > 0u) {
            return FSD_OP_DENIED;
        }
        memset(&FAKE_SD.files[slot], 0, sizeof(FAKE_SD.files[slot]));
        return FSD_OP_OK;
    }
    dir = fsd_dir_lookup(path);
    if (dir >= 0) {
        if (fsd_dir_nonempty(path)) {
            return FSD_OP_DENIED; /* FatFs refuses: files first              */
        }
        memset(&FAKE_SD.files[dir], 0, sizeof(FAKE_SD.files[dir]));
        return FSD_OP_OK;
    }
    return FSD_OP_NOENT;
}

int fake_sd_file_is_open_test(const char *path)
{
    return fsd_file_is_open(path);
}

int fake_sd_seed_dir(const char *path)
{
    return (fsd_dir_make(path) == FSD_OP_OK) ? 0 : -1;
}

int fake_sd_file_exists(const char *path)
{
    return fsd_file_lookup(path) >= 0;
}

int fake_sd_dir_exists(const char *path)
{
    return fsd_dir_lookup(path) >= 0;
}

/* ---- Stage 1.6 (this plan D2): enumeration/probe support for the host
 * FatFs mirror. Direct children only (the segment after dir + '/', no
 * further '/'); "." / ".." are never synthesized, exactly like the pinned
 * ff.c. Root ("/") lists the top-level entries. */
static int fsd_child_slot(const char *dir, unsigned idx, int *count_out)
{
    unsigned seen = 0u;
    unsigned i;
    size_t n;

    if (dir == NULL) {
        return -1;
    }
    n = strcmp(dir, "/") == 0 ? 0u : strlen(dir);
    for (i = 0u; i < FAKE_SD_MAX_FILES; ++i) {
        const char *nm;
        size_t len;
        unsigned k;

        if (!FAKE_SD.files[i].exists) {
            continue;
        }
        nm = FAKE_SD.files[i].name;
        if (n == 0u) {
            if (nm[0] != '/' || nm[1] == '\0') {
                continue; /* root entry */
            }
        } else {
            if (strncmp(nm, dir, n) != 0 || nm[n] != '/' ||
                nm[n + 1u] == '\0') {
                continue;
            }
        }
        len = strlen(nm + n + 1u);
        for (k = 0u; k < len; ++k) {
            if (nm[n + 1u + k] == '/') {
                break; /* deeper descendant, not a direct child */
            }
        }
        if (k < len) {
            continue;
        }
        if (seen == idx) {
            return (int)i;
        }
        seen++;
    }
    if (count_out != NULL) {
        *count_out = (int)seen;
    }
    return -1;
}

unsigned fsd_dir_child_count(const char *dir)
{
    int c = 0;
    (void)fsd_child_slot(dir, 0u, &c);
    return (unsigned)c;
}

int fsd_dir_child_at(const char *dir, unsigned idx, char *nm, size_t cap,
                     uint64_t *size, uint8_t *is_dir)
{
    const char *child;
    size_t clen;
    size_t n;
    int s = fsd_child_slot(dir, idx, NULL);

    if (s < 0) {
        return -1;
    }
    n = (dir != NULL && strcmp(dir, "/") == 0) ? 0u : strlen(dir);
    child = FAKE_SD.files[s].name + n + 1u;
    clen = strlen(child);
    if (clen + 1u > cap) {
        return -2; /* cannot represent: caller flags it, NEVER truncates  */
    }
    memcpy(nm, child, clen + 1u);
    if (size != NULL) {
        *size = (FAKE_SD.files[s].is_dir != 0u)
                    ? 0ull
                    : (uint64_t)FAKE_SD.files[s].size;
    }
    if (is_dir != NULL) {
        *is_dir = FAKE_SD.files[s].is_dir;
    }
    return 0;
}

int fsd_stat_any(const char *path, uint8_t *is_dir, uint64_t *size)
{
    int s;

    if (path == NULL) {
        return -1;
    }
    s = fsd_file_lookup(path);
    if (s >= 0) {
        if (is_dir != NULL) {
            *is_dir = 0u;
        }
        if (size != NULL) {
            *size = (uint64_t)FAKE_SD.files[s].size;
        }
        return 0;
    }
    s = fsd_dir_lookup(path);
    if (s >= 0) {
        if (is_dir != NULL) {
            *is_dir = 1u;
        }
        if (size != NULL) {
            *size = 0ull;
        }
        return 0;
    }
    if (strcmp(path, "/") == 0) {
        if (is_dir != NULL) {
            *is_dir = 1u;
        }
        if (size != NULL) {
            *size = 0ull;
        }
        return 0;
    }
    return -1;
}

unsigned fake_sd_count_under(const char *dir_prefix)
{
    size_t n;
    unsigned i, cnt = 0u;
    if (dir_prefix == NULL) {
        return 0u;
    }
    n = strlen(dir_prefix);
    for (i = 0u; i < FAKE_SD_MAX_FILES; ++i) {
        if (FAKE_SD.files[i].exists &&
            strncmp(FAKE_SD.files[i].name, dir_prefix, n) == 0 &&
            FAKE_SD.files[i].name[n] == '/') {
            cnt++;
        }
    }
    return cnt;
}

int fake_sd_seed_file(const char *name, const uint8_t *data, uint32_t len)
{
    int slot;
    (void)fsd_file_remove(name); /* seeding is unconditional, unlike a
                                  * driver CREATE, which is exclusive-new  */
    slot = fsd_file_open(name, VDOG_SD_OF_READ | VDOG_SD_OF_CREATE);
    if (slot < 0) {
        return -1;
    }
    if (data != NULL && len != 0u) {
        if (fsd_file_write(slot, 0u, data, len) != 0) {
            return -1;
        }
    }
    FAKE_SD.open_count--; /* seeding is not a driver open                   */
    if (FAKE_SD.files[slot].open_cnt > 0u) {
        FAKE_SD.files[slot].open_cnt--; /* nor is it a live-handle open      */
    }
    return slot;
}

const fsd_file_t *fake_sd_find_file(const char *name)
{
    int slot = fsd_file_lookup(name);
    return (slot < 0) ? NULL : &FAKE_SD.files[slot];
}

int fake_sd_exists(const char *name)
{
    return fsd_file_lookup(name) >= 0;
}

void fake_sd_clear_files(void)
{
    memset(FAKE_SD.files, 0, sizeof(FAKE_SD.files));
    FAKE_SD.open_count = 0u;
}

/* ---- default reset: 32 GB FAT32 card, MBR at LBA 0 ---------------------- */

/* ---- stage 1.6 driver entries: enumeration/probe (this plan D2) ---------
 * Same stamped (slot+1, generation) id discipline as the production
 * adapter, over the same fsd model the file ops use. */
#define FV_MAX_DIRS 8u /* >= VDOG_SD_MAX_DIRS: the core-side
                                    * table-full face stays testable  */
static struct {
    int used;
    uint32_t gen;
    char dir[128];
    unsigned idx;
} s_fv_dirs[FV_MAX_DIRS];

#define FV_DIR_ID_MAKE(slot, gen)                                            \
    (((uint32_t)(gen) << 8) | ((uint32_t)(slot) + 1u))
#define FV_DIR_ID_SLOT(id) ((int)(((id) & 0xFFu) - 1u))
#define FV_DIR_ID_GEN(id) ((uint32_t)((id) >> 8))

void fake_sd_reset(void)
{
    memset(&FAKE_SD, 0, sizeof(FAKE_SD));
    memset(s_fv_dirs, 0, sizeof(s_fv_dirs)); /* no enumeration leaks       */
    s_bpb_hidd = 0u; /* never leak a scripted geometry across scenarios     */
    FAKE_NOW = 0u;
    FAKE_STEP_US = 1000u;
    FAKE_SD.now_fail_after_rel = -1; /* clock always answers unless armed    */
    FAKE_SD.write_committed_override = -1; /* silent by default (R3-6)         */
    FAKE_SD.quiesce_release = 1; /* hook releases the pad token by default     */
    /* s_qcore SURVIVES reset: the suite handle's identity is stable across
     * scripted cases, and scripts reset knobs without re-initing.        */

    FAKE_SD.present = 1u;
    FAKE_SD.ocr = 0x40FF8000u;
    strcpy(FAKE_SD.cid_name, "SD32G");
    FAKE_SD.total_sectors = FSD_DEFAULT_SECTORS;
    FAKE_SD.image = FSD_IMG_MBR;
    FAKE_SD.part_lba = 8192u;
    FAKE_SD.part_boot = 0x80u;
    mbr_bootstrap(FAKE_SD.lba0);
    fake_sd_mbr_entry(FAKE_SD.lba0, 0u, 0x80u, 0x0Bu, FAKE_SD.part_lba,
                      (uint32_t)(FSD_DEFAULT_SECTORS - FAKE_SD.part_lba));
    fake_sd_bpb_fat32(FAKE_SD.vbr,
                      (uint32_t)(FSD_DEFAULT_SECTORS - 8192u), "MSDOS5.0");
    FAKE_SD.vbr_valid = 1u;

    FAKE_SD.fs_hint = VDOG_SD_FS_FAT32;
    FAKE_SD.fs_total = FSD_DEFAULT_SECTORS * 512ull; /* 32 GB decimal       */
    FAKE_SD.fs_free = FAKE_SD.fs_total - 1048576ull;
    FAKE_SD.fs_cap_rc = 0; /* the re-read is honest unless a case arms it   */
    FAKE_SD.sdk_fs_type = 3;                  /* FS_FAT32                    */
}

/* ---- the monotonic clock the core is allowed to see --------------------- */

void fake_sd_clock_mark(void)
{
    FAKE_SD.now_calls = 0u;
}

int fake_sd_now_us(void *ctx, uint64_t *out_us)
{
    (void)ctx;
    if (out_us == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    FAKE_SD.now_calls++;
    if (FAKE_SD.now_fail_after_rel >= 0 &&
        (int)FAKE_SD.now_calls > FAKE_SD.now_fail_after_rel) {
        return VDOG_ERR_DRIVER; /* die after the marked baseline (R2-6)     */
    }
    if (FAKE_SD.now_fail_at > 0) {
        FAKE_SD.now_fail_at--;
        if (FAKE_SD.now_fail_at == 0) {
            return VDOG_ERR_DRIVER; /* scripted clock fault, once            */
        }
    }
    *out_us = FAKE_NOW;
    FAKE_NOW += (FAKE_SD.stall_us != 0) ? (uint64_t)FAKE_SD.stall_us
                                        : FAKE_STEP_US;
    return VDOG_OK;
}

/* ---- the vtable fake ---------------------------------------------------- */

#define FSD_ID(slot) ((vdog_sd_file_id_t)((slot) + 1))
#define FSD_SLOT(id) ((int)((id) - 1u))

static int fv_probe(void *ctx, vdog_sd_card_info_t *out)
{
    (void)ctx;
    FAKE_SD.probe_calls++;
    if (out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (FAKE_SD.probe_rc != 0) {
        return FAKE_SD.probe_rc;
    }
    if (!FAKE_SD.present) {
        return VDOG_SD_DRV_NO_CARD;
    }
    memset(out, 0, sizeof(*out));
    out->present = 1u;
    out->read_only = FAKE_SD.read_only;
    out->ocr = FAKE_SD.ocr;
    out->total_sectors = FAKE_SD.total_sectors;
    memcpy(out->cid_name, FAKE_SD.cid_name, 5u);
    out->cid_name[5] = '\0';
    return VDOG_SD_DRV_OK;
}

static int fv_read_blocks(void *ctx, uint64_t sector, uint32_t count,
                          uint8_t *dst)
{
    (void)ctx;
    FAKE_SD.read_blocks_calls++;
    if (!FAKE_SD.present) {
        return VDOG_SD_DRV_NO_CARD;
    }
    if (FAKE_SD.read_rc != 0) {
        return FAKE_SD.read_rc;
    }
    if (FAKE_SD.read_fail_after > 0 &&
        FAKE_SD.read_blocks_calls > (unsigned)FAKE_SD.read_fail_after) {
        return VDOG_SD_DRV_IO; /* only late reads (e.g. a health probe) fail */
    }
    if (dst == NULL || count == 0u) {
        return VDOG_SD_DRV_STATE;
    }
    if (sector == 0ull) {
        memcpy(dst, FAKE_SD.lba0, 512u);
        return VDOG_SD_DRV_OK;
    }
    if (FAKE_SD.image == FSD_IMG_MBR && FAKE_SD.vbr_valid &&
        sector == (uint64_t)FAKE_SD.part_lba && count == 1u) {
        memcpy(dst, FAKE_SD.vbr, 512u);
        return VDOG_SD_DRV_OK;
    }
    if (count == 1u && fake_sd_lookup_sector(sector, dst)) {
        return VDOG_SD_DRV_OK; /* installed-sector table (R2-4)              */
    }
    return VDOG_SD_DRV_IO; /* nothing else on this card is addressable     */
}

static int fv_fs_mount(void *ctx, vdog_sd_fs_info_t *out,
                       uint64_t expect_volbase)
{
    (void)ctx;
    FAKE_SD.fs_mount_calls++;
    FAKE_SD.last_expect_volbase = expect_volbase; /* R2-4 threading check   */
    FAKE_SD.expect_volbase_valid = 1;
    if (out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (!FAKE_SD.present) {
        return VDOG_SD_DRV_NO_CARD;
    }
    if (FAKE_SD.fs_mount_rc != 0) {
        return FAKE_SD.fs_mount_rc;
    }
    memset(out, 0, sizeof(*out));
    out->total_bytes = FAKE_SD.fs_total;
    out->free_bytes = FAKE_SD.fs_free;
    out->fs_hint = FAKE_SD.fs_hint;
    return VDOG_SD_DRV_OK;
}

static int fv_fs_unmount(void *ctx)
{
    (void)ctx;
    FAKE_SD.fs_unmount_calls++;
    return VDOG_SD_DRV_OK;
}

static int fv_card_deinit(void *ctx)
{
    (void)ctx;
    FAKE_SD.card_deinit_calls++;
    return VDOG_SD_DRV_OK;
}

static int fv_file_open(void *ctx, const char *path, uint32_t opts,
                        vdog_sd_file_id_t *out)
{
    int slot;
    (void)ctx;
    FAKE_SD.file_open_calls++;
    FAKE_SD.file_op_total++;
    if (out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (fsd_dir_lookup(path) >= 0) {
        return VDOG_SD_DRV_DENIED; /* a directory owns that name            */
    }
    if (FAKE_SD.require_dirs && (opts & VDOG_SD_OF_CREATE) != 0u &&
        !fsd_parent_dir_exists(path)) {
        return VDOG_SD_DRV_NOT_FOUND; /* FatFs FR_NO_PATH face               */
    }
    if (fsd_media_gone()) {
        return VDOG_SD_DRV_NO_CARD;
    }
    if (FAKE_SD.read_only && (opts & VDOG_SD_OF_WRITE) != 0u) {
        return VDOG_SD_DRV_READ_ONLY;
    }
    if (FAKE_SD.file_open_rc != 0) {
        return FAKE_SD.file_open_rc;
    }
    if (path == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    strncpy(FAKE_SD.last_open_path, path, sizeof(FAKE_SD.last_open_path) - 1u);
    FAKE_SD.last_open_opts = opts;
    slot = fsd_file_open(path, opts);
    if (slot == FSFD_EXISTS) {
        return VDOG_SD_DRV_EXISTS; /* exclusive create met the incumbent    */
    }
    if (slot < 0) {
        if ((opts & VDOG_SD_OF_CREATE) == 0u && fake_sd_exists(path) == 0) {
            /* mirrors the adapter's FR_NO_FILE mapping: an ordinary
             * "not on the volume", bounded, never session-fatal         */
            return VDOG_SD_DRV_NOT_FOUND;
        }
        return VDOG_SD_DRV_DENIED;
    }
    *out = FSD_ID(slot);
    return VDOG_SD_DRV_OK;
}

static int fv_file_read(void *ctx, vdog_sd_file_id_t id, uint64_t offset,
                        uint8_t *dst, uint32_t want, uint32_t *got)
{
    (void)ctx;
    FAKE_SD.file_read_calls++;
    FAKE_SD.file_op_total++;
    if (fsd_media_gone()) {
        return VDOG_SD_DRV_NO_CARD;
    }
    if (FAKE_SD.file_read_rc != 0) {
        return FAKE_SD.file_read_rc;
    }
    return (fsd_file_read(FSD_SLOT(id), offset, dst, want, got) == 0)
               ? VDOG_SD_DRV_OK
               : VDOG_SD_DRV_IO;
}

static int fv_file_write(void *ctx, vdog_sd_file_id_t id, uint64_t offset,
                         const uint8_t *src, uint32_t len,
                         uint32_t *committed_out)
{
    (void)ctx;
    FAKE_SD.file_write_calls++;
    FAKE_SD.file_op_total++;
    if (committed_out != NULL && FAKE_SD.write_silent_oos == 0) {
        *committed_out = 0u; /* the driver's word: what ACTUALLY landed     */
    }
    if (fsd_media_gone()) {
        return VDOG_SD_DRV_NO_CARD;
    }
    if (FAKE_SD.read_only) {
        return VDOG_SD_DRV_READ_ONLY;
    }
    if (FAKE_SD.file_write_rc != 0) {
        return FAKE_SD.file_write_rc;
    }
    if (FAKE_SD.write_silent_oos > 0) {
        /* Media-full WITHOUT a word: nothing lands and committed_out is
         * left exactly as the core pre-filled it (the sentinel) — the
         * R4-5 face: silence must never be answered with a size guess.  */
        return VDOG_SD_DRV_OUT_OF_SPACE;
    }
    if (FAKE_SD.write_partial_commit > 0 &&
        (int)len > FAKE_SD.write_partial_commit) {
        /* Media-full MID-CHUNK (review 1.4 R1-8): the volume committed
         * what it could hold, then the chain ran dry — the honest pin
         * ff.c face is a short commit + media-full answer, never "0 bytes
         * landed" after bytes actually did.                             */
        const uint32_t land = (uint32_t)FAKE_SD.write_partial_commit;
        if (fsd_file_write(FSD_SLOT(id), offset, src, land) != 0) {
            return VDOG_SD_DRV_IO;
        }
        if (committed_out != NULL) {
            *committed_out = (FAKE_SD.write_committed_override >= 0)
                                 ? (uint32_t)FAKE_SD.write_committed_override
                                 : land; /* the driver's own word (R2-5/R3-6)*/
        }
        return VDOG_SD_DRV_OUT_OF_SPACE;
    }
    if (FAKE_SD.corrupt_writes != 0) {
        /* "success" that landed the wrong bytes: the length is honest, so
         * only the read-back comparison can catch the lie                */
        static uint8_t scrambled[FAKE_SD_FILE_CAP];
        memset(scrambled, 0xFFu, len);
        return (fsd_file_write(FSD_SLOT(id), offset, scrambled, len) == 0)
                   ? VDOG_SD_DRV_OK
                   : VDOG_SD_DRV_IO;
    }
    if (fsd_file_write(FSD_SLOT(id), offset, src, len) != 0) {
        return VDOG_SD_DRV_IO;
    }
    if (committed_out != NULL) {
        *committed_out = len; /* DRV_OK contract: whole chunk landed (R2-5) */
    }
    return VDOG_SD_DRV_OK;
}

static int fv_file_size(void *ctx, vdog_sd_file_id_t id, uint64_t *out)
{
    (void)ctx;
    FAKE_SD.file_op_total++;
    if (fsd_media_gone()) {
        return VDOG_SD_DRV_NO_CARD;
    }
    return (fsd_file_size(FSD_SLOT(id), out) == 0) ? VDOG_SD_DRV_OK
                                                   : VDOG_SD_DRV_IO;
}

static int fv_file_sync(void *ctx, vdog_sd_file_id_t id)
{
    (void)ctx;
    FAKE_SD.file_sync_calls++;
    FAKE_SD.file_op_total++;
    if (fsd_media_gone()) {
        return VDOG_SD_DRV_NO_CARD;
    }
    if (FAKE_SD.file_sync_rc != 0) {
        return FAKE_SD.file_sync_rc;
    }
    return (FSD_SLOT(id) >= 0) ? VDOG_SD_DRV_OK : VDOG_SD_DRV_IO;
}

static int fv_file_truncate(void *ctx, vdog_sd_file_id_t id, uint64_t size)
{
    (void)ctx;
    FAKE_SD.file_truncate_calls++;
    FAKE_SD.file_op_total++;
    if (fsd_media_gone()) {
        return VDOG_SD_DRV_NO_CARD;
    }
    if (FAKE_SD.read_only) {
        return VDOG_SD_DRV_READ_ONLY;
    }
    if (FAKE_SD.file_truncate_rc != 0) {
        return FAKE_SD.file_truncate_rc;
    }
    return (fsd_file_truncate(FSD_SLOT(id), size) == 0) ? VDOG_SD_DRV_OK
                                                        : VDOG_SD_DRV_IO;
}

static int fv_file_close(void *ctx, vdog_sd_file_id_t id)
{
    (void)ctx;
    FAKE_SD.file_close_calls++;
    FAKE_SD.file_op_total++;
    if (FSD_SLOT(id) >= 0 && FAKE_SD.files[FSD_SLOT(id)].exists &&
        FAKE_SD.files[FSD_SLOT(id)].open_cnt > 0u) {
        FAKE_SD.files[FSD_SLOT(id)].open_cnt--;
    }
    if (FAKE_SD.file_close_rc != 0) {
        return FAKE_SD.file_close_rc;
    }
    if (FSD_SLOT(id) >= 0 && FAKE_SD.files[FSD_SLOT(id)].exists &&
        FAKE_SD.open_count > 0u) {
        FAKE_SD.open_count--;
    }
    return VDOG_SD_DRV_OK; /* close succeeds even after removal: no leak   */
}

static int fv_file_remove(void *ctx, const char *path)
{
    fsd_op_r r;
    (void)ctx;
    FAKE_SD.file_remove_calls++;
    FAKE_SD.file_op_total++;
    if (FAKE_SD.file_remove_rc != 0) {
        return FAKE_SD.file_remove_rc;
    }
    if (path == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    /* 1.5 model checks gate BEFORE the SDK face: remove-of-open and a
     * non-empty directory refuse like a real volume would.                  */
    r = fsd_remove_entry(path);
    if (r == FSD_OP_DENIED) {
        if (fsd_file_is_open(path)) {
            FAKE_SD.remove_open_violations++;
        }
        return VDOG_SD_DRV_DENIED;
    }
    if (r == FSD_OP_NOENT) {
        return VDOG_SD_DRV_NOT_FOUND;
    }
    return VDOG_SD_DRV_OK; /* fsd_remove_entry already dropped the node    */
}

/* ---- stage 1.5 driver entries: mkdir + rename ---------------------------- */

static int fv_dir_make(void *ctx, const char *path)
{
    fsd_op_r r;
    (void)ctx;
    FAKE_SD.dir_make_calls++;
    FAKE_SD.file_op_total++;
    if (fsd_media_gone()) {
        return VDOG_SD_DRV_NO_CARD;
    }
    if (FAKE_SD.read_only) {
        return VDOG_SD_DRV_READ_ONLY;
    }
    if (FAKE_SD.dir_make_rc != 0) {
        return FAKE_SD.dir_make_rc;
    }
    if (path == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    r = fsd_dir_make(path);
    switch (r) {
        case FSD_OP_OK:     return VDOG_SD_DRV_OK;
        case FSD_OP_EXISTS: return VDOG_SD_DRV_EXISTS;
        case FSD_OP_NOPATH: return VDOG_SD_DRV_NOT_FOUND;
        case FSD_OP_DENIED: return VDOG_SD_DRV_DENIED;
        default:            return VDOG_SD_DRV_IO;
    }
}

static int fv_file_rename(void *ctx, const char *path_old, const char *path_new)
{
    fsd_op_r r;
    (void)ctx;
    FAKE_SD.file_rename_calls++;
    FAKE_SD.file_op_total++;
    if (fsd_media_gone()) {
        return VDOG_SD_DRV_NO_CARD;
    }
    if (FAKE_SD.read_only) {
        return VDOG_SD_DRV_READ_ONLY;
    }
    if (FAKE_SD.file_rename_rc != 0) {
        return FAKE_SD.file_rename_rc;
    }
    if (path_old == NULL || path_new == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (fsd_file_is_open(path_old)) {
        FAKE_SD.rename_open_violations++; /* structural: the core must refuse */
    }
    r = fsd_rename(path_old, path_new);
    switch (r) {
        case FSD_OP_OK:     return VDOG_SD_DRV_OK;
        case FSD_OP_EXISTS: return VDOG_SD_DRV_EXISTS;
        case FSD_OP_NOENT:  return VDOG_SD_DRV_NOT_FOUND;
        case FSD_OP_DENIED: return VDOG_SD_DRV_DENIED;
        default:            return VDOG_SD_DRV_IO;
    }
}

/* R3-4 observability: the core must hand the session to the driver
 * BEFORE closing any handle. Open slots at hook time prove the order. */
void fake_sd_bind_core(vdog_sd_t *sd)
{
    s_qcore = sd;
}

/* ---- stage 1.6 driver entries: dir_open/dir_read/dir_close/file_stat ---
 * (this plan D2; over the same fsd model — "." / ".." never exist as
 * nodes, overlong names are skipped and counted exactly like the
 * production adapter, and the hostile raw face (dir_read_raw_overlong)
 * fills the whole name buffer WITHOUT a NUL to prove the CORE's own
 * skip+count [M4].) */

static int fv_dir_open(void *ctx, const char *path, vdog_sd_dir_id_t *out_id)
{
    uint8_t is_dir = 0u;
    uint64_t sz = 0ull;
    unsigned i;

    (void)ctx;
    FAKE_SD.dir_open_calls++;
    FAKE_SD.file_op_total++;
    if (fsd_media_gone()) {
        return VDOG_SD_DRV_NO_CARD;
    }
    if (FAKE_SD.dir_open_rc != 0) {
        return FAKE_SD.dir_open_rc;
    }
    if (path == NULL || out_id == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (fsd_stat_any(path, &is_dir, &sz) != 0 || is_dir == 0u) {
        return VDOG_SD_DRV_NOT_FOUND; /* missing OR a regular file [H1]     */
    }
    for (i = 0u; i < FV_MAX_DIRS; ++i) {
        if (!s_fv_dirs[i].used) {
            break;
        }
    }
    if (i == FV_MAX_DIRS) {
        return VDOG_SD_DRV_DENIED; /* table full: bounded, no leak          */
    }
    s_fv_dirs[i].used = 1;
    s_fv_dirs[i].gen += 1u;
    s_fv_dirs[i].idx = 0u;
    strncpy(s_fv_dirs[i].dir, path, sizeof(s_fv_dirs[i].dir) - 1u);
    s_fv_dirs[i].dir[sizeof(s_fv_dirs[i].dir) - 1u] = '\0';
    *out_id = FV_DIR_ID_MAKE(i, s_fv_dirs[i].gen);
    return VDOG_SD_DRV_OK;
}

static int fv_dir_read(void *ctx, vdog_sd_dir_id_t id,
                       vdog_sd_dirent_t *out_entry, uint8_t *out_found)
{
    char nm[300];
    uint8_t is_dir = 0u;
    uint64_t size = 0ull;
    int slot;

    (void)ctx;
    FAKE_SD.dir_read_calls++;
    FAKE_SD.file_op_total++;
    if (fsd_media_gone()) {
        return VDOG_SD_DRV_NO_CARD;
    }
    if (FAKE_SD.dir_read_rc != 0) {
        return FAKE_SD.dir_read_rc;
    }
    if (out_entry == NULL || out_found == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    slot = FV_DIR_ID_SLOT(id);
    if (slot < 0 || slot >= (int)FV_MAX_DIRS || !s_fv_dirs[slot].used ||
        s_fv_dirs[slot].gen != FV_DIR_ID_GEN(id)) {
        return VDOG_SD_DRV_STATE;
    }
    /* Hostile-volume face: a raw entry whose name fills the buffer with
     * no terminator — only the CORE's bounded scan may keep this honest. */
    if (FAKE_SD.dir_read_raw_overlong > 0 &&
        (int)FAKE_SD.dir_read_calls == FAKE_SD.dir_read_raw_overlong) {
        memset(out_entry->name, 'x', VDOG_SD_NAME_MAX); /* deliberately
                                                            unterminated   */
        out_entry->is_dir = 0u;
        out_entry->size = 0ull;
        *out_found = 1u;
        return VDOG_SD_DRV_OK;
    }
    for (;;) {
        if (fsd_dir_child_at(s_fv_dirs[slot].dir, s_fv_dirs[slot].idx, nm,
                             sizeof(nm), &size, &is_dir) != 0) {
            *out_found = 0u; /* repeatable EOF                              */
            return VDOG_SD_DRV_OK;
        }
        s_fv_dirs[slot].idx++;
        if (nm[0] == '.' &&
            (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0'))) {
            continue; /* never synthesized anyway                            */
        }
        if (strlen(nm) >= VDOG_SD_NAME_MAX) {
            FAKE_SD.dir_overlong_skipped++; /* adapter-side skip [M4]       */
            continue;
        }
        strcpy(out_entry->name, nm); /* fits: length proved above            */
        out_entry->is_dir = is_dir;
        out_entry->size = size;
        *out_found = 1u;
        return VDOG_SD_DRV_OK;
    }
}

static int fv_dir_close(void *ctx, vdog_sd_dir_id_t id)
{
    int slot;

    (void)ctx;
    FAKE_SD.dir_close_calls++;
    FAKE_SD.file_op_total++;
    if (FAKE_SD.dir_close_rc != 0) {
        return FAKE_SD.dir_close_rc;
    }
    slot = FV_DIR_ID_SLOT(id);
    if (slot < 0 || slot >= (int)FV_MAX_DIRS || !s_fv_dirs[slot].used ||
        s_fv_dirs[slot].gen != FV_DIR_ID_GEN(id)) {
        return VDOG_SD_DRV_STATE;
    }
    s_fv_dirs[slot].used = 0;
    s_fv_dirs[slot].gen += 1u;
    return VDOG_SD_DRV_OK;
}

static int fv_file_stat(void *ctx, const char *path, vdog_sd_stat_t *out)
{
    uint8_t is_dir = 0u;
    uint64_t size = 0ull;

    (void)ctx;
    FAKE_SD.stat_calls++;
    FAKE_SD.file_op_total++;
    if (fsd_media_gone()) {
        return VDOG_SD_DRV_NO_CARD;
    }
    if (FAKE_SD.stat_rc != 0) {
        return FAKE_SD.stat_rc;
    }
    if (path == NULL || out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (fsd_stat_any(path, &is_dir, &size) != 0) {
        out->exists = 0u; /* a MISS is a successful probe                    */
        out->is_dir = 0u;
        out->size = 0ull;
        return VDOG_SD_DRV_OK;
    }
    out->exists = 1u;
    out->is_dir = is_dir;
    out->size = size;
    return VDOG_SD_DRV_OK;
}

/* Stage 1.8 [H5] (plan 1.8 §6.1): the OPTIONAL volume re-read the pruner
 * asks before it prices a single byte.  Honest by default (the very two
 * figures fv_fs_mount reported); fs_cap_rc arms a driver refusal instead.
 * The counter is the evidence that a refusal ASKED the card rather than
 * guessing, and that a pre-QUALIFIED handle paid NOTHING for the ask.   */
static int fv_fs_capacity(void *ctx, vdog_sd_fs_info_t *out)
{
    (void)ctx;
    FAKE_SD.fs_cap_calls++;
    if (out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (FAKE_SD.fs_cap_rc != 0) {
        return FAKE_SD.fs_cap_rc;
    }
    out->total_bytes = FAKE_SD.fs_total;
    out->free_bytes = FAKE_SD.fs_free;
    return VDOG_SD_DRV_OK;
}

/* Contract mirror of the adapter's hook (review 1.4 R4-3): called LAST,
 * after every close/unmount/card_deinit, it brings the pad token down
 * (unless the keep-reservation face is armed). Observability for the
 * ordering asserts: slot count + close counter AT hook time.          */
static void fv_session_quiesce(void *ctx)
{
    (void)ctx;
    FAKE_SD.quiesce_calls++;
    FAKE_SD.closes_before_quiesce = FAKE_SD.file_close_calls;
    FAKE_SD.quiesce_open_handles =
        (s_qcore != NULL) ? (int)vdog_sd_open_count(s_qcore) : -1;
    FAKE_SD.quiesce_pad_was_sd =
        (s_qcore != NULL &&
         vdog_sd_led_owner(&s_qcore->led) == VDOG_SD_LED_SD) ? 1 : 0;
    if (FAKE_SD.quiesce_release != 0 && FAKE_SD.quiesce_pad_was_sd) {
        (void)vdog_sd_led_release(&s_qcore->led, VDOG_SD_LED_SD,
                                  s_qcore->led_token);
        s_qcore->led_token = 0u;
    }
}

static const vdog_sd_driver_t s_fake_driver = {
    NULL,        fv_probe,        fv_read_blocks,   fv_fs_mount,
    fv_fs_unmount, fv_card_deinit, fv_file_open,    fv_file_read,
    fv_file_write, fv_file_size,   fv_file_sync,    fv_file_truncate,
    fv_file_close, fv_file_remove,
    fv_session_quiesce,
    /* stage 1.5 (designated: they trail session_quiesce in the vtable) */
    .dir_make = fv_dir_make, .file_rename = fv_file_rename,
    /* stage 1.6 (this plan D2): enumeration/probe entries */
    .dir_open = fv_dir_open, .dir_read = fv_dir_read,
    .dir_close = fv_dir_close, .file_stat = fv_file_stat,
    /* stage 1.8 (plan 1.8 §6.1 [H5]): optional volume re-read */
    .fs_capacity = fv_fs_capacity,
};

static const vdog_sd_driver_t s_fake_driver_nq = {
    NULL,        fv_probe,        fv_read_blocks,   fv_fs_mount,
    fv_fs_unmount, fv_card_deinit, fv_file_open,    fv_file_read,
    fv_file_write, fv_file_size,   fv_file_sync,    fv_file_truncate,
    fv_file_close, fv_file_remove,
    NULL, /* no session_quiesce: core-side plain-release fallback (R4-3)  */
    .dir_make = fv_dir_make, .file_rename = fv_file_rename,
    .dir_open = fv_dir_open, .dir_read = fv_dir_read,
    .dir_close = fv_dir_close, .file_stat = fv_file_stat,
};

const vdog_sd_driver_t *fake_sd_driver_no_quiesce(void)
{
    return &s_fake_driver_nq;
}

/* Stage 1.8 [H5]: a pre-1.8 driver — the optional entry is simply ABSENT.
 * Identical in every other respect, so the only difference a case can see
 * is the one the core must handle: no figure it was never given.        */
static const vdog_sd_driver_t s_fake_driver_nocap = {
    NULL,        fv_probe,        fv_read_blocks,   fv_fs_mount,
    fv_fs_unmount, fv_card_deinit, fv_file_open,    fv_file_read,
    fv_file_write, fv_file_size,   fv_file_sync,    fv_file_truncate,
    fv_file_close, fv_file_remove,
    fv_session_quiesce,
    .dir_make = fv_dir_make, .file_rename = fv_file_rename,
    .dir_open = fv_dir_open, .dir_read = fv_dir_read,
    .dir_close = fv_dir_close, .file_stat = fv_file_stat,
    /* .fs_capacity deliberately absent                                   */
};

const vdog_sd_driver_t *fake_sd_driver_no_capacity(void)
{
    return &s_fake_driver_nocap;
}

const vdog_sd_driver_t *fake_sd_driver(void)
{
    return &s_fake_driver;
}

#define FSD_HCELLS 256
static vdog_sd_handle_t s_hcells[FSD_HCELLS];
static unsigned s_hcell_n;

vdog_sd_handle_t *fake_sd_hcell(void)
{
    vdog_sd_handle_t *c = &s_hcells[s_hcell_n % FSD_HCELLS];
    s_hcell_n++;
    memset(c, 0, sizeof(*c));
    return c;
}

void fake_sd_fill_config(vdog_sd_config_t *cfg, uint16_t chunk_max)
{
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->pins = vdog_sd_reviewed_map;   /* SCK7 / MISO8 / MOSI9 / CS21     */
    cfg->spi_hz = 10000000u;            /* CONFIGURED, never asserted fact  */
    cfg->spi_mode = 0u;
    cfg->cs_pull_up = 1u;
    cfg->chunk_max = chunk_max;
    cfg->stall_timeout_us = 500000u;
    cfg->now_us = fake_sd_now_us;
    cfg->drv = fake_sd_driver();
}
