/* test_vdog_sd_dirs.c — stage 1.5 directory/rename seam over the SAME
 * faked volume the 1.4 suite drives: mkdir, rename and the directory-
 * aware remove, each behind the full §1.4 gates (path hygiene, prefix,
 * QUALIFIED, live-handle refusal) with zero-driver-call proofs. The
 * frozen 309 cases are untouched; this TU adds only new symbols.       */

#include <string.h>

#include "unity.h"
#include "vdog_sd.h"
#include "fake_sd.h"
#ifndef ESP_PLATFORM
#include "esp_sd_stub.h" /* the SDK-emulation face is a HOST model          */
#include "ff.h"          /* FRESULT spellings for the R1-M3 drive cases     */
#endif

static vdog_sd_t D_SD;
static vdog_sd_config_t D_CFG;

#define DIR_ROOT "/vdog/v1"
#define DIR_C1 "/vdog/v1/clips/c1"

static void dup_mount(void)
{
    memset(&D_SD, 0, sizeof(D_SD));
    memset(&D_CFG, 0, sizeof(D_CFG));
    fake_sd_fill_config(&D_CFG, 1024u);
    D_CFG.record_prefix = DIR_ROOT "/";
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&D_SD, &D_CFG));
    fake_sd_bind_core(&D_SD);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&D_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&D_SD));
}

/* the mount point exists, the tree above a clip dir does not: build the
 * components the way the ensure-prefix walk does.                          */
static void seed_prefix_tree(void)
{
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir("/vdog"));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(DIR_ROOT));
}

static void seed_clips(void)
{
    seed_prefix_tree();
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(DIR_ROOT "/clips"));
}

static void seed(const char *name, const uint8_t *data, uint32_t len)
{
    /* seed_file answers with the table slot (>=0), like a create.       */
    TEST_ASSERT_TRUE(fake_sd_seed_file(name, data, len) >= 0);
}

/* ============================ mkdir ==================================== */

void test_dirs_mkdir_verdicts(void)
{
    unsigned before;
    dup_mount();
    seed_prefix_tree();
    before = FAKE_SD.dir_make_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mkdir(&D_SD, DIR_ROOT "/clips"));
    TEST_ASSERT_EQUAL_UINT(before + 1u, FAKE_SD.dir_make_calls);
    TEST_ASSERT_TRUE(fake_sd_dir_exists(DIR_ROOT "/clips"));
    /* the volume says EXISTS: honest, bounded verdict (ensure_prefix is
     * the idempotent layer; the raw wrapper never laundered it).        */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_EXISTS, vdog_sd_mkdir(&D_SD, DIR_ROOT "/clips"));
    /* f_mkdir is NOT recursive: the parent must already be there.       */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_FOUND,
                          vdog_sd_mkdir(&D_SD, DIR_ROOT "/a/b"));
    /* outside the record prefix: config-level refusal, zero driver.     */
    before = FAKE_SD.dir_make_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_mkdir(&D_SD, "/other/x"));
    /* path hygiene (plan v2 F4): traversal refuses, zero driver calls.  */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_mkdir(&D_SD, DIR_ROOT "/../evil"));
    TEST_ASSERT_EQUAL_UINT(before, FAKE_SD.dir_make_calls);
    /* unmounted session: the single §1.4 gate, not a duplicated one.    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&D_SD));
    before = FAKE_SD.dir_make_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
                          vdog_sd_mkdir(&D_SD, DIR_ROOT "/later"));
    TEST_ASSERT_EQUAL_UINT(before, FAKE_SD.dir_make_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
}

/* ============================ rename =================================== */

