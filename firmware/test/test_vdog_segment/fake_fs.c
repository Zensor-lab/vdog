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

/* Stage 1.8 [H5]: the fs_capacity knobs (see fake_fs.h). All zero at rest,
 * and ffs_reset() zeroes them again so a posed verdict cannot leak.      */
uint8_t FFS_capacity_model;
uint8_t FFS_capacity_lie;
int FFS_capacity_fail;
uint64_t FFS_capacity_total;
uint64_t FFS_base_used_bytes;
uint8_t FFS_capacity_frozen;   /* [S1.8] every later ask replays the LAST pair
                                * the fake reported: the pose for "the card
                                * deleted my files and told me nothing was
                                * free" [H2]                                  */
uint8_t FFS_capacity_fail_after_remove; /* [R1-F3] the next SUCCESSFUL remove
                                         * arms FFS_capacity_fail = IO: the
                                         * credit read that FOLLOWS a delete
                                         * is the one that faults            */
unsigned FFS_capacity_calls;
uint32_t FFS_sec_per_clus;
/* [S1.7] salvage contract latches */
unsigned FFS_media_opens;      /* opens of video.mjpg or frames.jsonl        */
unsigned FFS_media_reads;      /* driver reads of those paths               */
unsigned FFS_dir_mutate_violations; /* rename/remove under an open dir      */
unsigned FFS_final_truncate_violations; /* truncate of a final media name   */
uint32_t FFS_max_write_len;
int FFS_reclaim_enabled;
/* [1.6 R2-3] See f_dir_read: the number of EXTRA (synthetic, regular-file)
 * entries the next enumeration hands out before it admits EOF. */
unsigned FFS_dir_extra;
unsigned FFS_dir_bad;
unsigned FFS_dir_tail_bad;
const char *FFS_dir_tail_bad_dir; /* NULL = any directory */
static uint32_t s_born; /* monotonic creation stamp for the [M6] recycler   */
#ifndef ESP_PLATFORM
/* The ONE host-only big-file arena (the §6.2 soak's journal). Compiled out
 * of the embedded test-app entirely: that build is a link qualification and
 * must stay inside the ESP32-S3 320 KB DRAM budget [M6]. */
const char *FFS_fail_path; /* [R5-6] when set, FFS_fail_at_path[op] fails
                            * ONLY the Nth call whose path holds this sub   */
int FFS_fail_at_path[FFS_OP_COUNT];
static int FFS_path_seen[FFS_OP_COUNT];
const char *FFS_count_path; /* [R5-7] when set, FFS_count_hits[op] counts
                             * calls whose path holds this substring       */
/* [R1-#10 / T-R2] The WHOLE-NAME twin of that ruler. `catalog.jsonl.old` and
 * `catalog.jsonl.old.intent` are two artifacts, and the substring ruler above
 * cannot tell an operation on one from an operation on the other - which is
 * precisely the 1.7 R6-9 lesson. A case that has to know WHICH artifact the
 * card was told to touch arms this one instead, and the product's names are
 * then separated by strcmp, exactly as the module separates them.          */
const char *FFS_count_path_exact;
unsigned FFS_count_hits[FFS_OP_COUNT];

static int ffs_path_gate(int op, const char *path)
{
    if (path == NULL) {
        return 0;
    }
    if (FFS_count_path != NULL && strstr(path, FFS_count_path) != NULL) {
        FFS_count_hits[op]++;
    }
    if (FFS_count_path_exact != NULL &&
        strcmp(path, FFS_count_path_exact) == 0) {
        FFS_count_hits[op]++; /* [T-R2] whole names only, never a prefix     */
    }
    if (FFS_fail_path != NULL && strstr(path, FFS_fail_path) != NULL) {
        FFS_path_seen[op]++;
        if (FFS_fail_at_path[op] == FFS_PATH_FAIL_ALL ||
            (FFS_fail_at_path[op] >= 0 &&
             FFS_path_seen[op] == FFS_fail_at_path[op])) {
            /* [S1.8 R6] FFS_PATH_FAIL_ALL: the card will not do this op on
             * this path AT ALL, which is a different question from "the Nth
             * one came back refused" - and the only way to refuse every
             * remove of a clip's tree while its deletion intent, under a
             * different path, still lands.                                  */
            return 1;
        }
    }
    return 0;
}

void ffs_path_arm(const char *fail_sub, int fail_at_open,
                  const char *count_sub)
{
    unsigned i;
    for (i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
        FFS_path_seen[i] = 0;
        FFS_count_hits[i] = 0u;
        FFS_fail_at_path[i] = -1;
    }
    FFS_fail_path = fail_sub;
    FFS_count_path = count_sub;
    FFS_count_path_exact = NULL; /* [T-R2] the two rulers are armed apart    */
    if (fail_sub != NULL && fail_at_open > 0) {
        FFS_fail_at_path[FFS_OP_OPEN] = fail_at_open;
    }
}

/* [T-R2] Arm the WHOLE-NAME counting ruler and nothing else: an op counts only
 * when its path IS this string. Passing NULL gives it back. The two rulers are
 * independent, and every existing case arms the substring one, so no case that
 * exists today moves.                                                        */
void ffs_path_arm_exact(const char *count_exact)
{
    unsigned i;

    for (i = 0u; i < (unsigned)FFS_OP_COUNT; ++i) {
        FFS_count_hits[i] = 0u;
    }
    FFS_count_path_exact = count_exact;
}

static uint8_t s_big_arena[2][FFS_BIG_CAP]; /* [R4-2]: a ground-truth
 * rebuild needs the live ledger AND its .tmp big at once           */
#else /* ESP_PLATFORM: the path-injection ruler is host-only; the
       * compile/link test-app keeps the hooks present and inert.        */
const char *FFS_count_path;
const char *FFS_count_path_exact; /* [T-R2] present and inert on the target  */
unsigned FFS_count_hits[FFS_OP_COUNT];

static int ffs_path_gate(int op, const char *path)
{
    (void)op;
    (void)path;
    return 0;
}

void ffs_path_arm(const char *fail_sub, int fail_at_open,
                  const char *count_sub)
{
    (void)fail_sub;
    (void)fail_at_open;
    (void)count_sub;
}

void ffs_path_arm_exact(const char *count_exact)
{
    (void)count_exact;
}
#endif

/* One node's bytes: the host-only big-file arena when promoted, the inline
 * data[] otherwise (so EVERY existing case behaves exactly as before).    */
static uint8_t *node_buf(const ffs_node_t *n)
{
    return (n->ext != NULL) ? n->ext : (uint8_t *)n->data;
}

#ifndef ESP_PLATFORM
/* [R4-2] a real card grows a file as far as the volume allows. The host
 * fake parks big files in a host-only arena; hand a node a FREE arena the
 * first time a write or truncate outgrows its inline data, exactly as
 * ffs_promote_big does for the pub helpers. The embedded test-app keeps
 * the frozen inline caps and fails closed [M6].                            */
