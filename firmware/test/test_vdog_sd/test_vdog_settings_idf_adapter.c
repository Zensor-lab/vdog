/*
 * Real-ADAPTER settings suite (Stage 1.9, plan family T:
 * docs/plans/1.9-assignment.md §10 rows T-T1..T-T10, T-N7). Compiles
 * the TARGET adapter source components/vdog_sd/vdog_settings_idf.c into
 * the native binary over the stub nvs.h, driven by the in-RAM double in
 * nvs_stub.c: every case runs PRODUCTION thunks, not a model. Bodies
 * compile out for the embedded compile-only battery (ESP_PLATFORM); the
 * functions stay defined so the shared runner links on both sides.
 */
#include <unity.h>

#include "../../components/vdog_sd/vdog_settings_idf.h"

#ifndef ESP_PLATFORM /* host-only: production adapter vs the double     */

#include <string.h>

#include "nvs.h"
#include "nvs_stub.h"
#include "vdog_core.h"
#include "vdog_settings.h"

/* THE REAL adapter translation unit, host-compiled against the stub
 * nvs face (the shipped test_vdog_sd_adapter.c pattern): everything
 * below drives production thunks, not a model.                         */
#include "../../components/vdog_sd/vdog_settings_idf.c"

/* Thunks init demands but bind always replaces: a trap that would
 * shout if any case ran a core act against the wrong backend.          */
static int trap_load(void *c, const char *ns, const char *k, char *t,
                     uint8_t *f) {
    (void)c; (void)ns; (void)k; (void)t; (void)f;
    return -999;
}
static int trap_store(void *c, const char *ns, const char *k,
                      const char *t) {
    (void)c; (void)ns; (void)k; (void)t;
    return -999;
}
static int trap_erase(void *c, const char *ns, const char *k) {
    (void)c; (void)ns; (void)k;
    return -999;
}
static int trap_commit(void *c, const char *ns) {
    (void)c; (void)ns;
    return -999;
}

/* Fresh card, fresh census, released bind, instance with trap thunks.
 * Every case begins here so "ZERO other calls" means THIS case.        */
static void ad_setup(vdog_settings_t *s) {
    vdog_settings_backend_t bk;
    nvs_stub_reset();
    vdog_settings_idf_host_reset();
    memset(&bk, 0, sizeof(bk));
    bk.load = trap_load;
    bk.store = trap_store;
    bk.erase = trap_erase;
    bk.commit = trap_commit;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_init(s, &bk));
}

static void seq_expect(int i, const char *want) {
    const char *got = nvs_stub_seq(i);
    TEST_ASSERT_NOT_NULL_MESSAGE(got, "sequence ended early");
    TEST_ASSERT_EQUAL_STRING_MESSAGE(want, got, "act order [T-T9]");
}

/* ---- T-T1: bind opens ONCE, READWRITE, and asks for nothing else ---- */
void test_sad_bind_opens_namespace_once(void) {
    vdog_settings_t s;
    ad_setup(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    TEST_ASSERT_EQUAL_UINT32(1u, nvs_stub_calls(NVS_STUB_OPEN));
    TEST_ASSERT_EQUAL_STRING("vdog", NVS_STUB.last_open_ns);
    TEST_ASSERT_EQUAL_INT(NVS_READWRITE, NVS_STUB.last_open_mode);
    TEST_ASSERT_EQUAL_UINT32(0u, nvs_stub_calls(NVS_STUB_GET_PROBE));
    TEST_ASSERT_EQUAL_UINT32(0u, nvs_stub_calls(NVS_STUB_GET_READ));
    TEST_ASSERT_EQUAL_UINT32(0u, nvs_stub_calls(NVS_STUB_SET));
    TEST_ASSERT_EQUAL_UINT32(0u, nvs_stub_calls(NVS_STUB_ERASE));
    TEST_ASSERT_EQUAL_UINT32(0u, nvs_stub_calls(NVS_STUB_COMMIT));
}

/* ---- T-T2: an uninitialized partition is -163, never a retry loop ---- */
void test_sad_bind_not_initialized_is_backend_once(void) {
    vdog_settings_t s;
    ad_setup(&s);
    nvs_stub_open_fail(ESP_ERR_NVS_NOT_INITIALIZED);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND,
                                  vdog_settings_idf_bind(&s),
                                  "-163, no silent init retry [T-T2]");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, nvs_stub_calls(NVS_STUB_OPEN),
                                     "EXACTLY one nvs_open [T-T2]");
}

