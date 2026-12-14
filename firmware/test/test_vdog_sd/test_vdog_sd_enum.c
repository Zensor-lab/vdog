/* test_vdog_sd_enum.c — stage 1.6 enumeration/stat seam over the SAME
 * faked volume the 1.4/1.5 suites drive: vdog_sd_dir_open / dir_read /
 * dir_close / vdog_sd_stat and the open-dir ledger [H6]. Frozen suites
 * are untouched; this TU adds only new symbols.
 *
 * The division of labour is pinned exactly as ratified:
 *   - the PREFIX gate for these read ops accepts strict descendants AND
 *     the prefix directory itself [B3-1]; mutations keep demanding a
 *     strict descendant (test_vdog_sd_dirs.c pins that half);
 *   - the dir handle is a validated VALUE — forged, closed, recycled or
 *     stale-session copies are VDOG_ERR_SD_HANDLE with ZERO driver calls;
 *   - while a dir is open, rename/remove touching it, anything under it,
 *     or any ancestor of it is refused with ZERO driver calls [H6];
 *   - hostile names degrade to skip-and-count [M4], never truncation. */

#include <stdio.h>
#include <string.h>

#include "unity.h"
#include "vdog_sd.h"
#include "fake_sd.h"
#ifndef ESP_PLATFORM
#include "esp_sd_stub.h" /* the SDK-emulation face is a HOST model          */
#endif

static vdog_sd_t E_SD;
static vdog_sd_config_t E_CFG;

#define E_ROOT "/vdog/v1"
#define E_CLIPS "/vdog/v1/clips"

static void enum_mount(void)
{
    memset(&E_SD, 0, sizeof(E_SD));
    memset(&E_CFG, 0, sizeof(E_CFG));
    fake_sd_fill_config(&E_CFG, 1024u);
    E_CFG.record_prefix = E_ROOT "/";
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&E_SD, &E_CFG));
    fake_sd_bind_core(&E_SD);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&E_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&E_SD));
}

static void enum_down(void)
{
    (void)vdog_sd_unmount(&E_SD); /* idempotent from every state           */
    (void)vdog_sd_shutdown(&E_SD);
}

/* re-point the ALREADY-INITED core at a mutated copy of the fake's
 * vtable (the core snapshots cfg at init, so E_CFG alone changes nothing). */
typedef void (*drv_mutator)(vdog_sd_driver_t *);

static vdog_sd_driver_t E_DRV;

static void use_drv(drv_mutator fn)
{
    E_DRV = *fake_sd_driver();
    fn(&E_DRV);
    E_SD.cfg.drv = &E_DRV;
}

static void kill_enum(vdog_sd_driver_t *d)
{
    d->dir_open = NULL;
    d->dir_read = NULL;
    d->dir_close = NULL;
    d->file_stat = NULL;
}

static void amputate(vdog_sd_driver_t *d)
{
    (void)d; /* no-op mutator: restores the stock table via use_drv        */
}

static void seed_tree(void)
{
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir("/vdog"));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(E_ROOT));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(E_CLIPS));
}

static void seed_file(const char *path, uint32_t len)
{
    static uint8_t blob[300];
    uint32_t i;

    for (i = 0u; i < sizeof(blob); ++i) {
        blob[i] = (uint8_t)(i * 3u + 1u);
    }
    TEST_ASSERT_TRUE(fake_sd_seed_file(path, blob, len) >= 0);
}

/* enumerate a whole dir into caller storage; returns the entry count.    */
static int drain_dir(vdog_sd_dir_t *d, char names[][VDOG_SD_NAME_MAX],
                     int cap)
{
    vdog_sd_dirent_t e;
    uint8_t found;
    int n = 0;

    for (;;) {
        found = 0xFFu;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_read(&E_SD, d, &e, &found));
        if (found == 0u) {
            return n; /* repeatable EOF */
        }
        TEST_ASSERT_TRUE(n < cap);
        strncpy(names[n], e.name, VDOG_SD_NAME_MAX - 1u);
        names[n][VDOG_SD_NAME_MAX - 1u] = '\0';
        ++n;
    }
}

/* ============================ dir_open ================================= */

