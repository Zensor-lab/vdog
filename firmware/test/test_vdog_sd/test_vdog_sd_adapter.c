/*
 * Real-adapter suite (package 1.4 Part A, plan A4).
 *
 * Compiles the TARGET adapter source (components/vdog_sd/vdog_sd_idf.c)
 * into the native binary against the host SDK emulation (esp_sd_stub.c) and
 * drives the behaviors that only production code can prove: the raw-init
 * rollback ladder, the split raw/filesystem mount (plan v2 F2 — a refused
 * card never reaches a mount call), the mount config's
 * format_if_mount_failed = false invariant, the FatFs file ops including the
 * shrink/extend-zero truncate, and the bus/host teardown on unmount.
 * Bodies compile out for the embedded compile-only battery (ESP_PLATFORM);
 * the functions stay defined so the shared runner links on both sides.
 */
#include <unity.h>

#include "../../components/vdog_sd/vdog_sd_idf.h"

#ifndef ESP_PLATFORM

#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "esp_err.h"
#include "esp_sd_stub.h"
#include "esp_vfs_fat.h"
#include "fake_sd.h"
#include "ff.h"
#include "sdmmc_cmd.h"
#include "vfs_fat_internal.h"

/* THE REAL adapter translation unit, host-compiled against the SDK
 * emulation above: everything below runs production code, not a model.
 * Embedded builds exclude this (the component builds it separately on
 * target; a second copy would collide). */
#include "../../components/vdog_sd/vdog_sd_idf.c"

static vdog_sd_idf_t A;

static void adapter_up(void)
{
    /* The adapter owns one process-wide driver context (one physical
     * socket), so each case first lets a shutdown release whatever the
     * previous case left on the bus — BEFORE the counters are zeroed, so
     * the assertions below count only this case's calls. */
    memset(&A, 0, sizeof(A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_shutdown(&A));
    fake_sd_reset();
    esp_sd_stub_reset();
    vdog_sd_idf_host_reset_quarantine(); /* process-wide R3-2 pool per case */
    /* A crashed-early case may have left the core's pad token held by
     * the SD side; drain it so every case starts from a free pad.       */
    if (vdog_sd_led_owner(&A.core.led) == VDOG_SD_LED_SD) {
        (void)vdog_sd_led_release(&A.core.led, VDOG_SD_LED_SD,
                                  A.core.led_token);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_setup(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READY, vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&A.core.led));
}

void test_adapter_mount_qualified_never_formats(void)
{
    const vdog_sd_idf_diag_t *d;
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&A.core));
    /* THE invariant: the mount config the production code handed the IDF
     * stack had format_if_mount_failed = false, and the emulation recorded
     * exactly that. A failed mount therefore cannot format anything. */
    TEST_ASSERT_EQUAL_INT(0, FAKE_SD.sdk_format_flag);
    d = vdog_sd_idf_diag();
    TEST_ASSERT_EQUAL_INT(0, d->last_mount_config_format_if_mount_failed);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SD_IDF_MAX_FILES, d->last_mount_config_max_files);
    /* one raw bring-up, one filesystem mount, both in that order */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_spi_bus_init_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_host_init_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_dev_init_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_card_init_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_vfs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(2u, FAKE_SD.sdk_read_sectors_calls); /* MBR + VBR */
    /* the reviewed pins are what reached the driver */
    TEST_ASSERT_EQUAL_INT(7, FAKE_SD.sdk_bus_sclk);
    TEST_ASSERT_EQUAL_INT(8, FAKE_SD.sdk_bus_miso);
    TEST_ASSERT_EQUAL_INT(9, FAKE_SD.sdk_bus_mosi);
    TEST_ASSERT_EQUAL_INT(21, FAKE_SD.sdk_bus_cs);
    /* and the qualification scratch file was created and removed */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.file_remove_calls);
    TEST_ASSERT_TRUE(fake_sd_exists(VDOG_SD_QUALIFY_PATH) == 0);
}

void test_adapter_no_card_rollback(void)
{
    adapter_up();
    FAKE_SD.present = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_CARD, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, vdog_sd_state(&A.core));
    /* the raw-init ladder unwinds in full: device, host driver and bus all
     * released, so a retry (or the LED reclaiming GPIO21) is not blocked */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_dev_remove_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_host_deinit_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_spi_bus_free_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_vfs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&A.core.led));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    FAKE_SD.present = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&A.core));
}

void test_adapter_exfat_zero_mount_calls(void)
{
    adapter_up();
    fake_sd_scenario_exfat_superfloppy();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_UNSUPPORTED, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_FS_EXFAT, vdog_sd_last_fs_detail(&A.core));
    /* plan v2 F2 through production code: classification happened on raw
     * reads, so the filesystem layer was never entered at all */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_read_sectors_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_vfs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_fat_info_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_write_calls);
    /* and the raw half still came down cleanly */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_spi_bus_free_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&A.core.led));
}

void test_adapter_unformatted_zero_mount_calls(void)
{
    adapter_up();
    fake_sd_scenario_unformatted();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_vfs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CORRUPT_FS, vdog_sd_state(&A.core));
}

void test_adapter_capacity_sanity(void)
{
    vdog_sd_capacity_t cap;
    adapter_up();
    FAKE_SD.fs_free = FAKE_SD.fs_total + 1ull;   /* driver lies            */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CAPACITY, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CAP_FAIL, vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(0, vdog_sd_capacity(&A.core, &cap));
    TEST_ASSERT_EQUAL_UINT64(0ull, cap.allocated_bytes); /* no underflow    */
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
    FAKE_SD.fs_free = FAKE_SD.fs_total - 4096ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&A.core, &cap));
}

/* ---- [S1.8A] the volume re-read through the REAL SDK call (§6.1) --------
 * These three run production code: the adapter's fs_capacity entry, its
 * two-transaction "is the card still there" probe, and the base path it
 * questions.  Deleting drv_fs_capacity from the vtable tail — the shape
 * that would leave a pruner permanently unable to price anything — reddens
 * the first case, which is exactly why it is pinned here and not only in
 * the core suite (the core suite cannot see the wiring).                  */

void test_adapter_capacity_refresh_asks_the_volume_once(void)
{
    vdog_sd_capacity_t cap;

    int asks;

    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    /* Mount pays its own capacity sanity; what matters is that ONE more
     * question is asked per refresh, and exactly that many.               */
    asks = FAKE_SD.sdk_fat_info_calls;
    FAKE_SD.fs_total = 4000000000ull;
    FAKE_SD.fs_free = 250000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_capacity_refresh(&A.core));
    TEST_ASSERT_EQUAL_UINT((unsigned)(asks + 1),
                           (unsigned)FAKE_SD.sdk_fat_info_calls);
    /* It asked OUR volume, not another mount point on the same card.     */
    TEST_ASSERT_EQUAL_STRING(VDOG_SD_IDF_BASE_PATH,
                             FAKE_SD.sdk_fat_info_base);
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&A.core, &cap));
    TEST_ASSERT_EQUAL_UINT64(4000000000ull, cap.total_bytes);
    TEST_ASSERT_EQUAL_UINT64(250000000ull, cap.free_bytes);
    TEST_ASSERT_EQUAL_UINT64(3750000000ull, cap.allocated_bytes);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(4096u, cap.bytes_per_cluster,
                                   "geometry survives a volume re-read");
}

void test_adapter_capacity_refresh_dead_card_is_no_card(void)
{
    int asks;
    int reads;

    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    asks = FAKE_SD.sdk_fat_info_calls;
    reads = FAKE_SD.sdk_read_sectors_calls;
    esp_sd_stub_fat_info_rc = ESP_FAIL;      /* the re-read is refused     */
    esp_sd_stub_get_status_rc = ESP_ERR_TIMEOUT; /* and CMD13 goes quiet   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_CARD,
                          vdog_sd_capacity_refresh(&A.core));
    TEST_ASSERT_EQUAL_UINT((unsigned)VDOG_SD_NO_CARD,
                           (unsigned)vdog_sd_state(&A.core));
    /* A card that will not answer status is GONE: the probe paid its one
     * CMD13 and never paid a data read, so the mount-time read count
     * stands. One extra read here would mean the probe ran on anyway.     */
    TEST_ASSERT_EQUAL_UINT((unsigned)(asks + 1),
                           (unsigned)FAKE_SD.sdk_fat_info_calls);
    TEST_ASSERT_EQUAL_UINT((unsigned)reads,
                           (unsigned)FAKE_SD.sdk_read_sectors_calls);
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)FAKE_SD.sdk_vfs_unmount_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&A.core.led));
}


void test_adapter_capacity_refresh_refuses_a_lie_untouched(void)
{
    vdog_sd_capacity_t cap;
    uint64_t good_total, good_free, good_alloc, good_usable;
    int asks;

    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&A.core, &cap));
    good_total = cap.total_bytes;
    good_free = cap.free_bytes;
    good_alloc = cap.allocated_bytes;
    good_usable = cap.usable_bytes;
    asks = FAKE_SD.sdk_fat_info_calls;
    FAKE_SD.fs_free = FAKE_SD.fs_total + 1ull; /* the SDK answers a lie     */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CAPACITY,
                          vdog_sd_capacity_refresh(&A.core));
    TEST_ASSERT_EQUAL_UINT((unsigned)(asks + 1),
                           (unsigned)FAKE_SD.sdk_fat_info_calls);
    /* Every figure the pruner would price against is byte-for-byte what it
     * was: a lie updates nothing and is not even reported as a driver
     * verdict (the SDK answered ESP_OK; the CORE computed the refusal).   */
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_capacity(&A.core, &cap));
    TEST_ASSERT_EQUAL_UINT64(good_total, cap.total_bytes);
    TEST_ASSERT_EQUAL_UINT64(good_free, cap.free_bytes);
    TEST_ASSERT_EQUAL_UINT64(good_alloc, cap.allocated_bytes);
    TEST_ASSERT_EQUAL_UINT64(good_usable, cap.usable_bytes);
    TEST_ASSERT_EQUAL_INT(0, vdog_sd_idf_diag()->last_capacity_err);
    TEST_ASSERT_EQUAL_UINT((unsigned)VDOG_SD_QUALIFIED,
                           (unsigned)vdog_sd_state(&A.core));
}

void test_adapter_capacity_refresh_alive_card_fault_stays_io(void)
{
    int asks;
    int reads;

    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    asks = FAKE_SD.sdk_fat_info_calls;
    reads = FAKE_SD.sdk_read_sectors_calls;
    esp_sd_stub_fat_info_rc = ESP_FAIL;      /* refused ...               */
    esp_sd_stub_get_status_rc = ESP_OK;      /* ... but CMD13 AND data do
                                              * answer: a transport fault,
                                              * not a vanished card        */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_capacity_refresh(&A.core));
    TEST_ASSERT_EQUAL_UINT((unsigned)VDOG_SD_IO_FAULT,
                           (unsigned)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_UINT((unsigned)(asks + 1),
                           (unsigned)FAKE_SD.sdk_fat_info_calls);
    /* the probe really ran: exactly one data read on top of the reads the
     * mount itself paid                                                   */
    TEST_ASSERT_EQUAL_UINT((unsigned)(reads + 1),
                           (unsigned)FAKE_SD.sdk_read_sectors_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&A.core.led));
}


