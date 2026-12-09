/*
 * vdog_pruner.c — Stage 1.8 (docs/plans/1.8-assignment.md).
 *
 * Storage accounting (plan §4) plus the bounded catalog walk that feeds it.
 * The protection authorities (§5.3-§5.5) and the eviction transaction
 * (§5.2) are the next two work packages of this same stage and land in the
 * same pull request; the pieces they share with the accounting — the
 * arithmetic, the geometry gate, the state machine and pru_prove_clip()
 * [H4] — live HERE, in the one module the plan deliberately keeps together
 * (§4.0), so a second reader of "may this clip go?" can never be written.
 *
 * Discipline this file keeps:
 *   - capacity arithmetic lives in ONE place (§4.1): the five primitives
 *     below. No bare +, - or * touches a capacity figure elsewhere in the
 *     file, and an overflow is never wrapped — it answers
 *     VDOG_ERR_PRUNER_RANGE and the caller refuses.
 *   - the clock is never read (§5.1): there is no clock call in this file at
 *     all, which is stronger than "none in the eviction path".
 *   - O(1) RAM [H1]: the only file-scope state is the re-entrancy latch, the
 *     stamp of the instance holding it and the stamp counter — 12 bytes,
 *     inside the <= 16 B the plan allows. Every buffer lives in the
 *     caller-owned instance.
 *   - nothing is estimated: a volume figure comes from the card, a geometry
 *     figure from qualification, a reclaim credit from what the card gives
 *     back. When one cannot be answered, this module REFUSES.
 */

#include <string.h>

#include "vdog_finalizer.h" /* VDOG_PUB_MANIFEST_MAX: a frozen bound [H3]  */
#include "vdog_pruner.h"

/* ---- the one latch (§5.1, §8 [H1]) -------------------------------------
 * The bit, plus the stamp of the instance that holds it: a nested call is a
 * bug that must be REPORTED as VDOG_ERR_PRUNER_STATE rather than silently
 * re-entered, and a second instance can never be mistaken for the first.
 * These three words are the whole file-scope .bss. */
static uint32_t s_pru_busy;
static uint32_t s_pru_owner;
static uint32_t s_pru_stamp;

/* ---- capacity arithmetic lives here and only here (§4.1) -------------- */

static int pru_add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (b > 0xFFFFFFFFFFFFFFFFull - a) {
        return -1; /* would wrap: the caller answers RANGE and refuses      */
    }
    *out = a + b;
    return 0;
}

static uint64_t pru_sub_saturating(uint64_t a, uint64_t b)
{
    return (a > b) ? (a - b) : 0ull;
}

static int pru_mul_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0ull && b > (0xFFFFFFFFFFFFFFFFull / a)) {
        return -1;
    }
    *out = a * b;
    return 0;
}

static int pru_div_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (b == 0ull) {
        return -1;
    }
    *out = a / b;
    return 0;
}

/* (x / c + (x % c != 0)) * c with the multiply checked: the plan's own
 * spelling, and no reachable term overflows at any legal c. */
static int pru_round_up(uint64_t x, uint64_t c, uint64_t *out)
{
    uint64_t units;
    uint64_t extra;

    if (c == 0ull) {
        return -1;
    }
    units = x / c;
    extra = ((x % c) != 0ull) ? 1ull : 0ull;
    if (units > 0xFFFFFFFFFFFFFFFFull - extra) {
        return -1;
    }
    units += extra;
    return pru_mul_u64(units, c, out);
}

/* ---- the bundle (§4.2) ---------------------------------------------------
 * Every term is a frozen bound already in the tree (media-format §2/§5): no
 * invented sizes. A finalized clip is a DIRECTORY (one allocation of its own,
 * which is exactly what removing a tree does not give back until the
 * directory goes) plus TWO journal rows (the reserve row and the clip row —
 * the price 1.6 round 4 pinned as t_wired_zero, where a zero journal is
 * priced as the reserve line PLUS the publication of both lines). [H3]
 * folded both facts in, because an understated threshold is how a card
 * starts meeting "headroom" it does not have.
 *
 * The constant form and the runtime form are the SAME arithmetic: the first
 * exists so the threshold itself is a compile-time claim, the second so a
 * test can pin the figure and watch a dropped term move it by exactly that
 * term (T-2). */
#define PRU_ROUNDED(x, c)                                                  \
    ((((x) / (uint64_t)(c)) + (((x) % (uint64_t)(c)) != 0ull))             \
     * (uint64_t)(c))

#define VDOG_PRUNER_BUNDLE_4KIB                                            \
    (PRU_ROUNDED(VDOG_SEG_PAYLOAD_MAX, 4096ull)                             \
     + PRU_ROUNDED(VDOG_SEG_INDEX_MAX, 4096ull)                             \
     + PRU_ROUNDED(VDOG_PUB_MANIFEST_MAX, 4096ull)                          \
     + PRU_ROUNDED(VDOG_SEG_ACTIVE_MAX, 4096ull)                            \
     + PRU_ROUNDED(2ull * VDOG_CATALOG_LINE_MAX, 4096ull)                   \
     + 4096ull                                                              \
     + (uint64_t)VDOG_PRUNE_MARGIN_BYTES)

/* Two maximum allocated complete bundles (firmware.md §5). The two payloads
 * ALONE are 2 x 268,435,456 = 536,870,912 B = 512 MiB to the byte, which is
 * precisely why "512 MiB" is not the bar: the index maxima, the manifest, the
 * active record, the two journal rows, the directory allocation and the
 * margin are what lift it above that. Delete a term and this stops
 * compiling. The assert lives in the .c ONLY: the core headers are consumed
 * by the cpp_smoke_*.cpp TUs and this tree uses no static_assert today. */
_Static_assert(2ull * VDOG_PRUNER_BUNDLE_4KIB > (512ull * 1024ull * 1024ull),
               "the two-bundle bar must exceed two maximum payloads");

