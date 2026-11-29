/*
 * Host (native environment) tests for the OTA check-in ADAPTER
 * (src/vdog_ota_confirm.h) — Item #17 P1-4, PR #10 round-2 P1. Run with:
 * pio test -d firmware -e native (HOST evidence only).
 *
 * test_vdog_recovery drives the pure rule vdog_ota_should_confirm() with the
 * four verdicts injected directly; that cannot catch a boot path that
 * collects those verdicts wrongly. These cases drive the SAME static-inline
 * lines the target's app_main() runs, against a recording fake of the four
 * esp_ota_ops operations, and pin the two facts only this seam can prove:
 *
 *   1. which partition pointer reaches esp_ota_get_state_partition() — the
 *      RUNNING one, never NULL: the pinned ESP-IDF 6.1 answers
 *      ESP_ERR_INVALID_ARG for a NULL partition (components/app_update/
 *      esp_ota_ops.c, "if (partition == NULL || ota_state == NULL)"), so
 *      passing NULL made the check-in unreachable; and
 *   2. a healthy, selected, pending image calls esp_ota_mark_app_valid_-
 *      cancel_rollback() EXACTLY once, while every failing verdict calls it
 *      zero times.
 *
 * The fake reproduces the pinned SDK's own argument checks (NULL partition
 * and non-OTA partition) rather than trusting the adapter's bookkeeping.
 */
#include <stdbool.h>
#include <stdint.h>

#include "unity.h"
#include "vdog_recovery.h"

/* --- the four shapes the adapter touches, faked exactly as declared ------
 * esp_ota_confirm.h includes no SDK header on purpose; this suite is its
 * SDK. Values mirror esp_ota_ops.h / esp_err.h for the enum discriminants
 * the adapter compares against. */
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NOT_SUPPORTED 0x106

typedef enum {
    ESP_OTA_IMG_UNDEFINED = -1,
    ESP_OTA_IMG_INVALID = 0,
    ESP_OTA_IMG_ABORTED,
    ESP_OTA_IMG_PENDING_VERIFY,
    ESP_OTA_IMG_VALID
} esp_ota_img_states_t;

#define ESP_OTA_SUBTYPE_APP_OTA_MIN 0x10

typedef struct {
    uint32_t address;
    uint32_t size;
    int subtype;
} esp_partition_t;

#include "../../src/vdog_ota_confirm.h"

/* --- recording fake ------------------------------------------------------ */

static const esp_partition_t *g_running;
static const esp_partition_t *g_boot;
static esp_ota_img_states_t g_state_answer;
static bool g_has_record;
static const esp_partition_t *g_state_asked_for; /* which pointer arrived */
static int g_state_calls;
static int g_mark_calls;
static esp_err_t g_mark_result;

static const esp_partition_t *fake_get_running(void) { return g_running; }
static const esp_partition_t *fake_get_boot(void) { return g_boot; }

static esp_err_t fake_get_state(const esp_partition_t *partition,
                                esp_ota_img_states_t *state) {
    g_state_calls++;
    g_state_asked_for = partition;
    if (partition == NULL || state == NULL) {
        return ESP_ERR_INVALID_ARG; /* pinned esp_ota_ops.c argument check */
    }
    if (partition->subtype < ESP_OTA_SUBTYPE_APP_OTA_MIN) {
        return ESP_ERR_NOT_SUPPORTED; /* pinned is_ota_partition() check */
    }
    if (!g_has_record) {
        return ESP_ERR_NOT_FOUND; /* otadata unreadable */
    }
    *state = g_state_answer;
    return ESP_OK;
}

static esp_err_t fake_mark_valid(void) {
    g_mark_calls++;
    return g_mark_result;
}

static const vdog_ota_sdk_t FAKE_SDK = {
    fake_get_running, fake_get_boot, fake_get_state, fake_mark_valid,
};

static esp_partition_t g_slot0; /* address 0x10000 size 0x300000 */
static esp_partition_t g_slot1; /* address 0x310000 size 0x300000 */