void test_adapter_recording_io(void)
{
    vdog_sd_handle_t *h = NULL;
    static uint8_t payload[3000];
    static uint8_t readback[3000];
    uint32_t written = 0u, got = 99u;
    uint64_t sz = 0ull;
    unsigned i;
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    for (i = 0u; i < sizeof(payload); ++i) {
        payload[i] = (uint8_t)((i * 17u) + 3u);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&A.core,
        "/recordings/field-run.bin", 1, 1, (h = fake_sd_hcell())));
    /* the path the driver actually saw is the mounted volume's */
    TEST_ASSERT_EQUAL_STRING("/recordings/field-run.bin", FAKE_SD.last_open_path);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&A.core, h, payload, (uint32_t)sizeof(payload), &written));
    TEST_ASSERT_EQUAL_UINT(sizeof(payload), written);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_flush(&A.core, h));
    TEST_ASSERT_EQUAL_UINT(3u, FAKE_SD.file_sync_calls); /* qualify + flush
                                                  * + close-flush (R1-4)   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&A.core, h, &sz));
    TEST_ASSERT_EQUAL_UINT64(3000ull, sz);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&A.core, h, 0ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_read(&A.core, h, readback, (uint32_t)sizeof(readback), &got));
    TEST_ASSERT_EQUAL_UINT(sizeof(readback), got);
    TEST_ASSERT_EQUAL_MEMORY(payload, readback, sizeof(payload));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&A.core, h));
    {
        const fsd_file_t *f = fake_sd_find_file("/recordings/field-run.bin");
        TEST_ASSERT_NOT_NULL(f);
        TEST_ASSERT_EQUAL_UINT(1u, f->was_created);
        TEST_ASSERT_EQUAL_MEMORY(payload, f->data, sizeof(payload));
    }
    /* the pad gate is enforced through the adapter too, and the removal
     * forward reaches the portable core */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_REFUSE,
        vdog_sd_idf_allow_led_effect(&A, VDOG_SD_LED_EFFECT_HEARTBEAT));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_notify_card_removed(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

void test_adapter_truncate_semantics(void)
{
    vdog_sd_handle_t *h = NULL;
    uint8_t buf[100];
    uint8_t rb[60];
    uint32_t written = 0u, got = 0u;
    uint64_t sz = 999ull;
    unsigned i;
    for (i = 0u; i < sizeof(buf); ++i) { buf[i] = (uint8_t)(200u - i); }
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&A.core,
        "/recordings/trim.bin", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&A.core, h, buf, 100u, &written));
    /* shrink: seek+truncate at the target, never a rewrite */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_truncate(&A.core, h, 40ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&A.core, h, &sz));
    TEST_ASSERT_EQUAL_UINT64(40ull, sz);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&A.core, h, 0ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&A.core, h, rb, 60u, &got));
    TEST_ASSERT_EQUAL_UINT(40u, got);                     /* truncated end  */
    TEST_ASSERT_EQUAL_MEMORY(buf, rb, 40u);
    /* extend: the gap is zeros, written from the measured end */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_truncate(&A.core, h, 90ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&A.core, h, &sz));
    TEST_ASSERT_EQUAL_UINT64(90ull, sz);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&A.core, h, 40ull));
    got = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&A.core, h, rb, 50u, &got));
    TEST_ASSERT_EQUAL_UINT(50u, got);
    for (i = 0u; i < 50u; ++i) { TEST_ASSERT_EQUAL_UINT8(0u, rb[i]); }
    /* beyond the FAT32 single-file limit: refused, driver untouched */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_RANGE,
        vdog_sd_truncate(&A.core, h, VDOG_SD_FAT32_MAX_BYTES + 1ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&A.core, h));
}

void test_adapter_unmount_releases_bus(void)
{
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READY, vdog_sd_state(&A.core));
    /* the VFS unmount owns the device release; the adapter still frees the
     * host driver and the bus exactly once each */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_vfs_unmount_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_host_deinit_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_spi_bus_free_calls);
    /* exactly one device release: the VFS unmount owns it, and the
     * adapter's card teardown does not repeat it */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_dev_remove_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&A.core.led));
    /* the pad is usable by an LED effect again through the adapter forward */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_idf_allow_led_effect(&A, VDOG_SD_LED_EFFECT_BLINK));
    /* shutdown forgets the configuration */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_shutdown(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_UNINIT, vdog_sd_state(&A.core));
}

void test_adapter_mount_failure_flag_stays_false(void)
{
    adapter_up();
    FAKE_SD.sdk_mount_rc = ESP_ERR_NO_MEM;   /* the classic "format it?" trap */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_DRIVER, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READY, vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(0, FAKE_SD.sdk_format_flag);
    TEST_ASSERT_EQUAL_INT(0, vdog_sd_idf_diag()->last_mount_config_format_if_mount_failed);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_open_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    FAKE_SD.sdk_mount_rc = ESP_OK;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(0, FAKE_SD.sdk_format_flag);
}

/* ---- review round 1: drive-prefixed paths, applied bus, bounded full --- */

/* Reviewer BLOCKER B1: raw f_* calls take FatFs volume paths ("<pdrv>:
 * /..."), never the VFS base. The emulation refuses any other spelling,
 * so this also pins that the adapter asks the MOUNTED context for its
 * real drive number instead of hard-coding anything. */
void test_adapter_mount_uses_drive_prefixed_paths(void)
{
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    { /* R4-4: candidate family name "<drive>:/<qualify>.NNN", same file
       * opened and removed; the tag is exactly three digits.             */
        const char *pre = "0:/vdog_sd_qual.tmp.";
        size_t pl = strlen(pre);
        TEST_ASSERT_EQUAL_INT(0, strncmp(FAKE_SD.sdk_last_open_full, pre, pl));
        TEST_ASSERT_EQUAL_INT((int)(pl + 3u),
                              (int)strlen(FAKE_SD.sdk_last_open_full));
        TEST_ASSERT_TRUE(FAKE_SD.sdk_last_open_full[pl] >= '0' &&
                         FAKE_SD.sdk_last_open_full[pl] <= '9');
        TEST_ASSERT_TRUE(FAKE_SD.sdk_last_open_full[pl + 1u] >= '0' &&
                         FAKE_SD.sdk_last_open_full[pl + 1u] <= '9');
        TEST_ASSERT_TRUE(FAKE_SD.sdk_last_open_full[pl + 2u] >= '0' &&
                         FAKE_SD.sdk_last_open_full[pl + 2u] <= '9');
        TEST_ASSERT_EQUAL_STRING(FAKE_SD.sdk_last_open_full,
                                 FAKE_SD.sdk_last_unlink_full);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* Reviewer MAJOR M6: CONFIGURED must mean APPLIED. The SDK default is
 * 20 MHz; the suite proves card init received the reviewed 10 MHz, the
 * explicit CS pull-up, and the medium-status check that makes a pulled
 * card observable through FatFs at all. */
void test_adapter_applies_configured_bus(void)
{
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(10000, FAKE_SD.sdk_host_max_freq_khz);
    TEST_ASSERT_EQUAL_INT((int)(VDOG_SD_IDF_SPI_HZ / 1000u),
                          FAKE_SD.sdk_host_max_freq_khz);
    TEST_ASSERT_EQUAL_INT(3300, FAKE_SD.sdk_host_io_voltage_milli);
    TEST_ASSERT_EQUAL_INT(1, FAKE_SD.sdk_disk_status_check);
    TEST_ASSERT_EQUAL_INT(1, vdog_sd_idf_diag()->last_mount_config_disk_status_check);
    TEST_ASSERT_EQUAL_INT(1, FAKE_SD.sdk_dev_cd_nc);
    TEST_ASSERT_EQUAL_INT(1, FAKE_SD.sdk_dev_wp_nc);
    TEST_ASSERT_EQUAL_INT(1, FAKE_SD.sdk_pullup_calls);
    TEST_ASSERT_EQUAL_INT(21, FAKE_SD.sdk_pullup_pin);
    TEST_ASSERT_EQUAL_INT((int)GPIO_PULLUP_ONLY, FAKE_SD.sdk_pullup_mode);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* Reviewer BLOCKER B2: a full volume has ONE face on the pinned stack —
 * FR_OK with a short byte count. It must be the bounded OUT_OF_SPACE
 * answer, never an I/O fault that tears the session down. */
void test_adapter_volume_full_is_bounded(void)
{
    vdog_sd_handle_t *h = NULL;
    vdog_sd_stats_t st;
    uint8_t buf[1024];
    uint32_t written = 0u;
    unsigned i;
    for (i = 0u; i < sizeof(buf); ++i) { buf[i] = (uint8_t)i; }
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    esp_sd_stub_f_write_short = 100; /* f_write "succeeds" 924 of 1024     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&A.core,
        "/recordings/full.bin", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_OUT_OF_SPACE,
        vdog_sd_write(&A.core, h, buf, (uint32_t)sizeof(buf), &written));
    /* bounded: still QUALIFIED, session usable, counter moved */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_SD, (int)vdog_sd_led_owner(&A.core.led));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&A.core, &st));
    TEST_ASSERT_TRUE(st.out_of_space >= 1u);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_unmount_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&A.core, h));
    esp_sd_stub_f_write_short = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* Reviewer MAJOR M4: a capacity-query failure AFTER a successful mount
 * must roll the mount back (volume, card, host, bus) — never wedge the
 * socket until reboot. And the next mount must still work. */
void test_adapter_fat_info_fail_rolls_back(void)
{
    adapter_up();
    esp_sd_stub_fat_info_rc = ESP_FAIL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_vfs_unmount_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_dev_remove_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_host_deinit_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_spi_bus_free_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, (int)vdog_sd_led_owner(&A.core.led));
    /* recoverable: same handle mounts cleanly once the fault clears */
    esp_sd_stub_fat_info_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A)); /* recovery   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* Reviewer MAJOR D: the raw-init rollback ladder proven at EVERY step
 * (previously only card_init failure was injected). Each failing step
 * must release exactly what earlier steps acquired — no more, no less. */
void test_adapter_init_ladder_bus_fail(void)
{
    adapter_up();
    FAKE_SD.sdk_bus_init_rc = ESP_FAIL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_spi_bus_init_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_host_init_calls); /* never got there */
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_dev_init_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_card_init_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_spi_bus_free_calls); /* nothing held */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, (int)vdog_sd_led_owner(&A.core.led));
    FAKE_SD.sdk_bus_init_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A)); /* recovery   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

void test_adapter_init_ladder_host_fail(void)
{
    adapter_up();
    FAKE_SD.sdk_host_init_rc = ESP_ERR_INVALID_STATE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_host_init_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_dev_init_calls);
    /* bus was acquired -> exactly one free; nothing else to release      */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_spi_bus_free_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_host_deinit_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_dev_remove_calls);
    FAKE_SD.sdk_host_init_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A)); /* recovery   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

void test_adapter_init_ladder_dev_fail(void)
{
    adapter_up();
    FAKE_SD.sdk_dev_init_rc = ESP_ERR_INVALID_STATE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_dev_init_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_card_init_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_dev_remove_calls); /* never attached */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_host_deinit_calls); /* host held    */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.sdk_spi_bus_free_calls); /* bus held    */
    FAKE_SD.sdk_dev_init_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A)); /* recovery   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* Reviewer MAJOR C (mutation M5b): truncate-to-ZERO must actually
 * position the pointer first — a lying f_truncate at ptr==0 (a no-op on
 * the pinned ff.c) must be caught. */
void test_adapter_truncate_zero_positions_first(void)
{
    vdog_sd_handle_t *h = NULL;
    uint8_t buf[100];
    uint8_t rb[16];
    uint32_t written = 0u, got = 99u;
    uint64_t sz = 999ull;
    unsigned i;
    for (i = 0u; i < sizeof(buf); ++i) { buf[i] = (uint8_t)(i + 3u); }
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&A.core,
        "/recordings/zero.bin", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&A.core, h, buf, 100u, &written));
    FAKE_SD.sdk_truncate_at_pos = -1;
    FAKE_SD.sdk_last_lseek_target = -1;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_truncate(&A.core, h, 0ull));
    TEST_ASSERT_EQUAL_INT(0, FAKE_SD.sdk_last_lseek_target); /* seek first */
    TEST_ASSERT_EQUAL_INT(0, FAKE_SD.sdk_truncate_at_pos);   /* trunc@ptr  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&A.core, h, &sz));
    TEST_ASSERT_EQUAL_UINT64(0ull, sz);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_read(&A.core, h, rb, 16u, &got));
    TEST_ASSERT_EQUAL_UINT(0u, got);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&A.core, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* Reviewer MAJOR M7: no create-without-write (never truncate someone's
 * recording), no phantom files from write-opens. */
