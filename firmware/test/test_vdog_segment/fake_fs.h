/*
 * In-memory filesystem world for the package 1.5 segment-writer suite
 * (docs/plans/1.5-assignment.md §4.5). ONE model backs the whole
 * vdog_sd_driver_t vtable, including the two OPTIONAL stage-1.5
 * entries, so the tests drive the REAL vdog_sd core (QUALIFIED gate,
 * path hygiene, handle ownership, stats) plus the REAL writer over a
 * scripted medium — the 1.4 suite's "real module, fake world" style.
 *
 * Faithfulness rules the writer's guarantees are pinned against:
 *   - dirs + files share one path table; dirs need their PARENT
 *     (dir_make is NOT recursive — missing parent = bounded NOT_FOUND,
 *     existing path = bounded EXISTS [v2 B3]);
 *   - CREATE is exclusive-new (EXISTS keeps every incumbent byte);
 *   - rename refuses an existing target (EXISTS) and remove refuses a
 *     NON-EMPTY directory (DENIED), like the pinned FatFs;
 *   - rename/remove of an OPEN file is driver contract corruption
 *     (FF_FS_LOCK=0): fake_fs REFUSES, counts the violation, and the
 *     suites assert the violation counter stays ZERO [v2 B2] — a
 *     writer that forgets flush→close is caught structurally;
 *   - file_write honours the committed_out truth contract [R2-5/R4-5]:
 *     short commits report the real count (including a truthful 0) and
 *     a scripted "silent" face leaves the sentinel untouched;
 *   - sync/close commit dirty bytes; power_loss() drops unflushed
 *     state (never-flushed files vanish entirely).
 */
#ifndef FAKE_FS_H
#define FAKE_FS_H

#include <stdint.h>

#include "vdog_sd.h"

#ifdef ESP_PLATFORM
#define FFS_MAX_NODES 28u /* peak live nodes across the battery is ~24;
                            * kept lean so the embedded (xtensa) test-app
                            * link fits 320 KB internal DRAM [nodes carry
                            * a FFS_FILE_CAP data[] each]               */
#else
#define FFS_MAX_NODES 4300u /* the host build has no DRAM budget; the
                           * soak, the catalog batteries AND the [R4-2]
                           * 1025-clip rebuild need real headroom      */
#endif
#ifdef ESP_PLATFORM
#define FFS_FILE_CAP  4096u /* the xtensa test-app is BUILD-only [M6] (the
                             * battery runs on the host), and every file any
                             * suite writes on that path is <= 2 KB, so the
                             * per-node data[] stays at HALF the host cap —
                             * FFS_nodes is the DRAM the xtensa link is
                             * measured against, and Stage 1.7 needs the node
                             * COUNT (a clips/ tree of candidates) more than
                             * it needs the width. Host keeps 8192 for the
                             * §6.2 soak.                                   */
#else
#define FFS_FILE_CAP  8192u /* test payload sizes stay far below this  */
#endif
/* The ONE oversized file the host soak needs (a 1000-line catalog
 * journal is ~200 KB, far past FFS_FILE_CAP). It lives in a host-only
 * arena — the embedded test-app is build-only and must stay inside the
 * ESP32-S3 DRAM budget [M6], so ffs_promote_big() simply declines there. */
#ifndef ESP_PLATFORM
#define FFS_BIG_CAP 393216u /* >= the [M6] soak's 1000 journal lines     */
#endif
#define FFS_PATH_MAX  128u
#define FFS_LOG_N     160u

typedef enum {
    FFS_OP_PROBE = 0, FFS_OP_READBLK, FFS_OP_MOUNT, FFS_OP_UMOUNT,
    FFS_OP_DEINIT, FFS_OP_OPEN, FFS_OP_READ, FFS_OP_WRITE, FFS_OP_SIZE,
    FFS_OP_SYNC, FFS_OP_TRUNC, FFS_OP_CLOSE, FFS_OP_REMOVE, FFS_OP_MKDIR,
    FFS_OP_RENAME,
    /* Stage 1.6 (this plan D2): enumeration/probe classes (appended — the
     * existing numeric scripts keep their meaning). */
    FFS_OP_DIR_OPEN, FFS_OP_DIR_READ, FFS_OP_DIR_CLOSE, FFS_OP_STAT,
    FFS_OP_COUNT
} ffs_op_t;

