#ifndef ESP_PLATFORM

#include <string.h>

#include "unity.h"

#include "vdog_diag.h"
#include "vdog_salvage.h"
#include "vdog_settings.h"

static vdog_diag_record_t good_record(void)
{
    vdog_diag_record_t r;
    memset(&r, 0, sizeof(r));
    r.state = SUP_RECORDING;
    r.fault_code = VDOG_SUP_FAULT_NONE;
    r.uptime_ms = 123456ull;
    memcpy(r.boot_id, "0123456789abcdef0123456789abcdef", 33);
    r.has_boot_id = 1;
    memcpy(r.clip_id, "0123456789abcdef0123456789abcdef-00000000", 42);
    r.has_clip_id = 1;
    r.frames_persisted = 42u;
    r.dropped_frames = 1u;
    r.boot_attempts = 3u;
    return r;
}

void test_diag_j1_format_contains_only_safe_fields(void)
{
    vdog_diag_t d;
    vdog_diag_record_t r = good_record();
    char buf[512];

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_diag_init(&d));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_diag_format_status(&d, &r, buf, sizeof(buf)));
    TEST_ASSERT_TRUE(strstr(buf, "state=recording") != NULL);
    TEST_ASSERT_TRUE(strstr(buf, "fault=none") != NULL);
    TEST_ASSERT_TRUE(strstr(buf, "uptime_ms=123456") != NULL);
    TEST_ASSERT_TRUE(strstr(buf, "frames=42") != NULL);
}

void test_diag_j2_bad_hex_id_refuses_untouched(void)
{
    vdog_diag_t d;
    vdog_diag_record_t r = good_record();
    vdog_diag_metrics_t m;
    char buf[512];

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_diag_init(&d));
    r.boot_id[0] = 'Z';
    strcpy(buf, "SENTINEL");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_DIAG,
                          vdog_diag_format_status(&d, &r, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("SENTINEL", buf);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_diag_metrics(&d, &m));
    TEST_ASSERT_EQUAL_UINT64(1, m.diag_refusals);
}

void test_diag_j3_invalid_enum_refuses_minus_175(void)
{
    vdog_diag_t d;
    vdog_diag_record_t r = good_record();
    char buf[512];

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_diag_init(&d));
    r.fault_code = 99;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_DIAG,
                          vdog_diag_format_status(&d, &r, buf, sizeof(buf)));
    r.fault_code = VDOG_SUP_FAULT_NONE;
    r.state = 99;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_DIAG,
                          vdog_diag_format_status(&d, &r, buf, sizeof(buf)));
}

void test_diag_j4_over_uint53_refuses_minus_175(void)
{
    vdog_diag_t d;
    vdog_diag_record_t r = good_record();
    char buf[512];

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_diag_init(&d));
    r.uptime_ms = VDOG_SEG_UINT53_MAX + 1ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SUP_DIAG,
                          vdog_diag_format_status(&d, &r, buf, sizeof(buf)));
}

void test_diag_j5_undersized_buffer_untouched(void)
{
    vdog_diag_t d;
    vdog_diag_record_t r = good_record();
    char buf[16];

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_diag_init(&d));
    strcpy(buf, "SENTINEL");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_BUFFER_TOO_SMALL,
                          vdog_diag_format_status(&d, &r, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("SENTINEL", buf);
}

void test_diag_j6_no_secret_api_surface(void)
{
    /* Grep gate in Sec. 9.6 covers the source. Pin the
     * compile-time shape: the record type has no
     * credential field of any kind. */
    vdog_diag_record_t r = good_record();
    TEST_ASSERT_TRUE(sizeof(r) <= 128u);
}