static uint8_t try_grow(ffs_node_t *n, uint64_t need)
{
    unsigned a;
    unsigned i;

    if (n->ext != NULL || need > FFS_BIG_CAP) {
        return 0u; /* already big (and still too small) or past the arena    */
    }
    for (a = 0u; a < 2u; ++a) {
        uint8_t used = 0u;

        for (i = 0u; i < FFS_MAX_NODES; ++i) {
            if (FFS_nodes[i].exists &&
                FFS_nodes[i].ext == s_big_arena[a]) {
                used = 1u;
                break;
            }
        }
        if (used == 0u) {
            memcpy(s_big_arena[a], node_buf(n), n->size);
            n->ext = s_big_arena[a];
            n->ext_cap = FFS_BIG_CAP;
            return 1u;
        }
    }
    return 0u;
}
#else
static uint8_t try_grow(ffs_node_t *n, uint64_t need)
{
    (void)n;
    (void)need;
    return 0u;
}
#endif

static uint32_t node_cap(const ffs_node_t *n)
{
    return (n->ext != NULL) ? n->ext_cap : (uint32_t)FFS_FILE_CAP;
}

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
    size_t tlen = strlen(path);

    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists && FFS_nodes[i].plen == (uint16_t)tlen &&
            path_ieq(FFS_nodes[i].path, path)) {
            return &FFS_nodes[i];
        }
    }
    return NULL;
}

static ffs_node_t *free_slot(void)
{
    unsigned i;
    ffs_node_t *pick = NULL;

    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (!FFS_nodes[i].exists) {
            pick = &FFS_nodes[i];
            break;
        }
    }
    if (pick == NULL && FFS_reclaim_enabled != 0) {
        /* [M6] the OLDEST- Born node gives its slot back (a true age order,
         * so a file the test still needs — created moments ago — is never
         * the one recycled). Never an OPEN node, never an UNFLUSHED one
         * (a writer that forgot flush→close must still be caught
         * structurally), and never the big-file arena. */
        for (i = 0u; i < FFS_MAX_NODES; ++i) {
            if (!FFS_nodes[i].exists || FFS_nodes[i].open_count != 0u ||
                /* dirs carry no bytes: "unflushed" never applies to them  */
                (FFS_nodes[i].ever_flushed == 0u && !FFS_nodes[i].is_dir) ||
                FFS_nodes[i].ext != NULL || FFS_nodes[i].pinned) {
                continue;
            }
            if (pick == NULL || FFS_nodes[i].born < pick->born) {
                pick = &FFS_nodes[i];
            }
        }
    }
    if (pick == NULL) {
        return NULL;
    }
    memset(pick, 0, sizeof(*pick));
    pick->born = ++s_born;
    return pick;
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

/* [S1.7 R20-2] The exact-path post-swap watch (see fake_fs.h). Host-only
 * state: the xtensa test-app is a build-only qualification [M6] and every
 * static here is DRAM that link does not have, so the entries stay present
 * and inert there exactly as FFS_fail_at_path/FFS_count_hits do.         */
#ifndef ESP_PLATFORM
static char s_post_path[FFS_PATH_MAX]; /* "" = disarmed                    */
static unsigned s_post_writes;
static unsigned s_post_truncates;
static unsigned s_post_renames;
static uint32_t s_post_bytes_at_swap;
/* [R21-2] the file's CONTENTS at the instant the swap landed, not a length
 * remembered from then on: 8 KiB of host DRAM the xtensa link never pays,
 * and the caller compares the live driver read against it.               */
static uint8_t s_post_snap[FFS_FILE_CAP];
static uint32_t s_post_snap_len; /* 0 = no snapshot (no swap yet)          */
#endif

static void ffs_post_clear(void)
{
#ifndef ESP_PLATFORM
    unsigned i;

    for (i = 0u; i < (unsigned)FFS_PATH_MAX; ++i) {
        s_post_path[i] = '\0';
    }
    s_post_writes = 0u;
    s_post_truncates = 0u;
    s_post_renames = 0u;
    s_post_bytes_at_swap = 0u;
    s_post_snap_len = 0u;
#endif
}

void ffs_post_watch(const char *exact_path)
{
#ifndef ESP_PLATFORM
    const ffs_node_t *n;

    ffs_post_clear();
    if (exact_path == NULL) {
        return;
    }
    if (strlen(exact_path) >= (size_t)FFS_PATH_MAX) {
        return; /* refuse to watch a path the model cannot hold: the
                 * caller's "renames >= 1" pin then says so loudly        */
    }
    memcpy(s_post_path, exact_path, strlen(exact_path) + 1u);
    n = node_at(exact_path);
    s_post_bytes_at_swap = (n != NULL) ? n->size : 0u;
#else
    (void)exact_path;
#endif
}

/* [R21-3] one ACCEPTED mutation of the watched file, whatever its length.
 * The caller decides what a count means; my job is that a call the driver
 * said VDOG_OK to is never invisible, and that a write it refused but that
 * still moved bytes or pushed EOF out is not invisible either.           */
static void ffs_post_note_write(const char *path)
{
#ifndef ESP_PLATFORM
    if (s_post_path[0] == '\0' || strcmp(path, s_post_path) != 0) {
        return;
    }
    s_post_writes++;
#else
    (void)path;
#endif
}

static void ffs_post_note_truncate(const char *path)
{
#ifndef ESP_PLATFORM
    if (s_post_path[0] == '\0' || strcmp(path, s_post_path) != 0) {
        return;
    }
    s_post_truncates++;
#else
    (void)path;
#endif
}

/* The swap itself: a rename INTO the watched exact path. The window the
 * claim is about STARTS here — everything before it is the pass earning
 * the replacement, not writing behind it. The bytes are taken HERE, from
 * the node the driver is holding at that instant, because a length cached
 * afterwards answers for a file that has since been removed, renamed away
 * or rewritten in place.                                                 */
static void ffs_post_note_rename(const char *path_new, uint32_t bytes)
{
#ifndef ESP_PLATFORM
    const ffs_node_t *n;

    if (s_post_path[0] == '\0' || strcmp(path_new, s_post_path) != 0) {
        return;
    }
    s_post_renames++;
    s_post_writes = 0u;
    s_post_truncates = 0u;
    s_post_bytes_at_swap = bytes;
    s_post_snap_len = 0u;
    n = node_at(path_new);
    if (n != NULL && (uint64_t)n->size <= (uint64_t)FFS_FILE_CAP &&
        n->size == bytes) {
        memcpy(s_post_snap, node_buf(n), n->size);
        s_post_snap_len = n->size;
    }
#else
    (void)path_new;
    (void)bytes;
#endif
}

unsigned ffs_post_writes(void)
{
#ifndef ESP_PLATFORM
    return s_post_writes;
#else
    return 0u;
#endif
}

unsigned ffs_post_truncates(void)
{
#ifndef ESP_PLATFORM
    return s_post_truncates;
#else
    return 0u;
#endif
}

