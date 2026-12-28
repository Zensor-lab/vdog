/*
 * Stage 1.13 WP-1: cross-module portable regression suite.
 * One fake_fs tree through capture -> segment -> finalizer/catalog drain,
 * power-loss salvage, settings/clock joins, pruner eviction, and the
 * recorder pump wired to the real drain / pruner doors. Host-only:
 * the whole body is #ifndef ESP_PLATFORM, and registration lives in
 * test_vdog_segment.c (SEG_HOST_E2E_TEST_LIST, empty under
 * ESP_PLATFORM). No production code is edited.
 */
#ifndef ESP_PLATFORM

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "fake_fs.h"
#include "fake_recorder.h"
#include "fake_settings_backend.h"
#include "fake_supervisor_hooks.h"
#include "vdog_capture.h"
#include "vdog_catalog.h"
#include "vdog_clock.h"
#include "vdog_finalizer.h"
#include "vdog_hash.h"
#include "vdog_pruner.h"
#include "vdog_pub_fixture.h"
#include "vdog_recorder.h"
#include "vdog_salvage.h"
#include "vdog_sd.h"
#include "vdog_segment.h"
#include "vdog_sensor.h"
#include "vdog_settings.h"
#include "vdog_supervisor.h"

#define E2E_FW "0.1.0"
#define E2E_HW "xiao-esp32s3-sense-proto-a"
#define E2E_TOTAL_640 (640ull * 1024ull * 1024ull)

extern void seg_default_cfg(vdog_segment_config_t *c);
extern vdog_sd_t *seg_sd(void);
extern vdog_segment_t *seg_writer(void);
extern uint8_t *seg_frame_buf(void);
extern void seg_mkframe(uint8_t *b, uint32_t len, uint32_t seed);
extern int seg_sha_hex(const uint8_t *data, size_t len,
                       char out[VDOG_SHA256_HEX_CHARS + 1u]);

static void e2e_write_frames(uint32_t frames, uint32_t base_len,
                             uint64_t t0)
{
    uint32_t i;
    for (i = 0u; i < frames; ++i) {
        uint8_t cut = 9u;
        seg_mkframe(seg_frame_buf(), base_len + i * 11u, i + 1u);
        TEST_ASSERT_EQUAL_INT(
            VDOG_OK,
            vdog_segment_append(seg_writer(), seg_frame_buf(),
                                base_len + i * 11u, t0 + (uint64_t)i * 66667ull,
                                &cut));
        TEST_ASSERT_EQUAL_UINT8(0u, cut);
    }
}

static void e2e_close_drain(vdog_catalog_t *cat,
                            vdog_segment_final_t *out_final)
{
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_close(seg_writer(),
                                                      VDOG_SEG_CLOSE_DURATION));
    if (out_final != NULL) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_finalized(seg_writer(), out_final));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_drain(seg_writer(), seg_sd(), cat,
                                             E2E_FW, E2E_HW, 0ull, 16u, 3u));
}

static void e2e_clip_path(char *out, size_t cap, const char *clip_dir,
                          const char *name)
{
    TEST_ASSERT_TRUE(strlen(clip_dir) + 1u + strlen(name) + 1u <= cap);
    strcpy(out, clip_dir);
    strcat(out, "/");
    strcat(out, name);
}

static int e2e_read_clip(const char *clip_dir, const char *name, uint8_t *out,
                         uint32_t cap)
{
    char path[VDOG_SD_PATH_MAX + 32u];
    e2e_clip_path(path, sizeof(path), clip_dir, name);
    return ffs_read_back(path, out, cap);
}

static unsigned e2e_clip_exists(const char *clip_dir, const char *name)
{
    char path[VDOG_SD_PATH_MAX + 32u];
    e2e_clip_path(path, sizeof(path), clip_dir, name);
    return (ffs_find(path) != NULL) ? 1u : 0u;
}

static uint32_t e2e_journal_lines(void)
{
    char text[4096];
    uint32_t len = pub_journal_read(text, sizeof(text));
    uint32_t i, lines = 0u;
    for (i = 0u; i < len; ++i) {
        if (text[i] == '\n') lines++;
    }
    return lines;
}

static int e2e_journal_has(const char *needle)
{
    char text[4096];
    uint32_t len = pub_journal_read(text, sizeof(text));
    if (len == 0u) return 0;
    TEST_ASSERT_TRUE(len < sizeof(text)); /* pub_journal_read NUL-terminates */
    return (strstr(text, needle) != NULL) ? 1 : 0;
}

static void e2e_assert_manifest_contains(const vdog_segment_final_t *f,
                                         const char *needle)
{
    static uint8_t buf[2048];
    int n = e2e_read_clip(f->clip_dir, "manifest.json", buf, sizeof(buf));
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_TRUE(n < (int)sizeof(buf));
    buf[n] = '\0';
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr((char *)buf, needle), needle);
}

static uint64_t e2e_pool(uint64_t total)
{
    return (17ull * (total / 20ull)) + ((17ull * (total % 20ull)) / 20ull);
}

/* Frame-ownership baseline: capture holds nothing, recorder has
 * nothing in flight, and the joint accounting invariant holds. */
static void e2e_assert_clean_ownership(vdog_capture_t *cap,
                                      vdog_recorder_t *rec)
{
    vdog_capture_metrics_t cm;
    vdog_segment_metrics_t sm;
    vdog_rec_telemetry_t tel;
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_consumer_held(cap));
    if (rec != NULL) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_rec_snapshot(rec, &tel));
        TEST_ASSERT_EQUAL_UINT64(0ull, tel.in_flight);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_metrics(cap, &cm));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &sm));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_rec_check_invariants(&cm, &sm, &tel));
    }
}

static void e2e_up_pruner(vdog_catalog_t *cat)
{
    ffs_reset();
    FFS_sec_per_clus = 8u;
    seg_up_card_mode(PUB_ROOT_PREFIX);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1/clips"));
    memset(cat, 0, sizeof(*cat));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_init(cat, seg_sd(), PUB_ROOT_PREFIX));
}

/* E2E pruners are static in this TU, so pru_case_teardown() (which only
 * knows the pruner TU's pool) cannot retire them. Register the live one
 * here and retire it unconditionally from tearDown(). */
static vdog_pruner_t *e2e_live_pruner;

static void e2e_init_pruner(vdog_pruner_t *p, vdog_catalog_t *cat)
{
    vdog_pruner_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.protected_max_bytes = 64ull * 1024ull * 1024ull;
    memset(p, 0, sizeof(*p));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_init(p, seg_sd(), cat, &cfg));
    e2e_live_pruner = p;
}

static void e2e_deinit_pruner(vdog_pruner_t *p)
{
    (void)vdog_pruner_set_active(p, NULL, 999ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_deinit(p));
    if (e2e_live_pruner == p) e2e_live_pruner = NULL;
}

/* Called unconditionally from tearDown() (test_vdog_segment.c). Best
 * effort only: never asserts, so a failing case still hands the seat
 * back instead of poisoning the next case. */
void e2e_case_teardown(void)
{
    if (e2e_live_pruner != NULL) {
        (void)vdog_pruner_set_active(e2e_live_pruner, NULL, 999ull);
        (void)vdog_pruner_deinit(e2e_live_pruner);
        e2e_live_pruner = NULL;
    }
}

static uint64_t e2e_need(void) { return 2ull * vdog_pruner_bundle_max_bytes(4096u); }