void setUp(void) {
    g_running = &g_slot0;
    g_boot = &g_slot0;
    g_state_answer = ESP_OTA_IMG_PENDING_VERIFY;
    g_has_record = true;
    g_state_asked_for = NULL;
    g_state_calls = 0;
    g_mark_calls = 0;
    g_mark_result = ESP_OK;
    g_slot0 = (esp_partition_t){0x10000u, 0x300000u, ESP_OTA_SUBTYPE_APP_OTA_MIN};
    g_slot1 = (esp_partition_t){0x310000u, 0x300000u,
                                ESP_OTA_SUBTYPE_APP_OTA_MIN + 1};
}

void tearDown(void) {}

/* --- the round-2 P1 positive path --------------------------------------- */

void test_healthy_selected_pending_image_confirms_exactly_once(void) {
    const vdog_ota_boot_verdict_t v = vdog_ota_confirm_boot(&FAKE_SDK, true, true);

    TEST_ASSERT_TRUE(v.gate.board_ok);
    TEST_ASSERT_TRUE(v.gate.memory_ok);
    TEST_ASSERT_TRUE(v.gate.running_is_selected);
    TEST_ASSERT_TRUE(v.gate.running_pending_verify);
    TEST_ASSERT_TRUE(v.confirm_attempted);
    TEST_ASSERT_TRUE(v.confirmed);
    TEST_ASSERT_EQUAL_INT(ESP_OK, v.mark_err);
    TEST_ASSERT_EQUAL_INT(1, g_mark_calls); /* exactly once, not zero, not twice */
    /* THE round-2 assertion: the lookup was asked about the RUNNING
     * partition itself — a NULL here reproduces the unreachable-check-in
     * defect the pinned SDK would answer with ESP_ERR_INVALID_ARG. */
    TEST_ASSERT_EQUAL_PTR(&g_slot0, g_state_asked_for);
    TEST_ASSERT_NOT_NULL(g_state_asked_for);
    TEST_ASSERT_EQUAL_INT(1, g_state_calls);
}

void test_fallback_boot_never_certifies_the_failed_slot(void) {
    /* Selected slot failed to LOAD; the previous slot is running. */
    g_running = &g_slot0;
    g_boot = &g_slot1;

    const vdog_ota_boot_verdict_t v = vdog_ota_confirm_boot(&FAKE_SDK, true, true);

    TEST_ASSERT_FALSE(v.gate.running_is_selected);
    TEST_ASSERT_FALSE(v.confirm_attempted);
    TEST_ASSERT_EQUAL_INT(0, g_mark_calls);
    /* Still asked about the image that actually booted, not the selected one. */
    TEST_ASSERT_EQUAL_PTR(&g_slot0, g_state_asked_for);
}

void test_already_valid_first_boot_confirms_nothing(void) {
    /* The bootloader's factory-less initialization leaves the running image
     * IMG_VALID before app_main ever runs: nothing left to check in. */
    g_state_answer = ESP_OTA_IMG_VALID;

    const vdog_ota_boot_verdict_t v = vdog_ota_confirm_boot(&FAKE_SDK, true, true);

    TEST_ASSERT_FALSE(v.gate.running_pending_verify);
    TEST_ASSERT_FALSE(v.confirm_attempted);
    TEST_ASSERT_EQUAL_INT(0, g_mark_calls);
    TEST_ASSERT_EQUAL_PTR(&g_slot0, g_state_asked_for);
}

void test_unreadable_otadata_fails_closed(void) {
    g_has_record = false;

    const vdog_ota_boot_verdict_t v = vdog_ota_confirm_boot(&FAKE_SDK, true, true);

    TEST_ASSERT_EQUAL_INT(ESP_ERR_NOT_FOUND, v.state_err);
    TEST_ASSERT_FALSE(v.gate.running_pending_verify);
    TEST_ASSERT_FALSE(v.confirm_attempted);
    TEST_ASSERT_EQUAL_INT(0, g_mark_calls);
}