typedef struct {
    char path[FFS_PATH_MAX];
    uint16_t plen; /* [perf] strlen(path): node_at prefilter  */
    uint8_t data[FFS_FILE_CAP];
    uint8_t *ext;      /* the host-only big-file arena (NULL = data[])     */
    uint32_t ext_cap;  /* bytes behind ext (0 when ext == NULL)             */
    uint32_t born;     /* creation stamp: eviction recycles the OLDEST first */
    uint8_t pinned;    /* [M6] a node the test still needs: never recycled  */
    uint32_t size;    /* current bytes including unflushed ones       */
    uint32_t synced;  /* bytes committed by the last sync/close       */
    uint8_t exists;
    uint8_t is_dir;
    uint8_t ever_flushed; /* synced or closed at least once             */
    unsigned open_count;  /* live driver-side opens                     */
} ffs_node_t;

typedef struct {
    ffs_op_t op;
    char path[FFS_PATH_MAX]; /* second path for rename: "->new"        */
} ffs_log_rec_t;

/* The world (extern so tests can assert content/counters directly). */
extern ffs_node_t FFS_nodes[FFS_MAX_NODES];
extern unsigned FFS_calls[FFS_OP_COUNT];
extern ffs_log_rec_t FFS_log[FFS_LOG_N];
extern unsigned FFS_log_n;

/* scripted outcomes (0/off = healthy) --------------------------------- */
extern int FFS_fail_at[FFS_OP_COUNT]; /* Nth call of the class returns  */
extern int FFS_fail_rc[FFS_OP_COUNT]; /*   FFS_fail_rc instead          */
extern int FFS_fail_from[FFS_OP_COUNT]; /* >=N: EVERY call fails        */
extern int FFS_write_short;      /* >=0: next write commits exactly this
                                  * many bytes then OUT_OF_SPACE (a
                                  * truthful short count, incl. 0)      */
extern int FFS_write_short_at;   /* Nth file_write call commits only
                                  * FFS_write_short_n bytes (one-shot)   */
extern int FFS_write_short_n;
extern int FFS_write_silent;     /* >0: the media-full SILENT face —
                                  * OUT_OF_SPACE with committed_out left
                                  * untouched (the 1.4 R4-5 lie)        */
extern int FFS_write_silent_at;  /* >0: the Nth file_write call goes
                                  * silent (one-shot)                   */
extern int FFS_quiesce_calls;
extern uint64_t FFS_clock;       /* the injected now_us() value         */
extern int FFS_now_fail_at;      /* >0: the Nth clock call returns err  */
extern unsigned FFS_now_calls;
/* [R4-F4] >0: after the Nth successful sync commit the clock jumps once
 * by FFS_clock_bump_us — the "time burned DURING the flush" script. */
extern int FFS_clock_bump_at_sync;
extern uint64_t FFS_clock_bump_us;
/* [R5-4] Steady flush cost: EVERY successful sync advances FFS_clock by
 * this many microseconds (0 = off). Cadence anchoring is only observable
 * when a flush takes measurable time. */
extern uint64_t FFS_clock_bump_every_us;
extern unsigned FFS_open_file_violations; /* rename/remove-of-open hits */
/* [S1.7] Stage 1.7 salvage contract latches (all reset by FFS_reset). */
extern unsigned FFS_media_opens; /* opens of video.mjpg or frames.jsonl     */
/* [R5-6/R5-7] path-scoped fail + census hooks (host test face). */
/* [R2-F4] Stop the next vdog_sd_stat from THE ARMED PASS'S thread inside the
 * driver until the test lets it go (see fake_fs.c): the ONE way to ask a
 * door while a pass provably holds the pruner's latch. Arm, spin on
 * FFS_stat_gate_hit, probe, then clear arm. The test MUST set
 * FFS_stat_gate_is_target to answer nonzero only on the armed pass's own
 * thread - the probing thread is never a target, or its own stat would
 * consume the park and spin forever with no other thread able to open it. */
extern volatile unsigned FFS_stat_gate_arm;
extern volatile unsigned FFS_stat_gate_hit;
extern unsigned (*FFS_stat_gate_is_target)(void);
/* [R4-F7] WHICH stat may take the park: when non-NULL only a stat of a path
 * containing these bytes does, so a case that means to freeze the pass at T2's
 * destination stat is not frozen at T0's first stat. NULL = [R2-F4] as-is.  */