static void e2e_pose_model_headroom(vdog_pruner_t *p, uint64_t want)
{
    vdog_pruner_status_t st;
    FFS_capacity_model = 1u;
    FFS_capacity_lie = 0u;
    FFS_capacity_fail = 0;
    FFS_capacity_total = E2E_TOTAL_640;
    FFS_base_used_bytes = 0ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_eval(p, &st));
    TEST_ASSERT_EQUAL_UINT8(1u, st.accounting_valid);
    TEST_ASSERT_TRUE(e2e_pool(E2E_TOTAL_640) > want + st.allocated_bytes);
    FFS_base_used_bytes = e2e_pool(E2E_TOTAL_640) - want - st.allocated_bytes;
}

static void e2e_pose_static_headroom(uint64_t want)
{
    FFS_capacity_model = 0u;
    ffs_set_capacity(E2E_TOTAL_640, (E2E_TOTAL_640 - e2e_pool(E2E_TOTAL_640)) + want);
}

static void e2e_write_one_clip(vdog_catalog_t *cat,
                               vdog_segment_final_t *out)
{
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    e2e_write_frames(2u, 400u, 1000000ull);
    e2e_close_drain(cat, out);
}

/* X-01: real capture (fake driver, 640x480 JPEGs) -> segment ->
 * catalog_drain on one tree. JPEG SOF, capture config, segment config,
 * index rows, manifest profile and catalog entry must all agree. */
void test_e2e_x01_one_tree_capture_segment_drain_agrees(void)
{
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_catalog_entry_t entries[4];
    vdog_catalog_page_info_t pi;
    vdog_capture_t cap;
    vdog_sensor_config_t sensor;
    vdog_segment_config_t cfg;
    uint16_t cw = 0u, ch = 0u, cfps = 0u;
    static uint8_t video[2048];
    uint8_t idxbuf[1024];
    int vlen, ilen;
    uint32_t lines = 0u;
    int i;
    pub_up_root(&cat);
    fr_driver_reset();
    fr_state_reset();
    memset(&sensor, 0, sizeof(sensor));
    sensor.profile = VDOG_SENSOR_PROFILE_VGA;
    sensor.expected_kind = VDOG_SENSOR_KIND_OV5640;
    sensor.nominal_fps = 15u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_init(&cap, &FR_DRIVER, &FR_DRV, &sensor, 1u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_start(&cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_get_config(&cap, &cw, &ch, &cfps));
    TEST_ASSERT_EQUAL_UINT32(640u, cw);
    TEST_ASSERT_EQUAL_UINT32(480u, ch);
    TEST_ASSERT_EQUAL_UINT32(15u, cfps);
    seg_default_cfg(&cfg);
    cfg.width = 640u;
    cfg.height = 480u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    for (i = 0; i < 3; ++i) {
        vdog_capture_frame_t frame;
        uint8_t cut = 9u;
        fr_feed_valid(1000000ull + (uint64_t)i * 66667ull);
        TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED, vdog_capture_step(&cap));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_pop(&cap, &frame));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_append(seg_writer(), frame.data,
                                                  frame.len, frame.t_us, &cut));
        TEST_ASSERT_EQUAL_UINT8(0u, cut);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_release(&cap, &frame));
    }
    TEST_ASSERT_EQUAL_UINT8(0u, vdog_capture_consumer_held(&cap));
    e2e_close_drain(&cat, &f);
    TEST_ASSERT_EQUAL_UINT32(3u, f.frame_count);
    TEST_ASSERT_EQUAL_UINT64(114ull, f.payload_bytes); /* 3 x 38-byte JPEGs */
    TEST_ASSERT_EQUAL_UINT32(640u, f.width);
    TEST_ASSERT_EQUAL_UINT32(480u, f.height);
    TEST_ASSERT_EQUAL_UINT32(15u, f.nominal_fps);
    TEST_ASSERT_EQUAL_UINT(1u, e2e_clip_exists(f.clip_dir, "manifest.json"));
    TEST_ASSERT_EQUAL_UINT(1u, e2e_clip_exists(f.clip_dir, "frames.jsonl"));
    TEST_ASSERT_EQUAL_UINT(1u, e2e_clip_exists(f.clip_dir, "video.mjpg"));
    TEST_ASSERT_EQUAL_UINT(0u, e2e_clip_exists(f.clip_dir, "video.mjpg.part"));
    TEST_ASSERT_EQUAL_UINT(0u, e2e_clip_exists(f.clip_dir, "active.json"));
    /* JPEG SOF of the first stored frame agrees with the profile. */
    vlen = e2e_read_clip(f.clip_dir, "video.mjpg", video, sizeof(video));
    TEST_ASSERT_TRUE(vlen >= 0);
    TEST_ASSERT_EQUAL_INT(114, vlen);
    /* SOF0: height at bytes 7-8, width at bytes 9-10. */
    TEST_ASSERT_EQUAL_UINT16(0x01e0u, (uint16_t)((video[7] << 8) | video[8]));
    TEST_ASSERT_EQUAL_UINT16(0x0280u, (uint16_t)((video[9] << 8) | video[10]));
    /* Index rows: exactly three, each 38 bytes. */
    ilen = e2e_read_clip(f.clip_dir, "frames.jsonl", idxbuf, sizeof(idxbuf));
    TEST_ASSERT_TRUE(ilen > 0);
    TEST_ASSERT_TRUE(ilen < (int)sizeof(idxbuf));
    idxbuf[ilen] = '\0';
    for (i = 0; i < ilen; ++i) if (idxbuf[i] == '\n') lines++;
    TEST_ASSERT_EQUAL_UINT32(3u, lines);
    TEST_ASSERT_NOT_NULL(strstr((char *)idxbuf, "\"size\":38"));
    memset(entries, 0, sizeof(entries));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 4u, entries,
                                            4u, &pi));
    TEST_ASSERT_EQUAL_UINT(1u, pi.n);
    TEST_ASSERT_EQUAL_STRING(f.clip_id, entries[0].clip_id);
    TEST_ASSERT_EQUAL_UINT64(3ull, entries[0].frame_count);
    TEST_ASSERT_EQUAL_UINT64(f.duration_us, entries[0].duration_us);
    TEST_ASSERT_EQUAL_UINT64(f.payload_bytes + f.index_bytes, entries[0].bytes);
    TEST_ASSERT_EQUAL_UINT32(1u, e2e_journal_lines());
    TEST_ASSERT_EQUAL_INT(1, e2e_journal_has(f.clip_id));
    e2e_assert_manifest_contains(&f, "\"frame_count\":3");
    e2e_assert_manifest_contains(&f, "\"width\":640");
    e2e_assert_manifest_contains(&f, "\"height\":480");
    e2e_assert_manifest_contains(&f, "\"nominal_fps\":15");
    e2e_assert_manifest_contains(&f, "\"jpeg_quality\":40");
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_shutdown(&cap));
}

/* Grammar-valid 64x64 JPEG frame (SOI/SOF0/SOS/EOI) for salvage's
 * media verification; seg_mkframe's SOI/EOI-only frames are not
 * salvage-provable. Mirrors the salvage battery's frame shape. */
static void e2e_mkframe_valid(uint8_t *b, uint32_t len, uint32_t seed)
{
    static const uint8_t HEAD[] = {
        0xFFu, 0xD8u,
        0xFFu, 0xC0u, 0x00u, 0x0Bu, 0x08u, 0x00u, 0x40u, 0x00u, 0x40u,
        0x01u, 0x11u, 0x11u, 0x00u,
        0xFFu, 0xDAu, 0x00u, 0x0Cu, 0x03u, 0x01u, 0x00u, 0x02u, 0x11u,
        0x03u, 0x11u, 0x03u, 0x01u
    };
    uint32_t i;
    TEST_ASSERT_TRUE(len >= sizeof(HEAD) + 4u);
    memcpy(b, HEAD, sizeof(HEAD));
    for (i = sizeof(HEAD); i + 2u < len; ++i) {
        b[i] = (uint8_t)(0x22u + (seed % 7u) + (i % 5u));
    }
    b[len - 2u] = 0xFFu;
    b[len - 1u] = 0xD9u;
}

