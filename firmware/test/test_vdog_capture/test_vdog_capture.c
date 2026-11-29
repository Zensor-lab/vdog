/*
 * Host (native environment) tests for the vdog portable capture core
 * (package 1.3, plan A2/A4). Run with: pio test -d firmware -e native
 * (HOST evidence only).
 *
 * This TU pins the JPEG structure validator (media-v1 hard bounds +
 * ITU-T T.81 marker classes per plan v2 finding 1); the step-lifecycle
 * tests (queue-full vs pool exhaustion, oversize, timestamp ties,
 * invalid battery, measured FPS/memory, shutdown, pin-map gate) live in
 * test_vdog_capture_steps.c. Shared fake driver + JPEG builders come
 * from fake_capture.c.
 */
#include <stdlib.h>
#include <string.h>

#include "unity.h"

#include "fake_capture.h"
#include "vdog_capture.h"
#include "vdog_sensor.h"

extern int vdog_capture_cpp_smoke(void);

/* step-lifecycle tests (test_vdog_capture_steps.c) */
extern void test_step_enqueues_valid(void);
extern void test_step_svga_profile(void);
extern void test_step_oversize_dropped_with_counter(void);
extern void test_step_queue_full_distinct_from_exhaustion(void);
extern void test_step_timestamp_ties_dropped(void);
extern void test_step_invalid_battery_releases_cleanly(void);
extern void test_step_acquire_failure_counts(void);
extern void test_measured_fps_from_timestamps(void);
extern void test_measured_memory_counters(void);
extern void test_init_validation(void);
extern void test_start_failure_retry_and_double_start(void);
extern void test_shutdown_drains_and_seals(void);
extern void test_consumer_holds_during_shutdown(void);
extern void test_release_double_refused_pop_empty(void);
extern void test_release_identity_and_held_overflow(void);
extern void test_delivery_aliasing_regression(void);
extern void test_deferred_teardown_contract(void);
extern void test_identity_gate(void);
extern void test_delivery_serial_across_restart(void);
extern void test_owner_ticket_matrix(void);
extern void test_adapter_init_rollback(void);
extern void test_adapter_first_use_dirty_storage(void);
extern void test_adapter_step_sealed_status(void);
extern void test_adapter_deferred_teardown(void);
extern void test_pin_map_reviewed_passes(void);
extern void test_pin_map_negative_battery(void);
extern void test_pin_map_role_mismatch(void);

void setUp(void) {}
void tearDown(void) {}

/* ---- validator: realistic sequences + exact SOF matching -------------- */

static void test_validator_canonical(void)
{
    jpeg_opts_t o;
    size_t len;

    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_OK,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
    TEST_ASSERT_EQUAL_STRING("ok", vdog_jpeg_verdict_name(VDOG_JPEG_OK));

    jpeg_opts_valid(&o, 800u, 600u);
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_OK,
        vdog_capture_validate_jpeg(g_buf, len, 800u, 600u));

    /* minimal legal set (no APP0/DQT/DHT) still parses */
    jpeg_opts_valid(&o, 640u, 480u);
    o.app0 = 0; o.dqt = 0; o.dht = 0;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_OK,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
}

static void test_validator_exact_sof_match(void)
{
    jpeg_opts_t o;
    size_t len;

    jpeg_opts_valid(&o, 639u, 480u);          /* 1 pixel off in width      */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_SOF_MISMATCH,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
    jpeg_opts_valid(&o, 640u, 481u);          /* 1 pixel off in height     */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_SOF_MISMATCH,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
    jpeg_opts_valid(&o, 800u, 600u);          /* SVGA != VGA expectation   */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_SOF_MISMATCH,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
}

static void test_validator_sof_overbound(void)
{
    jpeg_opts_t o;
    size_t len;

    jpeg_opts_valid(&o, 1601u, 480u);         /* > media-v1 1600            */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_SOF_OVERBOUND,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
    jpeg_opts_valid(&o, 640u, 0u);            /* zero height                */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_SOF_OVERBOUND,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
    jpeg_opts_valid(&o, 0u, 480u);            /* zero width                 */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_SOF_OVERBOUND,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
    /* defensive: caller-side bogus want dims are the parser's problem too */
    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_BAD_PROFILE,
        vdog_capture_validate_jpeg(g_buf, len, 0u, 480u));
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_BAD_PROFILE,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 1601u));
}

