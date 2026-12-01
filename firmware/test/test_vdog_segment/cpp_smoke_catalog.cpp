/*
 * C++ consumption smoke test for the Stage 1.6 catalog header
 * (docs/plans/1.6-assignment.md §7.1 [L5]): a C++ integration TU must see
 * the caller-owned instance, the ClipSummary projection, the frozen page
 * bounds and journal names, and the extern "C" API — without any FatFs or
 * platform type crossing the seam.
 */
#include <cstring>

#include "vdog_catalog.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

extern "C" int vdog_catalog_cpp_smoke(void);

extern "C" int vdog_catalog_cpp_smoke(void)
{
    vdog_catalog_t cat;
    vdog_catalog_entry_t entry;
    vdog_catalog_page_info_t page;
    vdog_catalog_cursor_t cur;
    uint64_t order = 0ull;

    std::memset(&cat, 0, sizeof(cat));
    std::memset(&entry, 0, sizeof(entry));
    std::memset(&page, 0, sizeof(page));
    std::memset(&cur, 0, sizeof(cur));

    if (std::strcmp(VDOG_CATALOG_JOURNAL_NAME, "catalog.jsonl") != 0) {
        return 1;
    }
    if (std::strcmp(VDOG_CATALOG_CLIPS_DIR, "clips") != 0) {
        return 2;
    }
    if (std::strcmp(VDOG_CATALOG_MANIFEST_NAME, "manifest.json") != 0) {
        return 3;
    }
    if (VDOG_CATALOG_PAGE_DEFAULT != 50u || VDOG_CATALOG_PAGE_MAX != 100u) {
        return 4;
    }
    if (VDOG_CATALOG_MANIFEST_MIN != 128u ||
        VDOG_CATALOG_MANIFEST_MAX != 16384u) {
        return 5;
    }
    /* the [M1] error block stays in its reserved range */
    if (VDOG_ERR_CAT_LINE_TOO_LONG != -110 ||
        VDOG_ERR_CAT_CURSOR_EXPIRED != -112) {
        return 6;
    }
    /* argument gates answer without a card (no dereference, no I/O) */
    if (vdog_catalog_init(nullptr, nullptr, "/vdog/v1/") != VDOG_ERR_INVALID_ARG) {
        return 7;
    }
    if (vdog_catalog_reserve_order(&cat, &order) != VDOG_ERR_INVALID_ARG) {
        return 8;
    }
    if (vdog_catalog_page(nullptr, &cat, nullptr, 4u, &entry, 4u, &page) !=
        VDOG_ERR_INVALID_ARG) {
        return 9;
    }
    if (vdog_catalog_close_reason_name(VDOG_SEG_CLOSE_SHUTDOWN) == nullptr) {
        return 10;
    }
    if (std::strcmp(vdog_catalog_close_reason_name(VDOG_SEG_CLOSE_OTA),
                   "ota") != 0) {
        return 11;
    }
    return 0;
}