void test_adapter_open_modes_no_phantom(void)
{
    unsigned opens_before;
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    opens_before = FAKE_SD.file_open_calls;
    /* create WITHOUT write is a contradiction: refused before FatFs */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_DRIVER,
        vdog_sd_open_recording(&A.core, "/recordings/hijack.bin", 1, 0,
                               (vdog_sd_handle_t *)fake_sd_hcell()));
    TEST_ASSERT_EQUAL_UINT(opens_before, FAKE_SD.file_open_calls);
    /* a write-open of an absent file must NOT create it (FA_OPEN_EXISTING) */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_FOUND,
        vdog_sd_open_recording(&A.core, "/recordings/phantom.bin", 0, 1,
                               (vdog_sd_handle_t *)fake_sd_hcell()));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_exists("/recordings/phantom.bin"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* Reviewer MINOR m4 / §4-11: a second setup on a live handle would
 * discard mount/probe/token state — refused, and the pad stays free. */
void test_adapter_double_setup_refused(void)
{
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STATE, vdog_sd_idf_setup(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READY, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, (int)vdog_sd_led_owner(&A.core.led));
    /* and setup after a real shutdown is allowed again */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_shutdown(&A));
    memset(&A, 0, sizeof(A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_setup(&A));
}

/* With disk_status_check_enable on, a pulled card surfaces through
 * FatFs as FR_NOT_READY => NO_CARD (the honest card-gone path), and the
 * session unwinds with the pad released. */
void test_adapter_removal_surfaces_no_card(void)
{
    vdog_sd_handle_t *h = NULL;
    uint8_t buf[16] = {0};
    uint32_t n = 0u;
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    FAKE_SD.present = 0u; /* the card leaves the socket */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_CARD,
        vdog_sd_open_recording(&A.core, "/recordings/after-pull.bin", 1, 1,
                               (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, (int)vdog_sd_led_owner(&A.core.led));
    (void)buf; (void)n;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    FAKE_SD.present = 1u;
}

/* Belt for the purity NOTE: the format/partition entry points are not
 * merely unreferenced-by-accident — the production adapter source must
 * not even contain them. Scan the real file, not the model. */
void test_adapter_source_has_no_format_path(void)
{
    static const char *paths[] = {
        "components/vdog_sd/vdog_sd_idf.c",
        "test_vdog_sd/../../components/vdog_sd/vdog_sd_idf.c",
        "../components/vdog_sd/vdog_sd_idf.c"
    };
    /* call sites (the file's own comments may NAME the helpers it avoids) */
    static const char *banned[] = {
        "f_mkfs(", "f_fdisk(", "esp_vfs_fat_sdcard_format(",
        "esp_vfs_fat_partition_drive(", "esp_vfs_fat_format_drive(",
        "esp_vfs_fat_sdspi_format("
    };
    FILE *f = NULL;
    size_t i, j;
    unsigned long total = 0ul;
    for (i = 0u; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        f = fopen(paths[i], "rb");
        if (f != NULL) {
            break;
        }
    }
    TEST_ASSERT_NOT_NULL_MESSAGE(f, "adapter source not found for scan");
    {
        char buf[4096];
        size_t n;
        char carry[64];
        memset(carry, 0, sizeof(carry));
        while ((n = fread(buf, 1u, sizeof(buf), f)) > 0u) {
            char window[4224];
            size_t clen = strlen(carry);
            memcpy(window, carry, clen);
            memcpy(window + clen, buf, n);
            window[clen + n] = '\0';
            for (j = 0u; j < sizeof(banned) / sizeof(banned[0]); ++j) {
                TEST_ASSERT_NULL_MESSAGE(strstr(window, banned[j]),
                                         banned[j]);
            }
            if (n >= 63u) {
                memcpy(carry, buf + (n - 63u), 63u);
                carry[63u] = '\0';
            }
            total += (unsigned long)n;
        }
        fclose(f);
    }
    TEST_ASSERT_TRUE(total > 4096ul); /* really read the whole adapter    */
}


/* ===================== review 1.4 R1-5: one owner, one pad ============== */

/* The adapter models ONE physical socket: process-wide bus/card/file
 * state. A second vdog_sd_idf_t (its own core, LED gate and tokens)
 * must never mount over, unmount or tear down the live owner's session
 * — until the owner releases, every lifecycle forward from a stranger
 * is refused, and the owner keeps working. */
void test_adapter_second_owner_refused(void)
{
    static vdog_sd_idf_t B;
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    memset(&B, 0, sizeof(B));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STATE, vdog_sd_idf_setup(&B));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STATE, vdog_sd_idf_mount(&B));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STATE, vdog_sd_idf_unmount(&B));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STATE, vdog_sd_idf_shutdown(&B));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STATE, vdog_sd_idf_notify_card_removed(&B));
    /* the live owner is untouched */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    /* released ownership admits the next adapter */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_shutdown(&A));
    memset(&B, 0, sizeof(B));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_setup(&B));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&B));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_shutdown(&B));
    A.setup_done = 0u; /* adapter_up() re-claims from scratch next case    */
}

/* R3-4: only the LIVE configured owner may reserve the pad. A
 * memset-fresh handle (never setup — or already shut down) is refused
 * even while no owner exists: it has no configured core to carry the
 * reservation, and handing it a token would open the exact ownership
 * hole the Reviewer reproduced. */
void test_adapter_unconfigured_handle_cannot_reserve_pad(void)
{
    vdog_sd_idf_t U;
    vdog_sd_led_token_t tok = 0u;
    adapter_up(); /* A owns the socket                                    */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_idf_mount(&A), "A1 mount");
    memset(&U, 0, sizeof(U));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_STATE,
        vdog_sd_idf_led_effect_begin(&U, VDOG_SD_LED_EFFECT_BLINK, &tok),
        "A2 beginU");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)tok, "A3 tok");
    /* Mounted: the session itself holds the pad (A1) — begin is refused
     * THROUGH THE WRITE gate for every caller, configured or not.       */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SD_LED_SD,
                                  (int)vdog_sd_led_owner(&A.core.led), "A4 sd");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_REFUSE,
        vdog_sd_idf_led_effect_begin(&A, VDOG_SD_LED_EFFECT_BLINK, &tok));
    /* end on the stranger is refused BEFORE the token check (R3-4).      */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_STATE,
        vdog_sd_idf_led_effect_end(&U, (vdog_sd_led_token_t)1u), "A5 endU");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_idf_unmount(&A), "A9 unmount");
    /* Pad released with the session: the LIVE owner reserves cleanly,
     * the unconfigured handle is still refused, and tokens are enforced. */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SD_LED_FREE,
                                  (int)vdog_sd_led_owner(&A.core.led), "A6 free");
    memset(&U, 0, sizeof(U));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STATE,
        vdog_sd_idf_led_effect_begin(&U, VDOG_SD_LED_EFFECT_BLINK, &tok));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
        vdog_sd_idf_led_effect_begin(&A, VDOG_SD_LED_EFFECT_BLINK, &tok),
        "A7 beginA");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0u, (unsigned)tok, "A8 tokA");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_TOKEN,
                          vdog_sd_idf_led_effect_end(&A, tok ^ 0xA5A5u));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_idf_led_effect_end(&A, tok),
                                  "A10 endA");
}


/* The pad mutex must always be balanced: whatever the lifecycle step —
 * success or scripted failure — no path may leave the lock held. */
void test_adapter_pad_lock_balanced(void)
{
    int held = -1, takes = -1, gives = -1;
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_shutdown(&A));
    vdog_sd_idf_pad_lock_stats(&held, &takes, &gives);
    TEST_ASSERT_EQUAL_INT(0, held);
    TEST_ASSERT_EQUAL_INT(takes, gives); /* every take matched a give      */
}

/* =========== review 1.4 R1-6: half-registered mount is unwound ========== */

/* The pinned esp_vfs_fat_mount_initialized can fail AFTER the FatFs
 * volume and context are registered (vfs map / critical-lock allocation
 * steps). The adapter must unwind the PARTIAL volume — unregister_path
 * plus a forced volume drop — so a retry sees a clean socket and never
 * stacks a second FatFs volume onto the same physical bus. */
void test_adapter_mount_fail_after_reg_rolls_back(void)
{
    adapter_up();
    esp_sd_stub_mount_fail_after_reg = 1;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_idf_mount(&A));
    esp_sd_stub_mount_fail_after_reg = 0;
    TEST_ASSERT_EQUAL(0, FAKE_SD.sdk_ctx_registered); /* registration gone  */
    TEST_ASSERT_EQUAL(1, FAKE_SD.sdk_fatfs_unmount_calls); /* unregister   */
    TEST_ASSERT_EQUAL(1, FAKE_SD.fs_force_unmount_calls); /* volume dropped */
    /* the failed attempt faulted the SESSION (honest): recovery is
     * unmount -> fresh mount, the documented error-state rule           */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A)); /* retry works  */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
}

/* =========== review 1.4 R1-7: card death under an open handle =========== */

/* FR_DISK_ERR while a handle is open cannot stay a bare IO fault: the
 * adapter's bounded post-fault probe (status query + at most one sector
 * read) must converge. sdmmc says IDLE: the card is gone — NO_CARD, the
 * session faults there, recovery has an honest diagnosis, and teardown
 * still releases everything. */
void test_adapter_pull_under_open_handle_is_no_card(void)
{
    vdog_sd_handle_t h;
    static uint8_t payload[64];
    uint32_t written = 0u;
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&A.core,
        "/recordings/pull.bin", 1, 1, &h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&A.core, &h, payload, (uint32_t)sizeof(payload), &written));
    /* the card dies mid-session: writes fault, the bus answers nothing  */
    esp_sd_stub_f_sync_rc = FR_DISK_ERR;
    esp_sd_stub_get_status_rc = ESP_ERR_NOT_FOUND; /* CMD13 answers nothing */
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_flush(&A.core, &h));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_TRUE(FAKE_SD.sdk_get_status_calls > 0); /* probe ran        */
    /* recovery still lands cleanly */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* Same fault, but the card answers status with its INIT_DONE bits — it
 * CLAIMS to be alive. One bounded sector read settles it: a card that
 * answers status and never serves data is unusable media, and the
 * honest state is NO_CARD, never an undiagnosed IO fog. */
void test_adapter_stuck_card_probe_converges_no_card(void)
{
    vdog_sd_handle_t h;
    static uint8_t payload[64];
    uint32_t written = 0u;
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&A.core,
        "/recordings/stuck.bin", 1, 1, &h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&A.core, &h, payload, (uint32_t)sizeof(payload), &written));
    esp_sd_stub_f_sync_rc = FR_DISK_ERR;
    esp_sd_stub_get_status_rc = 0;        /* CMD13 still answers (it lies) */
    FAKE_SD.read_rc = VDOG_SD_DRV_IO;     /* data never answers            */
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_flush(&A.core, &h));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, (int)vdog_sd_state(&A.core));
    FAKE_SD.read_rc = 0;
}


/* The probe's honest OTHER answer: the card answers CMD13 AND serves the
 * probe sector, yet the file layer faults — a genuine transport/metadata
 * fault on a LIVE card. The probe must NOT fabricate a NO_CARD diagnosis
 * for media that is demonstrably answering; IO_FAULT with a bounded
 * session is the truth. */
void test_adapter_alive_card_fault_stays_io(void)
{
    vdog_sd_handle_t h;
    static uint8_t payload[64];
    uint32_t written = 0u;
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&A.core,
        "/recordings/alive.bin", 1, 1, &h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&A.core, &h, payload, (uint32_t)sizeof(payload), &written));
    esp_sd_stub_f_sync_rc = FR_DISK_ERR; /* only the FatFs layer faults    */
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_flush(&A.core, &h));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_TRUE(FAKE_SD.sdk_get_status_calls > 0); /* probe ran once   */
    TEST_ASSERT_TRUE(FAKE_SD.sdk_read_sectors_calls > 2); /* + probe read   */
    esp_sd_stub_f_sync_rc = 0;
}

/* =========== review 1.4 R1-11 (adapter half): honest fault faces ======== */

/* A raw read that times out is the DRIVER's own stall verdict:
 * DRV_TIMEOUT is reachable at the raw layer (this is the plan's stall
 * row via driver report — measured slow ops only count, they never
 * retroactively fail). Session lands on IO_STALL. */
