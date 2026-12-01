/*
 * vdog portable incremental CRC-32/SHA-256 implementation (package 1.5,
 * plan §4.1 — docs/plans/1.5-assignment.md). Pure C11, no allocation,
 * no SDK, host-verified against published KAT vectors and the frozen
 * media fixtures. See vdog_hash.h for the contract.
 */
#include "vdog_hash.h"

#include <string.h>

/* ---- CRC-32/ISO-HDLC ----------------------------------------------------
 * Reflected table for polynomial 0x04C11DB7 (0xEDB88320 bit-reversed).
 * The stored state is the COMPLEMENTED running value (the classic
 * init/final-xor folded into the feed boundaries), so feed() is exactly
 * 8 iterations of the spec LFSR per byte and finish() is a plain read. */
static const uint32_t s_crc32_table[256] = {
    0x00000000u, 0x77073096u, 0xee0e612cu, 0x990951bau, 0x076dc419u, 0x706af48fu, 0xe963a535u, 0x9e6495a3u,
    0x0edb8832u, 0x79dcb8a4u, 0xe0d5e91eu, 0x97d2d988u, 0x09b64c2bu, 0x7eb17cbdu, 0xe7b82d07u, 0x90bf1d91u,
    0x1db71064u, 0x6ab020f2u, 0xf3b97148u, 0x84be41deu, 0x1adad47du, 0x6ddde4ebu, 0xf4d4b551u, 0x83d385c7u,
    0x136c9856u, 0x646ba8c0u, 0xfd62f97au, 0x8a65c9ecu, 0x14015c4fu, 0x63066cd9u, 0xfa0f3d63u, 0x8d080df5u,
    0x3b6e20c8u, 0x4c69105eu, 0xd56041e4u, 0xa2677172u, 0x3c03e4d1u, 0x4b04d447u, 0xd20d85fdu, 0xa50ab56bu,
    0x35b5a8fau, 0x42b2986cu, 0xdbbbc9d6u, 0xacbcf940u, 0x32d86ce3u, 0x45df5c75u, 0xdcd60dcfu, 0xabd13d59u,
    0x26d930acu, 0x51de003au, 0xc8d75180u, 0xbfd06116u, 0x21b4f4b5u, 0x56b3c423u, 0xcfba9599u, 0xb8bda50fu,
    0x2802b89eu, 0x5f058808u, 0xc60cd9b2u, 0xb10be924u, 0x2f6f7c87u, 0x58684c11u, 0xc1611dabu, 0xb6662d3du,
    0x76dc4190u, 0x01db7106u, 0x98d220bcu, 0xefd5102au, 0x71b18589u, 0x06b6b51fu, 0x9fbfe4a5u, 0xe8b8d433u,
    0x7807c9a2u, 0x0f00f934u, 0x9609a88eu, 0xe10e9818u, 0x7f6a0dbbu, 0x086d3d2du, 0x91646c97u, 0xe6635c01u,
    0x6b6b51f4u, 0x1c6c6162u, 0x856530d8u, 0xf262004eu, 0x6c0695edu, 0x1b01a57bu, 0x8208f4c1u, 0xf50fc457u,
    0x65b0d9c6u, 0x12b7e950u, 0x8bbeb8eau, 0xfcb9887cu, 0x62dd1ddfu, 0x15da2d49u, 0x8cd37cf3u, 0xfbd44c65u,
    0x4db26158u, 0x3ab551ceu, 0xa3bc0074u, 0xd4bb30e2u, 0x4adfa541u, 0x3dd895d7u, 0xa4d1c46du, 0xd3d6f4fbu,
    0x4369e96au, 0x346ed9fcu, 0xad678846u, 0xda60b8d0u, 0x44042d73u, 0x33031de5u, 0xaa0a4c5fu, 0xdd0d7cc9u,
    0x5005713cu, 0x270241aau, 0xbe0b1010u, 0xc90c2086u, 0x5768b525u, 0x206f85b3u, 0xb966d409u, 0xce61e49fu,
    0x5edef90eu, 0x29d9c998u, 0xb0d09822u, 0xc7d7a8b4u, 0x59b33d17u, 0x2eb40d81u, 0xb7bd5c3bu, 0xc0ba6cadu,
    0xedb88320u, 0x9abfb3b6u, 0x03b6e20cu, 0x74b1d29au, 0xead54739u, 0x9dd277afu, 0x04db2615u, 0x73dc1683u,
    0xe3630b12u, 0x94643b84u, 0x0d6d6a3eu, 0x7a6a5aa8u, 0xe40ecf0bu, 0x9309ff9du, 0x0a00ae27u, 0x7d079eb1u,
    0xf00f9344u, 0x8708a3d2u, 0x1e01f268u, 0x6906c2feu, 0xf762575du, 0x806567cbu, 0x196c3671u, 0x6e6b06e7u,
    0xfed41b76u, 0x89d32be0u, 0x10da7a5au, 0x67dd4accu, 0xf9b9df6fu, 0x8ebeeff9u, 0x17b7be43u, 0x60b08ed5u,
    0xd6d6a3e8u, 0xa1d1937eu, 0x38d8c2c4u, 0x4fdff252u, 0xd1bb67f1u, 0xa6bc5767u, 0x3fb506ddu, 0x48b2364bu,
    0xd80d2bdau, 0xaf0a1b4cu, 0x36034af6u, 0x41047a60u, 0xdf60efc3u, 0xa867df55u, 0x316e8eefu, 0x4669be79u,
    0xcb61b38cu, 0xbc66831au, 0x256fd2a0u, 0x5268e236u, 0xcc0c7795u, 0xbb0b4703u, 0x220216b9u, 0x5505262fu,
    0xc5ba3bbeu, 0xb2bd0b28u, 0x2bb45a92u, 0x5cb36a04u, 0xc2d7ffa7u, 0xb5d0cf31u, 0x2cd99e8bu, 0x5bdeae1du,
    0x9b64c2b0u, 0xec63f226u, 0x756aa39cu, 0x026d930au, 0x9c0906a9u, 0xeb0e363fu, 0x72076785u, 0x05005713u,
    0x95bf4a82u, 0xe2b87a14u, 0x7bb12baeu, 0x0cb61b38u, 0x92d28e9bu, 0xe5d5be0du, 0x7cdcefb7u, 0x0bdbdf21u,
    0x86d3d2d4u, 0xf1d4e242u, 0x68ddb3f8u, 0x1fda836eu, 0x81be16cdu, 0xf6b9265bu, 0x6fb077e1u, 0x18b74777u,
    0x88085ae6u, 0xff0f6a70u, 0x66063bcau, 0x11010b5cu, 0x8f659effu, 0xf862ae69u, 0x616bffd3u, 0x166ccf45u,
    0xa00ae278u, 0xd70dd2eeu, 0x4e048354u, 0x3903b3c2u, 0xa7672661u, 0xd06016f7u, 0x4969474du, 0x3e6e77dbu,
    0xaed16a4au, 0xd9d65adcu, 0x40df0b66u, 0x37d83bf0u, 0xa9bcae53u, 0xdebb9ec5u, 0x47b2cf7fu, 0x30b5ffe9u,
    0xbdbdf21cu, 0xcabac28au, 0x53b39330u, 0x24b4a3a6u, 0xbad03605u, 0xcdd70693u, 0x54de5729u, 0x23d967bfu,
    0xb3667a2eu, 0xc4614ab8u, 0x5d681b02u, 0x2a6f2b94u, 0xb40bbe37u, 0xc30c8ea1u, 0x5a05df1bu, 0x2d02ef8du,
};