/* Shared power-loss recovery setup for X-02/X-03. */
static vdog_salvage_t e2e_sal;
static void e2e_recover_one(vdog_catalog_t *cat, char *clip_id_out)
{
    vdog_salvage_cfg_t cfg;
    vdog_salvage_report_t rep;
    int rc;
    pub_up_root(cat);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    /* Durable synced prefix: three frames flushed by a real sync. */
    for (unsigned i = 0u; i < 3u; ++i) {
        uint8_t cut = 9u;
        e2e_mkframe_valid(seg_frame_buf(), 400u + i * 11u, i + 1u);
        TEST_ASSERT_EQUAL_INT(
            VDOG_OK,
            vdog_segment_append(seg_writer(), seg_frame_buf(),
                                400u + i * 11u, 1000000ull + (uint64_t)i * 66667ull,
                                &cut));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_sync(seg_writer()));
    /* Unsynced tail: one more frame appended but never synced. */
    {
        uint8_t cut = 9u;
        e2e_mkframe_valid(seg_frame_buf(), 433u, 4u);
        TEST_ASSERT_EQUAL_INT(
            VDOG_OK,
            vdog_segment_append(seg_writer(), seg_frame_buf(), 433u,
                                1000000ull + 3u * 66667ull, &cut));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_current_id(seg_writer(), clip_id_out,
                                                  NULL));
    /* Power-loss rollback: unflushed tail bytes vanish (sizes fall
     * back to the last sync), then crash without close. Directory
     * entries created before the sync are durable, so mark them
     * flushed first (the fake never flushes dirs on its own). */
    {
        unsigned i;
        for (i = 0u; i < FFS_MAX_NODES; ++i) {
            if (FFS_nodes[i].exists && FFS_nodes[i].is_dir) {
                FFS_nodes[i].ever_flushed = 1u;
            }
        }
    }
    ffs_power_loss();
    (void)vdog_segment_abort(seg_writer());
    vdog_salvage_cfg_default(&cfg);
    cfg.storage_prefix = PUB_ROOT_PREFIX;
    vdog_salvage_init(&e2e_sal);
    memset(&rep, 0, sizeof(rep));
    rc = vdog_salvage_boot(&e2e_sal, seg_sd(), cat, &cfg, &rep);
    for (unsigned tries = 0u; rc == VDOG_ERR_SALVAGE_BUDGET && tries < 8u; ++tries) {
        rc = vdog_salvage_boot(&e2e_sal, seg_sd(), cat, &cfg, &rep);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, rc);
    TEST_ASSERT_EQUAL_INT(VDOG_SALVAGE_VERDICT_RECOVERED, (int)rep.verdict);
    TEST_ASSERT_EQUAL_UINT32(1u, rep.clips_recovered);
    TEST_ASSERT_EQUAL_UINT32(1u, rep.n_candidates);
    TEST_ASSERT_EQUAL_UINT8(1u, rep.candidate[0].published);
    TEST_ASSERT_EQUAL_UINT64(3ull, rep.candidate[0].frame_count);
}

void test_e2e_x02_power_loss_salvage_recovers_valid_prefix(void)
{
    vdog_catalog_t cat;
    char clip_id[VDOG_SEG_ID_CHARS + 1u];
    char dir[VDOG_SD_PATH_MAX + 1u];
    static uint8_t expected_payload[1233];
    static uint8_t actual[2048];
    static char expected_index[512];
    static char expected_manifest[2048];
    char payload_sha[VDOG_SHA256_HEX_CHARS + 1u];
    char index_sha[VDOG_SHA256_HEX_CHARS + 1u];
    const uint32_t lens[3] = {400u, 411u, 422u};
    uint32_t off = 0u;
    int vlen, ilen, mlen, mn, i, lines = 0;
    e2e_recover_one(&cat, clip_id);
    /* Default seg config: boot b892... seq 0, capture_order 0. */
    TEST_ASSERT_EQUAL_STRING("b8923b565f8f13e7a4938196677b17b0-00000000",
                             clip_id);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, clip_id, dir,
                                                         sizeof(dir)));
    TEST_ASSERT_EQUAL_UINT(1u, e2e_clip_exists(dir, "manifest.json"));
    TEST_ASSERT_EQUAL_UINT(0u, e2e_clip_exists(dir, "video.mjpg.part"));
    TEST_ASSERT_EQUAL_UINT(0u, e2e_clip_exists(dir, "active.json"));
    TEST_ASSERT_EQUAL_UINT(0u, e2e_clip_exists(dir, "frames.jsonl.part"));
    TEST_ASSERT_EQUAL_INT(1, e2e_journal_has("\"recovered\":true"));
    TEST_ASSERT_EQUAL_INT(1, e2e_journal_has("\"close_reason\":\"recovery\""));
    /* Rebuild the exact synced-prefix payload: the same three
     * frames e2e_recover_one synced (400/411/422, seeds 1/2/3),
     * in order. The unsynced 433-byte 4th frame must be absent. */
    for (i = 0; i < 3; ++i) {
        e2e_mkframe_valid(seg_frame_buf(), lens[i], (uint32_t)i + 1u);
        memcpy(expected_payload + off, seg_frame_buf(), lens[i]);
        off += lens[i];
    }
    TEST_ASSERT_EQUAL_UINT32(1233u, off);
    vlen = e2e_read_clip(dir, "video.mjpg", actual, sizeof(actual));
    TEST_ASSERT_TRUE(vlen >= 0);
    TEST_ASSERT_TRUE(vlen < (int)sizeof(actual));
    TEST_ASSERT_EQUAL_INT(1233, vlen);
    TEST_ASSERT_EQUAL_INT(0, memcmp(actual, expected_payload, 1233u));
    /* Exact index: every serialized field of all 3 rows, byte-for-byte.
     * seq/offset/size are cumulative, t_us is relative to the first
     * frame (0/66667/133334), crc32 is over each surviving frame. */
    expected_index[0] = '\0';
    {
        uint32_t offset = 0u;
        for (i = 0; i < 3; ++i) {
            char line[128];
            int n = snprintf(line, sizeof(line),
                             "{\"v\":1,\"seq\":%u,\"offset\":%" PRIu64
                             ",\"size\":%u,\"t_us\":%" PRIu64
                             ",\"crc32\":\"%08x\"}\n",
                             (unsigned)i, (uint64_t)offset, lens[i],
                             (uint64_t)i * 66667ull,
                             vdog_crc32_buf(expected_payload + offset,
                                            lens[i]));
            TEST_ASSERT_TRUE(n > 0 && n < (int)sizeof(line));
            TEST_ASSERT_TRUE(strlen(expected_index) + (size_t)n + 1u <=
                             sizeof(expected_index));
            strcat(expected_index, line);
            offset += lens[i];
        }
    }
    TEST_ASSERT_EQUAL_UINT32(1233u, off);
    ilen = e2e_read_clip(dir, "frames.jsonl", actual, sizeof(actual));
    TEST_ASSERT_TRUE(ilen > 0);
    TEST_ASSERT_TRUE(ilen < (int)sizeof(actual));
    actual[ilen] = '\0';
    TEST_ASSERT_EQUAL_INT((int)strlen(expected_index), ilen);
    TEST_ASSERT_EQUAL_INT(0, memcmp(actual, expected_index, (size_t)ilen));
    for (i = 0; i < ilen; ++i) if (actual[i] == '\n') lines++;
    TEST_ASSERT_EQUAL_INT(3, lines);
    TEST_ASSERT_NULL(strstr((char *)actual, "\"seq\":3"));
    TEST_ASSERT_NULL(strstr((char *)actual, "\"size\":433"));
    /* Complete expected recovered manifest, every field, byte-for-byte:
     * digests are over the exact expected payload/index above, and
     * duration_us is last relative t_us (133334) plus one 15 fps
     * period (66667) = 200001. */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          seg_sha_hex(expected_payload, 1233u, payload_sha));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          seg_sha_hex((const uint8_t *)expected_index,
                                      strlen(expected_index), index_sha));
    mn = snprintf(expected_manifest, sizeof(expected_manifest),
                  "{\"v\":1,\"device_id\":\"0123456789abcdef0123456789abcdef\""
                  ",\"boot_id\":\"b8923b565f8f13e7a4938196677b17b0\""
                  ",\"clip_id\":\"b8923b565f8f13e7a4938196677b17b0-00000000\""
                  ",\"capture_order\":0,\"firmware_version\":\"0.1.0\""
                  ",\"hardware_revision\":\"xiao-esp32s3-sense-proto-a\""
                  ",\"profile\":{\"width\":64,\"height\":64,\"nominal_fps\":15"
                  ",\"jpeg_quality\":40}"
                  ",\"clock\":{\"source\":\"unknown\",\"start_utc\":null"
                  ",\"uncertainty_ms\":null}"
                  ",\"start_boot_us\":1000000,\"duration_us\":200001"
                  ",\"frame_count\":3,\"dropped_frames\":0"
                  ",\"close_reason\":\"recovery\",\"recovered\":true"
                  ",\"files\":{\"video.mjpg\":{\"bytes\":1233,\"sha256\":\"%s\"}"
                  ",\"frames.jsonl\":{\"bytes\":%zu,\"sha256\":\"%s\"}}}\n",
                  payload_sha, strlen(expected_index), index_sha);
    TEST_ASSERT_TRUE(mn > 0 && mn < (int)sizeof(expected_manifest));
    mlen = e2e_read_clip(dir, "manifest.json", actual, sizeof(actual));
    TEST_ASSERT_TRUE(mlen > 0);
    TEST_ASSERT_TRUE(mlen < (int)sizeof(actual));
    TEST_ASSERT_EQUAL_INT(mn, mlen);
    TEST_ASSERT_EQUAL_INT(0, memcmp(actual, expected_manifest, (size_t)mlen));
    {
        vdog_catalog_entry_t entries[4];
        vdog_catalog_page_info_t pi;
        memset(entries, 0, sizeof(entries));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_page(seg_sd(), &cat, NULL, 4u,
                                                entries, 4u, &pi));
        TEST_ASSERT_EQUAL_UINT(1u, pi.n);
        TEST_ASSERT_EQUAL_UINT8(1u, entries[0].recovered);
        TEST_ASSERT_EQUAL_UINT8(0u, entries[0].protected_);
        TEST_ASSERT_EQUAL_STRING(clip_id, entries[0].clip_id);
        TEST_ASSERT_EQUAL_STRING("recovery", entries[0].close_reason);
        TEST_ASSERT_EQUAL_CHAR('\0', entries[0].start_utc[0]);
        TEST_ASSERT_EQUAL_UINT64(3ull, entries[0].frame_count);
        TEST_ASSERT_EQUAL_UINT64(200001ull, entries[0].duration_us);
        TEST_ASSERT_EQUAL_UINT64(1233ull + (uint64_t)strlen(expected_index),
                                 entries[0].bytes);
    }
}

