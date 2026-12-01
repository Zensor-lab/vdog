/*
 * fake_fs — in-memory vdog_sd_driver_t world for the package 1.5
 * segment-writer suite (see fake_fs.h for the faithfulness rules).
 */
#include "fake_fs.h"

#include <string.h>

#include <stddef.h>

ffs_node_t FFS_nodes[FFS_MAX_NODES];
unsigned FFS_calls[FFS_OP_COUNT];
ffs_log_rec_t FFS_log[FFS_LOG_N];
unsigned FFS_log_n;

int FFS_fail_at[FFS_OP_COUNT];
int FFS_fail_rc[FFS_OP_COUNT];
int FFS_fail_from[FFS_OP_COUNT];
int FFS_write_short = -1;
int FFS_write_short_at;
int FFS_write_short_n;
int FFS_write_silent = 0;
int FFS_write_silent_at;
int FFS_quiesce_calls;
uint64_t FFS_clock;
int FFS_now_fail_at;
unsigned FFS_now_calls;
unsigned FFS_wnow_calls;
int FFS_wfail_at;
int FFS_clock_bump_at_sync;   /* [R4-F4] "clock advances during flush" */
uint64_t FFS_clock_bump_us;
uint64_t FFS_clock_bump_every_us; /* [R5-4] us added on EVERY sync commit */
unsigned FFS_open_file_violations;
uint32_t FFS_max_write_len;

/* card geometry (scenario) */
static uint8_t s_present;
static uint8_t s_lba0[512];
static uint64_t s_total_sectors;
static uint64_t s_fs_total, s_fs_free;

/* ---- tiny helpers -------------------------------------------------------- */

static char lc(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int path_ieq(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    while (*a != '\0' && *b != '\0') {
        if (lc(*a) != lc(*b)) {
            return 0;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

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

static int path_ieq_n(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0u; i < n; ++i) {
        if (a[i] == '\0' || b[i] == '\0') {
            return 0;
        }
        if (lc(a[i]) != lc(b[i])) {
            return 0;
        }
    }
    return 1;
}

static void log_rec(ffs_op_t op, const char *path)
{
    if (FFS_log_n < FFS_LOG_N) {
        FFS_log[FFS_log_n].op = op;
        if (path != NULL) {
            size_t n = strlen(path);
            if (n >= FFS_PATH_MAX) {
                n = FFS_PATH_MAX - 1u;
            }
            memcpy(FFS_log[FFS_log_n].path, path, n);
            FFS_log[FFS_log_n].path[n] = '\0';
        } else {
            FFS_log[FFS_log_n].path[0] = '\0';
        }
        FFS_log_n++;
    }
}

/* scripted per-class outcome; returns non-zero rc to force */
static int scripted(ffs_op_t op)
{
    FFS_calls[op]++;
    if ((FFS_fail_at[op] != 0 &&
         FFS_calls[op] == (unsigned)FFS_fail_at[op]) ||
        (FFS_fail_from[op] != 0 &&
         FFS_calls[op] >= (unsigned)FFS_fail_from[op])) {
        return FFS_fail_rc[op] != 0 ? FFS_fail_rc[op] : VDOG_SD_DRV_IO;
    }
    return VDOG_SD_DRV_OK;
}

static ffs_node_t *node_at(const char *path)
{
    unsigned i;
    if (path == NULL) {
        return NULL;
    }
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists && path_ieq(FFS_nodes[i].path, path)) {
            return &FFS_nodes[i];
        }
    }
    return NULL;
}

static ffs_node_t *free_slot(void)
{
    unsigned i;
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (!FFS_nodes[i].exists) {
            return &FFS_nodes[i];
        }
    }
    return NULL;
}

/* Parent directory of path ("/a/b" -> "/a", "/a" -> "/"). NULL if the
 * path is malformed (root itself or trailing separator). */
static int parent_of(const char *path, char *out, size_t cap)
{
    size_t n = strlen(path);
    size_t i;

    if (n == 0u || path[0] != '/' || path[n - 1u] == '/') {
        return 0;
    }
    for (i = n; i-- > 1u;) {
        if (path[i] == '/') {
            if (i >= cap) {
                return 0;
            }
            memcpy(out, path, i);
            out[i] = '\0';
            return 1;
        }
    }
    if (cap < 2u) {
        return 0;
    }
    out[0] = '/';
    out[1] = '\0';
    return 1;
}

