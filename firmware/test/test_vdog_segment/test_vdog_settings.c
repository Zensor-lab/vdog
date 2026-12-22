/*
 * test_vdog_settings.c - Stage 1.9 WP-2 settings battery, families J..S
 * (plan docs/plans/1.9-assignment.md §10). Host-only (§3.2 M2): the whole
 * body compiles under #ifndef ESP_PLATFORM and registers through the
 * host-only SEG_HOST_SETTINGS_TEST_LIST in test_vdog_segment.c, exactly
 * the shape the WP-1 clock battery set.
 *
 * act/stg/ck are ALWAYS full JSON records - there is NO status string
 * anywhere (V2-B2). The canonical seal is
 *   {"sv":1,"rev":N,...,"identity_ref":...,"crc32":"hhhhhhhh"}
 * with the record's own closing brace LIVING IN the suffix tail: the
 * CRC-32/ISO-HDLC covers every byte BEFORE ,"crc32":" (D-10, plan :687,
 * the CAT_NEEDLE_CRC convention of vdog_catalog.c:294). seal_txt() is
 * the mirror of the module's renderer, so every forged record is
 * byte-canonical apart from the tamper it poses.
 */
#ifndef ESP_PLATFORM

#include <stdio.h>
#include <stddef.h>
#include <string.h>

#include "fake_settings_backend.h"
#include "unity.h"
#include "vdog_clock.h"
#include "vdog_core.h"
#include "vdog_hash.h"
#include "vdog_pub_fixture.h"
#include "vdog_settings.h"

static vdog_settings_backend_t g_bk;

/* Seal a complete {...} record the canonical way: strip the record's
 * own closing brace and append the 20-byte ,"crc32":"hhhhhhhh"} tail. */
static void seal_txt(const char *rec, char *out) {
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    size_t n = strlen(rec);
    if (n > 0u && rec[n - 1u] == '}') {
        n--;
    }
    memcpy(out, rec, n);
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)out, n), hex);
    memcpy(out + n, ",\"crc32\":\"", 10u);
    memcpy(out + n + 10u, hex, 8u);
    memcpy(out + n + 18u, "\"}", 2u);
    out[n + 20u] = '\0';
}

#define PRO_JSON                                                             \
    "{\"profile_id\":\"640x480p15\",\"width\":640,\"height\":480,"           \
    "\"fps\":15,\"jpeg_quality\":80}"

static void make_off_record(uint64_t rev, char *out) {
    sprintf(out,
            "{\"sv\":1,\"rev\":%llu,\"profile\":" PRO_JSON
            ",\"network\":{\"mode\":\"off\",\"ssid\":null},"
            "\"preview_enabled\":0,\"identity_ref\":null}",
            (unsigned long long)rev);
}

static void seed_act_off(uint64_t rev) {
    char rec[VDOG_SETTINGS_TEXT_MAX + 1u];
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    make_off_record(rev, rec);
    seal_txt(rec, txt);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, fake_sb_poison(0, txt),
                                  "seed act");
}

static int boot(vdog_settings_t *s) {
    int rc = vdog_settings_init(s, &g_bk);
    if (rc != VDOG_OK) {
        return rc;
    }
    return vdog_settings_load(s);
}

/* A patch whose CAS base is the instance's CURRENT revision. */
static vdog_settings_patch_t mk_default(const vdog_settings_t *s) {
    vdog_settings_patch_t p;
    memset(&p, 0, sizeof(p));
    p.expected_revision = s->revision;
    return p;
}

static int write_acts_zero(void) {
    return fake_sb_ops(1, 3) == 0 && fake_sb_ops(2, 3) == 0 &&
           fake_sb_ops(3, 3) == 0;
}

static void card_state(uint8_t *fa, uint8_t *fb, uint8_t *fc) {
    char a[VDOG_SETTINGS_TEXT_MAX + 1u], b[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c[VDOG_SETTINGS_TEXT_MAX + 1u];
    fake_sb_state_snapshot(a, (uint8_t *)fa, b, (uint8_t *)fb, c,
                           (uint8_t *)fc);
}

static void card_is_clean(void) {
    uint8_t fa, fb, fc;
    card_state(&fa, &fb, &fc);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, fa, "act must be absent");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, fb, "stg must be absent");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, fc, "ck must be absent");
}

/* The candidate pair is GONE while act stands as want (adoption or a
 * seeded live record): the state a converged load MUST leave.        */
static void card_adopted_is(const char *want) {
    char a[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    card_state(&fa, &fb, &fc);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, fa, "act must stand");
    fake_sb_state_snapshot(a, (uint8_t *)&fa, NULL, NULL, NULL, NULL);
    TEST_ASSERT_EQUAL_STRING(want, a);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, fb, "stg must be gone");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, fc, "ck must be gone");
}

/* ---- family J: the ONE ordered load tree (§5.4) ------------------------ */

void test_set_j1_valid_act_loads_exact_and_pays_zero_writes(void) {
    vdog_settings_t s;
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, boot(&s), "clean load");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, s.loaded, "published");
    TEST_ASSERT_EQUAL_UINT64(3ull, s.revision);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, s.sv, "schema stamp");
    TEST_ASSERT_EQUAL_UINT(640u, s.profile.width);
    TEST_ASSERT_EQUAL_UINT(480u, s.profile.height);
    TEST_ASSERT_EQUAL_UINT(15u, s.profile.fps);
    TEST_ASSERT_EQUAL_UINT(80u, s.profile.jpeg_quality);
    TEST_ASSERT_EQUAL_STRING("640x480p15", s.profile_id);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_SETTINGS_MODE_OFF, s.mode, "mode");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, s.has_password, "no credential");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, s.preview_enabled, "preview");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, s.has_identity_ref, "ref null");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(),
                                  "a clean load writes NOTHING [T-J1]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)fake_sb_ops(3, 3),
                                   "commit is not a read witness");
}

void test_set_j2_virgin_load_is_empty_defaults_and_zero_writes(void) {
    vdog_settings_t s;
    fake_sb_init(&g_bk);
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, boot(&s), "virgin load is OK");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, s.loaded, "EMPTY defaults published");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, s.revision,
                                     "rev 0 until provisioned");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, s.provisioned, "not provisioned");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, (unsigned)fake_sb_ops(0, 3),
                                   "three reads, all answered absent");
    /* Audit s3 item-4 fold-in (Lead-ratified over the stale plan body
     * :1438): a virgin LOAD keeps provisionings == 0; the counter
     * bumps only at the first rev 0 -> 1 COMMIT (pinned in M1/P1). */
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, s.metrics.provisionings,
                             "nothing is fabricated at read time [T-J2]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(), "zero writes");
    card_is_clean();
}

void test_set_j3_licensed_stg_outranks_a_corrupt_act(void) {
    vdog_settings_t s;
    char rec[VDOG_SETTINGS_TEXT_MAX + 1u], txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    char ck[VDOG_CRC32_HEX_CHARS + 1u];
    fake_sb_init(&g_bk);
    make_off_record(3ull, rec);
    seal_txt(rec, txt);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(1, txt)); /* stg       */
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)txt, strlen(txt)),
                      ck); /* licence over ALL of stg                   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(2, ck));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, "{broken"));
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, boot(&s), "tree 3.1 adopts");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(3ull, s.revision,
                                     "adopted the licensed rev");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.metrics.adopt_after_crash,
                                     "one adoption, once [T-J3]");
    /* verbatim op sequence: store(act); commit(); erase(ck);
     * erase(stg); commit() - three commits would be a per-op bug.    */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(1, 0),
                                   "store(act)");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(2, 2),
                                   "erase(ck)");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(2, 1),
                                   "erase(stg)");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)fake_sb_ops(3, 3),
                                   "exactly two commits");
    card_adopted_is(txt);
}

void test_set_j4_unlicensed_corrupt_act_is_damage_never_erased(void) {
    vdog_settings_t s;
    uint8_t fa, fb, fc;
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, "{broken"));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_DAMAGE, boot(&s),
                                  "no ck, no stg: DAMAGE [T-J4]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, s.loaded, "refuses with loaded = 0");
    /* stg present, ck missing: still unlicensed */
    {
        char rec[VDOG_SETTINGS_TEXT_MAX + 1u],
             txt[VDOG_SETTINGS_TEXT_MAX + 1u];
        make_off_record(3ull, rec);
        seal_txt(rec, txt);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(1, txt));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_DAMAGE, vdog_settings_load(&s));
    /* ck present but mismatched: still unlicensed */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(2, "deadbeef"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_DAMAGE, vdog_settings_load(&s));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, s.loaded, "still refuses");
    card_state(&fa, &fb, &fc);
    TEST_ASSERT(fa && fb && fc); /* the judge copied and cleaned NOTHING */
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, fake_sb_ops(2, 3),
                                  "an unlicensed judge erases NOTHING");
}

void test_set_j5_one_flipped_char_breaks_the_licence(void) {
    vdog_settings_t s;
    char rec[VDOG_SETTINGS_TEXT_MAX + 1u], txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    char tam[VDOG_SETTINGS_TEXT_MAX + 1u];
    char ck[VDOG_CRC32_HEX_CHARS + 1u];
    char *at;
    make_off_record(3ull, rec);
    seal_txt(rec, txt);
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)txt, strlen(txt)),
                      ck);
    /* leg A: the true licence adopts (the ruler for legs B and C).   */
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, "{broken"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(1, txt));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(2, ck));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, boot(&s), "whole-literal crc licenses");
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.adopt_after_crash);
    /* leg B: ONE flipped char inside a stg value: ck != crc(stg).
     * No licence + corrupt act = DAMAGE, and NOTHING is ever written:
     * the corrupt act survives byte-exact (B2: no resurrection).     */
    strcpy(tam, txt);
    at = strstr(tam, "640x480p15");
    TEST_ASSERT_NOT_NULL(at);
    at[2] = '1'; /* one byte: 640 -> 641                                */
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, "{broken"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(1, tam));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(2, ck));
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_DAMAGE, boot(&s),
                                  "flipped stg is NOT adoptable [T-J5]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, s.loaded, "refused serves nothing");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(),
                                  "the corrupt act is never erased");
    /* leg C: the WRONG convention - crc over stg EXCLUDING its own
     * suffix - is no licence either (D-10: over the WHOLE literal).  */
    vdog_crc32_to_hex(
        vdog_crc32_buf((const uint8_t *)txt, strlen(txt) - 20u), ck);
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, "{broken"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(1, txt));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(2, ck));
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_DAMAGE, boot(&s),
                                  "prefix-only crc is no licence [T-J5]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(),
                                  "no licence, no acts");
}

/* splice a tamper into the sealed OFF record, seal it, judge at boot. */
static void judge_tamper(const char *find, const char *repl, int expect,
                         const char *why) {
    vdog_settings_t s;
    char base[VDOG_SETTINGS_TEXT_MAX + 1u];
    char half[VDOG_SETTINGS_TEXT_MAX + 1u];
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    char *at;
    make_off_record(3ull, base);
    at = strstr(base, find);
    TEST_ASSERT_NOT_NULL_MESSAGE(at, why);
    memcpy(half, base, (size_t)(at - base));
    half[at - base] = '\0';
    strcat(half, repl);
    strcat(half, at + strlen(find));
    seal_txt(half, txt);
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, txt));
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(expect, boot(&s), why);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, s.loaded, why);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(), why);
}

void test_set_j6_schema_ahead_refuses_queries_and_writes(void) {
    vdog_settings_t s;
    judge_tamper("{\"sv\":1", "{\"sv\":999", VDOG_ERR_SETTINGS_UNSUPPORTED,
                 "sv ahead of shipped [T-J6]");
    judge_tamper("{\"sv\":1", "{\"sv\":2", VDOG_ERR_SETTINGS_UNSUPPORTED,
                 "sv 2 is still ahead");
    /* queries after the refusal answer the not-loaded code (T-L4
     * renumber guard: this row IS the old T-L4 pose). The card still
     * holds the refused doc, so one more boot repeats the verdict.    */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_UNSUPPORTED, boot(&s));
    {
        vdog_settings_view_t v;
        TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_NOT_LOADED,
                                      vdog_settings_view(&s, &v),
                                      "no view over a refused schema");
    }
    {
        int code = 7;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_error(&s, &code));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_UNSUPPORTED, code);
    }
}

void test_set_j7_explicit_old_schema_reaches_the_migration_door(void) {
    vdog_settings_t s;
    judge_tamper("{\"sv\":1", "{\"sv\":0", VDOG_ERR_SETTINGS_MIGRATION,
                 "explicit sv 0 is H5's migration verdict [T-J7]");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_MIGRATION, boot(&s));
    {
        int code = 7;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_error(&s, &code));
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_MIGRATION, code);
    }
}

void test_set_j8_valid_act_residue_goes_with_one_trailing_commit(void) {
    vdog_settings_t s;
    char rec[VDOG_SETTINGS_TEXT_MAX + 1u], txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    char ck[VDOG_CRC32_HEX_CHARS + 1u];
    fake_sb_init(&g_bk);
    make_off_record(5ull, rec);
    seal_txt(rec, txt);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, txt)); /* live act  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(1, txt)); /* torn cand */
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)txt, strlen(txt)),
                      ck);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(2, ck));
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, boot(&s), "tree 2.4 cleans");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(5ull, s.revision, "live value served");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.metrics.residue_cleaned,
                                     "one cleanup [T-J8]");
    /* erase(ck); erase(stg); ONE trailing commit() - never per-op     */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(2, 2),
                                   "erase(ck)");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(2, 1),
                                   "erase(stg)");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(3, 3),
                                   "exactly ONE commit");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)fake_sb_ops(1, 3),
                                   "cleanup stores nothing");
    card_adopted_is(txt);
}

void test_set_j9_refused_cleanup_fails_closed_never_serves(void) {
    vdog_settings_t s;
    char rec[VDOG_SETTINGS_TEXT_MAX + 1u], txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    char ck[VDOG_CRC32_HEX_CHARS + 1u];
    fake_sb_init(&g_bk);
    make_off_record(5ull, rec);
    seal_txt(rec, txt);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, txt));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(1, txt));
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)txt, strlen(txt)),
                      ck);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(2, ck));
    fake_sb_fail_erase(2, VDOG_ERR_SETTINGS_BACKEND); /* erase(ck) dies  */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND, boot(&s),
                                  "cleanup refusal is BACKEND [T-J9]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, s.loaded,
                                  "M2: never serve while residue stands");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, s.metrics.residue_cleaned,
                                     "a refused cleanup cleaned nothing");
}

void test_set_j10_transport_refusal_on_act_is_backend(void) {
    vdog_settings_t s;
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    fake_sb_fail_load(0, VDOG_ERR_SETTINGS_BACKEND); /* act read dies   */
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND, boot(&s),
                                  "transport, not absent [T-J10]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, s.loaded, "refuses with loaded = 0");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(0, 3),
                                   "the refused read stopped the tree");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(), "zero further acts");
}

/* ---- family K: codec and canonical seal -------------------------------- */