void test_enum_prefix_gate_accepts_root_and_descendants(void)
{
    vdog_sd_dir_t d;
    unsigned calls;

    enum_mount();
    seed_tree();
    /* strict descendant */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
    /* the prefix directory ITSELF [B3-1], with and without trailing '/'  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_ROOT, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_ROOT "/", &d));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
    /* a miss and a regular file BOTH answer the bounded NOT_FOUND [H1]   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_FOUND,
                          vdog_sd_dir_open(&E_SD, E_ROOT "/nowhere", &d));
    seed_file(E_ROOT "/f.bin", 16u);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_FOUND,
                          vdog_sd_dir_open(&E_SD, E_ROOT "/f.bin", &d));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&E_SD));
    /* outside the prefix is an argument refusal in EVERY state, zero
     * driver calls (the gate precedes the QUALIFIED check)               */
    calls = FAKE_SD.dir_open_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_dir_open(&E_SD, "/other/dir", &d));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_dir_open(&E_SD, E_ROOT "/../escape", &d));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_dir_open(&E_SD, E_ROOT "clips", &d));
    TEST_ASSERT_EQUAL_UINT(calls, FAKE_SD.dir_open_calls);
    memset(&d, 0xFF, sizeof(d));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_dir_open(&E_SD, E_CLIPS, NULL));
    /* refusals never hand out a live value                                */
    memset(&d, 0xFF, sizeof(d));
    (void)vdog_sd_dir_open(&E_SD, "/other/dir", &d);
    TEST_ASSERT_EQUAL_UINT32(0u, d.magic);
}

void test_enum_gates_prequalified_zero_calls(void)
{
    vdog_sd_dir_t d;
    vdog_sd_stat_t st;
    vdog_sd_stats_t m;
    unsigned pre, st_n;

    enum_mount();
    seed_tree();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&E_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READY, vdog_sd_state(&E_SD));
    pre = FAKE_SD.dir_open_calls;
    st_n = FAKE_SD.stat_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
                          vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
                          vdog_sd_stat(&E_SD, E_CLIPS, &st));
    TEST_ASSERT_EQUAL_UINT(pre, FAKE_SD.dir_open_calls);
    TEST_ASSERT_EQUAL_UINT(st_n, FAKE_SD.stat_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&E_SD, &m));
    TEST_ASSERT_TRUE(m.refused_prequal >= 2u);
}

void test_enum_missing_vtable_is_no_entry(void)
{
    vdog_sd_dir_t d;
    vdog_sd_stat_t st;

    enum_mount();
    seed_tree();
    use_drv(kill_enum);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_ENTRY,
                          vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_ENTRY,
                          vdog_sd_stat(&E_SD, E_CLIPS, &st));
    use_drv(amputate); /* stock table back                                  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&E_SD));
}

void test_enum_dir_table_is_bounded(void)
{
    vdog_sd_dir_t d[VDOG_SD_MAX_DIRS + 2u];
    vdog_sd_dir_t extra;
    unsigned i;
    unsigned calls;

    enum_mount();
    seed_tree();
    calls = FAKE_SD.dir_open_calls;
    for (i = 0u; i < VDOG_SD_MAX_DIRS; ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d[i]));
        TEST_ASSERT_EQUAL_UINT(i + 1u, vdog_sd_dir_open_count(&E_SD));
    }
    /* the 9th open is refused BEFORE any driver call — no leak, bounded;
     * and a refusal never hands back a live value (out is zeroed)        */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE,
                          vdog_sd_dir_open(&E_SD, E_CLIPS, &extra));
    TEST_ASSERT_EQUAL_UINT32(0u, extra.magic);
    TEST_ASSERT_EQUAL_UINT(calls + VDOG_SD_MAX_DIRS, FAKE_SD.dir_open_calls);
    TEST_ASSERT_EQUAL_UINT(VDOG_SD_MAX_DIRS, vdog_sd_dir_open_count(&E_SD));
    for (i = 0u; i < VDOG_SD_MAX_DIRS; ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d[i]));
    }
    TEST_ASSERT_EQUAL_UINT(0u, vdog_sd_dir_open_count(&E_SD));
}

/* ============================ dir_read ================================= */