uint64_t vdog_pruner_bundle_max_bytes(uint32_t bytes_per_cluster)
{
    const uint64_t c = (uint64_t)bytes_per_cluster;
    uint64_t sum = 0ull;
    uint64_t term;

    if (c == 0ull) {
        return 0ull; /* no unit: no bundle. The caller refuses (§4.2).      */
    }
    /* Terms in §4.2's order. Any failure answers 0, which a mounted-volume
     * caller reads as "cannot answer" and refuses on. */
    if (pru_round_up(VDOG_SEG_PAYLOAD_MAX, c, &term) != 0) {
        return 0ull;
    }
    if (pru_add_u64(sum, term, &sum) != 0) {
        return 0ull;
    }
    if (pru_round_up(VDOG_SEG_INDEX_MAX, c, &term) != 0) {
        return 0ull;
    }
    if (pru_add_u64(sum, term, &sum) != 0) {
        return 0ull;
    }
    if (pru_round_up(VDOG_PUB_MANIFEST_MAX, c, &term) != 0) {
        return 0ull;
    }
    if (pru_add_u64(sum, term, &sum) != 0) {
        return 0ull;
    }
    if (pru_round_up(VDOG_SEG_ACTIVE_MAX, c, &term) != 0) {
        return 0ull;
    }
    if (pru_add_u64(sum, term, &sum) != 0) {
        return 0ull;
    }
    /* TWO rows per finalized clip [H3], budgeted as one rounded pair. */
    if (pru_round_up(2ull * (uint64_t)VDOG_CATALOG_LINE_MAX, c, &term) != 0) {
        return 0ull;
    }
    if (pru_add_u64(sum, term, &sum) != 0) {
        return 0ull;
    }
    if (pru_add_u64(sum, c, &sum) != 0) {
        return 0ull; /* the clip DIRECTORY: one allocation of its own [H3]  */
    }
    /* the declared, explicitly NOT yet qualified margin (§4.2 [Q6])      */
    if (pru_add_u64(sum, (uint64_t)VDOG_PRUNE_MARGIN_BYTES, &sum) != 0) {
        return 0ull;
    }
    return sum;
}

/* The mounted-volume geometry gate (§4.2 [L1][Q4]). Zero is what an
 * unmounted or unqualified handle reports, and is illegal here by
 * construction: the pruner REFUSES rather than assume 4 KiB. */
static int pru_unit_is_legal(uint32_t c)
{
    if (c < 512u || c > 65536u) {
        return 0;
    }
    return ((c & (c - 1u)) == 0u) ? 1 : 0;
}

/* ---- latching ------------------------------------------------------------ */

static int pru_enter(vdog_pruner_t *p)
{
    if (s_pru_busy != 0u) {
        return -1; /* nested, whatever the owner claim says                  */
    }
    s_pru_busy = 1u;
    s_pru_owner = p->stamp;
    return 0;
}

static void pru_leave(void)
{
    s_pru_busy = 0u;
    s_pru_owner = 0u;
}

static int pru_live(const vdog_pruner_t *p)
{
    return (p != NULL && p->magic == VDOG_PRUNER_MAGIC) ? 1 : 0;
}

/* ---- path helpers -------------------------------------------------------- */

/* <root><rel> through the catalog's ONE derivation (never a hand-built
 * path); the card's own recording gate then judges the result. */
static int pru_path(const vdog_catalog_t *cat, const char *rel, char *out,
                    size_t cap)
{
    return (vdog_catalog_rel_path(cat, rel, out, cap) == 0) ? 0 : -1;
}

/* "<dir>/<name>" with an explicit bound: no formatting library in core. */
static int pru_join(const char *dir, const char *name, char *out, size_t cap)
{
    size_t dl = strlen(dir);
    size_t nl = strlen(name);

    if (dl + 1u + nl + 1u > cap) {
        return -1;
    }
    memcpy(out, dir, dl);
    out[dl] = '/';
    memcpy(out + dl + 1u, name, nl + 1u);
    return 0;
}

/* <root>clips/<clip_id>/<name>. The id passes the catalog's own gate first:
 * a name this module did not validate is never pathed. */
static int pru_clip_file(const vdog_pruner_t *p, const char *clip_id,
                         const char *name, char *out, size_t cap)
{
    char dir[VDOG_SD_PATH_MAX + 1u];

    if (vdog_catalog_id_ok(clip_id) != 1) {
        return -1;
    }
    if (vdog_catalog_clip_dir_path(p->cat, clip_id, dir, sizeof(dir)) != 0) {
        return -1;
    }
    return pru_join(dir, name, out, cap);
}

/* <root>tombstones/<clip_id>.json — the deletion intent, and with it the
 * point of no return (§5.2 T2). */
static int pru_tomb_file(const vdog_pruner_t *p, const char *clip_id,
                         char *out, size_t cap)
{
    char dir[VDOG_SD_PATH_MAX + 1u];
    char base[VDOG_SD_NAME_MAX];
    size_t il = strlen(clip_id);

    if (vdog_catalog_id_ok(clip_id) != 1) {
        return -1;
    }
    if (il + 6u > sizeof(base)) {
        return -1;
    }
    if (pru_path(p->cat, "tombstones", dir, sizeof(dir)) != 0) {
        return -1;
    }
    memcpy(base, clip_id, il);
    memcpy(base + il, ".json", 6u);
    return pru_join(dir, base, out, cap);
}

/* ---- the budgeted stat ---------------------------------------------------
 * Every stat this module makes is charged against the caller's per-call
 * grant; when the grant is spent the walk PARKS rather than answer from an
 * assumption. A driver refusal maps to VDOG_ERR_PRUNER_CARD: the walk stops
 * and reports it, it never guesses. A MISS is a successful stat (the plan's
 * own enumeration convention), and a driver-level NOT_FOUND is treated as
 * the same honest absence the catalog's own proof applies. */
#define PRU_PROVE_STATS 5u /* payload, index, manifest, tombstone, active   */

typedef struct {
    uint32_t stats_left;
    uint32_t stats_used;
} pru_budget_t;

static int pru_stat(const vdog_pruner_t *p, pru_budget_t *b, const char *path,
                    uint8_t *exists, uint8_t *is_dir, uint64_t *size)
{
    vdog_sd_stat_t st;
    int rc;

    if (b->stats_left < 1u) {
        return VDOG_ERR_PRUNER_BUDGET;
    }
    b->stats_left--;
    b->stats_used++;
    memset(&st, 0, sizeof(st));
    rc = vdog_sd_stat(p->sd, path, &st);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        *exists = 0u;
        *is_dir = 0u;
        *size = 0ull;
        return VDOG_OK;
    }
    if (rc != VDOG_OK) {
        return VDOG_ERR_PRUNER_CARD;
    }
    *exists = st.exists;
    *is_dir = st.is_dir;
    *size = st.size;
    return VDOG_OK;
}