static int parent_ok(const char *path)
{
    char par[FFS_PATH_MAX];
    ffs_node_t *n;

    if (!parent_of(path, par, sizeof(par))) {
        return 0;
    }
    if (strcmp(par, "/") == 0) {
        return 1; /* the root always exists */
    }
    n = node_at(par);
    return (n != NULL && n->is_dir) ? 1 : 0;
}

static int is_open(const ffs_node_t *n)
{
    return (n != NULL && n->open_count != 0u) ? 1 : 0;
}

/* ---- driver surface ------------------------------------------------------ */

#define ID_OF(i) ((vdog_sd_file_id_t)((i) + 1u))
#define SLOT_OF(id) (((id) == 0u || (id) > FFS_MAX_NODES) ? FFS_MAX_NODES \
                                                           : (unsigned)((id) - 1u))

static ffs_node_t *live_node(vdog_sd_file_id_t id)
{
    unsigned s = SLOT_OF(id);
    if (s >= FFS_MAX_NODES) {
        return NULL;
    }
    if (!FFS_nodes[s].exists || FFS_nodes[s].is_dir) {
        return NULL;
    }
    return &FFS_nodes[s];
}

static int f_probe(void *ctx, vdog_sd_card_info_t *out)
{
    (void)ctx;
    int s_ = scripted(FFS_OP_PROBE);
    if (s_ != VDOG_SD_DRV_OK) {
        return s_;
    }
    if (!s_present || out == NULL) {
        return VDOG_SD_DRV_NO_CARD;
    }
    memset(out, 0, sizeof(*out));
    out->present = 1u;
    out->total_sectors = s_total_sectors;
    memcpy(out->cid_name, "SEGFS", 5u);
    out->cid_name[5] = '\0';
    return VDOG_SD_DRV_OK;
}

static int f_read_blocks(void *ctx, uint64_t sector, uint32_t count,
                         uint8_t *dst)
{
    (void)ctx;
    int s_ = scripted(FFS_OP_READBLK);
    if (s_ != VDOG_SD_DRV_OK) {
        return s_;
    }
    if (!s_present || dst == NULL || count != 1u) {
        return VDOG_SD_DRV_IO;
    }
    if (sector == 0ull) {
        memcpy(dst, s_lba0, 512u);
        return VDOG_SD_DRV_OK;
    }
    return VDOG_SD_DRV_IO; /* superfloppy: nothing else is addressable   */
}

static int f_fs_mount(void *ctx, vdog_sd_fs_info_t *out,
                      uint64_t expect_volbase)
{
    (void)ctx;
    int s_ = scripted(FFS_OP_MOUNT);
    if (s_ != VDOG_SD_DRV_OK) {
        return s_;
    }
    if (out == NULL || !s_present || expect_volbase != 0ull) {
        return VDOG_SD_DRV_CORRUPT_FS;
    }
    memset(out, 0, sizeof(*out));
    out->total_bytes = s_fs_total;
    out->free_bytes = s_fs_free;
    out->fs_hint = VDOG_SD_FS_FAT32;
    return VDOG_SD_DRV_OK;
}

static int f_fs_unmount(void *ctx)
{
    (void)ctx;
    (void)scripted(FFS_OP_UMOUNT);
    return VDOG_SD_DRV_OK;
}

static int f_card_deinit(void *ctx)
{
    (void)ctx;
    (void)scripted(FFS_OP_DEINIT);
    return VDOG_SD_DRV_OK;
}