void test_dirs_rename_contract(void)
{
    uint8_t payload[8];
    uint8_t got[8];
    uint32_t n = 0u;
    vdog_sd_handle_t *h;
    unsigned i;
    for (i = 0u; i < 8u; ++i) {
        payload[i] = (uint8_t)(0xA0u + i);
    }
    dup_mount();
    seed_clips();
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(DIR_C1));
    seed(DIR_C1 "/a.tmp", payload, 8u);
    seed(DIR_C1 "/taken.bin", payload, 4u);

    /* honest publish face: tmp -> final moves the bytes, never copies.  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_rename(&D_SD, DIR_C1 "/a.tmp", DIR_C1 "/a.json"));
    TEST_ASSERT_FALSE(fake_sd_file_exists(DIR_C1 "/a.tmp"));
    TEST_ASSERT_TRUE(fake_sd_file_exists(DIR_C1 "/a.json"));
    h = fake_sd_hcell();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&D_SD, DIR_C1 "/a.json",
                                                          0u, 0u, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&D_SD, h, got, 8u, &n));
    TEST_ASSERT_EQUAL_UINT(8u, n);
    TEST_ASSERT_EQUAL_MEMORY(payload, got, 8u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&D_SD, h));

    /* missing source: bounded NOT_FOUND, nothing invented.              */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_FOUND,
                          vdog_sd_rename(&D_SD, DIR_C1 "/ghost", DIR_C1 "/g.json"));
    /* onto an incumbent: EXISTS (atomic-publish canary), never a
     * clobber — the incumbent survives byte-for-byte.                   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_EXISTS,
                          vdog_sd_rename(&D_SD, DIR_C1 "/a.json", DIR_C1 "/taken.bin"));
    TEST_ASSERT_TRUE(fake_sd_file_exists(DIR_C1 "/taken.bin"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
}

void test_dirs_rename_gates_zero_calls(void)
{
    uint8_t payload[4] = {1u, 2u, 3u, 4u};
    vdog_sd_handle_t *h;
    unsigned before;
    dup_mount();
    seed_clips();
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(DIR_C1));
    seed(DIR_C1 "/live.bin", payload, 4u);
    before = FAKE_SD.file_rename_calls;

    /* self-rename, exact and case-insensitive: caller confusion,
     * refused up front [v2 M5], never handed to the volume.             */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&D_SD, DIR_C1 "/live.bin", DIR_C1 "/live.bin"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&D_SD, DIR_C1 "/LIVE.BIN", DIR_C1 "/live.bin"));
    /* either side outside the prefix refuses.                           */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&D_SD, "/elsewhere/x", DIR_C1 "/y"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&D_SD, DIR_C1 "/live.bin", "/elsewhere/y"));
    /* renaming a LIVE-OPEN file is silent corruption: the core must
     * refuse it before the driver ever sees the call (plan 1.5 B2).     */
    h = fake_sd_hcell();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&D_SD, DIR_C1 "/live.bin",
                                                          0u, 1u, h));
    TEST_ASSERT_TRUE(fake_sd_file_is_open_test(DIR_C1 "/live.bin"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&D_SD, DIR_C1 "/live.bin", DIR_C1 "/gone.bin"));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.rename_open_violations);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&D_SD, h));
    TEST_ASSERT_EQUAL_UINT(before, FAKE_SD.file_rename_calls);
    /* degraded session: STATE gate, zero driver traffic.                */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&D_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
                          vdog_sd_rename(&D_SD, DIR_C1 "/live.bin", DIR_C1 "/x.bin"));
    TEST_ASSERT_EQUAL_UINT(before, FAKE_SD.file_rename_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
}

/* ============================ remove (dirs) ============================ */

void test_dirs_remove_model(void)
{
    uint8_t payload[4] = {9u, 8u, 7u, 6u};
    vdog_sd_handle_t *h;
    dup_mount();
    seed_clips();
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(DIR_C1));
    seed(DIR_C1 "/f1", payload, 4u);
    /* a non-empty directory refuses: files first, never an rm -rf.      */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED, vdog_sd_remove(&D_SD, DIR_C1));
    TEST_ASSERT_TRUE(fake_sd_dir_exists(DIR_C1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(&D_SD, DIR_C1 "/f1"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(&D_SD, DIR_C1));
    TEST_ASSERT_FALSE(fake_sd_dir_exists(DIR_C1));
    /* gone twice: honest NOT_FOUND (dispose loops tolerate this).       */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_FOUND, vdog_sd_remove(&D_SD, DIR_C1));
    /* remove of a live-open handle: core-level refusal, zero driver.    */
    seed(DIR_C1 "/open.bin", payload, 4u);
    h = fake_sd_hcell();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&D_SD, DIR_C1 "/open.bin",
                                                          0u, 1u, h));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_remove(&D_SD, DIR_C1 "/open.bin"));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.remove_open_violations);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&D_SD, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
}

/* ==================== ensure_prefix (plan 1.5 B3, R1-M1) ================ */

static vdog_sd_driver_t D_DRV_COPY; /* for the missing-vtable-entry case    */

