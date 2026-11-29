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
    TEST_ASSERT_EQUAL_UINT(2u, FAKE_SD.file_sync_calls); /* qualify + flush  */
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
    TEST_ASSERT_EQUAL_STRING("0:/vdog_sd_qual.tmp", FAKE_SD.sdk_last_open_full);
    TEST_ASSERT_EQUAL_STRING("0:/vdog_sd_qual.tmp",
                             FAKE_SD.sdk_last_unlink_full);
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

#else /* ESP_PLATFORM: compile-only qualification (never run on target). */

void test_adapter_mount_qualified_never_formats(void);
void test_adapter_no_card_rollback(void);
void test_adapter_exfat_zero_mount_calls(void);
void test_adapter_unformatted_zero_mount_calls(void);
void test_adapter_capacity_sanity(void);
void test_adapter_recording_io(void);
void test_adapter_truncate_semantics(void);
void test_adapter_unmount_releases_bus(void);
void test_adapter_mount_failure_flag_stays_false(void);


void test_adapter_mount_qualified_never_formats(void) {}
void test_adapter_no_card_rollback(void) {}
void test_adapter_exfat_zero_mount_calls(void) {}
void test_adapter_unformatted_zero_mount_calls(void) {}
void test_adapter_capacity_sanity(void) {}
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

#endif /* ESP_PLATFORM */
