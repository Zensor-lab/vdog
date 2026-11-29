/*
 * Host (native environment) tests for the vdog portable sensor identity &
 * configuration model (package 1.3, plan A1/A4). Run with: pio test -d
 * firmware -e native (HOST evidence only).
 *
 * Pins the desk half of the carried-forward 1.2 deviation "correct sensor
 * identity": OV5640/OV3660 accepted, legacy OV2640 REJECTED-unqualified,
 * foreign IDs REJECTED-unknown, never-probed/probe-failed REJECTED with
 * the specific probe status, MEASURED vs CONFIGURED tags kept strictly
 * separate (a CONFIGURED value can never satisfy a detected claim), and
 * the qualified VGA/SVGA + nominal-FPS 1..30 configuration bounds.
 */
#include "unity.h"
#include "vdog_sensor.h"

extern int vdog_sensor_cpp_smoke(void);

static void mk_probed(vdog_sensor_id_t *id, uint16_t pid,
                      vdog_sensor_kind_t kind)
{
    id->pid = pid;
    id->kind = kind;
    id->source = (uint8_t)VDOG_SENSOR_SOURCE_MEASURED;
    id->probed = 1u;
}

static void test_kind_names(void)
{
    TEST_ASSERT_EQUAL_STRING("none", vdog_sensor_kind_name(VDOG_SENSOR_KIND_NONE));
    TEST_ASSERT_EQUAL_STRING("ov5640", vdog_sensor_kind_name(VDOG_SENSOR_KIND_OV5640));
    TEST_ASSERT_EQUAL_STRING("ov3660", vdog_sensor_kind_name(VDOG_SENSOR_KIND_OV3660));
    TEST_ASSERT_EQUAL_STRING("ov2640", vdog_sensor_kind_name(VDOG_SENSOR_KIND_OV2640));
    TEST_ASSERT_EQUAL_STRING("unknown", vdog_sensor_kind_name(VDOG_SENSOR_KIND_UNKNOWN));
    /* out-of-range must never return NULL */
    TEST_ASSERT_EQUAL_STRING("unknown", vdog_sensor_kind_name((vdog_sensor_kind_t)99));
}

static void test_classify_pid(void)
{
    vdog_sensor_kind_t kind = VDOG_SENSOR_KIND_NONE;

    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sensor_classify_pid(VDOG_SENSOR_PID_OV5640, &kind));
    TEST_ASSERT_EQUAL_INT(VDOG_SENSOR_KIND_OV5640, kind);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sensor_classify_pid(VDOG_SENSOR_PID_OV3660, &kind));
    TEST_ASSERT_EQUAL_INT(VDOG_SENSOR_KIND_OV3660, kind);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sensor_classify_pid(VDOG_SENSOR_PID_OV2640, &kind));
    TEST_ASSERT_EQUAL_INT(VDOG_SENSOR_KIND_OV2640, kind);
    kind = VDOG_SENSOR_KIND_NONE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_UNKNOWN,
        vdog_sensor_classify_pid(0x1234u, &kind));
    TEST_ASSERT_EQUAL_INT(VDOG_SENSOR_KIND_UNKNOWN, kind);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sensor_classify_pid(VDOG_SENSOR_PID_OV5640, NULL));
}

static void test_evidence_tags_separate(void)
{
    vdog_sensor_id_t probe;
    vdog_sensor_id_t cfg;

    vdog_sensor_id_from_probe(VDOG_SENSOR_PID_OV5640, &probe);
    TEST_ASSERT_EQUAL_UINT16(VDOG_SENSOR_PID_OV5640, probe.pid);
    TEST_ASSERT_EQUAL_INT(VDOG_SENSOR_KIND_OV5640, probe.kind);
    TEST_ASSERT_EQUAL_UINT8(VDOG_SENSOR_SOURCE_MEASURED, probe.source);
    TEST_ASSERT_EQUAL_UINT8(1u, probe.probed);

    vdog_sensor_id_from_probe(0xBEEFu, &probe);
    TEST_ASSERT_EQUAL_INT(VDOG_SENSOR_KIND_UNKNOWN, probe.kind);
    TEST_ASSERT_EQUAL_UINT8(VDOG_SENSOR_SOURCE_MEASURED, probe.source);

    vdog_sensor_id_from_config(VDOG_SENSOR_KIND_OV3660, &cfg);
    TEST_ASSERT_EQUAL_INT(VDOG_SENSOR_KIND_OV3660, cfg.kind);
    TEST_ASSERT_EQUAL_UINT8(VDOG_SENSOR_SOURCE_CONFIGURED, cfg.source);
    /* a declared value is NEVER "probed" */
    TEST_ASSERT_EQUAL_UINT8(0u, cfg.probed);

    vdog_sensor_id_from_probe(0u, NULL);   /* NULL out ignored, no crash   */
    vdog_sensor_id_from_config(VDOG_SENSOR_KIND_NONE, NULL);
}

