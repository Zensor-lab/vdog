/*
 * C++ consumption smoke test for the Stage 1.7 salvage header
 * (docs/plans/1.7-assignment.md v2 §7.1): a C++ integration TU must see the
 * caller-owned report, the frozen recovery-tree names, the reserved error
 * block and the extern "C" API — with no FatFs or platform type crossing the
 * seam, and with every argument gate answering BEFORE any dereference.
 */
#include <cstring>

#include "vdog_catalog.h"
#include "vdog_salvage.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

extern "C" int vdog_salvage_cpp_smoke(void);

extern "C" int vdog_salvage_cpp_smoke(void)
{
    vdog_salvage_cfg_t cfg;
    vdog_salvage_report_t rep;
    vdog_catalog_t cat;
    vdog_sd_t sd;

    std::memset(&cfg, 0, sizeof(cfg));
    std::memset(&rep, 0, sizeof(rep));
    std::memset(&cat, 0, sizeof(cat));
    std::memset(&sd, 0, sizeof(sd));

    /* the recovery-tree names are frozen (the backend's operator docs quote
     * them verbatim; a rename is a contract break) */
    if (std::strcmp(VDOG_SALVAGE_DIR_REL, "recovery") != 0) {
        return 1;
    }
    /* [R1-2] the plan-ratified Q1/Q2 layout: ONE directory rename into
     * <root>quarantine/<clip_id>/ behind a <root>tombstones/ intent
     * record. A rename of either tree is a contract break.               */
    if (std::strcmp(VDOG_SALVAGE_QUAR_REL, "quarantine") != 0) {
        return 2;
    }
    if (std::strcmp(VDOG_SALVAGE_TOMB_REL, "tombstones") != 0) {
        return 3;
    }
    if (std::strcmp(VDOG_SALVAGE_REPORT_NAME, "report.json") != 0 ||
        std::strcmp(VDOG_SALVAGE_REPORT_TMP, "report.json.tmp") != 0) {
        return 4;
    }
    /* the [Q5] verdicts keep their frozen numbering */
    if (VDOG_SALVAGE_VERDICT_CLEAN != 0 || VDOG_SALVAGE_VERDICT_RECOVERED != 1 ||
        VDOG_SALVAGE_VERDICT_UNRECOVERABLE != 2 ||
        VDOG_SALVAGE_VERDICT_STORAGE_FAULT != 3) {
        return 5;
    }
    /* the Stage 1.7 error block stays inside -120..-129 */
    if (VDOG_ERR_SALVAGE_BASE != -120 || VDOG_ERR_SALVAGE_BUDGET != -120 ||
        VDOG_ERR_SALVAGE_NOT_READY != -129) {
        return 6;
    }
    if (VDOG_SALVAGE_QUARANTINE_MAX != 32u ||
        VDOG_SALVAGE_CANDIDATE_MAX != 64u) {
        return 7;
    }
    /* defaults are the SAFE ones: full verification on, dry run off */
    vdog_salvage_cfg_default(nullptr); /* the null gate must not deref        */
    vdog_salvage_cfg_default(&cfg);
    if (cfg.verify_hash != 1u || cfg.dry_run != 0u ||
        cfg.budget_bytes != 0ull || cfg.max_candidates != 0u ||
        cfg.storage_prefix != nullptr) {
        return 8;
    }
    /* every entry point refuses a bad argument before touching the card */
    if (vdog_salvage_mount(nullptr, &cat, &cfg, &rep) != VDOG_ERR_INVALID_ARG) {
        return 9;
    }
    cfg.storage_prefix = "/vdog/v1/";
    if (vdog_salvage_mount(nullptr, &cat, &cfg, &rep) != VDOG_ERR_INVALID_ARG) {
        return 10;
    }
    if (vdog_salvage_dry_run(nullptr, &cat, &cfg, &rep) !=
        VDOG_ERR_INVALID_ARG) {
        return 11;
    }
    cfg.verify_hash = 0u; /* [Q5] a pass without full SHA-256 refuses       */
    if (vdog_salvage_mount(&sd, &cat, &cfg, &rep) != VDOG_ERR_INVALID_ARG) {
        return 12;
    }
    cfg.verify_hash = 1u;
    cfg.max_candidates = VDOG_SALVAGE_CANDIDATE_MAX + 1u;
    if (vdog_salvage_mount(&sd, &cat, &cfg, &rep) != VDOG_ERR_INVALID_ARG) {
        return 13;
    }
    cfg.max_candidates = 0u;
    cfg.storage_prefix = "/vdog/v1"; /* no trailing separator                 */
    if (vdog_salvage_mount(&sd, &cat, &cfg, &rep) != VDOG_ERR_INVALID_ARG) {
        return 14;
    }
    if (vdog_salvage_report_write(nullptr, &cat, &rep) !=
        VDOG_ERR_INVALID_ARG) {
        return 15;
    }
    /* the report is a caller-owned POD the integrator can keep static */
    rep.verdict = VDOG_SALVAGE_VERDICT_CLEAN;
    rep.candidate[VDOG_SALVAGE_CANDIDATE_MAX - 1u].published = 1u;
    if (rep.candidate[0].published != 0u || rep.first_error != 0) {
        return 16;
    }
    return 0;
}