void test_e2e_x03_salvage_boot_idempotent_replay(void)
{
    vdog_catalog_t cat;
    char clip_id[VDOG_SEG_ID_CHARS + 1u];
    vdog_salvage_cfg_t cfg;
    vdog_salvage_report_t rep;
    uint32_t lines_before;
    e2e_recover_one(&cat, clip_id);
    lines_before = e2e_journal_lines();
    TEST_ASSERT_TRUE(lines_before >= 1u);
    vdog_salvage_cfg_default(&cfg);
    cfg.storage_prefix = PUB_ROOT_PREFIX;
    vdog_salvage_init(&e2e_sal);
    memset(&rep, 0, sizeof(rep));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_salvage_boot(&e2e_sal, seg_sd(), &cat, &cfg, &rep));
    TEST_ASSERT_EQUAL_INT(VDOG_SALVAGE_VERDICT_CLEAN, (int)rep.verdict);
    TEST_ASSERT_EQUAL_UINT32(0u, rep.clips_recovered);
    TEST_ASSERT_EQUAL_UINT32(lines_before, e2e_journal_lines());
    /* Catalog replay is idempotent too: still exactly the one
     * recovered entry, no duplicate journal row. */
    {
        vdog_catalog_entry_t entries[4];
        vdog_catalog_page_info_t pi;
        memset(entries, 0, sizeof(entries));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_page(seg_sd(), &cat, NULL, 4u,
                                                entries, 4u, &pi));
        TEST_ASSERT_EQUAL_UINT(1u, pi.n);
        TEST_ASSERT_EQUAL_STRING(clip_id, entries[0].clip_id);
        TEST_ASSERT_EQUAL_UINT64(3ull, entries[0].frame_count);
    }
}

void test_e2e_x04_settings_profile_flows_into_manifest(void)
{
    static vdog_settings_backend_t bk;
    vdog_settings_t s;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    vdog_settings_view_t view;
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_segment_config_t cfg;
    fake_sb_init(&bk);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_init(&s, &bk));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_load(&s));
    memset(&p, 0, sizeof(p));
    p.expected_revision = s.revision;
    p.has_profile = 1;
    p.profile.width = 800u;
    p.profile.height = 600u;
    p.profile.fps = 15u;
    p.profile.jpeg_quality = 63u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_update(&s, &p, &r));
    TEST_ASSERT_EQUAL_INT(1, r.applied);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_settings_view(&s, &view));
    TEST_ASSERT_EQUAL_UINT32(800u, view.profile.width);
    TEST_ASSERT_EQUAL_UINT32(600u, view.profile.height);
    TEST_ASSERT_EQUAL_UINT32(15u, view.profile.fps);
    TEST_ASSERT_EQUAL_UINT32(63u, view.profile.jpeg_quality);
    pub_up_root(&cat);
    seg_default_cfg(&cfg);
    cfg.width = (uint16_t)view.profile.width;
    cfg.height = (uint16_t)view.profile.height;
    cfg.nominal_fps = (uint16_t)view.profile.fps;
    cfg.jpeg_quality = view.profile.jpeg_quality;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_init(seg_writer(), seg_sd(), &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    e2e_write_frames(1u, 400u, 1000000ull);
    e2e_close_drain(&cat, &f);
    e2e_assert_manifest_contains(&f, "\"width\":800");
    e2e_assert_manifest_contains(&f, "\"height\":600");
    e2e_assert_manifest_contains(&f, "\"nominal_fps\":15");
    e2e_assert_manifest_contains(&f, "\"jpeg_quality\":63");
}

static uint64_t e2e_now_val;
static int e2e_now(void *ctx, uint64_t *out)
{
    (void)ctx;
    *out = e2e_now_val;
    return VDOG_OK;
}
static void e2e_anchor(vdog_clock_t *c, const char *utc, uint64_t unc,
                       vdog_seg_clock_src_t src, uint64_t at_boot)
{
    int applied = -1, changed = -1, jump = -1;
    e2e_now_val = at_boot;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_accept(c, utc, unc, src,
                                                     e2e_now, NULL,
                                                     &applied, &changed, &jump));
    TEST_ASSERT_EQUAL_INT(1, applied);
}

