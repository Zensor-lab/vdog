/*
 * Contract + purity battery for the vdog indexed segment writer
 * (package 1.5, plan §4.5 G/P series). The writer's bytes must be
 * byte-identical to the frozen media-v1 corpus (the fixtures are the
 * oracle, never this suite), serialization is compact single-line
 * JSON in fixture key order, and the hot loop stays O(1) memory with
 * zero driver traffic once finalized. Runner lives in
 * test_vdog_segment.c.
 */
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "fake_fs.h"
#include "vdog_fixture_baseline.h"
#include "vdog_board.h"
#include "vdog_capture.h"
#include "vdog_catalog.h"
#include "vdog_clock.h"
#include "vdog_finalizer.h"
#include "vdog_settings.h"
#include "vdog_hash.h"
#include "vdog_mem.h"
#include "vdog_pruner.h"
#include "vdog_salvage.h"
#include "vdog_sd.h"
#include "vdog_supervisor.h"
#include "vdog_segment.h"

extern vdog_sd_t *seg_sd(void);
extern vdog_segment_t *seg_writer(void);
extern void seg_up_card(void);
extern void seg_default_cfg(vdog_segment_config_t *c);
extern uint8_t *seg_frame_buf(void);
extern void seg_mkframe(uint8_t *b, uint32_t len, uint32_t seed);
extern int seg_sha_hex(const uint8_t *data, size_t len,
                   char out[VDOG_SHA256_HEX_CHARS + 1u]);

extern int vdog_segment_cpp_smoke(void);
#ifndef ESP_PLATFORM
extern int vdog_supervisor_cpp_smoke(void);
extern int vdog_power_cpp_smoke(void);
extern int vdog_indication_cpp_smoke(void);
extern int vdog_diag_cpp_smoke(void);
#endif /* ESP_PLATFORM */

static int app1(uint32_t len, uint64_t t_us, uint8_t *cut)
{
    seg_mkframe(seg_frame_buf(), len, (uint32_t)(t_us & 0xFFu));
    return vdog_segment_append(seg_writer(), seg_frame_buf(), len, t_us, cut);
}

/* Replay the four frozen baseline JPEGs through the writer (the
 * fixture capture times, an arbitrary monotone clock base). */
static void replay_baseline(uint64_t t_base)
{
    uint32_t i;
    for (i = 0u; i < VDOG_FIX_FRAME_COUNT; ++i) {
        uint8_t cut;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
            vdog_segment_append(seg_writer(), VDOG_FIX_FRAMES[i],
                                VDOG_FIX_FRAME_SIZES[i],
                                t_base + VDOG_FIX_FRAME_T_US[i], &cut));
        TEST_ASSERT_EQUAL_UINT8(0u, cut);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
}

static void seg_path(char *out, size_t cap, const char *name)
{
    char id[VDOG_SEG_ID_CHARS + 1u];
    (void)cap;
    char dir[VDOG_SD_PATH_MAX + 1u];
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_current_id(seg_writer(), id, dir));
    strcpy(out, dir);
    strcat(out, "/");
    strcat(out, name);
}

/* ---- G — byte-exact contract ----------------------------------------------- */

void test_g_baseline_payload_index_bytes(void)
{
    static uint8_t pay[VDOG_FIX_PAYLOAD_BYTES];
    static uint8_t idx[VDOG_FIX_INDEX_BYTES];
    vdog_segment_final_t fin;
    char sha[VDOG_SHA256_HEX_CHARS + 1u];
    char path[VDOG_SD_PATH_MAX + 32u];
    int n;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    replay_baseline(5000000ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));

    seg_path(path, sizeof(path), "video.mjpg.part");
    n = ffs_read_back(path, pay, sizeof(pay));
    TEST_ASSERT_EQUAL_INT((int)VDOG_FIX_PAYLOAD_BYTES, n);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(pay, sizeof(pay), sha));
    TEST_ASSERT_EQUAL_STRING(VDOG_FIX_PAYLOAD_SHA, sha);
    TEST_ASSERT_EQUAL_STRING(sha, fin.payload_sha256);

    seg_path(path, sizeof(path), "frames.jsonl.part");
    n = ffs_read_back(path, idx, sizeof(idx));
    TEST_ASSERT_EQUAL_INT((int)VDOG_FIX_INDEX_BYTES, n);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(idx, sizeof(idx), sha));
    TEST_ASSERT_EQUAL_STRING(VDOG_FIX_INDEX_SHA, sha);
    TEST_ASSERT_EQUAL_STRING(sha, fin.index_sha256);

    /* The payload is EXACTLY the four fixture JPEGs concatenated:
     * video.mjpg bytes, no padding, no wrapper (media §2).             */
    {
        uint32_t off = 0u;
        uint32_t i;
        for (i = 0u; i < VDOG_FIX_FRAME_COUNT; ++i) {
            TEST_ASSERT_EQUAL_INT(0, memcmp(VDOG_FIX_FRAMES[i], pay + off,
                                        VDOG_FIX_FRAME_SIZES[i]));
            off += VDOG_FIX_FRAME_SIZES[i];
        }
        TEST_ASSERT_EQUAL_UINT(off, VDOG_FIX_PAYLOAD_BYTES);
    }
}