extern const char *FFS_stat_gate_substr;
/* [R5-#6] WHICH of the matching stats takes the park. T0's proof, T1's guard
 * and T2's deletion intent all stat the SAME name (<root>tombstones/<clip>.
 * json: the first two ask whether an intent stands over the clip, the writer
 * asks whether it may create one), so a substring alone cannot tell the three
 * apart and a case that says "the pass is provably inside T2" would be frozen
 * at T0. Set this to N and the first N matching stats of the armed pass run
 * FREE; the (N+1)th takes the park. 0 = [R4-F7] as shipped. The counter is
 * the case's own to clear (FFS_stat_gate_seen = 0 before arming), because a
 * hidden counter surviving from the previous case is how a park lands in the
 * wrong phase. */
extern volatile unsigned FFS_stat_gate_skip;
extern volatile unsigned FFS_stat_gate_seen;

extern const char *FFS_fail_path;
/* Ordinal of the matching call an armed op refuses; -1 (what ffs_path_arm
 * leaves) is off. [S1.8 R6] FFS_PATH_FAIL_ALL instead refuses EVERY matching
 * call: a card that will not perform an op on a path at all, as opposed to
 * one that grumbled on its Nth. Host-only, like the rest of the ruler.    */
#define FFS_PATH_FAIL_ALL (-2)
extern int FFS_fail_at_path[FFS_OP_COUNT];
extern const char *FFS_count_path;
extern unsigned FFS_count_hits[FFS_OP_COUNT];
void ffs_path_arm(const char *fail_sub, int fail_at_open,
                  const char *count_sub);
/* [T-R2] Whole-name counting ruler: an op counts only when its path IS this
 * string, never when it merely begins with it. NULL gives it back.          */
void ffs_path_arm_exact(const char *count_exact);

extern unsigned FFS_media_reads; /* driver reads of those paths             */
extern unsigned FFS_dir_mutate_violations; /* rename/remove under open dir  */
extern unsigned FFS_final_truncate_violations; /* truncate of final names   */
extern uint32_t FFS_max_write_len; /* largest write window seen (O(1)
                                    * memory / chunking assertion)      */
/* [M6] Embedded-DRAM recycling for the 1000-segment soak: when enabled,
 * a full table evicts the OLDEST closed, already-flushed node to make
 * room (never an open one, never an unflushed one — a test that still
 * asserts on a file must flush/close it first, as production does).
 * OFF by default: the table-full DENIED face stays intact for every
 * existing case. */
extern int FFS_reclaim_enabled;
/* [1.6 R2-3] >0: the next N dir_read calls hand out a SYNTHETIC regular-file
 * entry ("zz-pad") before the enumeration admits EOF — the hostile card with
 * far more entries than the node table can hold (the catalog's seed budget is
 * about work done, so files count too). Cleared by ffs_reset(). */
extern unsigned FFS_dir_extra;
/* [1.6 R3-3] >0: the next N dir_read calls hand out a SYNTHETIC entry the core
 * filters INTERNALLY (overlong name, [R1-14]) — the caller never sees it, yet
 * the card was walked for it. Together with FFS_dir_extra this prices the raw
 * work of a mixed directory: >4,096 raw reads with fewer than 4,096 entries
 * the caller is allowed to see. Cleared by ffs_reset(). */
extern unsigned FFS_dir_bad;
/* [1.6 R4-2] THE FILTERED SUFFIX: yielded only AFTER the directory's real
 * listing is exhausted — the dir_read call that ANSWERS EOF then spends its
 * whole internal scan on names the core filters away, which is the run a
 * scan that charges only after a delivered entry would never bill. Must
 * stay below the 4,096 per-call scan guard so that call answers EOF rather
 * than the guard. Cleared by ffs_reset(). */
extern unsigned FFS_dir_tail_bad;
/* Optional scope for the suffix: only the listing of the directory whose
 * NAME (last path component) is this string yields the filtered tail
 * (NULL = the first listing to finish).                                  */
extern const char *FFS_dir_tail_bad_dir;
/* [R4-F3] refuse f_dir_close for ONE named directory (see fake_fs.c): the
 * slot, its generation and its read position all stay, exactly as the pinned
 * IDF 6.1 f_closedir() leaves a DIR it refused. FFS_close_fail_once = 0 keeps
 * refusing, which is how a case poses a card that will not take the listing
 * down at all. Both belong to the arming case.                            */