static void test_validator_boundary_verdicts(void)
{
    jpeg_opts_t o;
    size_t len;

    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_ZERO_LEN,
        vdog_capture_validate_jpeg(NULL, 0u, 640u, 480u));
    {
        /* Reviewer round 1, finding 1: len==1 must return NO_SOI without
         * EVER reading data[1] (guard-page proven upstream). */
        static const uint8_t one[1] = { 0xFFu };
        TEST_ASSERT_EQUAL_INT(VDOG_JPEG_NO_SOI,
            vdog_capture_validate_jpeg(one, 1u, 640u, 480u));
    }
    {
        /* Reviewer round 1, finding 1: len==1 must return NO_SOI without
         * EVER reading data[1] (guard-page proven upstream). */
        static const uint8_t one[1] = { 0xFFu };
        TEST_ASSERT_EQUAL_INT(VDOG_JPEG_NO_SOI,
            vdog_capture_validate_jpeg(one, 1u, 640u, 480u));
    }
    {
        /* Reviewer round 1, finding 1: len==1 must return NO_SOI without
         * EVER reading data[1] (guard-page proven upstream). */
        static const uint8_t one[1] = { 0xFFu };
        TEST_ASSERT_EQUAL_INT(VDOG_JPEG_NO_SOI,
            vdog_capture_validate_jpeg(one, 1u, 640u, 480u));
    }
    /* oversize BEFORE any inspection: even a NULL payload returns
     * OVERSIZE, proving oversized frames are never parsed */
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_OVERSIZE,
        vdog_capture_validate_jpeg(NULL,
                                   (size_t)VDOG_CAPTURE_MAX_FRAME_BYTES + 1u,
                                   640u, 480u));
    /* exact bound is NOT oversize */
    TEST_ASSERT_NOT_EQUAL(VDOG_JPEG_OVERSIZE,
        vdog_capture_validate_jpeg(NULL,
                                   (size_t)VDOG_CAPTURE_MAX_FRAME_BYTES,
                                   640u, 480u));
    /* NULL data with a bounded nonzero len is a caller bug */
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_MALFORMED,
        vdog_capture_validate_jpeg(NULL, 4u, 640u, 480u));

    jpeg_opts_valid(&o, 640u, 480u);
    o.drop_soi = 1;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_NO_SOI,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    jpeg_opts_valid(&o, 640u, 480u);
    o.drop_eoi = 1;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_NO_EOI,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    jpeg_opts_valid(&o, 640u, 480u);
    o.extra_after_eoi = 1u;                   /* trailing byte after EOI    */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_NO_EOI,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
}

static void test_validator_sof_missing(void)
{
    jpeg_opts_t o;
    size_t len;

    jpeg_opts_valid(&o, 640u, 480u);
    o.drop_sof = 1;                           /* SOS without any SOF        */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_SOF_MISSING,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    jpeg_opts_valid(&o, 640u, 480u);
    o.drop_sof = 1;
    o.sos = 0;                                /* no SOF, straight to EOI    */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_SOF_MISSING,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
}

static void test_validator_malformed(void)
{
    jpeg_opts_t o;
    size_t len;

    jpeg_opts_valid(&o, 640u, 480u);
    o.eoi_mid = 1;                            /* data after an EOI          */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_MALFORMED,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    jpeg_opts_valid(&o, 640u, 480u);
    o.ff00_before_marker = 1;                 /* FF 00 outside entropy      */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_MALFORMED,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    jpeg_opts_valid(&o, 640u, 480u);
    o.dqt_len = 1u;                           /* segment length < 2         */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_MALFORMED,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
}

static void test_validator_truncated(void)
{
    jpeg_opts_t o;
    size_t len;
    size_t cut;

    jpeg_opts_valid(&o, 640u, 480u);
    o.dqt_len = 0xFFFFu;                      /* DQT claims past the tail   */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_TRUNCATED,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    /* every strict prefix of a valid stream is rejected — never OK */
    jpeg_opts_valid(&o, 640u, 480u);
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_OK,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
    for (cut = 0u; cut < len; ++cut) {
        /* exact-size copies: an over-read past the declared length cannot
         * hide in a spare-global tail (reviewer round 1) */
        uint8_t *exact = (uint8_t *)malloc(cut == 0u ? 1u : cut);
        vdog_jpeg_verdict_t v;
        TEST_ASSERT_NOT_NULL(exact);
        memcpy(exact, g_buf, cut == 0u ? 1u : cut);
        v = vdog_capture_validate_jpeg(exact, cut, 640u, 480u);
        free(exact);
        TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_JPEG_OK, v, "prefix accepted!");
        TEST_ASSERT_NOT_EQUAL_MESSAGE(VDOG_JPEG_OVERSIZE, v,
                                      "prefix counted as oversize!");
    }
}