void test_adapter_raw_timeout_is_stall(void)
{
    adapter_up();
    FAKE_SD.read_rc = VDOG_SD_DRV_TIMEOUT; /* sdmmc_read_sectors -> TIMEOUT */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STALL, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_STALL, (int)vdog_sd_state(&A.core));
    FAKE_SD.read_rc = 0;
}

/* FR_WRITE_PROTECTED is the pinned ff.c's answer for a medium-level
 * write-protect verdict (disk_ioctl GET_WP -> STA_PROTECT). It is the
 * ONLY honest road to READ_ONLY: the core says "write-protected" when,
 * and only when, the driver says so. */
void test_adapter_confirmed_wp_is_read_only(void)
{
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    FAKE_SD.read_only = 1; /* the driver truly knows the medium refuses   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_READ_ONLY, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READ_ONLY, (int)vdog_sd_state(&A.core));
    FAKE_SD.read_only = 0;
}

/* =============== review 1.4 R1-3: reads never extend files ============= */

/* The pinned ff.c f_lseek EXTENDS a WRITING file past EOF with a
 * zero-filled hole. The adapter must never let a stream READ walk there:
 * with the extension model armed in the stub, seeking far past EOF and
 * reading must answer zero bytes and leave f_size exactly where it was. */
void test_adapter_read_past_eof_never_extends(void)
{
    vdog_sd_handle_t h;
    static uint8_t payload[3000];
    static uint8_t rb[100];
    uint32_t written = 0u, got = 99u;
    uint64_t sz = 0ull;
    unsigned i;
    for (i = 0u; i < sizeof(payload); ++i) { payload[i] = (uint8_t)(i + 2u); }
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&A.core,
        "/recordings/noextend.bin", 1, 1, &h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&A.core, &h, payload, (uint32_t)sizeof(payload), &written));
    esp_sd_stub_f_lseek_extend = 1; /* a stray writable seek would EXTEND  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_seek(&A.core, &h, 9000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_read(&A.core, &h, rb, (uint32_t)sizeof(rb), &got));
    esp_sd_stub_f_lseek_extend = 0;
    TEST_ASSERT_EQUAL_UINT(0u, got);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_size(&A.core, &h, &sz));
    TEST_ASSERT_EQUAL_UINT64(3000ull, sz); /* the hole was never allocated */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&A.core, &h));
}

/* ============ review 1.4 R1-4: close flushes what was written =========== */

/* f_close only syncs when FatFs deems the object dirty; a writing
 * handle must be f_sync'ed BEFORE close so a flush fault is REPORTED
 * (and the slot still frees — no leaked file slot, no poisoned reuse). */
void test_adapter_close_flushes_writes(void)
{
    vdog_sd_handle_t h1, h2;
    static uint8_t payload[128];
    uint32_t written = 0u;
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&A.core,
        "/recordings/flushy.bin", 1, 1, &h1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&A.core, &h1, payload, (uint32_t)sizeof(payload), &written));
    esp_sd_stub_f_sync_rc = FR_DISK_ERR; /* the flush-on-close fault fires */
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_close(&A.core, &h1));
    esp_sd_stub_f_sync_rc = 0;
    /* a lost tail is never swept under the rug: the session faults…      */
    TEST_ASSERT_NOT_EQUAL(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    /* …and the slot freed regardless — the incumbent file is still there
     * (exclusive create meets it) and opens cleanly for reading          */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_EXISTS, vdog_sd_open_recording(&A.core,
        "/recordings/flushy.bin", 1, 1, &h2));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&A.core,
        "/recordings/flushy.bin", 0, 0, &h2));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&A.core, &h2));
}

/* =========== review 1.4 R1-5: reserve-through-write LED pair ============ */

/* While the SD side owns GPIO21 no LED effect may reserve it; after
 * unmount the pair reserves atomically (check AND take), refuses SD
 * acquisition until ended, demands the live token, and counts the
 * refusals it handed out. */
void test_adapter_led_effect_reserves_pad(void)
{
    vdog_sd_led_token_t tok = 0u, bogus = 0x9E3779u;
    uint32_t refusals_before;
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    refusals_before = A.core.led.led_refusals;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_REFUSE,
        vdog_sd_idf_led_effect_begin(&A, VDOG_SD_LED_EFFECT_BLINK, &tok));
    TEST_ASSERT_EQUAL(0, tok); /* a refusal never hands out a live token   */
    TEST_ASSERT_EQUAL_UINT(refusals_before + 1u, A.core.led.led_refusals);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    /* free pad: reserve, hold it, and prove SD cannot take the wire      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_idf_led_effect_begin(&A, VDOG_SD_LED_EFFECT_BLINK, &tok));
    TEST_ASSERT_NOT_EQUAL(0, (int)tok);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_OWNED,
        vdog_sd_led_acquire_sd(&A.core.led, &(vdog_sd_led_token_t){0}));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_TOKEN,
        vdog_sd_idf_led_effect_end(&A, bogus)); /* forged token refused     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_led_effect_end(&A, tok));
    TEST_ASSERT_NOT_EQUAL(VDOG_OK,
        vdog_sd_idf_led_effect_end(&A, tok)); /* double release refused   */
    /* pad truly free again: mount takes it without a hint of refusal     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
}


/* ============ review 1.4 R2-1: tracked rollback, never a foreign vol === */

/* An unrelated healthy FatFs volume (flash FATFS, second socket…) shares
 * the FF_VOLUMES space. The pinned ff_diskio_get_pdrv_card card-pointer
 * identity is the ONLY thing the rollback may act on: the old f_getfree
 * scan force-unmounted whoever answered first — here, the innocent
 * neighbor on drive 0 while our card died on drive 1. */
void test_adapter_rollback_tracked_never_touches_foreign(void)
{
    adapter_up();
    esp_sd_stub_mount_foreign_volume();

    /* EARLY face — mount_prepare_mem style (no free drive / strdup OOM):
     * the pinned code fails BEFORE any registration, so the adapter's
     * tracked rollback must touch NOTHING, not even probe. */
    esp_sd_stub_mount_fail_early = 1;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_idf_mount(&A));
    esp_sd_stub_mount_fail_early = 0;
    TEST_ASSERT_EQUAL_INT(1, esp_sd_stub_foreign_alive());
    TEST_ASSERT_EQUAL_UINT(0u, esp_sd_stub_force_unmount_calls(0));
    TEST_ASSERT_EQUAL_UINT(0u, esp_sd_stub_diskio_unreg_calls(0));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.sdk_diskio_unreg_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_force_unmount_foreign_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));

    /* LATE face — pinned esp_vfs_fat_save_ctx calloc OOM (its cleanup
     * only frees dup_path): volume + VFS path + diskio binding stay
     * ALIVE, bound to the card the core is about to free. Exactly OUR
     * drive (1: the foreign volume shifted us off 0) must come down —
     * diskio binding included — and the neighbor must not flicker. */
    esp_sd_stub_mount_fail_after_reg = 1;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_idf_mount(&A));
    esp_sd_stub_mount_fail_after_reg = 0;
    TEST_ASSERT_EQUAL_INT(1, esp_sd_stub_foreign_alive());
    TEST_ASSERT_EQUAL_UINT(0u, esp_sd_stub_force_unmount_calls(0));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.fs_force_unmount_foreign_calls);
    TEST_ASSERT_EQUAL_UINT(0u, esp_sd_stub_diskio_unreg_calls(0));
    TEST_ASSERT_TRUE(FAKE_SD.sdk_fatfs_unmount_calls >= 1); /* our path     */
    TEST_ASSERT_TRUE(FAKE_SD.sdk_diskio_unreg_calls >= 1);  /* our binding  */
    TEST_ASSERT_TRUE(esp_sd_stub_force_unmount_calls(1) >= 1); /* our volume*/
    /* The leak proof: the diskio slot is truly released, so a REMOUNT
     * lands clean. (The scan-era rollback left the registration bound
     * to a freed card: the next mount double-registered.)               */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* ============= review 1.4 R2-4: mount must land where we classified === */

/* ff.c find_volume checks the four partition STARTS in table order with
 * NO boot-flag and NO type filter. Entry 0 here carries a genuine FAT32
 * VBR behind a boot flag (0x29) the core classifier ignores, so the core
 * validates entry 1 (LBA 8192) while FatFs would mount 4096 — bytes that
 * were never classified. The adapter compares fs->volbase against the
 * validated volume and refuses BEFORE any scratch or file I/O. */
void test_adapter_mount_target_mismatch_refused(void)
{
    static uint8_t mbr[512];
    static uint8_t vbr[512];
    uint32_t len = (uint32_t)FAKE_SD.total_sectors - 8192u;

    adapter_up();
    memcpy(vbr, FAKE_SD.vbr, 512u);
    fake_sd_install_sector(4096ull, vbr); /* the never-classified volume   */
    memcpy(mbr, FAKE_SD.lba0, 512u);
    mbr[446u] = 0x29u;                    /* entry 0: boot flag the core
                                           * ignores; ff.c does not care   */
    mbr[454u] = 0x00u; mbr[455u] = 0x10u; /* entry 0 start = 4096          */
    mbr[456u] = 0x00u; mbr[457u] = 0x00u;
    mbr[462u] = 0x00u; mbr[463u] = 0x01u; /* entry 0 length (irrelevant)   */
    mbr[446u + 16u + 0u] = 0x80u;         /* entry 1: the validated volume */
    mbr[446u + 16u + 4u] = 0x0Bu;
    mbr[446u + 16u + 8u] = (uint8_t)(8192u & 0xFFu);
    mbr[446u + 16u + 9u] = (uint8_t)((8192u >> 8) & 0xFFu);
    mbr[446u + 16u + 10u] = 0u;
    mbr[446u + 16u + 11u] = 0u;
    mbr[446u + 16u + 12u] = (uint8_t)(len & 0xFFu);
    mbr[446u + 16u + 13u] = (uint8_t)((len >> 8) & 0xFFu);
    mbr[446u + 16u + 14u] = (uint8_t)((len >> 16) & 0xFFu);
    mbr[446u + 16u + 15u] = (uint8_t)((len >> 24) & 0xFFu);
    memcpy(FAKE_SD.lba0, mbr, 512u);

    FAKE_SD.file_op_total = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_CORRUPT_FS, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.file_op_total); /* zero scratch I/O */
    /* the mislanded volume is fully unwound, diskio binding included     */
    TEST_ASSERT_TRUE(esp_sd_stub_force_unmount_calls(0) >= 1);
    TEST_ASSERT_TRUE(FAKE_SD.sdk_diskio_unreg_calls >= 1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* ============= review 1.4 R2-2: pad authorization + fail-closed lock === */

/* The Reviewer's repro pair: (a) the advisory allow peek on a FOREIGN
 * handle answered through a live mount — refused; (b) shutdown released
 * the socket while a reservation was live, letting a second adapter take
 * the pad under an in-flight LED effect — now refused end to end. */
void test_adapter_led_authorization_and_handoff_model(void)
{
    vdog_sd_idf_t B;
    vdog_sd_led_token_t tok = 0u;

    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    memset(&B, 0, sizeof(B));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STATE,
        vdog_sd_idf_allow_led_effect(&B, VDOG_SD_LED_EFFECT_BLINK));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));

    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_idf_led_effect_begin(&A, VDOG_SD_LED_EFFECT_BLINK, &tok));
    TEST_ASSERT_NOT_EQUAL(0, (int)tok);
    /* shutdown REFUSES while the reservation lives: nothing is released  */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_OWNED, vdog_sd_idf_shutdown(&A));
    TEST_ASSERT_EQUAL_UINT(1u, A.setup_done);
    /* …and no next adapter can claim the socket underneath the effect    */
    memset(&B, 0, sizeof(B));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STATE, vdog_sd_idf_setup(&B));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_led_effect_end(&A, tok));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_shutdown(&A));
}

/* Every lifecycle window is a balanced recursive-lock region, and a lock
 * that cannot be created makes every step REFUSE instead of running
 * unsynchronized (fail closed, never fail open). */