void test_e2e_x05_caller_cutover_ask_closes_clock_change(void)
{
    vdog_clock_t c;
    vdog_catalog_t cat;
    vdog_segment_t w;
    vdog_segment_config_t cfg;
    vdog_segment_final_t rec;
    vdog_seg_clock_t active;
    uint32_t reason = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, 60000ull));
    e2e_anchor(&c, "2026-12-22T10:30:00.000Z", 1000ull,
               VDOG_SEG_CLOCK_PHONE, 5000000ull);
    pub_up_root(&cat);
    seg_default_cfg(&cfg);
    cfg.map_clock = vdog_clock_map_hook;
    cfg.map_clock_ctx = &c;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&w));
    {
        uint8_t cut = 9u;
        seg_mkframe(seg_frame_buf(), 400u, 5u);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(&w, seg_frame_buf(),
                                                           400u, 5000000ull,
                                                           &cut));
        seg_mkframe(seg_frame_buf(), 411u, 6u);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(&w, seg_frame_buf(),
                                                           411u, 5066667ull,
                                                           &cut));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_map_hook(&c, 5000000ull, &active));
    e2e_anchor(&c, "2026-12-22T10:30:04.000Z", 1000ull,
               VDOG_SEG_CLOCK_SNTP, 9000000ull);
    e2e_now_val = 9000000ull;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_cutover_ask(&c, &active,
                                                          5000000ull, e2e_now,
                                                          NULL, &reason));
    TEST_ASSERT_EQUAL_UINT((uint32_t)VDOG_CLOCK_CUTOVER_SRC, reason);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(&w, VDOG_SEG_CLOSE_CLOCK_CHANGE));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&w, &rec));
    TEST_ASSERT_EQUAL_INT(VDOG_SEG_CLOSE_CLOCK_CHANGE, (int)rec.close_reason);
    TEST_ASSERT_EQUAL_UINT((uint32_t)VDOG_SEG_CLOCK_PHONE, (uint32_t)rec.clock.source);
    TEST_ASSERT_EQUAL_STRING("2026-12-22T10:30:00.000Z", rec.clock.start_utc);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_drain(&w, seg_sd(), &cat,
                                                      E2E_FW, E2E_HW, 0ull,
                                                      16u, 3u));
    e2e_assert_manifest_contains(&rec, "\"close_reason\":\"clock_change\"");
}

void test_e2e_x06_clock_unknown_manifest_has_no_fabricated_utc(void)
{
    vdog_clock_t c;
    vdog_catalog_t cat;
    vdog_segment_t w;
    vdog_segment_config_t cfg;
    vdog_segment_final_t rec;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_clock_init(&c, 50u, 60000ull));
    pub_up_root(&cat);
    seg_default_cfg(&cfg);
    cfg.map_clock = vdog_clock_map_hook;
    cfg.map_clock_ctx = &c;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(&w, seg_sd(), &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(&w));
    {
        uint8_t cut = 9u;
        seg_mkframe(seg_frame_buf(), 400u, 7u);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_append(&w, seg_frame_buf(),
                                                           400u, 6000000ull,
                                                           &cut));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(&w, VDOG_SEG_CLOSE_DURATION));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(&w, &rec));
    TEST_ASSERT_EQUAL_UINT((uint32_t)VDOG_SEG_CLOCK_UNKNOWN,
                           (uint32_t)rec.clock.source);
    TEST_ASSERT_EQUAL_UINT8(0u, rec.clock.has_utc);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_catalog_drain(&w, seg_sd(), &cat,
                                                      E2E_FW, E2E_HW, 0ull,
                                                      16u, 3u));
    e2e_assert_manifest_contains(&rec, "\"start_utc\":null");
    e2e_assert_manifest_contains(&rec, "\"uncertainty_ms\":null");
}

void test_e2e_x07_pruner_evicts_oldest_keeps_active(void)
{
    static vdog_pruner_t pru;
    vdog_catalog_t cat;
    vdog_segment_final_t ids[3];
    vdog_pruner_report_t rep;
    char dir[VDOG_SD_PATH_MAX + 1u];
    unsigned total_evicted = 0u;
    e2e_up_pruner(&cat);
    for (unsigned i = 0u; i < 3u; ++i) e2e_write_one_clip(&cat, &ids[i]);
    e2e_init_pruner(&pru, &cat);
    e2e_pose_model_headroom(&pru, e2e_need() - 1ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_pruner_set_active(&pru, ids[2].clip_id, 1ull));
    for (unsigned tries = 0u; tries < 6u; ++tries) {
        int rc = vdog_pruner_run(&pru, &rep);
        total_evicted += rep.clips_evicted;
        if (rc == VDOG_OK || rc == VDOG_ERR_PRUNER_NO_EVICTABLE) break;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, rc);
    }
    TEST_ASSERT_TRUE(total_evicted >= 1u);
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, ids[0].clip_id,
                                                         dir, sizeof(dir)));
    TEST_ASSERT_NULL(ffs_find(dir));
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, ids[1].clip_id,
                                                         dir, sizeof(dir)));
    TEST_ASSERT_NOT_NULL(ffs_find(dir));
    TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, ids[2].clip_id,
                                                         dir, sizeof(dir)));
    TEST_ASSERT_NOT_NULL(ffs_find(dir));
    e2e_deinit_pruner(&pru);
}

void test_e2e_x08_no_evictable_refuses_segment_begin(void)
{
    static vdog_pruner_t pru;
    vdog_catalog_t cat;
    vdog_segment_final_t f;
    vdog_pruner_report_t rep;
    vdog_segment_config_t cfg;
    unsigned before;
    e2e_up_pruner(&cat);
    e2e_write_one_clip(&cat, &f);
    e2e_init_pruner(&pru, &cat);
    e2e_pose_static_headroom(e2e_need() - 1ull);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_pruner_set_active(&pru, f.clip_id, 1ull));
    {
        int saw_no_evictable = 0;
        for (unsigned tries = 0u; tries < 4u; ++tries) {
            int rc = vdog_pruner_run(&pru, &rep);
            if (rc == VDOG_ERR_PRUNER_NO_EVICTABLE) {
                saw_no_evictable = 1;
                break;
            }
            TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_BUDGET, rc);
        }
        TEST_ASSERT_EQUAL_INT(1, saw_no_evictable);
    }
    TEST_ASSERT_EQUAL_UINT(0u, rep.clips_evicted);
    seg_default_cfg(&cfg);
    cfg.headroom_ok = vdog_pruner_headroom_cb;
    cfg.headroom_ctx = &pru;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_init(seg_writer(), seg_sd(), &cfg));
    before = ffs_node_count();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_NO_HEADROOM,
                          vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_UINT(before, ffs_node_count());
    e2e_deinit_pruner(&pru);
}

typedef struct {
    vdog_sd_t *sd;
    vdog_catalog_t *cat;
    vdog_pruner_t *pru;
    vdog_segment_t *w;
    vdog_supervisor_t *sup; /* non-NULL: card removal goes via supervisor */
    int drain_calls;
    int pruner_calls;
    int card_removed_calls;
    vdog_pruner_report_t pru_rep;
} e2e_rec_ctx_t;

static int e2e_sup_seg_abort(void *ctx)
{
    return vdog_segment_abort(((e2e_rec_ctx_t *)ctx)->w);
}
static int e2e_sup_pruner_card_removed(void *ctx)
{
    return vdog_pruner_card_removed(((e2e_rec_ctx_t *)ctx)->pru);
}