/* ---- T-T3: an absent key is an ANSWER: OK + found = 0 (V2-B7) -------- */
void test_sad_absent_key_is_ok_not_found(void) {
    vdog_settings_t s;
    uint8_t found = 9u;
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    ad_setup(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          s.backend.load(NULL, VDOG_SETTINGS_NAMESPACE,
                                         VDOG_SETTINGS_KEY_ACT, txt,
                                         &found));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0u, found,
                                    "absent answers OK + found=0 [T-T3]");
    /* through the core door the same answer counts as NO failure      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_load(&s));
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.backend_failures);
}

/* ---- T-T4: the 1025-byte NUL rule on BOTH passes; over-cap is -2 ---- */
void test_sad_need_counts_nul_on_both_passes(void) {
    vdog_settings_t s;
    uint8_t found = 0u;
    char big[VDOG_SETTINGS_TEXT_MAX + 1u];
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    size_t k;
    ad_setup(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    for (k = 0; k < VDOG_SETTINGS_TEXT_MAX; k++) {
        big[k] = 'z';
    }
    big[VDOG_SETTINGS_TEXT_MAX] = '\0';
    nvs_stub_put(VDOG_SETTINGS_KEY_ACT, big); /* exactly 1024 + NUL     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          s.backend.load(NULL, VDOG_SETTINGS_NAMESPACE,
                                         VDOG_SETTINGS_KEY_ACT, txt,
                                         &found));
    TEST_ASSERT_EQUAL_UINT8(1u, found);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        VDOG_SETTINGS_TEXT_MAX + 1u, NVS_STUB.last_probe_need_in,
        "probe passed 1025: the NUL COUNTS (B3-2) [T-T4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        VDOG_SETTINGS_TEXT_MAX + 1u, NVS_STUB.last_read_need_in,
        "read passed 1025 too [T-T4]");
    /* a card claiming MORE than cap is the caller's short buffer: -2,
     * never DAMAGE, and the core door counts it once.                  */
    nvs_stub_get_size(VDOG_SETTINGS_KEY_ACT, VDOG_SETTINGS_TEXT_MAX + 2u);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_BUFFER_TOO_SMALL,
                                  s.backend.load(NULL, VDOG_SETTINGS_NAMESPACE,
                                                 VDOG_SETTINGS_KEY_ACT, txt,
                                                 &found),
                                  "over-cap need is -2, never -162 [T-T4]");
}

/* ---- T-T5: INVALID_LENGTH from the card is -2, never DAMAGE ---------- */
void test_sad_invalid_length_is_too_small(void) {
    vdog_settings_t s;
    uint8_t found = 9u;
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    ad_setup(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    nvs_stub_put(VDOG_SETTINGS_KEY_CK, "abcd1234");
    nvs_stub_get_fail(VDOG_SETTINGS_KEY_CK, ESP_ERR_NVS_INVALID_LENGTH);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_BUFFER_TOO_SMALL,
                                  s.backend.load(NULL, VDOG_SETTINGS_NAMESPACE,
                                                 VDOG_SETTINGS_KEY_CK, txt,
                                                 &found),
                                  "pinned INVALID_LENGTH maps -2 [T-T5]");
}

/* ---- R1-F7: the READ pass alone refusing INVALID_LENGTH is ALSO -2.
 * The probe answers with the size; the adapter then asks for the
 * bytes and the card refuses - nvs.h:40 says that is the caller's
 * short buffer, so BUFFER_TOO_SMALL, never BACKEND (-162).            */
