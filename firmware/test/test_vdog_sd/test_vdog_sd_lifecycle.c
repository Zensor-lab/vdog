/*
 * Lifecycle / rollback suite for the vdog portable SD core (package 1.4,
 * plan A4). The sequences the field will actually hit: mount → record →
 * unmount, mount → pull the card → reinsert, every refusal path leaving
 * GPIO21 (the CS/user-LED alias) released, and the rule that no recording
 * I/O survives a fault without a full re-qualification.
 */
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "fake_sd.h"
#include "vdog_sd.h"
#include "vdog_sd_led.h"

static vdog_sd_t SD;
static vdog_sd_config_t CFG;

/* setUp/tearDown live in test_vdog_sd.c (one runner translation unit owns
 * them); every case here enters through to_ready()/to_qualified(), which
 * script the card and the configuration from scratch. */

static void to_ready(void)
{
    fake_sd_reset();
    fake_sd_fill_config(&CFG, 1024u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_init(&SD, &CFG));
    fake_sd_bind_core(&SD); /* the fake's quiesce hook owns this pad token  */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READY, vdog_sd_state(&SD));
}

static void to_qualified(void)
{
    to_ready();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&SD));
}

void test_lifecycle_init_ready(void)
{
    to_ready();
    /* Configured but idle: the core took NO driver action and, crucially,
     * did NOT claim GPIO21 — an idle-but-configured core must never block
     * the user LED. */
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.probe_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.read_blocks_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
    {
        vdog_sd_led_token_t tok = 0u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_acquire_led(&SD.led, &tok));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_OWNED,
                              vdog_sd_led_acquire_sd(&SD.led, &tok));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_sd_led_release(&SD.led, VDOG_SD_LED_LED, tok));
    }
    /* and the LED effects are allowed while SD is down */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_allow_led_effect(&SD, VDOG_SD_LED_EFFECT_HEARTBEAT));
}

void test_lifecycle_mount_twice_refused(void)
{
    to_qualified();
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.probe_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STATE, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.probe_calls);   /* no second probe   */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_mount_calls);
}

void test_lifecycle_unmount_idempotent(void)
{
    to_qualified();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READY, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));  /* idempotent    */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_unmount_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.card_deinit_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
    /* unmounting something that was never mounted is not an error */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
}

void test_lifecycle_error_state_needs_unmount(void)
{
    to_ready();
    fake_sd_card(0u);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NO_CARD, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_STATE, vdog_sd_mount(&SD)); /* recovery first */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_READY, vdog_sd_state(&SD));
    fake_sd_card(1u);                       /* card back in the socket      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&SD));
}

void test_lifecycle_shutdown_from_every_state(void)
{
    vdog_sd_led_token_t tok = 0u;
    to_ready();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_UNINIT, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_acquire_led(&SD.led, &tok));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_release(&SD.led, VDOG_SD_LED_LED, tok));

    to_qualified();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_UNINIT, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));

    fake_sd_scenario_exfat_superfloppy();
    to_ready();
    (void)vdog_sd_mount(&SD);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_shutdown(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_UNINIT, vdog_sd_state(&SD));
    /* after shutdown the pad belongs to nobody: an LED effect may proceed */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_allow_led_effect(&SD, VDOG_SD_LED_EFFECT_BLINK));
}

void test_lifecycle_remount_requalifies(void)
{
    vdog_sd_stats_t st;
    to_qualified();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_EQUAL_UINT(2u, st.mounts_ok);
    TEST_ASSERT_EQUAL_UINT(2u, FAKE_SD.probe_calls);
    TEST_ASSERT_EQUAL_UINT(2u, FAKE_SD.fs_mount_calls);
    TEST_ASSERT_EQUAL_UINT(2u, FAKE_SD.file_remove_calls); /* scratch twice */
    TEST_ASSERT_TRUE(fake_sd_exists(VDOG_SD_QUALIFY_PATH) == 0);
}

void test_lifecycle_card_removal_cycle(void)
{
    vdog_sd_handle_t *h = NULL;
    uint32_t written = 0u;
    uint8_t buf[32] = {0};
    vdog_sd_stats_t st;
    to_qualified();
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_open_recording(&SD, "/recordings/live.bin", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&SD, h, buf, sizeof(buf), &written));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_notify_card_removed(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_NO_CARD, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_open_count(&SD));     /* handles dead */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_stats(&SD, &st));
    TEST_ASSERT_EQUAL_UINT(1u, st.card_removals);
    /* the still-open file object was closed on the way out */
    TEST_ASSERT_EQUAL_UINT(2u, FAKE_SD.file_close_calls); /* scratch + live */
    /* reinsertion requires a fresh full qualification */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_NOT_QUALIFIED,
        vdog_sd_open_recording(&SD, "/recordings/after.bin", 1, 1, (h = fake_sd_hcell())));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&SD));
    h = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sd_open_recording(&SD, "/recordings/after.bin", 1, 1, (h = fake_sd_hcell())));
}