extern char FFS_close_fail_dir[];
/* [S1.8 R7-#5] THE SECOND REFUSED DIRECTORY. One slot could pose "the card
 * will not take THIS listing down"; a registration contract about TWO handles
 * with INDEPENDENT close outcomes - each one's retry record surviving the
 * other's - needs two directories refusing at once, and a single path can
 * only ever arm one of them. Same exact-path strcmp semantics, same _once
 * discipline, cleared by ffs_reset() with its sibling.                     */
extern char FFS_close_fail_dir2[];
/* How many times EACH armed directory was asked to close and said no. A
 * case that poses two independent refused enumerations has to be able to
 * show that BOTH refusals really happened, and one shared counter cannot
 * tell them apart. Cleared by ffs_reset() with their directories.          */
extern unsigned FFS_close_refusals_a;
extern unsigned FFS_close_refusals_b;
extern uint8_t FFS_close_fail_once;
extern unsigned FFS_close_refusals;
extern unsigned FFS_close_calls_on_fail;

/* [S1.7 R20-2] THE EXACT-PATH POST-SWAP WATCH.
 *
 * A path CONTAINING "catalog.jsonl" is not the live ledger: the rebuild's
 * "catalog.jsonl.tmp", the rotation's "catalog.damaged-3.jsonl" and every
 * READ of the live file all answer to that substring, and a total of opens
 * cannot separate "the pass never touched the ledger after the swap" from
 * "it saved one open before the rename and appended once after it". So
 * this watches ONE path EXACTLY (strcmp, not strstr): every file_write and
 * file_truncate the driver ACCEPTS on it, counted from the instant the
 * LAST successful rename INTO that exact path returned (the swap) — or
 * from the arming call, if no such rename happens. The bytes the rename
 * installed are snapshotted at that same instant, so "the file I am
 * judging is the file the swap installed" is an answer the card gives.
 * `ffs_post_watch(NULL)` disarms and clears. Host face; the build-only
 * xtensa test-app keeps the entries present and inert (their state is
 * DRAM that link does not have), as for the path ruler above.
 * [R21-3] the write counter answers "was a write ACCEPTED on this path",
 * so it counts every file_write the driver returns VDOG_OK for — a
 * zero-length one included — plus any short write that really mutated
 * the node (bytes committed, or EOF pushed out).
 * [R21-2] a LENGTH alone is a figure a cache keeps agreeing with itself
 * long after the file it describes is gone, so the watch ALSO captures
 * the BYTES at the instant the rename into the watched path succeeded.
 * The caller then reads the live file through the driver and compares:
 * removed, renamed away or rewritten all fail there, where two copies of
 * one remembered number cannot. `ffs_post_snap_bytes()` is NULL until a
 * swap lands (or the file was too big to hold, which the length pin
 * shows as snap_len != bytes_at_swap: no byte claim, loudly).          */
void ffs_post_watch(const char *exact_path);
unsigned ffs_post_writes(void);
unsigned ffs_post_truncates(void);
unsigned ffs_post_renames(void);
uint32_t ffs_post_bytes_at_swap(void);
uint32_t ffs_post_snap_len(void);
const uint8_t *ffs_post_snap_bytes(void);

const vdog_sd_driver_t *fake_fs_driver(void);
int ffs_now_us(void *ctx, uint64_t *out_us);
/* Writer-side clock (SCFG.now_us): its OWN counter so suites can script
 * "the writer's clock dies on call N" without disturbing the sd core's
 * telemetry clock (CFG.now_us). */
int ffs_wclock_us(void *ctx, uint64_t *out_us);
extern unsigned FFS_wnow_calls;
extern int FFS_wfail_at; /* >0: the Nth writer-clock call errors         */

void ffs_reset(void);                       /* wipe world + scripts      */
void ffs_scenario_fat32(uint32_t total_sectors); /* superfloppy FAT32    */

/* seeding / inspection (paths compared CASE-INSENSITIVELY, as the
 * volume does) */
ffs_node_t *ffs_find(const char *path);
int ffs_seed_dir(const char *path);
int ffs_seed_file(const char *path, const uint8_t *data, uint32_t len);
/* [1.6 R4-1/R4-5] Seeds (replacing a CLOSED leftover) a file of exactly
 * head_len + fill_len + tail_len bytes from a SMALL caller buffer, filling the
 * middle with `fill`. The oversized-token and 16-KiB-boundary faces need files
 * past 32 KiB without putting that much into a test TU's .bss (the embedded
 * test image pays for every static byte); it promotes to the host-only arena
 * exactly like ffs_seed_file. */