void test_set_k1_default_doc_round_trips_the_fixed_golden(void) {
    vdog_settings_t s;
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    /* fixed golden: the canonical render of the EMPTY default doc,
     * seal computed offline from plan :687's byte convention.         */
    static const char GOLDEN[] =
        "{\"sv\":1,\"rev\":0,\"profile\":{\"profile_id\":\"640x480p15\","
        "\"width\":640,\"height\":480,\"fps\":15,\"jpeg_quality\":80},"
        "\"network\":{\"mode\":\"off\",\"ssid\":null},"
        "\"preview_enabled\":0,\"identity_ref\":null,"
        "\"crc32\":\"ff45215d\"}";
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_render(&s, txt,
                                                        sizeof(txt)));
    TEST_ASSERT_EQUAL_STRING_MESSAGE(GOLDEN, txt,
                                     "render == fixed golden [T-K1]");
    /* the golden parses back: poison it as act, reboot, render again  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, GOLDEN));
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_UINT64(0ull, s.revision);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_render(&s, txt,
                                                        sizeof(txt)));
    TEST_ASSERT_EQUAL_STRING(GOLDEN, txt);
}

void test_set_k2_escaping_both_ways_and_zero_u_decoding(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char a[VDOG_SETTINGS_TEXT_MAX + 1u], b[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    char out[VDOG_SETTINGS_PASSWORD_MAX + 1u];
    uint8_t present;
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    strcpy(p.network.ssid, "x\",\"rev\":999");
    p.has_password = 1;
    strcpy(p.password, "a\"b\\cdefgh"); /* 10 bytes: quote + backslash   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    fake_sb_state_snapshot(a, &fa, b, &fb, c, &fc);
    TEST_ASSERT_NOT_NULL(strstr(a, "a\\\"b\\\\c")); /* canonical escapes */
    TEST_ASSERT_NULL(strstr(a, ",\"rev\":999")); /* injection stays data */
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.revision,
                                     "injection rewrote NOTHING [T-K2]");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_password(&s, out,
                                                          sizeof(out),
                                                          &present));
    TEST_ASSERT_EQUAL_STRING("a\"b\\cdefgh", out);
    /* refusals at the patch door: 0x1F and 0x7F bytes are RANGE       */
    p = mk_default(&s);
    p.has_password = 1; /* effective mode is sta: legal pairing        */
    strcpy(p.password, "abcdefgh\x1f"); /* legal size, illegal byte    */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    strcpy(p.network.ssid, "del\x7f");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    /* durable text with a raw control byte or a \u escape: DAMAGE,
     * and the reader decodes NO \u00XX at all.                        */
    judge_tamper("\"identity_ref\":null", "\"identity_ref\":\"a\\u0041\"",
                 VDOG_ERR_SETTINGS_DAMAGE, "no \\u decoding");
    judge_tamper("\"identity_ref\":null", "\"identity_ref\":\"a\x01b\"",
                 VDOG_ERR_SETTINGS_DAMAGE, "raw 0x01 in a string");
}

void test_set_k3_hostile_docs_are_damage_without_mutation(void) {
    judge_tamper("\"preview_enabled\":0",
                 "\"preview_enabled\":0,\"preview_enabled\":0",
                 VDOG_ERR_SETTINGS_DAMAGE, "duplicate member [T-K3]");
    judge_tamper("\"identity_ref\":null}", "\"identity_ref\":null,}",
                 VDOG_ERR_SETTINGS_DAMAGE, "trailing comma");
    judge_tamper("\"identity_ref\":null}",
                 "\"identity_ref\":null} junk-after",
                 VDOG_ERR_SETTINGS_DAMAGE, "junk after the final brace");
    judge_tamper("{\"sv\":1,\"rev\":3", "{\"rev\":3,\"sv\":1",
                 VDOG_ERR_SETTINGS_DAMAGE, "member order is canonical");
    judge_tamper("\"fps\":15", "\"fps\":+15", VDOG_ERR_SETTINGS_DAMAGE,
                 "leading + is not a number");
    judge_tamper("\"fps\":15", "\"fps\":nan", VDOG_ERR_SETTINGS_DAMAGE,
                 "bare nan is not a number");
    judge_tamper("\"profile\":" PRO_JSON, "\"profile\":" PRO_JSON
                 ",\"deep\":{\"a\":{\"b\":{\"c\":{\"d\":1}}}}}",
                 VDOG_ERR_SETTINGS_DAMAGE, "depth > 3");
}

void test_set_k4_numbers_are_canonical_decimal_only(void) {
    judge_tamper("\"fps\":15", "\"fps\":015", VDOG_ERR_SETTINGS_DAMAGE,
                 "leading zero [T-K4]");
    judge_tamper("\"fps\":15", "\"fps\":1e3", VDOG_ERR_SETTINGS_DAMAGE,
                 "exponent form refused");
    judge_tamper("\"rev\":3", "\"rev\":9007199254740993",
                 VDOG_ERR_SETTINGS_DAMAGE, "above UInt53 refused");
    judge_tamper("\"jpeg_quality\":80", "\"jpeg_quality\":4294967296",
                 VDOG_ERR_SETTINGS_DAMAGE, "above uint32 refused");
}

/* ---- family L: contract domains (device-v1.yaml:1186-1234) ------------- */

void test_set_l1_numeric_extremes_and_id_lengths(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char id[VDOG_SETTINGS_PROFILE_ID_MAX + 2u];
    char ref[VDOG_SETTINGS_REF_MAX + 2u];
    size_t i;
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_ops_reset();
    /* legal extremes: 1 x 1 @1 q0 and 1600 x 1600 @30 q UINT32_MAX */
    p = mk_default(&s);
    p.has_profile = 1;
    p.profile.width = 1u;
    p.profile.height = 1u;
    p.profile.fps = 1u;
    p.profile.jpeg_quality = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    p = mk_default(&s);
    p.has_profile = 1;
    p.profile.width = 1600u;
    p.profile.height = 1600u;
    p.profile.fps = 30u;
    p.profile.jpeg_quality = 4294967295u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    /* first illegal value on each side */
    p = mk_default(&s);
    p.has_profile = 1;
    p.profile.width = 1601u;
    p.profile.height = 1600u;
    p.profile.fps = 15u;
    p.profile.jpeg_quality = 80u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_RANGE,
                                  vdog_settings_update(&s, &p, &r),
                                  "1601 refused [T-L1]");
    p.profile.width = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    p.profile.width = 640u;
    p.profile.height = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    p.profile.height = 480u;
    p.profile.fps = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    p.profile.fps = 31u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    p.profile.fps = 15u;
    /* profile_id: 1 and 40 legal; empty and 41 refused; charset      */
    p = mk_default(&s);
    p.has_profile_id = 1;
    strcpy(p.profile_id, "a");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    for (i = 0; i < 40u; i++) {
        id[i] = (i % 3u == 0u) ? '-' : 'a';
    }
    id[40] = '\0';
    p = mk_default(&s);
    p.has_profile_id = 1;
    strcpy(p.profile_id, id);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    /* A FULLY terminated 41-char id cannot exist in the declared
     * field: the hostile patch face is NO NUL anywhere in the array
     * (set_cstr_ok), which the door must refuse (D-14 zero acts).    */
    p = mk_default(&s);
    p.has_profile_id = 1;
    for (i = 0; i < sizeof(p.profile_id); i++) {
        p.profile_id[i] = 'z';
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_RANGE,
                                  vdog_settings_update(&s, &p, &r),
                                  "unterminated id refused [T-L1]");
    p = mk_default(&s);
    p.has_profile_id = 1;
    strcpy(p.profile_id, "bad id"); /* space not in [0-9A-Za-z._-]   */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    /* identity_ref: 1..64 nullable; 65 refused                       */
    for (i = 0; i < 64u; i++) {
        ref[i] = 'r';
    }
    ref[64] = '\0';
    p = mk_default(&s);
    p.has_identity_ref = 1;
    strcpy(p.identity_ref, ref);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    /* 65 chars cannot fit either: the hostile face is the FULL field
     * with no NUL anywhere - the door refuses it before any act.     */
    fake_sb_ops_reset();
    p = mk_default(&s);
    p.has_identity_ref = 1;
    for (i = 0; i < sizeof(p.identity_ref); i++) {
        p.identity_ref[i] = 'r';
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_RANGE,
                                  vdog_settings_update(&s, &p, &r),
                                  "unterminated ref refused [T-L1]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(),
                                  "D-14: refusals paid ZERO acts");
}

void test_set_l2_ssid_and_password_spans(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    size_t i;
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_ops_reset();
    /* ap with null ssid legal (network face: mode + ssid together) */
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_AP;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    /* sta demands ssid: null refused, 32 ok, 33 refused             */
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_RANGE,
                                  vdog_settings_update(&s, &p, &r),
                                  "sta without ssid [T-L2]");
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    for (i = 0; i < 32u; i++) {
        p.network.ssid[i] = 'a';
    }
    p.network.ssid[32] = '\0';
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    p.network.ssid[32] = 'b';
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    /* password 8 and 63 legal; 7 and 64 refused                     */
    p = mk_default(&s);
    p.has_password = 1;
    strcpy(p.password, "1234567");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    p = mk_default(&s);
    p.has_password = 1;
    strcpy(p.password, "12345678");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    p = mk_default(&s);
    p.has_password = 1;
    for (i = 0; i < 63u; i++) {
        p.password[i] = 'p';
    }
    p.password[63] = '\0';
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    p.password[63] = 'p';
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_OFF;
    p.has_password = 1;
    strcpy(p.password, "12345678");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_RANGE,
                                  vdog_settings_update(&s, &p, &r),
                                  "T-L5 pairing: sta only");
}

void test_set_l3_quality_uint32_end_to_end(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    /* a patch value above uint32 must be refused as uint64-parsed    */
    p = mk_default(&s);
    p.has_profile = 1;
    p.profile.width = 640u;
    p.profile.height = 480u;
    p.profile.fps = 15u;
    p.profile.jpeg_quality = 4294967295u; /* uint32 top: legal       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    /* the default render carries EXACTLY the four profile members
     * (B6-2: the v1 jpeg_end field is GONE)                          */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_render(&s, txt,
                                                        sizeof(txt)));
    TEST_ASSERT_NOT_NULL(strstr(txt, "\"width\":"));
    TEST_ASSERT_NOT_NULL(strstr(txt, "\"height\":"));
    TEST_ASSERT_NOT_NULL(strstr(txt, "\"fps\":"));
    TEST_ASSERT_NOT_NULL(strstr(txt, "\"jpeg_quality\":"));
    TEST_ASSERT_NULL(strstr(txt, "jpeg_end"));
    TEST_ASSERT_NULL(strstr(txt, "\"v\":")); /* v1 never stamps v    */
}

void test_set_l5_password_pairing_refusals(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_ops_reset();
    /* has_password with EMPTY password -> RANGE                      */
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    strcpy(p.network.ssid, "net");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    p = mk_default(&s);
    p.has_password = 1;
    p.password[0] = '\0';
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_RANGE,
                                  vdog_settings_update(&s, &p, &r),
                                  "empty password is no password [T-L5]");
    /* clear_password while effective mode is sta -> RANGE            */
    p = mk_default(&s);
    p.has_password = 1;
    strcpy(p.password, "pairing-pass");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    fake_sb_ops_reset();
    p = mk_default(&s);
    p.clear_password = 1;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_RANGE,
                                  vdog_settings_update(&s, &p, &r),
                                  "clear is for non-sta only [T-L5]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(), "ZERO acts");
}

void test_set_l6_mode_switches_preserve_the_credential(void) {
    vdog_settings_t s;
    vdog_settings_view_t v;
    char a[VDOG_SETTINGS_TEXT_MAX + 1u], b[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    strcpy(p.network.ssid, "keepme");
    p.has_password = 1;
    strcpy(p.password, "secret-pass-1");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    /* B5-2: sta -> off with no password member: APPLIED, and the
     * DURABLE bytes keep ssid + password exactly.                    */
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_OFF;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, r.applied, "decommission applies");
    fake_sb_state_snapshot(a, &fa, b, &fb, c, &fc);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a, "keepme"),
                                 "ssid preserved in the durable bytes");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a, "secret-pass-1"),
                                 "password preserved in the bytes");
    /* R1-F4 (Lead-approved fold-in 5 supersedes the pre-fold T-L6
     * masking text): view() reports the RAW stored presence - the
     * record CONTAINS the credential, so it reports 1 under off too,
     * agreeing with the durable bytes, render() and password().     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_view(&s, &v));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, v.has_password,
                                  "raw presence: the view never hides it");
    /* off -> sta (ssid re-supplied, password untouched): the stored
     * credential is back in force - no re-supply needed.             */
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    strcpy(p.network.ssid, "keepme");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_view(&s, &v));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, v.has_password,
                                  "in force again under sta");
    /* sta -> ap: the member STILL travels (durable bytes keep it) and
     * the raw bit still reports it (R1-F4 symmetry check).           */
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_AP;
    strcpy(p.network.ssid, "keepme");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_view(&s, &v));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, v.has_password, "raw under ap too");
    fake_sb_state_snapshot(a, &fa, b, &fb, c, &fc);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a, "secret-pass-1"),
                                 "still durable after the ap move");
}

/* R1-F1 (L) ONE door for identity_ref (plan :703 Q6 amended): the
 * patch gate and the loader consult the SAME set_ref_ok, so no update
 * that APPLIED can ever make the next boot report DAMAGE. The colon
 * and hyphen are legal; the loader's refusals are DAMAGE-with-zero-
 * writes; a 0x7F byte never reaches the render path either way.      */
void test_set_l7_identity_ref_charset_one_door_roundtrips(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char a[VDOG_SETTINGS_TEXT_MAX + 1u], b[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    /* colon + hyphen + dot + underscore + digits + both cases: THE
     * legal class, applied and durable verbatim.                     */
    p = mk_default(&s);
    p.has_identity_ref = 1;
    strcpy(p.identity_ref, "dev:unit-01._A-z9");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    fake_sb_state_snapshot(a, &fa, b, &fb, c, &fc);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a,
                           "\"identity_ref\":\"dev:unit-01._A-z9\""),
                                 "the colon survived verbatim [T-L7]");
    /* the F1 teeth: a reboot re-READS what the update wrote - before
     * the shared door the loader refused the colon and the boot
     * reported DAMAGE over an update it had itself accepted.         */
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_UINT64(1ull, s.revision);
    TEST_ASSERT_EQUAL_INT(1, s.has_identity_ref);
    TEST_ASSERT_EQUAL_STRING("dev:unit-01._A-z9", s.identity_ref);
    /* parity refusals at the LOADER: bytes the shared door refuses
     * are DAMAGE with the card untouched and ZERO acts (T-K3 shape). */
    judge_tamper("\"identity_ref\":null", "\"identity_ref\":\"bad!ref\"",
                 VDOG_ERR_SETTINGS_DAMAGE, "bang is outside Q6 class");
    judge_tamper("\"identity_ref\":null", "\"identity_ref\":\"a\x7f" "b\"",
                 VDOG_ERR_SETTINGS_DAMAGE, "raw 0x7F is not printable");
    judge_tamper("\"identity_ref\":null", "\"identity_ref\":\"a\x80" "b\"",
                 VDOG_ERR_SETTINGS_DAMAGE, "0x80 is not ASCII [R1-F6]");
    /* and the PATCH door refuses the very same bytes with RANGE and
     * zero acts - one question, one answer, both doors.              */
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_ops_reset();
    p = mk_default(&s);
    p.has_identity_ref = 1;
    strcpy(p.identity_ref, "bad!ref");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    p = mk_default(&s);
    p.has_identity_ref = 1;
    strcpy(p.identity_ref, "a\x7f" "b");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(),
                                  "both refusals paid ZERO acts [T-L7]");
}

/* R1-F5 (L) set_cstr_ok guards the ONE face a hostile patch can hide:
 * an unterminated array is judged ONLY when its has_* selects it -
 * unselected members are never read (T-P5 bytes-preserved), selected
 * ones refuse RANGE before any act.                                   */
void test_set_l8_unselected_hostile_buffers_are_never_read(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    size_t i;
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_ops_reset();
    memset(&p, 0, sizeof(p)); /* every has_* zero: nothing selected   */
    p.expected_revision = s.revision;
    for (i = 0; i < sizeof(p.network.ssid); i++) {
        p.network.ssid[i] = 'z'; /* NUL nowhere in the declared field */
    }
    for (i = 0; i < sizeof(p.password); i++) {
        p.password[i] = 'z';
    }
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_settings_update(&s, &p, &r),
                                  "unselected buffers are never read");
    TEST_ASSERT_EQUAL_INT(1, r.applied);
    /* selected: the SAME bytes are a hostile patch - RANGE, ZERO
     * acts, RAM untouched (the D-14 door, per member face).          */
    fake_sb_ops_reset();
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    for (i = 0; i < sizeof(p.network.ssid); i++) {
        p.network.ssid[i] = 'z';
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_RANGE,
                                  vdog_settings_update(&s, &p, &r),
                                  "selected unterminated ssid refused");
    /* mode sta now stands in RAM (the refused patch mutated nothing
     * from the seeded off-mode doc): make it true, then pose the
     * password member.                                               */
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    strcpy(p.network.ssid, "hotspot");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    fake_sb_ops_reset();
    p = mk_default(&s);
    p.has_password = 1;
    for (i = 0; i < sizeof(p.password); i++) {
        p.password[i] = 'z';
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_RANGE,
                                  vdog_settings_update(&s, &p, &r),
                                  "selected unterminated password refused");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(),
                                  "both hostile members paid ZERO acts");
}

