/*
 * Host (native environment) tests for the portable CRC-32 + streaming
 * SHA-256 primitives (package 1.5, plan §4.3). KATs against the frozen
 * published vectors, chunk-split equivalence for the streaming API
 * (the writer feeds frames in <= chunk_max windows), and the sealed
 * refusal (a finalized digest can never be silently extended).
 */
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "vdog_hash.h"

extern int vdog_hash_cpp_smoke(void);

void setUp(void) {}
void tearDown(void) {}

static void expect_digest(const uint8_t *data, size_t len, const char *hex)
{
    uint8_t dig[VDOG_SHA256_DIGEST_BYTES];
    char out[VDOG_SHA256_HEX_CHARS + 1u];
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_one_shot(data, len, dig));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_to_hex(dig, out));
    TEST_ASSERT_EQUAL_STRING(hex, out);
}

/* ---- CRC-32 (ISO-HDLC, the media §2 index field) --------------------------- */

void test_crc32_kat_check_value(void)
{
    TEST_ASSERT_EQUAL_HEX32(0xCBF43926u,
                            vdog_crc32_buf((const uint8_t *)"123456789", 9u));
}

void test_crc32_empty_and_one_shot_equals_stream(void)
{
    vdog_crc32_t c;
    uint8_t buf[600];
    unsigned i;
    const uint32_t halves[] = { 1u, 63u, 64u, 65u, 300u };

    TEST_ASSERT_EQUAL_HEX32(0u, vdog_crc32_buf(NULL, 0u));
    for (i = 0u; i < sizeof(buf); ++i) {
        buf[i] = (uint8_t)(i * 31u + 7u);
    }
    {
        size_t k;
        for (k = 0u; k < sizeof(halves) / sizeof(halves[0]); ++k) {
            const size_t step = halves[k];
            size_t off = 0u;
            vdog_crc32_init(&c);
            while (off < sizeof(buf)) {
                size_t take = (sizeof(buf) - off < step) ? (sizeof(buf) - off)
                                                          : step;
                vdog_crc32_feed(&c, buf + off, take);
                off += take;
            }
            TEST_ASSERT_EQUAL_HEX32_MESSAGE(
                vdog_crc32_buf(buf, sizeof(buf)), vdog_crc32_finish(&c),
                "streamed == one-shot");
        }
    }
    /* zero-length feeds never change the value                            */
    vdog_crc32_init(&c);
    vdog_crc32_feed(&c, buf, 0u);
    TEST_ASSERT_EQUAL_HEX32(0u, vdog_crc32_finish(&c));
}

void test_crc32_hex_form(void)
{
    char out[VDOG_CRC32_HEX_CHARS + 1u];
    vdog_crc32_to_hex(0xCBF43926u, out);
    TEST_ASSERT_EQUAL_STRING("cbf43926", out); /* lowercase, 8 chars      */
    vdog_crc32_to_hex(0u, out);
    TEST_ASSERT_EQUAL_STRING("00000000", out);
    vdog_crc32_to_hex(0u, NULL); /* NULL out is a safe no-op               */
}

/* ---- SHA-256 (FIPS 180-4 vectors) ------------------------------------------ */

void test_sha256_kat_vectors(void)
{
    /* FIPS 180-4 / Wikipedia-published vectors. */
    expect_digest((const uint8_t *)"abc", 3u,
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    expect_digest(NULL, 0u,
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    expect_digest(
        (const uint8_t *)
            "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56u,
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
}

void test_sha256_chunk_split_equivalence(void)
{
    static uint8_t buf[5000];
    uint8_t one[VDOG_SHA256_DIGEST_BYTES];
    uint8_t dig[VDOG_SHA256_DIGEST_BYTES];
    vdog_sha256_t s;
    unsigned i;
    const size_t steps[] = { 1u, 63u, 64u, 65u, 128u, 333u };

    for (i = 0u; i < sizeof(buf); ++i) {
        buf[i] = (uint8_t)(i * 167u + (i >> 8));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_one_shot(buf, sizeof(buf), one));
    {
        size_t k;
        for (k = 0u; k < sizeof(steps) / sizeof(steps[0]); ++k) {
            const size_t step = steps[k];
            size_t off = 0u;
            vdog_sha256_init(&s);
            while (off < sizeof(buf)) {
                size_t take = (sizeof(buf) - off < step) ? (sizeof(buf) - off)
                                                          : step;
                TEST_ASSERT_EQUAL_INT(VDOG_OK,
                                      vdog_sha256_update(&s, buf + off, take));
                off += take;
            }
            TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_finish(&s, dig));
            TEST_ASSERT_EQUAL_INT(0, memcmp(one, dig, sizeof(one)));
        }
    }
    /* a 1 MiB stream exercises the 64-bit length counter path            */
    {
        size_t off;
        vdog_sha256_init(&s);
        for (off = 0u; off < 1048576u; off += 4096u) {
            TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_update(&s, buf, 4096u));
        }
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_finish(&s, dig));
        /* not equal to the short stream: length is bound in (no
         * extension-appendix confusion)                                  */
        TEST_ASSERT_TRUE(memcmp(one, dig, sizeof(one)) != 0);
    }
}