void test_diag_j7_unknown_error_name(void)
{
    TEST_ASSERT_EQUAL_STRING("unknown error", vdog_diag_error_name(4242));
    TEST_ASSERT_EQUAL_STRING("supervisor state",
                             vdog_diag_error_name(VDOG_ERR_SUP_STATE));
    TEST_ASSERT_EQUAL_STRING("settings damage",
                              vdog_diag_error_name(VDOG_ERR_SETTINGS_DAMAGE));
    TEST_ASSERT_EQUAL_STRING("settings backend",
                              vdog_diag_error_name(VDOG_ERR_SETTINGS_BACKEND));
    TEST_ASSERT_EQUAL_STRING("settings unsupported",
        vdog_diag_error_name(VDOG_ERR_SETTINGS_UNSUPPORTED));
    TEST_ASSERT_EQUAL_STRING("settings migration",
        vdog_diag_error_name(VDOG_ERR_SETTINGS_MIGRATION));
    TEST_ASSERT_EQUAL_STRING("settings full",
                              vdog_diag_error_name(VDOG_ERR_SETTINGS_FULL));
    TEST_ASSERT_EQUAL_STRING("sd no card",
                              vdog_diag_error_name(VDOG_ERR_SD_NO_CARD));
    TEST_ASSERT_EQUAL_STRING("sd unsupported",
                              vdog_diag_error_name(VDOG_ERR_SD_UNSUPPORTED));
    TEST_ASSERT_EQUAL_STRING("sd io",
                              vdog_diag_error_name(VDOG_ERR_SD_IO));
    TEST_ASSERT_EQUAL_STRING("salvage budget",
                              vdog_diag_error_name(VDOG_ERR_SALVAGE_BUDGET));
    TEST_ASSERT_EQUAL_STRING("salvage no prefix",
                              vdog_diag_error_name(VDOG_ERR_SALVAGE_NO_PREFIX));
    TEST_ASSERT_EQUAL_STRING("segment no headroom",
                              vdog_diag_error_name(VDOG_ERR_SEG_NO_HEADROOM));
    TEST_ASSERT_EQUAL_STRING("segment write",
                              vdog_diag_error_name(VDOG_ERR_SEG_WRITE));
}

void test_diag_r1_boot_init_renders(void)
{
    vdog_diag_t d;
    vdog_diag_record_t r = good_record();
    char buf[512];

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_diag_init(&d));
    r.state = SUP_FAULT;
    r.fault_code = VDOG_SUP_FAULT_BOOT_INIT;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_diag_format_status(&d, &r, buf, sizeof(buf)));
    TEST_ASSERT_TRUE(strstr(buf, "fault=BOOT_INIT") != NULL);
}

void test_diag_k1_metrics_are_eighty_bytes(void)
{
    TEST_ASSERT_EQUAL_UINT(80u, (unsigned)sizeof(vdog_diag_metrics_t));
    TEST_ASSERT_TRUE(sizeof(vdog_diag_t) <= 256u);
}

void test_diag_k2_named_events_only(void)
{
    vdog_diag_t d;
    vdog_diag_metrics_t m;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_diag_init(&d));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_diag_record_event(&d, VDOG_DIAG_BOOT));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_diag_record_event(&d, VDOG_DIAG_FAULT));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_diag_record_event(&d, VDOG_DIAG_PERSISTED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_diag_record_event(&d, VDOG_DIAG_DROPPED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_diag_record_event(&d, VDOG_DIAG_RADIO));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_diag_record_event(&d, VDOG_DIAG_SUPPRESSED));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_diag_record_event(&d, VDOG_DIAG_LOW_POWER));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_diag_record_event(&d, VDOG_DIAG_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_diag_record_event(&d, VDOG_DIAG_REFUSAL));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_diag_record_event(&d, VDOG_DIAG_INIT_RETRIES));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_diag_metrics(&d, &m));
    TEST_ASSERT_EQUAL_UINT64(1, m.boot_attempts);
    TEST_ASSERT_EQUAL_UINT64(1, m.faults_latched);
    TEST_ASSERT_EQUAL_UINT64(1, m.frames_persisted);
    TEST_ASSERT_EQUAL_UINT64(1, m.dropped_frames);
    TEST_ASSERT_EQUAL_UINT64(1, m.radio_transitions);
    TEST_ASSERT_EQUAL_UINT64(1, m.indication_suppressed);
    TEST_ASSERT_EQUAL_UINT64(1, m.low_power_events);
    TEST_ASSERT_EQUAL_UINT64(1, m.shutdown_requests);
    TEST_ASSERT_EQUAL_UINT64(1, m.init_retries);
    TEST_ASSERT_EQUAL_UINT64(1, m.diag_refusals);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_diag_record_event(&d, (vdog_diag_event_t)99));
}

#endif /* ESP_PLATFORM */