void test_adapter_pad_lock_fail_closed_and_balanced(void)
{
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_INT(s_pad_takes, s_pad_gives); /* recursion balanced */

    s_pad_lock = NULL;                 /* force the creation path          */
    FAKE_SD.mutex_create_fail = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LOCK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LOCK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LOCK, vdog_sd_idf_shutdown(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, (int)vdog_sd_led_owner(&A.core.led));
    FAKE_SD.mutex_create_fail = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));  /* recovers    */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_INT(s_pad_takes, s_pad_gives);
}

/* ============ review 1.4 R2-7: truncate shares the death probe ======== */

/* All four f_* failures inside drv_file_truncate route through the same
 * open-handle diagnosis as write/read: when the medium dies mid-shrink or
 * mid-extend, the session surfaces NO_CARD (the probe's verdict), never a
 * generic I/O fault on a card that stopped answering. */
void test_adapter_truncate_pull_is_no_card(void)
{
    static uint8_t payload[3000];
    vdog_sd_handle_t *h;
    uint32_t written = 0u;

    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    h = fake_sd_hcell();
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_open_recording(&A.core, "/recordings/trq.bin", 1, 1, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&A.core, h, payload, sizeof(payload), &written));
    FAKE_SD.present = 0u; /* the card leaves mid-shrink                    */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_CARD,
        vdog_sd_truncate(&A.core, h, 1000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    FAKE_SD.present = 1u;

    /* extend leg: die while zero-filling past EOF */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    h = fake_sd_hcell();
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_open_recording(&A.core, "/recordings/trx.bin", 1, 1, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_write(&A.core, h, payload, 64u, &written));
    FAKE_SD.present = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_CARD,
        vdog_sd_truncate(&A.core, h, 4096ull));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, (int)vdog_sd_state(&A.core));
    FAKE_SD.present = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* ============ review 1.4 R2-8: file-layer denial is NOT write-protect = */

/* The pinned ESP diskio can never produce a file-layer WP verdict (no
 * CTRL_GET_WP; every ESP error collapses to RES_ERROR), so FR_DENIED at
 * scratch-create is an unexplained driver denial: the session goes
 * IO_FAULT. Only the driver's OWN WP verdict may ever reach READ_ONLY —
 * and on this stack that verdict comes from the raw layer, never f_*  . */
void test_adapter_scratch_denied_is_io_not_readonly(void)
{
    adapter_up();
    esp_sd_stub_f_open_rc = FR_DENIED;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, (int)vdog_sd_state(&A.core));
    esp_sd_stub_f_open_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A)); /* recoverable   */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}


/* ============ review 1.4 R3-2: rollback attributes THIS attempt only === */

/* ff_diskio_unregister NEVER clears the pinned s_cards[] table: a stale
 * binding can name our card pointer on a drive a FOREIGN filesystem now
 * owns, so ff_diskio_get_pdrv_card alone can misdirect both a rollback
 * (tearing down the neighbor) and the unmount registration count. The
 * adapter therefore (a) takes the drive from ff_diskio_get_drive — the
 * same call the pinned mount_prepare_mem uses — (b) confirms registration
 * by the ff_diskio_get_pdrv_cnt_card DELTA, (c) refuses outright when the
 * count is already nonzero (a proven alias of our never-freed address),
 * and (d) quarantines the card buffer whenever a rollback leaves a
 * registration behind, so no future allocation lands on a hot address. */
static void trap_volbase_mismatch(void)
{
    static uint8_t mbr[512];
    static uint8_t vbr[512];
    uint32_t len = (uint32_t)FAKE_SD.total_sectors - 8192u;

    memcpy(vbr, FAKE_SD.vbr, 512u);
    fake_sd_install_sector(4096ull, vbr);
    memcpy(mbr, FAKE_SD.lba0, 512u);
    mbr[446u] = 0x29u;                    /* entry 0: the trap volume      */
    mbr[454u] = 0x00u; mbr[455u] = 0x10u; /* start = 4096                  */
    mbr[456u] = 0x00u; mbr[457u] = 0x00u;
    mbr[446u + 16u + 0u] = 0x80u;         /* entry 1: the validated volume */
    mbr[446u + 16u + 4u] = 0x0Bu;
    mbr[446u + 16u + 8u] = (uint8_t)(8192u & 0xFFu);
    mbr[446u + 16u + 9u] = (uint8_t)((8192u >> 8) & 0xFFu);
    mbr[446u + 16u + 12u] = (uint8_t)(len & 0xFFu);
    mbr[446u + 16u + 13u] = (uint8_t)((len >> 8) & 0xFFu);
    mbr[446u + 16u + 14u] = (uint8_t)((len >> 16) & 0xFFu);
    mbr[446u + 16u + 15u] = (uint8_t)((len >> 24) & 0xFFu);
    memcpy(FAKE_SD.lba0, mbr, 512u);
}

void test_adapter_rollback_attributes_current_registration_only(void)
{
    sdmmc_card_t *hot;
    int fu0;
    int vf0;
    int q0;
    int bc0;

    adapter_up();
    esp_sd_stub_mount_foreign_volume(); /* healthy FATFS owns drive 0      */

    /* Baseline (review 1.4 R4-2): our registration lands on drive 1, and
     * the CLEAN unmount now blanks the s_cards[] binding the pinned layer
     * leaves behind — the freed card address comes back cold, so the next
     * allocation cannot alias a stale scan.                              */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    hot = s_hw.card;
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)esp_sd_stub_drv_cnt_card(hot));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_ctx_count());
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_drv_cnt_card(hot));
    TEST_ASSERT_TRUE(esp_sd_stub_binding_clear_calls(1) >= 1);

    /* Face A — THE REVIEWER'S ALIAS (foreign side): a leaked foreign
     * teardown leaves drive 3's binding naming the card address. A mount
     * whose fresh allocation lands there is radioactive — the pinned
     * card-pointer scans would answer for drive 3 over ours — so the
     * attempt is REFUSED before registering anything (transient, never a
     * lockout: once the foreign binding vanishes the very next mount
     * works). Drive 3's live callbacks are never touched.               */
    esp_sd_stub_set_stale_impl(3, hot); /* foreign + hot address           */
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)esp_sd_stub_drv_cnt_card(hot));
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)esp_sd_stub_impl_alive(3)); /* live */
    TEST_ASSERT_EQUAL_INT(1, esp_sd_stub_foreign_alive());
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_force_unmount_calls(3));
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_diskio_unreg_calls(3));
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_force_unmount_calls(0));
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)FAKE_SD.fs_force_unmount_foreign_calls);
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_drv_alive(1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    esp_sd_stub_clear_planted(3);       /* the owner finally releases       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A)); /* reusable (R4-2) */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_force_unmount_calls(3));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));

    /* Face B — EARLY failure (mount_prepare face, nothing registered):
     * no drive is touched at all, and the card keeps a CLEAN address —
     * released normally (device removed), never pinned.                 */
    fu0 = esp_sd_stub_force_unmount_calls(1);
    q0 = vdog_sd_idf_card_quarantine_count();
    esp_sd_stub_mount_fail_early = 1;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_idf_mount(&A));
    esp_sd_stub_mount_fail_early = 0;
    TEST_ASSERT_EQUAL_UINT((unsigned)fu0,
                           (unsigned)esp_sd_stub_force_unmount_calls(1));
    TEST_ASSERT_EQUAL_INT(q0, vdog_sd_idf_card_quarantine_count()); /* none */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_drv_alive(1));
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_ctx_count());

    /* Face C — THE ROUND-5 BLOCKER (reviewer's injection): the late
     * save_ctx-OOM face with the medium UNREADABLE (f_getfree answers
     * FR_NOT_READY, exactly what pinned find_volume does to a dead or
     * removed card). Attribution is pure RAM, so the take-down still
     * runs to completion: callbacks dead, volume forced down, binding
     * blanked — and nothing is left live naming a freed card. The FULL
     * mounted teardown must NOT run (no ctx ever landed).               */
    fu0 = esp_sd_stub_force_unmount_calls(1);
    vf0 = FAKE_SD.sdk_vfs_unmount_calls;
    q0 = vdog_sd_idf_card_quarantine_count();
    bc0 = esp_sd_stub_binding_clear_calls(1);
    esp_sd_stub_getfree_rc = 0x13; /* FR_NOT_READY: probe lies on a live reg */
    esp_sd_stub_mount_fail_after_reg = 1;
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_idf_mount(&A));
    esp_sd_stub_mount_fail_after_reg = 0;
    esp_sd_stub_getfree_rc = 0;
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_drv_alive(1));
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_impl_alive(1));
    TEST_ASSERT_TRUE(esp_sd_stub_force_unmount_calls(1) >= fu0 + 1);
    TEST_ASSERT_TRUE(esp_sd_stub_binding_clear_calls(1) >= bc0 + 1);
    TEST_ASSERT_EQUAL_UINT((unsigned)vf0,
                           (unsigned)FAKE_SD.sdk_vfs_unmount_calls);
    /* Clean take-down: no binding survives, so NO pin is needed (R4-2
     * pins only what is still named).                                    */
    TEST_ASSERT_EQUAL_INT(q0, vdog_sd_idf_card_quarantine_count());
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* Review 1.4 R4-2: the ALIASED-UNMOUNT face. Two bindings name the live
 * card (ours on drive 1 + a foreign stale one on drive 2): the pinned
 * unmount sees count 2, skips the card free AND the host release, and our
 * own take-down must not free the still-named buffer. It is PINNED (never
 * freed under a live binding) and RECYCLED by the sweep once the foreign
 * binding provably vanishes — no lifetime quota, no lockout.            */
/* R4-3 (the Reviewer's reproduction): the pad must stay SD-owned through
 * the LAST hardware operation of a fatal teardown. Probes grab the pad
 * from INSIDE the cleanup's f_sync (dirty bytes still flushing) and from
 * inside the host release (the final hardware step): while the SDK can
 * still move the medium, the LED side must be refused — no valid token
 * may mint mid-flush. Only after the final op does the quiesce hook take
 * the token down, and only then may an effect begin.                    */
static int s_wp_rc_sync;
static int s_wp_rc_host;
static unsigned s_wp_hits;
static vdog_sd_led_token_t s_wp_tok;

static void wp_cb_sync(void)
{
    s_wp_tok = 0u;
    s_wp_rc_sync = vdog_sd_idf_led_effect_begin(&A, VDOG_SD_LED_EFFECT_BLINK,
                                                &s_wp_tok);
    s_wp_hits++;
}

static void wp_cb_host(void)
{
    s_wp_tok = 0u;
    s_wp_rc_host = vdog_sd_idf_led_effect_begin(&A, VDOG_SD_LED_EFFECT_BLINK,
                                                &s_wp_tok);
    s_wp_hits++;
}

/* Review 1.4 R5-1 (the Reviewer's reproduction): the pinned
 * esp_vfs_fat_sdcard_unmount frees the ctx, then unmount_card_core frees
 * the card AND deinits the host device at count 1 — and the status the
 * wrapper returns is esp_vfs_fat_unregister_path's, arriving AFTER that
 * free (vfs_fat_sdmmc.c:468-474/477-492). The round-5 adapter asked
 * `uret == ESP_OK` before trusting the free, saw a refusal, fell into
 * the not-freed branch and freed the SAME card a second time (heap
 * corruption). The free decision must be the pre-call ctx + binding
 * count. The stub's unmount returned ESP_OK unconditionally, which
 * masked this for four rounds — now injectable.                          */
