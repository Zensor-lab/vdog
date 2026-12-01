/*
 * C++ consumption smoke test for the segment writer headers (package
 * 1.5, plan §4.5): a C++ integration TU must see the writer's config,
 * final-handoff and metrics types and the extern "C" API, without
 * pulling any media dependency beyond the portable seam.
 */
#include <cstring>

#include "vdog_hash.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

extern "C" int vdog_segment_cpp_smoke(void);

static int cpp_now(void *, uint64_t *out)
{
    *out = 123456789ull;
    return 0;
}

extern "C" int vdog_segment_cpp_smoke(void)
{
    vdog_segment_config_t cfg;
    vdog_segment_final_t fin;
    vdog_segment_metrics_t met;
    vdog_segment_t writer;

    std::memset(&fin, 0, sizeof(fin));
    std::memset(&met, 0, sizeof(met));
    std::memset(&writer, 0, sizeof(writer));
    vdog_segment_config_default(&cfg);
    /* 0-limit fields select the documented defaults at init. */
    if (cfg.duration_target_us != 0ull || cfg.width != 640u) {
        return 1;
    }
    cfg.now_us = &cpp_now;
    if (std::strcmp(VDOG_SEG_CLIP_PREFIX, "/vdog/v1/clips/") != 0) {
        return 2;
    }
    if (vdog_segment_valid_hex_id("0123456789abcdef0123456789abcdef",
                                  VDOG_SEG_ID_HEX_CHARS) != 1) {
        return 3;
    }
    if (vdog_segment_valid_label("0.1.0") != 1) {
        return 4;
    }
    if (vdog_segment_state(&writer) != VDOG_SEGMENT_IDLE) {
        return 5;
    }
    if (vdog_segment_valid_clock_utc("2026-01-02T03:04:05.678Z") != 1) {
        return 6;
    }
    return 0;
}