void test_g_index_line_exact(void)
{
    static uint8_t idx[VDOG_FIX_INDEX_BYTES + 1u];
    char path[VDOG_SD_PATH_MAX + 32u];
    int n;
    uint32_t i;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    replay_baseline(9000000ull);
    seg_path(path, sizeof(path), "frames.jsonl.part");
    n = ffs_read_back(path, idx, sizeof(idx) - 1);
    TEST_ASSERT_EQUAL_INT((int)VDOG_FIX_INDEX_BYTES, n);
    /* One canonical line per frame, byte-exact against the frozen
     * baseline grammar: {"v":1,"seq":N,"offset":N,"size":N,"t_us":N,
     * "crc32":"8hex"}\n — no spaces, no key drift, one \n per line.
     * Independent expectation built here from the fixture records.     */
    {
        uint8_t want[VDOG_FIX_INDEX_BYTES];
        uint32_t woff = 0u;
        uint32_t poff = 0u;
        for (i = 0u; i < VDOG_FIX_FRAME_COUNT; ++i) {
            char line[256];
            uint32_t crc = vdog_crc32_buf(VDOG_FIX_FRAMES[i], VDOG_FIX_FRAME_SIZES[i]);
            int wl = snprintf(line, sizeof(line),
                              "{\"v\":1,\"seq\":%u,\"offset\":%u,\"size\":%u,"
                              "\"t_us\":%llu,\"crc32\":\"%08x\"}\n",
                              (unsigned)i, (unsigned)poff,
                              (unsigned)VDOG_FIX_FRAME_SIZES[i],
                              (unsigned long long)VDOG_FIX_FRAME_T_US[i],
                              (unsigned)crc);
            TEST_ASSERT_TRUE(wl > 0 && woff + (uint32_t)wl <= sizeof(want));
            memcpy(want + woff, line, (size_t)wl);
            woff += (uint32_t)wl;
            poff += VDOG_FIX_FRAME_SIZES[i];
        }
        TEST_ASSERT_EQUAL_UINT(woff, VDOG_FIX_INDEX_BYTES);
        TEST_ASSERT_EQUAL_INT(0, memcmp(want, idx, VDOG_FIX_INDEX_BYTES));
    }
}

void test_g_active_json_unknown_clock_exact(void)
{
    char path[VDOG_SD_PATH_MAX + 32u];
    static uint8_t buf[2048];
    char want[2048];
    vdog_segment_config_t c;
    uint8_t cut;
    int wl;

    seg_up_card();
    seg_default_cfg(&c);
    c.capture_order_start = 52ull; /* fixture capture_order               */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    seg_mkframe(seg_frame_buf(), 400u, 0u);
    /* frame-0 t anchors start_boot_us exactly (media §2) */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_segment_append(seg_writer(), seg_frame_buf(), 400u,
                            1000000ull, &cut));
    seg_path(path, sizeof(path), "active.json");
    TEST_ASSERT_NOT_NULL(ffs_find(path));
    wl = snprintf(want, sizeof(want),
        "{\"v\":1,\"device_id\":\"0123456789abcdef0123456789abcdef\","
        "\"boot_id\":\"b8923b565f8f13e7a4938196677b17b0\","
        "\"clip_id\":\"b8923b565f8f13e7a4938196677b17b0-00000000\","
        "\"capture_order\":52,"
        "\"firmware_version\":\"0.1.0\","
        "\"hardware_revision\":\"xiao-esp32s3-sense-proto-a\","
        "\"profile\":{\"width\":64,\"height\":64,\"nominal_fps\":15,"
        "\"jpeg_quality\":40},"
        "\"clock\":{\"source\":\"unknown\",\"start_utc\":null,"
        "\"uncertainty_ms\":null},"
        "\"start_boot_us\":1000000}\n");
    TEST_ASSERT_TRUE(wl > 0 && (size_t)wl < sizeof(want));
    {
        int n = ffs_read_back(path, buf, sizeof(buf));
        TEST_ASSERT_EQUAL_INT(wl, n);
        TEST_ASSERT_EQUAL_INT(0, memcmp(want, buf, (size_t)wl));
    }
}

void test_g_active_json_phone_clock_exact(void)
{
    char path[VDOG_SD_PATH_MAX + 32u];
    static uint8_t buf[2048];
    char want[2048];
    vdog_segment_config_t c;
    uint8_t cut;
    int wl;

    seg_up_card();
    seg_default_cfg(&c);
    c.clock.source = VDOG_SEG_CLOCK_PHONE;
    strcpy(c.clock.start_utc, "2026-01-02T03:04:05.678Z");
    c.clock.has_utc = 1u;
    c.clock.uncertainty_ms = 250ull;
    c.clock.has_uncertainty = 1u;
    c.capture_order_start = 7ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    seg_mkframe(seg_frame_buf(), 400u, 0u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
        vdog_segment_append(seg_writer(), seg_frame_buf(), 400u,
                            2222222ull, &cut));
    seg_path(path, sizeof(path), "active.json");
    wl = snprintf(want, sizeof(want),
        "{\"v\":1,\"device_id\":\"0123456789abcdef0123456789abcdef\","
        "\"boot_id\":\"b8923b565f8f13e7a4938196677b17b0\","
        "\"clip_id\":\"b8923b565f8f13e7a4938196677b17b0-00000000\","
        "\"capture_order\":7,"
        "\"firmware_version\":\"0.1.0\","
        "\"hardware_revision\":\"xiao-esp32s3-sense-proto-a\","
        "\"profile\":{\"width\":64,\"height\":64,\"nominal_fps\":15,"
        "\"jpeg_quality\":40},"
        "\"clock\":{\"source\":\"phone\",\"start_utc\":\"2026-01-02T03:04:05.678Z\","
        "\"uncertainty_ms\":250},"
        "\"start_boot_us\":2222222}\n");
    TEST_ASSERT_TRUE(wl > 0 && (size_t)wl < sizeof(want));
    {
        int n = ffs_read_back(path, buf, sizeof(buf));
        TEST_ASSERT_EQUAL_INT(wl, n);
        TEST_ASSERT_EQUAL_INT(0, memcmp(want, buf, (size_t)wl));
    }
}