static void dup_mount_cfg(const char *pfx, const char *qual,
                          const vdog_sd_driver_t *drv)
{
    memset(&D_SD, 0, sizeof(D_SD));
    memset(&D_CFG, 0, sizeof(D_CFG));
    fake_sd_fill_config(&D_CFG, 1024u);
    D_CFG.record_prefix = pfx;
    D_CFG.qualify_path = qual;
    if (drv != NULL) {
        D_CFG.drv = drv;
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&D_SD, &D_CFG));
    fake_sd_bind_core(&D_SD);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&D_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&D_SD));
}

void test_dirs_ensure_prefix_bad_config_zero_side_effects(void)
{
    /* [R1-M1] Every malformed prefix refuses with INVALID_ARG and ZERO
     * driver calls WHILE QUALIFIED: the whole prefix is validated in a
     * pure pass before the QUALIFIED gate and before a single dir_make,
     * so a bad config can never half-create a prefix tree (a retry at
     * a fixed t_us or a later boot would otherwise see stray dirs).     */
    static const char *const bad[] = {
        "vdog/v1/",        /* relative                                   */
        "/vdog//v1/",      /* empty element                              */
        "/vdog/./v1/",     /* dot element                                */
        "/vdog/../evil/",  /* traversal                                  */
        "/vdog\\v1\\",     /* backslash is NOT a separator here          */
        "/vdog_sd_qual.tmp/", /* collides with the qualify path          */
        "/vdog_sd_qual.tmp.000/" /* scratch-family collision             */
    };
    unsigned i;
    for (i = 0u; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        unsigned before;
        dup_mount_cfg(bad[i], NULL, NULL);
        before = FAKE_SD.dir_make_calls;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_ensure_prefix(&D_SD));
        TEST_ASSERT_EQUAL_UINT(before, FAKE_SD.dir_make_calls);
        TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&D_SD));
        /* nothing half-made: the walk never even started                 */
        TEST_ASSERT_FALSE(fake_sd_dir_exists("/vdog"));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
    }
}

void test_dirs_ensure_prefix_prequalified_refuses(void)
{
    /* The gate stays: a READY (never qualified) session refuses with
     * the §1.4 verdict and zero driver traffic — validation purity
     * never means "go make directories on a dead session".              */
    unsigned before;
    memset(&D_SD, 0, sizeof(D_SD));
    memset(&D_CFG, 0, sizeof(D_CFG));
    fake_sd_fill_config(&D_CFG, 1024u);
    D_CFG.record_prefix = DIR_ROOT "/";
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&D_SD, &D_CFG));
    before = FAKE_SD.dir_make_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED, vdog_sd_ensure_prefix(&D_SD));
    TEST_ASSERT_EQUAL_UINT(before, FAKE_SD.dir_make_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
}

void test_dirs_ensure_prefix_exists_ok(void)
{
    /* [v2 B3] An already-present component answers EXISTS: the walk
     * treats that as success, end to end.                               */
    dup_mount(); /* prefix DIR_ROOT "/" — tree absent below the mount    */
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir("/vdog"));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(DIR_ROOT));
    /* both components already exist: OK, not EXISTS-as-error            */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_ensure_prefix(&D_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&D_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_ensure_prefix(&D_SD)); /* twice */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
}