void vdog_crc32_init(vdog_crc32_t *c)
{
    if (c != NULL) {
        c->state = 0u; /* complemented-empty: finish reads 0 */
    }
}

void vdog_crc32_feed(vdog_crc32_t *c, const uint8_t *data, size_t len)
{
    uint32_t crc;
    size_t i;

    if (c == NULL || data == NULL || len == 0u) {
        return; /* a NULL/zero feed is a no-op, never a corruption */
    }
    crc = ~c->state;
    for (i = 0u; i < len; ++i) {
        crc = s_crc32_table[(crc ^ (uint32_t)data[i]) & 0xFFu] ^ (crc >> 8);
    }
    c->state = ~crc;
}

uint32_t vdog_crc32_finish(const vdog_crc32_t *c)
{
    return (c == NULL) ? 0u : c->state;
}

uint32_t vdog_crc32_buf(const uint8_t *data, size_t len)
{
    vdog_crc32_t c;
    vdog_crc32_init(&c);
    vdog_crc32_feed(&c, data, len);
    return vdog_crc32_finish(&c);
}

void vdog_crc32_to_hex(uint32_t crc, char out[VDOG_CRC32_HEX_CHARS + 1u])
{
    static const char digits[] = "0123456789abcdef";
    int i;
    if (out == NULL) {
        return;
    }
    for (i = 0; i < 8; ++i) {
        out[i] = digits[(int)((crc >> (28 - (4 * i))) & 0xFu)];
    }
    out[8] = '\0';
}

/* ---- SHA-256 (FIPS 180-4) ------------------------------------------------
 * Streaming over a 64-byte internal block buffer + uint64 bit length:
 * O(1) memory for any stream length (media §2 Hash, firmware.md §4
 * "incremental media/index SHA-256"). */