static void test_validator_dqt_is_never_sof(void)
{
    jpeg_opts_t o;
    size_t len;

    /* The lead finding 1 case: with the realistic marker sequence the
     * 0xDB DQT segment must be SKIPPED BY LENGTH and never credited as
     * SOF — a frame that has DQT but no real SOF is SOF_MISSING. */
    jpeg_opts_valid(&o, 640u, 480u);
    o.drop_sof = 1;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_SOF_MISSING,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
    jpeg_opts_valid(&o, 640u, 480u);          /* with DQT: OK               */
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_OK,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));
}

static void test_validator_standalone_tem_rst(void)
{
    /* Plan v2 finding 1 pins TEM (FF 01) and RSTn (FF D0-D7) as
     * STANDALONE (no length field) members of the marker walk — they are
     * accepted anywhere between markers, including BEFORE the first SOS
     * (where the entropy-data allowance below does not apply). Pinned
     * here so the contract cannot drift. SOF0 says 480x640. */
    static const uint8_t s[] = {
        0xFFu, 0xD8u,                                       /* SOI          */
        0xFFu, 0x01u,                                       /* TEM          */
        0xFFu, 0xD0u,                                       /* RST0         */
        0xFFu, 0xC0u, 0x00u, 0x11u, 0x08u,
        0x01u, 0xE0u, 0x02u, 0x80u, 0x03u,
        0x01u, 0x22u, 0x00u, 0x02u, 0x11u, 0x01u, 0x03u, 0x11u, 0x01u,
        0xFFu, 0xDAu, 0x00u, 0x0Cu, 0x03u,                  /* SOS          */
        0x01u, 0x00u, 0x02u, 0x11u, 0x03u, 0x11u, 0x00u, 0x3Fu, 0x00u,
        0x11u, 0x22u,
        0xFFu, 0x00u,                                       /* stuffed FF   */
        0xFFu, 0xD1u,                                       /* RST1         */
        0xFFu, 0xD9u                                        /* EOI          */
    };
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_OK,
        vdog_capture_validate_jpeg(s, sizeof(s), 640u, 480u));
}

static void test_validator_segments_and_sof_variants(void)
{
    jpeg_opts_t o;
    size_t len;

    /* COM and DRI ride the generic length-skipping path (T.81 B.2.4) */
    jpeg_opts_valid(&o, 640u, 480u);
    o.com = 1; o.dri = 1;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_OK,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    /* a DHT whose length field lies past the tail is TRUNCATED */
    jpeg_opts_valid(&o, 640u, 480u);
    o.dht_len = 0xFFFFu;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_TRUNCATED,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    /* 0xC2 (progressive) is inside the exact SOF candidate set */
    jpeg_opts_valid(&o, 640u, 480u);
    o.sof_marker = 0xC2u;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_OK,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    /* 0xC4 is DHT, 0xC8/0xCC are reserved — NEVER SOF: with them as the
     * only candidate the walk must skip them by length (uninterpreted)
     * and the SOS then fails SOF_MISSING. */
    {
        static const uint8_t not_sof[] = { 0xC4u, 0xC8u, 0xCCu };
        unsigned t;
        for (t = 0u; t < 3u; ++t) {
            jpeg_opts_valid(&o, 640u, 480u);
            o.sof_marker = not_sof[t];
            len = build_jpeg(g_buf, &o);
            TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_JPEG_SOF_MISSING,
                vdog_capture_validate_jpeg(g_buf, len, 640u, 480u),
                "non-SOF marker credited as SOF!");
        }
    }
}

static void test_validator_no_scan_and_entropy_fill(void)
{
    jpeg_opts_t o;
    size_t len;

    /* Reviewer P2 (a): SOF + EOI with NO SOS anywhere is NO_SCAN. */
    jpeg_opts_valid(&o, 640u, 480u);
    o.no_scan = 1;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_NO_SCAN,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    /* Reviewer P2 (b): FF fill run + in-scan restart stays inside the
     * scan (T.81 B.2.4.4) — the scan data that follows is legal. */
    jpeg_opts_valid(&o, 640u, 480u);
    o.fill_before_rst = 1;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_OK,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    /* the new verdict has a stable name for logs/tests */
    TEST_ASSERT_EQUAL_STRING("no_scan",
                             vdog_jpeg_verdict_name(VDOG_JPEG_NO_SCAN));
}

