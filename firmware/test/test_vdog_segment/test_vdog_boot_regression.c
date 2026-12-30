#ifndef ESP_PLATFORM
/* Review Fix Batch 1 boot integration regressions (A-02, A-03,
 * A-05): real supervisor over real catalog / pruner / salvage /
 * segment hooks on the fake card. */
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "fake_fs.h"
#include "vdog_catalog.h"
#include "vdog_hash.h"
#include "vdog_prune_old.h"
#include "vdog_pruner.h"
#include "vdog_pub_fixture.h"
#include "vdog_salvage.h"
#include "vdog_sd.h"
#include "vdog_segment.h"
#include "vdog_supervisor.h"

#define B_J "/vdog/v1/catalog.jsonl"
#define B_O "/vdog/v1/catalog.jsonl.old"
#define B_I "/vdog/v1/catalog.jsonl.old.intent"

static vdog_supervisor_t B_SUP;
static vdog_catalog_t B_CAT;
static vdog_pruner_t B_PRUNER;
static vdog_salvage_t B_SAL;
static vdog_salvage_report_t B_REP;
static vdog_prune_old_report_t B_SETTLE;
static uint64_t B_NOW;
static uint32_t B_catalog_calls, B_pruner_calls, B_settle_calls,
    B_salvage_calls;
static int B_last_catalog_rc, B_last_settle_rc;
static uint8_t B_salvage_init_done;

static int b_now(void *ctx, uint64_t *out)
{
    (void)ctx;
    *out = B_NOW;
    return VDOG_OK;
}
static int b_entropy(void *ctx, uint8_t out[16])
{
    uint32_t i;
    (void)ctx;
    for (i = 0u; i < 16u; ++i) {
        out[i] = (uint8_t)(0x11u + i * 0x10u);
    }
    return VDOG_OK;
}
static int b_settings(void *ctx, uint64_t *rev)
{
    (void)ctx;
    *rev = 7u;
    return VDOG_OK;
}
static int b_clock(void *ctx)
{
    (void)ctx;
    return VDOG_OK;
}
static int b_sd_mount(void *ctx)
{
    (void)ctx;
    return vdog_sd_mount(seg_sd());
}
static int b_catalog_init(void *ctx)
{
    (void)ctx;
    B_catalog_calls += 1u;
    B_last_catalog_rc =
        vdog_catalog_init(&B_CAT, seg_sd(), PUB_ROOT_PREFIX);
    return B_last_catalog_rc;
}
static int b_pruner_init(void *ctx)
{
    vdog_pruner_cfg_t cfg;
    (void)ctx;
    memset(&cfg, 0, sizeof(cfg));
    B_pruner_calls += 1u;
    return vdog_pruner_init(&B_PRUNER, seg_sd(), &B_CAT, &cfg);
}
static int b_settle(void *ctx)
{
    (void)ctx;
    B_settle_calls += 1u;
    B_last_settle_rc =
        vdog_pruner_compact_settle(&B_PRUNER, &B_SETTLE);
    return B_last_settle_rc;
}
static int b_salvage(void *ctx)
{
    vdog_salvage_cfg_t cfg;
    (void)ctx;
    vdog_salvage_cfg_default(&cfg);
    cfg.storage_prefix = PUB_ROOT_PREFIX;
    cfg.verify_hash = 1u;
    cfg.budget_bytes = 1u << 20;
    if (!B_salvage_init_done) {
        vdog_salvage_init(&B_SAL);
        B_salvage_init_done = 1u;
    }
    B_salvage_calls += 1u;
    return vdog_salvage_boot(&B_SAL, seg_sd(), &B_CAT, &cfg, &B_REP);
}
static int b_cam(void *ctx)
{
    (void)ctx;
    return VDOG_OK;
}
static int b_segment_init(void *ctx, const char boot_id[33])
{
    vdog_segment_config_t cfg;
    (void)ctx;
    seg_default_cfg(&cfg);
    strcpy(cfg.boot_id, boot_id);
    cfg.reserve_order = vdog_catalog_reserve_order;
    cfg.reserve_ctx = &B_CAT;
    cfg.now_us = ffs_now_us;
    cfg.now_ctx = NULL;
    return vdog_segment_init(seg_writer(), seg_sd(), &cfg);
}
static int b_segment_begin(void *ctx)
{
    (void)ctx;
    return vdog_segment_begin(seg_writer());
}
static int b_segment_close(void *ctx, vdog_seg_close_reason_t reason)
{
    (void)ctx;
    return vdog_segment_close(seg_writer(), reason);
}
static int b_segment_abort(void *ctx)
{
    (void)ctx;
    return vdog_segment_abort(seg_writer());
}
static int b_card_removed(void *ctx)
{
    (void)ctx;
    return vdog_pruner_card_removed(&B_PRUNER);
}
static int b_drain(void *ctx)
{
    vdog_segment_final_t fin;
    (void)ctx;
    if (vdog_segment_finalized(seg_writer(), &fin) != VDOG_OK) {
        return VDOG_ERR_SEG_STATE;
    }
    vdog_segment_finalized_consume(seg_writer());
    return VDOG_OK;
}
static int b_storage(void *ctx, vdog_sd_capacity_t *out)
{
    (void)ctx;
    return vdog_sd_capacity(seg_sd(), out);
}
static int b_recording(void *ctx,
                       char clip_id[VDOG_SEG_ID_CHARS + 1u],
                       uint32_t *frames, uint64_t *dropped,
                       uint32_t *persisted)
{
    vdog_segment_t *w;
    (void)ctx;
    w = seg_writer();
    if (vdog_segment_current_id(w, clip_id, NULL) != VDOG_OK) {
        return VDOG_ERR_SEG_STATE;
    }
    *frames = w->seq;
    *dropped = (uint64_t)w->seg_dropped_ts + w->seg_dropped_size +
               w->seg_dropped_bad;
    *persisted = vdog_segment_persisted_frames(w);
    return VDOG_OK;
}
static int b_clock_known(void *ctx, uint8_t *known)
{
    (void)ctx;
    *known = 0u;
    return VDOG_OK;
}
static int b_power(void *ctx, vdog_power_sample_t *out)
{
    (void)ctx;
    memset(out, 0, sizeof(*out));
    return VDOG_OK;
}
static int b_radio(void *ctx, int enabled)
{
    (void)ctx;
    (void)enabled;
    return VDOG_OK;
}
static int b_radio_activity(void *ctx, uint64_t now_us)
{
    (void)ctx;
    (void)now_us;
    return VDOG_OK;
}
static int b_ind(void *ctx, const void *snap)
{
    (void)ctx;
    (void)snap;
    return VDOG_OK;
}

