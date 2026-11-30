/* test_vdog_sd_dirs.c — stage 1.5 directory/rename seam over the SAME
 * faked volume the 1.4 suite drives: mkdir, rename and the directory-
 * aware remove, each behind the full §1.4 gates (path hygiene, prefix,
 * QUALIFIED, live-handle refusal) with zero-driver-call proofs. The
 * frozen 309 cases are untouched; this TU adds only new symbols.       */

#include <string.h>

#include "unity.h"
#include "vdog_sd.h"
#include "fake_sd.h"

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