void test_dirs_ensure_prefix_missing_vtable(void)
{
    /* A driver face without the optional directory seam: bounded
     * NO_ENTRY, never a crash and never a silent OK.                    */
    D_DRV_COPY = *fake_sd_driver();
    D_DRV_COPY.dir_make = NULL;
    dup_mount_cfg(DIR_ROOT "/", NULL, &D_DRV_COPY);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_ENTRY, vdog_sd_ensure_prefix(&D_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&D_SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
}

/* ================= SDK-face drive honesty (R1-M3) =======================
 * f_mkdir/f_rename/f_unlink are the SAME emulation the IDF adapter calls:
 * every one of them must resolve ONLY drive-prefixed paths on OUR volume
 * (f_unlink always did — the review caught the new pair not doing it).  */

void test_dirs_sdk_face_drive_scoped(void)
{
#ifdef ESP_PLATFORM
    /* The f_* SDK-emulation face exists on the host only; the embedded
     * build qualifies this case at compile/link, it never runs.          */
    TEST_ASSERT_TRUE(1);
#else
    uint8_t payload[4] = {1u, 2u, 3u, 4u};
    vdog_sd_handle_t *h;
    unsigned ren_before, rem_before;
    dup_mount();
    seed_clips();
    esp_sd_stub_reset(); /* the SDK face answers on drive 0 (unregistered)  */
    ren_before = FAKE_SD.rename_open_violations;
    rem_before = FAKE_SD.remove_open_violations;

    /* unresolvable spellings never touch the model (R1-M3)              */
    TEST_ASSERT_EQUAL_INT(FR_NO_PATH, f_mkdir("/vdog/nope"));
    TEST_ASSERT_FALSE(fake_sd_dir_exists("/vdog/nope"));
    TEST_ASSERT_EQUAL_INT(FR_NO_PATH,
                          f_rename("/vdog/v1/a", "/vdog/v1/b"));
    TEST_ASSERT_EQUAL_INT(FR_NO_PATH, f_unlink("/vdog/v1/x"));

    /* drive-prefixed works exactly like the core's stripped paths        */
    TEST_ASSERT_EQUAL_INT(FR_OK, f_mkdir("0:/vdog/v1/sdkdir"));
    TEST_ASSERT_TRUE(fake_sd_dir_exists(DIR_ROOT "/sdkdir"));

    /* rename of an OPEN file reaching the SDK face is a structural
     * violation: counted, and refused by the model like a real volume.  */
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(DIR_C1));
    seed(DIR_C1 "/live.bin", payload, 4u);
    h = fake_sd_hcell();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&D_SD, DIR_C1 "/live.bin",
                                                           0u, 1u, h));
    TEST_ASSERT_EQUAL_UINT(ren_before, FAKE_SD.rename_open_violations);
    TEST_ASSERT_EQUAL_INT(FR_DENIED, f_rename("0:" DIR_C1 "/live.bin",
                                              "0:" DIR_C1 "/gone.bin"));
    TEST_ASSERT_EQUAL_UINT(ren_before + 1u, FAKE_SD.rename_open_violations);
    /* ... and the file really did not move                              */
    TEST_ASSERT_TRUE(fake_sd_file_exists(DIR_C1 "/live.bin"));
    TEST_ASSERT_FALSE(fake_sd_file_exists(DIR_C1 "/gone.bin"));

    /* same honesty for remove of an open file through the SDK face      */
    TEST_ASSERT_EQUAL_UINT(rem_before, FAKE_SD.remove_open_violations);
    TEST_ASSERT_EQUAL_INT(FR_DENIED, f_unlink("0:" DIR_C1 "/live.bin"));
    TEST_ASSERT_EQUAL_UINT(rem_before + 1u, FAKE_SD.remove_open_violations);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&D_SD, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
#endif /* ESP_PLATFORM */
}

/* ==================== parent-directory enforcement ===================== */

void test_dirs_parent_required_for_create(void)
{
    uint8_t payload[4] = {5u, 5u, 5u, 5u};
    vdog_sd_handle_t *h;
    dup_mount();
    seed_clips();
    /* the volume-level rule the writer depends on: a create under a
     * missing parent directory answers FR_NO_PATH, it NEVER silently
     * materialises the tree (that is how half-named clips happen).      */
    FAKE_SD.require_dirs = 1;
    h = fake_sd_hcell();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_FOUND,
                          vdog_sd_open_recording(&D_SD, DIR_C1 "/video.mjpg.part",
                                                 1u, 1u, h));
    /* seed the chain component by component (the ensure-prefix walk),
     * then the create lands.                                            */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_FOUND,
                          vdog_sd_open_recording(&D_SD, DIR_C1 "/video.mjpg.part",
                                                 1u, 1u, h));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(DIR_C1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&D_SD, DIR_C1 "/video.mjpg.part",
                                                          1u, 1u, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&D_SD, h, payload, 4u, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&D_SD, h));
    TEST_ASSERT_TRUE(fake_sd_file_exists(DIR_C1 "/video.mjpg.part"));
    FAKE_SD.require_dirs = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
}

/* ==================== [R4-F3] FatFs alias spellings ====================== */