static void b_up(void)
{
    vdog_sup_hooks_t hooks;
    vdog_sup_cfg_t cfg;
    (void)vdog_pruner_card_removed(&B_PRUNER);
    (void)vdog_pruner_deinit(&B_PRUNER);
    ffs_reset();
    FFS_sec_per_clus = 8u;
    seg_up_card_mode_mount(PUB_ROOT_PREFIX, 0u);
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1"));
    TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir("/vdog/v1/clips"));
    memset(&B_CAT, 0, sizeof(B_CAT));
    memset(&B_REP, 0, sizeof(B_REP));
    B_NOW = 1000000ull;
    B_catalog_calls = B_pruner_calls = B_settle_calls = B_salvage_calls = 0u;
    B_last_catalog_rc = B_last_settle_rc = 0;
    B_salvage_init_done = 0u;
    memset(&hooks, 0, sizeof(hooks));
    hooks.now_us = b_now; hooks.now_ctx = NULL;
    hooks.entropy = b_entropy; hooks.entropy_ctx = NULL;
    hooks.settings_load = b_settings; hooks.settings_ctx = NULL;
    hooks.clock_init = b_clock; hooks.clock_ctx = NULL;
    hooks.sd_mount = b_sd_mount; hooks.sd_ctx = NULL;
    hooks.catalog_init = b_catalog_init; hooks.catalog_ctx = NULL;
    hooks.pruner_init = b_pruner_init; hooks.pruner_ctx = NULL;
    hooks.compact_settle = b_settle; hooks.settle_ctx = NULL;
    hooks.salvage_boot = b_salvage; hooks.salvage_ctx = NULL;
    hooks.cam_init = b_cam; hooks.cam_ctx = NULL;
    hooks.segment_init = b_segment_init; hooks.segment_ctx = NULL;
    hooks.segment_begin = b_segment_begin; hooks.begin_ctx = NULL;
    hooks.segment_close = b_segment_close; hooks.close_ctx = NULL;
    hooks.segment_abort = b_segment_abort; hooks.abort_ctx = NULL;
    hooks.pruner_card_removed = b_card_removed;
    hooks.card_removed_ctx = NULL;
    hooks.publish_drain = b_drain; hooks.drain_ctx = NULL;
    hooks.query_storage = b_storage; hooks.storage_ctx = NULL;
    hooks.query_recording = b_recording; hooks.rec_ctx = NULL;
    hooks.query_clock_known = b_clock_known; hooks.clock_q_ctx = NULL;
    hooks.power_sample = b_power; hooks.power_ctx = NULL;
    hooks.radio_set_enabled = b_radio; hooks.radio_ctx = NULL;
    hooks.radio_activity = b_radio_activity; hooks.radio_act_ctx = NULL;
    hooks.radio_idle_expired = b_radio_activity;
    hooks.radio_idle_ctx = NULL;
    hooks.ind_update = b_ind; hooks.ind_ctx = NULL;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_step_retries = 3u;
    cfg.retry_backoff_us = 250000ull;
    cfg.cam_max_retries = 3u;
    cfg.cam_recovery_period_us = 1000000ull;
    cfg.salvage_max_passes = 64u;
    cfg.settle_max_grants = 64u;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_supervisor_init(&B_SUP, &hooks, &cfg));
}