static void test_accept_qualified(void)
{
    vdog_sensor_id_t id;

    mk_probed(&id, VDOG_SENSOR_PID_OV5640, VDOG_SENSOR_KIND_OV5640);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sensor_accept_probe(&id));
    mk_probed(&id, VDOG_SENSOR_PID_OV3660, VDOG_SENSOR_KIND_OV3660);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sensor_accept_probe(&id));
}

static void test_accept_ov2640_unqualified(void)
{
    vdog_sensor_id_t id;

    /* Legacy OV2640: rejected until a separate qualification record
     * exists — this model never accepts it. */
    mk_probed(&id, VDOG_SENSOR_PID_OV2640, VDOG_SENSOR_KIND_OV2640);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_UNQUALIFIED,
                          vdog_sensor_accept_probe(&id));
}

static void test_accept_unknown(void)
{
    vdog_sensor_id_t id;

    mk_probed(&id, 0x7725u, VDOG_SENSOR_KIND_UNKNOWN);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_UNKNOWN,
                          vdog_sensor_accept_probe(&id));
    /* forged struct: kind claims OV5640 but the pid does not agree */
    mk_probed(&id, VDOG_SENSOR_PID_OV2640, VDOG_SENSOR_KIND_OV5640);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_UNKNOWN,
                          vdog_sensor_accept_probe(&id));
}

static void test_accept_probe_failures(void)
{
    vdog_sensor_id_t id;

    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sensor_accept_probe(NULL));
    /* never probed */
    id.pid = VDOG_SENSOR_PID_OV5640;
    id.kind = VDOG_SENSOR_KIND_NONE;
    id.source = (uint8_t)VDOG_SENSOR_SOURCE_MEASURED;
    id.probed = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_PROBE, vdog_sensor_accept_probe(&id));
    /* probe flag cleared on an otherwise-known kind */
    id.kind = VDOG_SENSOR_KIND_OV5640;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_PROBE, vdog_sensor_accept_probe(&id));
    /* a CONFIGURED statement (from_config) is not a probe either */
    vdog_sensor_id_from_config(VDOG_SENSOR_KIND_OV5640, &id);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_PROBE, vdog_sensor_accept_probe(&id));
}

static void test_check_config(void)
{
    vdog_sensor_config_t cfg;

    cfg.profile = VDOG_SENSOR_PROFILE_VGA;
    cfg.expected_kind = VDOG_SENSOR_KIND_OV5640;
    cfg.nominal_fps = 30u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sensor_check_config(&cfg));
    cfg.profile = VDOG_SENSOR_PROFILE_SVGA;
    cfg.expected_kind = VDOG_SENSOR_KIND_OV3660;
    cfg.nominal_fps = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sensor_check_config(&cfg));

    cfg.nominal_fps = 0u;   /* below media-v1 1..30 */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sensor_check_config(&cfg));
    cfg.nominal_fps = 31u;  /* above media-v1 1..30 */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sensor_check_config(&cfg));
    cfg.nominal_fps = 30u;
    cfg.profile = (vdog_sensor_profile_t)VDOG_SENSOR_PROFILE_COUNT; /* not a qualified profile */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sensor_check_config(&cfg));
    cfg.profile = VDOG_SENSOR_PROFILE_VGA;
    cfg.expected_kind = VDOG_SENSOR_KIND_OV2640; /* not configurable-toward */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_UNQUALIFIED,
                          vdog_sensor_check_config(&cfg));
    cfg.expected_kind = VDOG_SENSOR_KIND_NONE;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sensor_check_config(&cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sensor_check_config(NULL));
}

static void test_profile_dims(void)
{
    uint16_t w = 0u, h = 0u;

    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sensor_profile_dims(VDOG_SENSOR_PROFILE_VGA, &w, &h));
    TEST_ASSERT_EQUAL_UINT16(640u, w);
    TEST_ASSERT_EQUAL_UINT16(480u, h);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_sensor_profile_dims(VDOG_SENSOR_PROFILE_SVGA, &w, &h));
    TEST_ASSERT_EQUAL_UINT16(800u, w);
    TEST_ASSERT_EQUAL_UINT16(600u, h);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sensor_profile_dims((vdog_sensor_profile_t)9, &w, &h));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sensor_profile_dims(VDOG_SENSOR_PROFILE_VGA, NULL, &h));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
        vdog_sensor_profile_dims(VDOG_SENSOR_PROFILE_VGA, &w, NULL));
}