void test_enum_dir_read_filters_and_counts(void)
{
    vdog_sd_dir_t d;
    char names[8][VDOG_SD_NAME_MAX];
    vdog_sd_dirent_t e;
    uint8_t found;
    vdog_sd_stats_t m;
    int n;

    enum_mount();
    seed_tree();
    seed_file(E_CLIPS "/good-1.bin", 40u);
    seed_file(E_CLIPS "/good_2.bin", 41u);
    /* the hostile set is exactly the canonical-element rule's refusals:
     * leading space, trailing space, 8.3 tilde alias, DEL byte. (Internal
     * spaces and leading dashes ARE canonical — never skipped.)          */
    seed_file(E_CLIPS "/ lead.bin", 42u);
    seed_file(E_CLIPS "/trail.bin ", 43u);
    seed_file(E_CLIPS "/~tilde.bin", 44u);
    seed_file(E_CLIPS "/del\x7f.bin", 45u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    n = drain_dir(&d, names, 8);
    TEST_ASSERT_EQUAL_INT(2, n); /* only the canonical pair survives       */
    /* EOF is repeatable: another read AFTER the EOF still answers found=0 */
    found = 0xFFu;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_read(&E_SD, &d, &e, &found));
    TEST_ASSERT_EQUAL_UINT(0u, found);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&E_SD, &m));
    TEST_ASSERT_EQUAL_UINT32(4u, m.dir_bad_names); /* skipped, COUNTED     */
}

void test_enum_overlong_raw_never_truncates(void)
{
    vdog_sd_dir_t d;
    char names[4][VDOG_SD_NAME_MAX];
    vdog_sd_dirent_t e;
    uint8_t found;
    vdog_sd_stats_t m;
    int n;

    enum_mount();
    seed_tree();
    seed_file(E_CLIPS "/keep.bin", 9u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    /* the hostile-volume face: the raw entry fills the WHOLE name buffer
     * with no terminator. The core's bounded scan must skip+count, never
     * emit a 63-byte lie.                                                 */
    FAKE_SD.dir_read_raw_overlong = (int)FAKE_SD.dir_read_calls + 1;
    /* the core's bounded scan SKIPS the lie and keeps reading inside the
     * same call: what the caller sees is the next REAL entry, never a
     * 63-byte truncated fabrication.                                       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_read(&E_SD, &d, &e, &found));
    TEST_ASSERT_EQUAL_UINT(1u, found);
    TEST_ASSERT_EQUAL_STRING("keep.bin", e.name);
    FAKE_SD.dir_read_raw_overlong = 0;
    n = drain_dir(&d, names, 4);
    TEST_ASSERT_EQUAL_INT(0, n); /* the listing is exhausted               */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&E_SD, &m));
    TEST_ASSERT_EQUAL_UINT32(1u, m.dir_bad_names);
}

/* A driver that never yields EOF is a contract violation: the bounded
 * scan returns VDOG_ERR_DRIVER instead of spinning forever.             */
static int ee_dir_open(void *ctx, const char *path, vdog_sd_dir_id_t *out)
{
    (void)ctx;
    (void)path;
    *out = 1u;
    return VDOG_SD_DRV_OK;
}
static int ee_dir_read(void *ctx, vdog_sd_dir_id_t id,
                       vdog_sd_dirent_t *out_entry, uint8_t *out_found)
{
    (void)ctx;
    (void)id;
    /* every raw entry is the unterminated overlong lie, so the core's
     * scan skips on EVERY driver call and the bounded guard must fire.    */
    memset(out_entry->name, 'x', VDOG_SD_NAME_MAX); /* deliberately raw    */
    out_entry->is_dir = 0u;
    out_entry->size = 1u;
    *out_found = 1u;
    return VDOG_SD_DRV_OK;
}
static int ee_dir_close(void *ctx, vdog_sd_dir_id_t id)
{
    (void)ctx;
    (void)id;
    return VDOG_SD_DRV_OK;
}

static void endless(vdog_sd_driver_t *d)
{
    d->dir_open = ee_dir_open;
    d->dir_read = ee_dir_read;
    d->dir_close = ee_dir_close;
}

void test_enum_driver_that_never_ends_is_driver_error(void)
{
    vdog_sd_dir_t d;
    vdog_sd_dirent_t e;
    uint8_t found;

    enum_mount();
    seed_tree();
    use_drv(endless);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_DRIVER,
                          vdog_sd_dir_read(&E_SD, &d, &e, &found));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
    use_drv(amputate);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&E_SD));
}

/* ============================ handles ================================== */

