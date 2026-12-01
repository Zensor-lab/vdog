/*
 * C++ consumption smoke test for the portable integrity primitives
 * (package 1.5): the headers must compile and the streaming contexts
 * must be usable from C++ translation units (the manifest/catalog
 * tooling that shares these digests is C++).
 */
#include <cstring>

#include "vdog_hash.h"

extern "C" int vdog_hash_cpp_smoke(void);

extern "C" int vdog_hash_cpp_smoke(void)
{
    vdog_crc32_t crc;
    vdog_sha256_t sha;
    uint8_t dig[VDOG_SHA256_DIGEST_BYTES];
    char hex[VDOG_SHA256_HEX_CHARS + 1u];
    static const uint8_t msg[] = { '1', '2', '3', '4', '5',
                                   '6', '7', '8', '9' };

    std::memset(&crc, 0, sizeof(crc));
    std::memset(&sha, 0, sizeof(sha));
    vdog_crc32_init(&crc);
    vdog_crc32_feed(&crc, msg, sizeof(msg));
    if (vdog_crc32_finish(&crc) != 0xCBF43926u) {
        return 1;
    }
    if (vdog_sha256_one_shot(msg, sizeof(msg), dig) != VDOG_OK) {
        return 2;
    }
    if (vdog_sha256_to_hex(dig, hex) != VDOG_OK) {
        return 3;
    }
    if (std::strlen(hex) != VDOG_SHA256_HEX_CHARS) {
        return 4;
    }
    vdog_sha256_init(&sha);
    if (vdog_sha256_update(&sha, msg, 4u) != VDOG_OK ||
        vdog_sha256_update(&sha, msg + 4u, 5u) != VDOG_OK ||
        vdog_sha256_finish(&sha, dig) != VDOG_OK) {
        return 5;
    }
    if (vdog_sha256_finish(&sha, dig) != VDOG_ERR_INVALID_ARG) {
        return 6; /* sealed refusal reaches C++ too                       */
    }
    return 0;
}