void test_sha256_sealed_refusal(void)
{
    vdog_sha256_t s;
    uint8_t dig[VDOG_SHA256_DIGEST_BYTES];
    const uint8_t msg[] = "abc";

    vdog_sha256_init(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_update(&s, msg, 3u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_finish(&s, dig));
    /* [v2 §4.3] sealed contexts refuse BOTH further update AND a second
     * finish: a finalized digest can never be silently extended.        */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sha256_update(&s, msg, 3u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sha256_finish(&s, dig));
    /* fresh init revives the object                                       */
    vdog_sha256_init(&s);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_update(&s, msg, 3u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_finish(&s, dig));
    {
        char out[VDOG_SHA256_HEX_CHARS + 1u];
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sha256_to_hex(dig, out));
        TEST_ASSERT_EQUAL_STRING(
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
            out);
    }
    /* NULL discipline                                                     */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sha256_update(NULL, msg, 3u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sha256_update(&s, NULL, 3u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_sha256_one_shot(NULL, 3u, dig));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG, vdog_sha256_one_shot(msg, 3u, NULL));
}

void test_hash_crc32_index_values_match_contract(void)
{
    /* The frozen baseline index crc32 fields (frames.jsonl spellings
     * "61ef0ab1", "077f0ac8", ...): the writer's index lines and the
     * fixture must agree on THIS primitive's hex form, so pin the exact
     * formatter spelling of the fixture values (lowercase, no prefix).  */
    char out[VDOG_CRC32_HEX_CHARS + 1u];
    vdog_crc32_to_hex(0x61ef0ab1u, out);
    TEST_ASSERT_EQUAL_STRING("61ef0ab1", out);
    vdog_crc32_to_hex(0x077f0ac8u, out);
    TEST_ASSERT_EQUAL_STRING("077f0ac8", out);
    vdog_crc32_to_hex(0xfbe748e2u, out);
    TEST_ASSERT_EQUAL_STRING("fbe748e2", out);
    vdog_crc32_to_hex(0x2e83ff88u, out);
    TEST_ASSERT_EQUAL_STRING("2e83ff88", out);
}

void test_hash_cpp_smoke(void);

#ifdef CONFIG_IDF_TARGET_ESP32S3
/* Embedded build-only contract (compile/link qualification, NEVER run in
 * this stage: no card, no pins, no storage I/O). */
void app_main(void)
{
    UnityBegin("test/test_vdog_hash/test_vdog_hash.c");
    RUN_TEST(test_crc32_kat_check_value);
    RUN_TEST(test_crc32_empty_and_one_shot_equals_stream);
    RUN_TEST(test_crc32_hex_form);
    RUN_TEST(test_sha256_kat_vectors);
    RUN_TEST(test_sha256_chunk_split_equivalence);
    RUN_TEST(test_sha256_sealed_refusal);
    RUN_TEST(test_hash_crc32_index_values_match_contract);
    RUN_TEST(test_hash_cpp_smoke);
    (void)UnityEnd();
}
#else
int main(void)
{
    UnityBegin("test/test_vdog_hash/test_vdog_hash.c");
    RUN_TEST(test_crc32_kat_check_value);
    RUN_TEST(test_crc32_empty_and_one_shot_equals_stream);
    RUN_TEST(test_crc32_hex_form);
    RUN_TEST(test_sha256_kat_vectors);
    RUN_TEST(test_sha256_chunk_split_equivalence);
    RUN_TEST(test_sha256_sealed_refusal);
    RUN_TEST(test_hash_crc32_index_values_match_contract);
    RUN_TEST(test_hash_cpp_smoke);
    return (int)UnityEnd();
}
#endif

void test_hash_cpp_smoke(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_hash_cpp_smoke());
}