void test_dirs_hygiene_refuses_fatfs_alias_spellings(void)
{
    /* The pinned ff.c (FF_FS_LOCK=0) folds "foo." and the generated
     * 8.3 "FOO~1EXT" alias onto the SAME directory entry — spellings the
     * case-folded string comparison in the open-path ledger and the
     * self-rename guard cannot tell apart. Hygiene therefore refuses
     * every alias notation with ZERO driver calls, so no alias can ever
     * rename or remove an open recording past those guards. */
    uint8_t payload[4] = {1u, 2u, 3u, 4u};
    vdog_sd_handle_t hv;
    vdog_sd_handle_t *h = &hv;
    unsigned dm, rn, del;

    dup_mount();
    seed_clips(); /* the tree above c1, exactly as the rename cases seed  */
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(DIR_C1));
    seed(DIR_C1 "/live.bin", payload, 4u);
    dm = FAKE_SD.dir_make_calls;
    rn = FAKE_SD.file_rename_calls;
    del = FAKE_SD.file_remove_calls;

    /* trailing-dot elements alias the plain name on the volume          */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_remove(&D_SD, DIR_C1 "/live."));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&D_SD, DIR_C1 "/live.", DIR_C1 "/gone.bin"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&D_SD, DIR_C1 "/fresh.bin", DIR_C1 "/live."));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_mkdir(&D_SD, DIR_ROOT "/logs."));
    /* 8.3 short-name tilde spellings alias the generated 8x3 entry      */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_remove(&D_SD, DIR_C1 "/LIVE~1BIN"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_mkdir(&D_SD, DIR_ROOT "/CLIPS~1"));
    /* the open side too: an alias can never BECOME a recording          */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_open_recording(&D_SD, DIR_C1 "/live.", 1u, 1u, h));

    /* every refusal above answered with ZERO driver calls               */
    TEST_ASSERT_EQUAL_UINT(dm, FAKE_SD.dir_make_calls);
    TEST_ASSERT_EQUAL_UINT(rn, FAKE_SD.file_rename_calls);
    TEST_ASSERT_EQUAL_UINT(del, FAKE_SD.file_remove_calls);
    TEST_ASSERT_TRUE(fake_sd_file_exists(DIR_C1 "/live.bin"));

    /* canonical spellings are untouched by the new rules                */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mkdir(&D_SD, DIR_ROOT "/clips/sub9"));
    TEST_ASSERT_TRUE(fake_sd_dir_exists(DIR_ROOT "/clips/sub9"));
    TEST_ASSERT_EQUAL_UINT(dm + 1u, FAKE_SD.dir_make_calls);
}

/* ==================== [R5-2] normalization-complete hygiene ============== */

void test_dirs_hygiene_refuses_space_and_control_aliases(void)
{
    /* The pinned ff.c normalizes a component BEFORE resolving it: "Snip
     * off trailing spaces and dots if exist" (ff.c:2940) and "Remove
     * leading spaces" (ff.c:2949), while IsTerminator() (ff.c:53/2915)
     * ends the name at ANY byte below ' '. So "live.bin", "live.bin ",
     * " live.bin", "live.bin." and "live\tbin" ALL name the same
     * directory entry — and with FF_FS_LOCK = 0 only the case-folded
     * STRING comparison of the open-path ledger stands between such an
     * alias and renaming an OPEN recording. Hygiene refuses every one of
     * those spellings with ZERO driver calls. (Round 4 refused the dot
     * and tilde faces; this closes the space and control-byte faces.) */
    uint8_t payload[4] = {1u, 2u, 3u, 4u};
    vdog_sd_handle_t hv;
    vdog_sd_handle_t *h = &hv;
    vdog_sd_handle_t bad; /* cell for the refused alias opens            */
    unsigned dm, rn, del;

    dup_mount();
    seed_clips();
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(DIR_C1));
    seed(DIR_C1 "/live.bin", payload, 4u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_open_recording(&D_SD, DIR_C1 "/live.bin",
                                                 0u, 1u, h)); /* open for write */
    dm = FAKE_SD.dir_make_calls;
    rn = FAKE_SD.file_rename_calls;
    del = FAKE_SD.file_remove_calls;

    /* trailing spaces alias the plain name                              */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_remove(&D_SD, DIR_C1 "/live.bin "));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_remove(&D_SD, DIR_C1 "/live.bin   "));
    /* leading spaces alias it too                                        */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&D_SD, DIR_C1 "/ live.bin",
                                         DIR_C1 "/gone.bin"));
    /* mixed dot+space tails (normalization strips BOTH)                  */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&D_SD, DIR_C1 "/fresh.bin",
                                         DIR_C1 "/live.bin. "));
    /* control bytes terminate the FatFs name: "live\tbin" == "live"      */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_remove(&D_SD, DIR_C1 "/live\tbin"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_mkdir(&D_SD, DIR_ROOT "/logs\t"));
    /* directory-component aliases aim at the OPEN recording's own dir    */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_mkdir(&D_SD, DIR_ROOT "/clips /sub"));
    /* the open side too: an alias can never BECOME a recording           */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_open_recording(&D_SD, DIR_C1 "/live.bin ",
                                                 1u, 1u, &bad));
    /* a refused open leaves its out-cell cleared — never a live handle   */
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)bad.magic);

    /* every refusal answered with ZERO driver calls, recording intact    */
    TEST_ASSERT_EQUAL_UINT(dm, FAKE_SD.dir_make_calls);
    TEST_ASSERT_EQUAL_UINT(rn, FAKE_SD.file_rename_calls);
    TEST_ASSERT_EQUAL_UINT(del, FAKE_SD.file_remove_calls);
    TEST_ASSERT_TRUE(fake_sd_file_exists(DIR_C1 "/live.bin"));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&D_SD, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
}