static void test_validator_empty_scan_and_reserved(void)
{
    jpeg_opts_t o;
    size_t len;

    /* Reviewer P2 (round 3): a scan HEADER with zero entropy octets is
     * not a scan — SOS immediately followed by EOI is NO_SCAN, ... */
    jpeg_opts_valid(&o, 640u, 480u);
    o.empty_scan = 1;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_NO_SCAN,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    /* ... and a bare in-scan RST0 is a restart marker, not data. */
    jpeg_opts_valid(&o, 640u, 480u);
    o.rst_only = 1;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_NO_SCAN,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    /* A reserved JPG-extension marker must never be swallowed inside the
     * scan without its length field: the segment walk owns it (here the
     * EOI octets would masquerade as the length -> out of bounds). */
    jpeg_opts_valid(&o, 640u, 480u);
    o.reserved_no_len = 1;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_TRUE_MESSAGE(
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u) != VDOG_JPEG_OK,
        "reserved marker consumed in-scan without its length!");

    /* Reviewer P2 (round 4): fill octets precede MARKERS only — a stuffed
     * zero escapes exactly ONE coded FF, so FF FF 00 inside the scan is
     * malformed, never scan data. */
    jpeg_opts_valid(&o, 640u, 480u);
    o.ff00_multifill = 1;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT(VDOG_JPEG_MALFORMED,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u));

    /* Reviewer P2 (round 6): a COMPLETED scan does not vouch for a second
     * frame. A byte-identical SOF after the scan (legal size, matching
     * dimensions) must be rejected — the supported payload class is
     * single-frame, and here the second frame would reach EOI with no
     * scan of its own while saw_scan still reports the first. */
    jpeg_opts_valid(&o, 640u, 480u);
    o.scanless_sof = 1;
    len = build_jpeg(g_buf, &o);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_JPEG_MALFORMED,
        vdog_capture_validate_jpeg(g_buf, len, 640u, 480u),
        "second (scanless) frame header accepted!");
}

static void test_cpp_smoke_linkage(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_capture_cpp_smoke());
}

#define ALL_CAPTURE_TESTS()                                                  \
    RUN_TEST(test_validator_canonical);                                      \
    RUN_TEST(test_validator_exact_sof_match);                                \
    RUN_TEST(test_validator_sof_overbound);                                  \
    RUN_TEST(test_validator_boundary_verdicts);                              \
    RUN_TEST(test_validator_sof_missing);                                    \
    RUN_TEST(test_validator_malformed);                                      \
    RUN_TEST(test_validator_truncated);                                      \
    RUN_TEST(test_validator_dqt_is_never_sof);                               \
    RUN_TEST(test_validator_standalone_tem_rst);                                   \
    RUN_TEST(test_validator_segments_and_sof_variants);                      \
    RUN_TEST(test_validator_no_scan_and_entropy_fill);                       \
    RUN_TEST(test_validator_empty_scan_and_reserved);                        \
    RUN_TEST(test_step_enqueues_valid);                                      \
    RUN_TEST(test_step_svga_profile);                                        \
    RUN_TEST(test_step_oversize_dropped_with_counter);                       \
    RUN_TEST(test_step_queue_full_distinct_from_exhaustion);                 \
    RUN_TEST(test_step_timestamp_ties_dropped);                              \
    RUN_TEST(test_step_invalid_battery_releases_cleanly);                    \
    RUN_TEST(test_step_acquire_failure_counts);                              \
    RUN_TEST(test_measured_fps_from_timestamps);                             \
    RUN_TEST(test_measured_memory_counters);                                 \
    RUN_TEST(test_init_validation);                                          \
    RUN_TEST(test_start_failure_retry_and_double_start);                     \
    RUN_TEST(test_shutdown_drains_and_seals);                                \
    RUN_TEST(test_consumer_holds_during_shutdown);                           \
    RUN_TEST(test_release_double_refused_pop_empty);                         \
    RUN_TEST(test_release_identity_and_held_overflow);                       \
    RUN_TEST(test_delivery_aliasing_regression);                             \
    RUN_TEST(test_deferred_teardown_contract);                               \
    RUN_TEST(test_identity_gate);                                                 \
    RUN_TEST(test_delivery_serial_across_restart);                                \
    RUN_TEST(test_owner_ticket_matrix);                                           \
    RUN_TEST(test_adapter_init_rollback);                                         \
    RUN_TEST(test_adapter_first_use_dirty_storage);                               \
    RUN_TEST(test_adapter_step_sealed_status);                                    \
    RUN_TEST(test_adapter_deferred_teardown);                                     \
    RUN_TEST(test_pin_map_reviewed_passes);                                  \
    RUN_TEST(test_pin_map_negative_battery);                                 \
    RUN_TEST(test_pin_map_role_mismatch);                                    \
    RUN_TEST(test_cpp_smoke_linkage);

#ifdef CONFIG_IDF_TARGET_ESP32S3
/* Embedded build-only contract (compile/link qualification, NEVER run in
 * package 1.3 Part A). */
void app_main(void)
{
    UNITY_BEGIN();
    ALL_CAPTURE_TESTS()
    UNITY_END();
}
#else
int main(void)
{
    UNITY_BEGIN();
    ALL_CAPTURE_TESTS()
    return UNITY_END();
}
#endif
