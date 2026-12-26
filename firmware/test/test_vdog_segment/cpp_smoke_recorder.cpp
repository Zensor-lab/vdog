#ifndef ESP_PLATFORM
#include <cstring>

#include "vdog_capture.h"
#include "vdog_recorder.h"
#include "vdog_segment.h"

extern "C" int vdog_recorder_cpp_smoke(void);

extern "C" int vdog_recorder_cpp_smoke(void)
{
    vdog_recorder_t r;
    vdog_rec_cfg_t cfg;
    vdog_rec_probes_t probes;
    vdog_rec_telemetry_t tel;

    std::memset(&cfg, 0, sizeof(cfg));
    std::memset(&probes, 0, sizeof(probes));
    std::memset(&tel, 0, sizeof(tel));
    cfg.queue_capacity = 1u;
    cfg.wait_ms = 100u;
    cfg.sync_period_us = 1000000u;
    if (vdog_recorder_init(&r, &cfg, &probes) != VDOG_OK) {
        return 1;
    }
    if (sizeof(vdog_recorder_t) > 1024u ||
        sizeof(vdog_rec_telemetry_t) > 1024u) {
        return 2;
    }
    if (vdog_rec_snapshot(&r, &tel) != VDOG_OK) {
        return 3;
    }
    if (vdog_segment_current_frames((const vdog_segment_t *)0) != 0u) {
        return 4;
    }
    return 0;
}
#endif /* !ESP_PLATFORM */