void test_dirs_ensure_prefix_refuses_alias_spellings(void)
{
    /* The configured prefix walks the SAME canonical-name rules as every
     * path entry point [R5-2]: a component FatFs would normalize is a
     * CONFIGURATION alias that could name the very directory an open
     * recording lives in, so the pure pass refuses it with INVALID_ARG
     * and zero dir_make — never a half-created alias tree. */
    static const char *const alias[] = {
        "/vdog/v1 /",     /* trailing space on the last component         */
        "/vdog/ v1/",     /* leading space                                */
        "/vdog/v1./",     /* trailing dot (Round 4 face, same rule set)   */
        "/vdog/LOGS~1/",  /* 8.3 short-name alias                         */
        "/vdog/v\t1/"     /* control byte terminates the FatFs name       */
    };
    unsigned i;
    for (i = 0u; i < sizeof(alias) / sizeof(alias[0]); ++i) {
        unsigned before;
        dup_mount_cfg(alias[i], NULL, NULL);
        before = FAKE_SD.dir_make_calls;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_ensure_prefix(&D_SD));
        TEST_ASSERT_EQUAL_UINT(before, FAKE_SD.dir_make_calls);
        TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&D_SD));
        TEST_ASSERT_FALSE(fake_sd_dir_exists("/vdog")); /* nothing half-made */
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
    }
    /* the canonical spelling still works through the same walk           */
    dup_mount_cfg("/vdog/v1/", NULL, NULL);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_ensure_prefix(&D_SD));
    TEST_ASSERT_TRUE(fake_sd_dir_exists("/vdog"));
    TEST_ASSERT_TRUE(fake_sd_dir_exists(DIR_ROOT));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
}

/* ==================== [R6-3] OEM bytes & open-parent custody ============= */