unsigned ffs_post_renames(void)
{
#ifndef ESP_PLATFORM
    return s_post_renames;
#else
    return 0u;
#endif
}

uint32_t ffs_post_bytes_at_swap(void)
{
#ifndef ESP_PLATFORM
    return s_post_bytes_at_swap;
#else
    return 0u;
#endif
}

uint32_t ffs_post_snap_len(void)
{
#ifndef ESP_PLATFORM
    return s_post_snap_len;
#else
    return 0u;
#endif
}

const uint8_t *ffs_post_snap_bytes(void)
{
#ifndef ESP_PLATFORM
    return (s_post_snap_len != 0u) ? s_post_snap : NULL;
#else
    return NULL;
#endif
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

/* [S1.7] Substring containment, case-insensitive (FAT volumes are). */
static int sub_ieq(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);
    size_t i;

    for (i = 0u; hay[i] != '\0'; ++i) {
        size_t k;
        int hit = 1;

        for (k = 0u; k < nl; ++k) {
            char a = hay[i + k];
            char b = needle[k];

            if (a >= 'A' && a <= 'Z') {
                a = (char)(a - 'A' + 'a');
            }
            if (b >= 'A' && b <= 'Z') {
                b = (char)(b - 'A' + 'a');
            }
            if (a == '\0' || a != b) {
                hit = 0;
                break;
            }
        }
        if (hit != 0) {
            return 1;
        }
    }
    return 0;
}

/* A media artifact path: video.mjpg* or frames.jsonl* (the salvage
 * zero-media-read contract is measured on these opens/reads only). */
static int is_media_path(const char *p)
{
    return (sub_ieq(p, "mjpg") || sub_ieq(p, "frames.jsonl")) ? 1 : 0;
}

/* The FINAL (immutable once published) media-tree names — truncating one
 * of these is a structural violation the core must never perform. */
static int is_final_name(const char *p)
{
    return (sub_ieq(p, "video.mjpg") || sub_ieq(p, "frames.jsonl") ||
            sub_ieq(p, "manifest.json") || sub_ieq(p, "active.json")) &&
           !sub_ieq(p, ".part")
               ? 1
               : 0;
}

/* [S1.7] Open-dir ledger mirror: is p == d or strictly UNDER d
 * (case-insensitive, element boundary required)? */
static int under_dir(const char *p, const char *d)
{
    size_t dl = strlen(d);

    if (path_ieq(p, d)) {
        return 1;
    }
    if (strlen(p) > dl && path_ieq_n(p, d, dl) && p[dl] == '/') {
        return 1;
    }
    return 0;
}

struct ffs_dir_slot {
    int used;
    uint32_t gen;
    char path[FFS_PATH_MAX];
    unsigned idx;
};
static struct ffs_dir_slot s_ffs_dirs[4];
/* [R4-F3] "the card refuses to put THIS listing down". The pinned IDF 6.1
 * f_closedir() leaves the DIR object exactly as it was unless it returns
 * FR_OK (ff.c), so a refusal is NOT a close: the same handle must stay
 * presentable and the close askable again. These knobs pose that at ONE
 * path, which is the only way a test can say WHICH listing the card
 * grumbled about: an ordinal arm cannot, and a pose that refuses an
 * arbitrary close measures whatever happened to be closed first.        */
char FFS_close_fail_dir[FFS_PATH_MAX];
char FFS_close_fail_dir2[FFS_PATH_MAX]; /* [S1.8 R7-#5] the second refusal  */
unsigned FFS_close_refusals_a; /* [S1.8 R7-#5] per-armed-dir refusal counts  */
unsigned FFS_close_refusals_b; /* [S1.8 R7-#5] ... for the two of them       */
uint8_t FFS_close_fail_once = 1u; /* 1 = refuse the first, 0 = keep refusing */
unsigned FFS_close_refusals;      /* how many closes this case was refused  */
unsigned FFS_close_calls_on_fail; /* close calls aimed at the armed path    */

static int open_dir_hit(const char *p)
{
    unsigned di;

    for (di = 0u; di < 4u; ++di) {
        if (s_ffs_dirs[di].used != 0 && under_dir(p, s_ffs_dirs[di].path)) {
            return 1;
        }
    }
    return 0;
}

