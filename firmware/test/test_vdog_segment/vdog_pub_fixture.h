/*
 * Shared Stage 1.6 test scaffolding (docs/plans/1.6-assignment.md §7.1):
 * the finalizer/catalog batteries live in this directory so they share the
 * ONE fake_fs world, the ONE sd/writer harness and the embedded DRAM
 * budget with the 1.5 suites (PlatformIO compiles every file of a test
 * directory into one app; the 1.5 package already runs this multi-file
 * pattern). Helpers are `static inline` so each including TU pays only for
 * what it uses (no cross-TU symbol coupling, no unused-function warnings).
 */
#ifndef VDOG_PUB_FIXTURE_H
#define VDOG_PUB_FIXTURE_H

#include <string.h>

#include "fake_fs.h"
#include "unity.h"
#include "vdog_catalog.h"
#include "vdog_finalizer.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

extern void seg_up_card_mode(const char *record_prefix);
extern void seg_up_card_mode_mount(const char *record_prefix,
                                   uint8_t do_mount);
/* [1.6 R3-1] same bring-up but with a chosen firmware_version label (NULL =
 * the 4,096-character label at the media-v1 cap, which pushes active.json
 * past 4 KiB). */
extern void seg_up_card_label(const char *record_prefix,
                              const char *firmware_version);
extern void seg_default_cfg(vdog_segment_config_t *c);
extern vdog_sd_t *seg_sd(void);

#define PUB_ROOT_PREFIX   "/vdog/v1/"
#define PUB_CLIPS_PREFIX  "/vdog/v1/clips/"
#define PUB_DEVICE_ID     "0123456789abcdef0123456789abcdef"

/* Bring the card up in STORAGE-ROOT mode (the [B3-2] Stage 1.6 shape) and
 * create the tree the writer would own: /vdog, /vdog/v1, /vdog/v1/clips. */
static inline void pub_up_root(vdog_catalog_t *cat)
{
    ffs_reset(); /* a fresh medium AND a fresh file table: batteries rebuild
                  * the world mid-case, and ffs_scenario_fat32 alone keeps
                  * the nodes                                       */
    seg_up_card_mode(PUB_ROOT_PREFIX);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1/clips"));
    if (cat != NULL) {
        memset(cat, 0, sizeof(*cat));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_init(cat, seg_sd(), PUB_ROOT_PREFIX));
    }
}

/* The [R1-5] BLANK-CARD shape: the card is up and QUALIFIED and the catalog
 * is initialised, but NOTHING under the storage root has ever been created
 * — no /vdog, no /vdog/v1, no clips/. The catalog must still be able to give
 * its first durable reservation, and it may create its own journal's root
 * ONLY through the sd core's configured-prefix primitive (never a mkdir of a
 * clip directory [M3]). */
static inline void pub_up_root_bare(vdog_catalog_t *cat)
{
    ffs_reset();
    seg_up_card_mode(PUB_ROOT_PREFIX);
    if (cat != NULL) {
        memset(cat, 0, sizeof(*cat));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_init(cat, seg_sd(), PUB_ROOT_PREFIX));
    }
}

static inline void pub_journal(char *out, size_t cap)
{
    TEST_ASSERT_TRUE(strlen(PUB_ROOT_PREFIX) + strlen("catalog.jsonl") + 1u <=
                     cap);
    strcpy(out, PUB_ROOT_PREFIX);
    strcat(out, "catalog.jsonl");
}

static inline void pub_path(char *out, size_t cap, const char *dir,
                            const char *name)
{
    TEST_ASSERT_TRUE(strlen(dir) + 1u + strlen(name) + 1u <= cap);
    strcpy(out, dir);
    strcat(out, "/");
    strcat(out, name);
}

/* Test-side file writer: replaces a CLOSED leftover (a file the code under
 * test is not holding) so a battery can rebuild a world mid-case. A file
 * that is still OPEN is never touched — that stays a hard failure.       */
static inline int pub_write_file(const char *path, const uint8_t *bytes,
                                 uint32_t len)
{
    ffs_node_t *n = ffs_find(path);

    if (n != NULL) {
        if (n->open_count != 0u) {
            return -1;
        }
        n->exists = 0u;
    }
    return ffs_seed_file(path, bytes, len);
}

/* ---- record builders ---------------------------------------------------- */