void test_dirs_hygiene_refuses_nonascii_bytes(void)
{
    /* The pinned FatFs compares names through the CP437 OEM uppercase
     * table, so bytes >= 0x80 (and DEL 0x7F) can fold onto spellings the
     * core's ASCII-only case fold in the open-path ledger cannot
     * reproduce — an alias the ledger would not recognise [R6-3]. The
     * canonical element rule is therefore printable ASCII (0x20..0x7E)
     * and nothing else: every non-printable byte refuses at hygiene with
     * ZERO driver calls, across every entry point AND the prefix walk. */
    static const char *oem[] = {
        "/live\x80.bin",  /* CP437 box-drawing byte mid-name              */
        "/live.bin\xFF",  /* trailing OEM byte                            */
        "/live\x7F.bin",  /* DEL                                          */
        "/\xA0live.bin"   /* leading NBSP-lookalike OEM byte              */
    };
    uint8_t payload[4] = {1u, 2u, 3u, 4u};
    vdog_sd_handle_t hv;
    vdog_sd_handle_t *h = &hv;
    unsigned dm, rn, del, i;

    dup_mount();
    seed_clips();
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(DIR_C1));
    seed(DIR_C1 "/live.bin", payload, 4u);
    dm = FAKE_SD.dir_make_calls;
    rn = FAKE_SD.file_rename_calls;
    del = FAKE_SD.file_remove_calls;

    for (i = 0u; i < sizeof(oem) / sizeof(oem[0]); ++i) {
        char path[VDOG_SD_PATH_MAX + 1u];
        strcpy(path, DIR_C1);
        strcat(path, oem[i]);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                              vdog_sd_open_recording(&D_SD, path, 1u, 1u, h));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_remove(&D_SD, path));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                              vdog_sd_rename(&D_SD, path, DIR_C1 "/gone.bin"));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                              vdog_sd_rename(&D_SD, DIR_C1 "/fresh.bin", path));
        strcpy(path, DIR_ROOT);
        strcat(path, oem[i]);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_mkdir(&D_SD, path));
    }
    /* every refusal answered with ZERO driver calls, volume untouched    */
    TEST_ASSERT_EQUAL_UINT(dm, FAKE_SD.dir_make_calls);
    TEST_ASSERT_EQUAL_UINT(rn, FAKE_SD.file_rename_calls);
    TEST_ASSERT_EQUAL_UINT(del, FAKE_SD.file_remove_calls);
    TEST_ASSERT_TRUE(fake_sd_file_exists(DIR_C1 "/live.bin"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));

    /* the configured prefix walk holds the SAME rule [R6-3]              */
    dup_mount_cfg("/vdog/v1\x80/", NULL, NULL);
    dm = FAKE_SD.dir_make_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_ensure_prefix(&D_SD));
    TEST_ASSERT_EQUAL_UINT(dm, FAKE_SD.dir_make_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&D_SD));
    TEST_ASSERT_FALSE(fake_sd_dir_exists("/vdog/v1\x80")); /* never made */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
}

void test_dirs_rename_remove_refuse_open_parent(void)
{
    /* Exact path equality in the open-path ledger is not enough: with
     * FF_FS_LOCK = 0 the volume happily moves a CONTAINING directory
     * out from under an open recording, stranding the handle's absolute
     * path in the ledger [R6-3]. rename (either direction) and remove
     * must refuse any candidate that is a case-folded ANCESTOR directory
     * of a live open path — zero driver calls, handle intact. */
    uint8_t payload[4] = {9u, 8u, 7u, 6u};
    uint8_t more[4] = {1u, 1u, 2u, 3u};
    vdog_sd_handle_t hv;
    vdog_sd_handle_t *h = &hv;
    unsigned rn, del;

    dup_mount();
    seed_clips();
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir(DIR_C1));
    seed(DIR_C1 "/live.bin", payload, 4u);
    seed(DIR_ROOT "/fresh.bin", payload, 4u);
    seed(DIR_ROOT "/other.bin", payload, 4u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_open_recording(&D_SD, DIR_C1 "/live.bin",
                                                 0u, 1u, h));
    rn = FAKE_SD.file_rename_calls;
    del = FAKE_SD.file_remove_calls;

    /* renaming the immediate parent away: refused, zero driver calls     */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&D_SD, DIR_C1, DIR_ROOT "/clips/seg2"));
    /* renaming INTO the open recording's directory: refused too          */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&D_SD, DIR_ROOT "/fresh.bin", DIR_C1));
    /* a grandparent too — the case-folded spelling is the same directory */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&D_SD, "/VDOG/V1/CLIPS/C1",
                                         DIR_ROOT "/clips/seg3"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_rename(&D_SD, DIR_ROOT "/clips",
                                         DIR_ROOT "/clips_moved"));
    /* removing a directory that contains the open recording: refused     */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sd_remove(&D_SD, DIR_C1));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sd_remove(&D_SD, DIR_ROOT "/clips"));

    TEST_ASSERT_EQUAL_UINT(rn, FAKE_SD.file_rename_calls);
    TEST_ASSERT_EQUAL_UINT(del, FAKE_SD.file_remove_calls);
    TEST_ASSERT_TRUE(fake_sd_file_exists(DIR_C1 "/live.bin"));

    /* the open handle is fully intact: it still writes and closes        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&D_SD, h, more, 4u, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&D_SD, h));

    /* with no open descendant, the same renames/removes still work       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_rename(&D_SD, DIR_ROOT "/other.bin",
                                         DIR_ROOT "/other2.bin"));
    TEST_ASSERT_EQUAL_UINT(rn + 1u, FAKE_SD.file_rename_calls);
    TEST_ASSERT_TRUE(fake_sd_file_exists(DIR_ROOT "/other2.bin"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&D_SD));
}