int ffs_seed_tailed(const char *path, const uint8_t *head, uint32_t head_len,
                    uint8_t fill, uint32_t fill_len, const uint8_t *tail,
                    uint32_t tail_len);
int ffs_read_back(const char *path, uint8_t *out, uint32_t cap); /* size or -1 */
/* [R11-M] Read a file the way PRODUCTION reads it: through the fake
 * driver's own file_open/file_read/file_close, so the bytes come from
 * wherever the fake actually keeps them (the inline node below
 * FFS_FILE_CAP, the promoted arena above it) and the reads count in
 * ffs_call_count just as a boot's do. Counting rows by hand off
 * node->data was the Round-10 mistake — past FFS_FILE_CAP the content
 * lives in the promoted arena and the inline array keeps STALE bytes
 * from whatever this node held before, so a 40-clip journal (9.8 KB)
 * was mis-counted and the bytes read ran past the inline array.
 * Returns the bytes read (0 for an absent file), -1 if it exceeds cap. */
int ffs_read_via_driver(const char *path, uint8_t *out, uint32_t cap);

/* ---- Stage 1.8 [H5]: the OPTIONAL volume re-read (fs_capacity) ----------
 * All OFF by default, so the static figures f_fs_mount reports are what
 * every existing case sees. With FFS_capacity_model the fake answers
 * fs_capacity with total - (FFS_base_used_bytes + one allocation per live
 * node at the card's 4,096-byte cluster); FFS_capacity_lie makes it claim
 * free > total; FFS_capacity_fail makes the driver itself refuse with the
 * posed vdog_sd_drv_t; FFS_capacity_total overrides the volume size while
 * the model is on; FFS_capacity_calls counts every answer. */
extern uint8_t FFS_capacity_model;
extern uint8_t FFS_capacity_lie;
/* Stage 1.8 [H2]: freeze the volume's ANSWER, not the tree. With this on,
 * f_fs_capacity replays the pair it reported on its last accepted call, so a
 * case can pose "the card removed my files and reports nothing freed" while
 * the files really are gone (a delete the pruner must not credit itself).   */
extern uint8_t FFS_capacity_frozen;
extern uint8_t FFS_capacity_fail_after_remove; /* [R1-F3] the next SUCCESSFUL
                                                 * remove makes the driver
                                                 * refuse the credit read that
                                                 * follows the delete         */
extern int FFS_capacity_fail;
extern uint64_t FFS_capacity_total;
extern uint64_t FFS_base_used_bytes;
extern uint32_t FFS_sec_per_clus; /* BPB sectors/cluster the next
                                   * ffs_scenario_fat32() writes
                                   * (0 => 8, what every case
                                   * that exists today uses)   */
extern unsigned FFS_capacity_calls;
void ffs_set_capacity(uint64_t total_bytes, uint64_t free_bytes);
unsigned ffs_node_count(void);              /* every surviving node     */
unsigned ffs_call_count(ffs_op_t op);
/* Pin an EXISTING node against [M6] recycling (the soak's static tree:
 * the catalog never recreates these, so recycling them would fake a
 * corruption the product never causes). Resets with the world.          */
void ffs_pin_node(const char *path);
void ffs_counters_snapshot(unsigned snap[FFS_OP_COUNT]);
int ffs_any_call_since(const unsigned snap[FFS_OP_COUNT]); /* driver used? */
/* log inspection: first index of (op, path) at-or-after from, or -1    */
int ffs_log_find(ffs_op_t op, const char *path, unsigned from);
int ffs_log_path_used(const char *path);    /* any op touched path?     */

void ffs_power_loss(void);                  /* drop unflushed state     */
/* Promotes a file to the ONE host-only oversized arena (the §6.2 soak's
 * journal). 0 on success, -1 impossible, -2 the arena is already taken.
 * Always fails on the embedded target, which has no DRAM for it [M6].  */
int ffs_promote_big(const char *path);
/* Zero the per-op counters so fail_at/short_at/silent_at count from
 * THIS point (post-mount: the qualification scratch's calls excluded). */
void ffs_rebase_scripts(void);

#endif /* FAKE_FS_H */
void ffs_scenario_corrupt(uint32_t total_sectors);
