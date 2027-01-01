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
 *     instance stamp counter and the ONE live-authority pointer [R7-#1] —
 *     three words, 12 bytes, inside the 12 B this stage now holds itself to
 *     (plan §8 [H1]). Every buffer lives in the caller-owned instance.
 *   - nothing is estimated: a volume figure comes from the card, a geometry
 *     figure from qualification, a reclaim credit from what the card gives
 *     back. When one cannot be answered, this module REFUSES.
 */

#include <stdlib.h> /* qsort: the canonical id order           */
#include <string.h>

#include "vdog_finalizer.h" /* VDOG_PUB_MANIFEST_MAX: a frozen bound [H3]  */
#include "vdog_hash.h" /* CRC-32 for the record, SHA-256 for its name */
#include "vdog_salvage.h" /* the ONE tombstone writer (§6.2) [M4] */
#include "vdog_pruner.h"
#include "vdog_pruner_internal.h" /* the rotator's seam: the pru_* authorities
                                   * this unit shares with vdog_prune_old.c
                                   * (1.8B §3.5). Not a published header.    */

/* ---- the one latch (§5.1, §8 [H1]) -------------------------------------
 * One word: a door is inside or none is. A nested call is a bug that must be
 * REPORTED as VDOG_ERR_PRUNER_STATE rather than silently re-entered, and the
 * stamp below is NOT a latch owner: it is the lease-ownership word a grant
 * carries so a handle issued by an earlier instance frees nothing [R1-F8].
 * These two words plus the authority pointer are the whole file-scope .bss —
 * three words, 12 bytes [H1]. [R1-F5] busy is volatile AND taken with one
 * __atomic_exchange below: the pair is what makes the section a section.   */
static volatile uint32_t s_pru_busy;
static uint32_t s_pru_stamp;
/* [R7-#1] THE ONE live authority: the single instance this module published
 * and therefore the single instance whose leases, pins, active id, protection
 * books and parked §5.4 listing this module will act on. No second one exists.
 *
 * Rounds 3 through 6 kept a SET of published pointers (one, then two) so a
 * lifecycle door could still name an older instance's teardown. [R7-#1] names
 * what that permissiveness cost: with A and B both ACCEPTED on one SD session
 * and one catalog, a lease lives only in A's RAM, so B's pass deletes the clip
 * A leased - the exact violation of firmware.md §5's "pruning and grants are
 * serialized" that the whole §5.5 lease contract exists to prevent. A second
 * live pruner is therefore not a capability with a bookkeeping problem, it is
 * the loss of the lease guarantee, and no ledger of published pointers can
 * fix it: B's state simply does not contain A's promises.
 *
 * So the module now keeps ONE pointer, and every door asks it before it reads
 * a byte of the caller's object. A second init on another instance REFUSES
 * with VDOG_ERR_PRUNER_CAPACITY having read nothing; a re-init of THE live
 * instance (same pointer) is the legal reuse and settles its own parked
 * listing through its own binding first; deinit() gives it back. That is the
 * caller's lifetime contract, stated in vdog_pruner.h: a live pruner is
 * retired with vdog_pruner_deinit() before its storage dies or before another
 * one is initialised. With one authority there is also no phantom debt to
 * carry - the round-6 per-record "owes a listing" bits are gone, because the
 * only instance that can owe one is the one the module can name.            */
static vdog_pruner_t *s_pru_active;

/* ---- capacity arithmetic lives here and only here (§4.1) -------------- */

static int pru_add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (b > 0xFFFFFFFFFFFFFFFFull - a) {
        return -1; /* would wrap: the caller answers RANGE and refuses      */
    }
    *out = a + b;
    return 0;
}

uint64_t pru_sub_saturating(uint64_t a, uint64_t b)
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

/* [R1-F5] The take is ONE atomic exchange, not a load-then-store pair. A
 * check-then-set latch lets two callers pass the check before either sets,
 * and the lease contract (§5.5 "pruning and grants are serialized") dies in
 * that window: a grant could slip in after the pass had already asked the
 * protection witnesses. The builtins are the same ones the 1.3 capture
 * module uses for its ticket/serial: compiler primitives, no OS, no IDF.  */
static int pru_latch_take(void)
{
    return (__atomic_exchange_n(&s_pru_busy, 1u, __ATOMIC_ACQ_REL) != 0u) ? -1
                                                                          : 0;
}

/* [R7-#3] Is that POINTER the one instance this module published? A pure
 * pointer comparison against the module's OWN word: it reads NOT ONE BYTE of
 * the caller's storage, which is what makes it legal to ask before the object
 * has been proved ours to read. Every entry point of this module asks it with
 * the latch held and BEFORE touching *p; the magic and every field behind it
 * are consulted only once the pointer answers to the authority, because those
 * are bytes this module wrote and no other pointer's bytes are.            */
static int pru_is_authority(const vdog_pruner_t *p)
{
    return (p != NULL &&
            __atomic_load_n(&s_pru_active, __ATOMIC_ACQUIRE) == p) ? 1 : 0;
}

/* [R5-#2] The latch, released. One spelling so the give-back cannot drift
 * from the take, and so pru_enter()'s dead-instance path returns EXACTLY the
 * latch it took - nothing else. */
static void pru_release_latch(void)
{
    __atomic_store_n(&s_pru_busy, 0u, __ATOMIC_RELEASE);
}

/* What a door answers when pru_enter() (or pru_read_enter()) refused it.
 *
 *   -1  the section is somebody else's: THIS call changed nothing and the
 *       same call may succeed a moment on       -> VDOG_ERR_PRUNER_STATE
 *   -2  the pointer in the caller's hand is not the instance this module
 *       published: a byte-for-byte copy, a retired instance, an instance
 *       that was never initialised, a stale stack address. It is not a
 *       pruner handle as far as this module is concerned, so the verdict is
 *       about the ARGUMENT                                     -> INVALID_ARG
 *   -3  the pointer IS the authority but no longer says so: the caller
 *       scribbled over the object it was given                 -> INVALID_ARG
 *
 * [R7-#3] -2 is decided WITHOUT reading the caller's object, which is the
 * whole point: an instance whose storage lifetime has ended cannot be judged
 * by a word found inside it, and only the module's own pointer can say whose
 * bytes it stands behind.                                                   */
#define PRU_ENTER_NOT_AUTHORITY (-2)
#define PRU_ENTER_NO_MAGIC (-3) /* the authority's own word no longer says
                                 * pruner: the caller's object is not one at
                                 * all, which is what the parent answered for
                                 * it - the difference is WHERE asked        */

static int pru_refusal(int e_)
{
    return (e_ == -1) ? VDOG_ERR_PRUNER_STATE : VDOG_ERR_INVALID_ARG;
}

/* 0 = the section is yours, -1 = somebody else holds it, -2/-3 = not ours to
 * read. [R5-#2] The identity answer is taken AFTER the exchange, never before
 * it: round 4 checked the magic in the door and then went looking for the
 * latch, so a caller could be told "live", lose its thread while deinit()
 * completed (which clears the magic), and then walk into the section on an
 * instance that had been given back - reading fields a retired object no
 * longer stands behind. Inside the latch is also the ONLY place that answer
 * is stable, because init() and deinit() hold this same latch across every
 * store to the authority. [R7-#3] Inside the latch, the FIRST question is the
 * pointer, and it is asked before a single byte of *p is read.             */
static int pru_enter(vdog_pruner_t *p)
{
    if (pru_latch_take() != 0) {
        return -1; /* nested, or another door: nothing of p was read          */
    }
    if (!pru_is_authority(p)) {
        /* [R7-#3] THE order the finding named. Round 6 read p->magic first
         * and the published set second, so a stranger's storage - possibly
         * storage whose lifetime is over - was interrogated for a verdict
         * before this module had proved the object was ever its own. A
         * pointer that is not the authority is READ BY NOTHING.             */
        pru_release_latch();
        return PRU_ENTER_NOT_AUTHORITY;
    }
    if (p->magic != VDOG_PRUNER_MAGIC) {
        /* Trusted bytes (init() wrote them under this same latch) that no
         * longer say pruner: the caller overwrote the object it was given.
         * The module makes ONE observation of the caller's bytes, here.     */
        pru_release_latch();
        return PRU_ENTER_NO_MAGIC;
    }
    /* [R4-F1] No deferred writer-word to settle any more: set_active() is
     * serialized on THIS latch, so a door entering here already sees the last
     * accepted word. The round-2/3 mailbox apply died with the mailbox.    */
    /* [R2-F6] the CALL, not the section, is what the caller configured a
     * budget for: the latch takes the one grant every pru_stat() in this
     * section draws from, and the matching leave settles it. Zero outside a
     * door means "no lease is running", which bounds a helper by its own
     * section budget alone.                                                  */
    p->stats_lease = p->cfg.stat_budget;
    p->stats_spent = 0u;
    return 0;
}

static void pru_leave(vdog_pruner_t *p)
{
    p->stats_lease = 0u;
    p->stats_spent = 0u;
    pru_release_latch();
}

/* [R2-F6] does the call's ledger still have room for n driver stats? */
static int pru_lease_allows(const vdog_pruner_t *p, uint32_t n)
{
    if (p->stats_lease == 0u) {
        return 1; /* no door is open: only the section's own bound applies   */
    }
    return (p->stats_spent + n <= p->stats_lease) ? 1 : 0;
}

/* [R3-F8] The latch TAKEN, not sampled, by a lifecycle door. pru_enter() is a
 * door's face: it claims the section AND opens the call's stat ledger, none of
 * which belongs to init or deinit. Sampling pru_busy() and then acting (round
 * 2's init) left the gap this finding named: between the look and the teardown
 * another caller walks in. An exchange has no gap. Owner claim is the module's
 * own stamp: no instance is a door while its instance is being built or given
 * back. [R4-F2] holds: init and deinit now keep the latch from the first
 * decision to the last store, so no window opens mid-lifecycle.             */
static int pru_take(void)
{
    return pru_latch_take();
}

static void pru_drop(void)
{
    pru_release_latch();
}

/* [R7-#2] The read-only doors are UNDER THE LATCH too. Round 6 kept them
 * outside it and made the answer safe by asking this module's own published
 * set on both sides of the magic; round 7 named what that still could not
 * protect: an acquire load pairs with a release STORE, and the writers of the
 * pin map, the active id and the lease table store them plainly, field by
 * field, while holding the section. A reader that never claims the section can
 * therefore still be handed a protection verdict assembled from a map another
 * thread is mid-way through rewriting - a pin folded in, its bytes not yet
 * charged; a claim removed, its record not yet retired. For a module whose
 * only job is to decide what may be DELETED, a torn read is a verdict.
 *
 * So a read-only door now takes the same latch a pass takes and answers
 * VDOG_ERR_PRUNER_BUSY while a pass is inside: nothing read, nothing
 * invented, ask again. That is the honest cost of a protection answer, and
 * it is what firmware.md §5's serialization sentence asks for. [R2-F3]'s
 * shipped case, which used to demand VDOG_OK from this face mid-pass, is
 * re-pinned by the Lead's ruling to expect BUSY there and to verify the same
 * request once the pass is out.                                             */
static int pru_read_enter(const vdog_pruner_t *p)
{
    if (pru_latch_take() != 0) {
        return -1; /* a pass or another door owns the authority's books      */
    }
    if (!pru_is_authority(p)) {
        pru_release_latch();
        return PRU_ENTER_NOT_AUTHORITY; /* read by NOTHING [R7-#3]           */
    }
    if (p->magic != VDOG_PRUNER_MAGIC) {
        pru_release_latch();
        return PRU_ENTER_NO_MAGIC;
    }
    return 0; /* no stat ledger: a read door asks no driver question         */
}

static void pru_read_leave(void)
{
    pru_release_latch();
}

/* What a read-only door answers when pru_read_enter() refused it: BUSY is a
 * pause the caller may retry, the other two are about the argument.        */
static int pru_read_refusal(int e_)
{
    return (e_ == -1) ? VDOG_ERR_PRUNER_BUSY : VDOG_ERR_INVALID_ARG;
}

/* [R3-F9] Which answers are a FACT ABOUT THE CARD rather than a pause? The
 * driver's own range (-64..-83: every VDOG_ERR_SD_* face plus VDOG_ERR_DRIVER)
 * is the card saying it is unwell; the catalog's -100..-119 range is data that
 * is merely untrue, which costs a verdict but not the card's good name. A
 * scan error may only ever be answered as BUDGET when the scan was actually
 * cut short by a budget, so the doors classify with THIS, never by the shape
 * of progress the scan happened to make.                                     */
static int pru_error_is_card_fact(int rc)
{
    return (rc <= -64 && rc >= -83) ? 1 : 0;
}

/* ---- path helpers -------------------------------------------------------- */

/* <root><rel> through the catalog's ONE derivation (never a hand-built
 * path); the card's own recording gate then judges the result. */