/* ---- family M: the ten-counter ledger (Q10) ---------------------------- */

/* [R3-M1] load-door fixture for the PASSWORD field: copy the sealed
 * record, strip its own seal, replace EXACTLY ONE byte at a fixed
 * slot inside the "abcdefgh" value, then reseal the INTACT document.
 * Every closing brace and required member (preview_enabled,
 * identity_ref, ...) survives byte-identical, so DAMAGE can never
 * arrive through a lost brace or a dropped member - only through
 * sj_str's printable-ASCII gate. A printable control through the
 * same slot answers for the whole shape.                              */
static void judge_password_byte(const char *sealed, unsigned char byte,
                                int expect, int want_loaded,
                                const char *why) {
    vdog_settings_t s;
    char work[VDOG_SETTINGS_TEXT_MAX + 1u];
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    char *cut;
    char *at;
    strcpy(work, sealed);
    cut = strstr(work, ",\"crc32\":");
    TEST_ASSERT_NOT_NULL_MESSAGE(cut, why);
    *cut = '\0'; /* seal_txt recomputes it below                       */
    at = strstr(work, "\"password\":\"abcdefgh\"");
    TEST_ASSERT_NOT_NULL_MESSAGE(at, why);
    at += 12u; /* first value byte, past the "password": member        */
    TEST_ASSERT_EQUAL_CHAR_MESSAGE('e', at[4], why); /* ONE fixed slot  */
    at[4] = (char)byte;
    seal_txt(work, txt);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, fake_sb_poison(0, txt), why);
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(expect, boot(&s), why);
    TEST_ASSERT_EQUAL_INT_MESSAGE(want_loaded, s.loaded, why);
    if (expect == VDOG_OK) {
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, s.has_password, why);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(),
                                  "the load door pays ZERO writes");
}

static uint64_t sum10(const vdog_settings_metrics_t *m) {
    const uint64_t *v = (const uint64_t *)(const void *)m;
    uint64_t t = 0;
    size_t i;
    for (i = 0; i < 10u; i++) {
        t += v[i];
    }
    return t;
}

/* [R2-F6] The loader admits EXACTLY what the writer can emit: DEL
 * (0x7F) and every byte above it are refused on BOTH faces and BOTH
 * string fields - the patch door (RANGE, zero ops) and the load door
 * (DAMAGE, zero writes). set_printable stops at 0x7E and
 * set_render_doc escapes nothing above it, so one bar rules all.    */
void test_set_l9_the_loader_admits_no_byte_the_writer_cannot_emit(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char act[VDOG_SETTINGS_TEXT_MAX + 1u];
    char stg[VDOG_SETTINGS_TEXT_MAX + 1u];
    char ck[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;

    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s)); /* virgin                     */
    /* patch door: ssid DEL and 0x80 -> RANGE, zero ops                */
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_AP;
    strcpy(p.network.ssid, "a\x80" "b");
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_INT(1, write_acts_zero());
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_AP;
    strcpy(p.network.ssid, "a\x7f" "b");
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_RANGE,
                                  vdog_settings_update(&s, &p, &r),
                                  "DEL never passes the patch door");
    TEST_ASSERT_EQUAL_INT(1, write_acts_zero());
    /* provision a real sta + password record to tamper with           */
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    strcpy(p.network.ssid, "net");
    p.has_password = 1;
    strcpy(p.password, "abcdefgh");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    fake_sb_state_snapshot(act, &fa, stg, &fb, ck, &fc); /* BEFORE the
                                                          * tampers     */
    /* patch door: password DEL and 0x80 -> RANGE, zero ops            */
    p = mk_default(&s);
    p.has_password = 1; /* effective mode stays sta                    */
    strcpy(p.password, "abcdefg\x7f");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    p = mk_default(&s);
    p.has_password = 1;
    strcpy(p.password, "abcdefg\x80");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_UINT64(1ull, s.revision); /* the two refusals    */
    /* load door: DEL and 0x80 inside the ssid are DAMAGE              */
    judge_tamper("\"ssid\":null", "\"ssid\":\"a\x7f" "b\"",
                 VDOG_ERR_SETTINGS_DAMAGE, "DEL in an ssid [R2-F6]");
    judge_tamper("\"ssid\":null", "\"ssid\":\"a\x80" "b\"",
                 VDOG_ERR_SETTINGS_DAMAGE, "0x80 in an ssid [R2-F6]");
    /* load door: three byte-for-byte identical records whose password
     * differs from the sealed one by a SINGLE byte at the same slot
     * [R2-F6][R3-M1]: the printable control loads cleanly (loaded=1,
     * has_password kept) while 0x7F (DEL) and 0x80 refuse as DAMAGE
     * with loaded=0 - on an intact document the two verdicts can only
     * differ by sj_str's 0x20..0x7E bar.                               */
    judge_password_byte(act, '!', VDOG_OK, 1,
                        "printable byte in that slot loads [R3-M1]");
    judge_password_byte(act, 0x7Fu, VDOG_ERR_SETTINGS_DAMAGE, 0,
                        "DEL in a password [R2-F6]");
    judge_password_byte(act, 0x80u, VDOG_ERR_SETTINGS_DAMAGE, 0,
                        "0x80 in a password [R2-F6]");
}

void test_set_m1_each_counter_moves_only_under_its_pose(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    char rec[VDOG_SETTINGS_TEXT_MAX + 1u], t1[VDOG_SETTINGS_TEXT_MAX + 1u];
    char ck[VDOG_CRC32_HEX_CHARS + 1u];
    TEST_ASSERT_EQUAL_UINT_MESSAGE(80u, (unsigned)sizeof(s.metrics),
                                   "ten uint64 = 80 B (Q10)");
    /* load_attempts on a virgin boot, and nothing else               */
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.load_attempts);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, sum10(&s.metrics),
                                     "virgin boot moves EXACTLY one");
    /* cas_refusals ONLY (structural)                                 */
    p = mk_default(&s);
    p.has_profile = 1;
    p.profile.width = 1601u;
    p.profile.height = 480u;
    p.profile.fps = 15u;
    p.profile.jpeg_quality = 80u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.cas_refusals);
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.cas_conflicts);
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.provisionings);
    TEST_ASSERT_EQUAL_UINT64(2ull, sum10(&s.metrics));
    /* provisionings ONLY (rev 0 -> 1)                                */
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.metrics.provisionings,
                                     "first commit [T-M1]");
    /* a routine commit (rev 1 -> 2) moves NOTHING                    */
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_UINT64(3ull, sum10(&s.metrics));
    /* cas_conflicts ONLY                                             */
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    p.expected_revision = 99ull;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_CONFLICT,
                          vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.cas_conflicts);
    TEST_ASSERT_EQUAL_UINT64(4ull, sum10(&s.metrics));
    /* secret_reads ONLY (render)                                     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_render(&s, txt,
                                                        sizeof(txt)));
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.secret_reads);
    TEST_ASSERT_EQUAL_UINT64(5ull, sum10(&s.metrics));
    /* adopt_after_crash ONLY (fresh instance, licensed adoption)     */
    fake_sb_init(&g_bk);
    make_off_record(3ull, rec);
    seal_txt(rec, t1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(1, t1));
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)t1, strlen(t1)), ck);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(2, ck));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, "{broken"));
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.adopt_after_crash);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(2ull, sum10(&s.metrics),
                                     "adoption = load + adopt");
    /* residue_cleaned ONLY (valid act + residue)                     */
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, t1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(1, t1));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(2, ck));
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.residue_cleaned);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(2ull, sum10(&s.metrics),
                                     "cleanup = load + clean");
    /* repairs + migrations TOGETHER (v0 migration)                   */
    fake_sb_init(&g_bk);
    strcpy(txt, "{\"v\":1,\"rev\":3,\"profile\":{\"width\":640,"
                "\"height\":480,\"fps\":15,\"jpeg_quality\":80},"
                "\"network\":{\"mode\":\"off\",\"ssid\":null}}");
    seal_txt(txt, t1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, t1));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, boot(&s), "v0 migrates");
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.repairs);
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.migrations);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(3ull, sum10(&s.metrics),
                                     "migration = load + 2 (T-O1)");
}

void test_set_m2_the_internal_codec_is_not_a_secret_read(void) {
    vdog_settings_t s;
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s)); /* full codec ran on the load */
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, s.metrics.secret_reads,
                                     "load-time codec never counts [T-M2]");
}

/* ---- family N: per-op durability truth (V2-B2) ------------------------- */

void test_set_n1_a_store_is_durable_without_any_commit_success(void) {
    vdog_settings_t s;
    vdog_settings_t s2;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    fake_sb_init(&g_bk);
    seed_act_off(0ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    /* freeze after the 3rd accepted store (stg, ck, act all landed);
     * the very commit that follows store(act) refuses as well.      */
    fake_sb_crash_after(3);
    fake_sb_commit_fail_at(3);
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND,
                                  vdog_settings_update(&s, &p, &r),
                                  "the refusal is REPORTED [T-N1]");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    fake_sb_crash_after(-1);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, boot(&s2),
                                  "a fresh instance reads the stored act");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s2.revision,
                                     "per-op durability, no commit needed");
    TEST_ASSERT_EQUAL_INT(1, s2.preview_enabled);
}

void test_set_n2_crash_after_each_act_freezes_a_legal_prefix(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char old[VDOG_SETTINGS_TEXT_MAX + 1u];
    char cand[VDOG_SETTINGS_TEXT_MAX + 1u];
    char ck_of_cand[VDOG_CRC32_HEX_CHARS + 1u];
    char a[VDOG_SETTINGS_TEXT_MAX + 1u], b[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    int k;
    /* [R2-F11a] EVERY crash point of the NINE-ACT protocol, frozen by
     * fake_sb_crash_after9: k = accepted acts (stores, erases AND
     * commits in protocol order 1..9; refused acts uncounted), act
     * k+1 refuses and mutates NOTHING. Rows: (act, stg, ck) presence
     * after the freeze; reboot revision; 2.4/3.3 residue_cleaned;
     * reboot preview. Protocol: 1 store(stg) 2 commit 3 store(ck)
     * 4 commit 5 store(act) 6 commit 7 erase(ck) 8 erase(stg)
     * 9 commit - the lead's Step-5/6 rollback erases are refused too
     * while the freeze stands, exactly as a dead card refuses them. */
    static const int want_s[10][3] = {
        {1, 0, 0}, {1, 1, 0}, {1, 1, 0}, {1, 1, 1}, {1, 1, 1},
        {1, 1, 1}, {1, 1, 1}, {1, 1, 0}, {1, 0, 0}, {1, 0, 0}
    };
    static const int rev_s[10]  = {0, 0, 0, 0, 0, 1, 1, 1, 1, 1};
    static const int res_s[10]  = {0, 1, 1, 1, 1, 1, 1, 1, 0, 0};
    static const int prev_s[10] = {0, 0, 0, 0, 0, 1, 1, 1, 1, 1};
    /* first: the full success run to capture the candidate bytes     */
    fake_sb_init(&g_bk);
    seed_act_off(0ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_render(&s, cand,
                                                        sizeof(cand)));
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)cand, strlen(cand)),
                      ck_of_cand);
    {
        char rec[VDOG_SETTINGS_TEXT_MAX + 1u];
        make_off_record(0ull, rec);
        seal_txt(rec, old);
    }
    for (k = 0; k <= 9; k++) {
        fake_sb_init(&g_bk);
        seed_act_off(0ull);
        TEST_ASSERT_EQUAL_INT(0, boot(&s));
        fake_sb_crash_after9(k);
        p = mk_default(&s);
        p.has_preview = 1;
        p.preview_enabled = 1u;
        r.applied = -1;
        TEST_ASSERT_EQUAL_INT_MESSAGE(k == 9 ? VDOG_OK
                                             : VDOG_ERR_SETTINGS_BACKEND,
                                      vdog_settings_update(&s, &p, &r),
                                      "the frozen point answers");
        TEST_ASSERT_EQUAL_INT(k == 9 ? 1 : 0, r.applied);
        if (k <= 4) {
            /* lead refusal: the rollback ran inside the call and the
             * RAM view stands at the loaded record [T-N1/T-N3].      */
            TEST_ASSERT_EQUAL_UINT64(0ull, r.revision);
            TEST_ASSERT_EQUAL_INT(0, s.preview_enabled);
        } else {
            /* tail refusal: act 5 made the record durable, so RAM
             * keeps it while applied reports 0 (T-S4/S5/S6).         */
            TEST_ASSERT_EQUAL_INT(1, s.preview_enabled);
        }
        fake_sb_crash_after9(-1);
        fake_sb_state_snapshot(a, &fa, b, &fb, c, &fc);
        TEST_ASSERT_EQUAL_INT_MESSAGE(want_s[k][0], fa, "act presence");
        TEST_ASSERT_EQUAL_INT_MESSAGE(want_s[k][1], fb, "stg presence");
        TEST_ASSERT_EQUAL_INT_MESSAGE(want_s[k][2], fc, "ck presence");
        /* byte-compare against the legal prefix states [T-N2]        */
        if (fa) {
            TEST_ASSERT_EQUAL_STRING(k >= 5 ? cand : old, a);
        }
        if (fb) {
            TEST_ASSERT_EQUAL_STRING(cand, b);
        }
        if (fc) {
            TEST_ASSERT_EQUAL_STRING(ck_of_cand, c);
        }
        /* reboot leg: a FRESH instance reads exactly what the frozen
         * keyring says. The old act stays legible the whole way, so
         * the load walks 2.4: residue (if any) goes, the ACT is the
         * truth - rev 1 only once store(act) landed (k >= 5).         */
        {
            vdog_settings_t s2;
            TEST_ASSERT_EQUAL_INT(0, boot(&s2));
            TEST_ASSERT_EQUAL_UINT64_MESSAGE((uint64_t)rev_s[k],
                                             s2.revision,
                                             "the frozen act is the truth");
            TEST_ASSERT_EQUAL_INT(prev_s[k], s2.preview_enabled);
            TEST_ASSERT_EQUAL_UINT64_MESSAGE((uint64_t)res_s[k],
                                             s2.metrics.residue_cleaned,
                                             "2.4 cleaned exactly once");
            TEST_ASSERT_EQUAL_UINT64(0ull, s2.metrics.adopt_after_crash);
        }
    }
    /* ---- twin: the SAME ten interruption points on a VIRGIN card
     * (provisioning writes, act ABSENT until store(act)). A licensed
     * pair without any act (k = 3, 4) is tree 3.1 ADOPTION, so the
     * reboot already publishes rev 1 there. [R2-F11a]                */
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s)); /* virgin baseline for bytes  */
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_render(&s, cand,
                                                        sizeof(cand)));
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)cand, strlen(cand)),
                      ck_of_cand);
    for (k = 0; k <= 9; k++) {
        vdog_settings_t s2;
        static const int want_v[10][3] = {
            {0, 0, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 1}, {0, 1, 1},
            {1, 1, 1}, {1, 1, 1}, {1, 1, 0}, {1, 0, 0}, {1, 0, 0}
        };
        static const int rev_v[10]   = {0, 0, 0, 1, 1, 1, 1, 1, 1, 1};
        static const int adopt_v[10] = {0, 0, 0, 1, 1, 0, 0, 0, 0, 0};
        static const int res_v[10]   = {0, 1, 1, 0, 0, 1, 1, 1, 0, 0};
        static const int prev_v[10]  = {0, 0, 0, 1, 1, 1, 1, 1, 1, 1};
        fake_sb_init(&g_bk); /* EMPTY card: provisioning from scratch  */
        TEST_ASSERT_EQUAL_INT(0, boot(&s));
        fake_sb_crash_after9(k);
        p = mk_default(&s);
        p.has_preview = 1;
        p.preview_enabled = 1u;
        r.applied = -1;
        TEST_ASSERT_EQUAL_INT_MESSAGE(k == 9 ? VDOG_OK
                                             : VDOG_ERR_SETTINGS_BACKEND,
                                      vdog_settings_update(&s, &p, &r),
                                      "the frozen point answers");
        TEST_ASSERT_EQUAL_INT(k == 9 ? 1 : 0, r.applied);
        TEST_ASSERT_EQUAL_INT(k >= 5 ? 1 : 0, s.preview_enabled);
        fake_sb_crash_after9(-1);
        fake_sb_state_snapshot(a, &fa, b, &fb, c, &fc);
        TEST_ASSERT_EQUAL_INT_MESSAGE(want_v[k][0], fa, "virgin act");
        TEST_ASSERT_EQUAL_INT_MESSAGE(want_v[k][1], fb, "virgin stg");
        TEST_ASSERT_EQUAL_INT_MESSAGE(want_v[k][2], fc, "virgin ck");
        if (fa) {
            TEST_ASSERT_EQUAL_STRING(cand, a);
        }
        if (fb) {
            TEST_ASSERT_EQUAL_STRING(cand, b);
        }
        if (fc) {
            TEST_ASSERT_EQUAL_STRING(ck_of_cand, c);
        }
        TEST_ASSERT_EQUAL_INT(0, boot(&s2));
        TEST_ASSERT_EQUAL_UINT64_MESSAGE((uint64_t)rev_v[k], s2.revision,
                                         "the provisioning prefix freezes");
        TEST_ASSERT_EQUAL_INT(prev_v[k], s2.preview_enabled);
        TEST_ASSERT_EQUAL_UINT64_MESSAGE((uint64_t)adopt_v[k],
                                         s2.metrics.adopt_after_crash,
                                         "3.1 adopts the licensed pair");
        TEST_ASSERT_EQUAL_UINT64_MESSAGE((uint64_t)res_v[k],
                                         s2.metrics.residue_cleaned,
                                         "3.3/2.4 cleanup per the tree");
    }
}