/* ---- pru_prove_clip() [H4]: the ONE "is this a clip?" authority ----------
 *
 * vdog_catalog_manifest_probe() alone only PARSES manifest.json: unlike the
 * catalog's own completeness rule it never looks at the media, so calling it
 * "proof" of media it never saw would be the exact defect class this project
 * keeps closing (one durable fact, two readers, two answers). This is the
 * shared face for the eviction walk, for pin and for lease grant, and it
 * requires ALL of:
 *   - a canonical manifest the ONE matcher accepts, bound figure-for-figure
 *     to the journal row that names the clip — capture_order, frame_count,
 *     bytes == payload + index, duration_us, recovered, start_utc — the same
 *     binding cat_clip_complete applies. A row whose manifest disagrees is
 *     therefore HIDDEN here, not argued about, and never reaches the
 *     register [B3];
 *   - video.mjpg present as a non-directory at EXACTLY the declared payload
 *     size, and frames.jsonl at EXACTLY the declared index size;
 *   - <root>tombstones/<clip_id>.json ABSENT: a clip some pass already
 *     decided to destroy is not this pass's to price, pin or lease.
 * Anything else proves nothing: VDOG_OK with *alloc_out == 0.
 *
 * On success *alloc_out carries clip_alloc_bytes (§4.3 [H3]) — five
 * allocations for a five-object tree, in the SAME unit the card's own
 * allocated figure uses, so the buckets reconcile against the card instead
 * of drifting. It stays a PROJECTION: the only figure ever credited as
 * reclaimed is what the card reports afterwards (§5.2 T4). */
