/*
 * C++ consumption smoke test for the Stage 1.6 finalizer header
 * (docs/plans/1.6-assignment.md §7.1 [L5]): a C++ integration TU must see
 * the publish job/result types, the step bitmask and the extern "C" API
 * without pulling any FatFs or platform dependency through the seam.
 */
#include <cstring>

#include "vdog_catalog.h"
#include "vdog_finalizer.h"
#include "vdog_segment.h"

extern "C" int vdog_finalizer_cpp_smoke(void);

extern "C" int vdog_finalizer_cpp_smoke(void)
{
    vdog_publish_job_t job;
    vdog_publish_result_t res;
    vdog_segment_final_t fin;

    std::memset(&job, 0, sizeof(job));
    std::memset(&res, 0, sizeof(res));
    std::memset(&fin, 0, sizeof(fin));
    job.final = &fin;
    job.firmware_version = "0.1.0";
    job.hardware_revision = "xiao-esp32s3-sense-proto-a";
    job.dropped_frames_total = 0ull;

    if (std::strcmp(VDOG_PUB_PAYLOAD_NAME, "video.mjpg") != 0) {
        return 1;
    }
    if (std::strcmp(VDOG_PUB_INDEX_NAME, "frames.jsonl") != 0) {
        return 2;
    }
    if (std::strcmp(VDOG_PUB_MANIFEST_NAME, "manifest.json") != 0) {
        return 3;
    }
    if (std::strcmp(VDOG_PUB_ACTIVE_NAME, "active.json") != 0) {
        return 4;
    }
    if (VDOG_PUB_STEP_ALL != 0x3Fu || VDOG_PUB_AT_VALIDATE != 1) {
        return 5;
    }
    /* the [M1] error block stays in its reserved range */
    if (VDOG_ERR_FIN_NO_DIR != -100 || VDOG_ERR_FIN_STATE != -104) {
        return 6;
    }
    /* NULL arguments are refused, never dereferenced */
    if (vdog_publish_clip(nullptr, nullptr, &job, &res) != VDOG_ERR_INVALID_ARG) {
        return 7;
    }
    if (vdog_manifest_measure(&job, nullptr) != VDOG_ERR_INVALID_ARG) {
        return 8;
    }
    if (vdog_segment_valid_label("0.1.0") != 1) {
        return 9;
    }
    return 0;
}