static int f_file_open(void *ctx, const char *path, uint32_t opts,
                       vdog_sd_file_id_t *out)
{
    if (ffs_path_gate(FFS_OP_OPEN, path)) {
        return FFS_fail_rc[FFS_OP_OPEN];
    }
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
    if (is_media_path(path) != 0) {
        FFS_media_opens++; /* [S1.7] the zero-media-read healthy-boot gate   */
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
        n->born = ++s_born; /* [M6] age stamp for the recycler */
        memcpy(n->path, path, strlen(path) + 1u);
        n->plen = (uint16_t)strlen(path);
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
    if (ffs_path_gate(FFS_OP_READ, n->path)) {
        return FFS_fail_rc[FFS_OP_READ];
    }
    if (is_media_path(n->path) != 0) {
        FFS_media_reads++; /* [S1.7] zero-media-read healthy-boot gate       */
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
    memcpy(dst, node_buf(n) + offset, take);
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
    uint32_t before; /* the node's size as this write found it [R21-3]     */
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
    /* [S1.8] path ruler on the write too: "the card refused THIS write" is a
     * pose a case must be able to name. Refused before any byte is committed,
     * so the write-accounting rules above see no mutation [R21-3].         */
    if (ffs_path_gate(FFS_OP_WRITE, n->path)) {
        return FFS_fail_rc[FFS_OP_WRITE] != 0 ? FFS_fail_rc[FFS_OP_WRITE]
                                             : VDOG_SD_DRV_DENIED;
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
    if (offset + commit > node_cap(n) &&
        try_grow(n, offset + commit) == 0u) {
        return VDOG_SD_DRV_OUT_OF_SPACE; /* medium bound, silent face     */
    }
    if (offset > n->size) {
        memset(node_buf(n) + n->size, 0, (size_t)(offset - n->size));
    }
    before = n->size;
    if (commit != 0u) {
        memcpy(node_buf(n) + offset, src, commit);
    }
    if (offset + commit > n->size) {
        n->size = (uint32_t)(offset + commit);
    }
    /* [R21-3] what a write IS, from the driver's own answer. A call it
     * returns VDOG_OK for is a write, whatever its length — a zero-length
     * one is still a call that landed. A short write it refuses is not a
     * write, unless it really put bytes down or pushed EOF out: that
     * mutated the watched file, and a counter that only looks at a nonzero
     * committed payload misses exactly the zero-commit write beyond EOF.  */
    if (commit != len) {
        if (committed_out != NULL) {
            *committed_out = commit; /* TRUTHFUL short count (incl. 0)    */
        }
        if (commit != 0u || n->size != before) {
            ffs_post_note_write(n->path);
        }
        return VDOG_SD_DRV_OUT_OF_SPACE;
    }
    if (committed_out != NULL) {
        *committed_out = len;
    }
    ffs_post_note_write(n->path); /* [R20-2] accepted, so counted          */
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
    if (ffs_path_gate(FFS_OP_SYNC, n->path)) { /* [S1.8] */
        return FFS_fail_rc[FFS_OP_SYNC] != 0 ? FFS_fail_rc[FFS_OP_SYNC]
                                            : VDOG_SD_DRV_DENIED;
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
    if (is_final_name(n->path) != 0) {
        FFS_final_truncate_violations++; /* [S1.7] immutable-name truncate   */
        return VDOG_SD_DRV_DENIED;
    }
    if (open_dir_hit(n->path) != 0) { /* [S1.7 R8-5] mutation under a live
                                       * dir handle: the driver's ancestor
                                       * rule refuses it                    */
        FFS_dir_mutate_violations++;
        return VDOG_SD_DRV_DENIED;
    }
    if (size > node_cap(n) && try_grow(n, size) == 0u) {
        return VDOG_SD_DRV_OUT_OF_SPACE;
    }
    if (size > n->size) {
        memset(node_buf(n) + n->size, 0, (size_t)(size - n->size));
    }
    n->size = (uint32_t)size;
    ffs_post_note_truncate(n->path); /* [R20-2] a truncate of the watched
                                      * file is a mutation of it           */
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
    if (ffs_path_gate(FFS_OP_CLOSE, n->path)) { /* [S1.8] a failing CLOSE is
                                                 * a failing write [R2-12]   */
        return FFS_fail_rc[FFS_OP_CLOSE] != 0 ? FFS_fail_rc[FFS_OP_CLOSE]
                                             : VDOG_SD_DRV_DENIED;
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
    /* [S1.8] The same path ruler the other mutations answer to: a case that
     * asks "the card refused to remove THIS path" must be able to name the
     * path, not count its way to the fifth removal and hope. Inert unless
     * FFS_fail_path/FFS_count_path is armed, so no existing case moves.    */
    if (ffs_path_gate(FFS_OP_REMOVE, path)) {
        return FFS_fail_rc[FFS_OP_REMOVE] != 0 ? FFS_fail_rc[FFS_OP_REMOVE]
                                               : VDOG_SD_DRV_DENIED;
    }
    n = node_at(path);
    if (n == NULL) {
        return VDOG_SD_DRV_NOT_FOUND;
    }
    if (open_dir_hit(path) != 0) {
        FFS_dir_mutate_violations++; /* [S1.7] mutate under an open dir      */
        return VDOG_SD_DRV_DENIED;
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
    /* [R1-F3] "the card took the bytes and THEN refused to say so": arm the
     * volume refusal at the instant a removal succeeds, so the credit read
     * that FOLLOWS the delete is the one that comes back a fault. Inert
     * unless a case arms it, and one-shot by nature (the run is over the
     * moment the credit read refuses).                                      */
    if (FFS_capacity_fail_after_remove != 0u) {
        FFS_capacity_fail = VDOG_SD_DRV_IO;
    }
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
    n->born = ++s_born; /* [M6] age stamp for the recycler */
    n->is_dir = 1u;
    memcpy(n->path, path, strlen(path) + 1u);
    n->plen = (uint16_t)strlen(path);
    return VDOG_SD_DRV_OK;
}

static int f_file_rename(void *ctx, const char *path_old, const char *path_new)
{
    ffs_node_t *o;
    ffs_node_t *nn;
    int rc;
    unsigned i;
    size_t ol;

    (void)ctx;
    rc = scripted(FFS_OP_RENAME);
    log_rec(FFS_OP_RENAME, path_old);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    if (ffs_path_gate(FFS_OP_RENAME, path_old)) { /* [R7-1] path-scoped    */
        return FFS_fail_rc[FFS_OP_RENAME] != 0 ? FFS_fail_rc[FFS_OP_RENAME]
                                               : VDOG_SD_DRV_IO;
    }
    o = node_at(path_old);
    if (o == NULL) {
        return VDOG_SD_DRV_NOT_FOUND;
    }
    if (open_dir_hit(path_old) != 0 || open_dir_hit(path_new) != 0) {
        FFS_dir_mutate_violations++; /* [S1.7] mutate under an open dir      */
        return VDOG_SD_DRV_DENIED;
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
    ol = strlen(path_old);
    if (o->is_dir) {
        /* [S1.7] DIRECTORY rename: the whole subtree moves, exactly like a
         * FAT same-parent rename. EVERY precondition is checked BEFORE any
         * path is rewritten — a partial relocation would orphan a clip.    */
        if (open_dir_hit(path_old) == 0) { /* (already refused above)        */
            for (i = 0u; i < FFS_MAX_NODES; ++i) {
                ffs_node_t *d = &FFS_nodes[i];

                if (!d->exists || d == o || strlen(d->path) <= ol ||
                    !path_ieq_n(d->path, path_old, ol) ||
                    d->path[ol] != '/') {
                    continue;
                }
                if (d->open_count != 0u) {
                    FFS_open_file_violations++;
                    return VDOG_SD_DRV_DENIED;
                }
                if (strlen(d->path) - ol + strlen(path_new) >=
                    (size_t)FFS_PATH_MAX) {
                    return VDOG_SD_DRV_DENIED; /* would not fit: all-or-none */
                }
            }
        }
        for (i = 0u; i < FFS_MAX_NODES; ++i) {
            ffs_node_t *d = &FFS_nodes[i];
            char tmp[FFS_PATH_MAX];
            size_t nl = strlen(path_new);

            if (!d->exists) {
                continue;
            }
            if (d == o) {
                memcpy(d->path, path_new, nl + 1u);
                d->plen = (uint16_t)nl;
                continue;
            }
            /* [perf] cheapest test FIRST: one byte at the boundary kills
             * every unrelated path before the prefix compare.               */
            if (d->plen <= ol || d->path[ol] != '/' ||
                !path_ieq_n(d->path, path_old, ol)) {
                continue;
            }
            memcpy(tmp, path_new, nl);
            memcpy(tmp + nl, d->path + ol, strlen(d->path) - ol + 1u);
            memcpy(d->path, tmp, nl + (strlen(d->path) - ol) + 1u);
            d->plen = (uint16_t)strlen(d->path); /* [perf] keep it in sync   */
        }
        return VDOG_SD_DRV_OK;
    }
    memcpy(o->path, path_new, strlen(path_new) + 1u);
    o->plen = (uint16_t)strlen(path_new);
    ffs_post_note_rename(path_new, o->size); /* [R20-2] a rename INTO the
                                              * watched path IS the swap:
                                              * the window starts here     */
    return VDOG_SD_DRV_OK;
}

/* ---- stage 1.6 driver entries: enumeration/probe (this plan D2) --------
 * Over the SAME node table the file ops use. ids follow the model's
 * (slot+1, generation) idiom. "." / ".." never exist as nodes; overlong
 * names are skipped + counted; EOF is repeatable. */

#define FFS_DIR_ID_MAKE(slot, gen)                                           \
    (((uint32_t)(gen) << 8) | ((uint32_t)(slot) + 1u))
#define FFS_DIR_ID_SLOT(id) ((int)((((uint32_t)(id)) & 0xFFu) - 1u))
#define FFS_DIR_ID_GEN(id) ((uint32_t)(((uint32_t)(id)) >> 8))

/* s_ffs_dirs moved up with the [S1.7] open-dir latches (single home). */

static int f_dir_open(void *ctx, const char *path, vdog_sd_dir_id_t *out_id)
{
    ffs_node_t *n;
    unsigned i;
    int rc;

    (void)ctx;
    rc = scripted(FFS_OP_DIR_OPEN);
    log_rec(FFS_OP_DIR_OPEN, path);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    if (path == NULL || out_id == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    n = node_at(path);
    if (n == NULL || !n->is_dir) {
        return VDOG_SD_DRV_NOT_FOUND; /* missing OR a regular file [H1]     */
    }
    for (i = 0u; i < 4u; ++i) {
        if (!s_ffs_dirs[i].used) {
            break;
        }
    }
    if (i == 4u) {
        return VDOG_SD_DRV_DENIED; /* table full: bounded, no leak          */
    }
    s_ffs_dirs[i].used = 1;
    s_ffs_dirs[i].gen += 1u;
    s_ffs_dirs[i].idx = 0u;
    memcpy(s_ffs_dirs[i].path, path, strlen(path) + 1u);
    *out_id = FFS_DIR_ID_MAKE(i, s_ffs_dirs[i].gen);
    return VDOG_SD_DRV_OK;
}

static int f_dir_read(void *ctx, vdog_sd_dir_id_t id,
                      vdog_sd_dirent_t *out_entry, uint8_t *out_found)
{
    int slot;
    const char *dir;
    size_t dl;
    unsigned seen = 0u;
    unsigned i;
    int rc;

    (void)ctx;
    rc = scripted(FFS_OP_DIR_READ);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    if (out_entry == NULL || out_found == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    slot = FFS_DIR_ID_SLOT(id);
    if (slot < 0 || slot >= 4 || !s_ffs_dirs[slot].used ||
        s_ffs_dirs[slot].gen != FFS_DIR_ID_GEN(id)) {
        return VDOG_SD_DRV_STATE;
    }
    /* [1.6 R3-3] THE FILTERED-ENTRY FACE. An entry the core refuses internally
     * (a name the volume could not represent, [R1-14]) is never handed to the
     * caller — but the card was still walked for it, and a hostile card can
     * bury a scan in such names. The ONLY way to price the RAW work a bounded
     * scan really did is to let the driver yield them: they count into
     * vdog_sd_stats_t.dir_entries and dir_bad_names and surface as nothing. */
    if (FFS_dir_bad != 0u) {
        FFS_dir_bad--;
        memset(out_entry, 0, sizeof(*out_entry));
        strcpy(out_entry->name, "zz-filtered");
        out_entry->is_dir = 0u;
        out_entry->overlong = 1u;
        *out_found = 1u;
        return VDOG_SD_DRV_OK;
    }
    /* [1.6 R2-3] THE HOSTILE-CARD FACE. The node table caps a real world far
     * below the catalog's seed budget, so the ONLY way to price the budget
     * path is to let an enumeration hand out entries the table does not
     * hold: FFS_dir_extra many synthetic REGULAR FILES (they must be counted
     * too — the budget is about WORK, not about useful claims). */
    if (FFS_dir_extra != 0u) {
        FFS_dir_extra--;
        memset(out_entry, 0, sizeof(*out_entry));
        strcpy(out_entry->name, "zz-pad");
        out_entry->is_dir = 0u;
        *out_found = 1u;
        return VDOG_SD_DRV_OK;
    }
    dir = s_ffs_dirs[slot].path;
    dl = strcmp(dir, "/") == 0 ? 0u : strlen(dir);
    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        const char *nm;
        size_t nl;
        size_t k;

        if (!FFS_nodes[i].exists) {
            continue;
        }
        nm = FFS_nodes[i].path;
        if (dl == 0u) {
            if (nm[0] != '/' || nm[1] == '\0') {
                continue;
            }
        } else {
            /* [perf] one byte at the boundary, then the prefix compare.     */
            if (FFS_nodes[i].plen <= dl + 1u) {
                continue;
            }
            if (nm[dl] != '/' || nm[dl + 1u] == '\0' ||
                !path_ieq_n(nm, dir, dl)) {
                continue;
            }
        }
        nl = strlen(nm + dl + 1u);
        for (k = 0u; k < nl; ++k) {
            if (nm[dl + 1u + k] == '/') {
                break; /* deeper descendant: not a direct child             */
            }
        }
        if (k < nl) {
            continue;
        }
        if (seen < s_ffs_dirs[slot].idx) {
            seen++;
            continue; /* already yielded                                     */
        }
        seen++;
        if (nl == 0u || (nl == 1u && nm[dl + 1u] == '.') ||
            (nl == 2u && nm[dl + 1u] == '.' && nm[dl + 2u] == '.')) {
            continue; /* never present anyway                                */
        }
        if (nl >= VDOG_SD_NAME_MAX) {
            continue; /* overlong: skipped, NEVER truncated [M4]            */
        }
        memcpy(out_entry->name, nm + dl + 1u, nl + 1u);
        out_entry->is_dir = FFS_nodes[i].is_dir ? 1u : 0u;
        out_entry->size = FFS_nodes[i].is_dir ? 0ull : FFS_nodes[i].size;
        s_ffs_dirs[slot].idx = seen;
        *out_found = 1u;
        return VDOG_SD_DRV_OK;
    }
    /* [1.6 R4-2] THE FILTERED SUFFIX: yielded only AFTER this directory's
     * real listing is exhausted — the dir_read call that ANSWERS EOF then
     * spends its whole internal scan on names the core filters away, which
     * is the run a scan that charges only after a delivered entry would
     * never bill. [R9-5] FFS_dir_tail_bad_dir scopes the suffix to ONE
     * directory so a test can price the listing it means to price.        */
    if (FFS_dir_tail_bad != 0u &&
        (FFS_dir_tail_bad_dir == NULL ||
         strcmp((strrchr(dir, '/') != NULL) ? strrchr(dir, '/') + 1 : dir,
                FFS_dir_tail_bad_dir) == 0)) {
        FFS_dir_tail_bad--;
        memset(out_entry, 0, sizeof(*out_entry));
        strcpy(out_entry->name, "zz-suffix");
        out_entry->is_dir = 0u;
        out_entry->overlong = 1u;
        *out_found = 1u;
        return VDOG_SD_DRV_OK;
    }
    *out_found = 0u; /* repeatable EOF                                       */
    return VDOG_SD_DRV_OK;
}

static int f_dir_close(void *ctx, vdog_sd_dir_id_t id)
{
    int slot;
    int rc;

    (void)ctx;
    rc = scripted(FFS_OP_DIR_CLOSE);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    slot = FFS_DIR_ID_SLOT(id);
    if (slot < 0 || slot >= 4 || !s_ffs_dirs[slot].used ||
        s_ffs_dirs[slot].gen != FFS_DIR_ID_GEN(id)) {
        return VDOG_SD_DRV_STATE;
    }
    if ((FFS_close_fail_dir[0] != '\0' &&
         strcmp(s_ffs_dirs[slot].path, FFS_close_fail_dir) == 0) ||
        (FFS_close_fail_dir2[0] != '\0' &&
         strcmp(s_ffs_dirs[slot].path, FFS_close_fail_dir2) == 0)) {
        /* [S1.8 R7-#5] either armed directory answers the refusal; the one
         * that matched is the one a _once arming retires.                   */
        FFS_close_calls_on_fail++;
        if (FFS_close_fail_dir[0] != '\0' &&
            strcmp(s_ffs_dirs[slot].path, FFS_close_fail_dir) == 0) {
            FFS_close_refusals_a++; /* which armed dir said no: the case has
                                     * to be able to show both of them did   */
        } else {
            FFS_close_refusals_b++;
        }
        if (FFS_close_fail_once != 0u) {
            if (FFS_close_fail_dir[0] != '\0' &&
                strcmp(s_ffs_dirs[slot].path, FFS_close_fail_dir) == 0) {
                FFS_close_fail_dir[0] = '\0'; /* the retry is a clean ask   */
            } else {
                FFS_close_fail_dir2[0] = '\0'; /* the retry is a clean ask  */
            }
        }
        FFS_close_refusals++;
        return VDOG_SD_DRV_DENIED; /* the slot, its generation and its read
                                    * position all stay: nothing was closed */
    }
    s_ffs_dirs[slot].used = 0;
    s_ffs_dirs[slot].gen += 1u;
    return VDOG_SD_DRV_OK;
}

/* [R2-F4] A door probed "while a pass is inside the pruner" is only a
 * measurement if the pass is PROVABLY inside. When armed, the next stat from
 * THE ARMED PASS'S OWN THREAD parks HERE - the caller is then holding
 * s_pru_busy, so the test's door probes afterwards are not a race with a
 * pass that may already have finished - and stays parked until the test
 * opens the gate. ONE shot per arming: the pass's own later stats run free.
 * FFS_stat_gate_is_target is what keeps this from becoming a trap: without a
 * thread filter the test's OWN probe stat could consume the park, and since
 * only another thread can open the gate, that probe would spin forever.
 * With the filter, a pass that never reached the driver leaves the park
 * unconsumed and the case answers its own visible RED
 * ("the pass really reached the driver") instead of livelocking the suite. */
volatile unsigned FFS_stat_gate_arm;
volatile unsigned FFS_stat_gate_hit;
unsigned (*FFS_stat_gate_is_target)(void);

/* [R4-F7] WHICH stat is the boundary. [R2-F4]'s filter says WHOSE stat (the
 * armed pass's own thread); this says WHICH ask: when non-NULL the park
 * belongs only to a stat of a path containing these bytes. Without it a test
 * that means to freeze the pass at T2's destination stat is frozen at T0's
 * first stat instead - and a lease or writer probe taken at T0 answers for
 * the wrong moment, which is the gap Round 4 named. NULL keeps [R2-F4].    */
const char *FFS_stat_gate_substr;
/* [R5-#6] See the header: N matching stats run free, the next one parks. */
volatile unsigned FFS_stat_gate_skip;
volatile unsigned FFS_stat_gate_seen;

static int f_file_stat(void *ctx, const char *path, vdog_sd_stat_t *out)
{
    ffs_node_t *n;
    int rc;

    (void)ctx;
    if (__atomic_load_n(&FFS_stat_gate_arm, __ATOMIC_ACQUIRE) != 0u &&
        __atomic_load_n(&FFS_stat_gate_hit, __ATOMIC_ACQUIRE) == 0u &&
        (FFS_stat_gate_is_target == NULL || FFS_stat_gate_is_target()) &&
        (FFS_stat_gate_substr == NULL ||
         strstr(path, FFS_stat_gate_substr) != NULL) &&
        (__atomic_load_n(&FFS_stat_gate_seen, __ATOMIC_RELAXED) >=
         __atomic_load_n(&FFS_stat_gate_skip, __ATOMIC_RELAXED))) {
        __atomic_store_n(&FFS_stat_gate_hit, 1u, __ATOMIC_RELEASE);
        while (__atomic_load_n(&FFS_stat_gate_arm, __ATOMIC_ACQUIRE) != 0u) {
        }
    } else if (__atomic_load_n(&FFS_stat_gate_arm, __ATOMIC_ACQUIRE) != 0u &&
               __atomic_load_n(&FFS_stat_gate_hit, __ATOMIC_ACQUIRE) == 0u &&
               (FFS_stat_gate_is_target == NULL ||
                FFS_stat_gate_is_target()) &&
               (FFS_stat_gate_substr == NULL ||
                strstr(path, FFS_stat_gate_substr) != NULL)) {
        /* [R5-#6] A matching stat that the case chose to let through: counted,
         * not parked, so the ordinal the case pinned means what it says.   */
        (void)__atomic_add_fetch(&FFS_stat_gate_seen, 1u, __ATOMIC_RELAXED);
    }
    rc = scripted(FFS_OP_STAT);
    log_rec(FFS_OP_STAT, path);
    if (rc != VDOG_SD_DRV_OK) {
        return rc;
    }
    if (out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    n = node_at(path);
    if (n == NULL) {
        out->exists = 0u; /* a MISS is a successful probe                    */
        out->is_dir = 0u;
        out->size = 0ull;
        return VDOG_SD_DRV_OK;
    }
    out->exists = 1u;
    out->is_dir = n->is_dir ? 1u : 0u;
    out->size = n->is_dir ? 0ull : n->size;
    return VDOG_SD_DRV_OK;
}

static void f_session_quiesce(void *ctx)
{
    (void)ctx;
    FFS_quiesce_calls++;
}

/* ---- Stage 1.8 [H5]: the OPTIONAL volume re-read ------------------------
 * OFF by default: with FFS_capacity_model == 0 the fake answers exactly the
 * pair f_fs_mount reported, so every case that exists today sees the bytes
 * it has always seen and the new vtable entry changes nothing. With the
 * model ON, free is COMPUTED: the volume minus FFS_base_used_bytes (what the
 * filesystem itself holds, a figure the case sets) minus one allocation per
 * live node rounded to the card's own 4,096-byte cluster. No synthetic
 * "/<root>.reserved" file is invented to hold the difference — the fake
 * simply reports what it would report, and that is the figure the pruner is
 * allowed to believe.                                                     */
static uint64_t capacity_used_bytes(void)
{
    uint64_t used = FFS_base_used_bytes;
    uint32_t spc = (FFS_sec_per_clus != 0u) ? FFS_sec_per_clus : 8u;
    uint64_t unit = (uint64_t)spc * 512ull;
    unsigned i;

    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        const ffs_node_t *n = &FFS_nodes[i];
        uint64_t bytes;

        if (n->exists == 0u) {
            continue;
        }
        /* A directory costs one allocation of its own — the same rule the
         * pruner prices a clip directory by (§4.3 [H3]), so the fake cannot
         * report a card with more room than the books claim.               */
        bytes = (n->is_dir != 0u) ? unit : (uint64_t)n->size;
        used += ((bytes / unit) + (((bytes % unit) != 0ull) ? 1ull : 0ull))
                * unit;
    }
    return used;
}

static uint64_t s_cap_total_last; /* what the fake last reported [S1.8]     */
static uint64_t s_cap_free_last;

static int f_fs_capacity(void *ctx, vdog_sd_fs_info_t *out)
{
    uint64_t total;
    uint64_t used;

    (void)ctx;
    FFS_capacity_calls++;
    if (out == NULL) {
        return VDOG_SD_DRV_STATE;
    }
    if (FFS_capacity_frozen != 0u) {
        out->fs_hint = VDOG_SD_FS_FAT32;
        out->total_bytes = s_cap_total_last;
        out->free_bytes = s_cap_free_last;
        return VDOG_SD_DRV_OK;
    }
    if (FFS_capacity_fail != 0) { /* a posed driver verdict, fatal or not   */
        return FFS_capacity_fail;
    }
    out->fs_hint = VDOG_SD_FS_FAT32;
    total = (FFS_capacity_total != 0ull) ? FFS_capacity_total : s_fs_total;
    out->total_bytes = total;
    if (FFS_capacity_lie != 0u) {
        /* the card claiming MORE free than it has bytes: the core must
         * refuse the pair and leave its snapshot exactly as it was        */
        out->free_bytes = total + 1ull;
        return VDOG_SD_DRV_OK;
    }
    if (FFS_capacity_model == 0u) {
        out->total_bytes = s_fs_total;
        out->free_bytes = s_fs_free;
        return VDOG_SD_DRV_OK;
    }
    used = capacity_used_bytes();
    out->free_bytes = (total > used) ? (total - used) : 0ull;
    s_cap_total_last = out->total_bytes;
    s_cap_free_last = out->free_bytes;
    return VDOG_SD_DRV_OK;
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
    /* stage 1.6 (this plan D2): enumeration/probe entries */
    f_dir_open,
    f_dir_read,
    f_dir_close,
    f_file_stat,
    /* stage 1.8 (plan 1.8 §6.1): optional volume re-read */
    f_fs_capacity,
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
    uint32_t spc = (FFS_sec_per_clus != 0u) ? FFS_sec_per_clus : 8u;
    unsigned pass;

    for (pass = 0u; pass < 8u; ++pass) {
        const uint64_t data = (uint64_t)tot_sec - 32ull - (2ull * fat_sz);
        const uint64_t clusters = data / (uint64_t)spc;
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
    sec[13] = (uint8_t)spc; /* [1.8] the allocation unit a case poses       */
    put32(sec + 28u, 0u);
    put32(sec + 32u, tot_sec);
    put32(sec + 36u, fat_sz);
    put32(sec + 44u, 2u);              /* BPB_RootClus32                    */
    sec[510] = 0x55u;
    sec[511] = 0xAAu;
}

/* Stage 1.8: pose the volume pair directly (the static path). A case that
 * wants the fake to COMPUTE free from what is on the card sets
 * FFS_capacity_model instead. */
void ffs_set_capacity(uint64_t total_bytes, uint64_t free_bytes)
{
    s_fs_total = total_bytes;
    s_fs_free = free_bytes;
}

void ffs_scenario_fat32(uint32_t total_sectors)
{
    s_present = 1u;
    s_total_sectors = total_sectors;
    s_fs_total = (uint64_t)total_sectors * 512ull;
    s_fs_free = s_fs_total - (s_fs_total / 4ull);
    bpb_fat32(s_lba0, total_sectors);
}

void ffs_scenario_corrupt(uint32_t total_sectors)
{
    /* No valid boot sector signature: the real vdog_sd mount
     * classification must refuse with CORRUPT, zero writes. */
    s_present = 1u;
    s_total_sectors = total_sectors;
    s_fs_total = (uint64_t)total_sectors * 512ull;
    s_fs_free = s_fs_total - (s_fs_total / 4ull);
    memset(s_lba0, 0, sizeof(s_lba0));
}

void ffs_reset(void)
{
    unsigned i;
    ffs_post_clear(); /* [R20-2] the watch never leaks into the next case  */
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
    FFS_media_opens = 0u;
    FFS_media_reads = 0u;
    FFS_stat_gate_arm = 0u; /* [R2-F4] a stale arm must never haunt the next */
    FFS_stat_gate_hit = 0u; /* case: the gate belongs to the arming case    */
    FFS_stat_gate_is_target = NULL;
    FFS_stat_gate_substr = NULL; /* [R4-F7] belongs to the arming case       */
    FFS_stat_gate_skip = 0u;     /* [R5-#6] and its ordinal with it          */
    FFS_stat_gate_seen = 0u;
    FFS_dir_mutate_violations = 0u;
    FFS_final_truncate_violations = 0u;
    FFS_max_write_len = 0u;
    FFS_reclaim_enabled = 0;
    FFS_dir_extra = 0u;
    FFS_dir_bad = 0u;
    FFS_dir_tail_bad = 0u;
    FFS_dir_tail_bad_dir = NULL;
    FFS_close_fail_dir[0] = '\0'; /* [R4-F3] belongs to the arming case     */
    FFS_close_fail_dir2[0] = '\0'; /* [S1.8 R7-#5] its sibling, likewise     */
    FFS_close_refusals_a = 0u; /* [S1.8 R7-#5] the two counts, likewise      */
    FFS_close_refusals_b = 0u; /* [S1.8 R7-#5] ... belong to the arming case */
    FFS_close_fail_once = 1u;
    FFS_close_refusals = 0u;
    FFS_close_calls_on_fail = 0u;
    s_born = 0u; /* [M6] aging restarts with the world                      */
    memset(s_ffs_dirs, 0, sizeof(s_ffs_dirs)); /* 1.6: no enumeration leak */
    s_present = 0u;
    s_total_sectors = 0ull;
    s_fs_total = 0ull;
    s_fs_free = 0ull;
    FFS_capacity_model = 0u;   /* [1.8] the fake is static unless a case    */
    FFS_capacity_frozen = 0u;  /* [S1.8] see f_fs_capacity                  */
    s_cap_total_last = 0ull;
    s_cap_free_last = 0ull;
    FFS_capacity_lie = 0u;     /*   asks for the computed figure; nothing   */
    FFS_capacity_fail = 0;     /*   leaks a posed verdict into the next     */
    FFS_capacity_fail_after_remove = 0u; /* [R1-F3] see f_file_remove        */
    FFS_capacity_total = 0ull; /*   case                                    */
    FFS_base_used_bytes = 0ull;
    FFS_capacity_calls = 0u;
    FFS_sec_per_clus = 0u;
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
        if (n->is_dir && n->open_count == 0u) {
            return 0;
        }
        if (n->open_count != 0u) {
            return -1; /* never re-shape a file the code under test holds  */
        }
        memset(n, 0, sizeof(*n)); /* a leftover regular file: replace it    */
    }
    n = free_slot();
    if (n == NULL) {
        return -1;
    }
    memset(n, 0, sizeof(*n));
    n->exists = 1u;
    n->born = ++s_born; /* [M6] age stamp for the recycler */
    n->is_dir = 1u;
    memcpy(n->path, path, strlen(path) + 1u);
    n->plen = (uint16_t)strlen(path);
    return 0;
}

/* Promotes a file's bytes to the ONE host-only big arena so the §6.2 soak
 * can grow a journal far past FFS_FILE_CAP without putting 256 KB into the
 * embedded (build-only) test image's DRAM budget [M6]. Promoted nodes are
 * never recycled, and only one node may hold the arena at a time. */
int ffs_promote_big(const char *path)
{
    ffs_node_t *n = node_at(path);
    unsigned i;

    if (n == NULL || n->is_dir) {
        return -1;
    }
#ifdef ESP_PLATFORM
    (void)i;
    return -1; /* the embedded test-app has no room for an arena [M6]      */
#else
    if (n->ext != NULL) {
        return 0; /* already promoted                                        */
    }
    {
        uint8_t *free_arena = NULL;
        unsigned a;

        for (a = 0u; a < 2u && free_arena == NULL; ++a) {
            uint8_t used = 0u;

            for (i = 0u; i < FFS_MAX_NODES; ++i) {
                if (FFS_nodes[i].exists && FFS_nodes[i].ext == s_big_arena[a]) {
                    used = 1u;
                    break;
                }
            }
            if (used == 0u) {
                free_arena = s_big_arena[a];
            }
        }
        if (free_arena == NULL) {
            return -2; /* both arenas are taken                             */
        }
        if (n->size > FFS_BIG_CAP) {
            return -1;
        }
        memcpy(free_arena, node_buf(n), n->size);
        n->ext = free_arena;
    }
    n->ext_cap = FFS_BIG_CAP;
    return 0;
#endif
}

int ffs_seed_tailed(const char *path, const uint8_t *head, uint32_t head_len,
                    uint8_t fill, uint32_t fill_len, const uint8_t *tail,
                    uint32_t tail_len)
{
    uint32_t len = head_len + fill_len + tail_len;
    ffs_node_t *n = node_at(path);

    if (n != NULL) {
        if (n->open_count != 0u) {
            return -1; /* a file the code under test holds stays off limits */
        }
        memset(n, 0, sizeof(*n));
    } else {
        if (!parent_ok(path)) {
            return -1;
        }
        n = free_slot();
        if (n == NULL) {
            return -1;
        }
        memset(n, 0, sizeof(*n));
    }
    n->exists = 1u;
    n->born = ++s_born;
    memcpy(n->path, path, strlen(path) + 1u);
    n->plen = (uint16_t)strlen(path);
    if (len > FFS_FILE_CAP && ffs_promote_big(path) != 0) {
        memset(n, 0, sizeof(*n));
        return -1; /* embedded target: no arena, fail CLOSED [M6]           */
    }
    if (head_len != 0u && head != NULL) {
        memcpy(node_buf(n), head, head_len);
    }
    if (fill_len != 0u) {
        memset(node_buf(n) + head_len, fill, fill_len);
    }
    if (tail_len != 0u && tail != NULL) {
        memcpy(node_buf(n) + head_len + fill_len, tail, tail_len);
    }
    n->size = len;
    n->synced = len;
    n->ever_flushed = 1u;
    return 0;
}

int ffs_seed_file(const char *path, const uint8_t *data, uint32_t len)
{
    ffs_node_t *n = node_at(path);
    if (n != NULL) {
        return -1;
    }
    if (!parent_ok(path)) {
        return -1;
    }
    n = free_slot();
    if (n == NULL) {
        return -1;
    }
    memset(n, 0, sizeof(*n));
    n->exists = 1u;
    n->born = ++s_born; /* [M6] age stamp for the recycler */
    memcpy(n->path, path, strlen(path) + 1u);
    n->plen = (uint16_t)strlen(path);
    if (len > FFS_FILE_CAP) {
        /* A test needs a file bigger than the inline data[] (the [H2]
         * manifest-size ceiling, the §6.2 soak journal): take the ONE
         * host-only arena. On the embedded target this fails closed, so
         * no test silently depends on it [M6].                            */
        if (ffs_promote_big(path) != 0) {
            memset(n, 0, sizeof(*n));
            return -1;
        }
    }
    if (len != 0u && data != NULL) {
        memcpy(node_buf(n), data, len);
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
    memcpy(out, node_buf(n), n->size);
    return (int)n->size;
}

int ffs_read_via_driver(const char *path, uint8_t *out, uint32_t cap)
{
    const vdog_sd_driver_t *d = fake_fs_driver();
    vdog_sd_file_id_t id = 0u;
    uint64_t off = 0ull;
    uint32_t total = 0u;
    int rc;

    if (d == NULL || d->file_open == NULL || d->file_read == NULL ||
        d->file_close == NULL) {
        return -1;
    }
    rc = d->file_open(NULL, path, VDOG_SD_OF_READ, &id);
    if (rc != VDOG_SD_DRV_OK) {
        return -1; /* absent or refused: the caller sees "no such file"   */
    }
    for (;;) {
        uint8_t buf[256];
        uint32_t want = (uint32_t)sizeof(buf);
        uint32_t got = 0u;

        if ((uint64_t)total + want > (uint64_t)cap) {
            (void)d->file_close(NULL, id);
            return -1; /* never overflow the caller's buffer               */
        }
        rc = d->file_read(NULL, id, off, buf, want, &got);
        if (rc != VDOG_SD_DRV_OK) {
            (void)d->file_close(NULL, id);
            return -1;
        }
        if (got == 0u) {
            break; /* the driver's repeatable EOF                           */
        }
        memcpy(out + total, buf, got);
        total += got;
        off += (uint64_t)got;
    }
    rc = d->file_close(NULL, id);
    return (rc == VDOG_SD_DRV_OK) ? (int)total : -1;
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

void ffs_pin_node(const char *path)
{
    ffs_node_t *n = node_at(path);
    if (n != NULL) {
        n->pinned = 1u;
    }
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