static int e2e_drain_probe(void *ctx, uint64_t drops, uint32_t max_records,
                           uint32_t max_retries)
{
    e2e_rec_ctx_t *c = (e2e_rec_ctx_t *)ctx;
    c->drain_calls++;
    return vdog_catalog_drain(c->w, c->sd, c->cat, E2E_FW, E2E_HW, drops,
                              max_records, max_retries);
}
static int e2e_pruner_probe(void *ctx)
{
    e2e_rec_ctx_t *c = (e2e_rec_ctx_t *)ctx;
    c->pruner_calls++;
    return vdog_pruner_run(c->pru, &c->pru_rep);
}
static int e2e_begin_probe(void *ctx)
{
    return vdog_segment_begin(((e2e_rec_ctx_t *)ctx)->w);
}
static int e2e_card_removed_probe(void *ctx)
{
    e2e_rec_ctx_t *c = (e2e_rec_ctx_t *)ctx;
    c->card_removed_calls++;
    if (c->sup != NULL) {
        /* Real supervisor path: it aborts the writer and calls the
         * pruner card-removed door itself, then latches the fault. */
        return vdog_sup_on_card_removed(c->sup);
    }
    if (c->pru != NULL) (void)vdog_pruner_card_removed(c->pru);
    (void)vdog_segment_abort(c->w);
    return VDOG_OK;
}

static vdog_capture_t e2e_cap;
static vdog_recorder_t e2e_rec;
/* Production shutdown door (test_rec_j1 shape): note the shutdown
 * in the recorder, then shut the capture down. Driven through the
 * pump's SHUTDOWN command, never by calling capture_shutdown alone. */
static int e2e_shutdown_probe(void *ctx)
{
    (void)ctx;
    (void)vdog_rec_note_shutdown(&e2e_rec, &e2e_cap);
    return vdog_capture_shutdown(&e2e_cap);
}
static void e2e_rec_setup(e2e_rec_ctx_t *ctx, vdog_catalog_t *cat,
                          vdog_pruner_t *pru, uint64_t duration_target,
                          int use_pruner_headroom, int do_begin,
                          uint32_t seq_start, const char *boot_id)
{
    vdog_rec_probes_t probes;
    vdog_rec_cfg_t rcfg;
    vdog_sensor_config_t sensor;
    vdog_segment_config_t scfg;
    fr_driver_reset();
    fr_state_reset();
    memset(ctx, 0, sizeof(*ctx));
    ctx->sd = seg_sd();
    ctx->cat = cat;
    ctx->pru = pru;
    ctx->w = seg_writer();
    seg_default_cfg(&scfg);
    /* Fake driver emits 640x480 JPEGs (VGA profile): segment config
     * must agree with capture, or manifest/catalog disagree. */
    scfg.width = 640u;
    scfg.height = 480u;
    scfg.clip_seq_start = seq_start;
    if (boot_id != NULL) {
        TEST_ASSERT_EQUAL_UINT(32u, (unsigned)strlen(boot_id));
        strcpy(scfg.boot_id, boot_id);
    }
    if (duration_target != 0u) scfg.duration_target_us = duration_target;
    if (use_pruner_headroom) {
        scfg.headroom_ok = vdog_pruner_headroom_cb;
        scfg.headroom_ctx = pru;
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_init(seg_writer(), seg_sd(), &scfg));
    memset(&sensor, 0, sizeof(sensor));
    sensor.profile = VDOG_SENSOR_PROFILE_VGA;
    sensor.expected_kind = VDOG_SENSOR_KIND_OV5640;
    sensor.nominal_fps = 15u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_init(&e2e_cap, &FR_DRIVER,
                                                     &FR_DRV, &sensor, 1u));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_capture_start(&e2e_cap));
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.queue_capacity = 1u;
    rcfg.wait_ms = 100u;
    rcfg.sync_period_us = 1000000u;
    fr_state_probes(&probes);
    probes.drain = e2e_drain_probe;
    probes.drain_ctx = ctx;
    probes.pruner_run = e2e_pruner_probe;
    probes.pruner_ctx = ctx;
    probes.segment_begin = e2e_begin_probe;
    probes.segment_begin_ctx = ctx;
    probes.card_removed = e2e_card_removed_probe;
    probes.card_removed_ctx = ctx;
    probes.shutdown_request = e2e_shutdown_probe;
    probes.shutdown_ctx = ctx;
    FR_ST.drain_seg = seg_writer();
    FR_ST.begin_seg = seg_writer();
    FR_ST.rec = &e2e_rec;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_recorder_init(&e2e_rec, &rcfg, &probes));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_rec_epoch_reset(&e2e_rec, &e2e_cap, seg_writer()));
    if (do_begin) {
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    }
}

static void e2e_rec_feed(uint64_t t_us)
{
    uint8_t did = 0u;
    fr_feed_valid(t_us);
    TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                          vdog_capture_step(&e2e_cap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_rec_pump(&e2e_rec, &e2e_cap, seg_writer(), t_us,
                                        &did));
    TEST_ASSERT_EQUAL_UINT8(1u, did);
}

void test_e2e_x09_pump_cut_drains_real_catalog_once(void)
{
    static vdog_pruner_t pru;
    vdog_catalog_t cat;
    e2e_rec_ctx_t ctx;
    vdog_catalog_entry_t entries[4];
    vdog_catalog_page_info_t pi;
    e2e_up_pruner(&cat);
    e2e_init_pruner(&pru, &cat);
    ffs_set_capacity(E2E_TOTAL_640, E2E_TOTAL_640);
    e2e_rec_setup(&ctx, &cat, &pru, 1000u, 1, 1, 0u, NULL);
    e2e_rec_feed(0u);
    e2e_rec_feed(2000u);
    TEST_ASSERT_EQUAL_INT(1, ctx.drain_calls);
    memset(entries, 0, sizeof(entries));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_page(seg_sd(), &cat, NULL, 4u, entries,
                                            4u, &pi));
    TEST_ASSERT_EQUAL_UINT(1u, pi.n);
    TEST_ASSERT_EQUAL_UINT64(1ull, entries[0].frame_count);
    {
        char dir[VDOG_SD_PATH_MAX + 1u];
        TEST_ASSERT_EQUAL_INT(0, vdog_catalog_clip_dir_path(&cat, entries[0].clip_id,
                                                             dir, sizeof(dir)));
        TEST_ASSERT_EQUAL_UINT(1u, e2e_clip_exists(dir, "manifest.json"));
    }
    (void)vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN);
    e2e_assert_clean_ownership(&e2e_cap, &e2e_rec);
    e2e_deinit_pruner(&pru);
}

/* X-10: a captured frame whose duration cutover hits the headroom
 * gate inside vdog_segment_append (cutover_to -> segment_begin ->
 * NO_HEADROOM) is denied by the recorder itself. The pump then runs
 * the real pruner door, auto-restarts the segment via its
 * segment_begin door, and resumed frames persist. No direct
 * segment_begin / manual prune / manual restart. */