void test_enum_forged_and_stale_handles_zero_calls(void)
{
    vdog_sd_dir_t d, forged, oldcopy, before;
    vdog_sd_dirent_t e;
    vdog_sd_stats_t m;
    uint8_t found;
    unsigned calls, closes;

    enum_mount();
    seed_tree();
    seed_file(E_CLIPS "/a.bin", 8u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    calls = FAKE_SD.dir_read_calls;
    closes = FAKE_SD.dir_close_calls;

    /* forged magic / slot out of range / nonzero _reserved               */
    forged = d;
    forged.magic = 0xDEADBEEFu;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE,
                          vdog_sd_dir_read(&E_SD, &forged, &e, &found));
    forged = d;
    forged.slot = (uint16_t)VDOG_SD_MAX_DIRS;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE,
                          vdog_sd_dir_read(&E_SD, &forged, &e, &found));
    forged = d;
    forged._reserved = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_dir_close(&E_SD,
                                                                &forged));
    TEST_ASSERT_EQUAL_UINT(calls, FAKE_SD.dir_read_calls); /* ZERO         */
    TEST_ASSERT_EQUAL_UINT(closes, FAKE_SD.dir_close_calls);

    /* closed copy (double close) is stale: slot already free             */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE, vdog_sd_dir_close(&E_SD, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE,
                          vdog_sd_dir_read(&E_SD, &d, &e, &found));

    /* recycled-slot copy: reopen bumps gen, the OLD copy stays dead      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    oldcopy = d;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE,
                          vdog_sd_dir_read(&E_SD, &oldcopy, &e, &found));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));

    {
        /* every rejection above was MEASURED: forged, closed, recycled   */
        vdog_sd_stats_t mm;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&E_SD, &mm));
        TEST_ASSERT_TRUE(mm.handle_rejects >= 6u);
    }
    /* different-session copy: shutdown + init poisons every old value    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    before = d;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&E_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&E_SD, &E_CFG));
    fake_sd_bind_core(&E_SD);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&E_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE,
                          vdog_sd_dir_read(&E_SD, &before, &e, &found));
    TEST_ASSERT_EQUAL_UINT(0u, vdog_sd_dir_open_count(&E_SD));
    (void)m; /* the measured counts were pinned BEFORE the re-init         */
}

/* ===================== open-dir ledger [H6] ============================ */

void test_enum_mutation_refused_under_open_dir(void)
{
    vdog_sd_dir_t d;
    unsigned rn, rm, mk;

    enum_mount();
    seed_tree();
    seed_file(E_CLIPS "/c1.bin", 8u);
    seed_file(E_CLIPS "/c2.bin", 9u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    rn = FAKE_SD.file_rename_calls;
    rm = FAKE_SD.file_remove_calls;
    mk = FAKE_SD.dir_make_calls;

    /* rename FROM the open dir, remove UNDER it, remove OF the open dir,
     * are all refused with zero driver calls: enumeration always closes
     * before mutating.                                                    */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&E_SD, E_CLIPS "/c1.bin",
                                         E_ROOT "/c1.bin"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_remove(&E_SD, E_CLIPS "/c2.bin"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_remove(&E_SD,
                                                               E_CLIPS));
    TEST_ASSERT_EQUAL_UINT(rn, FAKE_SD.file_rename_calls);
    TEST_ASSERT_EQUAL_UINT(rm, FAKE_SD.file_remove_calls);
    TEST_ASSERT_EQUAL_UINT(mk, FAKE_SD.dir_make_calls);
    /* the ancestor direction: renaming the PARENT of an open dir would
     * silently relocate the enumeration — also refused.                   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&E_SD, E_CLIPS, E_ROOT "/clips2"));
    TEST_ASSERT_EQUAL_UINT(rn, FAKE_SD.file_rename_calls);
    /* a SIBLING mutation fully OUTSIDE the open dir still works           */
    seed_file(E_ROOT "/free.bin", 4u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_rename(&E_SD, E_ROOT "/free.bin",
                                                  E_ROOT "/kept.bin"));
    TEST_ASSERT_EQUAL_UINT(rn + 1u, FAKE_SD.file_rename_calls);
    /* close frees the ledger entry: mutations become legal again          */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
    TEST_ASSERT_EQUAL_UINT(0u, vdog_sd_dir_open_count(&E_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(&E_SD, E_CLIPS "/c1.bin"));
    TEST_ASSERT_EQUAL_UINT(rm + 1u, FAKE_SD.file_remove_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&E_SD));
}

/* ============================ stat ===================================== */

void test_enum_stat_verdicts(void)
{
    vdog_sd_stat_t st;
    unsigned n;

    enum_mount();
    seed_tree();
    seed_file(E_CLIPS "/m.bin", 77u);
    n = FAKE_SD.stat_calls;
    /* file hit: exact size, not a dir                                     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stat(&E_SD, E_CLIPS "/m.bin", &st));
    TEST_ASSERT_EQUAL_UINT(1u, st.exists);
    TEST_ASSERT_EQUAL_UINT(0u, st.is_dir);
    TEST_ASSERT_EQUAL_UINT64(77ull, st.size);
    /* dir hit: is_dir, and the prefix directory itself is stat-able       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stat(&E_SD, E_CLIPS, &st));
    TEST_ASSERT_EQUAL_UINT(1u, st.exists);
    TEST_ASSERT_EQUAL_UINT(1u, st.is_dir);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stat(&E_SD, E_ROOT, &st));
    TEST_ASSERT_EQUAL_UINT(1u, st.exists);
    TEST_ASSERT_EQUAL_UINT(1u, st.is_dir);
    /* a MISS is a successful probe: OK + exists=0, zeroed out             */
    memset(&st, 0xA5, sizeof(st));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stat(&E_SD, E_CLIPS "/ghost", &st));
    TEST_ASSERT_EQUAL_UINT(0u, st.exists);
    TEST_ASSERT_EQUAL_UINT(0u, st.is_dir);
    TEST_ASSERT_EQUAL_UINT64(0ull, st.size);
    /* outside the prefix: argument refusal, ZERO driver calls             */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_stat(&E_SD, "/elsewhere", &st));
    TEST_ASSERT_EQUAL_UINT(n + 4u, FAKE_SD.stat_calls); /* 4 probes only   */
}