/* [R2-F11a] The pose the S family lacked: a VIRGIN update whose act-5
 * store refuses AND whose rollback erase(ck) refuses once. The
 * licence pair cannot survive to mislead anyone (3.1 needs BOTH
 * keys); the orphan that DOES survive converges through the next
 * boot's 3.3 cleanup with the card still virgin and ZERO adoption.  */
void test_set_n2b_a_rollback_the_card_refuses_converges_next_boot(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    vdog_settings_t s2;
    char a[VDOG_SETTINGS_TEXT_MAX + 1u], b[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;

    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s)); /* virgin                     */
    fake_sb_fail_store(0, VDOG_ERR_SETTINGS_BACKEND); /* act 5 store  */
    fake_sb_fail_erase(2, VDOG_ERR_SETTINGS_BACKEND); /* rollback ck  */
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_BACKEND,
                          vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_INT(0, s.preview_enabled); /* RAM never moved   */
    fake_sb_state_snapshot(a, &fa, b, &fb, c, &fc);
    TEST_ASSERT_EQUAL_INT(0, fa); /* store(act) never landed           */
    TEST_ASSERT_EQUAL_INT(0, fb); /* the rollback's stg erase landed   */
    TEST_ASSERT_EQUAL_INT(1, fc); /* the refused ck erase left the key */
    TEST_ASSERT_EQUAL_INT(0, boot(&s2));
    TEST_ASSERT_EQUAL_UINT64(0ull, s2.revision);
    TEST_ASSERT_EQUAL_INT(0, s2.preview_enabled);
    TEST_ASSERT_EQUAL_UINT64(1ull, s2.metrics.residue_cleaned); /* 3.3 */
    TEST_ASSERT_EQUAL_UINT64(0ull, s2.metrics.adopt_after_crash);
}

/* full refusal maps AND rolls back; a commit refusal does not [T-N3] */
void test_set_n3_full_refusal_maps_and_rolls_back_commit_refusal_does_not(
    void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char a0[VDOG_SETTINGS_TEXT_MAX + 1u], b0[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c0[VDOG_SETTINGS_TEXT_MAX + 1u];
    char a1[VDOG_SETTINGS_TEXT_MAX + 1u], b1[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c1[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    fake_sb_init(&g_bk);
    seed_act_off(0ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_state_snapshot(a0, (uint8_t *)&fa, b0, (uint8_t *)&fb, c0,
                           (uint8_t *)&fc);
    /* store(act) (act 5) refused FULL: -166 travels, rollback runs   */
    fake_sb_fail_store(0, VDOG_ERR_SETTINGS_FULL);
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_FULL,
                                  vdog_settings_update(&s, &p, &r),
                                  "FULL maps to FULL, never BACKEND");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(2, 2),
                                   "rollback erase(ck) ran [T-N3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(2, 1),
                                   "rollback erase(stg) ran");
    fake_sb_state_snapshot(a1, (uint8_t *)&fa, b1, (uint8_t *)&fb, c1,
                           (uint8_t *)&fc);
    TEST_ASSERT_EQUAL_STRING(a0, a1);
    TEST_ASSERT_EQUAL_STRING(b0, b1);
    TEST_ASSERT_EQUAL_STRING(c0, c1);
    {
        vdog_settings_t s2; /* rev 0 -> 1 FULL -> reboot STILL rev 0  */
        TEST_ASSERT_EQUAL_INT(0, boot(&s2));
        TEST_ASSERT_EQUAL_UINT64(0ull, s2.revision);
    }
    /* a commit() refusal is BACKEND, never -166                      */
    fake_sb_init(&g_bk);
    seed_act_off(0ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_commit_fail_at(2);
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND,
                                  vdog_settings_update(&s, &p, &r),
                                  "commit refusal is BACKEND [T-N3]");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_UINT64(0ull, s.revision);
    /* R1-F13: a FAILING rollback erase cannot change the verdict -
     * store(act) refuses FULL, the rollback's erase(stg) also refuses,
     * yet the ORIGINAL -166 travels, applied = 0, and the residue is
     * the next boot's 2.4 business (rev unmoved after reboot).       */
    fake_sb_init(&g_bk);
    seed_act_off(0ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_fail_store(0, VDOG_ERR_SETTINGS_FULL);
    fake_sb_fail_erase(1, VDOG_ERR_SETTINGS_BACKEND);
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_FULL,
                                  vdog_settings_update(&s, &p, &r),
                                  "rollback refusal changes nothing [T-N3]");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_UINT64(0ull, s.revision);
    {
        vdog_settings_t s3;
        char a2[VDOG_SETTINGS_TEXT_MAX + 1u], b2[VDOG_SETTINGS_TEXT_MAX + 1u];
        char c2[VDOG_SETTINGS_TEXT_MAX + 1u];
        uint8_t f2, f3, f4;
        fake_sb_state_snapshot(a2, &f2, b2, &f3, c2, &f4);
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, f3,
                                      "the refused erase left stg standing");
        TEST_ASSERT_EQUAL_INT(0, boot(&s3));
        TEST_ASSERT_EQUAL_UINT64(0ull, s3.revision);
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s3.metrics.residue_cleaned,
                                         "2.4 converged the residue");
    }
}

void test_set_n4_a_damage_verdict_pays_its_exact_read_census(void) {
    vdog_settings_t s;
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, "{broken"));
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_DAMAGE, boot(&s));
    /* act, then BOTH licence keys to check for adoption: 3 reads     */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(0, 0),
                                   "act read once [T-N4]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(0, 2),
                                   "ck read once");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(0, 1),
                                   "stg read once");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(),
                                  "the judge pays ZERO write acts");
}

void test_set_n5_half_vtable_is_invalid_arg_never_unsupported(void) {
    vdog_settings_t s;
    vdog_settings_backend_t bk;
    fake_sb_init(&g_bk);
    bk = g_bk;
    bk.store = NULL;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG,
                                  vdog_settings_init(&s, &bk),
                                  "plumbing hole, not schema [T-N5]");
    bk = g_bk;
    bk.load = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_settings_init(&s, &bk));
    bk = g_bk;
    bk.erase = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_settings_init(&s, &bk));
    bk = g_bk;
    bk.commit = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_settings_init(&s, &bk));
    bk = g_bk;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_settings_init(NULL,
                                                                    &bk));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_settings_init(&s, NULL));
}

void test_set_n6_the_answer_mapping_is_face_by_face(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    uint8_t found;
    char buf[VDOG_SETTINGS_TEXT_MAX + 1u];
    fake_sb_init(&g_bk);
    /* absent is an ANSWER: OK + found = 0 (V2-B7: no NOT_FOUND face) */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, g_bk.load(NULL, "vdog", "act", buf,
                                             &found));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, (int)found, "absent answers zero");
    /* too-long mirror: -2 + backend_failures++                       */
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_fail_store(1, VDOG_ERR_BUFFER_TOO_SMALL);
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_BUFFER_TOO_SMALL,
                                  vdog_settings_update(&s, &p, &r),
                                  "-2 mirrors through [T-N6]");
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.backend_failures);
    /* FULL codes map to -166; transport maps to -163                 */
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_fail_store(1, VDOG_ERR_SETTINGS_FULL);
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_FULL,
                          vdog_settings_update(&s, &p, &r));
    fake_sb_fail_store(1, VDOG_ERR_SETTINGS_BACKEND);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_BACKEND,
                          vdog_settings_update(&s, &p, &r));
    /* erase is idempotent: an orphan ck alone cleans with OK answers */
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(2, "12345678"));
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, s.loaded,
                                  "orphan ck erased, EMPTY published");
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.residue_cleaned);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(2, 2),
                                   "erase(ck) once");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(2, 1),
                                   "erase(stg) on an ABSENT key is OK");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(3, 3),
                                   "one trailing commit");
}

static int g_ns_calls; /* N7: every face must name the ONE namespace     */

static int wrap_load(void *ctx, const char *ns, const char *key,
                     char *out, uint8_t *found) {
    TEST_ASSERT_EQUAL_STRING("vdog", ns);
    TEST_ASSERT(0 == strcmp(key, "act") || 0 == strcmp(key, "stg") ||
                0 == strcmp(key, "ck"));
    g_ns_calls++;
    return g_bk.load(ctx, ns, key, out, found);
}
static int wrap_store(void *ctx, const char *ns, const char *key,
                      const char *text) {
    TEST_ASSERT_EQUAL_STRING("vdog", ns);
    g_ns_calls++;
    return g_bk.store(ctx, ns, key, text);
}
static int wrap_erase(void *ctx, const char *ns, const char *key) {
    TEST_ASSERT_EQUAL_STRING("vdog", ns);
    g_ns_calls++;
    return g_bk.erase(ctx, ns, key);
}
static int wrap_commit(void *ctx, const char *ns) {
    TEST_ASSERT_EQUAL_STRING("vdog", ns);
    g_ns_calls++;
    return g_bk.commit(ctx, ns);
}

void test_set_n7_every_face_asks_the_one_namespace(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    vdog_settings_backend_t wrap;
    fake_sb_init(&g_bk);
    wrap = g_bk;
    wrap.load = wrap_load;
    wrap.store = wrap_store;
    wrap.erase = wrap_erase;
    wrap.commit = wrap_commit;
    g_ns_calls = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_init(&s, &wrap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_load(&s));
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT(g_ns_calls >= 3 + 9); /* three reads + the nine acts  */
    /* the foreign-namespace REFUSAL half (T-N7's bind_ns variant) is
     * an adapter-side face: posed in test_vdog_settings_idf_adapter. */
}

/* ---- family O: the v0 -> v1 migration (H5) ------------------------------ */

void test_set_o1_v0_migrates_once_through_the_nine_acts(void) {
    vdog_settings_t s;
    char v0[VDOG_SETTINGS_TEXT_MAX + 1u];
    char t1[VDOG_SETTINGS_TEXT_MAX + 1u];
    char a[VDOG_SETTINGS_TEXT_MAX + 1u];
    char b[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    fake_sb_init(&g_bk);
    strcpy(v0, "{\"v\":1,\"rev\":3,\"profile\":{\"width\":640,"
               "\"height\":480,\"fps\":15,\"jpeg_quality\":80},"
               "\"network\":{\"mode\":\"ap\",\"ssid\":\"oldnet\"}}");
    seal_txt(v0, t1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, t1));
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, boot(&s), "v0 migrates [T-O1]");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(3ull, s.revision, "every value kept");
    TEST_ASSERT_EQUAL_INT(VDOG_SETTINGS_MODE_AP, s.mode);
    TEST_ASSERT_EQUAL_STRING("oldnet", s.ssid);
    TEST_ASSERT_EQUAL_UINT(80u, s.profile.jpeg_quality);
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.repairs);
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.migrations);
    /* persisted through the SAME nine acts (audit fold-in 3)         */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, (unsigned)fake_sb_ops(1, 3),
                                   "three stores");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)fake_sb_ops(2, 3),
                                   "two erases");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(4u, (unsigned)fake_sb_ops(3, 3),
                                   "four commits");
    fake_sb_state_snapshot(a, (uint8_t *)&fa, b, (uint8_t *)&fb, c,
                           (uint8_t *)&fc);
    TEST_ASSERT(fa && !fb && !fc);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, strncmp(a, "{\"sv\":1,\"rev\":3,",
                                             15),
                                  "v1-canonical bytes on the card");
    /* a second boot migrates NOTHING further                         */
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    /* the fresh instance's OWN ledger stays empty: a second boot of
     * the migrated record repairs and migrates NOTHING.              */
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.migrations);
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.repairs);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(),
                                  "already migrated: zero writes");
}

void test_set_o2_invalid_v0_is_damage_not_repair(void) {
    vdog_settings_t s;
    char v0[VDOG_SETTINGS_TEXT_MAX + 1u], t1[VDOG_SETTINGS_TEXT_MAX + 1u];
    fake_sb_init(&g_bk);
    strcpy(v0, "{\"v\":1,\"rev\":3,\"profile\":{\"width\":\"x\","
               "\"height\":480,\"fps\":15,\"jpeg_quality\":80},"
               "\"network\":{\"mode\":\"off\",\"ssid\":null}}");
    seal_txt(v0, t1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, t1));
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_DAMAGE, boot(&s),
                                  "a migration fixes shape, not junk");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(), "ZERO writes");
}

void test_set_o3_explicit_sv_zero_mutates_nothing(void) {
    vdog_settings_t s;
    char rec[VDOG_SETTINGS_TEXT_MAX + 1u];
    char want[VDOG_SETTINGS_TEXT_MAX + 1u];
    char a1[VDOG_SETTINGS_TEXT_MAX + 1u], b1[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c1[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    char *at;
    fake_sb_init(&g_bk);
    /* ONE legal v1 record with its sv spliced to 0, re-SEALED: the
     * record is internally intact - only the schema marker is off,
     * so the ledger door must answer, not the codec.                 */
    make_off_record(3ull, rec);
    at = strstr(rec, "{\"sv\":1");
    TEST_ASSERT_NOT_NULL(at);
    at[6] = '0'; /* sv:0 */
    seal_txt(rec, want);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, want));
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_MIGRATION, boot(&s),
                                  "H5's verdict [T-O3]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(), "zero mutation");
    fake_sb_state_snapshot(a1, &fa, b1, &fb, c1, &fc);
    TEST_ASSERT(fa && !fb && !fc);
    TEST_ASSERT_EQUAL_STRING(want, a1);
}