void test_missing_running_partition_fails_closed_through_the_sdk_check(void) {
    /* No running partition: the adapter still routes the (NULL) pointer to
     * the SDK's own argument check and takes its verdict — fail closed with
     * zero confirmation, rather than guessing a slot. */
    g_running = NULL;

    const vdog_ota_boot_verdict_t v = vdog_ota_confirm_boot(&FAKE_SDK, true, true);

    TEST_ASSERT_EQUAL_INT(ESP_ERR_INVALID_ARG, v.state_err);
    TEST_ASSERT_EQUAL_PTR(NULL, g_state_asked_for);
    TEST_ASSERT_FALSE(v.gate.running_is_selected);
    TEST_ASSERT_FALSE(v.gate.running_pending_verify);
    TEST_ASSERT_EQUAL_INT(0, g_mark_calls);
}

void test_failing_health_verdicts_reach_zero_confirmation(void) {
    g_running = &g_slot0;
    g_boot = &g_slot0;

    vdog_ota_boot_verdict_t v = vdog_ota_confirm_boot(&FAKE_SDK, false, true);
    TEST_ASSERT_FALSE(v.confirm_attempted);

    v = vdog_ota_confirm_boot(&FAKE_SDK, true, false);
    TEST_ASSERT_FALSE(v.confirm_attempted);

    TEST_ASSERT_EQUAL_INT(0, g_mark_calls); /* neither boot path touched the SDK */
}

void test_mark_valid_failure_is_reported_not_swallowed(void) {
    g_mark_result = ESP_FAIL;

    const vdog_ota_boot_verdict_t v = vdog_ota_confirm_boot(&FAKE_SDK, true, true);

    TEST_ASSERT_TRUE(v.confirm_attempted);
    TEST_ASSERT_FALSE(v.confirmed);
    TEST_ASSERT_EQUAL_INT(ESP_FAIL, v.mark_err); /* main.c logs this name */
    TEST_ASSERT_EQUAL_INT(1, g_mark_calls);
}

void test_null_sdk_fails_closed(void) {
    const vdog_ota_boot_verdict_t v = vdog_ota_confirm_boot(NULL, true, true);

    /* The health verdicts the caller already knows are echoed, but nothing
     * can be learned about the slot: every slot verdict and every SDK call
     * stays false/zero. */
    TEST_ASSERT_TRUE(v.gate.board_ok);
    TEST_ASSERT_TRUE(v.gate.memory_ok);
    TEST_ASSERT_FALSE(v.gate.running_is_selected);
    TEST_ASSERT_FALSE(v.gate.running_pending_verify);
    TEST_ASSERT_FALSE(v.confirm_attempted);
    TEST_ASSERT_EQUAL_INT(0, g_mark_calls);
    TEST_ASSERT_EQUAL_INT(0, g_state_calls);
}

#define ALL_OTA_CONFIRM_TESTS()                                              \
    RUN_TEST(test_healthy_selected_pending_image_confirms_exactly_once);     \
    RUN_TEST(test_fallback_boot_never_certifies_the_failed_slot);            \
    RUN_TEST(test_already_valid_first_boot_confirms_nothing);                \
    RUN_TEST(test_unreadable_otadata_fails_closed);                          \
    RUN_TEST(test_missing_running_partition_fails_closed_through_the_sdk_check); \
    RUN_TEST(test_failing_health_verdicts_reach_zero_confirmation);          \
    RUN_TEST(test_mark_valid_failure_is_reported_not_swallowed);             \
    RUN_TEST(test_null_sdk_fails_closed);

#ifdef CONFIG_IDF_TARGET_ESP32S3
/* Embedded build-only contract: this runner exists so the embedded
 * pio test build compiles AND links ([SKIPPED] qualification only — it
 * never executes; CI runs embedded builds via pio run, never pio test).
 * The guard was added in package 1.3, where the bare int-main variant
 * failed to link on-target; lead-ratified (Item #27). */
void app_main(void)
{
    UNITY_BEGIN();
    ALL_OTA_CONFIRM_TESTS()
    UNITY_END();
}
#else
int main(void)
{
    UNITY_BEGIN();
    ALL_OTA_CONFIRM_TESTS()
    return UNITY_END();
}
#endif