void test_adapter_unmount_path_failure_frees_card_once(void)
{
    sdmmc_card_t *card;
    void *p[4];
    unsigned i, j;
    int dr0;
    int bc0;
    int u0;

    adapter_up();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_idf_mount(&A), "r5f1 mount");
    card = s_hw.card;
    dr0 = FAKE_SD.sdk_dev_remove_calls;
    bc0 = esp_sd_stub_binding_clear_calls(0); /* our drive: 0 (no foreign) */
    esp_sd_stub_unmount_path_rc = 0x105; /* status AFTER the pinned free   */
    u0 = esp_sd_stub_uaf_faults();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    esp_sd_stub_unmount_path_rc = 0;
    TEST_ASSERT_EQUAL_INT(u0, esp_sd_stub_uaf_faults()); /* no UAF (R6-1) */
    /* The pinned path ran its single free + host release...             */
    TEST_ASSERT_EQUAL_UINT((unsigned)(dr0 + 1),
                           (unsigned)FAKE_SD.sdk_dev_remove_calls);
    /* ...and the adapter still blanked our drive's binding (R4-2 face).  */
    TEST_ASSERT_TRUE(esp_sd_stub_binding_clear_calls(0) >= bc0 + 1);
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_drv_cnt_card(card));
    /* ZERO double-free proof: a chunk freed TWICE sits in the allocator
     * twice, so same-size allocations start handing out DUPLICATE
     * addresses. One free => four allocations, four distinct chunks.    */
    for (i = 0u; i < 4u; ++i) {
        p[i] = malloc(sizeof(sdmmc_card_t));
        TEST_ASSERT_NOT_NULL(p[i]);
    }
    for (i = 0u; i < 4u; ++i) {
        for (j = i + 1u; j < 4u; ++j) {
            TEST_ASSERT_NOT_EQUAL(p[i], p[j]);
        }
    }
    for (i = 0u; i < 4u; ++i) {
        free(p[i]);
    }
    /* Fully down, balanced, and the socket remounts (the refused path
     * status never wedged anything).                                     */
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_ctx_count());
    TEST_ASSERT_EQUAL_INT(0, esp_sd_stub_dev_attached());
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* Review 1.4 R5-2b: a STALE alias on a LOWER drive than ours. The pinned
 * unmount_card_core takes pdrv = ff_diskio_get_pdrv_card(card) — the
 * LOWEST binding naming the card — so it unmounts the WRONG drive and
 * frees the volume object our own FatFs[s_live_pdrv] still points at.
 * The adapter must f_mount(NULL) ITS OWN drive through the take-down
 * (FatFs slot cleared) before unregistering/blanking, pin the still-
 * named buffer, and release the SDSPI device the pinned path skipped.  */
void test_adapter_aliased_unmount_lower_drive_alias(void)
{
    sdmmc_card_t *card;
    int fu1;
    int bc1;
    int q0;
    int u0;

    adapter_up();
    esp_sd_stub_mount_foreign_volume(); /* healthy FATFS owns drive 0      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A)); /* ours: drive 1 */
    card = s_hw.card;
    esp_sd_stub_set_stale_impl(0, card); /* foreign leak on the LOWER drive */
    TEST_ASSERT_EQUAL_UINT(2u, (unsigned)esp_sd_stub_drv_cnt_card(card));
    fu1 = esp_sd_stub_force_unmount_calls(1);
    bc1 = esp_sd_stub_binding_clear_calls(1);
    q0 = vdog_sd_idf_card_quarantine_count();
    u0 = esp_sd_stub_uaf_faults();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    /* Review 1.4 R6-1: ZERO use-after-free. The stub models the pinned
     * fat_ctx (the FatFs object is EMBEDDED in it, vfs_fat.c:60) and its
     * free by unregister_path (vfs_fat.c:265): if the adapter cleared
     * OUR FatFs entry only AFTER the pinned core freed the ctx (the
     * round-6 ordering), f_mount(NULL,"1:") would dereference the freed
     * object (ff.c:3766-3782: reads/ff_memfree's cfs->win, writes
     * cfs->fs_type) and the stub would count the fault.                 */
    TEST_ASSERT_EQUAL_INT(u0, esp_sd_stub_uaf_faults());
    /* OUR drive was taken down by US, not by the confused pinned core:
     * forced f_mount(NULL,"1:") + callbacks dead + binding blanked.     */
    TEST_ASSERT_TRUE(esp_sd_stub_force_unmount_calls(1) >= fu1 + 1);
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_impl_alive(1));
    TEST_ASSERT_TRUE(esp_sd_stub_binding_clear_calls(1) >= bc1 + 1);
    /* Still named by the foreign drive-0 binding => PINNED (never freed
     * under a live binding).                                             */
    TEST_ASSERT_EQUAL_INT(q0 + 1, vdog_sd_idf_card_quarantine_count());
    /* The pinned path skipped the host release (count != 1): the card
     * de-init ladder removed the device and the bus freed cleanly.      */
    TEST_ASSERT_EQUAL_UINT((unsigned)FAKE_SD.sdk_dev_init_calls,
                           (unsigned)FAKE_SD.sdk_dev_remove_calls);
    TEST_ASSERT_EQUAL_INT(0, esp_sd_stub_dev_attached());
    TEST_ASSERT_EQUAL_INT(0, esp_sd_stub_bus_free_last_rc);
    /* Recovery: the foreign owner releases -> the sweep recycles the
     * pinned buffer; the next mount qualifies.                           */
    esp_sd_stub_clear_planted(0);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(q0, vdog_sd_idf_card_quarantine_count());
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* Review 1.4 R5-2c: the ROLLED-BACK mount that PINS its card. The late
 * save_ctx-OOM face leaves our registration; a foreign binding planted
 * mid-mount keeps the buffer named after our take-down blanks OUR drive,
 * so the rollback parks it: s_hw.card goes NULL while s_hw.slot_inited
 * is STILL 1. The round-5 card_deinit only removed the SDSPI device
 * under a non-NULL card — SPI2_HOST then failed spi_bus_free forever.   */
static sdmmc_card_t *s_planted_card; /* captured by the mid-mount hook     */

static void plant_alias_mid_mount(sdmmc_card_t *card)
{
    esp_sd_stub_set_stale_impl(2, card); /* foreign binding, OUR card     */
    s_planted_card = card;
}

void test_adapter_parked_rollback_releases_spi_device(void)
{
    int q0;

    (void)s_planted_card;
    adapter_up();
    q0 = vdog_sd_idf_card_quarantine_count();
    esp_sd_stub_mount_mid_cb = plant_alias_mid_mount;
    esp_sd_stub_mount_fail_after_reg = 1; /* late face: registration lives */
    TEST_ASSERT_NOT_EQUAL(VDOG_OK, vdog_sd_idf_mount(&A));
    esp_sd_stub_mount_fail_after_reg = 0;
    esp_sd_stub_mount_mid_cb = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A)); /* settle    */
    /* The card was still named (drive 2) => PINNED by the rollback.      */
    TEST_ASSERT_EQUAL_INT(q0 + 1, vdog_sd_idf_card_quarantine_count());
    /* And the core's rollback ladder STILL released the SDSPI device
     * (un-nested from the card pointer) and freed the bus successfully.  */
    TEST_ASSERT_EQUAL_UINT((unsigned)FAKE_SD.sdk_dev_init_calls,
                           (unsigned)FAKE_SD.sdk_dev_remove_calls);
    TEST_ASSERT_EQUAL_INT(0, esp_sd_stub_dev_attached());
    TEST_ASSERT_EQUAL_INT(0, esp_sd_stub_bus_free_last_rc);
    /* Recovery: foreign releases -> sweep recycles -> mount qualifies.   */
    esp_sd_stub_clear_planted(2);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(q0, vdog_sd_idf_card_quarantine_count());
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}

/* Review 1.4 R6-1 (oracle verification): the stub's UAF counter really
 * fires when a FatFs[] entry is unregistered AFTER its embedded object's
 * fat_ctx was freed — the round-6 (wrong) ordering. Driving the stub
 * primitives DIRECTLY reproduces exactly that sequence, so the zero-
 * fault assertions in the unmount tests above are real evidence, not a
 * blind counter. (Pinned: esp_vfs_fat_unregister_path frees fat_ctx,
 * vfs_fat.c:265; ff.c:3766-3782 then dereferences cfs on the stale
 * FatFs[] entry.)                                                        */
void test_adapter_stub_catches_dangling_fatfs_unmount(void)
{
    char drv[3];
    int u0;
    int d;

    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    d = (int)s_live_pdrv; /* recorded at mount success                     */
    TEST_ASSERT_TRUE(d >= 0 && d < 10);
    drv[0] = (char)('0' + d);
    drv[1] = ':';
    drv[2] = 0;
    u0 = esp_sd_stub_uaf_faults();
    /* OLD ordering step 1: unregister_path frees the fat_ctx while our
     * FatFs[] entry is STILL bound (the pinned core unmounted a LOWER
     * drive in the alias face — reproduced here directly).              */
    TEST_ASSERT_EQUAL_INT(ESP_OK,
                          esp_vfs_fat_unregister_path(VDOG_SD_IDF_BASE_PATH));
    /* OLD ordering step 2: clearing our FatFs entry NOW dereferences the
     * freed object — the stub must count exactly this fault.            */
    TEST_ASSERT_EQUAL_INT(FR_OK, f_mount(NULL, drv, 0u));
    TEST_ASSERT_EQUAL_INT(u0 + 1, esp_sd_stub_uaf_faults());
    /* And the fixed ordering is the safe no-op ff.c promises: a drive
     * whose entry is already NULL is skipped (no further fault).        */
    TEST_ASSERT_EQUAL_INT(FR_OK, f_mount(NULL, drv, 0u));
    TEST_ASSERT_EQUAL_INT(u0 + 1, esp_sd_stub_uaf_faults());
}

void test_adapter_fatal_teardown_keeps_pad_through_last_hw_op(void)
{
    vdog_sd_handle_t *h;
    static uint8_t buf[1024];
    uint32_t written = 0u;
    vdog_sd_led_token_t tok = 0u;
    unsigned i;
    for (i = 0u; i < sizeof(buf); ++i) { buf[i] = (uint8_t)(i + 1u); }
    adapter_up();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_idf_mount(&A), "f3 mount");
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_SD, (int)vdog_sd_led_owner(&A.core.led));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&A.core,
        "/recordings/fatalpad.bin", 1, 1, (h = fake_sd_hcell())));
    s_wp_rc_sync = s_wp_rc_host = 999;
    s_wp_hits = 0u;
    esp_sd_stub_f_sync_cb = wp_cb_sync;    /* pad probe mid-flush          */
    esp_sd_stub_host_deinit_cb = wp_cb_host; /* pad probe at hw release    */
    esp_sd_stub_f_write_rc = 1;            /* FR_DISK_ERR: fatal transport */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO,
        vdog_sd_write(&A.core, h, buf, (uint32_t)sizeof(buf), &written));
    esp_sd_stub_f_sync_cb = NULL;
    esp_sd_stub_host_deinit_cb = NULL;
    /* Both windows really ran — and NEITHER could get the pad: the
     * reservation held through the flush and the hardware release.      */
    TEST_ASSERT_EQUAL_UINT(2u, s_wp_hits);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_REFUSE, s_wp_rc_sync);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_REFUSE, s_wp_rc_host);
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)s_wp_tok); /* nothing ever minted */
    /* Teardown completed: session down, card released, token finally
     * down INSIDE the quiesce hook — the LED side can now take the pad. */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, (int)vdog_sd_led_owner(&A.core.led));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_idf_led_effect_begin(&A, VDOG_SD_LED_EFFECT_BLINK, &tok));
    TEST_ASSERT_NOT_EQUAL(0u, (unsigned)tok);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_led_effect_end(&A, tok));
}

void test_adapter_aliased_unmount_pins_and_recycles_card(void)
{
    sdmmc_card_t *card;
    int q0;
    int u0;

    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    card = s_hw.card;
    esp_sd_stub_set_stale_impl(2, card); /* second binding, same address   */
    TEST_ASSERT_EQUAL_UINT(2u, (unsigned)esp_sd_stub_drv_cnt_card(card));
    q0 = vdog_sd_idf_card_quarantine_count();
    u0 = esp_sd_stub_uaf_faults();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_INT(u0, esp_sd_stub_uaf_faults()); /* no UAF (R6-1) */
    /* The pinned path skipped the free (cnt != 1): the buffer is still
     * named by drive 2's binding — it must be PINNED, not freed.        */
    TEST_ASSERT_EQUAL_INT(q0 + 1, vdog_sd_idf_card_quarantine_count());
    /* Review 1.4 R5-2a: the pinned path ALSO skipped call_host_deinit
     * (count != 1), so the adapter's card-deinit ladder must still
     * remove the SDSPI device — real IDF spi_bus_free answers
     * ESP_ERR_INVALID_STATE while a device is attached (the round-5
     * unconditional slot_inited = 0 wedged SPI2_HOST forever).          */
    TEST_ASSERT_EQUAL_UINT((unsigned)FAKE_SD.sdk_dev_init_calls,
                           (unsigned)FAKE_SD.sdk_dev_remove_calls);
    TEST_ASSERT_EQUAL_INT(0, esp_sd_stub_dev_attached());
    TEST_ASSERT_EQUAL_INT(0, esp_sd_stub_bus_free_last_rc);
    /* Recovery: the foreign owner releases its stale binding ...         */
    esp_sd_stub_clear_planted(2);
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_drv_cnt_card(card));
    /* ... the next mount sweep frees the pinned buffer and proceeds.     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(q0, vdog_sd_idf_card_quarantine_count());
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
}





/* ============ review 1.4 R3-3: refusals never strand an SD context ==== */