int pru_path(const vdog_catalog_t *cat, const char *rel, char *out,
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
/* [R2-F6] vdog_catalog_manifest_probe() asks ONE stat of the driver itself
 * (the manifest's size) before it streams the bytes. It is a real card op on
 * the proof's critical path, so it lives in the ledger too: a proof costs
 * PRU_PROVE_STATS + PRU_PROBE_STATS driver stats, and pru_prove_clip()
 * reserves all six BEFORE it decides anything.                              */
#define PRU_PROBE_STATS 1u
#define PRU_PROVE_TOTAL (PRU_PROVE_STATS + PRU_PROBE_STATS)
/* [R3-F6] vdog_salvage_write_tombstone() asks the driver ONE stat of its own
 * before it writes (the destination probe at vdog_salvage.c's tombstone write:
 * "one tombstone per clip, a re-create is a no-op"). It sits on the deletion's
 * critical path, so it lives in the CALL's ledger too: a grant that cannot pay
 * for it parks the pass BEFORE the intent is attempted rather than letting the
 * driver answer for a stat the pruner never reserved.                        */
#define PRU_TOMB_STATS 1u
/* [R1-F6][R2-F6] One whole deletion is PRU_PROVE_TOTAL proof asks (the
 * manifest probe's own stat included), T1's three guards, and the re-look
 * the deletion's own tail demands: TEN, counted on the DRIVER by
 * test_pru_init_refuses_a_grant_that_cannot_finish_a_deletion
 * (FFS_calls[FFS_OP_STAT]) and exported as VDOG_PRUNER_DELETE_MIN_STATS,
 * which vdog_pruner_init enforces. Round 1 said eight (it missed the
 * probe's stat); this round's first draft said nine (it missed the
 * re-look); the card's counter settled it.                                   */
#define PRU_DELETE_MIN_STATS VDOG_PRUNER_DELETE_MIN_STATS

/* pru_budget_t itself now lives in vdog_pruner_internal.h (1.8B §3.5), so the
 * rotator can open a ledger and hand it to the shared proof/stat authorities:
 * the shape is unchanged, ONE definition for both translation units. */

/* [R2-F6] ONE grant per CALL: a section may never spend more than
 * cfg.stat_budget driver stats, and neither may the CALL as a whole, so a
 * section's local budget is the smaller of the two. stats_lease is UINT32_MAX
 * outside a door (a helper used by no door is then bounded only by its own
 * budget); a door takes it in pru_enter() and settles it in pru_leave().    */
void pru_budget_start(const vdog_pruner_t *p, pru_budget_t *b)
{
    uint32_t room = p->cfg.stat_budget;

    if (p->stats_lease != 0u) {
        /* what the CALL has left, not what it was handed [R2-F6] */
        const uint32_t left = (p->stats_spent < p->stats_lease)
                                  ? (p->stats_lease - p->stats_spent) : 0u;
        if (left < room) {
            room = left;
        }
    }
    b->stats_left = room;
    b->stats_used = 0u;
}

int pru_stat(vdog_pruner_t *p, pru_budget_t *b, const char *path,
                    uint8_t *exists, uint8_t *is_dir, uint64_t *size)
{
    vdog_sd_stat_t st;
    int rc;

    if (b->stats_left < 1u || pru_lease_allows(p, 1u) == 0) {
        return VDOG_ERR_PRUNER_BUDGET; /* BOTH ledgers must agree to ask     */
    }
    b->stats_left--;
    b->stats_used++;
    p->stats_spent++;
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

/* [R1-#9] The unlink, the rename and the file visit are card work like a
 * stat. They used to be reached straight through, which left the rotator's
 * price figure understated by exactly the removals and swaps it performed
 * and let an artifact be deleted after the call's allowance had run out.
 * Same two ledgers, same lease check, same p->stats_spent stamp as pru_stat.*/
int pru_remove(vdog_pruner_t *p, pru_budget_t *b, const char *path)
{
    if (b->stats_left < 1u || pru_lease_allows(p, 1u) == 0) {
        return VDOG_ERR_PRUNER_BUDGET; /* BOTH ledgers must agree to ask     */
    }
    b->stats_left--;
    b->stats_used++;
    p->stats_spent++;
    return vdog_sd_remove(p->sd, path);
}

int pru_rename(vdog_pruner_t *p, pru_budget_t *b,
               const char *from, const char *to)
{
    if (b->stats_left < 1u || pru_lease_allows(p, 1u) == 0) {
        return VDOG_ERR_PRUNER_BUDGET; /* BOTH ledgers must agree to ask     */
    }
    b->stats_left--;
    b->stats_used++;
    p->stats_spent++;
    return vdog_sd_rename(p->sd, from, to);
}

int pru_meta_face(vdog_pruner_t *p, pru_budget_t *b)
{
    if (b->stats_left < 1u || pru_lease_allows(p, 1u) == 0) {
        return VDOG_ERR_PRUNER_BUDGET; /* BOTH ledgers must agree to ask     */
    }
    b->stats_left--;
    b->stats_used++;
    p->stats_spent++;
    return VDOG_OK;
}

/* [R2-#7] Stamp the card calls a scan already made onto the ONE price the
 * doors report. This is BILLING, not admission: the scanner has asked the
 * card by the time it hands the count back, so the figure that belongs to
 * driver_ops_last is folded in after the fact - and the act's BUDGET parks
 * answer honestly for the walk they actually paid for. */
void pru_bill_scan_ops(vdog_pruner_t *p, uint32_t ops)
{
    p->stats_spent += ops;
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
int pru_prove_clip(vdog_pruner_t *p, pru_budget_t *b,
                          const char *clip_id, uint8_t row_is_claim,
                          uint64_t row_order,
                          const vdog_catalog_entry_t *row,
                          vdog_manifest_facts_t *facts, uint64_t *alloc_out)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    const uint64_t c = (uint64_t)p->unit_bytes;
    vdog_manifest_facts_t own;
    uint64_t manifest_size = 0ull;
    uint64_t active_size = 0ull;
    uint64_t alloc = 0ull;
    uint8_t exists = 0u;
    uint8_t is_dir = 0u;
    uint8_t ok = 0u;
    uint64_t size = 0ull;
    uint64_t term;
    int rc;

    if (facts == NULL) {
        /* The probe always answers INTO a facts object: a caller that wants no
         * facts still has to give the witness somewhere to put them. Handing
         * the probe a NULL is how a "the card refused" verdict gets
         * invented. */
        facts = &own;
    }
    memset(facts, 0, sizeof(*facts));
    if (alloc_out != NULL) {
        *alloc_out = 0ull;
    }
    if (vdog_catalog_id_ok(clip_id) != 1) {
        return VDOG_OK; /* not one of ours: proves nothing, is not an error  */
    }
    if (b->stats_left < PRU_PROVE_TOTAL ||
        pru_lease_allows(p, PRU_PROVE_TOTAL) == 0) {
        return VDOG_ERR_PRUNER_BUDGET; /* park BEFORE deciding anything     */
    }
    /* [R2-F6] the probe's own stat, reserved HERE, before the call: a
     * refusal reserves nothing, so a retry can never drift the figure past
     * the caller's cap. The other five are the pru_stat() asks below.      */
    b->stats_left--;
    b->stats_used++;
    p->stats_spent++;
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
static int pru_price_active(vdog_pruner_t *p, pru_budget_t *b,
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

/* Clears what the JOURNAL ROWS speak for, and the register built from them.
 * It deliberately does NOT touch protected_bytes: that figure is the pin
 * cache's own, folded from the durable records under protection/events/ and
 * released only when a clip's refcount reaches zero. A second writer - here,
 * on every set_active() and every pass - would drop the protected total while
 * the records still stand, and the ceiling check in vdog_pruner_pin would then
 * believe a fully protected card is empty (one fact, one witness). */
static void pru_buckets_reset(vdog_pruner_t *p)
{
    p->rolling_bytes = 0ull;
    p->overhead_bytes = 0ull;
    p->sum_unprotected_duration_us = 0ull;
    p->dead_rows = 0ull;
    p->dead_bytes = 0ull;
    p->dead_fold_off = PRU_DEAD_FOLD_NONE;
    p->journal_bytes = 0ull; /* measured only by a pass that reaches EOF   */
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
    /* [R1-F4] The callers of this face are EXTERNAL changes of fact (the
     * writer moved, a lease moved, the card left): the witnesses must be
     * re-asked about every clip, so the selection floor goes too. A
     * Phase-B continuation scan keeps the floor by restoring it around the
     * call. */
    p->beyond_valid = 0u;
    p->beyond_order = 0ull;
    p->beyond_id[0] = '\0';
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
    if (p->beyond_valid != 0u &&
        !pru_order_before(p->beyond_order, p->beyond_id, order, clip_id)) {
        /* [R1-F4] This candidate was ASKED and refused by the eviction
         * pass (its row no longer proves, .part residue held it, an intent
         * someone else wrote stands over it) or older: re-registering it
         * would wall the register at the same answered batch forever. Its
         * bytes still belong in the buckets - only CANDIDACY is advanced
         * past, never the accounting.                                        */
        return;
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
            /* The oldest-K set is full and this proven candidate belongs
             * BEHIND it: the register walled. A scan that walled cannot
             * answer FULL while the pass above advanced past an answered
             * batch - what the register could not hold, the next scan must
             * be free to find. [R1-F4] */
            p->scan_overflow = 1u;
            return;
        }
        /* [R2-F2] Displacing an incumbent is the SAME fact, seen from the
         * other side: a proven clip the walk had already credited itself with
         * is no longer in the register, and nothing else remembers it. Pose
         * the rows out of order - a clean ninth read FIRST, then eight older
         * ones that push it out - and a pass that treats this path as "no
         * overflow" answers NO_EVICTABLE for a card whose ninth clip was
         * seen, proven and DROPPED. Mark it: what the register could not
         * hold, the next scan is free to find.                              */
        p->scan_overflow = 1u;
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

/* "no dead row is waiting to be folded". UINT64_MAX is not an offset the
 * scanner can hand back (a journal cannot be 2^64 bytes), so one word carries
 * both the fact and the position (§7). */
#define PRU_DEAD_FOLD_NONE UINT64_MAX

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
    /* [§7] The row that ended where THIS row begins is charged here, because
     * the scanner has already advanced *io_offset past the row before it and
     * has NOT yet advanced past this one: inside a callback, p->scan_offset IS
     * the current line's start. A dead row's byte count is therefore exactly
     * (this offset - the offset it was seen at), which is a difference of two
     * offsets the scanner itself published - never an estimate of a line. */
    if (p->dead_fold_off != PRU_DEAD_FOLD_NONE) {
        if (p->scan_offset < p->dead_fold_off) {
            return VDOG_ERR_PRUNER_RANGE;
        }
        if (pru_add_u64(p->dead_bytes, p->scan_offset - p->dead_fold_off,
                        &p->dead_bytes) != 0) {
            return VDOG_ERR_PRUNER_RANGE;
        }
        p->dead_fold_off = PRU_DEAD_FOLD_NONE;
    }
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
        /* The size is not knowable here: a row that ends the file has no next
         * row to bound it, and the offset advances only after this callback
         * returns OK. So the START is recorded and folded by the next row or
         * by the EOF flush in pru_walk(). A row the callback REFUSES never
         * reaches here, and the scanner does not move past it: no pending
         * state can be left behind for a row a later call re-delivers.      */
        p->dead_fold_off = p->scan_offset;
        return VDOG_OK;
    }
    pinned = pru_is_pinned(p, entry->clip_id);
    /* ONE classification pass, ONE bucket per clip (§4.3): this is the only
     * code that fills any byte total. */
    if (pinned != 0u) {
        /* protected_bytes is NOT accumulated here. The pin cache is the one
         * authority for it (§5.4): folded from the durable records by the
         * protection walk, priced once when a clip enters the map and
         * released when its refcount reaches zero. A second writer of the
         * same figure - here, from the row - is how a protected total drifts
         * away from what the card actually says (one fact, one witness). */
        return VDOG_OK; /* a pinned clip is never an eviction candidate; the
                         * report's protected_skips figure is filled by the
                         * eviction pass (WP-3), which owns T1's counting     */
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
            /* The last line of the journal may be the dead one, and no further
             * callback will ever bound it: at eof the scanner has published the
            * file's own length as the offset, so that is the row's end. Without
            * this flush a trailing dead row would be counted as a ROW and never
             * as BYTES, which is the asymmetry §7 exists to close. */
            if (p->dead_fold_off != PRU_DEAD_FOLD_NONE) {
                if (p->scan_offset < p->dead_fold_off) {
                    return VDOG_ERR_PRUNER_RANGE;
                }
                if (pru_add_u64(p->dead_bytes,
                                p->scan_offset - p->dead_fold_off,
                                &p->dead_bytes) != 0) {
                    return VDOG_ERR_PRUNER_RANGE;
                }
                p->dead_fold_off = PRU_DEAD_FOLD_NONE;
            }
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
        p->scan_overflow = 0u; /* recomputed by THIS walk [R1-F4]             */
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
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            /* The journal reached EOF but the active clip was not priced:
             * this is a park, not a completed pass. Clear *eof so the
             * caller parks instead of deriving/Phase B on unpriced books. */
            *eof = 0u;
        }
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
    /* [R3-F5] The journal has now been walked to its end since any candidate
     * was retired on a card answer, so the batch owes no re-look: this is the
     * ONE place the debt clears, which is what stops an all-refused card
     * rescanning for ever.                                                   */
    p->rescan_owed = 0u;
    p->deleted_since_scan = 0u; /* [R5-#5] the same single clearing point   */
    /* [§7] The journal's size is what the walk MEASURED, not a remembered
     * stat: at eof the scanner's published offset is the byte count of every
     * line it consumed, which is precisely the denominator §4.5's ratio is
     * taken against. It is taken BEFORE the offset below is cleared, and the
     * trigger never reads it while accounting_valid is clear.               */
    p->journal_bytes = p->scan_offset;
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
int pru_read_volume(vdog_pruner_t *p)
{
    const int rc = pru_ask_volume(p);

    if (rc != VDOG_OK) {
        p->accounting_valid = 0u;
        p->scan_complete = 0u;
        /* The claim that this instance currently HOLDS the card's figures is
         * exactly what a refused read invalidates: the numbers stay for
         * reporting, and a ceiling or a bar built from a read the card has
         * since refused is not a threshold. So a door that judges against
         * them (pin against the ceiling, lease against the bar) refuses while
         * mounted is still set from the last honest read [M2]. */
        p->figures_derived = 0u;
    }
    return rc;
}

/* ---- the derivation (§4.1, §4.3) ----------------------------------------
 * Pool, allocated, headroom, need and the applied protection limit, all
 * through the checked primitives; then the identity check that turns a card
 * lie or an over-committed book into a refusal instead of a silent zero. */
int pru_derive(vdog_pruner_t *p)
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
    p->figures_derived = 1u; /* the ceiling AND the bar are now measured
                              * figures, not remembered ones [M2]            */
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
    /* [§4.2] The two trigger figures travel exactly as dead_rows does: they
     * MEAN something only while accounting_valid stands, and the bit beside
     * them says so (interfaces.md §4). compaction_needed keeps the shipped
     * definition - a journal with dead rows is worth a rotation - and the
     * byte ratio is the rotator's own gate, not this face's. */
    out->dead_bytes = p->dead_bytes;
    out->journal_bytes = p->journal_bytes;
    out->rotation_phase = (uint8_t)p->rot_phase;
    out->compaction_why = (uint8_t)p->rot_why;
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

/* [R8-#1] Does the mounted authority still hold a promise the card's own
 * record does not? A durable pin lives in the protection file, and a
 * refused retirement re-asks for it, so a pin is NOT what this asks
 * about. What dies silently under a memset is the writer's active clip
 * and the §5.5 download leases: both live ONLY in this instance's RAM,
 * and the card has never seen either. A lease row still marked used is a
 * consumer holding a clip, and so is the downloader counter - the same
 * promise the section's reader door counts. "That lease is over" is a
 * verdict only a clock-armed face may render: run(), eval() and every
 * lease door take now_us as an ARGUMENT, so this module owns no clock
 * and an expired-but-unreaped row keeps the seat shut exactly as a live
 * one does. That is the fail-closed direction, and the caller has THREE
 * honest doors that make it false without one -
 * vdog_pruner_lease_release(), vdog_pruner_set_active(p, NULL, gen), and
 * vdog_pruner_card_removed() for the card itself (firmware.md §2: every
 * lease dies with it, at zero card ops).                            */
uint8_t pru_holds_claims(const vdog_pruner_t *q)
{
    uint32_t i;

    if (q->have_active != 0u || q->active_clip_id[0] != '\0') {
        return 1u; /* the writer is still recording into these books      */
    }
    if (q->downloaders != 0u) {
        return 1u;
    }
    for (i = 0u; i < VDOG_PRUNER_LEASE_SLOTS; ++i) {
        if (q->lease[i].used != 0u) {
            return 1u;
        }
    }
    return 0u;
}

/* [R4-F2][R7-#1] The ONE retirement act, latch HELD, and called on ONE
 * condition: the module's authority pointer names this instance, so every byte
 * read below is a byte this module wrote. A parked §5.4 listing goes back
 * through the binding THAT instance was published with, and only then does the
 * magic go. The close comes first and a close the card refused leaves
 * everything exactly as it was - flag, magic and the authority - so the
 * caller's retry is an instruction with an effect, and init() still refuses to
 * hand over a clean slate over a handle the card holds [R3-F4][R3-F8].      */
static int pru_lifecycle_retire(vdog_pruner_t *q)
{
    /* [R8-#1] A lifecycle call is not a licence to forget what the card is
     * still being asked to protect. init() on the live pointer and deinit()
     * both end here, and both used to reach the memset / the authority clear
     * over a live lease and a live active clip: the next pass then priced a
     * card whose unprotected bytes had just been re-derived from an EMPTY
     * register and deleted a clip a consumer was downloading, because the
     * only thing that had protected it lived in the bytes this call was
     * about to erase. Asked BEFORE the parked listing is put down, so a
     * refusal changes NOTHING - not the flag, not the magic, not the
     * authority, not the card - and the caller's retry is an instruction with
     * an effect once the claims are gone. The code is STATE, not BUSY: BUSY
     * promises the same call will succeed a moment on by itself, and nothing
     * that happens on its own ends a lease (this module owns no clock), so
     * only the caller's own lease_release / set_active(NULL) / card_removed
     * moves it. vdog_pruner.h states the contract.
     *
     * [R9-#1] ASKED UNCONDITIONALLY. Round 8 gated this on `q->mounted`, and
     * that gate WAS the bug it was written to guard: `mounted` turns 1 only
     * inside a capacity read that has already ANSWERED, while
     * vdog_pruner_set_active() accepts and stores the writer's id asking the
     * card for nothing at all. So a bring-up or a deinit on an instance that
     * had been handed an active clip but had not yet read the card's size
     * walked straight past the guard and erased the very claim [R8-#1]
     * exists to keep - the next pass derived protected_bytes from an empty
     * register exactly as it did before round 8. The mounted test bought
     * nothing on the other side either: the one door that may end these
     * claims without a door apiece is vdog_pruner_card_removed(), and it now
     * clears them itself (see below), so a retirement stays refused over a
     * live claim and still completes when the card they were made against
     * has genuinely gone.                                                   */
    if (pru_holds_claims(q) != 0u) {
        return VDOG_ERR_PRUNER_STATE;
    }
    if (q->pin_dir_open != 0u) {
        const int rc = vdog_sd_dir_close(q->sd, &q->pin_dir);

        if (rc != VDOG_OK) {
            if (!vdog_sd_close_is_retryable(q->sd, rc)) {
                /* [R5-#4] Not every refusal means "ask me again". When the
                 * session that owned the listing is gone - a fatal driver
                 * verdict tore the whole ledger down - the claim names a
                 * handle NO call can ever close, and after a remount that
                 * slot number may belong to somebody else. Refusing here
                 * would make the instance permanently unrecoverable: neither
                 * deinit() nor init() could ever finish. Forget the claim and
                 * let the retirement complete; a bounded refusal still keeps
                 * everything, so that retry stays an instruction with an
                 * effect [R3-F4].                                            */
                q->pin_dir_open = 0u;
            } else {
                return rc; /* the card's answer, verbatim: nothing
                            * cleared: the retry stays an instruction    */
            }
        }
        q->pin_dir_open = 0u;
    }
    q->magic = 0u; /* [R4-F2] under the SAME latch take: every door of this
                    * instance answers INVALID_ARG from here, and with the
                    * authority cleared alongside it [R7-#1] there is no
                    * second instance left standing that could be mistaken
                    * for it                                                */
    return VDOG_OK;
}

int vdog_pruner_init(vdog_pruner_t *p, vdog_sd_t *sd, vdog_catalog_t *cat,
                     const vdog_pruner_cfg_t *cfg)
{
    char probe[VDOG_SD_PATH_MAX + 1u];
    int rc;

    if (p == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* [R4-F2][R7-#1] Every lifecycle decision below comes from THIS MODULE's
     * own authority pointer, never from the destination's bytes: init reads
     * NOTHING of p - not even a magic - until the module has said whether that
     * pointer names it. A caller handing over fresh (or poisoned) storage is
     * asking for a first init, and a magic read over those bytes is a verdict
     * invented out of indeterminable values - round 3's bug, which read the
     * FRESH destination's pin_dir_open because it could not say whose listing a
     * parked handle belonged to.
     *
     * The pointer makes both cases answerable. Whatever the module publishes IS
     * an instance it built with memset and a stamp, so ITS bytes are the
     * module's own: a parked listing it holds is retired through ITS OWN
     * binding, q->sd - never through the incoming sd, which on a rebind to a
     * different card names a different volume and makes the close refuse for a
     * reason that has nothing to do with the handle. The destination is
     * written, never read, unless the authority names it. And a second pointer
     * is refused outright rather than tracked [R7-#1], so there is no longer an
     * older instance whose parked listing someone else's lifecycle call could
     * make invisible. The latch is held CONTINUOUSLY from the first decision to
     * the last store [R4-F2].                                               */
    /* cfg may not be NULL: the budgets and the protected ceiling are the
     * caller's POLICY, and defaulting them from a zeroed or half-filled
     * struct is the failure this stage keeps being asked to refuse [L1].
     * [R4-F2] This validation runs FIRST, pure arithmetic with the latch
     * still closed, so a refused policy never reaches the settle.          */
    if (sd == NULL || cat == NULL || cat->sd != sd || cfg == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Budgets: 0 means the frozen default; anything below what ONE deletion
     * costs (T0's proof + T1's guard [R1-F6]) is a configuration that can
     * park in Phase B forever without ever completing an eviction, so it is
     * refused at init rather than discovered mid-pass. */
    if (cfg->max_deletions > 64u) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* 1.8B §4.4: the rotation's own line grant. 0 selects the frozen default;
     * anything else must be a number of lines a single resumed call may
     * re-render, and a larger value would let one latch section hold the
     * section for a whole 10,000-row journal, which is the starvation this
     * bound exists to prevent. Refused HERE, pure arithmetic, latch still
     * closed - the same rule as every other budget above [R4-F2].          */
    if (cfg->old_lines_per_call != 0u &&
        cfg->old_lines_per_call > (uint32_t)VDOG_PRUNE_OLD_LINES_PER_CALL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (cfg->stat_budget != 0u && cfg->stat_budget < PRU_DELETE_MIN_STATS) {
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
    /* [R4-F2] The latch is taken FIRST and held from here to the publication
     * at the bottom: a lifecycle call is a door, so two threads cannot publish
     * at once and no window opens between the retirement and the stamp.
     *
     * [R7-#1] The destination is read on ONE condition only: that the module's
     * own authority pointer names it. Everything else - fresh storage, a
     * byte-for-byte copy, a reused stack frame carrying somebody else's stale
     * magic - is READ BY NOTHING, because no word inside the caller's bytes can
     * tell a live object from an expired one and this module has never owed a
     * verdict to a word it did not write. When the pointer does answer to the
     * authority, its parked listing goes back through the instance's OWN
     * binding (p->sd), which on a rebind to a different SD is the OLD card the
     * handle belongs to - never the incoming sd, whose different volume would
     * make the close refuse for a reason that has nothing to do with the
     * handle [R2-lifecycle]. Anything else this call does is a memset, a stamp
     * and the publication.                                                   */
    if (pru_take() != 0) {
        return VDOG_ERR_PRUNER_STATE; /* a door is inside: nothing read,
                                       * nothing cleared, nothing published   */
    }
    /* [R7-#1] ONE live pruner, full stop. While an instance is published, no
     * other pointer is accepted - and the refusal reads NOTHING of either the
     * destination or the live instance's storage, because the only fact this
     * gate consults is the module's own pointer.
     *
     * Round 6 kept two publications and made the second one safe to accept by
     * tracking whose teardown was owed. [R7-#1] names why accepting it at all
     * was the bug: a lease lives in ONE instance's RAM, so a second accepted
     * pruner on the same SD session and catalog deletes with a state that has
     * no knowledge of the first one's leases, pins or active clip - the §5.5
     * promise that "pruning and grants are serialized", and with it the rule
     * in firmware.md §5 that nothing a consumer holds gets evicted. No amount
     * of bookkeeping recovers a promise the deleting instance never had.
     *
     * The verdict is CAPACITY, not BUSY: BUSY promises the same call will
     * succeed a moment on its own, and this one never will until a live
     * instance is given back. Only the caller's own vdog_pruner_deinit()
     * moves this condition, so it gets the code that says so.               */
    if (s_pru_active != NULL && s_pru_active != p) {
        pru_drop();
        return VDOG_ERR_PRUNER_CAPACITY; /* no read, no clear, no publish     */
    }
    /* [R7-#6] Re-initialising THE live instance is the legal reuse (the
     * caller's lifetime contract in the header): it settles the listing that
     * instance owes before its bytes are overwritten, through the binding that
     * instance was published with, and a close the card refused leaves
     * everything - authority, magic and flag - exactly as it was.           */
    if (s_pru_active == p) {
        rc = pru_lifecycle_retire(p);

        if (rc != VDOG_OK) {
            /* [R3-F4][R3-F8] The card kept the listing. Nothing is cleared -
             * not the flag, not the magic, not the authority: the instance
             * still owns the handle, so retrying this call is an instruction
             * with an effect.                                               */
            pru_drop();
            return rc;
        }
    }
    /* [R2-lifecycle] Re-using an instance is not the same as zeroing one: a
     * parked listing would be forgotten with its handle still open, and the
     * driver's live-ancestor rule then refuses every remove under
     * <root>/protection/events/ for the rest of the mount. That was answered
     * above, before any caller storage was read [R3-F8][R7-#6]; nothing
     * between there and here touches the card, so the memset hands over a
     * clean instance with zero driver handles outstanding.
     * [R4-F2] The latch has been held since the settle decision and stays
     * held across the memset, the stamp allocation and the publication below:
     * no door can enter between them, so no caller ever meets a half-built
     * instance, and a concurrent init/deinit can only answer BUSY.         */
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
    if (p->cfg.old_lines_per_call == 0u) {
        p->cfg.old_lines_per_call = VDOG_PRUNE_OLD_LINES_PER_CALL;
    }
    p->state = VDOG_PRUNER_IDLE;
    do {
        ++s_pru_stamp; /* [R7-#1] the instance stamp is a lease-ownership
                        * word only [R1-F8]: a handle issued before this
                        * re-init names the instance that issued it and frees
                        * nothing. 0 stays "no stamp", never issued.          */
    } while (s_pru_stamp == 0u);
    p->stamp = s_pru_stamp;
    __atomic_store_n(&s_pru_active, p, __ATOMIC_RELEASE);
    /* [R7-#1] THE publication: one pointer, published only after every field
     * it stands behind is built, with the latch held so no door can meet a
     * half-built instance. Its acquire counterpart is pru_is_authority(),
     * which every entry point asks before it reads a byte of the object.    */
    pru_drop(); /* [R4-F2] the publication is complete: release the latch   */
    /* ZERO card ops [T-15]: a healthy boot must not pay for the pruner's
     * existence, so nothing above has touched the driver. */
    return VDOG_OK;
}

/* [R3-F8] Giving the instance back. Without this door the ONLY way to release
 * a parked §5.4 listing was to call vdog_pruner_init() again, which demands a
 * config and a live catalog the caller may no longer hold: a session ending
 * (or a card being handed to salvage) then had no honest way to say "I am
 * done with this pruner", and either leaked the handle for the rest of the
 * mount or had to fabricate a policy to satisfy init(). deinit() needs
 * nothing but the instance, asks the latch for the same reason a door does
 * [R1-F5], puts the parked listing down through the instance's OWN binding
 * (and REFUSES, leaving the instance intact and retryable, if the card will
 * not release it), clears the magic and hands the authority back. It performs
 * no other card op: giving an instance back must never look like a pass.
 *
 * [R7-#1] This is the door the caller's lifetime contract hangs on: a live
 * pruner MUST be deinitialised before its storage dies and before another
 * instance is initialised (vdog_pruner.h). It is also the ONLY way to move a
 * VDOG_ERR_PRUNER_CAPACITY refusal, because it is the only thing that makes
 * the module's authority pointer empty again.
 *
 * [R4-F2]/[R7-#3] The latch is held CONTINUOUSLY across the identity check,
 * the close, the magic clear and the authority clear: dropping it before the
 * magic (round 3) opened a window in which a door could walk into an instance
 * that was half-given-back, and asking the identity AFTER a read of *p (round
 * 6) judged storage this module had no proof was still alive.               */
int vdog_pruner_deinit(vdog_pruner_t *p)
{
    int rc;

    if (p == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* [R5-#2] The latch FIRST, then every read of the caller's object. With
     * the identity test outside the take (round 4) a thread could be told
     * "live", lose its thread while another deinit() completed, and then
     * reach the retirement of an instance that had already been given back -
     * and a door entering in the same window used the dead instance's fields.
     * Holding the latch across the close AND every clear is what makes "this
     * instance is retired" and "no door is inside" one fact.                */
    if (pru_take() != 0) {
        return VDOG_ERR_PRUNER_STATE; /* a door is inside: its handle and its
                                       * ledger are not mine to retire       */
    }
    /* [R7-#3] The pointer is asked before a byte of *p is read. A pointer the
     * module does not publish - a copy, a stranger, an instance that was
     * never initialised, one already given back - is READ BY NOTHING and is
     * the caller's to forget: nothing is held here for it, so there is
     * nothing to refuse, and VDOG_OK keeps this door idempotent.            */
    if (!pru_is_authority(p)) {
        pru_drop();
        return VDOG_OK;
    }
    rc = pru_lifecycle_retire(p);
    if (rc != VDOG_OK) {
        pru_drop();
        return rc; /* [R3-F4] the card kept it: flag, magic and authority all
                    * intact, so the retry is an instruction with an effect   */
    }
    __atomic_store_n(&s_pru_active, NULL, __ATOMIC_RELEASE);
    /* [R7-#1] The authority is empty: another instance may now be published,
     * and every door aimed at this one answers INVALID_ARG having read it.  */
    pru_drop();
    return VDOG_OK;
}

/* ---- the accounting answer (§5.1) ---------------------------------------
 * One capacity read ALWAYS; a catalog walk only when one is needed. On a
 * FULL pruner whose scan is already complete this costs exactly the one
 * capacity read and re-walks NOTHING (T-13); the way out of FULL is a lease
 * released, a lease expired, a pin removed, or a capacity read that shows
 * headroom recovered — and each of those clears the completed-scan claim. */
static int pru_protection_walk(vdog_pruner_t *p); /* defined with WP-2 below  */

int vdog_pruner_eval(vdog_pruner_t *p, vdog_pruner_status_t *out)
{
    pru_budget_t b;
    uint8_t eof = 0u;
    uint8_t answered = 1u;
    int rc;

    if (p == NULL || out == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
    }
    {
        /* [R6-#3] The verdict travels: "not a pruner at all" is
         * INVALID_ARG; "not one I published" (given back, or a pass
         * already inside) is STATE. One observation, with the latch
         * ours - see pru_enter()'s own comment.                           */
        const int e_ = pru_enter(p);
        if (e_ != 0) {
            return pru_refusal(e_);
        }
    }
    rc = pru_read_volume(p);
    if (rc != VDOG_OK) {
        if (rc == VDOG_ERR_PRUNER_CARD) {
            p->state = VDOG_PRUNER_FAULT; /* never autoformat (§5.7)         */
        }
        pru_fill_status(p, out);
        pru_leave(p);
        return rc;
    }
    /* The protection walk goes FIRST [M3]. The pass buckets every clip as
     * protected or rolling, so it has to see the SAME protection map a caller
     * is shown; walking the journal first and the records second would let one
     * status report a clip as rolling (pass, old map) and protected (fresh
     * fold) at the same time. Until a walk has completed there is no honest
     * accounting at all, which is exactly what accounting_valid means. */
    if (p->protection_walk_complete == 0u || p->protection_dirty != 0u) {
        rc = pru_protection_walk(p);
        if (rc == VDOG_ERR_PRUNER_CARD) {
            p->state = VDOG_PRUNER_FAULT; /* the card refused: never guess    */
            p->accounting_valid = 0u;
            pru_fill_status(p, out);
            pru_leave(p);
            return rc;
        }
        if (rc != VDOG_OK) {
            /* BUDGET (parked, handle kept) or RANGE (bytes that are not a
             * record): no pass, no verdict, nothing evictable. The state is
             * PRUNING, never IDLE: IDLE tells the writer the card is fine,
             * and that answer has to be EARNED by a completed walk the same
             * way FULL is. An unanswered question is not an all-clear [B1]. */
            p->accounting_valid = 0u;
            p->state = VDOG_PRUNER_PRUNING;
            pru_fill_status(p, out);
            pru_leave(p);
            return rc;
        }
    }
    pru_budget_start(p, &b);
    if (p->accounting_valid == 0u || p->scan_complete == 0u) {
        rc = pru_pass(p, &b, &eof);
        if (rc == VDOG_ERR_PRUNER_CARD) {
            p->state = VDOG_PRUNER_FAULT;
            p->accounting_valid = 0u;
            pru_fill_status(p, out);
            pru_leave(p);
            return rc;
        }
        if (rc == VDOG_ERR_PRUNER_RANGE) {
            pru_fill_status(p, out);
            pru_leave(p);
            return rc;
        }
        if (rc == VDOG_ERR_CAT_SCAN_INCOMPLETE) {
            /* [R1-F9] The journal holds a no-newline run too long to ever
             * become a record. That is neither a card fault nor progress:
             * the walk certified NOTHING, so no verdict (FULL included) may
             * be built from it - and the code travels to the caller
             * UNCHANGED instead of falling through to the "progress made,
             * call again" BUDGET below, which would hide a permanent
             * refusal behind the shape of a transient one.                  */
            p->state = VDOG_PRUNER_PRUNING;
            pru_fill_status(p, out);
            pru_leave(p);
            return rc;
        }
        if (rc != VDOG_OK && rc != VDOG_ERR_PRUNER_BUDGET) {
            /* [R2-F9][R3-F9] Anything else the scan answers - a seek, a read
             * or a close the driver refused - is a FACT, not a pause, and it
             * travels to the caller UNCHANGED instead of falling through to
             * the "progress made, call again" BUDGET at the bottom, which
             * would dress a permanent refusal in the shape of transient
             * progress. The card's own range (-64..-83) is a FAULT: never an
             * autoformat, never a guess. A catalog grammar answer (-100..-119
             * and friends) is not the card's fault, so the state stays
             * PRUNING - but EITHER way the published figures die with the
             * scan that produced them.                                       */
            p->state = (pru_error_is_card_fact(rc) != 0)
                           ? VDOG_PRUNER_FAULT
                           : VDOG_PRUNER_PRUNING;
            p->accounting_valid = 0u;
            pru_fill_status(p, out);
            pru_leave(p);
            return rc;
        }
    }
    rc = pru_derive(p);
    if (rc != VDOG_OK) {
        pru_fill_status(p, out);        /* overrun is REPORTED, not hidden   */
        pru_leave(p);
        return rc;
    }
    pru_classify(p);
    pru_fill_status(p, out);
    /* [R3-F3] The verdict is TAKEN, not remembered: reading p->state or
     * p->accounting_valid after pru_leave() lets another door move the
     * instance between the report and the return code, so the caller would
     * get a code that disagrees with the status it was just handed.          */
    answered = (p->accounting_valid != 0u) ? 1 : 0;
    pru_leave(p);
    if (answered == 0) {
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
    if (p == NULL || out_admit == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
    }
    {
        /* [R6-#3] The verdict travels: "not a pruner at all" is
         * INVALID_ARG; "not one I published" (given back, or a pass
         * already inside) is STATE. One observation, with the latch
         * ours - see pru_enter()'s own comment.                           */
        const int e_ = pru_enter(p);
        if (e_ != 0) {
            return pru_refusal(e_);
        }
    }
    rc = pru_read_volume(p);
    if (rc == VDOG_OK) {
        rc = pru_derive(p);
    }
    if (rc != VDOG_OK) {
        if (rc == VDOG_ERR_PRUNER_CARD) {
            p->state = VDOG_PRUNER_FAULT;
        }
        pru_leave(p);
        return rc;
    }
    *out_admit = (p->headroom_bytes >= p->need_bytes) ? 1u : 0u;
    pru_classify(p);
    pru_leave(p);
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

    if (p == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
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
/* The act itself, always under the latch: the fields below are exactly what a
 * completed pass PRICES (active.json and the two .part files through
 * pru_price_active) and what keeps a clip out of the candidate register, so
 * they belong to the section, not to the moment the writer happened to call. */
static void pru_apply_active(vdog_pruner_t *p, const char *clip_id,
                             uint64_t generation)
{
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

/* [R4-F1] The writer's word lands under the SAME latch every other door
 * takes, or it does not land at all. The round-2/3 mailbox is DELETED: it
 * remembered a request in instance fields for "the next door to apply", and a
 * pass that drained the mailbox at its point of no return and then kept
 * deleting could erase a clip the writer had named a moment EARLIER - the
 * pass was past its last check, so the request it owed could never be
 * observed, and a mailbox read that timed out looked exactly like an empty
 * mailbox. Serialized entry makes that shape impossible instead of merely
 * unlikely: either the request lands before the pass begins (the pass then
 * prices it and refuses it as a candidate), or the pass is inside and this
 * door answers VDOG_ERR_PRUNER_BUSY having written NOTHING - no deferred
 * apply exists, so "accepted" and "silently lost" are never the same return.
 * The writer retries at its own cadence, and a name it cannot trust
 * (VDOG_ERR_INVALID_ARG) never becomes a protection at all.                */
int vdog_pruner_set_active(vdog_pruner_t *p, const char *clip_id,
                           uint64_t generation)
{
    if (p == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
    }
    if (clip_id != NULL && vdog_catalog_id_ok(clip_id) != 1) {
        return VDOG_ERR_INVALID_ARG;
    }
    {
        const int e = pru_enter(p);

        if (e == -1) {
            return VDOG_ERR_PRUNER_BUSY; /* a pass or another door is inside:
                                          * NOTHING moved, ask again later    */
        }
        if (e != 0) {
            /* [R7-#3] Not the instance this module publishes, or not a pruner
             * any more - a byte-for-byte copy, a retired object, a stale stack
             * address. Either way the ARGUMENT is what is wrong, and the
             * latch was given back before a byte of it was read.            */
            return VDOG_ERR_INVALID_ARG;
        }
    }
    pru_apply_active(p, clip_id, generation);
    pru_leave(p);
    return VDOG_OK;
}


/* ============================================================================
 * WP-2 - protection: durable pins (section 5.4) and RAM leases (section 5.5).
 *
 * A pin is ONE durable record per event under <root>protection/events/, named
 * by the first 32 lowercase hex characters of SHA-256(event_id): a
 * client-supplied string NEVER becomes a path element, the file restates the
 * id, and the loader re-derives the digest and refuses a record whose name
 * does not match - the same self-binding rule 1.7's sal_tomb_parse applies to
 * clip_id. A lease is RAM-only [Q5]: a reboot ends the network session, and a
 * durable lease would protect footage nobody is reading.
 * ========================================================================== */

/* NO trailing separator: vdog_sd's element hygiene reads "events//" as an
 * empty element and refuses it with zero driver calls, and pru_join adds the
 * separator itself. One spelling, and it is the one the driver accepts. */
#define PRU_PIN_DIR_REL "protection/events"
#define PRU_PIN_NAME_CHARS (VDOG_PRUNER_DIGEST_CHARS + 5u) /* <32hex>.json    */
#define PRU_PIN_SUFFIX ".json"
#define PRU_PIN_TMP_SUFFIX ".json.tmp"

/* The canonical record, spelled exactly as section 3 freezes it:
 *   {"v":1,"event_id":"<36>","clip_count":N,
 *    "clip_ids":["<41>",..],"crc32":"<8>"}
 * The bound is the grammar's worst case: 10 ids, 2 count digits, and the
 * 8-hex CRC over the bytes that precede it. */
#define PRU_PIN_PRE "{\"v\":1,\"event_id\":\""
#define PRU_PIN_MID "\",\"clip_count\":"
#define PRU_PIN_LST ",\"clip_ids\":["
#define PRU_PIN_END "],\"crc32\":\""

/* The worst-case record: the four literals, the 36-char id, at most two count
 * digits, n quoted 41-char ids with their commas, the 8-hex CRC, the closing
 * quote and brace, and the NUL. DERIVED FROM THE SAME LITERALS the renderer
 * uses, so editing the grammar moves the bound with it instead of letting a
 * too-small bound silently refuse a legal 10-clip pin. */
#define PRU_PIN_WORST                                                        \
    ((sizeof(PRU_PIN_PRE) - 1u) + VDOG_PRUNER_EVENT_ID_CHARS +               \
     (sizeof(PRU_PIN_MID) - 1u) + 2u + (sizeof(PRU_PIN_LST) - 1u) +          \
     (VDOG_PRUNER_MAX_CLIPS_PER_EVENT * (VDOG_SEG_ID_CHARS + 2u)) +          \
     (VDOG_PRUNER_MAX_CLIPS_PER_EVENT - 1u) + (sizeof(PRU_PIN_END) - 1u) +   \
     VDOG_CRC32_HEX_CHARS + 2u + 1u)

#define PRU_PIN_MAX_RECORD PRU_PIN_WORST

_Static_assert(PRU_PIN_WORST >= 500u, "a 10-clip record is a real document");
_Static_assert(PRU_PIN_WORST < 1024u, "one bounded read, never a stream      ");

static int pru_hex_ok(char c)
{
    return ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) ? 1 : 0;
}

/* The frozen contract grammar (contracts/device-v1.yaml Uuid), stated as the
 * BYTE POSITIONS it requires: five lowercase-hex groups of 8-4-4-4-12 joined
 * by hyphens and nothing else. A client string one character off never becomes
 * a file name, and never reaches the card at all. */
static int pru_event_id_ok(const char *s)
{
    static const uint8_t group[5] = { 8u, 4u, 4u, 4u, 12u };
    unsigned i = 0u;
    unsigned g;
    unsigned k;

    if (s == NULL) {
        return 0;
    }
    for (g = 0u; g < 5u; ++g) {
        for (k = 0u; k < group[g]; ++k) {
            if (pru_hex_ok(s[i]) == 0) {
                return 0;
            }
            i++;
        }
        if (g != 4u) {
            if (s[i] != '-') {
                return 0;
            }
            i++;
        }
    }
    return (s[i] == '\0' && i == VDOG_PRUNER_EVENT_ID_CHARS) ? 1 : 0;
}

/* out is the 32 lowercase hex characters of SHA-256 over the 36-byte id. A
 * hashing refusal is a BUG face, not a data face: the caller treats "no
 * digest" as "authorizes nothing" and writes no file. */
static int pru_pin_digest_of(const char *event_id,
                             char out[VDOG_PRUNER_DIGEST_CHARS + 1u])
{
    vdog_sha256_t st;
    uint8_t raw[32];
    char hex[VDOG_SHA256_HEX_CHARS + 1u];
    int rc;

    out[0] = '\0';
    vdog_sha256_init(&st);
    rc = vdog_sha256_update(&st, (const uint8_t *)event_id,
                            (size_t)VDOG_PRUNER_EVENT_ID_CHARS);
    if (rc == VDOG_OK) {
        rc = vdog_sha256_finish(&st, raw);
    }
    if (rc == VDOG_OK) {
        rc = vdog_sha256_to_hex(raw, hex);
    }
    if (rc != VDOG_OK) {
        return -1;
    }
    memcpy(out, hex, VDOG_PRUNER_DIGEST_CHARS);
    out[VDOG_PRUNER_DIGEST_CHARS] = '\0';
    return 0;
}

static void pru_u32_text(uint32_t v, char *out, size_t *len_out)
{
    char tmp[10];
    size_t n = 0u;
    size_t i;

    if (v == 0u) {
        out[0] = '0';
        *len_out = 1u;
        return;
    }
    while (v != 0u) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    for (i = 0u; i < n; ++i) {
        out[i] = tmp[n - 1u - i];
    }
    *len_out = n;
}

static int pru_cmp_ids(const void *a, const void *b)
{
    const char *const *pa = (const char *const *)a;
    const char *const *pb = (const char *const *)b;

    return strcmp(*pa, *pb);
}

/* The ONE writer of the grammar. The loader re-renders and compares BYTES, so
 * a record this function would not produce is refused, and there is exactly
 * one spelling of "valid" on this card. */
static int pru_pin_render(const char *event_id, const char *const *ids,
                          uint32_t n, char *out, size_t cap, size_t *len_out)
{
    static const char PRE[] = PRU_PIN_PRE;
    static const char MID[] = PRU_PIN_MID;
    static const char LST[] = PRU_PIN_LST;
    static const char END[] = PRU_PIN_END;
    size_t at = 0u;
    size_t need;
    size_t digits = 0u;
    char dbuf[10];
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    uint32_t i;

    *len_out = 0u;
    if (event_id == NULL || ids == NULL || out == NULL || n == 0u ||
        n > VDOG_PRUNER_MAX_CLIPS_PER_EVENT) {
        return -1;
    }
    need = (sizeof(PRE) - 1u) + VDOG_PRUNER_EVENT_ID_CHARS +
           (sizeof(MID) - 1u) + 2u + (sizeof(LST) - 1u) +
           (n * (VDOG_SEG_ID_CHARS + 2u)) + (n - 1u) + (sizeof(END) - 1u) +
           VDOG_CRC32_HEX_CHARS + 2u;
    if (need + 1u > cap) {
        return -1;
    }
    memcpy(out + at, PRE, sizeof(PRE) - 1u);
    at += sizeof(PRE) - 1u;
    memcpy(out + at, event_id, VDOG_PRUNER_EVENT_ID_CHARS);
    at += VDOG_PRUNER_EVENT_ID_CHARS;
    memcpy(out + at, MID, sizeof(MID) - 1u);
    at += sizeof(MID) - 1u;
    pru_u32_text(n, dbuf, &digits);
    memcpy(out + at, dbuf, digits);
    at += digits;
    memcpy(out + at, LST, sizeof(LST) - 1u);
    at += sizeof(LST) - 1u;
    for (i = 0u; i < n; ++i) {
        if (i != 0u) {
            out[at++] = ',';
        }
        out[at++] = '"';
        memcpy(out + at, ids[i], VDOG_SEG_ID_CHARS);
        at += VDOG_SEG_ID_CHARS;
        out[at++] = '"';
    }
    {
        uint32_t crc = vdog_crc32_buf((const uint8_t *)out, at);

        vdog_crc32_to_hex(crc, hex);
    }
    memcpy(out + at, END, sizeof(END) - 1u);
    at += sizeof(END) - 1u;
    memcpy(out + at, hex, VDOG_CRC32_HEX_CHARS);
    at += VDOG_CRC32_HEX_CHARS;
    out[at++] = '"';
    out[at++] = '}';
    out[at] = '\0';
    *len_out = at;
    return 0;
}

/* Strict reader for the ONE grammar above: a byte below 0x20 or a backslash
 * anywhere refuses the record outright (no escape parser lives on this card),
 * every literal must sit exactly where the canonical form puts it, the count
 * must be canonical, the CRC must vouch for the bytes before it, and the
 * parsed values are RE-RENDERED and compared byte for byte. Anything the
 * writer would not have produced is "not a record": it authorizes nothing,
 * and the walk that meets one stops incomplete rather than delete it [M3]. */
static int pru_pin_parse(const char *buf, size_t len, char *event_id_out,
                         const char **ids_out, uint32_t ids_cap,
                         uint32_t *n_out)
{
    static const char PRE[] = PRU_PIN_PRE;
    static const char MID[] = PRU_PIN_MID;
    static const char LST[] = PRU_PIN_LST;
    static const char END[] = PRU_PIN_END;
    size_t at;
    size_t crc_at = 0u;
    const char *prev = NULL;
    size_t dn = 0u;
    uint32_t n = 0u;
    uint32_t i;
    char digits[10];
    char want[VDOG_CRC32_HEX_CHARS + 1u];
    char have[VDOG_CRC32_HEX_CHARS + 1u];
    const char *ids[VDOG_PRUNER_MAX_CLIPS_PER_EVENT];
    char canonical[PRU_PIN_MAX_RECORD];
    size_t clen = 0u;

    *n_out = 0u;
    if (buf == NULL || event_id_out == NULL || ids_out == NULL || len == 0u ||
        len > PRU_PIN_MAX_RECORD) {
        return -1;
    }
    for (at = 0u; at < len; ++at) {
        if (buf[at] == '\\' || (unsigned char)buf[at] < 0x20u) {
            return -1; /* escapes and raw control bytes are not this grammar */
        }
    }
    if (len < (sizeof(PRE) - 1u) || memcmp(buf, PRE, sizeof(PRE) - 1u) != 0) {
        return -1;
    }
    at = sizeof(PRE) - 1u;
    if (at + VDOG_PRUNER_EVENT_ID_CHARS + 1u > len) {
        return -1;
    }
    memcpy(event_id_out, buf + at, VDOG_PRUNER_EVENT_ID_CHARS);
    event_id_out[VDOG_PRUNER_EVENT_ID_CHARS] = '\0';
    if (pru_event_id_ok(event_id_out) == 0) {
        return -1;
    }
    at += VDOG_PRUNER_EVENT_ID_CHARS;
    if (at + (sizeof(MID) - 1u) > len ||
        memcmp(buf + at, MID, sizeof(MID) - 1u) != 0) {
        return -1;
    }
    at += sizeof(MID) - 1u;
    while (at < len && buf[at] >= '0' && buf[at] <= '9') {
        if (dn >= sizeof(digits)) {
            return -1;
        }
        digits[dn++] = buf[at++];
    }
    if (dn == 0u || dn > 2u) {
        return -1; /* canonical decimal, at most two digits (n <= 10)       */
    }
    if (dn > 1u && digits[0] == '0') {
        return -1;
    }
    for (i = 0u; i < dn; ++i) {
        n = (n * 10u) + (uint32_t)(digits[i] - '0');
    }
    if (n == 0u || n > VDOG_PRUNER_MAX_CLIPS_PER_EVENT || n > ids_cap) {
        return -1;
    }
    if (at + (sizeof(LST) - 1u) > len ||
        memcmp(buf + at, LST, sizeof(LST) - 1u) != 0) {
        return -1;
    }
    at += sizeof(LST) - 1u;
    for (i = 0u; i < n; ++i) {
        if (i != 0u) {
            if (at >= len || buf[at] != ',') {
                return -1;
            }
            at++;
        }
        if (at + 1u + VDOG_SEG_ID_CHARS + 1u > len || buf[at] != '"') {
            return -1;
        }
        at++;
        ids[i] = buf + at; /* borrowed: the caller copies while buf lives   */
        /* The writer sorts before it renders, so the canonical bytes carry the
         * set in STRICTLY ascending order. A record listing the same set some
         * other way is a second grammar for one claim: this reader would
         * believe it, and the next pin of the honest set could then never
         * match it byte for byte. memcmp over the fixed 36-byte window, not
         * strcmp: these tokens are borrowed from buf and have no terminator of
         * their own - the delimiter is the record, not the string.          */
        if (prev != NULL && memcmp(prev, ids[i], VDOG_SEG_ID_CHARS) >= 0) {
            return -1; /* out of order, or a repeat: not a rendering         */
        }
        prev = ids[i];
        at += VDOG_SEG_ID_CHARS;
        if (buf[at] != '"') {
            return -1;
        }
        at++;
    }
    if (at + (sizeof(END) - 1u) > len ||
        memcmp(buf + at, END, sizeof(END) - 1u) != 0) {
        return -1;
    }
    crc_at = at;
    at += sizeof(END) - 1u;
    if (at + VDOG_CRC32_HEX_CHARS + 2u > len) {
        return -1;
    }
    for (i = 0u; i < VDOG_CRC32_HEX_CHARS; ++i) {
        if (pru_hex_ok(buf[at + i]) == 0) {
            return -1;
        }
        want[i] = buf[at + i];
    }
    want[VDOG_CRC32_HEX_CHARS] = '\0';
    at += VDOG_CRC32_HEX_CHARS;
    if (buf[at] != '"' || buf[at + 1u] != '}' || at + 2u != len) {
        return -1; /* nothing after the final brace, ever                    */
    }
    {
        uint32_t crc = vdog_crc32_buf((const uint8_t *)buf, crc_at);

        vdog_crc32_to_hex(crc, have);
        if (memcmp(have, want, VDOG_CRC32_HEX_CHARS) != 0) {
            return -1; /* the record does not vouch for its own bytes       */
        }
    }
    /* And would the writer have produced THESE bytes? A record that parses but
     * re-renders differently is not a record: it would survive on the card
     * only to be refused by the next loader, so it protects nothing now. */
    if (pru_pin_render(event_id_out, ids, n, canonical, sizeof(canonical),
                       &clen) != 0) {
        return -1;
    }
    if (clen != len || memcmp(canonical, buf, len) != 0) {
        return -1;
    }
    for (i = 0u; i < n; ++i) {
        ids_out[i] = ids[i];
    }
    *n_out = n;
    return 0;
}

/* ---- the protection caches --------------------------------------------- */

static vdog_pruner_pin_ev_t *pru_pin_find(vdog_pruner_t *p, const char *digest)
{
    uint32_t i;

    for (i = 0u; i < VDOG_PRUNER_PIN_SLOTS; ++i) {
        if (p->pins[i].used != 0u && strcmp(p->pins[i].digest, digest) == 0) {
            return &p->pins[i];
        }
    }
    return NULL;
}

static vdog_pruner_pin_ev_t *pru_pin_free(vdog_pruner_t *p)
{
    uint32_t i;

    for (i = 0u; i < VDOG_PRUNER_PIN_SLOTS; ++i) {
        if (p->pins[i].used == 0u) {
            return &p->pins[i];
        }
    }
    return NULL; /* a full cache REFUSES; it never evicts a cached record   */
}

static vdog_pruner_pin_clip_t *pru_pclip_find(vdog_pruner_t *p,
                                              const char *clip_id)
{
    uint32_t i;

    for (i = 0u; i < VDOG_PRUNER_PIN_CLIPS; ++i) {
        if (p->pclip[i].used != 0u &&
            strcmp(p->pclip[i].clip_id, clip_id) == 0) {
            return &p->pclip[i];
        }
    }
    return NULL;
}

static vdog_pruner_pin_clip_t *pru_pclip_free(vdog_pruner_t *p)
{
    uint32_t i;

    for (i = 0u; i < VDOG_PRUNER_PIN_CLIPS; ++i) {
        if (p->pclip[i].used == 0u) {
            return &p->pclip[i];
        }
    }
    return NULL;
}

static uint32_t pru_pclip_used(const vdog_pruner_t *p)
{
    uint32_t i;
    uint32_t n = 0u;

    for (i = 0u; i < VDOG_PRUNER_PIN_CLIPS; ++i) {
        if (p->pclip[i].used != 0u) {
            n++;
        }
    }
    return n;
}

/* [R2-F7] ONE way to put the parked listing down, and it ANSWERS. A close the
 * card refused means the listing is not proven released: the driver's
 * live-ancestor rule then refuses every remove under this directory until the
 * handle is gone, so a caller that is about to DELETE must not proceed over a
 * refused close, and a walk about to publish "I read the whole tree" must not
 * do so over one either. Where the verdict cannot change the answer the
 * caller still says (void) - the walk's primary verdict stands and the stuck
 * handle surfaces on the next door that asks the card.                       */
static int pru_pin_dir_close(vdog_pruner_t *p)
{
    int rc = VDOG_OK;

    if (p->pin_dir_open != 0u) {
        rc = vdog_sd_dir_close(p->sd, &p->pin_dir);
        if (rc == VDOG_OK) {
            p->pin_dir_open = 0u; /* the listing is down: nothing is owed    */
        } else if (!vdog_sd_close_is_retryable(p->sd, rc)) {
            /* [R5-#4] The session that owned this listing has been torn down
             * (or the handle was never ours): there is no close left to ask,
             * so the claim goes with the session. A claim kept past that
             * point is a lie about a live ancestor that would refuse every
             * protection remove for the rest of the mount AND strand the
             * slot the next mount hands somebody else. pin_walk_restart stays
             * set: the walk that follows re-opens and re-reads every name
             * rather than trusting a cursor the card never answered.        */
            p->pin_dir_open = 0u; /* no close is left to ask                 */
            p->pin_walk_restart = 1u;
        } else {
            /* [R2-F7] The card kept the handle open. The flag must tell the
             * truth (the handle is still ours to release) and mark the walk
             * for a restart: resuming THAT handle would continue past the
             * entry that tripped the pass, and the EOF sweep below would
             * drop the claim it never answered.                              */
            p->pin_walk_restart = 1u;
        }
    }
    return rc;
}

/* Drops every protection claim and the parked walk handle. Called to start a
 * walk from nothing, by card_removed, and whenever the cached view can no
 * longer be trusted. Safe at any time: nothing is evictable while
 * protection_walk_complete is 0, so a cleared map can never UNDER-protect a
 * clip - it only makes the next call ask the card again. */
static void pru_protection_reset(vdog_pruner_t *p)
{
    uint32_t i;

    for (i = 0u; i < VDOG_PRUNER_PIN_SLOTS; ++i) {
        p->pins[i].used = 0u;
        p->pins[i].n_clips = 0u;
        p->pins[i].digest[0] = '\0';
    }
    for (i = 0u; i < VDOG_PRUNER_PIN_CLIPS; ++i) {
        p->pclip[i].used = 0u;
        p->pclip[i].refcount = 0u;
        p->pclip[i].alloc_bytes = 0ull;
        p->pclip[i].clip_id[0] = '\0';
    }
    /* [R3-F2] Was the map HOLDING claims when this error dropped it? Then the
     * zero it leaves behind is a figure nobody reloaded, and the durable
     * records those claims came from are STILL ON THE CARD: a pin admitted
     * against that zero is bytes the ceiling never granted, and the eviction
     * pass can take a clip the card still protects. Marked stale until a walk
     * reaches the listing's EOF. An EMPTY map is a different matter: nothing
     * was lost, zero is what the card's last answer said, and refusing the
     * door then would strand the repair path - the claim that failed to
     * publish is exactly the claim its own re-file fixes [R2-F1].            */
    if (p->pins_loaded != 0u || p->protected_bytes != 0ull) {
        p->protection_stale = 1u;
    }
    p->protected_bytes = 0ull;
    p->protection_walk_complete = 0u;
    p->pins_loaded = 0u;
    p->pins_refused = 0u;
    /* [R2-F1] the seen-set describes THIS map. A drop that leaves a stale
     * mark behind would have a later EOF release claims it never saw, or
     * keep claims the listing disproved: the sweep dies with the map.      */
    p->sweep_armed = 0u;
    p->sweep_bits = 0u;
    /* Every register entry carries a PROTECTED mark this map gave it. Drop the
     * map and those marks are unsupported claims, and an unsupported "rolling"
     * is exactly a clip WP-3 would delete out from under a protection record.
     * So the register does not outlive the map that marked it: the pass that
     * refills it runs under the walk that replaces it [M3][B4]. */
    pru_scan_invalidate(p);
    (void)pru_pin_dir_close(p);
}

static int pru_pin_dir_path(const vdog_pruner_t *p, char *out, size_t cap)
{
    return pru_path(p->cat, PRU_PIN_DIR_REL, out, cap);
}

/* <root>protection/events/<digest>.json, or the same with .json.tmp. The name
 * is built from a digest THIS module computed, never from caller text. */
static int pru_pin_record_path(const vdog_pruner_t *p, const char *digest,
                               uint8_t as_tmp, char *out, size_t cap)
{
    char dir[VDOG_SD_PATH_MAX + 1u];
    char name[VDOG_PRUNER_DIGEST_CHARS + sizeof(PRU_PIN_TMP_SUFFIX) + 1u];
    const char *suf = (as_tmp != 0u) ? PRU_PIN_TMP_SUFFIX : PRU_PIN_SUFFIX;
    size_t sl = strlen(suf);
    size_t nl;

    if (strlen(digest) != VDOG_PRUNER_DIGEST_CHARS) {
        return -1;
    }
    if (pru_pin_dir_path(p, dir, sizeof(dir)) != 0) {
        return -1;
    }
    memcpy(name, digest, VDOG_PRUNER_DIGEST_CHARS);
    memcpy(name + VDOG_PRUNER_DIGEST_CHARS, suf, sl);
    nl = VDOG_PRUNER_DIGEST_CHARS + sl;
    name[nl] = '\0';
    return pru_join(dir, name, out, cap);
}

static int pru_hex_digest_name(const char *name, size_t len)
{
    size_t i;

    for (i = 0u; i < len; ++i) {
        if (pru_hex_ok(name[i]) == 0) {
            return 0;
        }
    }
    return 1;
}

static int pru_hex_name_ok(const char *name)
{
    if (strlen(name) != PRU_PIN_NAME_CHARS) {
        return 0;
    }
    if (pru_hex_digest_name(name, VDOG_PRUNER_DIGEST_CHARS) == 0) {
        return 0;
    }
    return (strcmp(name + VDOG_PRUNER_DIGEST_CHARS, PRU_PIN_SUFFIX) == 0) ? 1
                                                                         : 0;
}

/* The parser borrows each clip id out of the read buffer: 41 characters with
 * no terminator of their own, because the record itself is the delimiter.
 * Nothing may be ASKED of a borrowed token (id_ok, strcmp, prove_clip all
 * strlen it), so every consumer copies the window into its own terminated
 * slot first. A judge that reads past a token is a judge that answers for
 * bytes the card never named. */
static int pru_pin_own_ids(const char *const *borrowed, uint32_t n, char *store,
                           const char **out)
{
    uint32_t i;

    for (i = 0u; i < n; ++i) {
        memcpy(store + (i * (VDOG_SEG_ID_CHARS + 1u)), borrowed[i],
               VDOG_SEG_ID_CHARS);
        store[(i * (VDOG_SEG_ID_CHARS + 1u)) + VDOG_SEG_ID_CHARS] = '\0';
        out[i] = store + (i * (VDOG_SEG_ID_CHARS + 1u));
    }
    return 0;
}

static int pru_pin_read_at(vdog_pruner_t *p, const char *path,
                           const char *digest, char *buf, size_t cap,
                           char *event_id_out, const char **ids_out,
                           uint32_t *n_out);

/* Reads and validates the record for one event id: the name is derived from
 * the id here, so a caller cannot ask for a record by path.
 *   VDOG_OK                     a complete, self-consistent, name-bound record
 *   VDOG_ERR_PRUNER_NOT_FOUND   the card has no such record
 *   VDOG_ERR_PRUNER_CARD        the card refused the read
 *   VDOG_ERR_PRUNER_RANGE       bytes on a card that are NOT a record, or a
 *                               record whose name does not bind its content
 * ids_out[i] points into buf, so copy before buf dies. */
static int pru_pin_read(vdog_pruner_t *p, const char *event_id, char *buf,
                        size_t cap, char *event_id_out, const char **ids_out,
                        uint32_t *n_out)
{
    char digest[VDOG_PRUNER_DIGEST_CHARS + 1u];
    char path[VDOG_SD_PATH_MAX + 1u];

    if (pru_pin_digest_of(event_id, digest) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (pru_pin_record_path(p, digest, 0u, path, sizeof(path)) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    return pru_pin_read_at(p, path, digest, buf, cap, event_id_out, ids_out,
                           n_out);
}

/* The ONE writer: .tmp -> write -> flush -> close -> rename. Every failure
 * removes the .tmp (best effort) and leaves the tree exactly as it was: zero
 * files, zero bytes of protection. Durability is the CLOSE's verdict, never
 * the write's (the 1.7 rule). */
static int pru_pin_write(vdog_pruner_t *p, const char *event_id,
                         const char *const *ids, uint32_t n)
{
    char digest[VDOG_PRUNER_DIGEST_CHARS + 1u];
    char tmp[VDOG_SD_PATH_MAX + 1u];
    char dst[VDOG_SD_PATH_MAX + 1u];
    char record[PRU_PIN_MAX_RECORD];
    size_t len = 0u;
    vdog_sd_handle_t h;
    uint32_t written = 0u;
    int rc;

    if (pru_pin_digest_of(event_id, digest) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (pru_pin_render(event_id, ids, n, record, sizeof(record), &len) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (pru_pin_record_path(p, digest, 1u, tmp, sizeof(tmp)) != 0 ||
        pru_pin_record_path(p, digest, 0u, dst, sizeof(dst)) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    rc = vdog_sd_open_recording(p->sd, tmp, 1u, 1u, &h);
    if (rc != VDOG_OK) {
        return VDOG_ERR_PRUNER_CARD;
    }
    rc = vdog_sd_write(p->sd, &h, (const uint8_t *)record, (uint32_t)len,
                       &written);
    if (rc == VDOG_OK && written != (uint32_t)len) {
        rc = VDOG_ERR_PRUNER_CARD; /* a short write is not a record         */
    }
    if (rc == VDOG_OK) {
        rc = vdog_sd_flush(p->sd, &h);
    }
    if (vdog_sd_close(p->sd, &h) != VDOG_OK && rc == VDOG_OK) {
        rc = VDOG_ERR_PRUNER_CARD;
    }
    if (rc != VDOG_OK) {
        (void)vdog_sd_remove(p->sd, tmp);
        return VDOG_ERR_PRUNER_CARD;
    }
    rc = vdog_sd_rename(p->sd, tmp, dst);
    if (rc != VDOG_OK) {
        (void)vdog_sd_remove(p->sd, tmp);
        return VDOG_ERR_PRUNER_CARD;
    }
    return VDOG_OK;
}

/* Folds one record into the caches using PRE-COMPUTED prices: the caller
 * proved every clip BEFORE any file was written, so a fold can never half
 * succeed on a budget. prices[i] == 0 means the card does not agree to that
 * clip: it protects nothing and is not entered. */
/* Gives back EXACTLY what one record brought, by the pclip slots its own fold
 * marked [R2-F1][T-6]: a shared clip loses one refcount, a clip whose last
 * record is going takes its own priced bytes with it. No second measurement,
 * so the figure that entered protected_bytes is the figure that leaves it. */
static void pru_pin_release_bits(vdog_pruner_t *p, uint32_t *bits)
{
    uint32_t i;

    for (i = 0u; i < VDOG_PRUNER_PIN_CLIPS; ++i) {
        vdog_pruner_pin_clip_t *pc;

        if ((*bits & (1u << i)) == 0u) {
            continue;
        }
        *bits &= ~(1u << i);
        pc = &p->pclip[i];
        if (pc->used == 0u || pc->refcount == 0u) {
            continue; /* nothing of this record's is left in that slot       */
        }
        pc->refcount = (uint16_t)(pc->refcount - 1u);
        if (pc->refcount != 0u) {
            continue; /* another record still names it: it stays protected   */
        }
        if (p->protected_bytes >= pc->alloc_bytes) {
            p->protected_bytes -= pc->alloc_bytes;
        }
        pc->used = 0u;
        pc->alloc_bytes = 0ull;
        pc->clip_id[0] = '\0';
    }
}

/* The refresh's EOF sweep: every record the listing did NOT name leaves the
 * books with precisely its own figures [R2-F1]. The card is the authority for
 * what is protected, and the listing is the card's answer - so an unmarked
 * record is a claim whose authority is gone. It may not be re-read to check
 * (its bytes may already be gone) and it may not be kept "just in case" (that
 * is a clip nobody can evict, forever).                                    */
static void pru_pin_sweep_drop(vdog_pruner_t *p, uint32_t seen)
{
    uint32_t i;

    for (i = 0u; i < VDOG_PRUNER_PIN_SLOTS; ++i) {
        vdog_pruner_pin_ev_t *ev = &p->pins[i];
        uint32_t bits;

        if (ev->used == 0u || (seen & (1u << i)) != 0u) {
            continue;
        }
        bits = ev->clip_bits;
        pru_pin_release_bits(p, &bits);
        ev->used = 0u;
        ev->n_clips = 0u;
        ev->clip_bits = 0u;
        ev->digest[0] = '\0';
        if (p->pins_loaded > 0u) {
            p->pins_loaded--;
        }
    }
}

/* The add side of a fold, shared by a first fold and by a reconciliation
 * [R3-F1]. It takes EXACTLY the claims it reports in *bits_out and, on any
 * failure, gives every one of them back: the caller's existing map is then
 * untouched, which is the only reason a fold that runs out of cache is a
 * refusal rather than a half-charged book.                                  */
static int pru_pin_take(vdog_pruner_t *p, const char *const *ids,
                        const uint64_t *prices, uint32_t n,
                        uint32_t *bits_out)
{
    vdog_pruner_pin_clip_t *pc;
    uint32_t bits = 0u;
    uint32_t i;

    *bits_out = 0u;
    for (i = 0u; i < n; ++i) {
        pc = pru_pclip_find(p, ids[i]);
        if (pc != NULL) {
            /* Another record already paid for this clip. THIS record still
             * names it, and the clip leaves protected_bytes only when the
             * LAST record naming it goes away: the refcount is what unpin
             * subtracts against, so skipping it here would let the first
             * unpin free a clip a second event is still holding [T-6]. */
            pc->refcount = (uint16_t)(pc->refcount + 1u);
            bits |= (1u << (uint32_t)(pc - p->pclip));
            continue;
        }
        if (prices[i] == 0ull) {
            continue; /* the card does not agree to it: it protects nothing  */
        }
        pc = pru_pclip_free(p);
        if (pc == NULL) {
            pru_pin_release_bits(p, &bits); /* nothing of this record's stays */
            return VDOG_ERR_PRUNER_QUOTA; /* the cache is bounded [H1]       */
        }
        memcpy(pc->clip_id, ids[i], VDOG_SEG_ID_CHARS + 1u);
        pc->alloc_bytes = prices[i];
        pc->refcount = 1u;
        pc->used = 1u;
        bits |= (1u << (uint32_t)(pc - p->pclip));
        if (pru_add_u64(p->protected_bytes, prices[i],
                        &p->protected_bytes) != 0) {
            p->protected_bytes -= prices[i];
            p->accounting_overrun = 1u;
            pc->used = 0u;
            pc->clip_id[0] = '\0';
            pru_pin_release_bits(p, &bits); /* this record owes nothing      */
            return VDOG_ERR_PRUNER_RANGE;
        }
    }
    *bits_out = bits;
    return VDOG_OK;
}

static int pru_pin_fold(vdog_pruner_t *p, const char *digest,
                        const char *const *ids, const uint64_t *prices,
                        uint32_t n)
{
    vdog_pruner_pin_ev_t *ev;
    uint32_t bits = 0u;
    int rc;

    ev = pru_pin_find(p, digest);
    if (ev != NULL) {
        /* [R2-F1] Already folded - and a REFRESH that re-read this very
         * record must say so in the seen-set, or its EOF would drop a claim
         * the listing just PROVED. The idempotence of the bytes is not the
         * end of the story: the sweep judges records by whether THIS walk
         * saw them, and it saw this one.                                    */
        if (p->sweep_armed != 0u) {
            const uint32_t slot = (uint32_t)(ev - p->pins);
            p->sweep_bits |= (slot < VDOG_PRUNER_PIN_SLOTS)
                                 ? (1u << slot) : 0u;
        }
        /* [R3-F1] The digest is sha256(event id): it names the OWNER of the
         * file, never the file's CONTENT. A record that was repaired under
         * the same name - damaged bytes replaced by a claim over a different
         * set - therefore reaches this branch with a cached clip set that is
         * no one's answer any more. Returning VDOG_OK on the digest match
         * left the OLD clip charged and the NEW one unpriced and unmarked,
         * so the refresh priced nothing for it, the EOF sweep had no reason
         * to drop it, and the eviction pass deleted a clip the card had just
         * been told is protected. Reconcile instead: take the record's own
         * claims FIRST (a fold that cannot pay keeps the old set rather than
         * under-protecting), then give back exactly what the cached set
         * brought. Reference counts move the same way, so a clip two events
         * both name survives the reconciliation on the other event's refcount
         * [T-6].                                                             */
        rc = pru_pin_take(p, ids, prices, n, &bits);
        if (rc != VDOG_OK) {
            return rc; /* the cached claims stand: over-protect, never under */
        }
        {
            uint32_t stale_bits = ev->clip_bits;

            pru_pin_release_bits(p, &stale_bits);
            ev->clip_bits = bits;
        }
        ev->n_clips = n;
        ev->gen++;
        return VDOG_OK;
    }
    /* The record's slot is reserved BEFORE the clips are paid for: the
     * record then knows, as it goes, exactly which pclip entries its own
     * money bought, and a fold that fails halfway gives all of it back
     * instead of leaving refcounts and bytes behind with no owner [R2-F1]. */
    ev = pru_pin_free(p);
    if (ev == NULL) {
        return VDOG_ERR_PRUNER_QUOTA; /* the cache is bounded [H1]           */
    }
    rc = pru_pin_take(p, ids, prices, n, &bits);
    if (rc != VDOG_OK) {
        ev->used = 0u;
        ev->n_clips = 0u;
        ev->clip_bits = 0u;
        ev->digest[0] = '\0';
        return rc;
    }
    memcpy(ev->digest, digest, VDOG_PRUNER_DIGEST_CHARS + 1u);
    ev->n_clips = n;
    ev->gen++;
    ev->clip_bits = bits;
    ev->used = 1u;
    p->pins_loaded++;
    if (p->sweep_armed != 0u) {
        const uint32_t slot = (uint32_t)(ev - p->pins);
        p->sweep_bits |= (slot < VDOG_PRUNER_PIN_SLOTS) ? (1u << slot) : 0u;
    }
    return VDOG_OK;
}

/* Drops one record's contributions: a clip another record still names keeps
 * its bytes; only a refcount reaching zero leaves protected_bytes, carrying
 * out EXACTLY the figure it brought - no second measurement to disagree [T-6].
 * [R4-F5] The refs it gives back are the CACHED ones, never a list freshly
 * read off the card. The digest names the OWNER of the file, not its content
 * [R3-F1], so the bytes now under <digest>.json can claim a different set
 * than the set this boot folded and paid for: cache E1 -> A and E2 -> B, then
 * E1's durable record is replaced with a claim over B. Unpinning E1 on the
 * freshly-read list decremented E2's reference to B (whose bytes then left
 * protected_bytes while E2 still believes it is protected) and left A's
 * charge with no owner at all - the card's fact and this module's books now
 * disagreeing about who pays. The cache is the ONLY authority on what the
 * fold charged, exactly as it is for the reconcile above.                   */
static void pru_pin_unfold(vdog_pruner_t *p, const char *digest)
{
    vdog_pruner_pin_ev_t *ev = pru_pin_find(p, digest);
    uint32_t bits;

    if (ev == NULL) {
        return;
    }
    bits = ev->clip_bits; /* BEFORE the slot dies: this is the receipt        */
    ev->used = 0u;
    ev->n_clips = 0u;
    ev->clip_bits = 0u; /* the slot is free: its bits died with the record   */
    if (p->pins_loaded > 0u) {
        p->pins_loaded--;
    }
    pru_pin_release_bits(p, &bits);
}

/* ---- the protection walk [M3] ------------------------------------------
 * ONE bounded dir_open/dir_read/dir_close of <root>protection/events/ with a
 * PARKED handle between calls. Resuming by entry COUNT would let a record that
 * landed at a skipped position go unseen while the walk still called itself
 * finished, and pruning against a partial view of protection is exactly the
 * "silently overwrite protected clips" failure this stage forbids. A budget
 * exhaustion therefore parks the open handle and leaves
 * protection_walk_complete at 0; so does a card refusal and so does a name
 * that is not a record (this module never deletes what it did not write). */
static int pru_pin_read_at(vdog_pruner_t *p, const char *path,
                           const char *digest, char *buf, size_t cap,
                           char *event_id_out, const char **ids_out,
                           uint32_t *n_out)
{
    vdog_sd_handle_t h;
    uint64_t size = 0ull;
    uint32_t got = 0u;
    char bound[VDOG_PRUNER_DIGEST_CHARS + 1u];
    int rc;

    *n_out = 0u;
    rc = vdog_sd_open_recording(p->sd, path, 0u, 0u, &h);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        return VDOG_ERR_PRUNER_NOT_FOUND; /* vanished mid-walk: not complete */
    }
    if (rc != VDOG_OK) {
        return VDOG_ERR_PRUNER_CARD;
    }
    rc = vdog_sd_size(p->sd, &h, &size);
    if (rc == VDOG_OK && size > cap) {
        rc = VDOG_ERR_PRUNER_RANGE; /* oversized: never a record, never read */
    }
    if (rc == VDOG_OK) {
        rc = vdog_sd_read(p->sd, &h, (uint8_t *)buf, (uint32_t)size, &got);
    }
    if (vdog_sd_close(p->sd, &h) != VDOG_OK && rc == VDOG_OK) {
        rc = VDOG_ERR_PRUNER_CARD;
    }
    if (rc != VDOG_OK) {
        return (rc == VDOG_ERR_PRUNER_RANGE) ? rc : VDOG_ERR_PRUNER_CARD;
    }
    if (got == 0u || (uint64_t)got != size) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (pru_pin_parse(buf, got, event_id_out, ids_out,
                      VDOG_PRUNER_MAX_CLIPS_PER_EVENT, n_out) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    /* The name binds the content: the digest re-derived from the id the FILE
     * restates must be the digest in the name we opened. A record renamed or
     * copied by hand authorizes nothing, and the walk stops incomplete. */
    if (pru_pin_digest_of(event_id_out, bound) != 0 ||
        strcmp(bound, digest) != 0) {
        *n_out = 0u;
        return VDOG_ERR_PRUNER_RANGE;
    }
    return VDOG_OK;
}

/* Validates a pin request and puts the ids in CANONICAL (sorted) order: the
 * record has ONE spelling, so the same set always re-renders to the same
 * bytes, which is what makes "same id + same set is a no-op, same id + a
 * different set is a conflict" a byte comparison rather than a mood. */
static int pru_pin_request_ok(const char *event_id, const char *const *ids,
                              uint32_t n, const char **idbuf,
                              uint32_t idbuf_cap, char *idstore)
{
    uint32_t i;

    if (pru_event_id_ok(event_id) == 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (ids == NULL || n == 0u || n > VDOG_PRUNER_MAX_CLIPS_PER_EVENT ||
        n > idbuf_cap) {
        return VDOG_ERR_INVALID_ARG;
    }
    for (i = 0u; i < n; ++i) {
        if (ids[i] == NULL || vdog_catalog_id_ok(ids[i]) != 1) {
            return VDOG_ERR_INVALID_ARG;
        }
        memcpy(idstore + (i * (VDOG_SEG_ID_CHARS + 1u)), ids[i],
               VDOG_SEG_ID_CHARS + 1u);
        idbuf[i] = idstore + (i * (VDOG_SEG_ID_CHARS + 1u));
    }
    qsort((void *)idbuf, (size_t)n, sizeof(idbuf[0]), pru_cmp_ids);
    for (i = 1u; i < n; ++i) {
        if (strcmp(idbuf[i - 1u], idbuf[i]) == 0) {
            return VDOG_ERR_INVALID_ARG; /* the same clip named twice        */
        }
    }
    return VDOG_OK;
}

/* Proves every id that is not already priced and reports what a fold would
 * ADD. A clip another record already names adds nothing: two events naming
 * one clip move protected_bytes ONCE [T-6]. */
static int pru_price_new(vdog_pruner_t *p, const char *const *ids,
                         uint32_t n, uint64_t *prices, uint32_t *slots_out,
                         uint64_t *bytes_out)
{
    pru_budget_t b;
    uint64_t add = 0ull;
    uint32_t slots = 0u;
    uint32_t i;
    int rc;

    pru_budget_start(p, &b);
    for (i = 0u; i < n; ++i) {
        prices[i] = 0ull;
        if (pru_pclip_find(p, ids[i]) != NULL) {
            continue;
        }
        rc = pru_prove_clip(p, &b, ids[i], 0u, 0ull, NULL, NULL, &prices[i]);
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            return VDOG_ERR_PRUNER_BUDGET;
        }
        if (rc == VDOG_ERR_PRUNER_CARD) {
            return VDOG_ERR_PRUNER_CARD;
        }
        if (prices[i] == 0ull) {
            /* The card does not agree to this clip: absent, tombstone-owned,
             * a manifest that is not canonical, or media that are not at the
             * sizes that manifest declares. A claim naming it is REFUSED
             * whole, not filed with a hole in it: the contract's rule is
             * all-or-nothing across 1..10 clips, and a half-filed record
             * would let a caller believe its download was protected while the
             * missing clip went straight into the next pass [T-11]. */
            return VDOG_ERR_PRUNER_GONE;
        }
        slots++;
        if (pru_add_u64(add, prices[i], &add) != 0) {
            return VDOG_ERR_PRUNER_RANGE;
        }
    }
    *slots_out = slots;
    *bytes_out = add;
    return VDOG_OK;
}

static int pru_ensure_pin_dir(vdog_pruner_t *p)
{
    char dir[VDOG_SD_PATH_MAX + 1u];
    char parent[VDOG_SD_PATH_MAX + 1u];
    size_t at;
    int rc;

    if (pru_pin_dir_path(p, dir, sizeof(dir)) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    /* "<root>protection/events" -> "<root>protection". The walk never makes a
     * directory; only these two doors do, and only for their own tree. */
    at = strlen(dir);
    while (at > 0u && dir[at - 1u] != '/') {
        at--;
    }
    if (at < 2u) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    memcpy(parent, dir, at - 1u);
    parent[at - 1u] = '\0'; /* the name ends where the separator began     */
    rc = vdog_sd_mkdir(p->sd, parent);
    if (rc != VDOG_OK && rc != VDOG_ERR_SD_EXISTS) {
        return VDOG_ERR_PRUNER_CARD;
    }
    rc = vdog_sd_mkdir(p->sd, dir);
    if (rc != VDOG_OK && rc != VDOG_ERR_SD_EXISTS) {
        return VDOG_ERR_PRUNER_CARD;
    }
    return VDOG_OK;
}

static uint32_t pru_pin_used(const vdog_pruner_t *p)
{
    uint32_t i;
    uint32_t n = 0u;

    for (i = 0u; i < VDOG_PRUNER_PIN_SLOTS; ++i) {
        if (p->pins[i].used != 0u) {
            n++;
        }
    }
    return n;
}

/* The budgeted walk. VDOG_OK only when it reached EOF with every record
 * folded; VDOG_ERR_PRUNER_BUDGET while parked; VDOG_ERR_PRUNER_CARD when the
 * card refused; VDOG_ERR_PRUNER_RANGE when it met bytes that are not a
 * record. Any non-OK answer leaves protection_walk_complete at 0, which is
 * what makes every eviction refuse [M3]. */
static int pru_protection_walk(vdog_pruner_t *p)
{
    char dir[VDOG_SD_PATH_MAX + 1u];
    char path[VDOG_SD_PATH_MAX + 1u];
    char buf[PRU_PIN_MAX_RECORD];
    char event_id[VDOG_PRUNER_EVENT_ID_CHARS + 1u];
    const char *ids[VDOG_PRUNER_MAX_CLIPS_PER_EVENT];
    const char *owned[VDOG_PRUNER_MAX_CLIPS_PER_EVENT];
    char own_store[VDOG_PRUNER_MAX_CLIPS_PER_EVENT * (VDOG_SEG_ID_CHARS + 1u)];
    uint64_t prices[VDOG_PRUNER_MAX_CLIPS_PER_EVENT];
    char digest[VDOG_PRUNER_DIGEST_CHARS + 1u];
    vdog_manifest_facts_t facts;
    vdog_sd_dirent_t ent;
    pru_budget_t b;
    uint8_t found = 0u;
    uint32_t n = 0u;
    uint32_t i;
    uint32_t left;
    int rc;

    pru_budget_start(p, &b);

    if (p->pin_dir_open == 0u) { /* a fresh walk, not a parked resume        */
        if (p->protection_walk_ever == 0u) {
            /* No walk has ever answered for this card: there is nothing
             * credible to keep, so the map starts from nothing - and the
             * door gate below keeps every quota judgment off it until THIS
             * walk reaches EOF [R1-F2].                                     */
            pru_protection_reset(p);
            p->sweep_armed = 0u;
            p->sweep_bits = 0u;
        } else {
            /* [R2-F1] A REFRESH folds INTO the map it already holds and lets
             * go of a record only at EOF, once the listing has proved it
             * gone. Round 1 cleared the map here instead, which handed every
             * door a PARTIAL cache for the length of the refresh: with two
             * events at the ceiling and a grant that folded one, a third
             * claim read a protected_bytes that was missing the other and
             * committed past the quota. An over-estimate refuses too much and
             * expires with the walk; an under-estimate is a clip deleted out
             * from under its record. So the map is never taken away mid-read,
             * and the seen-set below is what makes it exact again.          */
            p->sweep_armed = 1u;
            p->sweep_bits = 0u;
            /* The claim "I have read the whole tree" dies the moment a new
             * read starts: until THIS listing reaches EOF the map is one the
             * card has not answered for, and [M3] forbids an eviction on a
             * partial protection view. The map itself stays - doors judge
             * against an over-estimate that only ever refuses too much.    */
            p->protection_walk_complete = 0u;
            /* [R2-F1][M3] The map is what survives a refresh; the BOOKS do
             * not. Every register entry and bucket figure carries a
             * PROTECTED/ROLLING label the map THIS walk is about to re-answer
             * issued, and an unsupported "rolling" is exactly a clip WP-3
             * would delete out from under a protection record - the same
             * law that made Round 1 clear them with the map. The register
             * must not outlive the walk that must answer for it: the
             * completed-scan claim, the buckets and the register go NOW,
             * and Phase A refills them under THIS walk's EOF before any
             * verdict may read them. (The doors that set protection_dirty
             * already zeroed accounting_valid; a register that Phase A
             * would re-walk over cannot be re-filled anyway - inserts skip
             * clips already registered, which is how the stale marks hid.) */
            pru_scan_invalidate(p);
        }
        p->protection_dirty = 0u; /* this walk IS the re-read we owed        */
        p->pin_pend_valid = 0u;   /* a fresh walk owes no checkpoint [R1-F1]  */
        p->pin_walk_restart = 0u; /* nothing is parked to restart from       */
        if (pru_pin_dir_path(p, dir, sizeof(dir)) != 0) {
            return VDOG_ERR_PRUNER_RANGE;
        }
        rc = vdog_sd_dir_open(p->sd, dir, &p->pin_dir);
        if (rc == VDOG_ERR_SD_NOT_FOUND) {
            if (p->sweep_armed != 0u) {
                /* The listing's OWN directory is gone: every claim the old
                 * map carried came from that tree, so with it goes the map.
                 * Keeping it would be the same belief-in-a-dead-authority
                 * error in the other direction.                             */
                pru_protection_reset(p);
            }
            p->sweep_armed = 0u;
            p->sweep_bits = 0u;
            p->protection_walk_complete = 1u; /* no tree: nothing protected  */
            p->protection_stale = 0u; /* the listing answered: empty tree   */
            p->protection_walk_ever = 1u; /* the driver ANSWERED for the tree */
            return VDOG_OK;
        }
        if (rc != VDOG_OK) {
            return VDOG_ERR_PRUNER_CARD;
        }
        p->pin_dir_open = 1u; /* the authority owes the card this close      */
    } else if (p->pin_walk_restart != 0u) {
        /* [R2-F7] A previous attempt could not put the listing down. The
         * handle is open with a cursor no answer of ours stands behind, so
         * this walk DISCARDS it - close (the card may have recovered; until
         * it does, this refusal repeats and nothing is evictable), re-open,
         * and read the tree again from its first name. Fold is idempotent,
         * so the seen-set is rebuilt from the listing itself and never from
         * what this pass remembers.                                          */
        if (pru_pin_dir_close(p) != VDOG_OK) {
            p->pins_refused++;
            return VDOG_ERR_PRUNER_CARD; /* still stuck: refuse and repeat   */
        }
        if (pru_pin_dir_path(p, dir, sizeof(dir)) != 0) {
            return VDOG_ERR_PRUNER_RANGE;
        }
        rc = vdog_sd_dir_open(p->sd, dir, &p->pin_dir);
        if (rc != VDOG_OK) {
            return VDOG_ERR_PRUNER_CARD;
        }
        p->pin_dir_open = 1u; /* reopened after a stuck close                */
        p->pin_walk_restart = 0u;
        p->pin_pend_valid = 0u; /* the restart re-reads every record anyway  */
    }
    /* [R1-F1] The record whose pricing the budget interrupted lives BEHIND
     * the cursor already: settle it before the listing moves on, or the walk
     * would reach EOF with a durable record un-answered and call itself
     * complete. Re-reading the file is deliberate: the card is the authority
     * for its own bytes, and a record that changed since the park is damage
     * the walk must meet, not something a remembered id list hides.         */
    if (p->pin_pend_valid != 0u) {
        uint32_t k;

        if (pru_pin_record_path(p, p->pin_pend_digest, 0u, path,
                                sizeof(path)) != 0) {
            (void)pru_pin_dir_close(p);
            p->pin_pend_valid = 0u;
            p->pins_refused++;
            return VDOG_ERR_PRUNER_RANGE;
        }
        rc = pru_pin_read_at(p, path, p->pin_pend_digest, buf, sizeof(buf),
                             event_id, ids, &n);
        if (rc != VDOG_OK || n != p->pin_pend_n) {
            int why = (rc == VDOG_ERR_PRUNER_NOT_FOUND)
                          ? rc
                          : ((rc == VDOG_ERR_PRUNER_CARD)
                                 ? rc
                                 : VDOG_ERR_PRUNER_RANGE);
            (void)pru_pin_dir_close(p);
            p->pin_pend_valid = 0u;
            p->pins_refused++;
            return why;
        }
        (void)pru_pin_own_ids(ids, n, own_store, owned);
        for (k = p->pin_pend_next; k < n; ++k) {
            p->pin_pend_prices[k] = 0ull;
            if (pru_pclip_find(p, owned[k]) != NULL) {
                continue; /* priced by a record folded earlier: same rule as
                           * the main loop, so the resume spends nothing the
                           * park had already paid for                       */
            }
            rc = pru_prove_clip(p, &b, owned[k], 0u, 0ull, NULL, &facts,
                                &p->pin_pend_prices[k]);
            if (rc == VDOG_ERR_PRUNER_BUDGET) {
                p->pin_pend_next = k; /* still owed: park, handle stays open */
                return VDOG_ERR_PRUNER_BUDGET;
            }
            if (rc == VDOG_ERR_PRUNER_CARD) {
                (void)pru_pin_dir_close(p);
                p->pin_pend_valid = 0u;
                return VDOG_ERR_PRUNER_CARD;
            }
        }
        rc = pru_pin_fold(p, p->pin_pend_digest, owned, p->pin_pend_prices,
                          n);
        p->pin_pend_valid = 0u;
        if (rc != VDOG_OK) {
            (void)pru_pin_dir_close(p);
            p->pins_refused++;
            return rc;
        }
    }
    /* Every CALL gets its own grant; what makes this resumable is the parked
     * handle alone. A remembered remainder would starve the resume that the
     * park exists to allow.
     * [R4-F8] The grant is charged against what the CARD EXAMINED, not against
     * what the walk was told. vdog_sd_dir_read() filters names inside the
     * driver - "." and ".." and an overlong LFN, which is yielded flagged and
     * whose bytes are not a usable name - so one ANSWER can consume several raw
     * directory entries while a grant of one logical reads counts it once. Nine
     * hostile names in front of a record therefore bought nine entries of real
     * driver work out of a grant of one, and the completion claim at the
     * bottom of this loop rested on all of it. So the walk now asks the
     * driver's OWN bounded face and charges itself from vdog_sd_stats()'s
     * dir_entries, the counter that counts EVERY raw entry the card looked at,
     * filtered or not (the same witness [R9-5] put behind salvage's sweep
     * billing). And a call the driver CUT SHORT is a pause, never the end of
     * the listing: the handle stays PARKED, the next call resumes from the same
     * position, and only the card's own found == 0 with nothing capped may
     * finish the tree - a bound is a BILL, not a verdict.                    */
    left = p->cfg.dir_entry_budget;
    for (;;) {
        vdog_sd_stats_t st0, st1;
        uint8_t capped = 0u;

        if (left == 0u) {
            return VDOG_ERR_PRUNER_BUDGET; /* the handle stays PARKED       */
        }
        (void)vdog_sd_stats(p->sd, &st0);
        rc = vdog_sd_dir_read_bounded(p->sd, &p->pin_dir, &ent, &found, left,
                                      &capped);
        (void)vdog_sd_stats(p->sd, &st1);
        if (rc != VDOG_OK) {
            (void)pru_pin_dir_close(p);
            return VDOG_ERR_PRUNER_CARD;
        }
        if (st1.dir_entries > st0.dir_entries) {
            const uint32_t spent = st1.dir_entries - st0.dir_entries;

            left -= (spent <= left) ? spent : left; /* the card's own figure  */
        } else {
            left--; /* an answer that examined nothing still cost an ask     */
        }
        if (capped != 0u) {
            return VDOG_ERR_PRUNER_BUDGET; /* BOUNDED PAUSE, not EOF: the
                                            * handle stays PARKED and the next
                                            * call resumes where this one was
                                            * cut short - never the false EOF
                                            * a truncated listing would hand
                                            * the sweep below                */
        }
        if (found == 0u) {
            /* [R2-F7] "I read the whole tree" is a claim the
             * card has to have agreed to RELEASE as well as
             * to enumerate: a listing it would not close
             * leaves this instance holding an answer nobody
             * verified, and every remove under the events
             * directory is then the driver's to refuse. No
             * completion, no eviction: the next call asks
             * again [M3].                                  */
            const uint8_t swept = p->sweep_armed;
            const uint32_t seen = p->sweep_bits;

            if (pru_pin_dir_close(p) != VDOG_OK) {
                p->pins_refused++;
                return VDOG_ERR_PRUNER_CARD;
            }
            if (swept != 0u) {
                /* [R2-F1] Now - and only now - does a record the card no
                 * longer holds leave the books. Every claim that survived
                 * the listing keeps its exact figure; each that did not
                 * gives back precisely what its own fold brought, by the
                 * slots it marked in clip_bits [T-6].                       */
                pru_pin_sweep_drop(p, seen);
            }
            p->sweep_armed = 0u;
            p->sweep_bits = 0u;
            p->protection_walk_complete = 1u;
            p->protection_stale = 0u; /* [R3-F2] the card answered for it   */
            p->protection_walk_ever = 1u; /* the tree HAS been read, once    */
            return VDOG_OK;
        }
        if (ent.is_dir != 0u || strcmp(ent.name, ".") == 0 ||
            strcmp(ent.name, "..") == 0) {
            continue;
        }
        {
            size_t nl = strlen(ent.name);
            size_t dl = VDOG_PRUNER_DIGEST_CHARS;

            if (nl == dl + (sizeof(PRU_PIN_TMP_SUFFIX) - 1u) &&
                memcmp(ent.name + dl, PRU_PIN_TMP_SUFFIX,
                       sizeof(PRU_PIN_TMP_SUFFIX) - 1u) == 0 &&
                pru_hex_digest_name(ent.name, dl) != 0) {
                /* Our own .tmp from an interrupted write: this module owns
                 * that name and removes it, so an interrupted pin can never
                 * half-exist. Nothing else on this card is ours to delete. */
                memcpy(digest, ent.name, dl);
                digest[dl] = '\0';
                if (pru_pin_record_path(p, digest, 1u, path,
                                        sizeof(path)) != 0) {
                    (void)pru_pin_dir_close(p);
                    p->pins_refused++;
                    return VDOG_ERR_PRUNER_RANGE;
                }
                /* [R1-F7] The driver REFUSES to remove a file under a
                 * directory this handle has open for enumeration (the 1.7
                 * live-ancestor rule) - so the sweep goes with the handle
                 * CLOSED, and a refusal is a verdict, not something to
                 * (void). After the remove the listing is re-opened: this
                 * module owns the name, and a leftover .tmp would hold the
                 * exclusive-create of the next pin shut forever.            */
                /* [R2-F7] The close's verdict is part of
                 * the sweep: a listing the card would not
                 * release is exactly the ancestor the
                 * driver then refuses to remove under, so
                 * continuing would report residue this
                 * pass never took. Refuse, and let the
                 * next call ask the card again.          */
                if (pru_pin_dir_close(p) != VDOG_OK) {
                    p->pins_refused++;
                    return VDOG_ERR_PRUNER_CARD;
                }
                rc = vdog_sd_remove(p->sd, path);
                if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
                    p->pins_refused++;
                    return VDOG_ERR_PRUNER_CARD; /* sweep not proven         */
                }
                if (pru_pin_dir_path(p, dir, sizeof(dir)) != 0) {
                    return VDOG_ERR_PRUNER_RANGE;
                }
                rc = vdog_sd_dir_open(p->sd, dir, &p->pin_dir);
                if (rc != VDOG_OK) {
                    return VDOG_ERR_PRUNER_CARD; /* cannot keep seeing [M3]  */
                }
                p->pin_dir_open = 1u;
                /* [R7-#1] re-enumeration: every name the
                 * listing reports is read again, and
                 * fold() is idempotent on a cached one */
                continue;
            }
        }
        if (pru_hex_name_ok(ent.name) == 0) {
            (void)pru_pin_dir_close(p);
            p->pins_refused++;
            return VDOG_ERR_PRUNER_RANGE; /* a foreign name: refuse to judge */
        }
        memcpy(digest, ent.name, VDOG_PRUNER_DIGEST_CHARS);
        digest[VDOG_PRUNER_DIGEST_CHARS] = '\0';
        if (pru_pin_record_path(p, digest, 0u, path, sizeof(path)) != 0) {
            (void)pru_pin_dir_close(p);
            return VDOG_ERR_PRUNER_RANGE;
        }
        /* [R2-F1] No digest fast path: a REFRESH asks the card about EVERY
         * name the listing reports, even one this instance already carries.
         * Skipping a cached digest would (a) leave its slot unmarked, so the
         * EOF sweep below dropped a claim the listing had just PROVED, and
         * (b) let tampered or vanished bytes under a known name keep buying
         * protection on the cache's own word. Re-reading is what makes the
         * seen-set the listing's answer and not a memory; fold() then keeps
         * the bytes idempotent - a record it already holds is marked and
         * returns without spending a single byte [T-6].                     */
        rc = pru_pin_read_at(p, path, digest, buf, sizeof(buf), event_id, ids,
                             &n);
        if (rc != VDOG_OK) {
            (void)pru_pin_dir_close(p);
            p->pins_refused++;
            return rc; /* NOT_FOUND / CARD: the view is incomplete   */
        }
        (void)pru_pin_own_ids(ids, n, own_store, owned);
        for (i = 0u; i < n; ++i) {
            prices[i] = 0ull;
            if (pru_pclip_find(p, owned[i]) != NULL) {
                continue; /* priced by a record folded earlier               */
            }
            rc = pru_prove_clip(p, &b, owned[i], 0u, 0ull, NULL, &facts,
                                &prices[i]);
            if (rc == VDOG_ERR_PRUNER_BUDGET) {
                /* [R1-F1] Park WITH the record: the cursor already passed
                 * this entry, so the digest, the id count, the prices paid
                 * so far and the first unpriced index all survive; the next
                 * call settles this record before reading another entry.   */
                uint32_t k;

                p->pin_pend_valid = 1u;
                p->pin_pend_n = n;
                p->pin_pend_next = i;
                memcpy(p->pin_pend_digest, digest,
                       VDOG_PRUNER_DIGEST_CHARS + 1u);
                for (k = 0u; k < i; ++k) {
                    p->pin_pend_prices[k] = prices[k];
                }
                return VDOG_ERR_PRUNER_BUDGET; /* PARK with the handle OPEN  */
            }
            if (rc == VDOG_ERR_PRUNER_CARD) {
                (void)pru_pin_dir_close(p);
                return VDOG_ERR_PRUNER_CARD;
            }
        }
        rc = pru_pin_fold(p, digest, owned, prices, n);
        if (rc != VDOG_OK) {
            (void)pru_pin_dir_close(p);
            p->pins_refused++;
            return rc; /* a full cache: the view is incomplete, so refuse    */
        }
    }
}

/* ---- the two public doors that ask for protection ---------------------- */

int vdog_pruner_pin(vdog_pruner_t *p, const char *event_id,
                    const char *const *clip_ids, uint32_t n,
                    uint64_t *out_protected_bytes)
{
    const char *ids[VDOG_PRUNER_MAX_CLIPS_PER_EVENT];
    uint64_t prices[VDOG_PRUNER_MAX_CLIPS_PER_EVENT];
    char idstore[VDOG_PRUNER_MAX_CLIPS_PER_EVENT * (VDOG_SEG_ID_CHARS + 1u)];
    char digest[VDOG_PRUNER_DIGEST_CHARS + 1u];
    char record[PRU_PIN_MAX_RECORD];
    char existing[PRU_PIN_MAX_RECORD];
    char old_id[VDOG_PRUNER_EVENT_ID_CHARS + 1u];
    const char *old_ids[VDOG_PRUNER_MAX_CLIPS_PER_EVENT];
    uint64_t add = 0ull;
    uint64_t want = 0ull;
    uint32_t slots = 0u;
    uint32_t old_n = 0u;
    uint8_t replace = 0u;
    size_t len = 0u;
    int rc;

    if (p == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
    }
    {
        /* [R6-#3] The verdict travels: "not a pruner at all" is
         * INVALID_ARG; "not one I published" (given back, or a pass
         * already inside) is STATE. One observation, with the latch
         * ours - see pru_enter()'s own comment.                           */
        const int e_ = pru_enter(p);
        if (e_ != 0) {
            return pru_refusal(e_);
        }
    }
    rc = pru_pin_request_ok(event_id, clip_ids, n, ids,
                            VDOG_PRUNER_MAX_CLIPS_PER_EVENT, idstore);
    if (rc != VDOG_OK) {
        pru_leave(p);
        return rc;
    }
    if (p->mounted == 0u || p->figures_derived == 0u) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_STATE; /* a pin is a claim ON the card, judged
                                       * against a ceiling, and a ceiling
                                       * nobody has measured is not a ceiling
                                       * [M2]. The walk being owed does NOT
                                       * refuse the door: the pin's own record
                                       * is often the thing the last walk
                                       * could not read, and a claim that
                                       * could not be re-filed after one bad
                                       * line is a claim that can never be
                                       * repaired. What an incomplete walk
                                       * costs is EVICTION, which is refused
                                       * elsewhere [M3].                    */
    }
    if (pru_pin_digest_of(event_id, digest) != 0) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (pru_pin_render(event_id, ids, n, record, sizeof(record), &len) != 0) {
        pru_leave(p);
        return VDOG_ERR_INVALID_ARG;
    }

    /* Same id + the same set is an idempotent no-op; the same id naming a
     * DIFFERENT set is a conflict (the contract's 409). The comparison is
     * byte-for-byte on the canonical rendering, so "the same set" cannot
     * depend on the order the caller happened to pass. */
    rc = pru_pin_read(p, event_id, existing, sizeof(existing), old_id, old_ids,
                      &old_n);
    if (rc == VDOG_ERR_PRUNER_CARD) {
        pru_leave(p);
        return rc;
    }
    if (rc == VDOG_ERR_PRUNER_RANGE) {
        /* Bytes that are not a record where THIS event's record belongs. The
         * name is derived from the id the caller just handed us, so the file
         * is one this module wrote and owns: bytes that fail the grammar
         * certify nothing and therefore cannot conflict either, and the
         * owner of the name is the only party that can put it right. The
         * claim is re-filed from scratch below; a foreign name anywhere else
         * in the tree is still refused by the walk, which deletes nothing it
         * did not write [M3]. */
        replace = 1u;
    }
    if (rc == VDOG_OK) {
        const char *cmp_ids[VDOG_PRUNER_MAX_CLIPS_PER_EVENT];
        char cmp_store[VDOG_PRUNER_MAX_CLIPS_PER_EVENT *
                       (VDOG_SEG_ID_CHARS + 1u)];
        char cmp_record[PRU_PIN_MAX_RECORD];
        size_t cmp_len = 0u;
        uint32_t i;

        for (i = 0u; i < old_n; ++i) {
            memcpy(cmp_store + (i * (VDOG_SEG_ID_CHARS + 1u)), old_ids[i],
                   VDOG_SEG_ID_CHARS + 1u);
            cmp_store[(i * (VDOG_SEG_ID_CHARS + 1u)) +
                      VDOG_SEG_ID_CHARS] = '\0';
            cmp_ids[i] = cmp_store + (i * (VDOG_SEG_ID_CHARS + 1u));
        }
        qsort((void *)cmp_ids, (size_t)old_n, sizeof(cmp_ids[0]), pru_cmp_ids);
        if (pru_pin_render(old_id, cmp_ids, old_n, cmp_record,
                           sizeof(cmp_record), &cmp_len) != 0) {
            pru_protection_reset(p);
            pru_leave(p);
            return VDOG_ERR_PRUNER_RANGE;
        }
        if (cmp_len != len || memcmp(cmp_record, record, len) != 0) {
            pru_leave(p);
            return VDOG_ERR_PRUNER_CONFLICT;
        }
        if (out_protected_bytes != NULL) {
            *out_protected_bytes = p->protected_bytes;
        }
        pru_leave(p);
        return VDOG_OK; /* the record is already there: a no-op              */
    }

    /* [R1-F2] A NEW claim moves the protected total, and the total this door
     * checks against is the pin CACHE's figure - which is only the card's
     * truth once the §5.4 walk has folded the durable records. A fresh
     * instance whose walk has NEVER COMPLETED holds an empty cache, not an
     * empty tree: admitting a claim against the empty figure would let one
     * restart re-fill the quota the card already holds. The fact that a walk
     * completed ONCE for this mounted card is the precondition - a view
     * later invalidated keeps EVICTION shut (the walk is owed) but must not
     * shut this door, because re-filing a claim whose own record the walk
     * could not read is exactly how a damaged tree gets repaired [M3]. An
     * idempotent no-op above never reaches here because it moves nothing;
     * release (unpin) stays open regardless: giving protection back is
     * always allowed.                                                        */
    if (p->protection_walk_ever == 0u) {
        if (out_protected_bytes != NULL) {
            *out_protected_bytes = p->protected_bytes; /* unmoved            */
        }
        pru_leave(p);
        return VDOG_ERR_PRUNER_STATE;
    }
    /* §5.7: a FULL pruner takes on no new protection. That is the whole
     * meaning of the verdict - "pruning cannot help here" - and accepting a
     * fresh claim while it stands is how a card gets pinned at the bar with
     * the one remedy (letting bytes go) refused. Release stays open: giving
     * protection back is always allowed, and it is how the card recovers.  */
    if (p->state == VDOG_PRUNER_FULL) {
        if (out_protected_bytes != NULL) {
            *out_protected_bytes = p->protected_bytes; /* unmoved            */
        }
        pru_leave(p);
        return VDOG_ERR_PRUNER_QUOTA;
    }
    /* [R3-F2] A protection cache an ERROR discarded is not the card's answer
     * of "nothing is protected": it is nobody's answer, and the zero it left
     * in protected_bytes has never been reloaded. Accepting a claim now would
     * charge it against a ceiling measured from an empty book - the claim
     * would land on the card, the walk that replaces the cache would re-price
     * it, and in between the eviction pass could take a clip the card still
     * protects. Refused, like FULL, with the figure unmoved; unpin stays open
     * regardless, so a card can always be given relief. A refresh that merely
     * STARTED does not set this: re-filing a claim is how a damaged tree gets
     * repaired [R2-F1].                                                      */
    if (p->protection_stale != 0u) {
        if (out_protected_bytes != NULL) {
            *out_protected_bytes = p->protected_bytes; /* unmoved            */
        }
        pru_leave(p);
        return VDOG_ERR_PRUNER_QUOTA;
    }
    rc = pru_price_new(p, ids, n, prices, &slots, &add);
    if (rc != VDOG_OK) {
        if (out_protected_bytes != NULL) {
            *out_protected_bytes = p->protected_bytes; /* moved by zero      */
        }
        pru_leave(p);
        return (rc == VDOG_ERR_PRUNER_CARD) ? rc
              : ((rc == VDOG_ERR_PRUNER_BUDGET) ? rc
              : ((rc == VDOG_ERR_PRUNER_GONE) ? rc : VDOG_ERR_PRUNER_RANGE));
    }
    /* From here on every way out - ceiling, cache, card, fold - answers the
     * figure the caller is tracking, because every one of them leaves the
     * protected total EXACTLY where it was. A caller that asked for the
     * figure deserves the current one on a refusal, not a stale sentinel. */
    if (out_protected_bytes != NULL) {
        *out_protected_bytes = p->protected_bytes;
    }
    /* The ceiling IS the pressure response for a pin: a claim that would take
     * the room recording needs to meet its bar is refused, and refused BEFORE
     * the card is touched, so a refusal leaves zero files and moves
     * protected_bytes by zero [M3]. */
    if (pru_add_u64(p->protected_bytes, add, &want) != 0) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_RANGE;
    }
    if (want > p->applied_protected_limit_bytes) {
        if (out_protected_bytes != NULL) {
            *out_protected_bytes = p->protected_bytes; /* moved by zero      */
        }
        pru_leave(p);
        return VDOG_ERR_PRUNER_QUOTA;
    }
    if (slots > ((uint32_t)VDOG_PRUNER_PIN_CLIPS - pru_pclip_used(p))) {
        if (out_protected_bytes != NULL) {
            *out_protected_bytes = p->protected_bytes;
        }
        pru_leave(p);
        return VDOG_ERR_PRUNER_QUOTA; /* the bounded cache is full [H1]      */
    }
    if (pru_pin_used(p) >= (uint32_t)VDOG_PRUNER_PIN_SLOTS) {
        if (out_protected_bytes != NULL) {
            *out_protected_bytes = p->protected_bytes;
        }
        pru_leave(p);
        return VDOG_ERR_PRUNER_QUOTA;
    }
    /* [R1-F7] From here the door WRITES the tree (remove, tmp-create,
     * rename) - and a walk parked mid-listing holds that very directory
     * open, which the driver's live-ancestor rule would make every one of
     * those ops refuse, leaking the .tmp and reporting the card as broken.
     * Close the parked listing: the walk restarts from its beginning on the
     * next call (protection_dirty below says so anyway).                    */
    if (p->pin_dir_open != 0u) {
        /* [R2-F7][R3-F7] The verdict is ANSWERED, not recorded and ignored.
         * Now that a refused close keeps the driver's handle alive (the core
         * no longer frees its slot behind the driver's back [R3-F4]), a
         * listing the card would not put down is a listing that STILL holds
         * the events directory open - and the live-ancestor rule then refuses
         * every remove and every create under it. Going on to ask anyway
         * spends the caller's grant, leaves a .tmp behind, and reports the
         * card as broken for a reason this door already knows. So the door
         * says the card's own answer here and touches nothing: the map keeps
         * its claims (over-protecting is the safe direction), the published
         * figures go stale with the walk, and the handle stays the instance's
         * to retry - vdog_pruner_deinit() and the next call both can.      */
        rc = pru_pin_dir_close(p);
        if (rc != VDOG_OK) {
            p->pins_refused++;
            p->accounting_valid = 0u;
            p->state = (pru_error_is_card_fact(rc) != 0)
                           ? VDOG_PRUNER_FAULT
                           : VDOG_PRUNER_PRUNING;
            pru_leave(p);
            return rc;
        }
        p->pin_pend_valid = 0u;
    }
    rc = pru_ensure_pin_dir(p);
    if (rc != VDOG_OK) {
        pru_protection_reset(p);
        pru_leave(p);
        return rc;
    }
    if (replace != 0u) {
        char stale[VDOG_SD_PATH_MAX + 1u];

        if (pru_pin_record_path(p, digest, 0u, stale, sizeof(stale)) != 0) {
            pru_leave(p);
            return VDOG_ERR_PRUNER_RANGE;
        }
        if (vdog_sd_remove(p->sd, stale) != VDOG_OK) {
            /* The card will not give the name back: the bad bytes stay, the
             * claim is NOT taken, and the walk is owed. A protection claim is
             * never granted over bytes nobody can read. */
            pru_protection_reset(p);
            pru_leave(p);
            return VDOG_ERR_PRUNER_DELETE;
        }
    }
    rc = pru_pin_write(p, event_id, ids, n);
    if (rc != VDOG_OK) {
        pru_protection_reset(p); /* the tree may not be what we believed     */
        pru_leave(p);
        return rc;
    }
    rc = pru_pin_fold(p, digest, ids, prices, n);
    if (rc != VDOG_OK) {
        pru_protection_reset(p);
        pru_leave(p);
        return rc;
    }
    p->protection_dirty = 1u; /* the tree moved: a walk is owed      */
    p->accounting_valid = 0u; /* protected_bytes moved: the published status
                               * is stale until the next eval re-derives it
                               * from these books, never a remembered zero   */
    if (out_protected_bytes != NULL) {
        *out_protected_bytes = p->protected_bytes;
    }
    pru_leave(p);
    return VDOG_OK;
}

int vdog_pruner_unpin(vdog_pruner_t *p, const char *event_id,
                      uint64_t *out_protected_bytes)
{
    const char *ids[VDOG_PRUNER_MAX_CLIPS_PER_EVENT];
    char digest[VDOG_PRUNER_DIGEST_CHARS + 1u];
    char path[VDOG_SD_PATH_MAX + 1u];
    char buf[PRU_PIN_MAX_RECORD];
    char id_out[VDOG_PRUNER_EVENT_ID_CHARS + 1u];
    uint32_t n = 0u;
    int rc;

    if (p == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
    }
    {
        /* [R6-#3] The verdict travels: "not a pruner at all" is
         * INVALID_ARG; "not one I published" (given back, or a pass
         * already inside) is STATE. One observation, with the latch
         * ours - see pru_enter()'s own comment.                           */
        const int e_ = pru_enter(p);
        if (e_ != 0) {
            return pru_refusal(e_);
        }
    }
    if (pru_event_id_ok(event_id) == 0) {
        pru_leave(p);
        return VDOG_ERR_INVALID_ARG;
    }
    if (pru_pin_digest_of(event_id, digest) != 0 ||
        pru_pin_record_path(p, digest, 0u, path, sizeof(path)) != 0) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_RANGE;
    }
    /* The record is the AUTHORITY, so unpin reads it to learn which clips this
     * event named: the RAM cache deliberately holds no id list (that is what
     * keeps the instance bounded [H1]). */
    rc = pru_pin_read_at(p, path, digest, buf, sizeof(buf), id_out, ids, &n);
    if (rc == VDOG_ERR_PRUNER_NOT_FOUND) {
        if (pru_pin_find(p, digest) != NULL) {
            /* The cache claims a record the card does not have: the whole
             * cached view is now suspect, so it is dropped and the walk owes
             * a rebuild. Under-protection cannot follow, because nothing is
             * evictable until that rebuild completes. */
            pru_protection_reset(p);
        }
        p->accounting_valid = 0u;
        pru_leave(p);
        return VDOG_ERR_PRUNER_NOT_FOUND;
    }
    if (rc == VDOG_ERR_PRUNER_RANGE) {
        /* [R4-F6] Bytes under OUR OWN name that certify nothing. This door is
         * the one way the name comes back without a re-file, and it stays
         * OPEN: release is always allowed, because giving protection back
         * cannot over-admit quota. Ownership is the caller's own - the path is
         * the digest of the very event id it just presented, so the remove
         * below takes down the record this party wrote - and the charge goes
         * back from the CACHED RECEIPT ([R4-F5]: exactly what the fold
         * brought), which is why the damaged bytes are not needed to settle
         * the books. Round 3 reset the whole map and refused here: the owner
         * could not remove what it owned, its next pin() met the stale mark
         * that refusal had just set, and the walk stopped at the same damaged
         * record forever. A CARD error is still a different matter: the map is
         * dropped and the card's own verdict travels back.                  */
        ; /* fall through to the remove; the ids/n read answered nothing    */
    } else if (rc != VDOG_OK) {
        pru_protection_reset(p);
        pru_leave(p);
        return rc;
    }
    /* [R1-F7] Same rule as the pin door: the remove below is refused while
     * the walk's listing holds the events directory open. Release is always
     * allowed, so what it costs is a re-walk, never a refusal.              */
    if (p->pin_dir_open != 0u) {
        /* [R2-F7][R3-F7] The verdict is ANSWERED, not recorded and ignored.
         * Now that a refused close keeps the driver's handle alive (the core
         * no longer frees its slot behind the driver's back [R3-F4]), a
         * listing the card would not put down is a listing that STILL holds
         * the events directory open - and the live-ancestor rule then refuses
         * every remove and every create under it. Going on to ask anyway
         * spends the caller's grant, leaves a .tmp behind, and reports the
         * card as broken for a reason this door already knows. So the door
         * says the card's own answer here and touches nothing: the map keeps
         * its claims (over-protecting is the safe direction), the published
         * figures go stale with the walk, and the handle stays the instance's
         * to retry - vdog_pruner_deinit() and the next call both can.      */
        rc = pru_pin_dir_close(p);
        if (rc != VDOG_OK) {
            p->pins_refused++;
            p->accounting_valid = 0u;
            p->state = (pru_error_is_card_fact(rc) != 0)
                           ? VDOG_PRUNER_FAULT
                           : VDOG_PRUNER_PRUNING;
            pru_leave(p);
            return rc;
        }
        p->pin_pend_valid = 0u;
    }
    rc = vdog_sd_remove(p->sd, path);
    if (rc != VDOG_OK) {
        /* The card refused the delete. The intent stays, the books keep the
         * claim (over-protecting is the safe direction), and the published
         * status is stale until the next walk re-reads the truth. */
        p->accounting_valid = 0u;
        pru_leave(p);
        return VDOG_ERR_PRUNER_DELETE;
    }
    pru_pin_unfold(p, digest); /* [R4-F5] the cached receipt, not this read   */
    p->protection_dirty = 1u; /* the tree moved: a walk is owed      */
    p->accounting_valid = 0u;
    if (out_protected_bytes != NULL) {
        *out_protected_bytes = p->protected_bytes;
    }
    pru_leave(p);
    return VDOG_OK;
}

/* ---- the three-source protection answer -------------------------------- */

/* Pure RAM: zero card ops, so the page emitter and (Stage 2.6) the route can
 * ask per row without paying the card. A lease counts while its slot is live;
 * whether its ttl has ELAPSED is answered by lease_check with the caller's
 * clock, because this face has no clock argument by design (section 5.1). */
int pru_protected_answer(const vdog_pruner_t *p, const char *clip_id)
{
    if (clip_id == NULL || vdog_catalog_id_ok(clip_id) != 1) {
        return 0;
    }
    /* The SAME three predicates the classification pass uses, so "is this
     * protected" has ONE answer in this module and the buckets can never
     * disagree with the door a caller asks (one fact, one witness).          */
    return (pru_is_active(p, clip_id) != 0u ||
            pru_is_pinned(p, clip_id) != 0u ||
            pru_is_leased(p, clip_id) != 0u) ? 1 : 0;
}

int vdog_pruner_protected(const vdog_pruner_t *p, const char *clip_id,
                          uint8_t *out)
{
    if (p == NULL || out == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
    }
    /* [R7-#2] The answer is a protection VERDICT, and a verdict assembled
     * from a pin map another thread is mid-way through rewriting is worse
     * than no verdict: it decides what may be DELETED. So this door takes the
     * SAME latch a pass takes and answers VDOG_ERR_PRUNER_BUSY while one is
     * inside (the Lead's ruling, and the honest reading of firmware.md §5's
     * "pruning and grants are serialized"), and it forms that answer from
     * this module's authority pointer before it reads a byte of the caller's
     * object [R7-#3]. [R2-F3]'s shipped case is re-pinned to expect BUSY
     * there and VDOG_OK once the pass is out.                               */
    {
        const int e_ = pru_read_enter(p);

        if (e_ != 0) {
            return pru_read_refusal(e_);
        }
    }
    *out = (uint8_t)pru_protected_answer(p, clip_id);
    pru_read_leave();
    return VDOG_OK;
}

int vdog_pruner_mark_page(vdog_pruner_t *p, vdog_catalog_entry_t *entries,
                          uint32_t n)
{
    uint32_t i;

    if (p == NULL || (entries == NULL && n != 0u)) {
        /* [R6-#3] the ONLY pre-latch test                                  */
        return VDOG_ERR_INVALID_ARG;
    }
    /* [R7-#2] The same section and the same trust as vdog_pruner_protected():
     * the marks this fills ARE protection verdicts, so they are written under
     * the latch, from a pin map that cannot be moving underneath, and never
     * from a caller's bytes this module has not proved its own [R7-#3].     */
    {
        const int e_ = pru_read_enter(p);

        if (e_ != 0) {
            return pru_read_refusal(e_);
        }
    }
    for (i = 0u; i < n; ++i) {
        entries[i].protected_ = (uint8_t)pru_protected_answer(p,
                                       entries[i].clip_id);
    }
    pru_read_leave();
    return VDOG_OK;
}

/* ---- leases (section 5.5) -----------------------------------------------
 * RAM-only, one latch with the pass, the clock always a CALLER argument.
 * "Under pressure" is the arithmetic predicate the plan freezes, not a mood:
 * a card that is not IDLE, or whose headroom is below the bar. */
static int pru_pressure(const vdog_pruner_t *p)
{
    if (p->state != VDOG_PRUNER_IDLE) {
        return 1;
    }
    return (p->headroom_bytes < p->need_bytes) ? 1 : 0;
}

/* What the pruner could honestly free INSTEAD of this clip: the Phase-A
 * register's proven candidates, other than this one. 0 when the register is
 * not live, so a grant on a card with nothing proven evictable and thin
 * headroom is refused - the spec's intent, and T-12 pins it. */
static uint64_t pru_evictable_excluding(const vdog_pruner_t *p,
                                        const char *clip_id)
{
    uint64_t sum = 0ull;
    uint32_t i;

    if (p->register_live == 0u) {
        return 0ull;
    }
    for (i = 0u; i < VDOG_PRUNER_REGISTER_K; ++i) {
        if (p->candidates[i].used == 0u || p->candidates[i].evicted != 0u) {
            continue;
        }
        if (clip_id != NULL &&
            strcmp(p->candidates[i].clip_id, clip_id) == 0) {
            continue;
        }
        /* A candidate that has become protected since the pass is NOT
         * something Phase A could free: T1 refuses it, so counting it here
         * would let a lease be granted against room that does not exist. */
        if (pru_protected_answer(p, p->candidates[i].clip_id) != 0) {
            continue;
        }
        if (pru_add_u64(sum, p->candidates[i].alloc_bytes, &sum) != 0) {
            return 0ull; /* nonsense sum: answer "nothing", never a lie     */
        }
    }
    return sum;
}

static int pru_lease_slot(const vdog_pruner_t *p, vdog_pruner_lease_t h)
{
    if (h.magic != VDOG_PRUNER_LEASE_MAGIC) {
        return -1;
    }
    if (h.owner == 0u || h.owner != p->stamp) {
        return -1; /* [R1-F8] issued by a different (or never-issued) instance:
                    * a re-initialised pruner restarts generations at 1, so
                    * slot + generation alone would let yesterday's handle
                    * free today's grant in the same slot.                    */
    }
    if (h.slot >= (uint16_t)VDOG_PRUNER_LEASE_SLOTS) {
        return -1;
    }
    if (p->lease[h.slot].used == 0u || p->lease[h.slot].gen != h.generation) {
        return -1; /* released, or a later grant occupies the slot: NEVER
                    * alias a grant you were not given [H2]                   */
    }
    return (int)h.slot;
}

static uint32_t pru_max_leases(const vdog_pruner_t *p)
{
    return (p->cfg.max_clip_leases != 0u &&
            p->cfg.max_clip_leases < (uint32_t)VDOG_PRUNER_LEASE_SLOTS)
               ? p->cfg.max_clip_leases
               : (uint32_t)VDOG_PRUNER_LEASE_SLOTS;
}

static uint32_t pru_lease_count(const vdog_pruner_t *p)
{
    uint32_t i;
    uint32_t n = 0u;

    for (i = 0u; i < VDOG_PRUNER_LEASE_SLOTS; ++i) {
        if (p->lease[i].used != 0u) {
            n++;
        }
    }
    return n;
}

static void pru_lease_free(vdog_pruner_t *p, uint32_t slot)
{
    if (p->lease[slot].downloading != 0u && p->downloaders > 0u) {
        p->downloaders--;
    }
    p->lease[slot].downloading = 0u;
    p->lease[slot].used = 0u;
    p->lease[slot].clip_id[0] = '\0';
    p->lease[slot].expires_us = 0ull;
    p->lease[slot].ttl_s = 0u;
    p->lease[slot].gen++; /* a handle to this slot can never come back alive */
}

int vdog_pruner_lease_grant(vdog_pruner_t *p, const char *clip_id,
                            uint32_t ttl_s, uint64_t now_us,
                            vdog_pruner_lease_t *out)
{
    pru_budget_t b;
    vdog_manifest_facts_t facts;
    uint64_t alloc = 0ull;
    uint64_t freeable;
    uint32_t max;
    uint32_t slot = VDOG_PRUNER_LEASE_SLOTS;
    uint32_t i;
    int rc;

    if (p == NULL || out == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
    }
    *out = (vdog_pruner_lease_t){0u, 0u, 0u, 0u};
    {
        /* [R6-#3] The verdict travels: "not a pruner at all" is
         * INVALID_ARG; "not one I published" (given back, or a pass
         * already inside) is STATE. One observation, with the latch
         * ours - see pru_enter()'s own comment.                           */
        const int e_ = pru_enter(p);
        if (e_ != 0) {
            return pru_refusal(e_);
        }
    }
    if (ttl_s == 0u) {
        ttl_s = p->cfg.default_lease_s;
    }
    if (ttl_s > VDOG_PRUNER_LEASE_MAX_S) {
        pru_leave(p);
        return VDOG_ERR_INVALID_ARG; /* the frozen ceiling is not negotiable */
    }
    if (p->mounted == 0u) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_STATE;
    }
    if (vdog_catalog_id_ok(clip_id) != 1) {
        pru_leave(p);
        return VDOG_ERR_INVALID_ARG;
    }
    if (p->figures_derived == 0u) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_STATE; /* A lease is a refusal to EVICT, judged
                                       * against how much is freeable without
                                       * it. Before the card has been read
                                       * there is no freeable figure at all -
                                       * not zero, which is an answer, but no
                                       * answer - so the door says it has not
                                       * looked rather than ruling on a figure
                                       * nobody measured [M2]. It also asks
                                       * the card nothing on the way out.     */
    }
    /* §5.7: while the card is FULL this door is shut. A lease is a refusal to
     * evict, and the whole meaning of FULL is "pruning cannot help here" -
     * taking on new protection while it stands is how a card stays at the bar
     * with its only remedy (letting bytes go) refused. It is refused BEFORE
     * the card is asked, so a refusal under FULL costs the driver nothing;
     * release stays open, which is how the card gets out.                  */
    if (p->state == VDOG_PRUNER_FULL) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_PRESSURE;
    }
    /* Never protect what the card does not agree to: absent, tombstone-owned
     * or media not at the declared sizes all answer GONE, and a lease on such
     * a clip would keep a half-clip alive. */
    pru_budget_start(p, &b);
    rc = pru_prove_clip(p, &b, clip_id, 0u, 0ull, NULL, &facts, &alloc);
    if (rc == VDOG_ERR_PRUNER_CARD) {
        pru_leave(p);
        return rc;
    }
    if (rc != VDOG_OK || alloc == 0ull) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_GONE;
    }
    max = pru_max_leases(p);
    for (i = 0u; i < (uint32_t)VDOG_PRUNER_LEASE_SLOTS; ++i) {
        if (p->lease[i].used != 0u && strcmp(p->lease[i].clip_id,
                                            clip_id) == 0) {
            pru_leave(p);
            return VDOG_ERR_PRUNER_CONFLICT; /* one handle per clip          */
        }
    }
    if (pru_lease_count(p) >= max) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_LEASE_LIMIT;
    }
    for (i = 0u; i < (uint32_t)VDOG_PRUNER_LEASE_SLOTS; ++i) {
        if (p->lease[i].used == 0u) {
            slot = i;
            break;
        }
    }
    if (slot >= (uint32_t)VDOG_PRUNER_LEASE_SLOTS) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_LEASE_LIMIT;
    }
    /* A grant is refusible when it would strand the bar: with this clip held
     * out of reach, what is left to free cannot meet the two-bundle
     * requirement. An accounting that has never been measured cannot justify
     * a grant either - a threshold nobody measured is not a threshold. */
    if (p->figures_derived == 0u) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_PRESSURE; /* a threshold nobody measured is
                                          * not a threshold [M2]             */
    }
    freeable = pru_evictable_excluding(p, clip_id);
    if (pru_add_u64(p->headroom_bytes, freeable, &freeable) != 0 ||
        freeable < p->need_bytes) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_PRESSURE;
    }
    p->lease[slot].used = 1u;
    memcpy(p->lease[slot].clip_id, clip_id, strlen(clip_id) + 1u);
    p->lease[slot].ttl_s = ttl_s;
    p->lease[slot].downloading = 0u;
    {
        uint64_t span = (uint64_t)ttl_s * 1000000ull;

        p->lease[slot].expires_us = now_us + span; /* saturating below       */
    }
    if (p->lease[slot].expires_us < now_us) {
        p->lease[slot].expires_us = 0xFFFFFFFFFFFFFFFFull; /* wrap: never     */
    }
    p->lease[slot].gen++;
    if (p->lease[slot].gen == 0u) {
        p->lease[slot].gen = 1u;
    }
    out->magic = VDOG_PRUNER_LEASE_MAGIC;
    out->slot = (uint16_t)slot;
    out->generation = p->lease[slot].gen;
    out->owner = p->stamp; /* [R1-F8] this instance, not the next one        */
    pru_leave(p);
    return VDOG_OK;
}

int vdog_pruner_lease_renew(vdog_pruner_t *p, vdog_pruner_lease_t lease,
                            uint64_t now_us)
{
    int slot;

    if (p == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
    }
    {
        /* [R6-#3] The verdict travels: "not a pruner at all" is
         * INVALID_ARG; "not one I published" (given back, or a pass
         * already inside) is STATE. One observation, with the latch
         * ours - see pru_enter()'s own comment.                           */
        const int e_ = pru_enter(p);
        if (e_ != 0) {
            return pru_refusal(e_);
        }
    }
    slot = pru_lease_slot(p, lease);
    if (slot < 0) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_NOT_FOUND;
    }
    if (now_us >= p->lease[(uint32_t)slot].expires_us) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_LEASE_EXPIRED;
    }
    if (pru_pressure(p)) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_PRESSURE; /* renewal is refusible [H2]        */
    }
    {
        uint64_t span = (uint64_t)p->lease[(uint32_t)slot].ttl_s * 1000000ull;

        p->lease[(uint32_t)slot].expires_us = now_us + span;
        if (p->lease[(uint32_t)slot].expires_us < now_us) {
            p->lease[(uint32_t)slot].expires_us = 0xFFFFFFFFFFFFFFFFull;
        }
    }
    pru_leave(p);
    return VDOG_OK;
}

int vdog_pruner_lease_check(vdog_pruner_t *p, vdog_pruner_lease_t lease,
                            uint64_t now_us)
{
    int slot;
    int rc;

    if (p == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
    }
    /* [R2-F4] "Pure RAM, so it is safe under a pass" was the same mistake the
     * lease map made everywhere else: the pass is the authority on what may
     * be deleted, and it reads these very slots to decide whether a clip is
     * held. Answering from a map that is mid-rebuild is not a read-only act -
     * it is a verdict handed out while the evidence is being moved. Like
     * every other door, this one asks the latch and says STATE when a pass is
     * inside; the route retries a moment later.                             */
    {
        /* [R6-#3] The verdict travels: "not a pruner at all" is
         * INVALID_ARG; "not one I published" (given back, or a pass
         * already inside) is STATE. One observation, with the latch
         * ours - see pru_enter()'s own comment.                           */
        const int e_ = pru_enter(p);
        if (e_ != 0) {
            return pru_refusal(e_);
        }
    }
    slot = pru_lease_slot(p, lease);
    if (slot < 0) {
        rc = VDOG_ERR_PRUNER_NOT_FOUND;
    } else {
        rc = (now_us >= p->lease[(uint32_t)slot].expires_us)
                 ? VDOG_ERR_PRUNER_LEASE_EXPIRED
                 : VDOG_OK;
    }
    pru_leave(p);
    return rc;
}

int vdog_pruner_lease_release(vdog_pruner_t *p, vdog_pruner_lease_t lease)
{
    int slot;

    if (p == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
    }
    {
        /* [R6-#3] The verdict travels: "not a pruner at all" is
         * INVALID_ARG; "not one I published" (given back, or a pass
         * already inside) is STATE. One observation, with the latch
         * ours - see pru_enter()'s own comment.                           */
        const int e_ = pru_enter(p);
        if (e_ != 0) {
            return pru_refusal(e_);
        }
    }
    slot = pru_lease_slot(p, lease);
    if (slot < 0) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_NOT_FOUND;
    }
    pru_lease_free(p, (uint32_t)slot);
    p->accounting_valid = 0u; /* headroom may now be reachable: re-ask       */
    pru_leave(p);
    return VDOG_OK;
}

int vdog_pruner_lease_expire(vdog_pruner_t *p, uint64_t now_us,
                             uint32_t *out_expired)
{
    uint32_t n = 0u;
    uint32_t i;

    /* [R6-#3] the ONLY pre-latch test: is the pointer NULL? Everything
     * else about the caller's object is asked with the section ours.     */
    if (p == NULL || out_expired == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    {
        /* [R6-#3] The verdict travels: "not a pruner at all" is
         * INVALID_ARG; "not one I published" (given back, or a pass
         * already inside) is STATE. One observation, with the latch
         * ours - see pru_enter()'s own comment.                           */
        const int e_ = pru_enter(p);
        if (e_ != 0) {
            return pru_refusal(e_);
        }
    }
    for (i = 0u; i < (uint32_t)VDOG_PRUNER_LEASE_SLOTS; ++i) {
        if (p->lease[i].used != 0u && now_us >= p->lease[i].expires_us) {
            pru_lease_free(p, i);
            n++;
        }
    }
    *out_expired = n;
    if (n != 0u) {
        p->accounting_valid = 0u;
    }
    pru_leave(p);
    return VDOG_OK;
}

/* Declares whether this lease's client is ACTUALLY pulling bytes right now.
 * The frozen contract caps that at ONE (StorageCapabilities
 * max_concurrent_downloads), and the cap has to be enforceable somewhere:
 * this is that place. The plan's section 5.1 list names the five lease doors
 * but no downloader face, so this is the one addition WP-2 makes to it, and
 * Stage 2.6's route calls it when a stream starts and stops. */
int vdog_pruner_lease_download(vdog_pruner_t *p, vdog_pruner_lease_t lease,
                               uint8_t downloading, uint32_t *out_downloaders)
{
    int slot;

    if (p == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
    }
    {
        /* [R6-#3] The verdict travels: "not a pruner at all" is
         * INVALID_ARG; "not one I published" (given back, or a pass
         * already inside) is STATE. One observation, with the latch
         * ours - see pru_enter()'s own comment.                           */
        const int e_ = pru_enter(p);
        if (e_ != 0) {
            return pru_refusal(e_);
        }
    }
    slot = pru_lease_slot(p, lease);
    if (slot < 0) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_NOT_FOUND;
    }
    if (downloading != 0u && p->lease[(uint32_t)slot].downloading == 0u &&
        p->downloaders >= (uint32_t)VDOG_PRUNER_MAX_DOWNLOADERS) {
        pru_leave(p);
        return VDOG_ERR_PRUNER_CONFLICT; /* the one-client cap               */
    }
    if (downloading != 0u && p->lease[(uint32_t)slot].downloading == 0u) {
        p->lease[(uint32_t)slot].downloading = 1u;
        p->downloaders++;
    } else if (downloading == 0u &&
               p->lease[(uint32_t)slot].downloading != 0u) {
        p->lease[(uint32_t)slot].downloading = 0u;
        if (p->downloaders > 0u) {
            p->downloaders--;
        }
    }
    if (out_downloaders != NULL) {
        *out_downloaders = p->downloaders;
    }
    pru_leave(p);
    return VDOG_OK;
}

/* The card is gone: firmware.md section 2 says every lease dies with it, and
 * so does every claim that this module has seen the card. Nothing here
 * touches the driver - a removed card answers nothing, and a pass that
 * believed it would be the bug this face exists to prevent. */
int vdog_pruner_card_removed(vdog_pruner_t *p)
{
    uint32_t i;

    if (p == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
    }
    {
        /* [R6-#3] The verdict travels: "not a pruner at all" is
         * INVALID_ARG; "not one I published" (given back, or a pass
         * already inside) is STATE. One observation, with the latch
         * ours - see pru_enter()'s own comment.                           */
        const int e_ = pru_enter(p);
        if (e_ != 0) {
            return pru_refusal(e_);
        }
    }
    for (i = 0u; i < (uint32_t)VDOG_PRUNER_LEASE_SLOTS; ++i) {
        if (p->lease[i].used != 0u) {
            pru_lease_free(p, i);
        }
    }
    p->downloaders = 0u;
    /* 1.8B §5.7: the rotation's progress is a claim about THIS card too. A
     * half-built scratch, a parked cursor or an armed settle names bytes on a
     * volume that has left, so the next card must not inherit them; the phase
     * and why stay as REPORTING (what this instance last did), the resume
     * state does not. An interrupted act leaves its artifacts on the old card
     * for §6 to answer on a later mount, which is the whole point of the
     * intent record - nothing here pretends to have finished it.            */
    p->rot_scan_off = 0ull;
    p->rot_scratch_bytes = 0ull;
    p->rot_src_size = 0ull;
    p->rot_armed = 0u;
    /* [R1-#5] Every OTHER resume fact is just as much a claim about the card
     * that left: an armed verification, an armed settle scan, and the row
     * witnesses and order watermarks they were built from. Inheriting them
     * would let a scan parked on the old volume answer its own witness on
     * the new one, so they all die here too - and the reconcile reopens,
     * because nothing has ever asked THIS card the four questions.          */
    p->rot_verify_armed = 0u;
    p->rot_verified = 0u; /* [R2-#3] a verified leg names bytes on the volume
                           * that left: the next card re-verifies from zero  */
    p->rot_settle_scan = 0u;
    p->rot_scan_rows = 0u;
    p->rot_cur_after_res = 0u;
    p->rot_res_rows = 0u;
    p->rot_pre_rows = 0u;
    p->rot_new_clip_rows = 0u;
    p->rot_cur_res = 0u;
    p->rot_max_kept_order = 0ull;
    p->rot_max_seen_order = 0ull; /* [R1-#1] the ruling's watermark dies too */
    p->rot_seen_any = 0u;     /* [R2-#1] with the watermarks: owed-ness is
                               * judged from all three witnesses together    */
    p->rot_kept_any = 0u;
    p->rot_last_clip_id[0] = '\0';
    p->rot_last_order = 0ull;
    p->rot_pre_alloc = 0ull;
    p->rot_tail_done = 0u;
    p->rot_settled = 0u;
    /* [R9-#1] And the writer's active clip goes with the card. The claim
     * names a clip being recorded ON THIS CARD: when the card leaves, the
     * clip leaves with it, so on whatever is mounted next the claim protects
     * nothing - and it must not be the thing that keeps this instance from
     * ever being retired. pru_holds_claims() counts that claim, and
     * pru_lifecycle_retire() now refuses over it unconditionally, so this
     * face is the honest way out for it exactly as it has always been for
     * every lease: firmware.md §2, every claim to that card dies with it, at
     * zero card ops. The writer re-announces through
     * vdog_pruner_set_active() against the next card.                      */
    p->have_active = 0u;
    p->active_clip_id[0] = '\0';
    p->active_clip_bytes = 0ull;
    pru_protection_reset(p); /* the protection authorities lived on that card */
    p->protection_walk_ever = 0u; /* a NEW card owes a walk [R4-F2]          */
    pru_scan_invalidate(p);  /* so do the accounting figures [M2]             */
    /* [R1-F1][R1-F7] A parked listing and a pending pricing checkpoint
     * belong to the card that just left: forget both, the next walk opens
     * fresh and re-asks everything.                                         */
    p->pin_dir_open = 0u; /* that card is gone, and so is the listing its
                           * listing was on                                  */
    p->pin_pend_valid = 0u;
    p->mounted = 0u;
    p->figures_derived = 0u; /* every figure it believed was on that card    */
    p->state = VDOG_PRUNER_IDLE;
    p->protected_bytes = 0ull;
    p->rolling_bytes = 0ull;
    p->overhead_bytes = 0ull;
    p->headroom_bytes = 0ull;
    p->sum_unprotected_duration_us = 0ull;
    pru_leave(p);
    return VDOG_OK;
}

/* ---- the pass (§5.2): Phase A, then Phase B ------------------------------
 * Two phases in this order because the catalog is an APPEND-ORDER journal:
 * a walk that has not reached EOF is not evidence that "nothing older
 * exists", so nothing is ever deleted from a partial scan [B3]. Phase B then
 * evicts from the bounded oldest-K register, one candidate at a time, through
 * the transaction T0..T6 - and every figure it reports was answered by the
 * card, not projected.                                                     */

/* T1, at the last moment: the writer's clip, a half-written frame file, an
 * existing intent, a pin or a live lease each refuse this candidate. Each of
 * the three protection sources is a separate question to a separate witness,
 * and the report's protected_skips counts all of them because the reviewer's
 * question is "which door closed", answered by reading this function.
 * [R1-F4] why_out separates the two answers that matter to SELECTION:
 * 0 = allowed, 1 = a protection witness said no (re-askable: the witnesses
 * moved, so the clip may become eligible later and must be findable again),
 * 2 = the CARD said no (the writer's .part, an intent already standing over
 * it, a row that no longer proves) - that candidate is advanced past by the
 * selection floor until an external change clears it.                       */
#define PRU_T1_ALLOW 0u
#define PRU_T1_PROTECTED 1u
#define PRU_T1_CARDBLOCK 2u

static int pru_t1_guard(vdog_pruner_t *p, pru_budget_t *b, const char *clip_id,
                        uint8_t *refused_out, uint32_t *why_out)
{
    static const char *const parts[2] = { "video.mjpg.part",
                                          "frames.jsonl.part" };
    char path[VDOG_SD_PATH_MAX + 1u];
    uint8_t exists = 0u;
    uint8_t is_dir = 0u;
    uint64_t size = 0ull;
    uint32_t i;
    int rc;

    *refused_out = 0u;
    *why_out = PRU_T1_ALLOW;
    if (pru_is_active(p, clip_id) != 0u || pru_is_pinned(p, clip_id) != 0u ||
        pru_is_leased(p, clip_id) != 0u) {
        *refused_out = 1u;
        *why_out = PRU_T1_PROTECTED;
        return VDOG_OK;
    }
    for (i = 0u; i < 2u; ++i) {
        if (pru_clip_file(p, clip_id, parts[i], path, sizeof(path)) != 0) {
            return VDOG_ERR_PRUNER_RANGE;
        }
        rc = pru_stat(p, b, path, &exists, &is_dir, &size);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (exists != 0u) {
            *refused_out = 1u; /* the writer is still filling it              */
            *why_out = PRU_T1_CARDBLOCK;
            return VDOG_OK;
        }
    }
    if (pru_tomb_file(p, clip_id, path, sizeof(path)) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    rc = pru_stat(p, b, path, &exists, &is_dir, &size);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists != 0u) {
        *refused_out = 1u; /* already being taken by someone else             */
        *why_out = PRU_T1_CARDBLOCK;
    }
    return VDOG_OK;
}

/* T3: the tree, in the order 1.7's replay expects, then the intent retired
 * IMMEDIATELY after the directory is gone and before any credit is taken
 * [B4]. A "pruned" intent that outlives its removal would make the next boot
 * answer RECOVERED forever, so it survives only on the path where the removal
 * itself did not finish - and there it is exactly what the replay needs.     */
static int pru_t3_remove(vdog_pruner_t *p, const char *clip_id,
                         uint8_t *retired_out)
{
    static const char *const names[4] = { VDOG_CATALOG_MANIFEST_NAME,
                                          VDOG_CATALOG_PAYLOAD_NAME,
                                          VDOG_CATALOG_INDEX_NAME,
                                          VDOG_CATALOG_ACTIVE_NAME };
    char dir[VDOG_SD_PATH_MAX + 1u];
    char path[VDOG_SD_PATH_MAX + 1u];
    uint8_t retired = 0u;
    uint32_t i;
    int rc;

    *retired_out = 0u;
    if (vdog_catalog_clip_dir_path(p->cat, clip_id, dir, sizeof(dir)) != 0) {
        return VDOG_ERR_PRUNER_RANGE;
    }
    for (i = 0u; i < 4u; ++i) {
        if (pru_join(dir, names[i], path, sizeof(path)) != 0) {
            return VDOG_ERR_PRUNER_RANGE;
        }
        rc = vdog_sd_remove(p->sd, path);
        if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
            return rc;
        }
    }
    rc = vdog_sd_remove(p->sd, dir);
    if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
        return rc;
    }
    /* The intent is this module's own to retire: it was written by T2 for
     * this very candidate.                                                  */
    if (pru_tomb_file(p, clip_id, path, sizeof(path)) == 0) {
        rc = vdog_sd_remove(p->sd, path);
        if (rc == VDOG_OK || rc == VDOG_ERR_SD_NOT_FOUND) {
            retired = 1u;
        }
    }
    *retired_out = retired;
    return VDOG_OK;
}

/* The oldest candidate Phase B has not finished with: a total order over the
 * register by (capture_order, clip_id), which is the ONLY ordering this module
 * obeys when it decides what to take first (§5.2). */
static int pru_oldest_pending(const vdog_pruner_t *p)
{
    int best = -1;
    uint32_t i;

    for (i = 0u; i < VDOG_PRUNER_REGISTER_K; ++i) {
        if (p->candidates[i].used == 0u || p->candidates[i].evicted != 0u) {
            continue;
        }
        if (best < 0 ||
            pru_order_before(p->candidates[i].capture_order,
                             p->candidates[i].clip_id,
                             p->candidates[best].capture_order,
                             p->candidates[best].clip_id)) {
            best = (int)i;
        }
    }
    return best;
}

/* [R1-F4] Mark this candidate as ASKED-and-ANSWERED by the eviction pass:
 * selection moves monotonically past it (and everything older) until an
 * external change of fact clears the floor.
 * [R4-F4a] The guard is written the OTHER way round from round 3, and the
 * direction is the whole finding: the floor is the OLDEST key this pass has
 * answered nothing about, so accepting a LATER key ADVANCES it and accepting
 * an earlier one is the backwards move to refuse. Round 3 returned early
 * precisely when c was later than the floor, so a pass whose first refused
 * candidate stuck the floor there and every later refusal left it behind:
 * nine candidates blocked by a .part file and a clean tenth re-registered
 * 2..9 on every rescan, and the tenth never came forward. The Phase B walk is
 * ascending, so this now moves on every call and never moves back.         */
static void pru_advance_beyond(vdog_pruner_t *p, const vdog_pruner_cand_t *c)
{
    if (p->beyond_valid != 0u &&
        !pru_order_before(p->beyond_order, p->beyond_id,
                          c->capture_order, c->clip_id)) {
        return; /* c is the floor or older: the floor never walks backwards  */
    }
    p->beyond_valid = 1u;
    p->beyond_order = c->capture_order;
    memcpy(p->beyond_id, c->clip_id, sizeof(p->beyond_id));
}

/* A pass that deleted (or answered) something has not seen the card since:
 * the next call re-enters Phase A rather than evicting against a stale view
 * [B3]. Unlike the plain pru_scan_invalidate the EXTERNAL doors use, this
 * continuation keeps the [R1-F4] selection floor - the batch this pass
 * already asked and was refused by the CARD stays advanced past while
 * everything else is re-asked. */
static void pru_rescan_pending(vdog_pruner_t *p)
{
    const uint8_t keep = p->beyond_valid;
    const uint64_t korder = p->beyond_order;
    char kid[VDOG_SEG_ID_CHARS + 1u];

    memcpy(kid, p->beyond_id, sizeof(kid));
    pru_scan_invalidate(p);
    p->beyond_valid = keep;
    p->beyond_order = korder;
    memcpy(p->beyond_id, kid, sizeof(kid));
}

static void pru_retire(vdog_pruner_t *p, uint32_t idx)
{
    memset(&p->candidates[idx], 0, sizeof(p->candidates[idx]));
    if (p->register_live > 0u) {
        p->register_live--;
    }
}

static void pru_fill_report(const vdog_pruner_t *p,
                            const vdog_pruner_report_t *r,
                            vdog_pruner_report_t *out)
{
    *out = *r;
    out->state = p->state;
    out->accounting_overrun = p->accounting_overrun;
    out->scanned_lines = p->scanned_lines;
    out->scan_offset = p->scan_offset;
    out->order_collisions = p->order_collisions_seen;
    out->headroom_bytes = p->headroom_bytes;
    out->need_bytes = p->need_bytes;
    /* FULL's consequences, and nothing else (§5.7): the fault code, the
     * transfer/preview shed, and the request that the recorder close the
     * segment it has open. The pruner NEVER calls into the writer - the
     * recorder's own vdog_segment_close(..., VDOG_SEG_CLOSE_STORAGE_FAULT)
     * is the safe close, and admit_segment() is already answering "no"
     * because the state says so.                                            */
    out->shed_work = (p->state == VDOG_PRUNER_FULL) ? 1u : 0u;
    out->close_active_requested = (p->state == VDOG_PRUNER_FULL) ? 1u : 0u;
}

int vdog_pruner_run(vdog_pruner_t *p, vdog_pruner_report_t *out)
{
    vdog_pruner_report_t r;
    pru_budget_t b;
    uint8_t eof = 0u;
    uint32_t deletions = 0u;
    uint32_t advances = 0u; /* [R1-F4] candidates the pass asked and refused */
    int rc;

    if (p == NULL || out == NULL) { /* [R6-#3] the ONLY pre-latch test  */
        return VDOG_ERR_INVALID_ARG;
    }
    {
        /* [R6-#3] The verdict travels: "not a pruner at all" is
         * INVALID_ARG; "not one I published" (given back, or a pass
         * already inside) is STATE. One observation, with the latch
         * ours - see pru_enter()'s own comment.                           */
        const int e_ = pru_enter(p);
        if (e_ != 0) {
            return pru_refusal(e_);
        }
    }
    memset(&r, 0, sizeof(r));

    rc = pru_read_volume(p);
    if (rc != VDOG_OK) {
        if (rc == VDOG_ERR_PRUNER_CARD) {
            p->state = VDOG_PRUNER_FAULT; /* never autoformat (§5.7)         */
        }
        pru_fill_report(p, &r, out);
        pru_leave(p);
        return rc;
    }
    /* Eligibility is a protection question, so the records are read before
     * anything is deleted: T1 must be asking a map the card vouches for.     */
    if (p->protection_walk_complete == 0u || p->protection_dirty != 0u) {
        rc = pru_protection_walk(p);
        if (rc != VDOG_OK) {
            /* [R3-F9] The walk's answer is classified, not flattened: the
             * card refusing (its own -64..-83 range, or the CARD code this
             * module derives from it) is a FAULT; a record that is not a
             * record, or a grant that ran out, leaves the state PRUNING. The
             * figures the walk was going to publish die with it either way
             * [B1]: an unanswered question is not an all-clear.              */
            p->state = (rc == VDOG_ERR_PRUNER_CARD ||
                        pru_error_is_card_fact(rc) != 0)
                           ? VDOG_PRUNER_FAULT
                           : VDOG_PRUNER_PRUNING;
            p->accounting_valid = 0u;
            pru_fill_report(p, &r, out);
            pru_leave(p);
            return rc;
        }
    }
    /* ---- Phase A: the resumable walk. Zero deletions until EOF [B3]. ---- */
    /* [R2-F6] The call's ledger is filled HERE, once, before the gate below
     * and before Phase B: when the books are still valid Phase A is skipped
     * entirely, and Phase B then drew from an UNINITIALIZED b - whatever the
     * stack happened to hold decided whether T1 asked the driver at all.
     * pru_budget_start is the lease's own face (what the CALL has left), so
     * the walk below re-taking it after any stats the walk paid stays right.
     */
    pru_budget_start(p, &b);
    if (p->accounting_valid == 0u || p->scan_complete == 0u) {
        pru_budget_start(p, &b); /* re-sample: the protection walk above may
                                  * have spent from the same lease          */
        rc = pru_pass(p, &b, &eof);
        if (rc != VDOG_OK) {
            /* [R3-F9] Same rule as eval's: a scan that the CARD refused is a
             * FAULT and a scan the grammar refused is no verdict, but neither
             * of them is ever the "progress made, call again" BUDGET - and
             * neither leaves a published figure standing.                    */
            p->state = (pru_error_is_card_fact(rc) != 0)
                           ? VDOG_PRUNER_FAULT
                           : VDOG_PRUNER_PRUNING;
            p->accounting_valid = 0u;
            pru_fill_report(p, &r, out);
            pru_leave(p);
            return rc;
        }
        if (eof == 0u || p->scan_complete == 0u) {
            p->state = VDOG_PRUNER_PRUNING;
            r.resumed = 1u; /* progress made; call again, delete nothing     */
            pru_fill_report(p, &r, out);
            pru_leave(p);
            return VDOG_ERR_PRUNER_BUDGET;
        }
    }
    rc = pru_derive(p);
    if (rc != VDOG_OK) {
        pru_fill_report(p, &r, out);
        pru_leave(p);
        return rc;
    }
    pru_classify(p);
    if (p->headroom_bytes >= p->need_bytes) {
        pru_fill_report(p, &r, out);   /* nothing owed: IDLE, zero mutations */
        pru_leave(p);
        return VDOG_OK;
    }

    /* ---- Phase B: the transaction, oldest first, within the grant. ----- */
    while (deletions < p->cfg.max_deletions &&
           p->headroom_bytes < p->need_bytes) {
        const int idx = pru_oldest_pending(p);
        vdog_pruner_cand_t *c;
        uint64_t alloc = 0ull;
        uint64_t before;
        uint64_t credit;
        uint8_t refused = 0u;
        uint8_t retired = 0u;
        uint32_t why = 0u;

        if (idx < 0) {
            break; /* asked, and nothing eligible exists: FULL's evidence    */
        }
        c = &p->candidates[(uint32_t)idx];
        /* [R4-F1] Nothing is applied here any more, and nothing can be: this
         * pass has held the module latch since pru_enter(), so the writer's
         * set_active() either landed BEFORE this call (and Phase A priced it,
         * and candidacy refuses it) or is being answered VDOG_ERR_PRUNER_BUSY
         * right now. The round-2/3 mailbox apply died with the mailbox.     */
        /* [R2-F6] NO reset here: Phase B draws from the SAME per-call
         * lease the walk drew from, so the figure the caller configured
         * is the figure the driver sees for the whole call. A spent
         * lease parks the pass (BUDGET) instead of handing candidate
         * after candidate a fresh allowance.                          */

        /* T0: the row has aged since Phase A - re-prove it against the card
         * and re-price it from the manifest it declares.                    */
        rc = pru_prove_clip(p, &b, c->clip_id, 0u, 0ull, NULL, NULL, &alloc);
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            r.resumed = 1u;
            p->state = VDOG_PRUNER_PRUNING;
            pru_fill_report(p, &r, out);
            pru_leave(p);
            return VDOG_ERR_PRUNER_BUDGET;
        }
        if (rc == VDOG_ERR_PRUNER_CARD) {
            p->state = VDOG_PRUNER_FAULT;
            pru_fill_report(p, &r, out);
            pru_leave(p);
            return rc;
        }
        if (rc != VDOG_OK || alloc == 0ull) {
            r.stale_candidates++; /* nothing touched, nothing deleted        */
            /* [R1-F4] The card no longer proves this row: re-registering it
             * on the next scan would wall the oldest-K set at the same
             * answered batch. Advance selection past it.                     *
             * [R4-F4b] And the rescan debt is owed, exactly as the card-block
             * path below owes it. A row that aged out is a fact the walk could
             * not have known at Phase A: T0's proof burned it. Retire the
             * register's entry on an earlier grant WITHOUT this debt and the
             * FINAL grant - the one that loses the last candidate to a lease
             * granted after Phase A, which retires without advancing - reaches
             * "asked, and nothing eligible" while a clean clip that no walk
             * has visited since still sits beyond the register: a false FULL.
             * Only a walk that reaches EOF clears the debt, so this cannot
             * rescan for ever [B4].                                          */
            pru_advance_beyond(p, c);
            advances++;
            p->rescan_owed = 1u;
            pru_retire(p, (uint32_t)idx);
            continue;
        }
        /* T1: the last-moment guard against all three protection sources.  */
        rc = pru_t1_guard(p, &b, c->clip_id, &refused, &why);
        if (rc == VDOG_ERR_PRUNER_BUDGET) {
            r.resumed = 1u;
            p->state = VDOG_PRUNER_PRUNING;
            pru_fill_report(p, &r, out);
            pru_leave(p);
            return VDOG_ERR_PRUNER_BUDGET;
        }
        if (rc != VDOG_OK) {
            pru_fill_report(p, &r, out);
            pru_leave(p);
            return rc;
        }
        if (refused != 0u) {
            /* The pass ASKED this candidate and the answer was "protected".
             * The entry has no further use in Phase B - a clip that the
             * writer is still filling, or that a record or a lease covers,
             * must be re-discovered by a walk that re-asks the witnesses, not
             * retried against this pass's snapshot - so it leaves the register
             * here. That is also what lets the FULL verdict below mean
             * "asked, and nobody is eligible": an answered entry that stayed
             * registered would hold register_live up and keep the honest
             * verdict out of reach [B1].                                     *
             * [R1-F4] Only the CARD's own refusals (.part residue, an intent
             * already standing over the clip) advance the selection floor:
             * they will not change while this boot keeps the same view, and
             * without advancing, eight answered candidates could be mistaken
             * for "the card is full" while a clean ninth waits behind them.
             * A PROTECTION refusal does not: the witnesses are re-asked the
             * moment the tree or a lease moves, and that clip must stay
             * findable when it becomes eligible again.                       */
            r.protected_skips++;
            if (why == PRU_T1_CARDBLOCK) {
                pru_advance_beyond(p, c);
                advances++;
                /* [R3-F5] The fact outlives THIS call: a budget-separated
                 * batch retires seven card-blocked candidates in one grant
                 * and the eighth in the next, and the eighth's own call must
                 * still be allowed to re-scan for the clean ninth. Only a
                 * walk that reaches EOF retires the debt, so a batch that
                 * answered everything cannot rescan for ever [B4].           */
                p->rescan_owed = 1u;
            }
            pru_retire(p, (uint32_t)idx);
            continue;
        }
        /* [R3-F5] The lease is asked AGAIN at the point of no return. T1's
         * answer came from this pass's snapshot, and a network session that
         * won its grant after Phase A - or in the gap between the two - now
         * has these exact bytes open in front of someone. A lease is RAM-only
         * [Q5]: no walk can re-discover it and no later witness will ever
         * contradict its deletion, so unlike the card's facts this question
         * must be re-asked here rather than trusted from a snapshot. The
         * candidate is retired, not advanced: a lease ENDS, and the clip has
         * to be findable by the next walk when it does.                      */
        if (pru_is_leased(p, c->clip_id) != 0u) {
            r.protected_skips++;
            pru_retire(p, (uint32_t)idx);
            continue;
        }
        /* [R4-F1] THE SHARED COMMIT BOUNDARY. This is the pass's point of no
         * return - T2 writes the deletion intent for this very candidate -
         * and the module latch has been held continuously since pru_enter(),
         * across T0, T1 and every lease re-ask above, and stays held through
         * T2, T3 and the dir remove until pru_leave() on the way out. That is
         * what makes the writer's door and this deletion one boundary: while
         * we are here, vdog_pruner_set_active() cannot write anything at all
         * (it answers VDOG_ERR_PRUNER_BUSY having changed nothing), so no
         * clip named active "after the last check" can exist as a check the
         * pass missed - there is no deferred request to miss. The round-2/3
         * mailbox applied here instead, and a request that arrived after THAT
         * apply was invisible to the deletion below.                        */
        /* T2: the deletion intent, durable through the ONE writer of that
         * grammar. Refused means NOTHING was deleted [T-13].                *
         * [R3-F6] Its destination stat is RESERVED first, from the same
         * per-call ledger as every other ask: asking the card for a stat the
         * grant never covered is how a configured cap becomes a fiction.
         * Nothing is written on a refusal, so the retry costs nothing.      */
        if (b.stats_left < PRU_TOMB_STATS ||
            pru_lease_allows(p, PRU_TOMB_STATS) == 0) {
            r.resumed = 1u;
            p->state = VDOG_PRUNER_PRUNING; /* candidate stays registered    */
            pru_fill_report(p, &r, out);
            pru_leave(p);
            return VDOG_ERR_PRUNER_BUDGET;
        }
        b.stats_left -= PRU_TOMB_STATS;
        b.stats_used += PRU_TOMB_STATS;
        p->stats_spent += PRU_TOMB_STATS;
        {
            const uint64_t order = c->capture_order;

            rc = vdog_salvage_write_tombstone(p->sd, p->cat, c->clip_id,
                                              VDOG_SALVAGE_R_PRUNED, NULL,
                                              &order);
        }
        if (rc != VDOG_OK) {
            /* [T-10] The card would not record the intent, so it has told us
             * it will not take the durable write that makes a deletion
             * tellable. Churning on to the next candidate would ask a card
             * that just refused a write to let us remove files: the pass
             * STOPS here with zero files touched, the candidate stays
             * registered (nothing about it was disproved, and the intent
             * write is a documented no-op when it already exists), and the
             * answer names the step that failed.                            */
            r.tombstone_refused++;
            p->state = VDOG_PRUNER_PRUNING; /* short, and candidates remain  */
            pru_fill_report(p, &r, out);
            pru_leave(p);
            return VDOG_ERR_PRUNER_TOMBSTONE;
        }
        r.tombstones_written++;
        /* T3: the tree, then the intent retired before any credit is taken. */
        rc = pru_t3_remove(p, c->clip_id, &retired);
        if (rc != VDOG_OK) {
            r.prune_incomplete++; /* the intent STAYS for the boot replay    */
            /* [R6-#6] The intent is DURABLE and the tree is not gone: the
             * card has answered this row with a fact, and part of the tree
             * may already be down without the books saying so. Retiring the
             * register's entry here without the debt was the false FULL this
             * finding named - with the oldest-K register OVERFLOWED, eight
             * entries refused here and the ninth clean clip never entered the
             * register, so `advances` stayed 0, `deleted_since_scan` stayed
             * 0 and the gate below called "nobody is evictable" over a clip
             * no walk has visited since. The debt is the batch's, so it
             * travels in rescan_owed; only a walk that reaches EOF clears it
             * [B4], so a batch that answered everything cannot rescan for
             * ever.                                                         */
            p->rescan_owed = 1u;
            pru_retire(p, (uint32_t)idx);
            continue;
        }
        r.clips_evicted++;
        if (retired != 0u) {
            r.tombstones_retired++;
        } else {
            r.prune_incomplete++; /* the tree is gone; the intent outlived it */
        }
        /* [R1-F3][R1-F4->T5] The tree IS gone from the card at this point,
         * so its bytes leave the rolling bucket and its duration leaves the
         * retained sum HERE - BEFORE the volume is re-asked and the identity
         * re-checked. Deriving the new (lower) allocation against books that
         * still name the deleted clip asks the identity to absorb a deficit
         * of exactly alloc_bytes, and a card with less overhead than that
         * answers RANGE forever: the clip stays in the bucket, the register
         * keeps the entry, and every later pass re-meets the same lie. An
         * accounting retired consistently is the SAME arithmetic T5 always
         * performed; only its position moved, and it now runs whatever the
         * capacity refresh answers.                                        */
        p->rolling_bytes = pru_sub_saturating(p->rolling_bytes, alloc);
        p->sum_unprotected_duration_us =
            pru_sub_saturating(p->sum_unprotected_duration_us,
                               c->duration_us);
        /* T4: credit ONLY what the card reports. A delete the volume does
         * not acknowledge credits zero and says so - this module never
         * projects a reclaim from the size of what it removed [H2].         */
        before = p->allocated_bytes;
        rc = pru_read_volume(p);
        if (rc != VDOG_OK) {
            if (rc == VDOG_ERR_PRUNER_CARD) {
                p->state = VDOG_PRUNER_FAULT;
            }
            pru_retire(p, (uint32_t)idx); /* [R1-F3] answered-and-gone: the
                                            * register entry has no future  */
            pru_rescan_pending(p);       /* [R1-F3] the card moved under
                                          * the pass: no verdict from a
                                          * stale view                      */
            pru_fill_report(p, &r, out);
            pru_leave(p);
            return rc;
        }
        rc = pru_derive(p);
        if (rc != VDOG_OK) {
            pru_retire(p, (uint32_t)idx); /* [R1-F3] same reason             */
            pru_rescan_pending(p);        /* [R1-F3] books rebuilt from the
                                           * card on the next pass, no wedge */
            pru_fill_report(p, &r, out);
            pru_leave(p);
            return rc;
        }
        credit = pru_sub_saturating(before, p->allocated_bytes);
        if (credit == 0ull) {
            r.reclaim_unreported++;
        }
        if (pru_add_u64(r.bytes_reclaimed, credit, &r.bytes_reclaimed) != 0) {
            r.accounting_overrun = 1u;
            pru_retire(p, (uint32_t)idx);
            pru_rescan_pending(p);
            pru_fill_report(p, &r, out);
            pru_leave(p);
            return VDOG_ERR_PRUNER_RANGE;
        }
        /* T5: accounting only [B4]. The clip's own bytes and duration left
         * the books above, right where the card gave them back; T1 already
         * refused anything pinned or leased, so pins, leases and event
         * records are not T5's to touch - and never were.                   */
        pru_retire(p, (uint32_t)idx);
        deletions++;
        /* [R5-#5] The bytes came back, so the books the next call judges are
         * already a picture of a card that no longer exists. deletions is
         * THIS call's figure and dies with it; the debt is the batch's, and
         * round 5 named the shape it was hiding - grants 1..7 retire seven
         * clips, the eighth's own call loses its last candidate to a lease
         * and deletes nothing, and that call would answer NO_EVICTABLE over
         * a clean ninth clip. ONE field carries it: rescan_owed means "a
         * row was answered on a card fact" and the pass sets it where that
         * is true, and overloading it here would have two names for one
         * fact, free to drift. Only a walk that reaches EOF clears this
         * [B4], so a batch cannot owe its way out of convergence.          */
        p->deleted_since_scan = 1u;
    }

    /* A card this pass deleted from has not been seen since: unless the
     * grant simply ran out with candidates still registered, the next call
     * re-enters Phase A rather than evicting against a stale view [B3]. An
     * answered batch joins that rule ONLY when the walk actually WALLED its
     * oldest-K register [R1-F4]: when the scan saw everything (no overflow),
     * "asked and refused" IS the complete answer and FULL means what it says
     * - which is exactly what [B4][T-13] pins for a half-taken candidate.
     * The refused batch stays advanced past by the selection floor; what the
     * register could not hold BECOMES reachable on the re-scan, so the FULL
     * verdict can only mean "ASKED, and the walk found nobody" - never "the
     * register happened to be full of answered entries".                   */
    if (p->headroom_bytes < p->need_bytes && pru_oldest_pending(p) < 0 &&
        (p->deleted_since_scan != 0u ||
         ((advances > 0u || p->rescan_owed != 0u) &&
          p->scan_overflow != 0u))) {
        /* [R3-F5] advances is THIS call's figure; rescan_owed is the
         * batch's. Without the second half, a pass that spent the earlier
         * grants retiring card-blocked candidates and the last one on a
         * lease it lost to a caller answered FULL over a card that still
         * held a clean, provable clip nobody had ever asked.                 */
        pru_rescan_pending(p);
    }
    pru_classify(p);
    pru_fill_report(p, &r, out);
    /* [R3-F3] The verdict is taken while the latch is STILL ours: reading
     * p->state and p->headroom_bytes after pru_leave() lets another door
     * move the instance between the report the caller holds and the code
     * this call returns, so the two can disagree.                            */
    {
        const uint8_t full_now = (p->state == VDOG_PRUNER_FULL) ? 1u : 0u;
        const uint8_t met = (p->headroom_bytes >= p->need_bytes) ? 1u : 0u;

        pru_leave(p);
        if (full_now != 0u) {
            return VDOG_ERR_PRUNER_NO_EVICTABLE;
        }
        if (met != 0u) {
            return VDOG_OK;
        }
        return VDOG_ERR_PRUNER_BUDGET;
    }
}

/* ---- the three rotation doors (§4.9) -----------------------------------
 *
 * These are the ONLY published way into vdog_prune_old.c, and they exist so
 * the rotator never owns a latch of its own: the section is what makes
 * pru_read_volume() an observation instead of a race, and what makes the
 * S4..S9 commit block indivisible (Q8). Neither door is called by any shipped
 * face - run(), eval(), headroom_cb(), admit_segment(), pin() and the lease
 * doors keep the ZERO-driver-ops contract they ship with today (Q1/D-2) - so a
 * host that wants a compaction asks for one, and a card that never gets asked
 * is untouched by this stage entirely.
 *
 * The two writers map the enter refusal THEMSELVES, exactly as the shipped
 * vdog_pruner_set_active() does: -1 is BUSY ("a pass is inside, ask again")
 * and -2/-3 is INVALID_ARG ("this is not the instance this module publishes").
 * They must never answer through pru_refusal(), whose -1 is
 * VDOG_ERR_PRUNER_STATE (-140) - a code 1.8A also uses for "this instance is
 * not usable", so a caller that retries on it retries forever on a card that
 * will never change (verdict V2-M1-1; T-G1 pins -156, T-G2 the split). */
int vdog_pruner_compact(vdog_pruner_t *p, vdog_prune_old_report_t *out)
{
    int rc;

    if (p == NULL || out == NULL) { /* the ONLY pre-latch tests              */
        return VDOG_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    {
        const int e = pru_enter(p);

        if (e == -1) {
            return VDOG_ERR_PRUNER_BUSY; /* nothing read, nothing created    */
        }
        if (e != 0) {
            return VDOG_ERR_INVALID_ARG; /* [R7-#3]'s split, held here too   */
        }
    }
    rc = vdog_prune_old_run(p, out);
    pru_leave(p);
    return rc;
}

/* The boot reconciler. The host calls this BEFORE vdog_salvage_boot() (§5.6):
 * a leftover catalog.jsonl.old is a name 1.7's sal_journal_probe() watches, so
 * a rotation that completed cleanly must leave nothing, and one that was
 * interrupted must be settled by the only unit allowed to remove these two
 * artifacts - otherwise the next boot pays a whole rebuild and a
 * catalog.damaged-0.jsonl for a swap that had already finished. */
int vdog_pruner_compact_settle(vdog_pruner_t *p, vdog_prune_old_report_t *out)
{
    int rc;

    if (p == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    {
        const int e = pru_enter(p);

        if (e == -1) {
            return VDOG_ERR_PRUNER_BUSY;
        }
        if (e != 0) {
            return VDOG_ERR_INVALID_ARG;
        }
    }
    rc = vdog_prune_old_settle(p, out);
    pru_leave(p);
    return rc;
}

/* The read door. It asks NO driver question and takes no stat ledger: both
 * figures it answers are already the instance's own record of the last act or
 * refusal, which is what lets a host ask "why did the last compaction refuse"
 * while a pass is inside gets a BUSY rather than a half-assembled answer. It
 * therefore joins the shipped read family (vdog_pruner_protected(),
 * vdog_pruner_mark_page()) and answers through pru_read_refusal(), which
 * already maps -1 to BUSY and the other two to INVALID_ARG. */
int vdog_pruner_rotation_state(const vdog_pruner_t *p, uint8_t *out_phase,
                               uint8_t *out_why)
{
    uint8_t phase;
    uint8_t why;

    if (p == NULL) { /* [R6-#3] the ONLY pre-latch test: the read family reads
                      * the authority's own word, so it must never be handed a
                      * null pointer to read it from                       */
        return VDOG_ERR_INVALID_ARG;
    }
    {
        /* pru_read_refusal() translates a REFUSAL only: it is called on the
         * non-zero answer, exactly as vdog_pruner_protected() and
         * vdog_pruner_mark_page() call it. Handing it 0 asks it to name a
         * refusal for an entry that succeeded, and it answers INVALID_ARG,
         * so the door would fail its own success AND leave the latch held. */
        const int e = pru_read_enter(p);

        if (e != 0) {
            return pru_read_refusal(e);
        }
    }
    phase = p->rot_phase;
    why = p->rot_why;
    pru_read_leave();
    if (out_phase != NULL) {
        *out_phase = phase;
    }
    if (out_why != NULL) {
        *out_why = why;
    }
    return VDOG_OK;
}