void test_set_o4_schema_ahead_erases_nothing(void) {
    vdog_settings_t s;
    char rec[VDOG_SETTINGS_TEXT_MAX + 1u];
    char want[VDOG_SETTINGS_TEXT_MAX + 1u];
    char a1[VDOG_SETTINGS_TEXT_MAX + 1u], b1[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c1[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    char *at;
    fake_sb_init(&g_bk);
    /* sv spliced AHEAD of the shipped 1, re-sealed intact: the ledger
     * door answers UNSUPPORTED before the codec sees damage (T-J6).  */
    make_off_record(3ull, rec);
    at = strstr(rec, "{\"sv\":1");
    TEST_ASSERT_NOT_NULL(at);
    at[6] = '2'; /* sv:2, ahead of shipped 1 */
    seal_txt(rec, want);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, want));
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_UNSUPPORTED, boot(&s),
                                  "T-J6's pose at the ledger door");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, fake_sb_ops(2, 3), "ZERO erases");
    fake_sb_state_snapshot(a1, &fa, b1, &fb, c1, &fc);
    TEST_ASSERT(fa && !fb && !fc);
    TEST_ASSERT_EQUAL_STRING(want, a1);
}

/* [R2-F5] The repair the card refuses to KEEP is not a repair: a v0
 * migration whose nine acts refuse (SETTINGS_FULL here - any refusal
 * code) maps to BACKEND with loaded = 0, never the card's own code.
 * The completed record would live only in RAM, so the card was NOT
 * repaired. The adoption door's FULL mapping (T-N3) stays FULL - a
 * different refusal face. The parent propagated the raw refusal.    */
void test_set_o5_a_migration_the_card_refuses_to_keep_is_backend(void) {
    vdog_settings_t s;
    char v0[VDOG_SETTINGS_TEXT_MAX + 1u];
    char t1[VDOG_SETTINGS_TEXT_MAX + 1u];
    fake_sb_init(&g_bk);
    strcpy(v0, "{\"v\":1,\"rev\":3,\"profile\":{\"width\":640,"
               "\"height\":480,\"fps\":15,\"jpeg_quality\":80},"
               "\"network\":{\"mode\":\"ap\",\"ssid\":\"oldnet\"}}");
    seal_txt(v0, t1);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, t1));
    fake_sb_fail_store(1, VDOG_ERR_SETTINGS_FULL); /* act 1 store(stg) */
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND, boot(&s),
                                  "a repair that cannot land is BACKEND");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, s.loaded, "nothing is published");
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.repairs);
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.migrations);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)fake_sb_ops(2, 3),
                                   "ZERO erases once the lead refuses");
    /* the card still STANDS v0: an honest boot later migrates it once
     * through the nine acts for real.                                 */
    {
        vdog_settings_t s2;
        TEST_ASSERT_EQUAL_INT(0, boot(&s2));
        TEST_ASSERT_EQUAL_UINT64(1ull, s2.metrics.migrations);
        TEST_ASSERT_EQUAL_UINT64(3ull, s2.revision);
    }
}

/* ---- family P: the CAS gate and the nine-act protocol ------------------ */

void test_set_p1_stale_expected_revision_re_syncs_without_writes(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char rec[VDOG_SETTINGS_TEXT_MAX + 1u];
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    /* the card moves UNDER the instance (an external writer shape):
     * act now carries rev 9 while the instance still publishes 3.    */
    make_off_record(9ull, rec);
    seal_txt(rec, txt);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, txt));
    fake_sb_ops_reset();
    /* stale expected_revision (== the instance's own 3): -167 AND
     * res->revision = the CURRENT DURABLE revision re-read through
     * the backend with ZERO writes (T-P1/D-13).                      */
    p = mk_default(&s); /* expected_revision = 3 (the instance's own)  */
    /* R1-F2 discriminator: expected EQUALS the RAM copy (3), so a
     * RAM-only compare would pass the gate and WRITE over the card.
     * The durable record moved to 9 underneath: the card is the
     * authority, so this is -167 reporting 9 with ZERO acts.         */
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_CONFLICT,
                                  vdog_settings_update(&s, &p, &r),
                                  "stale CAS [T-P1]");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(9ull, r.revision,
                                     "the DURABLE rev travels, not 3");
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.cas_conflicts);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(), "ZERO writes");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(3ull, s.revision,
                                     "published view unmoved");
    /* [R2-F10/F2a] second door: when the backend REFUSES the CAS read
     * the update REFUSES with ZERO ops - RAM may not found a write
     * the card could not state. The old "falls back to RAM" contract
     * is gone: an unreadable card is never overwritten blind.         */
    fake_sb_fail_load(0, VDOG_ERR_SETTINGS_BACKEND);
    fake_sb_ops_reset();
    p = mk_default(&s); /* expected == RAM 3; the card still says 9    */
    p.has_preview = 1;
    p.preview_enabled = 1u;
    r.applied = -1;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND,
                                  vdog_settings_update(&s, &p, &r),
                                  "a refused CAS read refuses the update");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_UINT64(3ull, r.revision); /* RAM's own view only  */
    TEST_ASSERT_EQUAL_UINT64(3ull, s.revision); /* the view stays put   */
    TEST_ASSERT_EQUAL_INT(1, s.loaded); /* refusal is NOT damage        */
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(), "ZERO ops");
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.backend_failures); /* read */
    /* BUFFER_TOO_SMALL on the same read answers the SAME way [R2-F10] */
    fake_sb_fail_load(0, VDOG_ERR_BUFFER_TOO_SMALL);
    fake_sb_ops_reset();
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_BUFFER_TOO_SMALL,
                                  vdog_settings_update(&s, &p, &r),
                                  "a too-small read is not a free pass");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_UINT64(3ull, s.revision);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(), "ZERO ops");
}

/* [R2-F10] After a CONFLICT the retry names the DURABLE revision and
 * the record it carries - not the stale RAM copy - is the document
 * the patch is applied to: an unselected member that only the card
 * knows (identity_ref "card-ref") travels byte-for-byte into rev 10
 * and survives a reboot; RAM's stale null never overwrote it.        */
void test_set_p1b_the_retry_builds_on_the_durable_record(void) {
    vdog_settings_t s;
    vdog_settings_t s2;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char rec[VDOG_SETTINGS_TEXT_MAX + 1u];
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];

    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    /* the card moves UNDER the instance: rev 9 AND its own ref.      */
    sprintf(rec,
            "{\"sv\":1,\"rev\":9,\"profile\":" PRO_JSON
            ",\"network\":{\"mode\":\"off\",\"ssid\":null},"
            "\"preview_enabled\":0,\"identity_ref\":\"card-ref\"}");
    seal_txt(rec, txt);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, txt));
    /* stale attempt first: -167, RAM unmoved (null ref still).       */
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_CONFLICT,
                          vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_UINT64(9ull, r.revision);
    TEST_ASSERT_EQUAL_INT(0, s.has_identity_ref);
    fake_sb_ops_reset();
    /* the retry builds on the DURABLE revision [R2-F10].             */
    p = mk_default(&s);
    p.expected_revision = 9ull;
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_UINT64(10ull, r.revision);
    TEST_ASSERT_EQUAL_INT(1, r.applied);
    TEST_ASSERT_EQUAL_INT(1, s.has_identity_ref); /* the CARD's bytes   */
    TEST_ASSERT_EQUAL_STRING("card-ref", s.identity_ref);
    TEST_ASSERT_EQUAL_INT(0, boot(&s2));
    TEST_ASSERT_EQUAL_UINT64(10ull, s2.revision);
    TEST_ASSERT_EQUAL_INT(1, s2.has_identity_ref);
    TEST_ASSERT_EQUAL_STRING("card-ref", s2.identity_ref);
    TEST_ASSERT_EQUAL_INT(1, s2.preview_enabled);
}

/* [R2-F2a] An ABSENT act may found the base ONLY where RAM says
 * nothing was ever provisioned: with rev > 0 (or provisioned) the
 * contradiction is DAMAGE, judged BEFORE any act - zero ops and the
 * fail-closed loaded = 0, never a silent re-provisioning.            */
void test_set_p1c_a_vanished_act_beside_provisioned_ram_is_damage(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;

    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    g_bk.erase(g_bk.ctx, "vdog", VDOG_SETTINGS_KEY_ACT); /* the theft  */
    fake_sb_ops_reset();
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_DAMAGE,
                                  vdog_settings_update(&s, &p, &r),
                                  "absent act, rev 3 RAM [R2-F2a]");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_INT(0, s.loaded); /* fail CLOSED                 */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_DAMAGE, s.err_code);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(), "ZERO ops");
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.cas_conflicts);
}

/* [R2-F2b] The durable record's SCHEMA is enforced BEFORE any act:
 * ahead-of-us sv answers UNSUPPORTED, behind answers MIGRATION, a
 * schema-less v0 record answers DAMAGE (update NEVER migrates - that
 * is the load door's job). Every leg: loaded = 0, ZERO ops.          */
void test_set_p1d_the_durable_schema_refuses_before_any_act(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char rec[VDOG_SETTINGS_TEXT_MAX + 1u];
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];

    /* ahead of us: "sv":999 -> UNSUPPORTED                            */
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    sprintf(rec,
            "{\"sv\":999,\"rev\":3,\"profile\":" PRO_JSON
            ",\"network\":{\"mode\":\"off\",\"ssid\":null},"
            "\"preview_enabled\":0,\"identity_ref\":null}");
    seal_txt(rec, txt);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, txt));
    fake_sb_ops_reset();
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_UNSUPPORTED,
                                  vdog_settings_update(&s, &p, &r),
                                  "ahead of us [R2-F2b]");
    TEST_ASSERT_EQUAL_INT(0, s.loaded);
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_INT(1, write_acts_zero());
    /* behind us: "sv":0 -> MIGRATION (the update never repairs)       */
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    sprintf(rec,
            "{\"sv\":0,\"rev\":3,\"profile\":" PRO_JSON
            ",\"network\":{\"mode\":\"off\",\"ssid\":null},"
            "\"preview_enabled\":0,\"identity_ref\":null}");
    seal_txt(rec, txt);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, txt));
    fake_sb_ops_reset();
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_MIGRATION,
                                  vdog_settings_update(&s, &p, &r),
                                  "behind us [R2-F2b]");
    TEST_ASSERT_EQUAL_INT(0, s.loaded);
    TEST_ASSERT_EQUAL_INT(1, write_acts_zero());
    /* v0 (no sv at all): update does NOT migrate - DAMAGE             */
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    sprintf(rec,
            "{\"rev\":3,\"profile\":" PRO_JSON
            ",\"network\":{\"mode\":\"off\",\"ssid\":null},"
            "\"preview_enabled\":0,\"identity_ref\":null}");
    seal_txt(rec, txt);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, txt));
    fake_sb_ops_reset();
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_DAMAGE,
                                  vdog_settings_update(&s, &p, &r),
                                  "v0 mid-session is not ours to fix");
    TEST_ASSERT_EQUAL_INT(0, s.loaded);
    TEST_ASSERT_EQUAL_INT(1, write_acts_zero());
}

/* P2 sequence logger: wraps the double and records EVERY act in order. */
static const char *g_seq_op[24];
static const char *g_seq_key[24];
static int g_seq_n;

static int seq_load(void *ctx, const char *ns, const char *key, char *out,
                    uint8_t *found) {
    return g_bk.load(ctx, ns, key, out, found); /* reads are not acts  */
}
static int seq_store(void *ctx, const char *ns, const char *key,
                     const char *text) {
    if (g_seq_n < 24) {
        g_seq_op[g_seq_n] = "store";
        g_seq_key[g_seq_n] = key;
    }
    g_seq_n++;
    return g_bk.store(ctx, ns, key, text);
}
static int seq_erase(void *ctx, const char *ns, const char *key) {
    if (g_seq_n < 24) {
        g_seq_op[g_seq_n] = "erase";
        g_seq_key[g_seq_n] = key;
    }
    g_seq_n++;
    return g_bk.erase(ctx, ns, key);
}
static int seq_commit(void *ctx, const char *ns) {
    if (g_seq_n < 24) {
        g_seq_op[g_seq_n] = "commit";
        g_seq_key[g_seq_n] = "";
    }
    g_seq_n++;
    return g_bk.commit(ctx, ns);
}

void test_set_p2_the_nine_acts_run_in_the_one_legal_order(void) {
    vdog_settings_t s;
    vdog_settings_backend_t seq;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    static const char *OPS[9] = {"store", "commit", "store", "commit",
                                 "store", "commit", "erase", "erase",
                                 "commit"};
    static const char *KEYS[9] = {"stg", "", "ck", "", "act", "",
                                  "ck", "stg", ""};
    int k;
    fake_sb_init(&g_bk);
    seq = g_bk;
    seq.load = seq_load;
    seq.store = seq_store;
    seq.erase = seq_erase;
    seq.commit = seq_commit;
    g_seq_n = 0;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_init(&s, &seq));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_load(&s));
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, r.applied, "accepted apply");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.revision,
                                     "bumped by EXACTLY 1 [T-P2]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(9, g_seq_n, "EXACTLY nine acts");
    for (k = 0; k < 9; k++) {
        TEST_ASSERT_EQUAL_STRING_MESSAGE(OPS[k], g_seq_op[k],
                                         "nine-act order [V2-B2]");
        TEST_ASSERT_EQUAL_STRING(KEYS[k], g_seq_key[k]);
    }
    /* the counters agree with the order: three stores, two erases,
     * four commits - never a shorter one-commit group.               */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, (unsigned)fake_sb_ops(1, 3),
                                   "three stores");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)fake_sb_ops(2, 3),
                                   "two erases");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(4u, (unsigned)fake_sb_ops(3, 3),
                                   "four commits");
}

void test_set_p3_refused_updates_leave_the_bytes_byte_identical(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char a0[VDOG_SETTINGS_TEXT_MAX + 1u], b0[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c0[VDOG_SETTINGS_TEXT_MAX + 1u];
    char a1[VDOG_SETTINGS_TEXT_MAX + 1u], b1[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c1[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_state_snapshot(a0, (uint8_t *)&fa, b0, (uint8_t *)&fb, c0,
                           (uint8_t *)&fc);
    /* door 1: structural refusal                                     */
    p = mk_default(&s);
    p.has_profile = 1;
    p.profile.width = 9999u;
    p.profile.height = 480u;
    p.profile.fps = 15u;
    p.profile.jpeg_quality = 80u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_RANGE,
                          vdog_settings_update(&s, &p, &r));
    /* door 2: CAS refusal                                            */
    p = mk_default(&s);
    p.expected_revision = 41ull;
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_CONFLICT,
                          vdog_settings_update(&s, &p, &r));
    /* door 3: backend refusal mid-sequence (act 2 commit)            */
    fake_sb_commit_fail_at(1);
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_BACKEND,
                          vdog_settings_update(&s, &p, &r));
    fake_sb_state_snapshot(a1, (uint8_t *)&fa, b1, (uint8_t *)&fb, c1,
                           (uint8_t *)&fc);
    TEST_ASSERT_EQUAL_STRING_MESSAGE(a0, a1, "act bytes survive [T-P3]");
    TEST_ASSERT_EQUAL_STRING(b0, b1);
    TEST_ASSERT_EQUAL_STRING(c0, c1);
    TEST_ASSERT(fa != 0);
    TEST_ASSERT(!fb);
    TEST_ASSERT(!fc);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(3ull, s.revision, "RAM ruler unmoved");
}

void test_set_p4_update_before_a_successful_load_refuses(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, "{broken"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_DAMAGE, boot(&s));
    fake_sb_ops_reset();
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_NOT_LOADED,
                                  vdog_settings_update(&s, &p, &r),
                                  "no write over an unloaded record [T-P4]");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(), "zero acts");
}