void test_e2e_x10_pump_no_headroom_pruner_run_resumes(void)
{
    static vdog_pruner_t pru;
    vdog_catalog_t cat;
    e2e_rec_ctx_t ctx;
    vdog_segment_final_t f;
    vdog_rec_telemetry_t t;
    unsigned pruner_before;
    e2e_up_pruner(&cat);
    e2e_write_one_clip(&cat, &f); /* evictable victim */
    e2e_init_pruner(&pru, &cat);
    /* Ample headroom for the initial begin, then starve it. */
    e2e_pose_model_headroom(&pru, e2e_need() + 100000ull);
    /* duration_target 1000: frame at t=2000 cutovers the t=0 clip.
     * seq_start 1: seq 0 is already taken by the victim clip. */
    e2e_rec_setup(&ctx, &cat, &pru, 1000u, 1, 1, 1u, NULL);
    e2e_rec_feed(0u);
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, (int)vdog_segment_state(seg_writer()));
    /* Starve headroom: the next cutover's begin is denied. */
    e2e_pose_model_headroom(&pru, e2e_need() - 1ull);
    pruner_before = (unsigned)ctx.pruner_calls;
    /* Feed through the pump only: append denial -> pruner_pending ->
     * real pruner pass (evicts the victim) -> maybe_rebegin. The
     * denied frame itself is counted dropped_no_headroom. */
    {
        uint8_t did = 0u;
        fr_feed_valid(2000u);
        TEST_ASSERT_EQUAL_INT((int)VDOG_CAPTURE_ENQUEUED,
                              vdog_capture_step(&e2e_cap));
        (void)vdog_rec_pump(&e2e_rec, &e2e_cap, seg_writer(), 2000u, &did);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_rec_snapshot(&e2e_rec, &t));
    TEST_ASSERT_TRUE(t.dropped_no_headroom >= 1u);
    TEST_ASSERT_TRUE(ctx.pruner_calls > (int)pruner_before);
    TEST_ASSERT_TRUE(ctx.pru_rep.clips_evicted >= 1u);
    TEST_ASSERT_TRUE(t.pump_iterations <= 5u);
    /* Recorder auto-restarted: segment is ACTIVE again. */
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, (int)vdog_segment_state(seg_writer()));
    /* Resumed persistence: a fresh frame through the pump, then an
     * empty pump past the sync period flushes it. */
    e2e_rec_feed(4000u);
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&e2e_rec, &e2e_cap, seg_writer(), 4000u + 1000000u, &did);
    }
    TEST_ASSERT_TRUE(vdog_segment_persisted_frames(seg_writer()) >= 1u);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_rec_snapshot(&e2e_rec, &t));
    TEST_ASSERT_EQUAL_UINT64(0ull, t.in_flight);
    e2e_assert_clean_ownership(&e2e_cap, &e2e_rec);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_DURATION));
    e2e_deinit_pruner(&pru);
}

void test_e2e_x11_card_removed_aborts_and_invalidates_leases(void)
{
    static vdog_pruner_t pru;
    static vdog_supervisor_t sup;
    static fake_sup_t fsup;
    vdog_catalog_t cat;
    e2e_rec_ctx_t ctx;
    vdog_segment_final_t f;
    vdog_pruner_lease_t lease;
    vdog_pruner_status_t st;
    vdog_sup_snapshot_t snap;
    vdog_sup_metrics_t metrics;
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    unsigned sync_before;
    e2e_up_pruner(&cat);
    e2e_write_one_clip(&cat, &f);
    e2e_init_pruner(&pru, &cat);
    /* Headroom exactly at the two-bundle bar: a free==total pose would
     * claim allocated==0 while clips exist and the walk over-commits. */
    e2e_pose_static_headroom(e2e_need());
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_pruner_eval(&pru, &st));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_pruner_lease_grant(&pru, f.clip_id, 60u, 1000ull,
                                                  &lease));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_pruner_set_active(&pru, f.clip_id, 1ull));
    e2e_rec_setup(&ctx, &cat, &pru, 0u, 0, 1, 1u, NULL);
    e2e_rec_feed(1000u);
    /* Real supervisor, scripted boot hooks, but abort/card-removed
     * doors wired to the real segment/pruner instances. */
    fake_sup_init(&fsup);
    fake_sup_bind(&fsup, &hooks);
    fake_sup_set_cfg(&cfg);
    hooks.segment_abort = e2e_sup_seg_abort;
    hooks.abort_ctx = &ctx;
    hooks.pruner_card_removed = e2e_sup_pruner_card_removed;
    hooks.card_removed_ctx = &ctx;
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_supervisor_init(&sup, &hooks, &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_boot(&sup));
    ctx.sup = &sup;
    sync_before = FFS_calls[FFS_OP_SYNC];
    fr_push_command(VDOG_REC_CMD_CARD_REMOVED);
    {
        uint8_t did = 0u;
        (void)vdog_rec_pump(&e2e_rec, &e2e_cap, seg_writer(), 2000u, &did);
    }
    TEST_ASSERT_EQUAL_INT(1, ctx.card_removed_calls);
    TEST_ASSERT_EQUAL_UINT(sync_before, FFS_calls[FFS_OP_SYNC]);
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FAULT, (int)vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_PRUNER_NOT_FOUND,
                          vdog_pruner_lease_check(&pru, lease, 2000ull));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_snapshot(&sup, &snap));
    TEST_ASSERT_EQUAL_INT(SUP_STORAGE_FAULT, (int)snap.state);
    TEST_ASSERT_EQUAL_INT(VDOG_SUP_FAULT_NO_CARD, (int)snap.fault_code);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_sup_metrics(&sup, &metrics));
    TEST_ASSERT_EQUAL_UINT64(1ull, metrics.card_removals);
    e2e_assert_clean_ownership(&e2e_cap, &e2e_rec);
    e2e_deinit_pruner(&pru);
}

void test_e2e_x12_five_start_stop_cycles_one_tree(void)
{
    vdog_catalog_t cat;
    e2e_rec_ctx_t ctx;
    char ids[5][VDOG_SEG_ID_CHARS + 1u];
    char boots[5][33];
    vdog_catalog_entry_t entries[6];
    vdog_catalog_page_info_t pi;
    unsigned i, j;
    /* One persistent tree/catalog for all five cycles. Each cycle
     * is a full real lifecycle: e2e_rec_setup does capture_init +
     * capture_start + recorder_init + epoch_reset + segment_begin
     * (asserted VDOG_OK, i.e. no ID_EXISTS), one frame goes through
     * vdog_rec_pump, and the stop goes through the pump's SHUTDOWN
     * command into the production shutdown door. */
    e2e_up_pruner(&cat);
    for (unsigned cycle = 0u; cycle < 5u; ++cycle) {
        char boot[33];
        vdog_segment_final_t f;
        uint64_t t0 = 1000000ull + cycle * 100000ull;
        memcpy(boot, "0123456789abcdef0123456789abcde", 31u);
        boot[31] = (char)('0' + cycle);
        boot[32] = '\0';
        strcpy(boots[cycle], boot);
        e2e_rec_setup(&ctx, &cat, NULL, 0u, 0, 1, cycle, boot);
        e2e_rec_feed(t0);
        fr_push_command(VDOG_REC_CMD_SHUTDOWN);
        {
            uint8_t did = 0u;
            (void)vdog_rec_pump(&e2e_rec, &e2e_cap, seg_writer(),
                                t0 + 1000ull, &did);
        }
        TEST_ASSERT_EQUAL_UINT8(1u, e2e_rec.shutdown_requested);
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_close(seg_writer(),
                                                 VDOG_SEG_CLOSE_SHUTDOWN));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_finalized(seg_writer(), &f));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_drain(seg_writer(), seg_sd(),
                                                 &cat, E2E_FW, E2E_HW,
                                                 0ull, 16u, 3u));
        strcpy(ids[cycle], f.clip_id);
        TEST_ASSERT_EQUAL_INT(0, strncmp(boot, f.clip_id, 32u));
        TEST_ASSERT_EQUAL_CHAR('-', f.clip_id[32]);
        TEST_ASSERT_EQUAL_UINT32(1u, f.frame_count);
        /* Quiescent boundary after every cycle: held==0, in_flight==0
         * and the joint invariant holds (e2e_assert_clean_ownership),
         * capture queue empty, no open fake_fs handles, no leaks. */
        e2e_assert_clean_ownership(&e2e_cap, &e2e_rec);
        TEST_ASSERT_EQUAL_UINT8(0u, e2e_cap.queue_len);
        {
            unsigned k, open_total = 0u;
            for (k = 0u; k < FFS_MAX_NODES; ++k) {
                if (FFS_nodes[k].exists) open_total += FFS_nodes[k].open_count;
            }
            TEST_ASSERT_EQUAL_UINT(0u, open_total);
            TEST_ASSERT_EQUAL_UINT(0u, FFS_open_file_violations);
            TEST_ASSERT_EQUAL_UINT(0u, FFS_dir_mutate_violations);
            TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_FINALIZED,
                                  (int)vdog_segment_state(seg_writer()));
        }
        /* Exact expected catalog size after this cycle, and the
         * just-closed clip is the one served. */
        memset(entries, 0, sizeof(entries));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_catalog_page(seg_sd(), &cat, NULL, 6u,
                                                entries, 6u, &pi));
        TEST_ASSERT_EQUAL_UINT(cycle + 1u, pi.n);
        /* Capacity 6 (one spare) plus has_more==0 and an empty next
         * cursor: a 6th row on cycle 5 would fail pi.n == cycle + 1,
         * and any further page would fail has_more / cursor emptiness. */
        TEST_ASSERT_EQUAL_UINT8(0u, pi.has_more);
        TEST_ASSERT_EQUAL_UINT(0u, strlen(pi.next_cursor.clip_id));
        {
            unsigned found = 0u, k;
            for (k = 0u; k < pi.n; ++k) {
                TEST_ASSERT_EQUAL_UINT64(1ull, entries[k].frame_count);
                if (strcmp(entries[k].clip_id, f.clip_id) == 0) found = 1u;
            }
            TEST_ASSERT_EQUAL_UINT(1u, found);
        }
    }
    for (i = 0u; i < 5u; ++i) {
        for (j = i + 1u; j < 5u; ++j) {
            TEST_ASSERT_TRUE_MESSAGE(strcmp(ids[i], ids[j]) != 0, "distinct clip ids");
            TEST_ASSERT_TRUE_MESSAGE(strcmp(boots[i], boots[j]) != 0, "fresh boot ids");
        }
    }
}