static void pub_fill_common(vdog_segment_final_t *f, const char *boot,
                            uint32_t seq, uint64_t order)
{
    char hex[9];
    unsigned i;

    memset(f, 0, sizeof(*f));
    strcpy(f->device_id, PUB_DEVICE_ID);
    strcpy(f->boot_id, boot);
    memcpy(f->clip_id, boot, 32u);
    f->clip_id[32] = '-';
    for (i = 0u; i < 8u; ++i) {
        unsigned d = (seq / (1u << (4u * i))) % 16u;

        hex[7u - i] = (char)((d < 10u) ? ('0' + d) : ('a' + (d - 10u)));
    }
    memcpy(&f->clip_id[33], hex, 8u);
    f->clip_id[41] = '\0';
    strcpy(f->clip_dir, PUB_CLIPS_PREFIX);
    strcat(f->clip_dir, f->clip_id);
    f->capture_order = order;
    f->start_boot_us = 1000000ull;
    f->width = 64u;
    f->height = 64u;
    f->nominal_fps = 15u;
    f->jpeg_quality = 40u;
    f->close_reason = VDOG_SEG_CLOSE_DURATION;
    f->recovered = 0u;
}

/* The byte-exact twin of contracts/fixtures/media/valid/baseline/
 * manifest.json (748 B) — the same numbers, digests and clock. */
static inline void pub_final_baseline(vdog_segment_final_t *f)
{
    pub_fill_common(f, "39dba04fcee20cb62d55bb235c3392ec", 0u, 42ull);
    f->clock.source = VDOG_SEG_CLOCK_SNTP;
    strcpy(f->clock.start_utc, "2026-03-04T11:02:03.250Z");
    f->clock.has_utc = 1u;
    f->clock.uncertainty_ms = 120ull;
    f->clock.has_uncertainty = 1u;
    f->payload_bytes = 1712ull;
    strcpy(f->payload_sha256,
           "88884892861652a186ccfd29d9d95596f8ffc5cd385168787e4109522403175e");
    f->index_bytes = 285ull;
    strcpy(f->index_sha256,
           "6cfee07aa288cb5b43e28de2018bfef6f92974b8a4a281474036ada0d4bcf9fc");
    f->frame_count = 4u;
    f->last_t_us = 200000ull;
    f->duration_us = 266667ull;
    f->dropped_frames = 0ull;
}

/* The byte-exact twin of .../valid/clock-unknown/manifest.json (730 B):
 * [B1] — source unknown answers start_utc null AND uncertainty_ms null. */
static inline void pub_final_clock_unknown(vdog_segment_final_t *f)
{
    pub_fill_common(f, "c1f35960ab8892966789df2684381f9a", 0u, 44ull);
    f->clock.source = VDOG_SEG_CLOCK_UNKNOWN;
    f->clock.has_utc = 0u;
    f->clock.has_uncertainty = 0u;
    f->payload_bytes = 1390ull;
    strcpy(f->payload_sha256,
           "2808ebae222e761ab441ff696cccbd6cd7faaa9ef4193912b8e23760279aba9e");
    f->index_bytes = 211ull;
    strcpy(f->index_sha256,
           "ea50b6b164fa8fc47dc4918761154054c1062cd3d8b70bed59ac2091801db19b");
    f->frame_count = 3u;
    f->last_t_us = 133333ull;
    f->duration_us = 200000ull;
    f->dropped_frames = 0ull;
}

/* A valid record for enumeration batteries: distinct boot/seq/order, phone
 * clock, modest sizes. */
static inline void pub_final_simple(vdog_segment_final_t *f, unsigned boot_n,
                                    unsigned seq, uint64_t order)
{
    char boot[33];
    unsigned i;

    for (i = 0u; i < 32u; ++i) {
        boot[i] = (char)('0' + ((boot_n * 7u + i * 3u) % 10u));
    }
    boot[32] = '\0';
    pub_fill_common(f, boot, seq, order);
    f->clock.source = VDOG_SEG_CLOCK_PHONE;
    strcpy(f->clock.start_utc, "2026-04-05T06:07:08.900Z");
    f->clock.has_utc = 1u;
    f->clock.uncertainty_ms = 250ull;
    f->clock.has_uncertainty = 1u;
    f->payload_bytes = 1000ull + (uint64_t)seq;
    for (i = 0u; i < 64u; ++i) {
        f->payload_sha256[i] = (char)('a' + (int)((i + boot_n) % 6u));
        f->index_sha256[i] = (char)('a' + (int)((i * 3u + seq) % 6u));
    }
    f->payload_sha256[64] = '\0';
    f->index_sha256[64] = '\0';
    f->frame_count = 3u;
    f->last_t_us = 200000ull;
    f->duration_us = 300000ull;
    f->index_bytes = 200ull;
    f->dropped_frames = 0ull;
}

/* ---- world seeding ------------------------------------------------------ */

/* Creates <clip_dir> plus its two .part files (exact claimed sizes) and
 * active.json, exactly as the Stage 1.5 writer leaves them at the handoff.
 * with_active == 0 models the crash AFTER the active.json removal. */