static int f_file_open(void *ctx, const char *path, uint32_t opts,
                       vdog_sd_file_id_t *out)
{
    ffs_node_t *n;
    int rc;

    (void)ctx;
    rc = scripted(FFS_OP_OPEN);
    log_rec(FFS_OP_OPEN, path);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    if (path == NULL || out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    n = node_at(path);
    if ((opts & VDOG_SD_OF_CREATE) != 0u) {
        if (n != NULL) {
            return VDOG_SD_DRV_EXISTS; /* exclusive-new keeps the incumbent */
        }
        if (!parent_ok(path)) {
            return VDOG_SD_DRV_NOT_FOUND; /* no implicit parents           */
        }
        n = free_slot();
        if (n == NULL) {
            return VDOG_SD_DRV_DENIED; /* directory full face               */
        }
        memset(n, 0, sizeof(*n));
        n->exists = 1u;
        memcpy(n->path, path, strlen(path) + 1u);
    } else {
        if (n == NULL || n->is_dir) {
            return VDOG_SD_DRV_NOT_FOUND;
        }
    }
    n->open_count++;
    *out = ID_OF((unsigned)(n - FFS_nodes));
    return VDOG_SD_DRV_OK;
}

static int f_file_read(void *ctx, vdog_sd_file_id_t id, uint64_t offset,
                       uint8_t *dst, uint32_t want, uint32_t *got)
{
    ffs_node_t *n;
    uint32_t take;
    int rc;

    (void)ctx;
    rc = scripted(FFS_OP_READ);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    n = live_node(id);
    if (n == NULL || dst == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (offset >= n->size) {
        if (got != NULL) {
            *got = 0u;
        }
        return VDOG_SD_DRV_OK; /* EOF is a clean empty answer             */
    }
    take = want;
    if (offset + take > n->size) {
        take = (uint32_t)(n->size - offset);
    }
    memcpy(dst, n->data + offset, take);
    if (got != NULL) {
        *got = take;
    }
    return VDOG_SD_DRV_OK;
}

static int f_file_write(void *ctx, vdog_sd_file_id_t id, uint64_t offset,
                        const uint8_t *src, uint32_t len,
                        uint32_t *committed_out)
{
    ffs_node_t *n;
    uint32_t commit;
    int rc;

    (void)ctx;
    rc = scripted(FFS_OP_WRITE);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    n = live_node(id);
    if (n == NULL || (src == NULL && len != 0u)) {
        return VDOG_SD_DRV_STATE;
    }
    if (FFS_write_silent > 0 ||
        (FFS_write_silent_at != 0 &&
         FFS_calls[FFS_OP_WRITE] == (unsigned)FFS_write_silent_at)) {
        /* media-full SILENT face [1.4 R4-5]: OUT_OF_SPACE with the
         * committed_out sentinel untouched — the core must refuse to
         * guess (WRITE_UNKNOWN), never trust the size of the lie.       */
        FFS_write_silent_at = 0;
        return VDOG_SD_DRV_OUT_OF_SPACE;
    }
    if (len > FFS_max_write_len) {
        FFS_max_write_len = len; /* chunking / O(1)-memory assertion fuel */
    }
    commit = len;
    if (FFS_write_short >= 0) {
        commit = ((uint32_t)FFS_write_short < len) ? (uint32_t)FFS_write_short
                                                   : len;
        FFS_write_short = -1; /* one-shot face                             */
    } else if (FFS_write_short_at != 0 &&
               FFS_calls[FFS_OP_WRITE] == (unsigned)FFS_write_short_at) {
        uint32_t want = (uint32_t)(FFS_write_short_n < 0 ? 0
                                                         : FFS_write_short_n);
        commit = (want < len) ? want : len;
        FFS_write_short_at = 0; /* one-shot face                           */
    }
    if (offset + commit > FFS_FILE_CAP) {
        return VDOG_SD_DRV_OUT_OF_SPACE; /* medium bound, silent face     */
    }
    if (offset > n->size) {
        memset(n->data + n->size, 0, (size_t)(offset - n->size));
    }
    if (commit != 0u) {
        memcpy(n->data + offset, src, commit);
    }
    if (offset + commit > n->size) {
        n->size = (uint32_t)(offset + commit);
    }
    if (commit != len) {
        if (committed_out != NULL) {
            *committed_out = commit; /* TRUTHFUL short count (incl. 0)    */
        }
        return VDOG_SD_DRV_OUT_OF_SPACE;
    }
    if (committed_out != NULL) {
        *committed_out = len;
    }
    return VDOG_SD_DRV_OK;
}

static int f_file_size(void *ctx, vdog_sd_file_id_t id, uint64_t *out)
{
    ffs_node_t *n;
    int rc;

    (void)ctx;
    rc = scripted(FFS_OP_SIZE);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    n = live_node(id);
    if (n == NULL || out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    *out = n->size;
    return VDOG_SD_DRV_OK;
}

static int f_file_sync(void *ctx, vdog_sd_file_id_t id)
{
    ffs_node_t *n;
    int rc;

    (void)ctx;
    rc = scripted(FFS_OP_SYNC);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    n = live_node(id);
    if (n == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    n->synced = n->size;
    n->ever_flushed = 1u;
    /* [R4-F4] Script the clock to advance DURING the flush: after the Nth
     * successful sync commit, FFS_clock jumps once by FFS_clock_bump_us.
     * This is what tells a pre-flush clock sample apart from a completion
     * sample — a deadline judged before the flush never sees the jump. */
    if (FFS_clock_bump_at_sync > 0 &&
        (int)FFS_calls[FFS_OP_SYNC] == FFS_clock_bump_at_sync) {
        FFS_clock += FFS_clock_bump_us;
        FFS_clock_bump_at_sync = 0;
    }
    /* [R5-4] Steady flush cost: EVERY successful sync advances the clock
     * by this many microseconds (0 = off). This is what makes a cadence
     * ANCHOR bug observable: if the writer anchors "next due" on the pass
     * COMPLETION stamp instead of the pass START, the gap between sync
     * starts silently grows by the flush duration. */
    if (FFS_clock_bump_every_us != 0ull) {
        FFS_clock += FFS_clock_bump_every_us;
    }
    return VDOG_SD_DRV_OK;
}

static int f_file_truncate(void *ctx, vdog_sd_file_id_t id, uint64_t size)
{
    ffs_node_t *n;
    int rc;

    (void)ctx;
    rc = scripted(FFS_OP_TRUNC);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    n = live_node(id);
    if (n == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (size > FFS_FILE_CAP) {
        return VDOG_SD_DRV_OUT_OF_SPACE;
    }
    if (size > n->size) {
        memset(n->data + n->size, 0, (size_t)(size - n->size));
    }
    n->size = (uint32_t)size;
    /* [R1-L6] A truncate is NOT a durability event: real FatFs answers
     * f_truncate without landing anything. The shrink only becomes
     * visible-durable at the next f_sync/f_close — never claim it here. */
    return VDOG_SD_DRV_OK;
}

static int f_file_close(void *ctx, vdog_sd_file_id_t id)
{
    ffs_node_t *n;
    int rc;

    (void)ctx;
    rc = scripted(FFS_OP_CLOSE);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    n = live_node(id);
    if (n == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (n->open_count != 0u) {
        n->open_count--;
    }
    n->synced = n->size; /* f_close flushes dirty bytes                    */
    n->ever_flushed = 1u;
    return VDOG_SD_DRV_OK;
}

static int f_file_remove(void *ctx, const char *path)
{
    ffs_node_t *n;
    int rc;

    (void)ctx;
    rc = scripted(FFS_OP_REMOVE);
    log_rec(FFS_OP_REMOVE, path);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    n = node_at(path);
    if (n == NULL) {
        return VDOG_SD_DRV_NOT_FOUND;
    }
    if (is_open(n)) {
        FFS_open_file_violations++; /* structural B2 catch (never reached) */
        return VDOG_SD_DRV_DENIED;
    }
    if (n->is_dir) {
        unsigned i;
        size_t dl = strlen(n->path);
        for (i = 0u; i < FFS_MAX_NODES; ++i) {
            if (FFS_nodes[i].exists && &FFS_nodes[i] != n &&
                strlen(FFS_nodes[i].path) > dl &&
                path_ieq_n(FFS_nodes[i].path, n->path, dl) &&
                FFS_nodes[i].path[dl] == '/') {
                return VDOG_SD_DRV_DENIED; /* non-empty directory           */
            }
        }
    }
    memset(n, 0, sizeof(*n));
    return VDOG_SD_DRV_OK;
}

static int f_dir_make(void *ctx, const char *path)
{
    ffs_node_t *n;
    int rc;

    (void)ctx;
    rc = scripted(FFS_OP_MKDIR);
    log_rec(FFS_OP_MKDIR, path);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    if (path == NULL || path[0] != '/' || path[1] == '\0') {
        return VDOG_SD_DRV_STATE;
    }
    if (node_at(path) != NULL) {
        return VDOG_SD_DRV_EXISTS; /* never silently proceed past it      */
    }
    if (!parent_ok(path)) {
        return VDOG_SD_DRV_NOT_FOUND; /* NOT recursive [v2 B3]             */
    }
    n = free_slot();
    if (n == NULL) {
        return VDOG_SD_DRV_DENIED;
    }
    memset(n, 0, sizeof(*n));
    n->exists = 1u;
    n->is_dir = 1u;
    memcpy(n->path, path, strlen(path) + 1u);
    return VDOG_SD_DRV_OK;
}

static int f_file_rename(void *ctx, const char *path_old, const char *path_new)
{
    ffs_node_t *o;
    ffs_node_t *nn;
    int rc;

    (void)ctx;
    rc = scripted(FFS_OP_RENAME);
    log_rec(FFS_OP_RENAME, path_old);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    o = node_at(path_old);
    if (o == NULL) {
        return VDOG_SD_DRV_NOT_FOUND;
    }
    nn = node_at(path_new);
    if (nn != NULL) {
        return VDOG_SD_DRV_EXISTS; /* refuse an existing destination      */
    }
    if (is_open(o)) {
        FFS_open_file_violations++; /* structural B2 catch (never reached) */
        return VDOG_SD_DRV_DENIED;
    }
    if (!parent_ok(path_new)) {
        return VDOG_SD_DRV_NOT_FOUND;
    }
    memcpy(o->path, path_new, strlen(path_new) + 1u);
    return VDOG_SD_DRV_OK;
}

static void f_session_quiesce(void *ctx)
{
    (void)ctx;
    FFS_quiesce_calls++;
}

static const vdog_sd_driver_t s_fake_fs_driver = {
    NULL,
    f_probe,
    f_read_blocks,
    f_fs_mount,
    f_fs_unmount,
    f_card_deinit,
    f_file_open,
    f_file_read,
    f_file_write,
    f_file_size,
    f_file_sync,
    f_file_truncate,
    f_file_close,
    f_file_remove,
    f_session_quiesce,
    f_dir_make,
    f_file_rename,
};

const vdog_sd_driver_t *fake_fs_driver(void)
{
    return &s_fake_fs_driver;
}

static int now_impl(uint64_t *out_us)
{
    if (out_us == NULL) {
        return -1;
    }
    *out_us = FFS_clock;
    return 0;
}

int ffs_now_us(void *ctx, uint64_t *out_us)
{
    (void)ctx;
    FFS_now_calls++;
    if (FFS_now_fail_at != 0 && FFS_now_calls == (unsigned)FFS_now_fail_at) {
        return -1;
    }
    return now_impl(out_us);
}

int ffs_wclock_us(void *ctx, uint64_t *out_us)
{
    (void)ctx;
    FFS_wnow_calls++;
    if (FFS_wfail_at != 0 && FFS_wnow_calls == (unsigned)FFS_wfail_at) {
        return -1;
    }
    return now_impl(out_us);
}

/* ---- scenario + world control -------------------------------------------- */

static void bpb_fat32(uint8_t *sec, uint32_t tot_sec)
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
    sec[0] = 0xEBu;
    sec[1] = 0x3Cu;
    sec[2] = 0x90u;
    memcpy(sec + 3u, "MSDOS5.0", 8u);
    put16(sec + 11u, 512u);
    sec[13] = 8u;
    put16(sec + 14u, 32u);
    sec[16] = 2u;
    put32(sec + 28u, 0u);
    put32(sec + 32u, tot_sec);
    put32(sec + 36u, fat_sz);
    put32(sec + 44u, 2u);              /* BPB_RootClus32                    */
    sec[510] = 0x55u;
    sec[511] = 0xAAu;
}

void ffs_scenario_fat32(uint32_t total_sectors)
{
    s_present = 1u;
    s_total_sectors = total_sectors;
    s_fs_total = (uint64_t)total_sectors * 512ull;
    s_fs_free = s_fs_total - (s_fs_total / 4ull);
    bpb_fat32(s_lba0, total_sectors);
}

void ffs_reset(void)
{
    unsigned i;
    memset(FFS_nodes, 0, sizeof(FFS_nodes));
    memset(FFS_calls, 0, sizeof(FFS_calls));
    memset(FFS_fail_at, 0, sizeof(FFS_fail_at));
    memset(FFS_fail_rc, 0, sizeof(FFS_fail_rc));
    memset(FFS_fail_from, 0, sizeof(FFS_fail_from));
    memset(FFS_log, 0, sizeof(FFS_log));
    FFS_log_n = 0u;
    FFS_write_short = -1;
    FFS_write_short_at = 0;
    FFS_write_short_n = 0;
    FFS_write_silent = 0;
    FFS_write_silent_at = 0;
    FFS_quiesce_calls = 0;
    FFS_clock = 1000000ull;
    FFS_now_fail_at = 0;
    FFS_now_calls = 0u;
    FFS_wnow_calls = 0u;
    FFS_wfail_at = 0;
    FFS_clock_bump_at_sync = 0;
    FFS_clock_bump_us = 0ull;
    FFS_clock_bump_every_us = 0ull;
    FFS_open_file_violations = 0u;
    FFS_max_write_len = 0u;
    s_present = 0u;
    s_total_sectors = 0ull;
    s_fs_total = 0ull;
    s_fs_free = 0ull;
    memset(s_lba0, 0, sizeof(s_lba0));
    (void)i;
}

/* ---- seeding + inspection (test-side) ------------------------------------ */

ffs_node_t *ffs_find(const char *path)
{
    return node_at(path);
}

int ffs_seed_dir(const char *path)
{
    ffs_node_t *n = node_at(path);
    if (n != NULL) {
        return n->is_dir ? 0 : -1;
    }
    n = free_slot();
    if (n == NULL) {
        return -1;
    }
    memset(n, 0, sizeof(*n));
    n->exists = 1u;
    n->is_dir = 1u;
    memcpy(n->path, path, strlen(path) + 1u);
    return 0;
}

int ffs_seed_file(const char *path, const uint8_t *data, uint32_t len)
{
    ffs_node_t *n = node_at(path);
    if (n != NULL) {
        return -1;
    }
    if (!parent_ok(path) || len > FFS_FILE_CAP) {
        return -1;
    }
    n = free_slot();
    if (n == NULL) {
        return -1;
    }
    memset(n, 0, sizeof(*n));
    n->exists = 1u;
    memcpy(n->path, path, strlen(path) + 1u);
    if (len != 0u && data != NULL) {
        memcpy(n->data, data, len);
    }
    n->size = len;
    n->synced = len;
    n->ever_flushed = 1u;
    return 0;
}

int ffs_read_back(const char *path, uint8_t *out, uint32_t cap)
{
    ffs_node_t *n = node_at(path);
    if (n == NULL || n->is_dir) {
        return -1;
    }
    if (n->size > cap) {
        return -1;
    }
    memcpy(out, n->data, n->size);
    return (int)n->size;
}

unsigned ffs_node_count(void)
{
    unsigned i;
    unsigned n = 0u;
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists) {
            n++;
        }
    }
    return n;
}

unsigned ffs_call_count(ffs_op_t op)
{
    return (op < FFS_OP_COUNT) ? FFS_calls[op] : 0u;
}

void ffs_counters_snapshot(unsigned snap[FFS_OP_COUNT])
{
    memcpy(snap, FFS_calls, sizeof(FFS_calls));
}

int ffs_any_call_since(const unsigned snap[FFS_OP_COUNT])
{
    unsigned i;
    for (i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
        if (FFS_calls[i] != snap[i]) {
            return 1;
        }
    }
    return 0;
}

int ffs_log_find(ffs_op_t op, const char *path, unsigned from)
{
    unsigned i;
    for (i = from; i < FFS_log_n; ++i) {
        if (FFS_log[i].op == op && path_ieq(FFS_log[i].path, path)) {
            return (int)i;
        }
    }
    return -1;
}

int ffs_log_path_used(const char *path)
{
    unsigned i;
    for (i = 0u; i < FFS_log_n; ++i) {
        if (path_ieq(FFS_log[i].path, path)) {
            return 1;
        }
    }
    return 0;
}

void ffs_rebase_scripts(void)
{
    memset(FFS_calls, 0, sizeof(FFS_calls));
    FFS_now_calls = 0u;
    FFS_wnow_calls = 0u;
    FFS_clock_bump_at_sync = 0; /* the bump counts SYNC calls from HERE */
}

void ffs_power_loss(void)
{
    unsigned i;
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (!FFS_nodes[i].exists) {
            continue;
        }
        if (FFS_nodes[i].ever_flushed == 0u) {
            memset(&FFS_nodes[i], 0, sizeof(FFS_nodes[i])); /* never landed */
            continue;
        }
        FFS_nodes[i].size = FFS_nodes[i].synced; /* unflushed tail vanishes */
    }
}