/* The volbase-mismatch refusal happens AFTER esp_vfs_fat_mount_initialized
 * succeeded — the ctx array (vfs_fat_sdmmc.c's bounded s_ctx[]) is alive
 * and holds the card + fs pointers. The partial trio would strand it;
 * repeated mismatches would exhaust the array and hit the SDK allocation
 * assert. The mismatch branch must use the complete mounted teardown. */
void test_adapter_repeated_volbase_mismatch_no_ctx_leak(void)
{
    unsigned round;

    for (round = 0u; round < 4u; ++round) {
        adapter_up();               /* fresh fake + healthy fixture        */
        trap_volbase_mismatch();    /* FatFs would land on 4096; we said 8192 */
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_CORRUPT, vdog_sd_idf_mount(&A));
        TEST_ASSERT_EQUAL_INT(VDOG_SD_CORRUPT_FS, (int)vdog_sd_state(&A.core));
        /* The ctx the successful mount_allocated came DOWN with the
         * refusal: nothing may accumulate across rounds (R3-3).          */
        TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_ctx_count());
        TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_ctx_overflow());
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    }
    /* …and the good mount still works right after the refusal storm.     */
    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, (int)vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)esp_sd_stub_ctx_count()); /* live  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_unmount(&A));
    TEST_ASSERT_EQUAL_UINT(0u, (unsigned)esp_sd_stub_ctx_count()); /* gone  */
}

/* ============ [R4-F6] the production adapter owns the 1.5 seam =========== */

void test_adapter_dirs_seam_forwards_the_production_vtable(void)
{
    /* test_vdog_sd_dirs.c proves the core's gates and calls the f_*
     * emulation face directly; NOTHING there ever reached the production
     * vtable. This case drives the core's gated mkdir / rename / remove /
     * ensure-prefix wrappers ALL the way through this translation unit's
     * drv_dir_make / drv_file_rename / drv_file_remove — so the volume-id
     * prefixing (fat_path), the FRESULT maps and the bounded/fatal split
     * are all production code. The face-honest stub answers FR_NO_PATH
     * for any path it cannot resolve on OUR volume, so the model gaining
     * the objects is itself the forwarding proof. */
    vdog_sd_handle_t hv;
    vdog_sd_handle_t *h = &hv;
    uint8_t payload[4] = {9u, 8u, 7u, 6u};
    uint32_t committed = 0u;
    const vdog_sd_idf_diag_t *d;
    unsigned dm, rn, del;

    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&A.core));

    /* ensure_prefix through the production seam: the prefix dir exists on
     * the model only because the adapter prepended the volume id. */
    dm = FAKE_SD.dir_make_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_ensure_prefix(&A.core));
    TEST_ASSERT_TRUE(FAKE_SD.dir_make_calls > dm);
    TEST_ASSERT_TRUE(fake_sd_dir_exists("/recordings")); /* core default   */

    /* mkdir, create+write+close, rename and remove all forward. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mkdir(&A.core, "/recordings/sub"));
    TEST_ASSERT_TRUE(fake_sd_dir_exists("/recordings/sub"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_open_recording(&A.core,
                                                         "/recordings/sub/a.bin", 1u, 1u, h));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&A.core, h, payload, 4u, &committed));
    TEST_ASSERT_EQUAL_UINT32(4u, committed);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_close(&A.core, h));
    rn = FAKE_SD.file_rename_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_rename(&A.core, "/recordings/sub/a.bin",
                                                 "/recordings/sub/b.bin"));
    TEST_ASSERT_EQUAL_UINT(rn + 1u, FAKE_SD.file_rename_calls);
    TEST_ASSERT_TRUE(fake_sd_file_exists("/recordings/sub/b.bin"));
    TEST_ASSERT_FALSE(fake_sd_file_exists("/recordings/sub/a.bin"));

    /* An FR_DENIED from the SDK face maps to the BOUNDED core refusal:
     * the session stays QUALIFIED (a refusal is never a session fault). */
    esp_sd_stub_f_rename_rc = FR_DENIED;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED,
                          vdog_sd_rename(&A.core, "/recordings/sub/b.bin",
                                         "/recordings/sub/c.bin"));
    esp_sd_stub_f_rename_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&A.core));
    d = vdog_sd_idf_diag(); /* the raw verdict is recorded, not invented   */
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQUAL_INT((int)FR_DENIED, d->last_file_err);

    /* remove forwards; a name that is not on the volume answers the
     * bounded NOT_FOUND through the production map. */
    del = FAKE_SD.file_remove_calls;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_remove(&A.core, "/recordings/sub/b.bin"));
    TEST_ASSERT_EQUAL_UINT(del + 1u, FAKE_SD.file_remove_calls);
    TEST_ASSERT_FALSE(fake_sd_file_exists("/recordings/sub/b.bin"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_FOUND,
                          vdog_sd_remove(&A.core, "/recordings/sub/ghost.bin"));
}

void test_adapter_enum_seam_forwards_the_production_vtable(void)
{
    /* The 1.6 half of the dirs-seam proof: dir_open / dir_read /
     * dir_close / stat run ALL the way through drv_dir_open et al. —
     * fat_path prefixing, the FRESULT maps, the FR_NO_PATH+stat file
     * disambiguation [H1], the adapter-side overlong skip [M4] and the
     * bounded/fatal split are all production code here. */
    vdog_sd_dir_t d;
    vdog_sd_dirent_t e;
    vdog_sd_stat_t st;
    const vdog_sd_idf_diag_t *diag;
    uint8_t found;
    int n;
    int saw_a = 0, saw_b = 0, saw_sub = 0, saw_long = 0;

    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir("/recordings"));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir("/recordings/clips"));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir("/recordings/clips/sub"));
    TEST_ASSERT_TRUE(fake_sd_seed_file("/recordings/clips/a.bin",
                                       (const uint8_t *)"aaaa", 4u) >= 0);
    TEST_ASSERT_TRUE(fake_sd_seed_file("/recordings/clips/b.bin",
                                       (const uint8_t *)"bbb", 3u) >= 0);
    TEST_ASSERT_TRUE(fake_sd_seed_file(
                         "/recordings/clips/"
                         "loooooooooooooooooooooooooooooooooooooooooooooo"
                         "ooooooooooooooooooooooooooong.bin",
                         (const uint8_t *)"x", 1u) >= 0);

    /* enumerate through the production seam: short names arrive, the
     * overlong LFN is skipped, never truncated, "." never appears.       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&A.core,
                                                    "/recordings/clips", &d));
    n = 0;
    for (;;) {
        found = 0xFFu;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_sd_dir_read(&A.core, &d, &e, &found));
        if (found == 0u) {
            break;
        }
        TEST_ASSERT_TRUE(++n < 16);
        if (strcmp(e.name, "a.bin") == 0) {
            saw_a = 1;
            TEST_ASSERT_EQUAL_UINT(0u, e.is_dir);
            TEST_ASSERT_EQUAL_UINT64(4ull, e.size);
        } else if (strcmp(e.name, "b.bin") == 0) {
            saw_b = 1;
        } else if (strcmp(e.name, "sub") == 0) {
            saw_sub = 1;
            TEST_ASSERT_EQUAL_UINT(1u, e.is_dir);
        } else if (strncmp(e.name, "loooo", 5) == 0) {
            saw_long = 1; /* must NEVER happen: 79 chars cannot fit       */
        } else {
            TEST_FAIL_MESSAGE("unexpected entry");
        }
    }
    TEST_ASSERT_TRUE(saw_a);
    TEST_ASSERT_TRUE(saw_b);
    TEST_ASSERT_TRUE(saw_sub);
    TEST_ASSERT_EQUAL_INT(0, saw_long);
    /* repeatable EOF */
    found = 0xFFu;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_read(&A.core, &d, &e, &found));
    TEST_ASSERT_EQUAL_UINT(0u, found);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&A.core, &d));
    TEST_ASSERT_EQUAL_UINT(0u, vdog_sd_dir_open_count(&A.core));

    /* stat through the production f_stat: hit, dir, and MISS-as-OK.      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_stat(&A.core, "/recordings/clips/a.bin", &st));
    TEST_ASSERT_EQUAL_UINT(1u, st.exists);
    TEST_ASSERT_EQUAL_UINT64(4ull, st.size);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stat(&A.core, "/recordings/clips",
                                                &st));
    TEST_ASSERT_EQUAL_UINT(1u, st.is_dir);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_sd_stat(&A.core, "/recordings/ghost.bin", &st));
    TEST_ASSERT_EQUAL_UINT(0u, st.exists);
    /* a regular FILE cannot be opened as a dir: the FR_NO_PATH + stat
     * disambiguation answers the BOUNDED denial, session stays healthy.  */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED,
                          vdog_sd_dir_open(&A.core, "/recordings/clips/a.bin",
                                           &d));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&A.core));

    /* scripted FRESULT faces: DENIED is bounded, DISK_ERR is fatal — the
     * map is the production map_fr_open/map_fr_file, not an invention.   */
    esp_sd_stub_f_opendir_rc = FR_DENIED;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_DENIED,
                          vdog_sd_dir_open(&A.core, "/recordings/clips", &d));
    esp_sd_stub_f_opendir_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&A.core));
    diag = vdog_sd_idf_diag();
    TEST_ASSERT_NOT_NULL(diag);
    TEST_ASSERT_EQUAL_INT((int)FR_DENIED, diag->last_file_err);
    esp_sd_stub_f_stat_rc = FR_DISK_ERR;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO,
                          vdog_sd_stat(&A.core, "/recordings/clips", &st));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, vdog_sd_state(&A.core));
    esp_sd_stub_f_stat_rc = 0;
}

/* [R4-F3] HIGH (the adapter's half of the one directory-close contract).
 * The pinned IDF 6.1 FatFs f_closedir() clears dp->obj.fs ONLY on FR_OK
 * (ff.c), so a refused close leaves the DIR object LIVE. Round 3 freed the
 * adapter's slot unconditionally - "no dir leak even when the driver
 * grumbles" - which is exactly the leak it pretended to prevent: the object
 * stayed live in FatFs, the adapter forgot the id, and the caller's retry hit
 * a freed slot and answered STATE forever. The slot AND its generation now
 * survive a refusal, so the retry reaches the object that is still open.
 * Every claim here is measured: the two f_closedir calls, the listing that is
 * still readable through the retained handle, and the close that finally
 * lands.                                                                */