void test_enum_scripted_driver_faces(void)
{
    vdog_sd_dir_t d;
    vdog_sd_stat_t st;
    vdog_sd_dirent_t e;
    uint8_t found;

    enum_mount();
    seed_tree();
    FAKE_SD.dir_open_rc = VDOG_SD_DRV_DENIED; /* bounded: QUALIFIED stays  */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED,
                          vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&E_SD));
    FAKE_SD.dir_open_rc = VDOG_SD_DRV_IO;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO,
                          vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, vdog_sd_state(&E_SD));
    FAKE_SD.dir_open_rc = 0;
    /* re-arm for the remaining bounded faces                              */
    enum_mount();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    FAKE_SD.dir_read_rc = VDOG_SD_DRV_DENIED;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED,
                          vdog_sd_dir_read(&E_SD, &d, &e, &found));
    FAKE_SD.dir_read_rc = 0;
    /* [R3-F4] The driver grumbles at close: the slot is NOT taken back.
     * The handle is still open in the driver, so the ledger that says zero
     * is a lie, and a lie here is permanent - no door could ever put that
     * listing down again, and the live-ancestor rule would then refuse every
     * remove under it for the rest of the mount. RE-PINNED: this case's old
     * line pinned the opposite (freed anyway) and the Lead authorised that
     * face as part of finding 4. The retry, unrefused, is what frees it.   */
    FAKE_SD.dir_close_rc = VDOG_SD_DRV_DENIED;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED, vdog_sd_dir_close(&E_SD, &d));
    TEST_ASSERT_EQUAL_UINT(1u, vdog_sd_dir_open_count(&E_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED, vdog_sd_dir_close(&E_SD, &d));
    TEST_ASSERT_EQUAL_UINT(1u, vdog_sd_dir_open_count(&E_SD));
    FAKE_SD.dir_close_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
    TEST_ASSERT_EQUAL_UINT(0u, vdog_sd_dir_open_count(&E_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
    /* a FATAL stat face faults the session (driver_failure_is_fatal)      */
    FAKE_SD.stat_rc = VDOG_SD_DRV_TIMEOUT;
    /* the driver's OWN stall verdict maps to the distinct STALL face,
     * not the generic IO fault (fail_session keeps them apart).           */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STALL, vdog_sd_stat(&E_SD, E_CLIPS, &st));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_STALL, vdog_sd_state(&E_SD));
    FAKE_SD.stat_rc = 0;
}

/* ===================== teardown closes every dir ======================= */