static void b_drive(void)
{
    uint32_t i;
    for (i = 0u; i < 200u; ++i) {
        if (B_SUP.state == SUP_RECORDING) {
            return;
        }
        if (B_SUP.have_deadline) {
            B_NOW += 300000ull; /* past the park deadline */
        }
        (void)vdog_sup_boot(&B_SUP);
    }
    TEST_ASSERT_EQUAL_INT(SUP_RECORDING, B_SUP.state);
}

static int b_exists(const char *path)
{
    return (ffs_find(path) != NULL) ? 1 : 0;
}
static void b_write(const char *path, const char *text)
{
    TEST_ASSERT_EQUAL_INT(0, pub_write_file(path,
                                            (const uint8_t *)text,
                                            (uint32_t)strlen(text)));
}
static void b_id(char *out, unsigned n)
{
    int k = snprintf(out, VDOG_SEG_ID_CHARS + 2u, "%032lx-%08lx",
                     (unsigned long)n, (unsigned long)(0x5eed0000u ^ n));
    TEST_ASSERT_EQUAL_INT(VDOG_SEG_ID_CHARS, k);
}
static unsigned b_clip_line(char *out, unsigned cap, const char *id,
                            uint64_t order)
{
    vdog_segment_final_t f;
    pub_final_baseline(&f);
    strcpy(f.clip_id, id);
    strcpy(f.clip_dir, PUB_CLIPS_PREFIX);
    strcat(f.clip_dir, id);
    f.capture_order = order;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_catalog_build_clip_line(
                              &f, 0u, f.payload_bytes + f.index_bytes,
                              out, cap));
    return (unsigned)strlen(out);
}
/* Seed `n` journal rows in one file. Buffer is caller-owned. */
static void b_seed_journal(const char *path, unsigned n, uint64_t base)
{
    static char text[65536];
    char line[VDOG_CATALOG_LINE_MAX + 2u];
    size_t used = 0u;
    unsigned i;
    text[0] = '\0';
    for (i = 0u; i < n; ++i) {
        char id[VDOG_SEG_ID_CHARS + 1u];
        unsigned len;
        b_id(id, i);
        len = b_clip_line(line, sizeof(line), id, base + (uint64_t)i);
        TEST_ASSERT_TRUE(used + (size_t)len < sizeof(text));
        memcpy(text + used, line, len);
        used += (size_t)len;
    }
    text[used] = '\0';
    b_write(path, text);
}
static void b_token(const char *path, uint64_t pre_b, uint64_t pre_r,
                    uint64_t new_b, uint64_t new_r, const char *last_id,
                    uint64_t last_order)
{
    char body[192];
    char text[VDOG_PRUNE_OLD_INTENT_MAX + 2u];
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    int n = snprintf(body, sizeof(body),
                     "{\"v\":1,\"pre_bytes\":%llu,\"pre_rows\":%llu,"
                     "\"new_bytes\":%llu,\"new_rows\":%llu,"
                     "\"last_clip_id\":\"%s\",\"last_capture_order\":%llu",
                     (unsigned long long)pre_b, (unsigned long long)pre_r,
                     (unsigned long long)new_b, (unsigned long long)new_r,
                     last_id, (unsigned long long)last_order);
    TEST_ASSERT_TRUE(n > 0 && (size_t)n < sizeof(body));
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)body, (size_t)n), hex);
    n = snprintf(text, sizeof(text), "%s,\"crc32\":\"%s\"}\n", body, hex);
    TEST_ASSERT_TRUE(n > 0 && (size_t)n <= VDOG_PRUNE_OLD_INTENT_MAX);
    b_write(path, text);
}