static const uint8_t e2e_golden_jpeg[] = {
    0xffu, 0xd8u, 0xffu, 0xe0u, 0x00u, 0x10u, 0x4au, 0x46u, 0x49u, 0x46u, 0x00u, 0x01u, 0x01u, 0x00u, 0x00u, 0x01u, 0x00u, 0x01u, 0x00u, 0x00u, 0xffu, 0xdbu, 0x00u, 0x43u, 0x00u, 0x05u, 0x03u, 0x04u, 0x04u, 0x04u, 0x03u, 0x05u, 0x04u, 0x04u, 0x04u, 0x05u, 0x05u, 0x05u, 0x06u, 0x07u, 0x0cu, 0x08u, 0x07u, 0x07u, 0x07u, 0x07u, 0x0fu, 0x0bu, 0x0bu, 0x09u, 0x0cu, 0x11u, 0x0fu, 0x12u, 0x12u, 0x11u, 0x0fu, 0x11u, 0x11u, 0x13u, 0x16u, 0x1cu, 0x17u, 0x13u, 0x14u, 0x1au, 0x15u, 0x11u, 0x11u, 0x18u, 0x21u, 0x18u, 0x1au, 0x1du, 0x1du, 0x1fu, 0x1fu, 0x1fu, 0x13u, 0x17u, 0x22u, 0x24u, 0x22u, 0x1eu, 0x24u, 0x1cu, 0x1eu, 0x1fu, 0x1eu, 0xffu, 0xc0u, 0x00u, 0x0bu, 0x08u, 0x00u, 0x10u, 0x00u, 0x10u, 0x01u, 0x01u, 0x11u, 0x00u, 0xffu, 0xc4u, 0x00u, 0x15u, 0x00u, 0x01u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x07u, 0x00u, 0xffu, 0xc4u, 0x00u, 0x18u, 0x10u, 0x00u, 0x02u, 0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x06u, 0x23u, 0x32u, 0xa1u, 0xffu, 0xdau, 0x00u, 0x08u, 0x01u, 0x01u, 0x00u, 0x00u, 0x3fu, 0x00u, 0x11u, 0x4bu, 0x58u, 0xa4u, 0x78u, 0x36u, 0xa5u, 0xacu, 0x52u, 0x3cu, 0x24u, 0xb5u, 0x8au, 0x47u, 0x83u, 0x6au, 0x5au, 0xc5u, 0x23u, 0xc3u, 0xffu, 0xd9u
};

void test_e2e_x13_golden_fixture_byte_exact(void)
{
    vdog_catalog_t cat;
    vdog_segment_config_t cfg;
    vdog_segment_final_t f;
    char sha[VDOG_SHA256_HEX_CHARS + 1u];
    const char *names[3] = {"manifest.json", "frames.jsonl", "video.mjpg"};
    const uint32_t lens[3] = {728u, 211u, 549u};
    const uint64_t ts[3] = {1000000ull, 1066667ull, 1133334ull};
    static uint8_t want[2048];
    static uint8_t got[2048];
    pub_up_root(&cat);
    seg_default_cfg(&cfg);
    cfg.width = 16u;
    cfg.height = 16u;
    cfg.nominal_fps = 15u;
    cfg.jpeg_quality = 40u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_init(seg_writer(), seg_sd(), &cfg));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    for (unsigned i = 0u; i < 3u; ++i) {
        uint8_t cut = 9u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_append(seg_writer(),
                                                  e2e_golden_jpeg,
                                                  sizeof(e2e_golden_jpeg),
                                                  ts[i], &cut));
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(),
                                             VDOG_SEG_CLOSE_DURATION));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_finalized(seg_writer(), &f));
    TEST_ASSERT_EQUAL_STRING("b8923b565f8f13e7a4938196677b17b0-00000000",
                             f.clip_id);
    TEST_ASSERT_EQUAL_UINT64(0ull, f.capture_order);
    TEST_ASSERT_EQUAL_UINT64(549ull, f.payload_bytes);
    TEST_ASSERT_EQUAL_UINT64(211ull, f.index_bytes);
    TEST_ASSERT_EQUAL_UINT32(3u, f.frame_count);
    TEST_ASSERT_EQUAL_UINT64(200001ull, f.duration_us);
    TEST_ASSERT_EQUAL_STRING(
        "362446535c8736f9217e37241c93f45740330df6bb16586c7f5bcca80ea8b7eb",
        f.payload_sha256);
    TEST_ASSERT_EQUAL_STRING(
        "272cf43f7e54ab2aa075c6a16a07d088a5887d0266fc56559dbc47c4e063f92b",
        f.index_sha256);
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_drain(seg_writer(), seg_sd(), &cat,
                                             E2E_FW, E2E_HW, 0ull, 16u, 3u));
    for (unsigned i = 0u; i < 3u; ++i) {
        char host[160];
        FILE *fp;
        size_t rd;
        snprintf(host, sizeof(host),
                 "test/test_vdog_segment/fixtures/recorder-e2e/%s", names[i]);
        fp = fopen(host, "rb");
        TEST_ASSERT_NOT_NULL_MESSAGE(fp, host);
        rd = fread(want, 1, sizeof(want), fp);
        TEST_ASSERT_EQUAL_INT(0, fclose(fp));
        TEST_ASSERT_EQUAL_UINT32(lens[i], (uint32_t)rd);
        TEST_ASSERT_EQUAL_INT((int)lens[i],
                              e2e_read_clip(f.clip_dir, names[i], got,
                                            sizeof(got)));
        TEST_ASSERT_EQUAL_MEMORY(want, got, lens[i]);
    }
    {
        int n = e2e_read_clip(f.clip_dir, "manifest.json", got, sizeof(got));
        TEST_ASSERT_EQUAL_INT(728, n);
        TEST_ASSERT_EQUAL_INT(VDOG_OK, seg_sha_hex(got, (size_t)n, sha));
        TEST_ASSERT_EQUAL_STRING(
            "d29b748720f23e03edf9c99bd42f6d5fc9dd53a55069b8c8f9440212fe9da333",
            sha);
    }
}

#endif /* ESP_PLATFORM */