static void script_no_card(void) { fake_sd_card(0u); }
static void script_exfat(void) { fake_sd_scenario_exfat_superfloppy(); }
static void script_unformatted(void) { fake_sd_scenario_unformatted(); }
static void script_cap_fail(void) { FAKE_SD.fs_free = FAKE_SD.fs_total + 1ull; }
static void script_readonly(void) { fake_sd_write_protect(1u); }
static void script_read_fail(void) { FAKE_SD.read_rc = VDOG_SD_DRV_IO; }
static void script_sync_fail(void) { FAKE_SD.file_sync_rc = VDOG_SD_DRV_IO; }
static void script_probe_io(void) { FAKE_SD.probe_rc = VDOG_SD_DRV_IO; }
static void script_hint_fat16(void) { FAKE_SD.fs_hint = VDOG_SD_FS_FAT16; }
static void script_remove_fail(void) { FAKE_SD.file_remove_rc = VDOG_SD_DRV_IO; }
static void script_write_fail(void) { FAKE_SD.file_write_rc = VDOG_SD_DRV_IO; }
static void script_truncate_fail(void) { FAKE_SD.file_truncate_rc = VDOG_SD_DRV_IO; }
static void script_open_fail(void) { FAKE_SD.file_open_rc = VDOG_SD_DRV_IO; }
static void script_fs_mount_io(void) { FAKE_SD.fs_mount_rc = VDOG_SD_DRV_IO; }

/* Every way a mount can be refused must leave the shared pad behind: an
 * aborted qualification may not strand GPIO21 in the SD-owns state, or the
 * user LED would stay dark for the rest of the boot. */
void test_lifecycle_reject_paths_release_pad(void)
{
    typedef struct {
        const char *what;
        void (*script)(void);
        int err;
        vdog_sd_state_t state;
    } reject_case_t;
    static const reject_case_t cases[] = {
        { "card absent", script_no_card, VDOG_ERR_SD_NO_CARD, VDOG_SD_NO_CARD },
        { "exFAT", script_exfat, VDOG_ERR_SD_UNSUPPORTED, VDOG_SD_UNSUPPORTED_FS },
        { "unformatted", script_unformatted, VDOG_ERR_SD_CORRUPT, VDOG_SD_CORRUPT_FS },
        { "capacity", script_cap_fail, VDOG_ERR_SD_CAPACITY, VDOG_SD_CAP_FAIL },
        { "read-only", script_readonly, VDOG_ERR_SD_READ_ONLY, VDOG_SD_READ_ONLY },
        { "raw read", script_read_fail, VDOG_ERR_SD_IO, VDOG_SD_IO_FAULT },
        /* A generic IO failure at sync or write on a readable medium is
         * a TRANSPORT fault (review R1-11): READ_ONLY belongs to the
         * driver's own verdict only — the read-only row above. */
        { "sync", script_sync_fail, VDOG_ERR_SD_IO, VDOG_SD_IO_FAULT },
        { "write", script_write_fail, VDOG_ERR_SD_IO, VDOG_SD_IO_FAULT },
        { "truncate", script_truncate_fail, VDOG_ERR_SD_IO, VDOG_SD_IO_FAULT },
        { "scratch open", script_open_fail, VDOG_ERR_SD_IO, VDOG_SD_IO_FAULT },
        { "fs mount", script_fs_mount_io, VDOG_ERR_SD_IO, VDOG_SD_IO_FAULT },
        { "probe", script_probe_io, VDOG_ERR_SD_IO, VDOG_SD_IO_FAULT },
        { "type hint", script_hint_fat16, VDOG_ERR_SD_UNSUPPORTED, VDOG_SD_UNSUPPORTED_FS },
        { "scratch left", script_remove_fail, VDOG_ERR_SD_IO, VDOG_SD_IO_FAULT }
    };
    size_t i;
    for (i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        vdog_sd_led_token_t tok = 0u;
        const char *tag = cases[i].what;
        fake_sd_reset();
        fake_sd_fill_config(&CFG, 1024u);
        cases[i].script();
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_init(&SD, &CFG), tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(cases[i].err, vdog_sd_mount(&SD), tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(cases[i].state, (int)vdog_sd_state(&SD), tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SD_LED_FREE,
                                      (int)vdog_sd_led_owner(&SD.led), tag);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, vdog_sd_open_count(&SD), tag);
        /* the pad is genuinely free, not merely reported free */
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                      vdog_sd_led_acquire_led(&SD.led, &tok), tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
            vdog_sd_led_release(&SD.led, VDOG_SD_LED_LED, tok), tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_unmount(&SD), tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SD_READY, (int)vdog_sd_state(&SD), tag);
    }
}