static void test_compare_match_and_mismatch(void)
{
    vdog_sensor_id_t meas;
    vdog_sensor_id_t conf;

    vdog_sensor_id_from_probe(VDOG_SENSOR_PID_OV5640, &meas);
    vdog_sensor_id_from_config(VDOG_SENSOR_KIND_OV5640, &conf);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sensor_compare(&meas, &conf));

    vdog_sensor_id_from_config(VDOG_SENSOR_KIND_OV3660, &conf);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_MISMATCH,
                          vdog_sensor_compare(&meas, &conf));
}

static void test_accept_probe_measured_source_required(void)
{
    vdog_sensor_id_t forged;

    /* Reviewer round 1, finding 3: a CONFIGURED-tagged struct carrying a
     * forged probed flag must NEVER satisfy an acceptance claim — the
     * gate checks the evidence tag itself, not just `probed`. */
    mk_probed(&forged, 0x5640u, VDOG_SENSOR_KIND_OV5640);
    forged.source = (uint8_t)VDOG_SENSOR_SOURCE_CONFIGURED;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_SOURCE,
                          vdog_sensor_accept_probe(&forged));
    forged.source = (uint8_t)VDOG_SENSOR_SOURCE_MEASURED;  /* restored      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sensor_accept_probe(&forged));
}

static void test_compare_source_discipline(void)
{
    vdog_sensor_id_t meas;
    vdog_sensor_id_t conf;

    /* a CONFIGURED value can never impersonate a detection */
    vdog_sensor_id_from_config(VDOG_SENSOR_KIND_OV5640, &meas);
    vdog_sensor_id_from_config(VDOG_SENSOR_KIND_OV5640, &conf);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_SOURCE,
                          vdog_sensor_compare(&meas, &conf));

    /* probed flag cleared => probe failure, not a comparison */
    vdog_sensor_id_from_probe(VDOG_SENSOR_PID_OV5640, &meas);
    meas.probed = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SENSOR_PROBE,
                          vdog_sensor_compare(&meas, &conf));

    /* the expectation side must be a CONFIGURED statement */
    vdog_sensor_id_from_probe(VDOG_SENSOR_PID_OV5640, &meas);
    vdog_sensor_id_from_probe(VDOG_SENSOR_PID_OV5640, &conf);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sensor_compare(&meas, &conf));

    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sensor_compare(NULL, &conf));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sensor_compare(&meas, NULL));
}

static void test_cpp_smoke_linkage(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_sensor_cpp_smoke());
}

#ifdef CONFIG_IDF_TARGET_ESP32S3
/* Embedded build-only contract (compile/link qualification, NEVER run in
 * package 1.3 Part A). */
void app_main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_kind_names);
    RUN_TEST(test_classify_pid);
    RUN_TEST(test_evidence_tags_separate);
    RUN_TEST(test_accept_qualified);
    RUN_TEST(test_accept_ov2640_unqualified);
    RUN_TEST(test_accept_unknown);
    RUN_TEST(test_accept_probe_failures);
    RUN_TEST(test_accept_probe_measured_source_required);
    RUN_TEST(test_check_config);
    RUN_TEST(test_profile_dims);
    RUN_TEST(test_compare_match_and_mismatch);
    RUN_TEST(test_compare_source_discipline);
    RUN_TEST(test_cpp_smoke_linkage);
    UNITY_END();
}
#else
int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_kind_names);
    RUN_TEST(test_classify_pid);
    RUN_TEST(test_evidence_tags_separate);
    RUN_TEST(test_accept_qualified);
    RUN_TEST(test_accept_ov2640_unqualified);
    RUN_TEST(test_accept_unknown);
    RUN_TEST(test_accept_probe_failures);
    RUN_TEST(test_accept_probe_measured_source_required);
    RUN_TEST(test_check_config);
    RUN_TEST(test_profile_dims);
    RUN_TEST(test_compare_match_and_mismatch);
    RUN_TEST(test_compare_source_discipline);
    RUN_TEST(test_cpp_smoke_linkage);
    return UNITY_END();
}
#endif