void test_enum_teardown_releases_open_dirs(void)
{
    vdog_sd_dir_t d[3];
    vdog_sd_dirent_t e;
    uint8_t found;
    unsigned closes;

    enum_mount();
    seed_tree();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d[0]));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d[1]));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d[2]));
    TEST_ASSERT_EQUAL_UINT(3u, vdog_sd_dir_open_count(&E_SD));
    closes = FAKE_SD.dir_close_calls;
    /* unmount must not strand driver-side dirs: every live entry is
     * released through the driver too (teardown closes dirs [H6]).        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&E_SD));
    TEST_ASSERT_TRUE(FAKE_SD.dir_close_calls >= closes + 3u);
    TEST_ASSERT_EQUAL_UINT(0u, vdog_sd_dir_open_count(&E_SD));
    /* and the stale handles are dead afterwards                           */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_HANDLE,
                          vdog_sd_dir_read(&E_SD, &d[0], &e, &found));
}

/* ===================== [R1-12] enumeration is PAIRED =================== */
/* A driver that can open a dir but can never close it would strand a slot
 * (and the ledger path that blocks rename/remove) for the rest of the
 * session, so vdog_sd_dir_open requires dir_open AND dir_read AND dir_close
 * to exist — and refuses with VDOG_ERR_SD_NO_ENTRY and ZERO driver calls.  */

static void no_dir_open(vdog_sd_driver_t *d) { d->dir_open = NULL; }
static void no_dir_read(vdog_sd_driver_t *d) { d->dir_read = NULL; }
static void no_dir_close(vdog_sd_driver_t *d) { d->dir_close = NULL; }

static void expect_unpaired_refusal(drv_mutator mut)
{
    vdog_sd_dir_t d;
    unsigned opens, closes;

    use_drv(mut);
    opens = FAKE_SD.dir_open_calls;
    closes = FAKE_SD.dir_close_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_ENTRY,
                          vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    /* ZERO driver traffic, no slot taken, the card is still usable.       */
    TEST_ASSERT_EQUAL_UINT(opens, FAKE_SD.dir_open_calls);
    TEST_ASSERT_EQUAL_UINT(closes, FAKE_SD.dir_close_calls);
    TEST_ASSERT_EQUAL_UINT(0u, vdog_sd_dir_open_count(&E_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&E_SD));
    use_drv(amputate); /* the stock table enumerates again                  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &d));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
}

void test_enum_partial_vtable_is_no_entry(void)
{
    /* ONE mount, three amputations: the fake volume persists across a
     * re-mount, so re-seeding it mid-case is not the contract here.       */
    enum_mount();
    seed_tree();
    expect_unpaired_refusal(no_dir_open);
    expect_unpaired_refusal(no_dir_read);
    expect_unpaired_refusal(no_dir_close);
}

/* ================== [R1-14] the overlong flag is carried =============== */
/* The adapter cannot fit a 255-byte LFN into vdog_sd_dirent_t's name[64].
 * It must NOT silently drop the entry (the count is the evidence that the
 * volume is hostile) and must NOT hand out a truncated lie: it yields the
 * entry with overlong = 1, and the CORE skips and counts it.              */

static unsigned ov_index;
static unsigned ov_reads;

static int ov_dir_open(void *ctx, const char *path, vdog_sd_dir_id_t *out)
{
    (void)ctx;
    (void)path;
    ov_index = 0u;
    ov_reads = 0u;
    *out = 7u;
    return VDOG_SD_DRV_OK;
}

static int ov_dir_read(void *ctx, vdog_sd_dir_id_t id,
                       vdog_sd_dirent_t *out_entry, uint8_t *out_found)
{
    static char junk[VDOG_SD_NAME_MAX];
    size_t i;

    (void)ctx;
    (void)id;
    ov_reads++;
    if (ov_index >= 2u) {
        *out_found = 0u; /* EOF after the two unrepresentable entries       */
        return VDOG_SD_DRV_OK;
    }
    for (i = 0u; i < sizeof(junk); ++i) {
        junk[i] = (char)('a' + (int)((i + ov_index) % 26u));
    }
    memcpy(out_entry->name, junk, sizeof(junk)); /* a 63-byte LIE           */
    out_entry->overlong = 1u;
    out_entry->is_dir = (ov_index == 0u) ? 1u : 0u;
    out_entry->size = 12345ull;
    ov_index++;
    *out_found = 1u;
    return VDOG_SD_DRV_OK;
}