void test_sad_read_pass_invalid_length_is_too_small(void) {
    vdog_settings_t s;
    uint8_t found = 9u;
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    ad_setup(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    nvs_stub_put(VDOG_SETTINGS_KEY_CK, "abcd1234");
    nvs_stub_get_fail_read(VDOG_SETTINGS_KEY_CK,
                           ESP_ERR_NVS_INVALID_LENGTH);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_BUFFER_TOO_SMALL,
                                  s.backend.load(NULL, VDOG_SETTINGS_NAMESPACE,
                                                 VDOG_SETTINGS_KEY_CK, txt,
                                                 &found),
                                  "read-pass refusal maps -2 [R1-F7]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, nvs_stub_calls(NVS_STUB_GET_PROBE),
                                   "the probe was asked and answered");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, nvs_stub_calls(NVS_STUB_GET_READ),
                                   "the read was asked [R1-F7]");
    /* A refusal reports NOTHING: the out-params stay exactly as the
     * caller left them (the same face T-T5 pins for the probe).      */
    TEST_ASSERT_EQUAL_UINT8(9u, found);
}

/* ---- T-T6: the three full-space codes map -166; other is -163 -------- */
void test_sad_full_family_maps_sixteen_six(void) {
    vdog_settings_t s;
    ad_setup(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    nvs_stub_set_fail(ESP_ERR_NVS_NOT_ENOUGH_SPACE);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_FULL,
                                  s.backend.store(NULL, "vdog", "stg", "x"),
                                  "NOT_ENOUGH_SPACE is -166 [T-T6]");
    nvs_stub_reset();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    nvs_stub_set_fail(ESP_ERR_NVS_NO_FREE_PAGES);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_FULL,
                                  s.backend.store(NULL, "vdog", "stg", "x"),
                                  "NO_FREE_PAGES is -166 [T-T6]");
    nvs_stub_reset();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    nvs_stub_set_fail(ESP_ERR_NVS_VALUE_TOO_LONG);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_FULL,
                                  s.backend.store(NULL, "vdog", "stg", "x"),
                                  "VALUE_TOO_LONG is -166 [T-T6]");
    nvs_stub_reset();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    nvs_stub_set_fail(ESP_ERR_NVS_INVALID_HANDLE);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND,
                                  s.backend.store(NULL, "vdog", "stg", "x"),
                                  "any other refusal is -163 [T-T6]");
}

/* ---- T-T7: erasing a key the card never held is idempotent OK -------- */
void test_sad_erase_absent_is_idempotent_ok(void) {
    vdog_settings_t s;
    ad_setup(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK,
                                  s.backend.erase(NULL, "vdog", "stg"),
                                  "NOT_FOUND erase is OK [T-T7]");
    TEST_ASSERT_EQUAL_UINT32(1u, nvs_stub_calls(NVS_STUB_ERASE));
}

/* ---- T-T8: a refused commit travels as -163, once, no retry ---------- */
void test_sad_refused_commit_is_backend_once(void) {
    vdog_settings_t s;
    ad_setup(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    nvs_stub_commit_fail(ESP_ERR_NVS_NO_FREE_PAGES);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND,
                                  s.backend.commit(NULL, "vdog"),
                                  "refused commit is -163 [T-T8]");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, nvs_stub_calls(NVS_STUB_COMMIT),
                                     "NEVER retried [T-T8]");
}

/* ---- T-T9: the NINE acts, in order, through the REAL thunks ---------- */
void test_sad_nine_acts_ordered_through_real_adapter(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    int n = 0;
    ad_setup(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_load(&s));
    memset(&p, 0, sizeof(p));
    memset(&r, 0, sizeof(r));
    p.has_profile = 1;
    p.profile.width = 640u;
    p.profile.height = 480u;
    p.profile.fps = 15u;
    p.profile.jpeg_quality = 80u;
    p.has_preview = 1u;
    p.preview_enabled = 1u;
    p.expected_revision = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_UINT8(1u, r.applied);
    /* the LAST nine card acts are the plan's verbatim nine [§5.4]     */
    n = 0;
    while (nvs_stub_seq(n + 1) != NULL) {
        n++;
    }
    seq_expect(n - 8, "set:stg");
    seq_expect(n - 7, "commit");
    seq_expect(n - 6, "set:ck");
    seq_expect(n - 5, "commit");
    seq_expect(n - 4, "set:act");
    seq_expect(n - 3, "commit");
    seq_expect(n - 2, "er:ck");
    seq_expect(n - 1, "er:stg");
    seq_expect(n, "commit");
    TEST_ASSERT_EQUAL_UINT32(3u, nvs_stub_calls(NVS_STUB_SET));
    TEST_ASSERT_EQUAL_UINT32(2u, nvs_stub_calls(NVS_STUB_ERASE));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        4u, nvs_stub_calls(NVS_STUB_COMMIT),
        "ONE trailing commit after the erase pair, never per-op [B1]");
    /* the durable bytes ARE the record: act stands, the pair is gone  */
    TEST_ASSERT_NOT_NULL(nvs_stub_get(VDOG_SETTINGS_KEY_ACT));
    TEST_ASSERT_NULL(nvs_stub_get(VDOG_SETTINGS_KEY_STG));
    TEST_ASSERT_NULL(nvs_stub_get(VDOG_SETTINGS_KEY_CK));
}