void test_boot_a02_more_than_4096_entries_reaches_salvage(void)
{
    unsigned i;
    b_up();
    /* 4,097 empty clip directories: the bounded seed scan cannot
     * prove a reservation cursor, but the card is healthy. */
    for (i = 0u; i < VDOG_CATALOG_ACTIVE_SCAN_MAX + 1u; ++i) {
        char id[VDOG_SEG_ID_CHARS + 1u];
        char path[VDOG_SD_PATH_MAX + 1u];
        b_id(id, i);
        snprintf(path, sizeof(path), PUB_CLIPS_PREFIX "%s", id);
        TEST_ASSERT_EQUAL_INT(0, ffs_seed_dir(path));
    }
    b_drive();
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_CAT_SCAN_INCOMPLETE, B_last_catalog_rc);
    TEST_ASSERT_TRUE(B_salvage_calls >= 1u);
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE,
                          vdog_segment_state(seg_writer()));
}

void test_boot_a03_unlicensed_old_routes_to_salvage(void)
{
    b_up();
    b_seed_journal(B_J, 1u, 1ull);
    b_seed_journal(B_O, 1u, 2ull); /* .old with NO sealing intent */
    b_drive();
    /* The settle refused (STATE) rather than deleting, salvage
     * rebuilt and removed the .old, and the re-settle was clean. */
    TEST_ASSERT_TRUE(B_settle_calls >= 2u);
    TEST_ASSERT_TRUE(B_salvage_calls >= 1u);
    TEST_ASSERT_EQUAL_INT(0, b_exists(B_O));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, B_last_settle_rc);
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE,
                          vdog_segment_state(seg_writer()));
}

void test_boot_a05_licensed_settle_multi_grant(void)
{
    char last_id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t olen;
    b_up();
    /* E-6 shape: journal absent, .old holds 130 rows (>64-line
     * grant, so the cold scan parks twice) with a sealing intent. */
    b_seed_journal(B_O, 130u, 2ull);
    TEST_ASSERT_NOT_NULL(ffs_find(B_O));
    olen = ffs_find(B_O)->size;
    TEST_ASSERT_TRUE(olen > 0ull);
    b_id(last_id, 129u);
    b_token(B_I, (uint64_t)olen, 130ull, (uint64_t)olen, 130ull,
            last_id, 2ull + 129ull);
    b_drive();
    TEST_ASSERT_TRUE(B_settle_calls >= 3u);
    TEST_ASSERT_EQUAL_INT(1, b_exists(B_J)); /* promoted */
    TEST_ASSERT_EQUAL_INT(0, b_exists(B_O));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, B_last_settle_rc);
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE,
                          vdog_segment_state(seg_writer()));
}
#endif /* ESP_PLATFORM */