void test_lifecycle_handles_drained_on_fault(void)
{
    vdog_sd_handle_t *h[3];
    uint8_t buf[16] = {0};
    uint32_t written = 0u, got = 0u;
    unsigned i;
    to_qualified();
    for (i = 0u; i < 3u; ++i) {
        char name[32];
        sprintf(name, "/recordings/drain%u.bin", i);
        h[i] = NULL;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
            vdog_sd_open_recording(&SD, name, 1, 1, (h[i] = fake_sd_hcell())));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_write(&SD, h[i], buf, 16u, &written));
    }
    TEST_ASSERT_EQUAL_UINT8(3u, vdog_sd_open_count(&SD));
    FAKE_SD.file_read_rc = VDOG_SD_DRV_IO;    /* the medium starts failing  */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_IO, vdog_sd_read(&SD, h[0], buf, 16u, &got));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_IO_FAULT, vdog_sd_state(&SD));
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_sd_open_count(&SD));
    /* every one of the three file objects reached the driver's close
     * (plus the qualification scratch): nothing left dangling */
    TEST_ASSERT_EQUAL_UINT(4u, FAKE_SD.file_close_calls); /* 3 + scratch    */
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.fs_unmount_calls);
    TEST_ASSERT_EQUAL_UINT(1u, FAKE_SD.card_deinit_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_FREE, vdog_sd_led_owner(&SD.led));
}

/* Reviewer round-1 finding B: the clock-fault rollbacks inside mount()
 * (every clock_now site between probe and scratch removal) never ran in
 * any test. Script the injected clock to die at the Nth call, for EVERY
 * N, and prove the invariant that matters at any interruption point:
 * mount() either fails leaving the pad free and recoverable, or it
 * completed (a merely-optional latency sample was skipped). No N may
 * strand GPIO21 or leak the session. */
void test_lifecycle_clock_fault_rolls_back(void)
{
    unsigned kill;
    for (kill = 1u; kill <= 20u; ++kill) {
        vdog_sd_led_token_t tok = 0u;
        char tag[32];
        int rc;
        sprintf(tag, "clock@%u", kill);
        fake_sd_reset();
        fake_sd_fill_config(&CFG, 1024u);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_init(&SD, &CFG), tag);
        FAKE_SD.now_fail_at = (int)kill;
        rc = vdog_sd_mount(&SD);
        if (rc == VDOG_OK) {
            /* clock only samples latency at this point: qualification
             * still completed, and it must still be complete           */
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SD_QUALIFIED,
                                          (int)vdog_sd_state(&SD), tag);
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SD_LED_SD,
                                          (int)vdog_sd_led_owner(&SD.led),
                                          tag); /* legitimately held      */
        } else {
            /* a fatal interruption must unwind completely */
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_DRIVER, rc, tag);
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SD_LED_FREE,
                                          (int)vdog_sd_led_owner(&SD.led),
                                          tag);
        }
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, vdog_sd_open_count(&SD), tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_unmount(&SD), tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SD_LED_FREE,
                                      (int)vdog_sd_led_owner(&SD.led), tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                      vdog_sd_led_acquire_led(&SD.led, &tok),
                                      tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
            vdog_sd_led_release(&SD.led, VDOG_SD_LED_LED, tok), tag);
        /* the healthy mount after the scripted fault must still work */
        FAKE_SD.now_fail_at = 0;
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_sd_mount(&SD), tag);
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SD_QUALIFIED,
                                      (int)vdog_sd_state(&SD), tag);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    }
}

void test_lifecycle_led_gate(void)
{
    vdog_sd_led_token_t tok = 0u;
    unsigned i;
    const vdog_sd_led_effect_t effects[] = {
        VDOG_SD_LED_EFFECT_BLINK, VDOG_SD_LED_EFFECT_HEARTBEAT,
        VDOG_SD_LED_EFFECT_PWM, VDOG_SD_LED_EFFECT_DIRECT
    };
    to_qualified();                            /* SD owns GPIO21 now        */
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_SD, vdog_sd_led_owner(&SD.led));
    for (i = 0u; i < sizeof(effects) / sizeof(effects[0]); ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_REFUSE,
                              vdog_sd_allow_led_effect(&SD, effects[i]));
    }
    /* no preemption: the card side cannot be pried off the pad, and the
     * LED side cannot take it while SD holds it */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_OWNED,
                          vdog_sd_led_acquire_led(&SD.led, &tok));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_unmount(&SD));
    for (i = 0u; i < sizeof(effects) / sizeof(effects[0]); ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_allow_led_effect(&SD, effects[i]));
    }
    /* and the reverse: while an LED effect runs, mount is refused BEFORE
     * a single driver call (a blink can never be truncated by a CS drop) */
    to_ready();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_acquire_led(&SD.led, &tok));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.probe_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SD_LED_OWNED, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.probe_calls);
    TEST_ASSERT_EQUAL_UINT(0u, FAKE_SD.read_blocks_calls);
    TEST_ASSERT_EQUAL_INT(VDOG_SD_LED_LED, vdog_sd_led_owner(&SD.led));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_led_release(&SD.led, VDOG_SD_LED_LED, tok));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sd_mount(&SD));
    TEST_ASSERT_EQUAL_INT(VDOG_SD_QUALIFIED, vdog_sd_state(&SD));
}