void test_set_p5_unselected_members_keep_their_bytes(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char a[VDOG_SETTINGS_TEXT_MAX + 1u], b[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    /* build a rich record in three commits                            */
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    strcpy(p.network.ssid, "richnet");
    p.has_password = 1;
    strcpy(p.password, "richpass");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    p = mk_default(&s);
    p.has_identity_ref = 1;
    strcpy(p.identity_ref, "ref-42");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    /* one-bit change: preview ONLY - every other member travels
     * byte-for-byte through the codec (NOT re-rendered from defaults)*/
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_SETTINGS_CHANGED_PREVIEW,
                                   r.changed_bits,
                                   "ONE bit for ONE delta [T-P5]");
    fake_sb_state_snapshot(a, (uint8_t *)&fa, b, (uint8_t *)&fb, c,
                           (uint8_t *)&fc);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a, "richnet"), "ssid travelled");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a, "richpass"), "pw travelled");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a, "ref-42"), "ref travelled");
    TEST_ASSERT_NOT_NULL(strstr(a, "640x480p15"));
    /* an ssid change alone sets ONLY the SSID bit                    */
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    strcpy(p.network.ssid, "richnet2");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(VDOG_SETTINGS_CHANGED_SSID,
                                   r.changed_bits, "bit independence");
    /* a same-value re-submit moves NO bit but still commits rev+1    */
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, r.changed_bits, "no delta");
}

void test_set_p6_null_arguments_refuse_without_touching_the_backend(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_ops_reset();
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG,
                                  vdog_settings_update(&s, NULL, &r),
                                  "NULL patch [T-P6]");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_settings_update(&s, &p, NULL));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_settings_update(NULL, &p, &r));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(), "zero acts");
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.cas_refusals);
}

/* R1-F3 (P) revision exhaustion: a durable record AT the UINT53
 * ceiling has no legal successor, so update() refuses RANGE BEFORE
 * any act (cas_refusals++, ZERO write-ops) - never a CAS face that
 * would report a successor that cannot exist.                          */
void test_set_p7_revision_exhaustion_refuses_before_any_op(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    fake_sb_init(&g_bk);
    seed_act_off(VDOG_SEG_UINT53_MAX);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_UINT64(VDOG_SEG_UINT53_MAX, s.revision);
    fake_sb_ops_reset();
    p = mk_default(&s); /* expected == the durable base: CAS passes    */
    p.has_preview = 1;
    p.preview_enabled = 1u;
    r.applied = -1;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_RANGE,
                                  vdog_settings_update(&s, &p, &r),
                                  "no successor past the ceiling");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.cas_refusals);
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.cas_conflicts);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(),
                                  "the refusal paid ZERO ops [T-P7]");
    TEST_ASSERT_EQUAL_UINT64(VDOG_SEG_UINT53_MAX, s.revision);
    TEST_ASSERT_EQUAL_INT(0, s.preview_enabled); /* RAM unmoved        */
    /* reboot: the card is byte-untouched and still legible there.     */
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_UINT64(VDOG_SEG_UINT53_MAX, s.revision);
    TEST_ASSERT_EQUAL_INT(0, s.preview_enabled);
}

/* ---- family Q: the credential faces (V2-B5 flip) ------------------------ */

void test_set_q1_render_carries_the_credential_view_does_not(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    vdog_settings_view_t v;
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    strcpy(p.network.ssid, "secnet");
    p.has_password = 1;
    strcpy(p.password, "a\"b\\cdefgh"); /* >= 8 bytes with quote+slash   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    /* render() INCLUDES the password bytes, canonically escaped, and
     * bumps secret_reads (V2-B5: the row FLIPPED vs v1).             */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_render(&s, txt,
                                                        sizeof(txt)));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(txt, "a\\\"b\\\\c"),
                                 "canonical escapes in render [T-Q1]");
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.secret_reads);
    /* view() is STRUCTURALLY password-free: no member holds bytes and
     * the raw view memory does not contain them either; it is NOT a
     * secret read.                                                   */
    memset(&v, 0xA5, sizeof(v));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_view(&s, &v));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, v.has_password, "presence only");
    TEST_ASSERT_NULL_MESSAGE(memmem(&v, sizeof(v), "a\"b", 3u),
                             "no credential bytes inside the view");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.metrics.secret_reads,
                                     "view() is NOT a secret read");
}

void test_set_q2_password_face_exact_bytes_and_buffer_rules(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char out[VDOG_SETTINGS_PASSWORD_MAX + 1u];
    uint8_t present = 7u;
    size_t k;
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    strcpy(p.network.ssid, "net");
    p.has_password = 1;
    strcpy(p.password, "0123456789");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    out[0] = '\0';
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_password(&s, out,
                                                          sizeof(out),
                                                          &present));
    TEST_ASSERT_EQUAL_STRING_MESSAGE("0123456789", out, "exact bytes");
    TEST_ASSERT_EQUAL_INT(1, (int)present);
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.secret_reads);
    /* one byte too small: -2, out untouched, no secret read           */
    strcpy(out, "SENTINEL");
    present = 7u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_BUFFER_TOO_SMALL,
                                  vdog_settings_password(&s, out, 10u,
                                                         &present),
                                  "cap < len+1 is -2 [T-Q2]");
    TEST_ASSERT_EQUAL_STRING("SENTINEL", out);
    TEST_ASSERT_EQUAL_INT(0, (int)present);
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.secret_reads);
    /* exact cap fits                                                */
    strcpy(out, "SENTINEL");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_password(&s, out, 11u,
                                                          &present));
    TEST_ASSERT_EQUAL_STRING("0123456789", out);
    /* no credential held: INVALID_ARG + present = 0, unmoved         */
    for (k = 0; k < sizeof(out); k++) {
        out[k] = 'Z';
    }
    out[VDOG_SETTINGS_PASSWORD_MAX] = '\0';
    out[0] = '\0';
    present = 7u;
    fake_sb_init(&g_bk); /* the card itself EMPTY: nothing held      */
    TEST_ASSERT_EQUAL_INT(0, boot(&s)); /* EMPTY defaults: none       */
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG,
                                  vdog_settings_password(&s, out,
                                                         sizeof(out),
                                                         &present),
                                  "none held: INVALID_ARG, no -162 [Q2]");
    TEST_ASSERT_EQUAL_INT(0, (int)present);
    TEST_ASSERT_EQUAL_STRING("", out);
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.secret_reads);
}

void test_set_q3_failed_render_touches_nothing_and_counts_nothing(void) {
    vdog_settings_t s;
    char txt[64u], pre[64u];
    size_t k;
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    for (k = 0; k < sizeof(txt); k++) {
        txt[k] = 'S';
    }
    txt[sizeof(txt) - 1u] = '\0';
    strcpy(pre, txt);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_BUFFER_TOO_SMALL,
                                  vdog_settings_render(&s, txt, 20u),
                                  "undersized render is -2 [T-Q3]");
    TEST_ASSERT_EQUAL_STRING_MESSAGE(pre, txt,
                                     "caller buffer UNTOUCHED, no prefix");
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.secret_reads);
    /* and a refused load means render refuses too                    */
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, "{broken"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_DAMAGE, boot(&s));
    txt[0] = 'S';
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_NOT_LOADED,
                          vdog_settings_render(&s, txt, sizeof(txt)));
    TEST_ASSERT_EQUAL_CHAR('S', txt[0]);
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.secret_reads);
}

void test_set_q4_clear_password_removes_the_durable_member(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char a[VDOG_SETTINGS_TEXT_MAX + 1u], b[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    char out[VDOG_SETTINGS_PASSWORD_MAX + 1u];
    uint8_t present;
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    strcpy(p.network.ssid, "wifi");
    p.has_password = 1;
    strcpy(p.password, "gone-soon");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    /* decommission to off AND clear (B5-2 legal pair)                 */
    p = mk_default(&s);
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_OFF;
    p.clear_password = 1;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    fake_sb_state_snapshot(a, (uint8_t *)&fa, b, (uint8_t *)&fb, c,
                           (uint8_t *)&fc);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a, "wifi"), "ssid preserved");
    TEST_ASSERT_NULL_MESSAGE(strstr(a, "\"password\""),
                             "member GONE from durable bytes [T-Q4]");
    TEST_ASSERT_NULL(strstr(a, "gone-soon"));
    present = 7u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_INVALID_ARG,
                                  vdog_settings_password(&s, out,
                                                         sizeof(out),
                                                         &present),
                                  "V2-H5: no NOT_FOUND-style code");
    TEST_ASSERT_EQUAL_INT(0, (int)present);
    /* the reboot agrees: the member never comes back                  */
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_settings_password(&s, out, sizeof(out),
                                                 &present));
}

/* ---- family R: queries, rollback accounting, literal codes -------------- */

void test_set_r1_view_requires_load_and_projects_every_member(void) {
    vdog_settings_t s;
    vdog_settings_view_t v;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    size_t k;
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, "{broken"));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_DAMAGE, boot(&s));
    /* refused instance: -162 and NOT ONE byte of the caller's struct
     * is written (H2: no partial views).                              */
    memset(&v, 0xEE, sizeof(v));
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_NOT_LOADED,
                                  vdog_settings_view(&s, &v),
                                  "query while !loaded [T-R1]");
    {
        const uint8_t *bytes = (const uint8_t *)(const void *)&v;
        for (k = 0; k < sizeof(v); k++) {
            TEST_ASSERT_EQUAL_INT_MESSAGE(0xEE, (int)bytes[k],
                                          "view() wrote NOTHING");
        }
    }
    /* success side: the full H2 census against the durable doc       */
    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    p = mk_default(&s);
    p.has_profile_id = 1;
    strcpy(p.profile_id, "800x600p10");
    p.has_profile = 1;
    p.profile.width = 800u;
    p.profile.height = 600u;
    p.profile.fps = 10u;
    p.profile.jpeg_quality = 77u;
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    strcpy(p.network.ssid, "census");
    p.has_password = 1;
    strcpy(p.password, "censuspw");
    p.has_preview = 1;
    p.preview_enabled = 1u;
    p.has_identity_ref = 1;
    strcpy(p.identity_ref, "unity-ref");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_view(&s, &v));
    TEST_ASSERT_EQUAL_UINT(1u, v.sv);
    TEST_ASSERT_EQUAL_UINT64(1ull, v.revision);
    TEST_ASSERT_EQUAL_INT(1, v.provisioned);
    TEST_ASSERT_EQUAL_INT(1, v.loaded);
    TEST_ASSERT_EQUAL_STRING("800x600p10", v.profile_id);
    TEST_ASSERT_EQUAL_UINT(800u, v.profile.width);
    TEST_ASSERT_EQUAL_UINT(600u, v.profile.height);
    TEST_ASSERT_EQUAL_UINT(10u, v.profile.fps);
    TEST_ASSERT_EQUAL_UINT(77u, v.profile.jpeg_quality);
    TEST_ASSERT_EQUAL_INT(VDOG_SETTINGS_MODE_STA, v.mode);
    TEST_ASSERT_EQUAL_STRING("census", v.ssid);
    TEST_ASSERT_EQUAL_INT(1, v.has_password);
    TEST_ASSERT_EQUAL_INT(1, v.preview_enabled);
    TEST_ASSERT_EQUAL_STRING("unity-ref", v.identity_ref);
    TEST_ASSERT_EQUAL_INT(1, v.has_identity_ref);
    /* and the view carries NO password bytes anywhere (H2 list)      */
    TEST_ASSERT_NULL_MESSAGE(memmem(&v, sizeof(v), "censuspw", 8u),
                             "view is structurally password-free");
}

void test_set_r2_one_refused_act_fails_the_whole_apply_with_rollback(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char a0[VDOG_SETTINGS_TEXT_MAX + 1u], b0[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c0[VDOG_SETTINGS_TEXT_MAX + 1u];
    char a1[VDOG_SETTINGS_TEXT_MAX + 1u], b1[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c1[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_state_snapshot(a0, (uint8_t *)&fa, b0, (uint8_t *)&fb, c0,
                           (uint8_t *)&fc);
    fake_sb_ops_reset();
    /* act 3 store(ck) refused FULL: acts 1-2 accepted, the WHOLE
     * apply fails, and per-op durability means the rollback MUST
     * have RUN (V2-B2: the "never committed" excuse is dead).        */
    fake_sb_fail_store(2, VDOG_ERR_SETTINGS_FULL);
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_FULL,
                                  vdog_settings_update(&s, &p, &r),
                                  "FULL travels as -166 [T-R2]");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)fake_sb_ops(1, 3),
                                   "stg + ck attempts");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)fake_sb_ops(1, 0),
                                   "act never touched");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)fake_sb_ops(2, 3),
                                   "rollback erase(ck); erase(stg)");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)fake_sb_ops(3, 3),
                                   "act 2 commit + rollback commit");
    fake_sb_state_snapshot(a1, (uint8_t *)&fa, b1, (uint8_t *)&fb, c1,
                           (uint8_t *)&fc);
    TEST_ASSERT_EQUAL_STRING(a0, a1);
    TEST_ASSERT_EQUAL_STRING(b0, b1);
    TEST_ASSERT_EQUAL_STRING(c0, c1);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(3ull, s.revision, "loaded view unmoved");
}

void test_set_r6_every_settings_code_is_its_literal(void) {
    TEST_ASSERT_EQUAL_INT(-161, VDOG_ERR_SETTINGS_DAMAGE);
    TEST_ASSERT_EQUAL_INT(-162, VDOG_ERR_SETTINGS_NOT_LOADED);
    TEST_ASSERT_EQUAL_INT(-163, VDOG_ERR_SETTINGS_BACKEND);
    TEST_ASSERT_EQUAL_INT(-164, VDOG_ERR_SETTINGS_UNSUPPORTED);
    TEST_ASSERT_EQUAL_INT(-165, VDOG_ERR_SETTINGS_MIGRATION);
    TEST_ASSERT_EQUAL_INT(-166, VDOG_ERR_SETTINGS_FULL);
    TEST_ASSERT_EQUAL_INT(-167, VDOG_ERR_SETTINGS_CONFLICT);
    TEST_ASSERT_EQUAL_INT(-168, VDOG_ERR_SETTINGS_RANGE);
    /* the clock pair the reservation in vdog_pruner.h keeps clear    */
    TEST_ASSERT_EQUAL_INT(-158, VDOG_ERR_CLOCK_FMT);
    TEST_ASSERT_EQUAL_INT(-159, VDOG_ERR_CLOCK_JUMP);
    /* and the ledger is exactly ten uint64 = 80 B (Q10)              */
    {
        vdog_settings_t s;
        TEST_ASSERT_EQUAL_UINT_MESSAGE(80u, (unsigned)sizeof(s.metrics),
                                       "ten uint64 counters [T-R6]");
        /* R1-F11: the WHOLE instance carries its own budget pin - one
         * 1025-byte scratch, the record fields and the ten counters
         * must fit under 2 KiB (Q10 envelope, review Round 1).       */
        TEST_ASSERT_LESS_OR_EQUAL_UINT_MESSAGE(
            2048u, (unsigned)sizeof(vdog_settings_t),
            "the settings instance fits its 2 KiB budget [T-R6]");
    }
}

void test_set_r7_undersized_buffers_answer_minus_two_untouched(void) {
    vdog_settings_t s;
    char txt[32u], pre[32u];
    size_t k;
    fake_sb_init(&g_bk);
    seed_act_off(5ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_ops_reset();
    for (k = 0; k < sizeof(txt); k++) {
        txt[k] = 'U';
    }
    txt[sizeof(txt) - 1u] = '\0';
    strcpy(pre, txt);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_BUFFER_TOO_SMALL,
                                  vdog_settings_render(&s, txt, 8u),
                                  "-2 on every text face [T-R7]");
    TEST_ASSERT_EQUAL_STRING_MESSAGE(pre, txt, "out UNTOUCHED, no prefix");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(),
                                  "ZERO backend acts (M1 sibling)");
    TEST_ASSERT_EQUAL_UINT64(0ull, s.metrics.secret_reads);
}

/* ---- family S: per-act refusal and crash equivalence (V2-B2) ------------ */