void test_g_no_checksums_manifest_writer(void)
{
    char path[VDOG_SD_PATH_MAX + 32u];
    unsigned i;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    replay_baseline(5000000ull);
    /* Stage 1.5 creates ONLY the clip tree: no checksums.json, no
     * manifest.json (1.6), no files outside /vdog/v1/clips other than
     * the shared prefix dirs /vdog and /vdog/v1 created by ensure.     */
    TEST_ASSERT_EQUAL_INT(0, ffs_log_path_used("/vdog/v1/clips/checksums.json"));
    TEST_ASSERT_EQUAL_INT(0, ffs_log_path_used("/vdog/v1/clips/manifest.json"));
    TEST_ASSERT_NULL(ffs_find("checksums.json"));
    TEST_ASSERT_NULL(ffs_find("manifest.json"));
    seg_path(path, sizeof(path), "checksums.json");
    TEST_ASSERT_NULL(ffs_find(path));
    for (i = 0u; i < FFS_log_n; ++i) {
        TEST_ASSERT_TRUE(FFS_log[i].path[0] == '\0' ||
                         strncmp(FFS_log[i].path, "/vdog", 5u) == 0);
    }
    /* the clip dir itself was mkdir'd EXACTLY once (no re-walk spam)    */
    {
        char dir[VDOG_SD_PATH_MAX + 1u];
        char id[VDOG_SEG_ID_CHARS + 1u];
        int hits = 0;
        int at = 0;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_current_id(seg_writer(), id, dir));
        while ((at = ffs_log_find(FFS_OP_MKDIR, dir, (unsigned)at)) >= 0) {
            hits++;
            at++;
        }
        TEST_ASSERT_EQUAL_INT(1, hits);
    }
}

/* ---- P — structural purity of the hot path --------------------------------- */

void test_p_chunking_bounded_window(void)
{
    uint8_t cut;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    /* 2000-byte frame through a 512-byte chunk ceiling: the writer must
     * never hand the driver a window bigger than the chunk (O(1)
     * memory: no whole-frame buffering anywhere).                       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(2000u, 1000000ull, &cut));
    TEST_ASSERT_TRUE(FFS_max_write_len <= 512u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(1000u, 1066667ull, &cut));
    TEST_ASSERT_TRUE(FFS_max_write_len <= 512u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
}

void test_p_zero_driver_calls_finalized(void)
{
    vdog_segment_final_t fin;
    vdog_segment_metrics_t m;
    unsigned snap[FFS_OP_COUNT];
    uint8_t cut;
    char id[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    unsigned i;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    ffs_counters_snapshot(snap);
    for (i = 0u; i < 8u; ++i) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_current_id(seg_writer(), id, dir));
        (void)vdog_segment_persisted_frames(seg_writer());
        TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FINALIZED,
                              vdog_segment_state(seg_writer()));
    }
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap)); /* read-only API  */
}

/* hook capture context */
typedef struct {
    uint64_t next;
    int fail_at;          /* Nth hook call fails (0 = never)              */
    int calls;
    uint64_t seen_start;
    int map_calls;
} hooks_t;

static hooks_t HOOKS;

static int hook_order(void *ctx, uint64_t *out)
{
    hooks_t *h = (hooks_t *)ctx;
    h->calls++;
    if (h->fail_at != 0 && h->calls == h->fail_at) {
        return -1;
    }
    *out = h->next++;
    return 0;
}

static int hook_map(void *ctx, uint64_t start_boot_us, vdog_seg_clock_t *out)
{
    hooks_t *h = (hooks_t *)ctx;
    h->map_calls++;
    h->seen_start = start_boot_us;
    out->source = VDOG_SEG_CLOCK_SNTP;
    strcpy(out->start_utc, "2026-02-03T04:05:06.789Z");
    out->has_utc = 1u;
    out->uncertainty_ms = 12ull;
    out->has_uncertainty = 1u;
    return 0;
}

void test_p_hooks_order_and_clock_map(void)
{
    vdog_segment_config_t c;
    vdog_segment_final_t fin;
    uint8_t cut;

    seg_up_card();
    seg_default_cfg(&c);
    memset(&HOOKS, 0, sizeof(HOOKS));
    HOOKS.next = 7777ull;
    c.reserve_order = hook_order;
    c.reserve_ctx = &HOOKS;
    c.map_clock = hook_map;
    c.map_clock_ctx = &HOOKS;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));

    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)HOOKS.calls); /* per SEGMENT     */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT64(7777ull, fin.capture_order);      /* hook-owned */
    TEST_ASSERT_EQUAL_UINT64(1000000ull, fin.start_boot_us);
    TEST_ASSERT_EQUAL_UINT(1u, (unsigned)HOOKS.map_calls);
    TEST_ASSERT_EQUAL_UINT64(1000000ull, HOOKS.seen_start);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOCK_SNTP, (int)fin.clock.source);
    TEST_ASSERT_EQUAL_STRING("2026-02-03T04:05:06.789Z", fin.clock.start_utc);
    TEST_ASSERT_EQUAL_UINT64(12ull, fin.clock.uncertainty_ms);
    vdog_segment_finalized_consume(seg_writer());

    /* hook failure = bounded begin refusal, seq consumed, zero I/O      */
    {
        unsigned snap[FFS_OP_COUNT];
        HOOKS.fail_at = 2; /* next call fails                             */
        ffs_counters_snapshot(snap);
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_ORDER, vdog_segment_begin(seg_writer()));
        TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
    }
}