static int pru_prove_clip(const vdog_pruner_t *p, pru_budget_t *b,
                          const char *clip_id, uint8_t row_is_claim,
                          uint64_t row_order,
                          const vdog_catalog_entry_t *row,
                          vdog_manifest_facts_t *facts, uint64_t *alloc_out)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    const uint64_t c = (uint64_t)p->unit_bytes;
    uint64_t manifest_size = 0ull;
    uint64_t active_size = 0ull;
    uint64_t alloc = 0ull;
    uint8_t exists = 0u;
    uint8_t is_dir = 0u;
    uint8_t ok = 0u;
    uint64_t size = 0ull;
    uint64_t term;
    int rc;

    if (facts != NULL) {
        memset(facts, 0, sizeof(*facts));
    }
    if (alloc_out != NULL) {
        *alloc_out = 0ull;
    }
    if (vdog_catalog_id_ok(clip_id) != 1) {
        return VDOG_OK; /* not one of ours: proves nothing, is not an error  */
    }
    if (b->stats_left < PRU_PROVE_STATS) {
        return VDOG_ERR_PRUNER_BUDGET; /* park BEFORE deciding anything     */
    }
    rc = vdog_catalog_manifest_probe(p->sd, p->cat, clip_id, facts, &ok);
    if (rc != VDOG_OK) {
        return VDOG_ERR_PRUNER_CARD;
    }
    if (ok == 0u) {
        return VDOG_OK; /* not a canonical manifest: it proves nothing       */
    }
    if (row_is_claim != 0u) {
        if (row == NULL || row_order != facts->capture_order ||
            row->frame_count != facts->frame_count ||
            row->duration_us != facts->duration_us ||
            row->recovered != facts->recovered ||
            row->bytes != (facts->payload_bytes + facts->index_bytes) ||
            strcmp(row->start_utc, facts->start_utc) != 0) {
            return VDOG_OK; /* hidden by completeness [B3]                   */
        }
    }
    if (pru_clip_file(p, clip_id, VDOG_CATALOG_PAYLOAD_NAME, path,
                      sizeof(path)) != 0) {
        return VDOG_OK;
    }
    rc = pru_stat(p, b, path, &exists, &is_dir, &size);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists == 0u || is_dir != 0u || size != facts->payload_bytes) {
        return VDOG_OK;
    }
    if (pru_clip_file(p, clip_id, VDOG_CATALOG_INDEX_NAME, path,
                      sizeof(path)) != 0) {
        return VDOG_OK;
    }
    rc = pru_stat(p, b, path, &exists, &is_dir, &size);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists == 0u || is_dir != 0u || size != facts->index_bytes) {
        return VDOG_OK;
    }
    /* The manifest's OWN on-card size, never its own files claim: a claim
     * is not a measurement. */
    if (pru_clip_file(p, clip_id, VDOG_CATALOG_MANIFEST_NAME, path,
                      sizeof(path)) != 0) {
        return VDOG_OK;
    }
    rc = pru_stat(p, b, path, &exists, &is_dir, &size);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists == 0u || is_dir != 0u) {
        return VDOG_OK;
    }
    manifest_size = size;
    /* a live deletion intent above this clip means it is already doomed */
    if (pru_tomb_file(p, clip_id, path, sizeof(path)) != 0) {
        return VDOG_OK;
    }
    rc = pru_stat(p, b, path, &exists, &is_dir, &size);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists != 0u) {
        return VDOG_OK; /* tombstone-owned: NOT this module's to take        */
    }
    /* active.json may legitimately still be there (1.6 [Q2] made its removal
     * non-fatal): charged when present, omitted when absent (§4.3 [H3]). */
    if (pru_clip_file(p, clip_id, VDOG_CATALOG_ACTIVE_NAME, path,
                      sizeof(path)) != 0) {
        return VDOG_OK;
    }
    rc = pru_stat(p, b, path, &exists, &is_dir, &size);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists != 0u && is_dir == 0u) {
        active_size = size;
    }
    /* clip_alloc_bytes (§4.3 [H3]): five allocations, the card's own unit. */
    if (pru_round_up(facts->payload_bytes, c, &term) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (pru_add_u64(alloc, term, &alloc) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (pru_round_up(facts->index_bytes, c, &term) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (pru_add_u64(alloc, term, &alloc) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (pru_round_up(manifest_size, c, &term) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (pru_add_u64(alloc, term, &alloc) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (active_size != 0ull) {
        if (pru_round_up(active_size, c, &term) != 0) {
            return VDOG_ERR_PRUNER_RANGE;
        }
        if (pru_add_u64(alloc, term, &alloc) != 0) {
            return VDOG_ERR_PRUNER_RANGE;
        }
    }
    if (pru_add_u64(alloc, c, &alloc) != 0) { /* the clip DIRECTORY */
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (alloc_out != NULL) {
        *alloc_out = alloc;
    }
    return VDOG_OK;
}

/* ---- protection predicates (§5.3) ----------------------------------------
 * ONE function per source answers its own question for the bucket pass, the
 * page projection and (in WP-3) the T1 guard, so the same fact can never be
 * read two ways. The caches they consult are the bounded mirrors of the
 * durable pin records (§5.4) and the RAM lease slots (§5.5). */
static uint8_t pru_is_pinned(const vdog_pruner_t *p, const char *clip_id)
{
    uint32_t i;

    for (i = 0u; i < VDOG_PRUNER_PIN_CLIPS; ++i) {
        if (p->pclip[i].used != 0u && p->pclip[i].refcount != 0u &&
            strcmp(p->pclip[i].clip_id, clip_id) == 0) {
            return 1u;
        }
    }
    return 0u;
}

static uint8_t pru_is_leased(const vdog_pruner_t *p, const char *clip_id)
{
    uint32_t i;

    for (i = 0u; i < VDOG_PRUNER_LEASE_SLOTS; ++i) {
        if (p->lease[i].used != 0u &&
            strcmp(p->lease[i].clip_id, clip_id) == 0) {
            return 1u;
        }
    }
    return 0u;
}

static uint8_t pru_is_active(const vdog_pruner_t *p, const char *clip_id)
{
    return (p->have_active != 0u &&
            strcmp(p->active_clip_id, clip_id) == 0) ? 1u : 0u;
}

/* The active clip's price (§4.3 [H3]): exactly active.json, video.mjpg.part
 * and frames.jsonl.part plus one allocation for the directory, absent files
 * charging zero. It is never pinned and never a candidate (§5.3), so it can
 * neither vanish from the identity nor be counted twice. */
static int pru_price_active(const vdog_pruner_t *p, pru_budget_t *b,
                            uint64_t *out_bytes, uint8_t *out_present)
{
    static const char *const names[3] = {
        VDOG_CATALOG_ACTIVE_NAME, "video.mjpg.part", "frames.jsonl.part"
    };
    const uint64_t c = (uint64_t)p->unit_bytes;
    uint64_t total = 0ull;
    uint8_t present = 0u;
    uint32_t i;

    *out_bytes = 0ull;
    *out_present = 0u;
    if (p->have_active == 0u) {
        return VDOG_OK;
    }
    for (i = 0u; i < 3u; ++i) {
        char path[VDOG_SD_PATH_MAX + 1u];
        uint8_t exists = 0u;
        uint8_t is_dir = 0u;
        uint64_t size = 0ull;
        uint64_t term;
        int rc;

        if (pru_clip_file(p, p->active_clip_id, names[i], path,
                          sizeof(path)) != 0) {
            return VDOG_ERR_PRUNER_RANGE;
        }
        rc = pru_stat(p, b, path, &exists, &is_dir, &size);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (exists == 0u || is_dir != 0u) {
            continue; /* absent files charge zero                            */
        }
        present = 1u;
        if (pru_round_up(size, c, &term) != 0) {
            return VDOG_ERR_PRUNER_RANGE;
        }
        if (pru_add_u64(total, term, &total) != 0) {
            return VDOG_ERR_PRUNER_RANGE;
        }
    }
    if (present != 0u && pru_add_u64(total, c, &total) != 0) {
        return VDOG_ERR_PRUNER_RANGE; /* its directory                        */
    }
    *out_bytes = total;
    *out_present = present;
    return VDOG_OK;
}

/* ---- the bounded oldest-K register (§5.2) --------------------------------
 * The candidate set Phase A fills and Phase B drains, so a 10 TB card costs
 * the same RAM as a 4 GiB one [H1]. Entries are keyed by clip_id: a clip
 * already registered is never registered twice, which is also what stops one
 * pair being counted as an order collision twice. */
static int pru_register_index_of(const vdog_pruner_t *p, const char *clip_id)
{
    uint32_t i;

    for (i = 0u; i < VDOG_PRUNER_REGISTER_K; ++i) {
        if (p->candidates[i].used != 0u &&
            strcmp(p->candidates[i].clip_id, clip_id) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* The TOTAL order §5.2 pins: ascending capture_order, ties on clip_id. */
static int pru_order_before(uint64_t a_order, const char *a_id,
                            uint64_t b_order, const char *b_id)
{
    if (a_order != b_order) {
        return a_order < b_order;
    }
    return strcmp(a_id, b_id) < 0;
}

static void pru_buckets_reset(vdog_pruner_t *p)
{
    p->protected_bytes = 0ull;
    p->rolling_bytes = 0ull;
    p->overhead_bytes = 0ull;
    p->sum_unprotected_duration_us = 0ull;
    p->dead_rows = 0ull;
    p->active_clip_bytes = 0ull;
    p->order_collisions_seen = 0u;
    p->scanned_lines = 0u;
    p->register_live = 0u;
    p->register_next = 0u;
    memset(p->candidates, 0, sizeof(p->candidates));
}

/* Clears the completed-scan claim: the entry point any actor that changes
 * eligibility calls (the writer naming a new active clip now; a pin change,
 * a lease release or an expiry in WP-2/WP-3). Without it a clip that became
 * eligible could stay invisible to a pruner that believes it already walked
 * the journal. */
static void pru_scan_invalidate(vdog_pruner_t *p)
{
    p->accounting_valid = 0u;
    p->scan_complete = 0u;
    p->pass_open = 0u;
    p->scan_offset = 0ull;
    pru_buckets_reset(p);
}

static void pru_register_insert(vdog_pruner_t *p, const char *clip_id,
                                uint64_t order, uint64_t alloc_bytes,
                                uint64_t duration_us)
{
    uint32_t i;
    uint32_t worst = 0u;

    if (pru_register_index_of(p, clip_id) >= 0) {
        return; /* one clip, one entry, one claim                            */
    }
    if (p->register_live < VDOG_PRUNER_REGISTER_K) {
        for (i = 0u; i < VDOG_PRUNER_REGISTER_K; ++i) {
            if (p->candidates[i].used == 0u) {
                break;
            }
        }
        p->register_live++;
    } else {
        /* Full: the newcomer takes part ONLY if it is older than the newest
         * entry held, which is what makes this an OLDEST-K set rather than
         * an arrival-order one. */
        for (i = 0u; i < VDOG_PRUNER_REGISTER_K; ++i) {
            if (i == 0u ||
                pru_order_before(p->candidates[worst].capture_order,
                                 p->candidates[worst].clip_id,
                                 p->candidates[i].capture_order,
                                 p->candidates[i].clip_id)) {
                worst = i;
            }
        }
        if (!pru_order_before(order, clip_id,
                              p->candidates[worst].capture_order,
                              p->candidates[worst].clip_id)) {
            return;
        }
        p->candidates[worst].used = 0u; /* the newest held drops out         */
        i = worst;
    }
    memset(&p->candidates[i], 0, sizeof(p->candidates[i]));
    memcpy(p->candidates[i].clip_id, clip_id, strlen(clip_id) + 1u);
    p->candidates[i].capture_order = order;
    p->candidates[i].alloc_bytes = alloc_bytes;
    p->candidates[i].duration_us = duration_us;
    p->candidates[i].used = 1u;
    /* A genuine tie: two DISTINCT proven clips sharing one number. This is
     * the ONLY thing order_collisions counts [B3] — a manifest that
     * disagrees with its row never reaches here at all. */
    for (i = 0u; i < VDOG_PRUNER_REGISTER_K; ++i) {
        if (p->candidates[i].used != 0u &&
            p->candidates[i].capture_order == order &&
            strcmp(p->candidates[i].clip_id, clip_id) != 0) {
            p->order_collisions_seen++;
            break;
        }
    }
}

/* ---- Phase A: the resumable walk (§5.2, §6.3) ------------------------- */

typedef struct {
    vdog_pruner_t *p;
    pru_budget_t *b;
    uint32_t lines;
} pru_walk_t;

static int pru_line_cb(void *arg, uint8_t trusted, uint8_t is_reserve,
                       uint64_t order, const vdog_catalog_entry_t *entry,
                       uint8_t *stop)
{
    pru_walk_t *w = (pru_walk_t *)arg;
    vdog_pruner_t *p = w->p;
    vdog_manifest_facts_t facts;
    uint64_t alloc = 0ull;
    uint8_t pinned;
    int rc;

    (void)stop;
    w->lines++;
    if (trusted == 0u || is_reserve != 0u) {
        return VDOG_OK; /* a reserve row prices nothing; junk claims nothing */
    }
    rc = pru_prove_clip(p, w->b, entry->clip_id, 1u, order, entry, &facts,
                        &alloc);
    if (rc == VDOG_ERR_PRUNER_BUDGET) {
        /* Park BEFORE this row: the scanner does not advance the offset when
         * the callback refuses, so a later call still sees it. */
        return VDOG_ERR_PRUNER_BUDGET;
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    if (alloc == 0ull) {
        p->dead_rows++; /* a row the card no longer stands behind (§6.3)     */
        return VDOG_OK;
    }
    pinned = pru_is_pinned(p, entry->clip_id);
    /* ONE classification pass, ONE bucket per clip (§4.3): this is the only
     * code that fills any byte total. */
    if (pinned != 0u) {
        if (pru_add_u64(p->protected_bytes, alloc, &p->protected_bytes) != 0) {
            return VDOG_ERR_PRUNER_RANGE;
        }
        return VDOG_OK; /* a pinned clip is never an eviction candidate      */
    }
    if (pru_add_u64(p->rolling_bytes, alloc, &p->rolling_bytes) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (pru_add_u64(p->sum_unprotected_duration_us, facts.duration_us,
                    &p->sum_unprotected_duration_us) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (pru_is_leased(p, entry->clip_id) == 0u &&
        pru_is_active(p, entry->clip_id) == 0u) {
        pru_register_insert(p, entry->clip_id, facts.capture_order, alloc,
                            facts.duration_us);
    }
    return VDOG_OK;
}

/* Walks the journal from the parked offset within the line grant. Answers
 * VDOG_OK with *eof set when the whole journal has been seen, VDOG_OK with
 * *eof clear when a budget (the line grant or the stat grant) parked it, and
 * the primary error otherwise. Never claims more than it did: the caller may
 * only treat *eof == 1 as evidence that "nothing older exists" [B3]. */
static int pru_walk(vdog_pruner_t *p, pru_budget_t *b, uint8_t *eof)
{
    pru_walk_t w;
    char path[VDOG_SD_PATH_MAX + 1u];
    uint32_t remaining = p->cfg.scan_lines_budget;
    int rc;

    *eof = 0u;
    if (vdog_catalog_journal_path(p->cat, path, sizeof(path)) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    w.p = p;
    w.b = b;
    while (remaining > 0u) {
        uint8_t got_eof = 0u;

        w.lines = 0u;
        rc = vdog_catalog_scan_lines_from(p->sd, p->cat, path, &p->scan_offset,
                                         remaining, &got_eof, pru_line_cb, &w);
        if (w.lines > remaining) {
            remaining = 0u; /* the grant is a bound, whatever a cb did       */
        } else {
            remaining -= w.lines;
        }
        /* "lines consumed by the last pass": the count accumulates across
         * the resumed calls of ONE pass and is zeroed when a pass begins.  */
        p->scanned_lines += w.lines;
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            return VDOG_OK; /* the stat grant ran out: parked mid-file       */
        }
        if (rc != VDOG_OK) {
            return rc;
        }
        if (got_eof != 0u) {
            *eof = 1u;
            return VDOG_OK;
        }
        if (w.lines == 0u) {
            return VDOG_OK; /* no progress without eof: parked, not finished */
        }
    }
    return VDOG_OK; /* the line grant is spent: parked, not finished         */
}

/* One accounting pass: the walk, then (only at eof) the active clip's price.
 * Buckets start clean only when no pass is open and the offset is 0, so a
 * resumed pass never double-counts what it already credited itself with. */
static int pru_pass(vdog_pruner_t *p, pru_budget_t *b, uint8_t *eof)
{
    uint64_t active_bytes = 0ull;
    uint8_t active_present = 0u;
    int rc;

    *eof = 0u;
    if (p->pass_open == 0u && p->scan_offset == 0ull) {
        pru_buckets_reset(p);
        p->pass_open = 1u;
    } else if (p->pass_open == 0u) {
        p->pass_open = 1u; /* resuming a pass this instance had closed       */
    }
    rc = pru_walk(p, b, eof);
    if (rc != VDOG_OK || *eof == 0u) {
        p->accounting_valid = 0u;
        p->scan_complete = 0u;
        return rc;
    }
    /* The writer's clip is priced ONCE per completed pass, at the end, so a
     * budget that parked mid-journal can never add it twice. */
    rc = pru_price_active(p, b, &active_bytes, &active_present);
    if (rc != VDOG_OK) {
        p->accounting_valid = 0u;
        p->scan_complete = 0u;
        return (rc == VDOG_ERR_PRUNER_BUDGET) ? VDOG_OK : rc;
    }
    if (active_present != 0u) {
        if (pru_add_u64(p->rolling_bytes, active_bytes,
                        &p->rolling_bytes) != 0) {
            p->accounting_valid = 0u;
            return VDOG_ERR_PRUNER_RANGE;
        }
        p->active_clip_bytes = active_bytes;
    } else {
        p->active_clip_bytes = 0ull;
    }
    p->scan_complete = 1u;
    p->pass_open = 0u;
    p->accounting_valid = 1u;
    /* A closed pass leaves no parked offset behind: the next pass starts at
     * the beginning of the journal, and a status read never shows a byte
     * position for a pass that has finished. */
    p->scan_offset = 0ull;
    return VDOG_OK;
}

/* ---- the volume figure (§4.1) --------------------------------------------
 * One fs_capacity read, mapped through the existing vdog_sd error
 * convention. Nothing here estimates: an unanswered volume or geometry
 * question is an ANSWER (a refusal), never a remembered figure. */
static int pru_ask_volume(vdog_pruner_t *p)
{
    vdog_sd_capacity_t cap;
    int rc = vdog_sd_capacity_refresh(p->sd);

    if (rc == VDOG_ERR_SD_NOT_QUALIFIED) {
        return VDOG_ERR_PRUNER_STATE;   /* the card is not ours to judge     */
    }
    if (rc == VDOG_ERR_SD_NO_ENTRY) {
        return VDOG_ERR_PRUNER_NO_CAPACITY; /* the driver cannot answer      */
    }
    if (rc == VDOG_ERR_SD_CAPACITY) {
        return VDOG_ERR_PRUNER_RANGE;   /* a capacity LIE updates nothing    */
    }
    if (rc != VDOG_OK) {
        return VDOG_ERR_PRUNER_CARD;    /* a fatal driver face (§4.6)        */
    }
    if (vdog_sd_capacity(p->sd, &cap) != 1 || cap.valid == 0u) {
        return VDOG_ERR_PRUNER_NO_CAPACITY;
    }
    if (cap.total_bytes == 0ull || cap.free_bytes > cap.total_bytes) {
        return VDOG_ERR_PRUNER_RANGE;   /* §4.5: never clamped               */
    }
    if (pru_unit_is_legal(cap.bytes_per_cluster) == 0) {
        return VDOG_ERR_PRUNER_NO_CAPACITY; /* never assume 4 KiB [Q4]       */
    }
    p->total_bytes = cap.total_bytes;
    p->free_bytes = cap.free_bytes;
    p->unit_bytes = cap.bytes_per_cluster;
    p->unit_valid = 1u;
    p->mounted = 1u;
    return VDOG_OK;
}

/* Every byte figure a caller reads is derived from that one question, so a
 * REFUSED answer takes back the claim that the last complete pass still
 * describes the card [M2]: the numbers stay in the instance for reporting,
 * and nothing may act on them until a pass completes again. Both doors
 * (eval and admit) behave identically because both ask through here. */
static int pru_read_volume(vdog_pruner_t *p)
{
    const int rc = pru_ask_volume(p);

    if (rc != VDOG_OK) {
        p->accounting_valid = 0u;
        p->scan_complete = 0u;
    }
    return rc;
}

/* ---- the derivation (§4.1, §4.3) ----------------------------------------
 * Pool, allocated, headroom, need and the applied protection limit, all
 * through the checked primitives; then the identity check that turns a card
 * lie or an over-committed book into a refusal instead of a silent zero. */
static int pru_derive(vdog_pruner_t *p)
{
    uint64_t bundle;
    uint64_t sum = 0ull;

    p->pool_bytes = vdog_sd_usable_pool_bytes(p->total_bytes);
    p->allocated_bytes = pru_sub_saturating(p->total_bytes, p->free_bytes);
    bundle = vdog_pruner_bundle_max_bytes(p->unit_bytes);
    if (bundle == 0ull) {
        return VDOG_ERR_PRUNER_NO_CAPACITY;
    }
    if (pru_mul_u64(bundle, 2ull, &p->need_bytes) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    p->headroom_bytes = pru_sub_saturating(p->pool_bytes,
                                           p->allocated_bytes);
    /* applied_protected_limit = min(ceiling, configured, pool - need) */
    p->applied_protected_limit_bytes = VDOG_PROTECTED_CEILING_BYTES;
    if (p->cfg.protected_max_bytes < p->applied_protected_limit_bytes) {
        p->applied_protected_limit_bytes = p->cfg.protected_max_bytes;
    }
    {
        const uint64_t room = pru_sub_saturating(p->pool_bytes,
                                                 p->need_bytes);
        if (room < p->applied_protected_limit_bytes) {
            p->applied_protected_limit_bytes = room; /* a card too small to
                                                      * admit a pin: 0 [B2] */
        }
    }
    /* [H3] the identity: overhead is the residual, so the books are only
     * trustworthy while the two named buckets fit inside the card. */
    if (pru_add_u64(p->protected_bytes, p->rolling_bytes, &sum) != 0) {
        p->accounting_overrun = 1u;
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (sum > p->allocated_bytes) {
        p->accounting_overrun = 1u;     /* named and pinned, never clamped   */
        return VDOG_ERR_PRUNER_RANGE;
    }
    p->accounting_overrun = 0u;
    p->overhead_bytes = pru_sub_saturating(p->allocated_bytes, sum);
    return VDOG_OK;
}

static void pru_classify(vdog_pruner_t *p)
{
    if (p->headroom_bytes >= p->need_bytes) {
        p->state = VDOG_PRUNER_IDLE;
        return;
    }
    /* FULL is the GIVE-UP verdict: it tells the caller pruning CANNOT
     * help and the writer must be refused outright. Only a COMPLETED
     * protection walk may earn it — with the eligibility question never
     * asked (all of WP-1, and every pass that invalidated an earlier
     * answer) the honest verdict is that pruning is OWED. Minting FULL
     * from an unasked question lets a pruner that never looked declare a
     * card unwritable, which is the failure this stage refuses [B1].     */
    if (p->accounting_valid != 0u && p->scan_complete != 0u &&
        p->protection_walk_complete != 0u && p->register_live == 0u) {
        p->state = VDOG_PRUNER_FULL;    /* short, ASKED, nothing eligible    */
        return;
    }
    p->state = VDOG_PRUNER_PRUNING;
}

static void pru_fill_status(const vdog_pruner_t *p, vdog_pruner_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->mounted = p->mounted;
    out->accounting_valid = p->accounting_valid;
    out->accounting_overrun = p->accounting_overrun;
    out->protection_walk_complete = p->protection_walk_complete;
    out->total_bytes = p->total_bytes;
    out->free_bytes = p->free_bytes;
    out->pool_bytes = p->pool_bytes;
    out->allocated_bytes = p->allocated_bytes;
    out->rolling_bytes = p->rolling_bytes;
    out->protected_bytes = p->protected_bytes;
    out->overhead_bytes = p->overhead_bytes;
    out->headroom_bytes = p->headroom_bytes;
    out->need_bytes = p->need_bytes;
    out->applied_protected_limit_bytes = p->applied_protected_limit_bytes;
    out->configured_protected_max_bytes = p->cfg.protected_max_bytes;
    out->max_clip_leases = p->cfg.max_clip_leases;
    out->default_lease_s = p->cfg.default_lease_s;
    out->state = p->state;
    out->fault_code = (p->state == VDOG_PRUNER_FULL)
        ? VDOG_PRUNER_FAULT_NO_EVICTABLE : NULL;
    out->dead_rows = p->dead_rows;
    out->compaction_needed = (p->dead_rows != 0ull) ? 1u : 0u;
    out->scan_offset = p->scan_offset;
    out->scanned_lines = p->scanned_lines;
    /* [M2] the frozen definition: ONE checked division at the end of the
     * sum, never a per-clip rounding and never newest-minus-oldest. */
    if (pru_div_u64(p->sum_unprotected_duration_us, 1000000ull,
                    &out->retained_duration_s) != 0) {
        out->retained_duration_s = 0ull;
    }
}

/* ---- lifecycle ----------------------------------------------------------- */

int vdog_pruner_init(vdog_pruner_t *p, vdog_sd_t *sd, vdog_catalog_t *cat,
                     const vdog_pruner_cfg_t *cfg)
{
    char probe[VDOG_SD_PATH_MAX + 1u];

    /* cfg may not be NULL: the budgets and the protected ceiling are the
     * caller's POLICY, and defaulting them from a zeroed or half-filled
     * struct is the failure this stage keeps being asked to refuse [L1]. */
    if (p == NULL || sd == NULL || cat == NULL || cat->sd != sd ||
        cfg == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Budgets: 0 means the frozen default; anything below what one proof
     * costs is a configuration that cannot make progress, so it is refused
     * at init rather than discovered mid-pass. */
    if (cfg->max_deletions > 64u) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (cfg->stat_budget != 0u && cfg->stat_budget < PRU_PROVE_STATS) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* dir_entry_budget: 0 => the frozen default; every other value is a
     * legal bound, and the §5.4 walk parks instead of over-reaching. */
    if (cfg->max_clip_leases > VDOG_PRUNER_LEASE_SLOTS) {
        return VDOG_ERR_INVALID_ARG;    /* the frozen contract figure [H2]   */
    }
    if (cfg->default_lease_s > VDOG_PRUNER_LEASE_MAX_S) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* [L1] a root prefix that leaves no room for this module's own durable
     * names is refused HERE, never discovered mid-pass. Probe with the
     * LONGEST name each tree can ever hold. */
    if (pru_path(cat, "protection/events/"
                 "01234567-89ab-cdef-0123-456789abcdef.json.tmp",
                 probe, sizeof(probe)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (pru_path(cat, "tombstones/"
                 "01234567-89ab-cdef-0123-456789abcdef-01234567.json.tmp",
                 probe, sizeof(probe)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }

    memset(p, 0, sizeof(*p));
    p->magic = VDOG_PRUNER_MAGIC;
    p->sd = sd;
    p->cat = cat;
    p->cfg = *cfg;
    if (p->cfg.max_deletions == 0u) {
        p->cfg.max_deletions = VDOG_PRUNER_DEFAULT_MAX_DELETIONS;
    }
    if (p->cfg.scan_lines_budget == 0u) {
        p->cfg.scan_lines_budget = VDOG_PRUNER_DEFAULT_SCAN_LINES;
    }
    if (p->cfg.stat_budget == 0u) {
        p->cfg.stat_budget = VDOG_PRUNER_DEFAULT_STAT_BUDGET;
    }
    if (p->cfg.dir_entry_budget == 0u) {
        p->cfg.dir_entry_budget = VDOG_PRUNER_DEFAULT_DIR_ENTRIES;
    }
    if (p->cfg.max_clip_leases == 0u) {
        p->cfg.max_clip_leases = VDOG_PRUNER_LEASE_SLOTS;
    }
    if (p->cfg.default_lease_s == 0u) {
        p->cfg.default_lease_s = VDOG_PRUNER_LEASE_DEFAULT_S;
    }
    p->state = VDOG_PRUNER_IDLE;
    do {
        s_pru_stamp++;
    } while (s_pru_stamp == 0u);
    p->stamp = s_pru_stamp;
    /* ZERO card ops [T-15]: a healthy boot must not pay for the pruner's
     * existence, so nothing above has touched the driver. */
    return VDOG_OK;
}

/* ---- the accounting answer (§5.1) ---------------------------------------
 * One capacity read ALWAYS; a catalog walk only when one is needed. On a
 * FULL pruner whose scan is already complete this costs exactly the one
 * capacity read and re-walks NOTHING (T-13); the way out of FULL is a lease
 * released, a lease expired, a pin removed, or a capacity read that shows
 * headroom recovered — and each of those clears the completed-scan claim. */
int vdog_pruner_eval(vdog_pruner_t *p, vdog_pruner_status_t *out)
{
    pru_budget_t b;
    uint8_t eof = 0u;
    int rc;

    if (!pru_live(p) || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (pru_enter(p) != 0) {
        return VDOG_ERR_PRUNER_STATE;
    }
    rc = pru_read_volume(p);
    if (rc != VDOG_OK) {
        if (rc == VDOG_ERR_PRUNER_CARD) {
            p->state = VDOG_PRUNER_FAULT; /* never autoformat (§5.7)         */
        }
        pru_fill_status(p, out);
        pru_leave();
        return rc;
    }
    b.stats_left = p->cfg.stat_budget;
    b.stats_used = 0u;
    if (p->accounting_valid == 0u || p->scan_complete == 0u) {
        rc = pru_pass(p, &b, &eof);
        if (rc == VDOG_ERR_PRUNER_CARD) {
            p->state = VDOG_PRUNER_FAULT;
            p->accounting_valid = 0u;
            pru_fill_status(p, out);
            pru_leave();
            return rc;
        }
        if (rc == VDOG_ERR_PRUNER_RANGE) {
            pru_fill_status(p, out);
            pru_leave();
            return rc;
        }
    }
    rc = pru_derive(p);
    if (rc != VDOG_OK) {
        pru_fill_status(p, out);        /* overrun is REPORTED, not hidden   */
        pru_leave();
        return rc;
    }
    pru_classify(p);
    pru_fill_status(p, out);
    pru_leave();
    if (p->accounting_valid == 0u) {
        return VDOG_ERR_PRUNER_BUDGET;  /* progress made, call again         */
    }
    return VDOG_OK;
}

/* ---- the two-bundle admission bar (§4.2, §5.1) --------------------------
 * Consulted BEFORE a segment starts and never per frame. FAILS CLOSED [Q4]
 * [H5]: any unanswered volume or geometry question refuses with
 * *out_admit == 0, so a segment never starts on an assumption. */
int vdog_pruner_admit_segment(vdog_pruner_t *p, uint8_t *out_admit)
{
    int rc;

    if (out_admit != NULL) {
        *out_admit = 0u; /* fail CLOSED even on an argument error [H5]      */
    }
    if (!pru_live(p) || out_admit == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (pru_enter(p) != 0) {
        return VDOG_ERR_PRUNER_STATE;
    }
    rc = pru_read_volume(p);
    if (rc == VDOG_OK) {
        rc = pru_derive(p);
    }
    if (rc != VDOG_OK) {
        if (rc == VDOG_ERR_PRUNER_CARD) {
            p->state = VDOG_PRUNER_FAULT;
        }
        pru_leave();
        return rc;
    }
    *out_admit = (p->headroom_bytes >= p->need_bytes) ? 1u : 0u;
    pru_classify(p);
    pru_leave();
    return VDOG_OK;
}

/* The vdog_segment headroom_ok adapter (§6.4). The writer's cfg.headroom_ok
 * stays NULL in today's builds — which reproduces today's bytes exactly, so
 * no existing case moves [B1] — and the Stage 1.10 boot installs this pair.
 * ANY non-OK denies begin() with VDOG_ERR_SEG_NO_HEADROOM, so a pruner that
 * cannot answer denies the segment: the failure is toward "record less",
 * never toward "write anyway". */
int vdog_pruner_headroom_cb(void *ctx)
{
    vdog_pruner_t *p = (vdog_pruner_t *)ctx;
    uint8_t admit = 0u;
    int rc;

    if (!pru_live(p)) {
        return VDOG_ERR_PRUNER_STATE;
    }
    rc = vdog_pruner_admit_segment(p, &admit);
    if (rc != VDOG_OK) {
        return rc;
    }
    return (admit != 0u) ? VDOG_OK : VDOG_ERR_PRUNER_PRESSURE;
}

/* ---- the writer's active clip (§5.3 source 1) ---------------------------
 * The writer is the AUTHORITY on what is active; this module only prices it
 * and refuses it. Zero card ops, and a generation that lets a stale id
 * protect nothing rather than protect the wrong directory. */
void vdog_pruner_set_active(vdog_pruner_t *p, const char *clip_id,
                            uint64_t generation)
{
    if (!pru_live(p)) {
        return;
    }
    if (clip_id == NULL) {
        if (p->have_active == 0u && p->active_generation == generation &&
            p->active_clip_id[0] == '\0') {
            return;
        }
        p->have_active = 0u;
        p->active_clip_id[0] = '\0';
        p->active_generation = generation;
        p->active_clip_bytes = 0ull;
        pru_scan_invalidate(p); /* the active price and the register change  */
        return;
    }
    if (vdog_catalog_id_ok(clip_id) != 1) {
        return; /* a name this module cannot trust never becomes a protection */
    }
    if (p->have_active != 0u && p->active_generation == generation &&
        strcmp(p->active_clip_id, clip_id) == 0) {
        return; /* the same clip, the same generation: no change to make     */
    }
    memcpy(p->active_clip_id, clip_id, strlen(clip_id) + 1u);
    p->active_generation = generation;
    p->have_active = 1u;
    p->active_clip_bytes = 0ull;
    /* The newly active clip must leave the register (it is no longer
     * eligible) and the previously active clip must be able to re-enter it,
     * so the completed-scan claim is cleared rather than patched. */
    pru_scan_invalidate(p);
}
