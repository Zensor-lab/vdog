/*
 * vdog portable incremental integrity primitives (package 1.5 —
 * docs/plans/1.5-assignment.md §4.1). Pure C11, host-tested; the same
 * sources build in the host `native` test environment and for the
 * target (the components/vdog_sd registration, plan v2 §11 D-15.1).
 *
 * Why this module exists: media-format.md §2 pins per-frame CRC-32 and
 * per-file SHA-256, firmware.md §4 demands INCREMENTAL media/index
 * SHA-256 so normal finalization never re-reads a clip, and §1.5
 * forbids any whole-segment RAM buffer. Both primitives here stream
 * with O(1) memory: a 256-entry ROM table for CRC-32 and a 64-byte
 * block buffer + length counter for SHA-256, so the writer feeds them
 * straight from the caller's frame buffer with no copies.
 *
 * Definitions are exact, not approximate:
 *   - CRC-32/ISO-HDLC per media-format.md §2 "CRC": polynomial
 *     0x04C11DB7 reflected, init/final xor 0xffffffff (the value the
 *     frozen frame-record fixtures pin; byte-identical to the common
 *     reflected table implementation).
 *   - SHA-256 (FIPS 180-4), 64 lowercase hex text form where the
 *     contract shows "<64 lowercase hexadecimal characters>", over the
 *     exact file bytes (media §2 "Hash").
 *
 * No allocation, no SDK, no state except what the caller stores in
 * the provided contexts. C++-consumer-safe.
 */
#ifndef VDOG_HASH_H
#define VDOG_HASH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef VDOG_OK
#define VDOG_OK 0
#endif
#ifndef VDOG_ERR_INVALID_ARG
#define VDOG_ERR_INVALID_ARG (-1)
#endif

#define VDOG_SHA256_DIGEST_BYTES 32u
#define VDOG_SHA256_HEX_CHARS 64u /* 2 chars per digest byte        */
#define VDOG_CRC32_HEX_CHARS 8u   /* 8 lowercase hex, frame-record  */

/* ---- CRC-32/ISO-HDLC (streaming) ----------------------------------------
 * The running value is opaque (init/finish hide the complement bookkeeping);
 * feed any chunk sequence — the result depends only on the byte stream.
 * finish on an un-fed (or init'd-only) context is 0x00000000 (empty CRC),
 * never a stale value. */
typedef struct {
    uint32_t state;
} vdog_crc32_t;

void vdog_crc32_init(vdog_crc32_t *c);
void vdog_crc32_feed(vdog_crc32_t *c, const uint8_t *data, size_t len);
uint32_t vdog_crc32_finish(const vdog_crc32_t *c);
/* One-shot convenience (init+feed+finish). NULL data with len 0 is OK. */
uint32_t vdog_crc32_buf(const uint8_t *data, size_t len);
/* Lowercase 8-hex text of a CRC (frame-record "crc32" field form). */
void vdog_crc32_to_hex(uint32_t crc, char out[VDOG_CRC32_HEX_CHARS + 1u]);

/* ---- SHA-256 (FIPS 180-4, streaming) ------------------------------------
 * O(1) memory: a 64-byte internal block buffer + uint64 bit length.
 * A finished context is sealed: update/finish answer
 * VDOG_ERR_INVALID_ARG until re-initialized (a finalized digest is
 * never silently extended). update(data, 0) with non-NULL data is a
 * VDOG_OK no-op; NULL data is always VDOG_ERR_INVALID_ARG. */
typedef struct {
    uint32_t h[8];
    uint64_t len_bits;
    uint8_t block[64];
    uint32_t block_len;
    uint8_t sealed; /* 1 after finish until re-init */
} vdog_sha256_t;

void vdog_sha256_init(vdog_sha256_t *s);
int vdog_sha256_update(vdog_sha256_t *s, const uint8_t *data, size_t len);
/* Copies the 32-byte digest, then SEALS and zeroes the internal state
 * (reuse requires a fresh init). Returns VDOG_OK or
 * VDOG_ERR_INVALID_ARG (NULL args, or a sealed context). */
int vdog_sha256_finish(vdog_sha256_t *s, uint8_t digest[32]);
int vdog_sha256_one_shot(const uint8_t *data, size_t len,
                         uint8_t digest[32]);
/* Lowercase 64-hex text (manifest/checksums file form). out must hold
 * 65 bytes; returns VDOG_OK or VDOG_ERR_INVALID_ARG. */
int vdog_sha256_to_hex(const uint8_t digest[32], char out[VDOG_SHA256_HEX_CHARS + 1u]);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_HASH_H */