/* [v2 L4] the 1.5 error-code block is DISJOINT from every pre-1.5 code
 * and internally distinct: a caller can switch on the number alone and
 * never conflate a writer verdict with a driver/board verdict.        */
void test_p_error_code_pairwise_distinct(void)
{
    static const int seg[] = {
        VDOG_ERR_SEG_STATE, VDOG_ERR_SEG_NO_HEADROOM, VDOG_ERR_SEG_ORDER,
        VDOG_ERR_SEG_SEQ_EXHAUSTED, VDOG_ERR_SEG_ACTIVE_PUBLISH,
        VDOG_ERR_SEG_WRITE, VDOG_ERR_SEG_SYNC, VDOG_ERR_SEG_FAULTED,
        VDOG_ERR_SEG_CONFIG, VDOG_ERR_SEG_CLOCK, VDOG_ERR_SEG_ID_EXISTS,
    };
    static const int pre[] = {
        0, VDOG_ERR_INVALID_ARG, VDOG_ERR_BUFFER_TOO_SMALL,
        VDOG_ERR_BOARD_MISSING_FIELD, VDOG_ERR_BOARD_UNSUPPORTED_TARGET,
        VDOG_ERR_BOARD_FLASH, VDOG_ERR_BOARD_PSRAM, VDOG_ERR_BOARD_PARTITIONS,
        VDOG_ERR_MEM_MISSING_FIELD, VDOG_ERR_MEM_FLASH, VDOG_ERR_MEM_PSRAM,
        VDOG_ERR_MEM_SOURCE,
        VDOG_ERR_CAPTURE_SHUTDOWN, VDOG_ERR_CAPTURE_STATE,
        VDOG_ERR_CAPTURE_PINMAP, VDOG_ERR_CAPTURE_EMPTY, VDOG_ERR_SENSOR_REJECT,
        VDOG_ERR_CAMERA_OWNED,
        VDOG_ERR_SD_STATE, VDOG_ERR_SD_NOT_QUALIFIED, VDOG_ERR_SD_HANDLE,
        VDOG_ERR_SD_PINMAP, VDOG_ERR_SD_RANGE, VDOG_ERR_SD_CAPACITY,
        VDOG_ERR_SD_NO_CARD, VDOG_ERR_SD_UNSUPPORTED, VDOG_ERR_SD_CORRUPT,
        VDOG_ERR_SD_READ_ONLY, VDOG_ERR_SD_IO, VDOG_ERR_SD_STALL,
        VDOG_ERR_SD_OUT_OF_SPACE, VDOG_ERR_SD_NOT_FOUND, VDOG_ERR_SD_EXISTS,
        VDOG_ERR_SD_DENIED, VDOG_ERR_SD_LOCK, VDOG_ERR_SD_WRITE_UNKNOWN,
        VDOG_ERR_DRIVER, VDOG_ERR_SD_NO_ENTRY,
    };
    /* Stage 1.6 [M1]: the finalizer + catalog block lives in its OWN
     * reserved range -100..-119 and is pairwise distinct from every code
     * that landed before it (and from each other).                        */
    static const int fin[] = {
        VDOG_ERR_FIN_NO_DIR, VDOG_ERR_FIN_PRECHECK, VDOG_ERR_FIN_TOO_LONG,
        VDOG_ERR_FIN_REPUBLISH_MISMATCH, VDOG_ERR_FIN_STATE,
    };
    static const int cat[] = {
        VDOG_ERR_CAT_LINE_TOO_LONG, VDOG_ERR_CAT_CRC,
        VDOG_ERR_CAT_CURSOR_EXPIRED, VDOG_ERR_CAT_FULL,
        VDOG_ERR_CAT_SCAN_INCOMPLETE, /* [R2-3] the seed scan gave up        */
    };
    /* [S1.7] the salvage block claims its OWN reserved range -120..-129 and
     * must stay pairwise distinct from every code that landed before it.  */
    static const int salv[] = {
        VDOG_ERR_SALVAGE_BUDGET, VDOG_ERR_SALVAGE_NO_PREFIX,
        VDOG_ERR_SALVAGE_BAD_HEADER, VDOG_ERR_SALVAGE_FRAME,
        VDOG_ERR_SALVAGE_INDEX, VDOG_ERR_SALVAGE_QUARANTINE_FULL,
        VDOG_ERR_SALVAGE_NO_SPACE, VDOG_ERR_SALVAGE_PUBLISH,
        VDOG_ERR_SALVAGE_JOURNAL, VDOG_ERR_SALVAGE_NOT_READY,
    };
    /* [S1.8A] the storage-policy block claims its OWN reserved range
     * -140..-157 and must stay pairwise distinct from every code that
     * landed before it, INCLUDING -130 VDOG_ERR_SALVAGE_DEFER_FULL, so it
     * is proven distinct from the whole prior set and not merely from its
     * neighbour [H2]. */
    static const int pru[] = {
        VDOG_ERR_PRUNER_STATE, VDOG_ERR_PRUNER_RANGE,
        VDOG_ERR_PRUNER_NO_CAPACITY, VDOG_ERR_PRUNER_BUDGET,
        VDOG_ERR_PRUNER_NO_EVICTABLE, VDOG_ERR_PRUNER_TOMBSTONE,
        VDOG_ERR_PRUNER_DELETE, VDOG_ERR_PRUNER_QUOTA,
        VDOG_ERR_PRUNER_PRESSURE, VDOG_ERR_PRUNER_LEASE_LIMIT,
        VDOG_ERR_PRUNER_GONE, VDOG_ERR_PRUNER_PROTECTED,
        VDOG_ERR_PRUNER_CARD, VDOG_ERR_PRUNER_LEASE_EXPIRED,
        VDOG_ERR_PRUNER_CONFLICT, VDOG_ERR_PRUNER_NOT_FOUND,
        VDOG_ERR_PRUNER_BUSY, /* [R4-F1] the writer's door          */
        VDOG_ERR_PRUNER_CAPACITY, /* [R6-#2] the third instance    */
    };
    /* [S1.9] the clock block claims its OWN reserved range -158..-159
     * (docs/plans/1.9-assignment.md §8.2): EXACTLY two codes, UNKNOWN is
     * NOT one of them (it is the successful absent-pair answer), and a
     * domain violation is VDOG_ERR_INVALID_ARG. It must stay pairwise
     * distinct from every code that landed before it.                    */
    static const int clk[] = {
        VDOG_ERR_CLOCK_FMT, /* -158 UTC not canonical / not derivable    */
        VDOG_ERR_CLOCK_JUMP, /* -159 the monotonic floor was violated     */
    };
    /* [S1.9] the settings block claims its OWN reserved range -160..-169
     * (docs/plans/1.9-assignment.md §8.4): EIGHT codes, -160 and -169
     * stay reserved-unused, and a half vtable is VDOG_ERR_INVALID_ARG,
     * never -164 (V2-H5). It must stay pairwise distinct from every
     * code that landed before it, the clock pair included.                */
    static const int stg[] = {
        VDOG_ERR_SETTINGS_DAMAGE, /* -161 record illegible past repair   */
        VDOG_ERR_SETTINGS_NOT_LOADED, /* -162 face asked before load     */
        VDOG_ERR_SETTINGS_BACKEND, /* -163 a backend op refused          */
        VDOG_ERR_SETTINGS_UNSUPPORTED, /* -164 sv ahead of this build    */
        VDOG_ERR_SETTINGS_MIGRATION, /* -165 v0->v1 migration refused    */
        VDOG_ERR_SETTINGS_FULL, /* -166 the backend says no room          */
        VDOG_ERR_SETTINGS_CONFLICT, /* -167 CAS saw a newer revision     */
        VDOG_ERR_SETTINGS_RANGE, /* -168 a figure left its contract bound */
    };
    /* [S1.10] the supervisor block claims its OWN reserved range
     * -170..-177 (docs/plans/1.10-assignment.md Sec. 8): EXACTLY eight
     * codes, distinct from every code that landed before it, and -160 /
     * -169 stay reserved-unused.                                          */
    static const int sup[] = {
        VDOG_ERR_SUP_STATE,      /* -170 */
        VDOG_ERR_SUP_CONFIG,     /* -171 */
        VDOG_ERR_SUP_INIT,       /* -172 */
        VDOG_ERR_SUP_POWER,      /* -173 */
        VDOG_ERR_SUP_INDICATION, /* -174 */
        VDOG_ERR_SUP_DIAG,       /* -175 */
        VDOG_ERR_SUP_BOOT_ID,    /* -176 */
        VDOG_ERR_SUP_RADIO,      /* -177 */
    };
    static const int owed = VDOG_ERR_SALVAGE_DEFER_FULL; /* -130, listed    */
    const size_t ns = sizeof(seg) / sizeof(seg[0]);
    const size_t np = sizeof(pre) / sizeof(pre[0]);
    const size_t nf = sizeof(fin) / sizeof(fin[0]);
    const size_t nc = sizeof(cat) / sizeof(cat[0]);
    const size_t nv = sizeof(salv) / sizeof(salv[0]);
    const size_t npr = sizeof(pru) / sizeof(pru[0]);
    const size_t nk = sizeof(clk) / sizeof(clk[0]);
    const size_t nst = sizeof(stg) / sizeof(stg[0]);
    const size_t nsup = sizeof(sup) / sizeof(sup[0]);
    size_t i, j, k;

    TEST_ASSERT_EQUAL_UINT(11u, (unsigned)ns); /* -84..-94, drops -95..-97 */
    TEST_ASSERT_EQUAL_UINT(5u, (unsigned)nf);
    TEST_ASSERT_EQUAL_UINT(5u, (unsigned)nc);
    TEST_ASSERT_EQUAL_UINT(10u, (unsigned)nv); /* the ten codes in use       */
    TEST_ASSERT_EQUAL_UINT(18u, (unsigned)npr); /* -140..-157, all eighteen  */
    TEST_ASSERT_EQUAL_UINT(2u, (unsigned)nk); /* -158/-159, and ONLY those  */
    for (i = 0u; i < ns; ++i) {
        TEST_ASSERT_TRUE(seg[i] <= -84);
        TEST_ASSERT_TRUE(seg[i] >= -97);
        for (j = i + 1u; j < ns; ++j) {
            TEST_ASSERT_NOT_EQUAL(seg[i], seg[j]);
        }
        for (j = 0u; j < np; ++j) {
            TEST_ASSERT_NOT_EQUAL(seg[i], pre[j]);
        }
    }
    for (i = 0u; i < nf; ++i) {
        TEST_ASSERT_TRUE(fin[i] <= -100);
        TEST_ASSERT_TRUE(fin[i] >= -119);
        for (j = i + 1u; j < nf; ++j) {
            TEST_ASSERT_NOT_EQUAL(fin[i], fin[j]);
        }
        for (j = 0u; j < nc; ++j) {
            TEST_ASSERT_NOT_EQUAL(fin[i], cat[j]); /* the two new blocks
                                                    * never collide         */
        }
        for (j = 0u; j < ns; ++j) {
            TEST_ASSERT_NOT_EQUAL(fin[i], seg[j]);
        }
        for (j = 0u; j < np; ++j) {
            TEST_ASSERT_NOT_EQUAL(fin[i], pre[j]);
        }
    }
    for (i = 0u; i < nc; ++i) {
        TEST_ASSERT_TRUE(cat[i] <= -100);
        TEST_ASSERT_TRUE(cat[i] >= -119);
        for (j = i + 1u; j < nc; ++j) {
            TEST_ASSERT_NOT_EQUAL(cat[i], cat[j]);
        }
        for (j = 0u; j < np; ++j) {
            TEST_ASSERT_NOT_EQUAL(cat[i], pre[j]);
        }
    }
    for (i = 0u; i < nv; ++i) {
        TEST_ASSERT_TRUE(salv[i] <= -120);
        TEST_ASSERT_TRUE(salv[i] >= -129);
        for (j = i + 1u; j < nv; ++j) {
            TEST_ASSERT_NOT_EQUAL(salv[i], salv[j]);
        }
        for (j = 0u; j < nc; ++j) {
            TEST_ASSERT_NOT_EQUAL(salv[i], cat[j]);
        }
        for (j = 0u; j < nf; ++j) {
            TEST_ASSERT_NOT_EQUAL(salv[i], fin[j]);
        }
        for (j = 0u; j < ns; ++j) {
            TEST_ASSERT_NOT_EQUAL(salv[i], seg[j]);
        }
        for (j = 0u; j < np; ++j) {
            TEST_ASSERT_NOT_EQUAL(salv[i], pre[j]);
        }
    }
    for (i = 0u; i < npr; ++i) {
        TEST_ASSERT_TRUE(pru[i] <= -140);
        TEST_ASSERT_TRUE(pru[i] >= -157);
        for (j = i + 1u; j < npr; ++j) {
            TEST_ASSERT_NOT_EQUAL(pru[i], pru[j]);
        }
        TEST_ASSERT_NOT_EQUAL(owed, pru[i]); /* -130 stays unclaimed here   */
        for (j = 0u; j < nv; ++j) {
            TEST_ASSERT_NOT_EQUAL(pru[i], salv[j]);
        }
        for (j = 0u; j < nc; ++j) {
            TEST_ASSERT_NOT_EQUAL(pru[i], cat[j]);
        }
        for (j = 0u; j < nf; ++j) {
            TEST_ASSERT_NOT_EQUAL(pru[i], fin[j]);
        }
        for (j = 0u; j < ns; ++j) {
            TEST_ASSERT_NOT_EQUAL(pru[i], seg[j]);
        }
        for (j = 0u; j < np; ++j) {
            TEST_ASSERT_NOT_EQUAL(pru[i], pre[j]);
        }
    }
    /* [S1.9] the clock block: exactly the two codes of §8.2, inside its
     * own one-code-wide range on each side, and distinct from EVERY
     * code that landed before it (the whole prior set is re-proven, the
     * rule vdog_pruner.h:46-49 itself records).                          */
    for (i = 0u; i < nk; ++i) {
        TEST_ASSERT_TRUE(clk[i] <= -158);
        TEST_ASSERT_TRUE(clk[i] >= -159);
        for (j = i + 1u; j < nk; ++j) {
            TEST_ASSERT_NOT_EQUAL(clk[i], clk[j]);
        }
        TEST_ASSERT_NOT_EQUAL(owed, clk[i]); /* -130 stays unclaimed here   */
        for (j = 0u; j < npr; ++j) {
            TEST_ASSERT_NOT_EQUAL(clk[i], pru[j]);
        }
        for (j = 0u; j < nv; ++j) {
            TEST_ASSERT_NOT_EQUAL(clk[i], salv[j]);
        }
        for (j = 0u; j < nc; ++j) {
            TEST_ASSERT_NOT_EQUAL(clk[i], cat[j]);
        }
        for (j = 0u; j < nf; ++j) {
            TEST_ASSERT_NOT_EQUAL(clk[i], fin[j]);
        }
        for (j = 0u; j < ns; ++j) {
            TEST_ASSERT_NOT_EQUAL(clk[i], seg[j]);
        }
        for (j = 0u; j < np; ++j) {
            TEST_ASSERT_NOT_EQUAL(clk[i], pre[j]);
        }
    }
    /* [S1.9] the settings block: exactly the eight codes of §8.4, inside
     * its own reserved range on each side, and distinct from EVERY code
     * that landed before it - the clock pair included.                     */
    for (i = 0u; i < nst; ++i) {
        TEST_ASSERT_TRUE(stg[i] <= -161);
        TEST_ASSERT_TRUE(stg[i] >= -168);
        for (j = i + 1u; j < nst; ++j) {
            TEST_ASSERT_NOT_EQUAL(stg[i], stg[j]);
        }
        TEST_ASSERT_NOT_EQUAL(owed, stg[i]); /* -130 stays unclaimed here   */
        for (j = 0u; j < nk; ++j) {
            TEST_ASSERT_NOT_EQUAL(stg[i], clk[j]);
        }
        for (j = 0u; j < npr; ++j) {
            TEST_ASSERT_NOT_EQUAL(stg[i], pru[j]);
        }
        for (j = 0u; j < nv; ++j) {
            TEST_ASSERT_NOT_EQUAL(stg[i], salv[j]);
        }
        for (j = 0u; j < nc; ++j) {
            TEST_ASSERT_NOT_EQUAL(stg[i], cat[j]);
        }
        for (j = 0u; j < nf; ++j) {
            TEST_ASSERT_NOT_EQUAL(stg[i], fin[j]);
        }
        for (j = 0u; j < ns; ++j) {
            TEST_ASSERT_NOT_EQUAL(stg[i], seg[j]);
        }
        for (j = 0u; j < np; ++j) {
            TEST_ASSERT_NOT_EQUAL(stg[i], pre[j]);
        }
    }
    /* [S1.10] the supervisor block: exactly eight codes, inside its
     * own reserved range, distinct from EVERY prior block.                  */
    TEST_ASSERT_EQUAL_UINT(8u, (unsigned)nsup);
    for (i = 0u; i < nsup; ++i) {
        TEST_ASSERT_TRUE(sup[i] <= -170);
        TEST_ASSERT_TRUE(sup[i] >= -177);
        for (j = i + 1u; j < nsup; ++j) {
            TEST_ASSERT_NOT_EQUAL(sup[i], sup[j]);
        }
        TEST_ASSERT_NOT_EQUAL(-160, sup[i]);
        TEST_ASSERT_NOT_EQUAL(-169, sup[i]);
        TEST_ASSERT_NOT_EQUAL(owed, sup[i]);
        for (j = 0u; j < nst; ++j) {
            TEST_ASSERT_NOT_EQUAL(sup[i], stg[j]);
        }
        for (j = 0u; j < nk; ++j) {
            TEST_ASSERT_NOT_EQUAL(sup[i], clk[j]);
        }
        for (j = 0u; j < npr; ++j) {
            TEST_ASSERT_NOT_EQUAL(sup[i], pru[j]);
        }
        for (j = 0u; j < nv; ++j) {
            TEST_ASSERT_NOT_EQUAL(sup[i], salv[j]);
        }
        for (j = 0u; j < nc; ++j) {
            TEST_ASSERT_NOT_EQUAL(sup[i], cat[j]);
        }
        for (j = 0u; j < nf; ++j) {
            TEST_ASSERT_NOT_EQUAL(sup[i], fin[j]);
        }
        for (j = 0u; j < ns; ++j) {
            TEST_ASSERT_NOT_EQUAL(sup[i], seg[j]);
        }
        for (j = 0u; j < np; ++j) {
            TEST_ASSERT_NOT_EQUAL(sup[i], pre[j]);
        }
    }
    TEST_ASSERT_EQUAL_INT(-170, VDOG_ERR_SUP_STATE);
    TEST_ASSERT_EQUAL_INT(-171, VDOG_ERR_SUP_CONFIG);
    TEST_ASSERT_EQUAL_INT(-172, VDOG_ERR_SUP_INIT);
    TEST_ASSERT_EQUAL_INT(-173, VDOG_ERR_SUP_POWER);
    TEST_ASSERT_EQUAL_INT(-174, VDOG_ERR_SUP_INDICATION);
    TEST_ASSERT_EQUAL_INT(-175, VDOG_ERR_SUP_DIAG);
    TEST_ASSERT_EQUAL_INT(-176, VDOG_ERR_SUP_BOOT_ID);
    TEST_ASSERT_EQUAL_INT(-177, VDOG_ERR_SUP_RADIO);
    /* the reserved gap -131..-139 stays unclaimed: a later stage must ask
     * for it, not quietly take it                                           */
    for (i = 0u; i < npr; ++i) {
        for (k = 131u; k <= 139u; ++k) {
            TEST_ASSERT_NOT_EQUAL((int)(-(int)k), pru[i]);
        }
    }
    /* the frozen spellings of the [S1.7] block (the operator runbook maps
     * these codes; a renumber is a contract break)                         */
    TEST_ASSERT_EQUAL_INT(-120, VDOG_ERR_SALVAGE_BUDGET);
    TEST_ASSERT_EQUAL_INT(-121, VDOG_ERR_SALVAGE_NO_PREFIX);
    TEST_ASSERT_EQUAL_INT(-122, VDOG_ERR_SALVAGE_BAD_HEADER);
    TEST_ASSERT_EQUAL_INT(-123, VDOG_ERR_SALVAGE_FRAME);
    TEST_ASSERT_EQUAL_INT(-124, VDOG_ERR_SALVAGE_INDEX);
    TEST_ASSERT_EQUAL_INT(-125, VDOG_ERR_SALVAGE_QUARANTINE_FULL);
    TEST_ASSERT_EQUAL_INT(-126, VDOG_ERR_SALVAGE_NO_SPACE);
    TEST_ASSERT_EQUAL_INT(-127, VDOG_ERR_SALVAGE_PUBLISH);
    TEST_ASSERT_EQUAL_INT(-128, VDOG_ERR_SALVAGE_JOURNAL);
    TEST_ASSERT_EQUAL_INT(-129, VDOG_ERR_SALVAGE_NOT_READY);
    TEST_ASSERT_EQUAL_INT(-130, VDOG_ERR_SALVAGE_DEFER_FULL);
    /* the frozen spellings of the [S1.8A] block: the operator runbook and
     * the Stage 2 status route map these numbers, a renumber is a break    */
    TEST_ASSERT_EQUAL_INT(-140, VDOG_ERR_PRUNER_STATE);
    TEST_ASSERT_EQUAL_INT(-141, VDOG_ERR_PRUNER_RANGE);
    TEST_ASSERT_EQUAL_INT(-142, VDOG_ERR_PRUNER_NO_CAPACITY);
    TEST_ASSERT_EQUAL_INT(-143, VDOG_ERR_PRUNER_BUDGET);
    TEST_ASSERT_EQUAL_INT(-144, VDOG_ERR_PRUNER_NO_EVICTABLE);
    TEST_ASSERT_EQUAL_INT(-145, VDOG_ERR_PRUNER_TOMBSTONE);
    TEST_ASSERT_EQUAL_INT(-146, VDOG_ERR_PRUNER_DELETE);
    TEST_ASSERT_EQUAL_INT(-147, VDOG_ERR_PRUNER_QUOTA);
    TEST_ASSERT_EQUAL_INT(-148, VDOG_ERR_PRUNER_PRESSURE);
    TEST_ASSERT_EQUAL_INT(-149, VDOG_ERR_PRUNER_LEASE_LIMIT);
    TEST_ASSERT_EQUAL_INT(-150, VDOG_ERR_PRUNER_GONE);
    TEST_ASSERT_EQUAL_INT(-151, VDOG_ERR_PRUNER_PROTECTED);
    TEST_ASSERT_EQUAL_INT(-152, VDOG_ERR_PRUNER_CARD);
    TEST_ASSERT_EQUAL_INT(-153, VDOG_ERR_PRUNER_LEASE_EXPIRED);
    TEST_ASSERT_EQUAL_INT(-154, VDOG_ERR_PRUNER_CONFLICT);
    TEST_ASSERT_EQUAL_INT(-155, VDOG_ERR_PRUNER_NOT_FOUND);
    TEST_ASSERT_EQUAL_INT(-156, VDOG_ERR_PRUNER_BUSY);
    TEST_ASSERT_EQUAL_INT(-157, VDOG_ERR_PRUNER_CAPACITY); /* [R6-#2]: a
                                                             * distinct verdict
                                                             * from BUSY, whose
                                                             * caller must give
                                                             * an instance back
                                                             * before it asks
                                                             * again          */
    /* the frozen spellings of the [M1] block (a renumber is a contract
     * break: the backend maps these codes)                                 */
    TEST_ASSERT_EQUAL_INT(-100, VDOG_ERR_FIN_NO_DIR);
    TEST_ASSERT_EQUAL_INT(-101, VDOG_ERR_FIN_PRECHECK);
    TEST_ASSERT_EQUAL_INT(-102, VDOG_ERR_FIN_TOO_LONG);
    TEST_ASSERT_EQUAL_INT(-103, VDOG_ERR_FIN_REPUBLISH_MISMATCH);
    TEST_ASSERT_EQUAL_INT(-104, VDOG_ERR_FIN_STATE);
    TEST_ASSERT_EQUAL_INT(-110, VDOG_ERR_CAT_LINE_TOO_LONG);
    TEST_ASSERT_EQUAL_INT(-111, VDOG_ERR_CAT_CRC);
    TEST_ASSERT_EQUAL_INT(-112, VDOG_ERR_CAT_CURSOR_EXPIRED);
    TEST_ASSERT_EQUAL_INT(-113, VDOG_ERR_CAT_FULL);
    /* nothing in the reserved gap -98..-99 is claimed (future blocks)      */
    for (i = 0u; i < nf; ++i) {
        for (k = 98u; k <= 99u; ++k) {
            TEST_ASSERT_NOT_EQUAL((int)(-(int)k), fin[i]);
        }
    }
    for (i = 0u; i < nc; ++i) {
        for (k = 98u; k <= 99u; ++k) {
            TEST_ASSERT_NOT_EQUAL((int)(-(int)k), cat[i]);
        }
    }
    /* and the 1.6 headers are visible to THIS TU (the block is public API) */
    TEST_ASSERT_TRUE(VDOG_ERR_CAT_FULL < -99);
    /* the frozen spellings of the [S1.9] clock block (§8.2): the operator
     * runbook and the later status route map these two numbers, so a
     * renumber is a contract break. The range guards above already prove
     * the block claims NOTHING else in -131..-157.                        */
    TEST_ASSERT_EQUAL_INT(-158, VDOG_ERR_CLOCK_FMT);
    TEST_ASSERT_EQUAL_INT(-159, VDOG_ERR_CLOCK_JUMP);
}

void test_segment_cpp_smoke(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_segment_cpp_smoke());
}

#ifndef ESP_PLATFORM
void test_sup_cpp_smoke(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_supervisor_cpp_smoke());
}

void test_pow_cpp_smoke(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_power_cpp_smoke());
}

void test_ind_cpp_smoke(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_indication_cpp_smoke());
}

void test_diag_cpp_smoke(void)
{
    TEST_ASSERT_EQUAL_INT(0, vdog_diag_cpp_smoke());
}
#endif /* ESP_PLATFORM */
