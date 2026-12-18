/*
 * C++ consumption smoke test for the Stage 1.8 storage-policy header
 * (docs/plans/1.8-assignment.md §7.1): a C++ integration TU — the shape the
 * later Stage 2 status route will be — must see the caller-owned instance,
 * the status projection, the frozen policy constants and the extern "C" API
 * without any FatFs or platform type crossing the seam, and must be able to
 * ask the pure arithmetic face with no card at all.
 */
#include <cstring>

#include "vdog_pruner.h"
#include "vdog_prune_old.h"
#include "vdog_sd.h"

extern "C" int vdog_pruner_cpp_smoke(void);

extern "C" int vdog_pruner_cpp_smoke(void)
{
    vdog_pruner_t pruner;
    vdog_pruner_status_t st;
    vdog_pruner_cfg_t cfg;

    std::memset(&pruner, 0, sizeof(pruner));
    std::memset(&st, 0, sizeof(st));
    std::memset(&cfg, 0, sizeof(cfg));

    /* the frozen policy numbers interfaces.md §4 projects from */
    if (VDOG_PRUNER_REGISTER_K != 8u ||
        VDOG_PRUNER_DEFAULT_MAX_DELETIONS != 4u) {
        return 1;
    }
    if (VDOG_PRUNER_LEASE_SLOTS != 2u || VDOG_PRUNER_MAX_DOWNLOADERS != 1u ||
        VDOG_PRUNER_LEASE_DEFAULT_S != 300u ||
        VDOG_PRUNER_LEASE_MAX_S != 3600u) {
        return 2;
    }
    if (VDOG_PRUNER_MAX_CLIPS_PER_EVENT != 10u ||
        VDOG_PRUNER_EVENT_ID_CHARS != 36u) {
        return 3;
    }
    /* the reserved error block stays where the contract puts it */
    if (VDOG_ERR_PRUNER_STATE != -140 || VDOG_ERR_PRUNER_RANGE != -141 ||
        VDOG_ERR_PRUNER_TOMBSTONE != -145 ||
        VDOG_ERR_PRUNER_NOT_FOUND != -155) {
        return 4;
    }
    if (std::strcmp(VDOG_PRUNER_FAULT_NO_EVICTABLE, "NO_EVICTABLE_SPACE") !=
        0) {
        return 5;
    }
    /* the two-bundle bar is arithmetic the C++ side may quote, and it needs
     * no card: a zero unit answers 0 (the caller refuses), 4 KiB answers the
     * pinned production figure. */
    if (vdog_pruner_bundle_max_bytes(0u) != 0ull) {
        return 6;
    }
    if (vdog_pruner_bundle_max_bytes(4096u) != 271368192ull) {
        return 7;
    }
    /* argument gates answer without a card (no dereference, no I/O) */
    if (vdog_pruner_init(nullptr, nullptr, nullptr, nullptr) !=
        VDOG_ERR_INVALID_ARG) {
        return 8;
    }
    if (vdog_pruner_eval(&pruner, &st) != VDOG_ERR_INVALID_ARG) {
        return 9;
    }
    /* [R6-#3] DISCLOSED RE-PIN: a NULL context is an argument error, which
     * is what the face this adapter wraps (vdog_pruner_admit_segment) has
     * always answered for the same argument. STATE now means only "a pruner,
     * but not answerable right now". */
    if (vdog_pruner_headroom_cb(nullptr) != VDOG_ERR_INVALID_ARG) {
        return 10;
    }
    /* Stage 1.8B: the compaction surface is visible to C++ with the same
     * frozen names and tunables, and its three doors answer the argument
     * gate with no card and no latch taken (docs/plans/1.8b-assignment.md
     * §4.1: the published surface is the whole contract). */
    if (std::strcmp(VDOG_PRUNE_OLD_JOURNAL_NAME, "catalog.jsonl") != 0 ||
        std::strcmp(VDOG_PRUNE_OLD_SWAP_NAME, "catalog.jsonl.old") != 0 ||
        std::strcmp(VDOG_PRUNE_OLD_SCRATCH_NAME,
                    "catalog.jsonl.swap.tmp") != 0 ||
        std::strcmp(VDOG_PRUNE_OLD_INTENT_NAME,
                    "catalog.jsonl.old.intent") != 0) {
        return 11;
    }
    if (VDOG_PRUNE_OLD_SETTLE_OPS != 12u ||
        VDOG_PRUNE_OLD_STACK_MAX != 2048u ||
        VDOG_PRUNE_OLD_INTENT_MAX != 256u ||
        VDOG_PRUNE_OLD_MIN_DEAD_ROWS != 64u ||
        VDOG_PRUNE_OLD_WASTE_DIVISOR != 8u ||
        VDOG_PRUNE_OLD_MIN_DEAD_BYTES != 4096u ||
        VDOG_PRUNE_OLD_LINES_PER_CALL != 32u) {
        return 12;
    }
    if (vdog_pruner_compact(nullptr, nullptr) != VDOG_ERR_INVALID_ARG ||
        vdog_pruner_compact_settle(nullptr, nullptr) !=
            VDOG_ERR_INVALID_ARG) {
        return 13;
    }
    if (vdog_pruner_rotation_state(nullptr, nullptr, nullptr) !=
        VDOG_ERR_INVALID_ARG) {
        return 14;
    }
    return 0;
}