static int ov_dir_close(void *ctx, vdog_sd_dir_id_t id)
{
    (void)ctx;
    (void)id;
    return VDOG_SD_DRV_OK;
}

static void overlong_drv(vdog_sd_driver_t *d)
{
    d->dir_open = ov_dir_open;
    d->dir_read = ov_dir_read;
    d->dir_close = ov_dir_close;
}

void test_enum_overlong_flag_counts_and_skips(void)
{
    vdog_sd_dir_t dir;
    vdog_sd_dirent_t e;
    vdog_sd_stats_t m0, m1;
    uint8_t found;
    unsigned reads;

    enum_mount();
    seed_tree();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&E_SD, &m0));
    use_drv(overlong_drv);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_CLIPS, &dir));
    (void)reads;
    ov_reads = 0u;
    /* every raw entry is an overlong lie: the core skips and counts them
     * inside its bounded scan and answers the honest EOF.                  */
    found = 0xFFu;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_read(&E_SD, &dir, &e, &found));
    TEST_ASSERT_EQUAL_UINT(0u, found);
    TEST_ASSERT_TRUE(ov_reads >= 3u); /* two lies + the honest EOF          */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &dir));
    use_drv(amputate);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&E_SD, &m1));
    TEST_ASSERT_EQUAL_UINT32(m0.dir_bad_names + 2u, m1.dir_bad_names);
}

/* ================== [R1-9] a malformed configured prefix ================ */
/* dir_open and vdog_sd_stat are the two ops that also accept the prefix
 * directory ITSELF, comparing the caller's path to the CONFIGURED prefix.
 * The configured prefix therefore gets the same canonical-name verdict
 * every caller path gets: a malformed one reaches neither the driver nor
 * the volume — and the read ops keep answering refusals with ZERO calls.  */

void test_enum_malformed_configured_prefix_zero_calls(void)
{
    vdog_sd_dir_t d;
    vdog_sd_stat_t st;
    unsigned opens, stats, makes;

    enum_down();
    memset(&E_SD, 0, sizeof(E_SD));
    memset(&E_CFG, 0, sizeof(E_CFG));
    fake_sd_fill_config(&E_CFG, 1024u);
    E_CFG.record_prefix = "/vdog/v~1/"; /* an 8.3 alias: FatFs would
                                         * normalize it — a configuration
                                         * lie, not a recording directory    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&E_SD, &E_CFG));
    fake_sd_bind_core(&E_SD);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&E_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&E_SD));
    /* the verdict itself: exactly one pure walk happened at init           */
    TEST_ASSERT_EQUAL_UINT8(0u, E_SD.prefix_clean);

    opens = FAKE_SD.dir_open_calls;
    stats = FAKE_SD.stat_calls;
    makes = FAKE_SD.dir_make_calls;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_dir_open(&E_SD, "/vdog/v~1", &d));
    TEST_ASSERT_NOT_EQUAL(VDOG_OK,
                          vdog_sd_dir_open(&E_SD, "/vdog/v~1/clips", &d));
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_stat(&E_SD, "/vdog/v~1", &st));
    TEST_ASSERT_NOT_EQUAL(VDOG_OK,
                          vdog_sd_stat(&E_SD, "/vdog/v~1/catalog.jsonl", &st));
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_ensure_prefix(&E_SD));
    TEST_ASSERT_EQUAL_UINT(opens, FAKE_SD.dir_open_calls);   /* ZERO driver */
    TEST_ASSERT_EQUAL_UINT(stats, FAKE_SD.stat_calls);
    TEST_ASSERT_EQUAL_UINT(makes, FAKE_SD.dir_make_calls);   /* nothing made*/
    TEST_ASSERT_EQUAL_UINT(0u, vdog_sd_dir_open_count(&E_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&E_SD));

    /* POSITIVE control: the same calls on a CLEAN prefix do reach the
     * driver — the refusal above is the prefix verdict, not a broken op.  */
    enum_down();
    enum_mount();
    seed_tree();
    opens = FAKE_SD.dir_open_calls;
    TEST_ASSERT_EQUAL_UINT8(1u, E_SD.prefix_clean);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&E_SD, E_ROOT, &d));
    TEST_ASSERT_EQUAL_UINT(opens + 1u, FAKE_SD.dir_open_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&E_SD, &d));
}