void test_adapter_a_refused_dir_close_keeps_the_slot_for_the_retry(void)
{
    vdog_sd_dir_t d;
    vdog_sd_dirent_t e;
    uint8_t found;
    unsigned closes_before;
    unsigned closes_seen;
    int rc;

    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir("/recordings"));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir("/recordings/clips"));
    TEST_ASSERT_TRUE(fake_sd_seed_file("/recordings/clips/a.bin",
                                       (const uint8_t *)"aaaa", 4u) >= 0);

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&A.core,
                                                    "/recordings/clips", &d));
    TEST_ASSERT_EQUAL_UINT(1u, vdog_sd_dir_open_count(&A.core));

    /* The card refuses ONE close. FR_DENIED is not a fatal class, so the
     * session stays QUALIFIED and a retry is a legal thing to ask.        */
    closes_before = FAKE_SD.dir_close_calls;
    esp_sd_stub_f_closedir_rc = (int)FR_DENIED;
    rc = vdog_sd_dir_close(&A.core, &d);
    closes_seen = FAKE_SD.dir_close_calls;
    esp_sd_stub_f_closedir_rc = 0;

    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SD_DENIED, rc,
                                  "the refusal is the caller's to see, not "
                                  "the adapter's to swallow [R4-F3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes_before + 1u, closes_seen,
                                   "and the card really was asked [R4-F3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, vdog_sd_dir_open_count(&A.core),
                                   "the core still owes the handle, so the "
                                   "id must still mean something [R4-F3]");
    /* The listing is still LIVE: reading it answers, it does not report a
     * dead object. This is the pin that a slot freed on refusal cannot pass,
     * because the id no longer names any slot at all.                     */
    found = 0xFFu;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  vdog_sd_dir_read(&A.core, &d, &e, &found),
                                  "the retained handle still serves its "
                                  "listing [R4-F3]");
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&A.core));

    /* And the retry CLOSES it: one more ask of the card, the object is down,
     * the ledger is empty, and the pool is whole again.                    */
    closes_before = FAKE_SD.dir_close_calls;
    rc = vdog_sd_dir_close(&A.core, &d);
    closes_seen = FAKE_SD.dir_close_calls;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, rc,
                                  "a retry of a refused close is meaningful, "
                                  "which is what the retained slot buys "
                                  "[R4-F3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(closes_before + 1u, closes_seen,
                                   "the retry reached f_closedir, it was not "
                                   "answered from a freed slot [R4-F3]");
    TEST_ASSERT_EQUAL_UINT(0u, vdog_sd_dir_open_count(&A.core));

    /* A fresh listing still opens afterwards: the generation moved exactly
     * once, so no stale id can claim the slot back.                        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&A.core,
                                                    "/recordings/clips", &d));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&A.core, &d));
    TEST_ASSERT_EQUAL_UINT(0u, vdog_sd_dir_open_count(&A.core));
}

/* [R1-14] through the PRODUCTION seam: an LFN the dirent struct cannot
 * hold is never silently dropped by the adapter (the count is the evidence
 * that the volume is hostile) and never handed out truncated. The adapter
 * yields it with overlong = 1; the core skips it and counts it.           */
void test_adapter_enum_overlong_counts_through_vtable(void)
{
    vdog_sd_dir_t d;
    vdog_sd_dirent_t e;
    vdog_sd_stats_t m;
    uint8_t found;
    int n = 0;
    int saw_good = 0;

    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir("/recordings"));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir("/recordings/clips"));
    TEST_ASSERT_TRUE(fake_sd_seed_file("/recordings/clips/keep.bin",
                                       (const uint8_t *)"k", 1u) >= 0);
    /* 70 and 100 bytes: both beyond VDOG_SD_NAME_MAX (64), both inside the
     * 255-byte LFN the pinned FatFs model serves.                          */
    TEST_ASSERT_TRUE(fake_sd_seed_file(
                         "/recordings/clips/"
                         "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                         "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.bin",
                         (const uint8_t *)"x", 2u) >= 0);
    TEST_ASSERT_TRUE(fake_sd_seed_file(
                         "/recordings/clips/"
                         "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
                         "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
                         "bbbbbbbbbbbbbb.bin",
                         (const uint8_t *)"y", 3u) >= 0);

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&A.core, &m));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_open(&A.core,
                                                    "/recordings/clips", &d));
    for (;;) {
        found = 0xFFu;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_sd_dir_read(&A.core, &d, &e, &found));
        if (found == 0u) {
            break;
        }
        TEST_ASSERT_TRUE(++n < 8);
        TEST_ASSERT_EQUAL_UINT(0u, e.overlong); /* the core never yields one */
        if (strcmp(e.name, "keep.bin") == 0) {
            saw_good = 1;
        } else {
            TEST_FAIL_MESSAGE("an unrepresentable name was yielded");
        }
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_dir_close(&A.core, &d));
    TEST_ASSERT_TRUE(saw_good);
    TEST_ASSERT_EQUAL_INT(1, n); /* the two lies never reached a caller     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&A.core, &m));
    TEST_ASSERT_EQUAL_UINT32(2u, m.dir_bad_names); /* and BOTH were COUNTED */
}

/* [R1-13] drv_dir_open's FR_NO_PATH disambiguation must not launder a
 * FAILING volume into "that directory is not here": the one bounded f_stat
 * that tells a file from a missing path carries its own verdict, and a
 * fatal face propagates as the fault it is.                               */
void test_adapter_dir_open_propagates_fatal_stat(void)
{
    vdog_sd_dir_t d;
    const vdog_sd_idf_diag_t *diag;
    unsigned st_pre;

    adapter_up();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_idf_mount(&A));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir("/recordings"));
    TEST_ASSERT_EQUAL_INT(0, fake_sd_seed_dir("/recordings/clips"));

    /* an HONEST second "also not there": the opendir answer stands and the
     * session keeps its qualification.                                     */
    esp_sd_stub_f_opendir_rc = FR_NO_PATH;
    esp_sd_stub_f_stat_rc = FR_NO_FILE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_FOUND,
                          vdog_sd_dir_open(&A.core, "/recordings/clips", &d));
    esp_sd_stub_f_opendir_rc = 0;
    esp_sd_stub_f_stat_rc = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&A.core));
    TEST_ASSERT_EQUAL_UINT(0u, vdog_sd_dir_open_count(&A.core));

    /* the dying-card face: FR_NO_PATH from opendir AND a fatal f_stat.    */
    st_pre = FAKE_SD.stat_calls;
    esp_sd_stub_f_opendir_rc = FR_NO_PATH;
    esp_sd_stub_f_stat_rc = FR_DISK_ERR;
    {
        const int rc = vdog_sd_dir_open(&A.core, "/recordings/clips", &d);
        esp_sd_stub_f_opendir_rc = 0;
        esp_sd_stub_f_stat_rc = 0;
        TEST_ASSERT_NOT_EQUAL(VDOG_OK, rc);
        /* NOT a miss, NOT a bounded refusal: the volume is failing and the
         * caller must hear about it (a page that believed "nothing here"
         * would report an EMPTY card over a dead volume).                  */
        TEST_ASSERT_NOT_EQUAL(VDOG_ERR_SD_NOT_FOUND, rc);
        TEST_ASSERT_NOT_EQUAL(VDOG_ERR_SD_DENIED, rc);
        TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, vdog_sd_state(&A.core));
    }
    TEST_ASSERT_EQUAL_UINT(st_pre + 1u, FAKE_SD.stat_calls); /* one probe   */
    TEST_ASSERT_EQUAL_UINT(0u, vdog_sd_dir_open_count(&A.core)); /* no slot */
    diag = vdog_sd_idf_diag();
    TEST_ASSERT_NOT_NULL(diag);
    TEST_ASSERT_EQUAL_INT((int)FR_DISK_ERR, diag->last_file_err);
}

#else /* ESP_PLATFORM: compile-only qualification (never run on target). */

void test_adapter_second_owner_refused(void);
void test_adapter_pad_lock_balanced(void);
void test_adapter_mount_fail_after_reg_rolls_back(void);
void test_adapter_pull_under_open_handle_is_no_card(void);
void test_adapter_stuck_card_probe_converges_no_card(void);
void test_adapter_raw_timeout_is_stall(void);
void test_adapter_alive_card_fault_stays_io(void);
void test_adapter_confirmed_wp_is_read_only(void);
void test_adapter_read_past_eof_never_extends(void);
void test_adapter_close_flushes_writes(void);
void test_adapter_led_effect_reserves_pad(void);
void test_adapter_mount_qualified_never_formats(void);
void test_adapter_no_card_rollback(void);
void test_adapter_exfat_zero_mount_calls(void);
void test_adapter_unformatted_zero_mount_calls(void);
void test_adapter_capacity_sanity(void);
void test_adapter_capacity_refresh_asks_the_volume_once(void);
void test_adapter_capacity_refresh_dead_card_is_no_card(void);
void test_adapter_capacity_refresh_refuses_a_lie_untouched(void);
void test_adapter_capacity_refresh_alive_card_fault_stays_io(void);
void test_adapter_recording_io(void);
void test_adapter_truncate_semantics(void);
void test_adapter_unmount_releases_bus(void);
void test_adapter_mount_failure_flag_stays_false(void);


void test_adapter_second_owner_refused(void) {}
void test_adapter_pad_lock_balanced(void) {}
void test_adapter_mount_fail_after_reg_rolls_back(void) {}
void test_adapter_pull_under_open_handle_is_no_card(void) {}
void test_adapter_stuck_card_probe_converges_no_card(void) {}
void test_adapter_raw_timeout_is_stall(void) {}
void test_adapter_alive_card_fault_stays_io(void) {}
void test_adapter_confirmed_wp_is_read_only(void) {}
void test_adapter_read_past_eof_never_extends(void) {}
void test_adapter_close_flushes_writes(void) {}
void test_adapter_led_effect_reserves_pad(void) {}
void test_adapter_mount_qualified_never_formats(void) {}
void test_adapter_no_card_rollback(void) {}
void test_adapter_exfat_zero_mount_calls(void) {}
void test_adapter_unformatted_zero_mount_calls(void) {}
void test_adapter_capacity_sanity(void) {}
void test_adapter_capacity_refresh_asks_the_volume_once(void) {}
void test_adapter_capacity_refresh_dead_card_is_no_card(void) {}
void test_adapter_capacity_refresh_refuses_a_lie_untouched(void) {}
void test_adapter_capacity_refresh_alive_card_fault_stays_io(void) {}
void test_adapter_recording_io(void) {}
void test_adapter_truncate_semantics(void) {}
void test_adapter_unmount_releases_bus(void) {}
void test_adapter_mount_failure_flag_stays_false(void) {}
void test_adapter_mount_uses_drive_prefixed_paths(void) {}
void test_adapter_applies_configured_bus(void) {}
void test_adapter_volume_full_is_bounded(void) {}
void test_adapter_fat_info_fail_rolls_back(void) {}
void test_adapter_init_ladder_bus_fail(void) {}
void test_adapter_init_ladder_host_fail(void) {}
void test_adapter_init_ladder_dev_fail(void) {}
void test_adapter_truncate_zero_positions_first(void) {}
void test_adapter_open_modes_no_phantom(void) {}
void test_adapter_double_setup_refused(void) {}
void test_adapter_removal_surfaces_no_card(void) {}
void test_adapter_source_has_no_format_path(void) {}

void test_adapter_rollback_tracked_never_touches_foreign(void) {}
void test_adapter_mount_target_mismatch_refused(void) {}
void test_adapter_led_authorization_and_handoff_model(void) {}
void test_adapter_pad_lock_fail_closed_and_balanced(void) {}
void test_adapter_truncate_pull_is_no_card(void) {}
void test_adapter_scratch_denied_is_io_not_readonly(void) {}

void test_adapter_unconfigured_handle_cannot_reserve_pad(void) {}
void test_adapter_rollback_attributes_current_registration_only(void) {}
void test_adapter_unmount_path_failure_frees_card_once(void) {}
void test_adapter_aliased_unmount_lower_drive_alias(void) {}
void test_adapter_parked_rollback_releases_spi_device(void) {}
void test_adapter_stub_catches_dangling_fatfs_unmount(void) {}
void test_adapter_dirs_seam_forwards_the_production_vtable(void) {}
void test_adapter_fatal_teardown_keeps_pad_through_last_hw_op(void) {}
void test_adapter_aliased_unmount_pins_and_recycles_card(void) {}
void test_adapter_repeated_volbase_mismatch_no_ctx_leak(void) {}
void test_adapter_enum_seam_forwards_the_production_vtable(void) {}
void test_adapter_a_refused_dir_close_keeps_the_slot_for_the_retry(void) {}
void test_adapter_enum_overlong_counts_through_vtable(void) {}
void test_adapter_dir_open_propagates_fatal_stat(void) {}

#endif /* ESP_PLATFORM */