void test_set_s1_first_store_refused_owes_no_rollback(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char a[VDOG_SETTINGS_TEXT_MAX + 1u], b[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_ops_reset();
    fake_sb_fail_store(1, VDOG_ERR_SETTINGS_FULL);
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_FULL,
                                  vdog_settings_update(&s, &p, &r),
                                  "the original code travels [T-S1]");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(1, 3),
                                   "the refused attempt only");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)fake_sb_ops(2, 3),
                                   "NO rollback owed: nothing landed");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)fake_sb_ops(3, 3),
                                   "not even a commit");
    fake_sb_state_snapshot(a, (uint8_t *)&fa, b, (uint8_t *)&fb, c,
                           (uint8_t *)&fc);
    TEST_ASSERT(fa && !fb && !fc);
    TEST_ASSERT_EQUAL_UINT64(3ull, s.revision);
    /* the transport twin answers -163 with the same zero-rollback     */
    fake_sb_ops_reset();
    fake_sb_fail_store(1, VDOG_ERR_SETTINGS_BACKEND);
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SETTINGS_BACKEND,
                          vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)fake_sb_ops(2, 3),
                                   "same shape for -163");
}

void test_set_s2_commit_after_act_1_refuses_and_rolls_back(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char a0[VDOG_SETTINGS_TEXT_MAX + 1u], b0[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c0[VDOG_SETTINGS_TEXT_MAX + 1u];
    char a1[VDOG_SETTINGS_TEXT_MAX + 1u], b1[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c1[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_state_snapshot(a0, (uint8_t *)&fa, b0, (uint8_t *)&fb, c0,
                           (uint8_t *)&fc);
    fake_sb_ops_reset();
    fake_sb_commit_fail_at(1); /* act 2 refuses                       */
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND,
                                  vdog_settings_update(&s, &p, &r),
                                  "-163 reported [T-S2]");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(1, 3),
                                   "only stg was ever stored");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)fake_sb_ops(1, 0),
                                   "act never touched");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)fake_sb_ops(2, 3),
                                   "rollback erase(ck); erase(stg)");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)fake_sb_ops(3, 3),
                                   "refused act 2 + rollback commit");
    fake_sb_state_snapshot(a1, (uint8_t *)&fa, b1, (uint8_t *)&fb, c1,
                           (uint8_t *)&fc);
    TEST_ASSERT_EQUAL_STRING(a0, a1);
    TEST_ASSERT_EQUAL_STRING(b0, b1);
    TEST_ASSERT_EQUAL_STRING(c0, c1);
    TEST_ASSERT_EQUAL_UINT64(3ull, s.revision);
}

void test_set_s3_commit_after_act_3_refuses_with_the_same_shape(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    fake_sb_init(&g_bk);
    seed_act_off(3ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_ops_reset();
    fake_sb_commit_fail_at(2); /* act 4 refuses                       */
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND,
                                  vdog_settings_update(&s, &p, &r),
                                  "-163 [T-S3]");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)fake_sb_ops(1, 3),
                                   "stg + ck accepted");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, (unsigned)fake_sb_ops(1, 0),
                                   "act never touched");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)fake_sb_ops(2, 3),
                                   "the candidate pair left no trace");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, (unsigned)fake_sb_ops(3, 3),
                                   "two ok + refused + rollback commit");
    {
        char rec[VDOG_SETTINGS_TEXT_MAX + 1u];
        char want[VDOG_SETTINGS_TEXT_MAX + 1u];
        make_off_record(3ull, rec);
        seal_txt(rec, want);
        card_adopted_is(want); /* act 3 stands; the pair is GONE [T-S3] */
    }
}

void test_set_s4_tail_erase_ck_refusal_reports_and_converges(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    fake_sb_init(&g_bk);
    seed_act_off(0ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_fail_erase(2, VDOG_ERR_SETTINGS_BACKEND); /* act 7         */
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND,
                                  vdog_settings_update(&s, &p, &r),
                                  "the tail refusal is REPORTED [T-S4]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, r.applied, "applied = 0");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.revision,
                                     "act 5 made it durable already");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, (unsigned)fake_sb_ops(1, 3),
                                   "all three stores accepted");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(2, 3),
                                   "erase(ck) refused");
    /* the residue is UNLICENSED-orphan: the NEXT load() converges it */
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.metrics.residue_cleaned,
                                     "tree 2.4 converged it [T-S4]");
    TEST_ASSERT_EQUAL_UINT64(1ull, s.revision);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)fake_sb_ops(2, 3),
                                   "erase pair on the reboot");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, (unsigned)fake_sb_ops(3, 3),
                                   "ONE trailing commit");
}

void test_set_s5_tail_erase_stg_refusal_leaves_lone_ck(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    char a[VDOG_SETTINGS_TEXT_MAX + 1u], b[VDOG_SETTINGS_TEXT_MAX + 1u];
    char c[VDOG_SETTINGS_TEXT_MAX + 1u];
    uint8_t fa, fb, fc;
    fake_sb_init(&g_bk);
    seed_act_off(0ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_fail_erase(1, VDOG_ERR_SETTINGS_BACKEND); /* act 8         */
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND,
                                  vdog_settings_update(&s, &p, &r),
                                  "-163 [T-S5]");
    TEST_ASSERT_EQUAL_INT(0, r.applied);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.revision,
                                     "loaded record IS the new act");
    fake_sb_state_snapshot(a, (uint8_t *)&fa, b, (uint8_t *)&fb, c,
                           (uint8_t *)&fc);
    TEST_ASSERT(fa && fb && !fc); /* ck erased, stg stands alone       */
    /* lone-stg is unlicensed residue: next boot cleans it AND serves
     * the NEW revision (per-op durability said so at act 5).         */
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.revision,
                                     "the NEW revision serves [T-S5]");
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.residue_cleaned);
}

void test_set_s6_trailing_commit_refusal_is_already_final(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    fake_sb_init(&g_bk);
    seed_act_off(0ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_commit_fail_at(4); /* act 9 refuses                       */
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SETTINGS_BACKEND,
                                  vdog_settings_update(&s, &p, &r),
                                  "-163 reported [T-S6]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, r.applied, "applied = 0");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(3u, (unsigned)fake_sb_ops(1, 3),
                                   "stores all accepted");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(2u, (unsigned)fake_sb_ops(2, 3),
                                   "erases all accepted");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(4u, (unsigned)fake_sb_ops(3, 3),
                                   "the fourth commit refused");
    /* durable truth is ALREADY final: the next plain load() pays
     * ZERO cleanup acts.                                             */
    fake_sb_ops_reset();
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_UINT64(1ull, s.revision);
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, s.metrics.residue_cleaned,
                                     "nothing left to clean [T-S6]");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, write_acts_zero(), "ZERO acts");
}

void test_set_s7_crash_after_act_5_adopts_the_new_act_not_residue(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    fake_sb_init(&g_bk);
    seed_act_off(0ull);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    fake_sb_crash_after(3); /* freeze AFTER store(act) accepted        */
    p = mk_default(&s);
    p.has_preview = 1;
    p.preview_enabled = 1u;
    r.applied = -1;
    (void)vdog_settings_update(&s, &p, &r);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, r.applied,
                                  "the frozen tail is reported");
    fake_sb_crash_after(-1); /* reboot equivalence                     */
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.revision,
                                     "the NEW act is the truth [T-S7]");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, s.metrics.adopt_after_crash,
                                     "an update, NOT an adoption");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.metrics.residue_cleaned,
                                     "tree 2.4 cleaned the licensed pair");
}

void test_set_s8_crash_mid_adoption_stays_adopted_once(void) {
    vdog_settings_t s;
    char rec[VDOG_SETTINGS_TEXT_MAX + 1u], txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    char ck[VDOG_CRC32_HEX_CHARS + 1u];
    fake_sb_init(&g_bk);
    make_off_record(3ull, rec);
    seal_txt(rec, txt);
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)txt, strlen(txt)),
                      ck);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(0, "{broken"));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(1, txt));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, fake_sb_poison(2, ck));
    fake_sb_crash_after(1); /* freeze AFTER store(act); commit()       */
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, boot(&s),
                                  "adoption survives its own crash [T-S8]");
    TEST_ASSERT_EQUAL_UINT64(1ull, s.metrics.adopt_after_crash);
    TEST_ASSERT_EQUAL_UINT64(3ull, s.revision);
    fake_sb_crash_after(-1);
    /* second boot: adopted act valid + residue -> 2.4 converges; the
     * ADOPTION counter moves EXACTLY ONCE across the two boots.      */
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(0ull, s.metrics.adopt_after_crash,
                                     "no re-adoption, ever");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, s.metrics.residue_cleaned,
                                     "the orphan pair converged");
    TEST_ASSERT_EQUAL_UINT64_MESSAGE(3ull, s.revision,
                                     "value stable throughout");
    card_adopted_is(txt);
}

/* ---- families V/W: rollover & coherence (plan §6, WP-3) ---------------
 * The §6.2 seven-step sequence is followed HERE BY THE SUITE (Q13): a
 * settings profile change or a clock correction closes the ACTIVE
 * segment, the caller reads PREV from the instance, the finalized
 * queue is DRAINED before vdog_segment_init ever runs again, and the
 * new config continues the seq space and installs the §4.1 map hook.
 * vdog_segment.{c,h} is ZERO DIFF: everything below composes shipped
 * faces only.                                                [T-V1..T-W3]
 */

static vdog_clock_t s_io_clock; /* the V/W poses' one clock instance   */

#define SET_BOOT_A "11111111111111111111111111111111"
#define SET_BOOT_B "22222222222222222222222222222222"

/* The suite's own monotonic sample: boot sits at 8 s by default, so a
 * segment started at frame t_us 5 000 000 projects PRE-anchor (signed
 * path). [R2-F10] T-U1 advances this variable between the 100 claims
 * so no accept is taken at a frozen boot stamp; every other pose that
 * shares the thunk sees the untouched 8 s default.                    */
static uint64_t s_vw_boot_us = 8000000ull;

static int vw_now(void *ctx, uint64_t *out_us) {
    (void)ctx;
    *out_us = s_vw_boot_us;
    return VDOG_OK;
}

/* The ONE profile-vs-artifact verdict (§6.3, Q13): it lives HERE, in
 * the suite, because "the continued stream still honours the profile
 * it claims" is a caller-side truth, not a new recorder module. It
 * compares EXACTLY the four numerics the writer records
 * (vdog_segment.h:280-281) — nothing else may ever enter.    [T-W3]  */
static int media_profile_matches_final(const vdog_segment_final_t *f,
                                       const vdog_settings_profile_t *p) {
    return (f->width == p->width && f->height == p->height &&
            f->nominal_fps == p->fps && f->jpeg_quality == p->jpeg_quality)
               ? 1
               : 0;
}

/* Builds the NEXT writer config from the LOADED settings record per
 * §6.2 steps 4-5: the four numerics come from the profile, seq space
 * continues at `seq_start`, and the LIVE mapping is the §4.1 hook. */
static void vw_cfg_from_settings(vdog_segment_config_t *c,
                                 const vdog_settings_t *s,
                                 const vdog_clock_t *clk, uint32_t seq_start)
{
    seg_default_cfg(c);
    c->boot_id[0] = '\0';
    c->width = (uint16_t)s->profile.width;
    c->height = (uint16_t)s->profile.height;
    c->nominal_fps = (uint16_t)s->profile.fps;
    c->jpeg_quality = s->profile.jpeg_quality;
    c->clip_seq_start = seq_start;
    c->map_clock = vdog_clock_map_hook;
    c->map_clock_ctx = (void *)clk;
}

/* §6.2 step 3, verbatim: harvest until the queue answers STATE. The
 * return value is the DRAIN WITNESS — moving vdog_segment_init above
 * this loop zeroes it (the tier-M arm T-V3).                        */
static unsigned vw_drain(vdog_segment_t *w, vdog_segment_final_t *keep) {
    vdog_segment_final_t f;
    unsigned n = 0u;

    while (vdog_segment_finalized(w, &f) == VDOG_OK) {
        if (keep != NULL) {
            *keep = f;
        }
        vdog_segment_finalized_consume(w);
        n++;
    }
    return n;
}

/* One clean segment: begin, one frame, close with the caller's reason. */
static void vw_one_segment(vdog_segment_t *w, vdog_seg_close_reason_t why) {
    uint8_t *frame = seg_frame_buf();
    uint8_t cut = 9u;

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(w));
    seg_mkframe(frame, 400u, 7u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(w, frame, 400u,
                                                       5000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(0u, cut);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_close(w, why));
}

/* T-V1 (D) the §6.2 sequence end-to-end: a profile change closes the
 * segment, the drain lands, the re-init continues the seq space and
 * the NEW clip carries the incremented %08X suffix.                 */
void test_set_v1_a_profile_change_rolls_the_segment_forward(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    vdog_clock_t clk;
    vdog_segment_t w;
    vdog_segment_config_t cfg;
    vdog_segment_final_t f;
    uint32_t prev;
    unsigned harvested;
    int ap = -1, ch = -1, jm = -1;

    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s)); /* EMPTY defaults 640x480@15 q80 */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&clk, 50u, 60000ull));
    pub_up_root(NULL);
    vw_cfg_from_settings(&cfg, &s, &clk, 0u);
    strcpy(cfg.boot_id, SET_BOOT_A);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    vw_one_segment(&w, VDOG_SEG_CLOSE_SETTINGS); /* §6.2 step 1         */
    prev = w.next_seq;                           /* §6.2 step 2         */
    TEST_ASSERT_EQUAL_UINT32(0u, prev);
    harvested = vw_drain(&w, &f);                /* §6.2 step 3         */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, harvested, "the handoff landed");
    TEST_ASSERT_EQUAL_UINT(640u, f.width);
    TEST_ASSERT_EQUAL_UINT(480u, f.height);
    TEST_ASSERT_EQUAL_UINT(15u, f.nominal_fps);
    TEST_ASSERT_EQUAL_UINT(80u, f.jpeg_quality);

    /* the settings delta: profile 320x240@10 q60 through the nine acts */
    p = mk_default(&s);
    p.has_profile = 1;
    p.has_profile_id = 1;
    p.profile.width = 320u;
    p.profile.height = 240u;
    p.profile.fps = 10u;
    p.profile.jpeg_quality = 60u;
    strcpy(p.profile_id, "320x240p10");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_UINT64(1ull, r.revision);

    /* a clock correction is pending too: Q8 — CLOCK_CHANGE wins        */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(&clk, "2026-12-22T10:"
                                      "30:00.000Z", 1000ull,
                                      VDOG_SEG_CLOCK_SNTP, vw_now, NULL,
                                      &ap, &ch, &jm));
    vw_cfg_from_settings(&cfg, &s, &clk, prev + 1u); /* §6.2 step 4     */
    strcpy(cfg.boot_id, SET_BOOT_A);
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_OK, vdog_segment_init(&w, seg_sd(),
                                                             &cfg),
                                  "step 6 follows the drained step 3");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, cfg.map_clock == vdog_clock_map_hook,
                                   "step 5: the LIVE mapping is the hook");
    vw_one_segment(&w, VDOG_SEG_CLOSE_CLOCK_CHANGE);
    memset(&f, 0xEE, sizeof(f));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&w, &f));
    TEST_ASSERT_EQUAL_UINT(VDOG_SEG_ID_CHARS, strlen(f.clip_id));
    TEST_ASSERT_EQUAL_STRING_MESSAGE("00000001", f.clip_id + 33u,
                                     "the seq increments across re-init");
    TEST_ASSERT_EQUAL_UINT(320u, f.width); /* the NEW profile applies    */
    TEST_ASSERT_EQUAL_UINT(240u, f.height);
    TEST_ASSERT_EQUAL_UINT(10u, f.nominal_fps);
    TEST_ASSERT_EQUAL_UINT(60u, f.jpeg_quality);
    /* the clock travelled through the hook verbatim: post-anchor the
     * record is the projection, never a stale pair                     */
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOCK_SNTP, (int)f.clock.source);
    TEST_ASSERT_EQUAL_UINT(1u, f.clock.has_utc);
    TEST_ASSERT_TRUE_MESSAGE(f.clock.uncertainty_ms >= 1000ull,
                             "the band only ever grew from the accept");
    /* step 7: the NEW instance's books carry NO residue of the
     * predecessor — it counts exactly its own one begin. The handoff
     * itself is pinned by the harvest above (the drain-before-init
     * witness; the tier-M arm inverts the order and reddens it).     */
    {
        vdog_segment_metrics_t m;

        memset(&m, 0xEE, sizeof(m));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&w, &m));
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(1ull, m.begins,
                                         "no predecessor residue in the books");
    }
}