/* ---- T-N7: a foreign namespace is refused BEFORE any card call ------- */
void test_sad_foreign_namespace_zero_calls_counts_once(void) {
    vdog_settings_t s;
    ad_setup(&s);
    TEST_ASSERT_EQUAL_INT_MESSAGE(
        VDOG_ERR_SETTINGS_BACKEND, vdog_settings_idf_bind_ns(&s, "other"),
        "a foreign ns is a programming error: -163 [T-N7]");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0u, nvs_stub_calls(NVS_STUB_OPEN),
                                     "refused BEFORE any card call");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.metrics.backend_failures,
                                     "counted once, §7.3 verbatim");
}

/* ---- unbound thunks answer INVALID_ARG, never touch the card -------- */
void test_sad_unbound_thunks_refuse_without_card_traffic(void) {
    vdog_settings_t s;
    uint8_t found = 9u;
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    ad_setup(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    vdog_settings_idf_host_reset(); /* the bind is gone; thunks stand   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          s.backend.load(NULL, "vdog", "act", txt, &found));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          s.backend.store(NULL, "vdog", "stg", "x"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          s.backend.erase(NULL, "vdog", "stg"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          s.backend.commit(NULL, "vdog"));
    TEST_ASSERT_EQUAL_UINT32(0u, nvs_stub_calls(NVS_STUB_GET_PROBE));
    TEST_ASSERT_EQUAL_UINT32(0u, nvs_stub_calls(NVS_STUB_SET));
    TEST_ASSERT_EQUAL_UINT32(0u, nvs_stub_calls(NVS_STUB_ERASE));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0u, nvs_stub_calls(NVS_STUB_COMMIT),
                                     "an unbound face makes ZERO asks");
}

/* ---- bind null-args are INVALID_ARG before anything else ------------- */
void test_sad_bind_null_args_are_invalid_arg(void) {
    vdog_settings_t s;
    ad_setup(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_settings_idf_bind_ns(NULL, "vdog"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_settings_idf_bind_ns(&s, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_settings_idf_bind(NULL));
    TEST_ASSERT_EQUAL_UINT32(0u, nvs_stub_calls(NVS_STUB_OPEN));
}

/* ---- re-binding the same namespace is the documented no-op ----------- */
void test_sad_rebind_same_namespace_is_noop(void) {
    vdog_settings_t s;
    ad_setup(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_idf_bind(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_settings_idf_bind_ns(&s,
                                                    VDOG_SETTINGS_NAMESPACE));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1u, nvs_stub_calls(NVS_STUB_OPEN),
                                     "the handle is kept, never reopened");
}

#else /* ESP_PLATFORM: compile-only qualification (never run on target) */

void test_sad_bind_opens_namespace_once(void) {}
void test_sad_bind_not_initialized_is_backend_once(void) {}
void test_sad_absent_key_is_ok_not_found(void) {}
void test_sad_need_counts_nul_on_both_passes(void) {}
void test_sad_invalid_length_is_too_small(void) {}
void test_sad_read_pass_invalid_length_is_too_small(void) {}
void test_sad_full_family_maps_sixteen_six(void) {}
void test_sad_erase_absent_is_idempotent_ok(void) {}
void test_sad_refused_commit_is_backend_once(void) {}
void test_sad_nine_acts_ordered_through_real_adapter(void) {}
void test_sad_foreign_namespace_zero_calls_counts_once(void) {}
void test_sad_unbound_thunks_refuse_without_card_traffic(void) {}
void test_sad_bind_null_args_are_invalid_arg(void) {}
void test_sad_rebind_same_namespace_is_noop(void) {}

#endif /* ESP_PLATFORM */