static const uint32_t s_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static uint32_t rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static void sha256_compress(uint32_t h[8], const uint8_t block[64])
{
    uint32_t w[64];
    uint32_t a, b, cc, d, e, f, g, hh;
    unsigned t;

    for (t = 0u; t < 16u; ++t) {
        w[t] = ((uint32_t)block[4u * t] << 24) |
               ((uint32_t)block[4u * t + 1u] << 16) |
               ((uint32_t)block[4u * t + 2u] << 8) |
               (uint32_t)block[4u * t + 3u];
    }
    for (; t < 64u; ++t) {
        const uint32_t s0 = rotr32(w[t - 15u], 7u) ^ rotr32(w[t - 15u], 18u) ^
                           (w[t - 15u] >> 3u);
        const uint32_t s1 = rotr32(w[t - 2u], 17u) ^ rotr32(w[t - 2u], 19u) ^
                            (w[t - 2u] >> 10u);
        w[t] = w[t - 16u] + s0 + w[t - 7u] + s1;
    }
    a = h[0]; b = h[1]; cc = h[2]; d = h[3];
    e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (t = 0u; t < 64u; ++t) {
        const uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = hh + S1 + ch + s_sha256_k[t] + w[t];
        const uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        const uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        const uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += cc; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void vdog_sha256_init(vdog_sha256_t *s)
{
    if (s == NULL) {
        return;
    }
    s->h[0] = 0x6a09e667u; s->h[1] = 0xbb67ae85u;
    s->h[2] = 0x3c6ef372u; s->h[3] = 0xa54ff53au;
    s->h[4] = 0x510e527fu; s->h[5] = 0x9b05688cu;
    s->h[6] = 0x1f83d9abu; s->h[7] = 0x5be0cd19u;
    s->len_bits = 0u;
    s->block_len = 0u;
    s->sealed = 0u;
    memset(s->block, 0, sizeof(s->block));
}

static void sha256_feed_blocks(vdog_sha256_t *s, const uint8_t *data,
                               size_t len)
{
    while (len != 0u) {
        const size_t room = (size_t)(64u - s->block_len);
        const size_t take = (room > len) ? len : room;
        memcpy(s->block + s->block_len, data, take);
        s->block_len += (uint32_t)take;
        data += take;
        len -= take;
        if (s->block_len == 64u) {
            sha256_compress(s->h, s->block);
            s->block_len = 0u;
        }
    }
}

int vdog_sha256_update(vdog_sha256_t *s, const uint8_t *data, size_t len)
{
    /* [R1-L1] The bound must be on LEN itself: (uint64_t)len << 3 could
     * itself wrap on a 64-bit host before ever being compared. */
    if (s == NULL || s->sealed != 0u || data == NULL ||
        (uint64_t)len > ((UINT64_MAX - s->len_bits) >> 3)) {
        return VDOG_ERR_INVALID_ARG;
    }
    s->len_bits += (uint64_t)len << 3;
    sha256_feed_blocks(s, data, len);
    return VDOG_OK;
}

int vdog_sha256_finish(vdog_sha256_t *s, uint8_t digest[32])
{
    uint64_t bits;
    uint8_t pad;
    unsigned i;

    if (s == NULL || digest == NULL || s->sealed != 0u) {
        return VDOG_ERR_INVALID_ARG;
    }
    bits = s->len_bits;
    pad = 0x80u;
    sha256_feed_blocks(s, &pad, 1u);
    while (s->block_len != 56u) {
        pad = 0u;
        sha256_feed_blocks(s, &pad, 1u);
    }
    for (i = 0u; i < 8u; ++i) {
        const uint8_t b = (uint8_t)(bits >> (56u - (8u * i)));
        sha256_feed_blocks(s, &b, 1u);
    }
    for (i = 0u; i < 8u; ++i) {
        digest[4u * i] = (uint8_t)(s->h[i] >> 24);
        digest[4u * i + 1u] = (uint8_t)(s->h[i] >> 16);
        digest[4u * i + 2u] = (uint8_t)(s->h[i] >> 8);
        digest[4u * i + 3u] = (uint8_t)s->h[i];
    }
    /* Seal: internal state is zeroed, reuse requires a fresh init, and
     * update/finish on a sealed context refuse (a finalized digest can
     * never be silently extended). */
    memset(s, 0, sizeof(*s));
    s->sealed = 1u;
    return VDOG_OK;
}

int vdog_sha256_one_shot(const uint8_t *data, size_t len,
                         uint8_t digest[32])
{
    vdog_sha256_t s;
    if (digest == NULL || (data == NULL && len != 0u)) {
        return VDOG_ERR_INVALID_ARG;
    }
    vdog_sha256_init(&s);
    if (len != 0u) {
        if (vdog_sha256_update(&s, data, len) != VDOG_OK) {
            return VDOG_ERR_INVALID_ARG;
        }
    }
    return vdog_sha256_finish(&s, digest);
}

int vdog_sha256_to_hex(const uint8_t digest[32],
                       char out[VDOG_SHA256_HEX_CHARS + 1u])
{
    static const char digits[] = "0123456789abcdef";
    unsigned i;

    if (digest == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    for (i = 0u; i < 32u; ++i) {
        out[2u * i] = digits[(digest[i] >> 4) & 0xFu];
        out[2u * i + 1u] = digits[digest[i] & 0xFu];
    }
    out[64] = '\0';
    return VDOG_OK;
}