static inline void pub_seed_handoff(const vdog_segment_final_t *f,
                                    int with_active)
{
    static uint8_t filler[2048];
    char path[VDOG_SD_PATH_MAX + 32u];
    uint32_t i;

    for (i = 0u; i < sizeof(filler); ++i) {
        filler[i] = (uint8_t)(i * 7u + 1u);
    }
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(f->clip_dir));
    pub_path(path, sizeof(path), f->clip_dir, "video.mjpg.part");
    TEST_ASSERT_TRUE(f->payload_bytes <= sizeof(filler));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, filler,
                                            (uint32_t)f->payload_bytes));
    pub_path(path, sizeof(path), f->clip_dir, "frames.jsonl.part");
    TEST_ASSERT_TRUE(f->index_bytes <= sizeof(filler));
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, filler,
                                            (uint32_t)f->index_bytes));
    if (with_active != 0) {
        pub_path(path, sizeof(path), f->clip_dir, "active.json");
        TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, filler, 64u));
    }
}

/* Publishes ONE clip's manifest.json with the canonical bytes the record
 * implies (what the finalizer would have written), used to build the
 * enumeration world without running the pipeline. */
static inline void pub_seed_manifest(const vdog_segment_final_t *f,
                                     const uint8_t *bytes, uint32_t len)
{
    char path[VDOG_SD_PATH_MAX + 32u];

    if (ffs_find(f->clip_dir) == NULL) {
        TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(f->clip_dir));
    }
    pub_path(path, sizeof(path), f->clip_dir, "manifest.json");
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path, bytes, len));
}

static inline void pub_seed_journal(const char *text)
{
    char path[VDOG_SD_PATH_MAX + 8u];

    pub_journal(path, sizeof(path));
    TEST_ASSERT_EQUAL_INT(0,
                          pub_write_file(path, (const uint8_t *)text,
                                         (uint32_t)strlen(text)));
}

/* The journal as written bytes (NULL when absent); the caller owns the
 * buffer. */
static inline uint32_t pub_journal_read(char *out, uint32_t cap)
{
    char path[VDOG_SD_PATH_MAX + 8u];
    int n;

    pub_journal(path, sizeof(path));
    n = ffs_read_back(path, (uint8_t *)out, cap);
    if (n < 0) {
        out[0] = '\0';
        return 0u;
    }
    out[n] = '\0';
    return (uint32_t)n;
}

static inline unsigned pub_node_open_total(void)
{
    unsigned i, n = 0u;

    for (i = 0u; i < FFS_MAX_NODES; ++i) {
        if (FFS_nodes[i].exists) {
            n += FFS_nodes[i].open_count;
        }
    }
    return n;
}

/* ---- running the REAL 1.5 writer (the drain/soak batteries) ------------ */

extern void seg_up_card(void);
extern vdog_segment_t *seg_writer(void);
extern uint8_t *seg_frame_buf(void);
extern void seg_mkframe(uint8_t *b, uint32_t len, uint32_t seed);

/* Card mode for the 1.6 batteries: the sd session is gated on the STORAGE
 * ROOT (/vdog/v1/), which is what lets ONE world hold both the writer's
 * clips tree and catalog.jsonl; the writer still composes and creates its
 * own /vdog/v1/clips/<id> tree ([B3-2]). */
static inline void pub_up_card(vdog_catalog_t *cat)
{
    pub_up_root(cat);
}

/* [1.6 R3-1] The same bring-up with the WRITER configured to emit a release
 * label at the media-v1 cap: every active.json it publishes is then well past
 * 4 KiB (still legal — the writer's own ceiling is VDOG_SEG_ACTIVE_MAX). */
static inline void pub_up_card_label(vdog_catalog_t *cat)
{
    ffs_reset();
    seg_up_card_label(PUB_ROOT_PREFIX, NULL);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1/clips"));
    if (cat != NULL) {
        memset(cat, 0, sizeof(*cat));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_init(cat, seg_sd(), PUB_ROOT_PREFIX));
    }
}

/* Runs the writer to completion `n` times: n handoff records sit in the
 * queue exactly as the cutover loop would find them. */
static inline void pub_capture(uint32_t n, uint32_t frames, uint32_t base_len)
{
    vdog_segment_t *w = seg_writer();
    uint32_t s, i;

    for (s = 0u; s < n; ++s) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(w));
        for (i = 0u; i < frames; ++i) {
            uint8_t cut = 9u;
            seg_mkframe(seg_frame_buf(), base_len + i * 11u, i);
            TEST_ASSERT_EQUAL_INT(
                VDOG_OK, vdog_segment_append(w, seg_frame_buf(),
                                             base_len + i * 11u,
                                             FFS_clock + i * 66667ull, &cut));
            TEST_ASSERT_EQUAL_UINT8(0u, cut);
        }
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_close(w, VDOG_SEG_CLOSE_DURATION));
    }
}

static inline int pub_queue_empty(void)
{
    vdog_segment_final_t f;

    return (vdog_segment_finalized(seg_writer(), &f) == VDOG_ERR_SEG_STATE) ? 1
                                                                            : 0;
}

#endif /* VDOG_PUB_FIXTURE_H */