/* T-V2 (D) the drain loop EMPTIES the queue: peek is stable until
 * consumed, the harvest count equals the segments finalized, and the
 * loop ends on VDOG_ERR_SEG_STATE exactly as the header demands.    */
void test_set_v2_the_drain_empties_the_queue_and_peeks_stably(void) {
    vdog_settings_t s;
    vdog_clock_t clk;
    vdog_segment_t w;
    vdog_segment_config_t cfg;
    vdog_segment_final_t a;
    vdog_segment_final_t b;
    uint32_t prev;
    unsigned harvested;

    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&clk, 50u, 60000ull));
    pub_up_root(NULL);
    vw_cfg_from_settings(&cfg, &s, &clk, 0u);
    strcpy(cfg.boot_id, SET_BOOT_A);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    vw_one_segment(&w, VDOG_SEG_CLOSE_SETTINGS);
    memset(&a, 0xEE, sizeof(a));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&w, &a));
    memset(&b, 0xDD, sizeof(b));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&w, &b));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(&a, &b, sizeof(a)),
                                  "peek answers the SAME record twice");
    prev = w.next_seq;
    harvested = vw_drain(&w, NULL);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, harvested,
                                   "one segment finalized, one harvested");
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SEG_STATE,
                                  vdog_segment_finalized(&w, &b),
                                  "the drain ENDED empty [T-V2]");
    vdog_segment_finalized_consume(&w); /* idempotent on an empty queue */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE, vdog_segment_finalized(&w, &b));
    /* the second segment: same law, and the queue never carries over.  */
    vw_cfg_from_settings(&cfg, &s, &clk, prev + 1u);
    strcpy(cfg.boot_id, SET_BOOT_A);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    vw_one_segment(&w, VDOG_SEG_CLOSE_CLOCK_CHANGE);
    harvested = vw_drain(&w, &b);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, harvested, "the second handoff");
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE, vdog_segment_finalized(&w, &b));
    {
        vdog_segment_metrics_t m;

        memset(&m, 0xEE, sizeof(m));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(&w, &m));
        TEST_ASSERT_EQUAL_UINT64(0ull, m.final_evictions);
    }
}

/* T-V4 (D) PREV == 0xFFFFFFFF: the caller rotates boot_id and restarts
 * seq 0 — the shipped SEG_SEQ_EXHAUSTED contract answers the exhausted
 * attempt, and NO id is ever reused.                                  */
void test_set_v4_a_spent_seq_space_rotates_the_boot_id(void) {
    vdog_settings_t s;
    vdog_clock_t clk;
    vdog_segment_t w;
    vdog_segment_config_t cfg;
    vdog_segment_final_t f;

    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&clk, 50u, 60000ull));
    pub_up_root(NULL);
    vw_cfg_from_settings(&cfg, &s, &clk, 0u);
    strcpy(cfg.boot_id, SET_BOOT_A);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    /* the burned set has reached the last legal seq: that is exactly
     * what the caller reads as PREV == 0xFFFFFFFF (§6.2 step 2).      */
    w.next_seq = 0xFFFFFFFFu;
    w.have_seq = 1u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(VDOG_ERR_SEG_SEQ_EXHAUSTED,
                                  vdog_segment_begin(&w),
                                  "the exhausted attempt is refused");
    /* the caller path: rotate boot_id, restart clip_seq_start = 0.    */
    vw_cfg_from_settings(&cfg, &s, &clk, 0u);
    strcpy(cfg.boot_id, SET_BOOT_B);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    vw_one_segment(&w, VDOG_SEG_CLOSE_SETTINGS);
    memset(&f, 0xEE, sizeof(f));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&w, &f));
    TEST_ASSERT_EQUAL_STRING_MESSAGE(SET_BOOT_B, f.boot_id,
                                     "the rotated identity is carried");
    TEST_ASSERT_EQUAL_UINT(VDOG_SEG_ID_CHARS, strlen(f.clip_id));
    TEST_ASSERT_EQUAL_STRING_MESSAGE("00000000", f.clip_id + 33u,
                                     "seq restarts under the fresh ID");
    TEST_ASSERT_TRUE_MESSAGE(memcmp(f.boot_id, SET_BOOT_A, 32u) != 0,
                             "no id is reused under the old boot");
}

/* T-U1 (C) card-level byte identity: one finalized clip's published
 * manifest survives 100 clock-correction rollovers UNTOUCHED — the
 * "100 corrections change no finalized byte" pose of §4, measured
 * through the driver, never through a remembered length.             */
void test_set_u1_a_hundred_corrections_change_no_manifest_byte(void) {
    vdog_settings_t s;
    vdog_clock_t clk;
    vdog_segment_t w;
    vdog_segment_config_t cfg;
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_publish_job_t job;
    vdog_publish_result_t res;
    uint8_t snap[2048];
    uint8_t again[2048];
    char path[VDOG_SD_PATH_MAX + 32u];
    uint32_t prev = 0u;
    int first;
    int n;

    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&clk, 50u, 60000ull));
    pub_up_root(&cat);
    vw_cfg_from_settings(&cfg, &s, &clk, 0u);
    strcpy(cfg.boot_id, SET_BOOT_A);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    vw_one_segment(&w, VDOG_SEG_CLOSE_SETTINGS);
    prev = w.next_seq;
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, vw_drain(&w, &f), "A finalized");
    pub_seed_handoff(&f, 1);
    memset(&job, 0, sizeof(job));
    job.final = &f;
    job.firmware_version = "1.9.0";
    job.hardware_revision = "sense-rev-b";
    job.dropped_frames_total = f.dropped_frames;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_publish_clip(seg_sd(), &cat, &job,
                                                     &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    pub_path(path, sizeof(path), f.clip_dir, "manifest.json");
    n = ffs_read_back(path, snap, sizeof(snap));
    TEST_ASSERT_TRUE_MESSAGE(n > 0, "the manifest exists on the card");
    first = n;
    /* 100 clock-correction rollovers on the SAME card: close, drain,
     * continue the seq space, init — the §6.2 sequence on repeat.     */
    {
        int ap = -1, ch = -1, jm = -1;
        uint64_t acc0 = clk.accepted_count;
        unsigned i;

        /* R1-F12: TWO claims 200 s apart alternate, so NO accept can
         * degenerate into the NO-OP face (same text + same projection):
         * the distance 200,000 ms always exceeds the admitted band,
         * which saturates at the configured max_unc 60,000 ms, so all
         * 100 apply OUT-of-band - the true §6 close trigger. */
        for (i = 0u; i < 100u; ++i) {
            char utc[VDOG_SEG_CLOCK_UTC_CHARS + 1u];
            /* [R2-F10] The injected boot ADVANCES 1 ms per claim: the
             * 100 accepts ride 100 DISTINCT monotonic stamps — never
             * the frozen-8 s pose artifact the row rejected.          */
            s_vw_boot_us = 8000000ull + (uint64_t)i * 1000ull;
            TEST_ASSERT_EQUAL_INT(
                VDOG_OK, vdog_clock_render_utc(
                             800000000000ull + ((i % 2u) == 0u ? 200000ull
                                                                : 400000ull),
                             utc));
            TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(
                                       &clk, utc, 1000ull,
                                       VDOG_SEG_CLOCK_SNTP, vw_now, NULL,
                                       &ap, &ch, &jm));
            TEST_ASSERT_EQUAL_INT_MESSAGE(1, ap,
                                          "every rollover corrects");
            TEST_ASSERT_EQUAL_INT_MESSAGE(1, ch,
                                          "each correction is out-of-band");
            vw_cfg_from_settings(&cfg, &s, &clk, prev + 1u);
            strcpy(cfg.boot_id, SET_BOOT_A);
            TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(),
                                                             &cfg));
            vw_one_segment(&w, VDOG_SEG_CLOSE_CLOCK_CHANGE);
            prev = w.next_seq;
            TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, vw_drain(&w, NULL),
                                           "every rollover lands");
        }
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(acc0 + 100ull, clk.accepted_count,
                                         "100 REAL corrections [T-U1]");
        /* [R2-F10] the last accept rode the ADVANCED stamp, proving the
         * loop never sat on one frozen boot time.                     */
        TEST_ASSERT_EQUAL_UINT64_MESSAGE(8000000ull + 99ull * 1000ull,
                                         clk.anchor_boot_us,
                                         "the anchor rode the boot");
        s_vw_boot_us = 8000000ull; /* hand the shared thunk back clean  */
    }
    /* the bytes the finalizer would write AGAIN are byte-exact against
     * what stands (it fails CLOSED otherwise), and a fresh driver read
     * says the file itself never moved across the 100 corrections.    */
    memset(&job, 0, sizeof(job));
    job.final = &f;
    job.firmware_version = "1.9.0";
    job.hardware_revision = "sense-rev-b";
    job.dropped_frames_total = f.dropped_frames;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_publish_clip(seg_sd(), &cat, &job,
                                                     &res));
    TEST_ASSERT_EQUAL_UINT8(1u, res.completed);
    memset(again, 0x5A, sizeof(again));
    n = ffs_read_back(path, again, sizeof(again));
    TEST_ASSERT_EQUAL_INT_MESSAGE(first, n, "the manifest kept its size");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, memcmp(snap, again, (size_t)first),
                                  "100 corrections changed no byte [T-U1]");
    /* The row asks for the verdict DIGESTED (the T-U1 parenthetical):
     * vdog_hash's own SHA-256, the manifest/checksums form, says the
     * same thing the byte compare above already proved.               */
    {
        uint8_t d1[32], d2[32];
        char h1[VDOG_SHA256_HEX_CHARS + 1u], h2[VDOG_SHA256_HEX_CHARS + 1u];

        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_sha256_one_shot(snap, (size_t)first, d1));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_sha256_one_shot(again, (size_t)first, d2));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_to_hex(d1, h1));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_to_hex(d2, h2));
        TEST_ASSERT_EQUAL_STRING_MESSAGE(h1, h2,
                                         "the digest never moved [T-U1]");
    }
}

/* T-W1 (D) the coherence helper: all-equal answers 1 and EACH single
 * numeric delta — and only a numeric — answers 0.                    */
void test_set_w1_the_helper_judges_exactly_the_four_numerics(void) {
    vdog_settings_t s;
    vdog_segment_t w;
    vdog_segment_config_t cfg;
    vdog_segment_final_t f;
    vdog_settings_profile_t p;

    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&s_io_clock, 50u,
                                                   60000ull));
    pub_up_root(NULL);
    vw_cfg_from_settings(&cfg, &s, &s_io_clock, 0u);
    strcpy(cfg.boot_id, SET_BOOT_A);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    vw_one_segment(&w, VDOG_SEG_CLOSE_SETTINGS);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, vw_drain(&w, &f), "the artifact");
    p = s.profile; /* the very profile the writer was configured from  */
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, media_profile_matches_final(&f, &p),
                                  "all-equal is a match [T-W1]");
    p.width = 641u;
    TEST_ASSERT_EQUAL_INT(0, media_profile_matches_final(&f, &p));
    p = s.profile;
    p.height = 481u;
    TEST_ASSERT_EQUAL_INT(0, media_profile_matches_final(&f, &p));
    p = s.profile;
    p.fps = 16u;
    TEST_ASSERT_EQUAL_INT(0, media_profile_matches_final(&f, &p));
    p = s.profile;
    p.jpeg_quality = 81u;
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, media_profile_matches_final(&f, &p),
                                  "each single delta is a mismatch");
}

/* T-W2 (D) a pre-change finalized artifact can NEVER be certified
 * against the post-change profile: the helper answers 0 across the
 * rollover, and 1 only for the record the NEW profile actually wrote. */
void test_set_w2_a_stale_artifact_never_certifies_the_new_profile(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    vdog_segment_t w;
    vdog_segment_config_t cfg;
    vdog_segment_final_t pre;
    vdog_segment_final_t post;
    uint32_t prev;

    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&s_io_clock, 50u,
                                                   60000ull));
    pub_up_root(NULL);
    vw_cfg_from_settings(&cfg, &s, &s_io_clock, 0u);
    strcpy(cfg.boot_id, SET_BOOT_A);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    vw_one_segment(&w, VDOG_SEG_CLOSE_SETTINGS);
    prev = w.next_seq;
    TEST_ASSERT_EQUAL_UINT(1u, vw_drain(&w, &pre));
    TEST_ASSERT_EQUAL_INT(1, media_profile_matches_final(&pre, &s.profile));
    /* the profile change lands durably, then the next segment runs.   */
    p = mk_default(&s);
    p.has_profile = 1;
    p.has_profile_id = 1;
    p.profile.width = 320u;
    p.profile.height = 240u;
    p.profile.fps = 10u;
    p.profile.jpeg_quality = 60u;
    strcpy(p.profile_id, "320x240p10");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    vw_cfg_from_settings(&cfg, &s, &s_io_clock, prev + 1u);
    strcpy(cfg.boot_id, SET_BOOT_A);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    vw_one_segment(&w, VDOG_SEG_CLOSE_SETTINGS);
    TEST_ASSERT_EQUAL_UINT(1u, vw_drain(&w, &post));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, media_profile_matches_final(&pre,
                                                                 &s.profile),
                                  "stale bytes claim the old profile");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, media_profile_matches_final(&post,
                                                                 &s.profile),
                                  "the new record honours the new claim");
}

/* T-W3 (C) what the helper DELIBERATELY does not compare: profile_id
 * is metadata and preview_enabled/identity_ref never reach the writer
 * at all (Q7/Q6) — pinning this stops a future "fix" widening it.    */
void test_set_w3_settings_metadata_never_moves_the_verdict(void) {
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    vdog_segment_t w;
    vdog_segment_config_t cfg;
    vdog_segment_final_t f;

    fake_sb_init(&g_bk);
    TEST_ASSERT_EQUAL_INT(0, boot(&s));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&s_io_clock, 50u,
                                                   60000ull));
    pub_up_root(NULL);
    vw_cfg_from_settings(&cfg, &s, &s_io_clock, 0u);
    strcpy(cfg.boot_id, SET_BOOT_A);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    vw_one_segment(&w, VDOG_SEG_CLOSE_SETTINGS);
    TEST_ASSERT_EQUAL_UINT(1u, vw_drain(&w, &f));
    TEST_ASSERT_EQUAL_INT(1, media_profile_matches_final(&f, &s.profile));
    /* settings-only metadata moves; the four judged numerics do not.  */
    p = mk_default(&s);
    p.has_profile_id = 1;
    strcpy(p.profile_id, "brand-new-label-for-the-same-media");
    p.has_preview = 1;
    p.preview_enabled = 1u;
    p.has_identity_ref = 1;
    strcpy(p.identity_ref, "device-01:cam-A");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, media_profile_matches_final(&f,
                                                                 &s.profile),
                                  "metadata is NOT the media profile");
    /* distinct-fact witness: the frozen record carries no profile_id,
     * preview or identity field at all (Q7/Q6) — the compared region
     * is exactly the four numerics, contiguous and nothing else.      */
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        sizeof(uint16_t),
        offsetof(vdog_segment_final_t, height) -
            offsetof(vdog_segment_final_t, width),
        "height abuts width [T-W3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        sizeof(uint16_t),
        offsetof(vdog_segment_final_t, nominal_fps) -
            offsetof(vdog_segment_final_t, height),
        "fps abuts height [T-W3]");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(
        sizeof(uint16_t),
        offsetof(vdog_segment_final_t, jpeg_quality) -
            offsetof(vdog_segment_final_t, nominal_fps),
        "quality abuts fps: nothing rides between them [T-W3]");
}

extern int vdog_settings_cpp_smoke(void);

void test_set_cpp_smoke_links_the_settings_surface_for_c(void)
{
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, vdog_settings_cpp_smoke(),
                                  "the C++ seam sees the settings face");
}

#endif /* ESP_PLATFORM */
