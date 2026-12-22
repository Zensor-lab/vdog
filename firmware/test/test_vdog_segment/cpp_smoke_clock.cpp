/*
 * C++ consumption smoke test for the Stage 1.9 clock header
 * (docs/plans/1.9-assignment.md §3.2): a C++ integration TU — the shape
 * the later Stage 2 status route will be — must see the caller-owned
 * instance, the frozen error pair and cutover verdicts, the pure mapping
 * faces and the recorder's OWN vdog_seg_clock_t vocabulary (which the
 * clock reuses instead of redefining, D-9) with no platform type crossing
 * the seam, and must be able to ask every face with no card at all.
 *
 * Zero statics and no file-scope object: the .bss delta is exactly zero.
 * It returns the first nonzero verdict and never aborts, so a green
 * suite can never hide it (precedent: cpp_smoke_pruner.cpp).
 */
#include <cstring>

#include "vdog_clock.h"
#include "vdog_segment.h"

extern "C" int vdog_clock_cpp_smoke(void);

extern "C" int vdog_clock_cpp_smoke(void)
{
    vdog_clock_t clock_instance;
    vdog_seg_clock_t snapshot;
    char text[VDOG_SEG_CLOCK_UTC_CHARS + 1u];
    uint64_t epoch_ms = 0xA5A5A5A5ull;

    std::memset(&snapshot, 0xAB, sizeof(snapshot));
    std::memset(text, 0, sizeof(text));

    /* the frozen codes and verdicts are the plan's, in C++ too (§8.2) */
    if (VDOG_ERR_CLOCK_FMT != -158 || VDOG_ERR_CLOCK_JUMP != -159) {
        return 1;
    }
    if (VDOG_CLOCK_DRIFT_PPM_MAX != 1000000u ||
        VDOG_CLOCK_DRIFT_PPM_DEFAULT != 50u) {
        return 2;
    }
    if (VDOG_CLOCK_CUTOVER_NONE != 0u || VDOG_CLOCK_CUTOVER_SRC != 1u ||
        VDOG_CLOCK_CUTOVER_JUMP != 2u || VDOG_CLOCK_CUTOVER_UNC != 3u) {
        return 3;
    }
    if (sizeof(vdog_clock_t) > 256u) {
        return 4;
    }

    /* every argument gate answers INVALID_ARG from C++ as it does in C
     * (H4-5: a refused face writes nothing, which the C battery pins).  */
    if (vdog_clock_init(nullptr, 50u, 1000ull) != VDOG_ERR_INVALID_ARG ||
        vdog_clock_init(&clock_instance, 50u, 0ull) !=
            VDOG_ERR_INVALID_ARG) {
        return 5;
    }
    if (vdog_clock_init(&clock_instance, VDOG_CLOCK_DRIFT_PPM_MAX + 1u,
                        1000ull) != VDOG_ERR_INVALID_ARG) {
        return 6;
    }
    if (vdog_clock_render_utc(0ull, nullptr) != VDOG_ERR_INVALID_ARG ||
        vdog_clock_parse_utc(nullptr, &epoch_ms) != VDOG_ERR_INVALID_ARG) {
        return 7;
    }
    if (vdog_clock_map_hook(nullptr, 0ull, &snapshot) !=
            VDOG_ERR_INVALID_ARG ||
        vdog_clock_snapshot_at(nullptr, 0ull, &snapshot) !=
            VDOG_ERR_INVALID_ARG) {
        return 8;
    }
    if (vdog_clock_cutover_ask(nullptr, &snapshot, 0ull, nullptr, nullptr,
                               nullptr) != VDOG_ERR_INVALID_ARG) {
        return 9;
    }
    if (vdog_clock_advance_floor(nullptr, 1ull) != VDOG_ERR_INVALID_ARG ||
        vdog_clock_error(&clock_instance, nullptr) !=
            VDOG_ERR_INVALID_ARG) {
        return 10;
    }
    if (vdog_clock_map(&clock_instance, 0ull, nullptr, nullptr,
                       nullptr) != VDOG_ERR_INVALID_ARG) {
        return 11;
    }
    if (vdog_clock_accept(&clock_instance, "2026-12-22T10:30:00.000Z",
                          5ull, VDOG_SEG_CLOCK_PHONE, nullptr, nullptr,
                          nullptr, nullptr, nullptr) !=
        VDOG_ERR_INVALID_ARG) {
        return 12;
    }

    /* the accepting faces take their frozen signatures */
    if (vdog_clock_init(&clock_instance, VDOG_CLOCK_DRIFT_PPM_DEFAULT,
                        1000ull) != VDOG_OK) {
        return 13;
    }
    if (vdog_clock_advance_floor(&clock_instance, 1000ull) != VDOG_OK) {
        return 14;
    }

    /* UNKNOWN is the successful ABSENT PAIR, in C++ exactly as in C
     * (§4.3): the recorder's own enum and nullity shape carry it, and
     * the renderer/parser are the exact inverse pair they claim to be. */
    if (vdog_clock_snapshot_at(&clock_instance, 12345ull, &snapshot) !=
        VDOG_OK) {
        return 15;
    }
    if (snapshot.source != VDOG_SEG_CLOCK_UNKNOWN ||
        snapshot.has_utc != 0u || snapshot.has_uncertainty != 0u ||
        snapshot.start_utc[0] != '\0') {
        return 16;
    }
    if (vdog_clock_render_utc(1797935400000ull, text) != VDOG_OK) {
        return 17;
    }
    if (std::strcmp(text, "2026-12-22T10:30:00.000Z") != 0) {
        return 18;
    }
    epoch_ms = 0ull;
    if (vdog_clock_parse_utc(text, &epoch_ms) != VDOG_OK ||
        epoch_ms != 1797935400000ull) {
        return 19;
    }
    epoch_ms = 0ull; /* re-arm the sentinel: "alone" means as left       */
    if (vdog_clock_parse_utc("2026-12-22T10:30:00.00Z", &epoch_ms) !=
        VDOG_ERR_CLOCK_FMT) {
        return 20;
    }
    if (epoch_ms != 0ull) {
        return 21; /* a refused parse leaves its sink alone (§4.1) */
    }
    return 0;
}
