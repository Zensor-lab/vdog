/*
 * vdog portable core — Stage 1.6 card catalog (docs/plans/1.6-assignment.md
 * §4.3). Owns the append-only journal at <prefix>catalog.jsonl: durable
 * capture_order reservations (the writer's reserve_order hook, plan v2 Q5
 * Option A — "reserve durably in the card catalog before capture; … Gaps
 * are allowed", media-format.md:117 / firmware.md:101-104), the published-
 * clip journal lines the finalizer appends AFTER the manifest rename, and
 * the bounded, manifest-proven pages that enumerate finalized clips.
 *
 * Two canonical line kinds, compact separators, frozen key order, one
 * trailing newline, each <= VDOG_CATALOG_LINE_MAX bytes, each carrying a
 * CRC-32/ISO-HDLC over the exact bytes BEFORE the `,"crc32":"` suffix:
 *
 *   {"v":1,"op":"reserve","capture_order":N,"crc32":"xxxxxxxx"}
 *   {"v":1,"op":"clip","clip_id":S,"capture_order":N,"start_boot_us":N,
 *    "start_utc":S-or-null,"duration_us":N,"frame_count":N,"bytes":N,
 *    "close_reason":S,"recovered":false,"crc32":"xxxxxxxx"}
 *
 * Read-time rule that enforces the plan's acceptance line "incomplete
 * clips never appear": a page emits a clip line ONLY when the clip is
 * proven COMPLETE on the card [R1-3] —
 *   1. manifest.json is a regular file inside the frozen size window
 *      [128, 16384] AND streams through the canonical media-v1 grammar,
 *      with the identity the journal line claims (v, clip_id, boot_id
 *      prefix, capture_order, frame_count, recovered=false) and file
 *      sizes whose sum is the journal's "bytes" [B4]; then
 *   2. BOTH media files exist as regular NON-DIRECTORY files with exactly
 *      the byte counts the manifest declares (video.mjpg = payload,
 *      frames.jsonl = index).
 * NO media rehash happens on a page read (firmware.md:108 — the digests
 * are the writer's streamed facts, validated once at publication); a page
 * therefore proves presence + declared size, never content.
 * Reserve/malformed/bad-crc lines are skipped and counted, never emitted,
 * never fatal. Ordering is journal append order
 * (publication order) — device-v1.yaml promises no between-pages
 * stability, so clients dedupe by immutable IDs; the cursor matches the
 * EXACT clip_id position (never strcmp-ordering: <32hex-boot>-<seq> is
 * not lexicographic across reboots), and a cursor that is no longer in
 * the journal answers the distinct VDOG_ERR_CAT_CURSOR_EXPIRED.
 *
 * Zero heap. One 512-byte chunk buffer at a time (O(1) RAM everywhere).
 * Portable pure C: no platform headers (purity-gated); all storage goes
 * through the vdog_sd gates. The catalog instance is caller-owned — no
 * process-wide mutable state.
 */
#ifndef VDOG_CATALOG_H
#define VDOG_CATALOG_H

#include <stdint.h>

#include "vdog_sd.h"
#include "vdog_segment.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Journal + tree layout under the STORAGE-ROOT prefix (this plan §2.3.2:
 * the sd core must be configured with the root, e.g. "/vdog/v1/", so the
 * journal and the clips tree both sit inside the recording gate). */
#define VDOG_CATALOG_JOURNAL_NAME "catalog.jsonl"
#define VDOG_CATALOG_CLIPS_DIR    "clips"
#define VDOG_CATALOG_MANIFEST_NAME "manifest.json"
#define VDOG_CATALOG_ACTIVE_NAME   "active.json"
/* The two media files a page proves beside the manifest [R1-3] (the frozen
 * media-v1 names; the finalizer renames exactly these into place). */
#define VDOG_CATALOG_PAYLOAD_NAME  "video.mjpg"
#define VDOG_CATALOG_INDEX_NAME    "frames.jsonl"

/* Frozen-contract bounds (this plan §4.3 [H2]). */
#define VDOG_CATALOG_PAGE_DEFAULT 50u  /* device-v1.yaml LimitDevice default */
#define VDOG_CATALOG_PAGE_MAX    100u  /* device-v1.yaml LimitDevice maximum */
#define VDOG_CATALOG_MANIFEST_MIN 128u /* below is never a real manifest     */
#define VDOG_CATALOG_MANIFEST_MAX 16384u /* media-format.md manifest ceiling */
#define VDOG_CATALOG_LINE_MAX     512u /* one journal line incl. newline     */
#define VDOG_CATALOG_CHUNK        512u /* the one RAM window for all scans   */
/* [R1-6] Bound on the number of <root>clips/ entries the reservation seed
 * probes for a live active.json. The scan is O(1) RAM (one chunk window,
 * one dirent at a time) and this bounds its TIME on a pathological card. */
#define VDOG_CATALOG_ACTIVE_SCAN_MAX 4096u

/* Disjoint Stage 1.6 error block [M1]: -100..-119 (verified disjoint
 * against every landed -1..-97 code; the pairwise-distinct host test
 * pins it). */
#define VDOG_ERR_CAT_LINE_TOO_LONG  (-110)
#define VDOG_ERR_CAT_CRC            (-111)
#define VDOG_ERR_CAT_CURSOR_EXPIRED (-112)
#define VDOG_ERR_CAT_FULL           (-113)
#define VDOG_ERR_CAT_SCAN_INCOMPLETE (-114) /* a bounded scan ran out before
                                              * it could prove anything, so
                                              * the caller REFUSES rather than
                                              * act on a partial answer: the
                                              * [R2-3] active.json seed walk,
                                              * and [R12-3] the backward
                                              * torn-tail heal when the tail
                                              * runs past VDOG_CATALOG_TAIL_
                                              * SCAN_MAX (an append that
                                              * cannot find the terminator
                                              * must not truncate the ledger) */

typedef struct {
    uint64_t journal_append_fails; /* write/sync failures (truncated back) */
    uint64_t journal_pending;      /* published-but-unjournaled outcomes   */
    uint64_t torn_lines;           /* [R1-4] torn (no-LF) tails DISCARDED by
                                    * truncating back to the last '\n' — a
                                    * torn fragment never becomes a line    */
    uint64_t bad_lines;            /* malformed / bad-crc lines SKIPPED     */
    uint64_t cursor_expired;       /* cursors no longer in the journal      */
    uint64_t stale_active_count;   /* non-fatal active.json remove failures */
    uint64_t publishes;            /* full publications completed           */
    uint64_t republishes;          /* idempotent re-publications absorbed   */
    uint64_t active_seed_claims;   /* [R1-6] orders the active.json fallback
                                    * raised the reservation cursor by      */
    uint64_t unproven_rows;        /* [R1-3] journal rows the page scan
                                    * refused: no valid manifest/media      */
    uint64_t active_scan_incomplete; /* [R2-3] seed scans that spent their
                                      * budget before EOF and failed CLOSED */
} vdog_catalog_metrics_t;

/* Caller-owned instance (zero-initialize or vdog_catalog_init). */
typedef struct {
    vdog_sd_t *sd;
    char prefix[VDOG_SD_PATH_MAX + 1u]; /* storage root, trailing '/' kept  */
    uint64_t next_order;   /* valid only when have_order != 0               */
    uint8_t  have_order;
    uint8_t  root_ready;   /* [R1-5] the storage root is known to exist     */
    /* [R1-7] The per-clip merged drop total SNAPSHOTED for the queue head,
     * so a live capture-drop counter that moves between drain passes can
     * never change the canonical manifest bytes of an ALREADY-published
     * clip (steps 4-5 would reject it and strand the record). Keyed by
     * clip_id; cleared when the head is consumed or abandoned.            */
    char     drain_id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t drain_drops;
    uint8_t  have_drops;
    /* [R13-1] Set ONCE when a bounded torn-tail heal actually COMMITTED a
     * truncation (cat_append_line, or vdog_catalog_journal_heal). It is a
     * record of work done, never a prediction: the recovery pass reports
     * "the torn tail was healed" from this bit, so a pass whose heal was
     * refused by the bound (VDOG_ERR_CAT_SCAN_INCOMPLETE) cannot claim a
     * repair it did not perform. Zero-initialised; the owner may clear it.  */
    uint8_t  tail_healed;
    vdog_catalog_metrics_t metrics;
} vdog_catalog_t;

/* Opaque-to-callers page cursor: the last emitted clip_id (≤ 41 chars —
 * inside the frozen 256-char API cursor budget). Empty (clip_id[0]=='\0')
 * means "from the beginning / no more pages". */
typedef struct {
    char clip_id[VDOG_SEG_ID_CHARS + 1u];
} vdog_catalog_cursor_t;

/* One finalized clip summary (the backend ClipSummary projection;
 * protected stays 0 until Stage 1.8 [Q4]; empty start_utc means null per
 * the ClipSummary contract). */
typedef struct {
    char     clip_id[VDOG_SEG_ID_CHARS + 1u];
    char     start_utc[VDOG_SEG_CLOCK_UTC_CHARS + 1u]; /* "" => null       */
    uint64_t duration_us;
    uint64_t frame_count;
    uint64_t bytes;            /* payload + index (this plan §4.3 [B4])    */
    uint8_t  protected_;       /* constant 0 until Stage 1.8               */
    uint8_t  recovered;        /* always 0 from Stage 1.6 publishes        */
    /* [S1.7 R1-10] the committed close_reason spelling ("recovery" for a
     * recovered row). A recovered clip is absorbable ONLY when the row's
     * WHOLE projection — reason included — agrees with the manifest that
     * proves it, so the reason has to travel with the projection.         */
    char     close_reason[16];
} vdog_catalog_entry_t;

typedef struct {
    uint32_t n;                    /* entries filled (<= limit)             */
    uint8_t  has_more;             /* another manifest-proven candidate?    */
    vdog_catalog_cursor_t next_cursor; /* zeroed when has_more == 0 [H3]    */
} vdog_catalog_page_info_t;

/* Configure + seed the reservation cursor with ONE full-journal O(1)-RAM
 * streaming scan over BOTH line kinds (the highest capture_order any
 * trusted line claims is the seed, so a lost reserve line can never
 * cause a reuse). The sd core must be QUALIFIED and configured with the
 * STORAGE-ROOT prefix (the journal and clips paths must both pass the
 * recording gate). Requires prefix to end with '/'; refuses over-long
 * derivations before any driver call. */
int vdog_catalog_init(vdog_catalog_t *cat, vdog_sd_t *sd,
                      const char *storage_root_prefix);

/* ---------------------------------------------------------------------- */
/* Stage 1.7 surface (plan §4.5) — RECOVERY-side helpers. The Stage 1.6
 * entry points above keep their exact behavior: the live writer can
 * still NEVER journal a recovered clip.                                     */

/* The frozen clip-id shape <32hex>-<8hex> (same gate the seed, pages and
 * append apply; exported so salvage validates scanned names before ever
 * pathing them). Returns 1 for a legal id, 0 otherwise. */
int vdog_catalog_id_ok(const char *clip_id);

/* <root><rel> — the ONE way a catalog-root-relative artifact path is
 * derived (recovery tree files, damaged archives, rebuild tmps). rel is
 * used verbatim (never a scanned name the caller has not validated with
 * vdog_catalog_id_ok). 0 on success, -1 if the derivation would not fit
 * the frozen path budget. */
int vdog_catalog_rel_path(const vdog_catalog_t *cat, const char *rel,
                          char *out, size_t cap);

/* Canonical journal lines (the SAME builders the live append uses,
 * exported for the rebuild stream): 0 on success (line sealed with its
 * CRC + one '\n'), -1 if the line would exceed VDOG_CATALOG_LINE_MAX. */
int vdog_catalog_build_reserve_line(uint64_t order, char *out, size_t cap);
int vdog_catalog_build_clip_line(const vdog_segment_final_t *f,
                                 uint8_t recovered, uint64_t total_bytes,
                                 char *out, size_t cap);

/* The shared full active-record.schema.json validator [H2-1] — the ONE
 * canonical active.json parser, used by the catalog seed AND salvage.
 * Streams the file in the 512 B window and checks: exactly the ten
 * required members, each once, in any order, no unknown members,
 * canonical compact integer notation, id shapes, capture_order <=
 * UINT53, label-charset strings with their byte spans recorded (never
 * buffered beyond the window), profile bounds, clock nullity pairing,
 * total <= VDOG_SEG_ACTIVE_MAX, then one optional '\n' and EOF.
 * ok==0 with rc==VDOG_OK means "structurally not a valid active record"
 * (refuse, never mutate). A card READ failure propagates as rc.        */
typedef struct {
    char     device_id[VDOG_SEG_ID_HEX_CHARS + 1u];
    char     boot_id[VDOG_SEG_ID_HEX_CHARS + 1u];
    char     clip_id[VDOG_SEG_ID_CHARS + 1u];
    uint64_t capture_order;
    uint64_t start_boot_us;
    uint16_t width, height, nominal_fps;
    /* [S1.7 R1-11] active-record.schema.json admits jpeg_quality over the
     * whole UINT53 range ("no numeric range" in the frozen schema), so the
     * accepted value is carried in full: a 32-bit field would silently
     * narrow a legal record and let a manifest state different bytes than
     * the active record it copies.                                          */
    uint64_t jpeg_quality;
    char     clock_source[8];            /* unknown|phone|sntp             */
    char     start_utc[VDOG_SEG_CLOCK_UTC_CHARS + 1u]; /* "" => null        */
    uint8_t  has_utc, has_uncertainty;
    uint64_t uncertainty_ms;             /* valid when has_uncertainty      */
    /* Validated label spans INSIDE the file (stream-copy sources [H2-2]):
     * byte offset of the first character after the opening quote + the
     * exact character count (1..the record ceiling).                       */
    uint64_t fw_off, fw_len;
    uint64_t hw_off, hw_len;
} vdog_active_info_t;
int vdog_catalog_validate_active_file(vdog_sd_t *sd,
                                      const vdog_catalog_t *cat,
                                      const char *clip_dir_name,
                                      const char *file_name,
                                      vdog_active_info_t *out,
                                      uint8_t *ok);

/* The lightweight committed-catalog health verdict for boot (plan §5.5):
 * one O(1)-RAM streaming pass over catalog.jsonl. NEVER mutates.
 * exists==0 => no journal at all (a rebuild trigger when clips exist).
 * damaged_lines counts trusted-but-unparseable / bad-CRC lines;
 * torn_tail flags a no-LF tail (SELF-HEALED by append — NOT damage [Q6]).
 * The order fields seed the reservation watermark even when damaged.    */
typedef struct {
    uint8_t  exists;
    uint8_t  torn_tail;
    uint64_t damaged_lines;
    uint64_t clip_lines;
    uint64_t reserve_lines;
    uint64_t max_order;
    uint8_t  have_order;
    uint8_t  scan_incomplete; /* budget/IO stopped the pass: fail CLOSED    */
} vdog_catalog_health_t;
int vdog_catalog_journal_health(vdog_catalog_t *cat,
                                vdog_catalog_health_t *out);

/* Is a clip line already committed for this exact clip_id? One bounded
 * streaming scan; used by the rebuild to skip proven rows. Returns
 * VDOG_OK with *found 0/1, or the card READ error. */
int vdog_catalog_clip_known(vdog_catalog_t *cat, const char *clip_id,
                            uint8_t *found);

/* Stage 1.7 [R1-4][R1-10][R1-12]: ONE bounded O(1)-RAM streaming pass over
 * ANY catalog-root line FILE — catalog.jsonl, a catalog.damaged-N.jsonl
 * archive, the leftover catalog.jsonl.old, or the rebuild tmp. `path` is the
 * absolute path the caller derived with vdog_catalog_rel_path; the ONE
 * canonical journal parser decides every line, so no second grammar exists.
 *
 * trusted==1 hands back the parsed record (reserve lines carry their order,
 * clip lines their projection); trusted==0 is a line that is NOT one of ours
 * (torn, over-long, bad CRC or unparseable) and carries NO claim. An absent
 * file is a clean answer with zero callbacks. `*stop` ends the pass early.
 * A card READ failure propagates as the return value; the callback's own
 * non-OK rc is primary. Salvage runs its whole journal census in ONE pass
 * with this — never one scan per clip [R1-12].                            */
typedef int (*vdog_catalog_line_fn)(void *arg, uint8_t trusted,
                                    uint8_t is_reserve, uint64_t order,
                                    const vdog_catalog_entry_t *entry,
                                    uint8_t *stop);
int vdog_catalog_scan_lines(vdog_sd_t *sd, const vdog_catalog_t *cat,
                            const char *path, vdog_catalog_line_fn cb,
                            void *arg);

/* Stage 1.8 [B3] (plan §6.3): the RESUMABLE sibling of the walk above, for a
 * caller that must consume a long journal in bounded pieces and be able to say
 * honestly that it reached the end. It opens the file ONCE and streams through
 * the SAME chunked reader and the SAME canonical cat_parse as
 * vdog_catalog_scan_lines, so the on-card format, the two line kinds and
 * vdog_catalog_line_fn are unchanged and no second grammar exists.
 *
 *   io_offset  in/out: where the walk starts (0 = the beginning) and, on every
 *              return, the byte immediately after the last COMPLETE line the
 *              callback actually took. Advancing only past a newline-terminated
 *              line is what makes a resume start at a line boundary and never
 *              mid-line; an untrusted line (bad CRC, unparseable, over-long)
 *              still advances it, because it was handed over and consumed;
 *              a callback that REFUSES a line (returns non-OK) parks the
 *              offset before it, so a caller whose own budget ran out never
 *              loses the row it never processed.
 *   max_lines  the budget: at most this many lines are consumed per call.
 *              0 is refused — a budget that cannot make progress is a
 *              livelock trap, not a bound.
 *   out_eof    REQUIRED. 1 when the walk reached EOF, 0 when it parked on its
 *              budget. The caller must ASK rather than infer it from the
 *              offset: only a walk that reports eof == 1 is evidence that
 *              "nothing older exists", and a bounded eviction pass is not
 *              allowed to delete on anything weaker [B3].
 *
 * Answers:
 *   VDOG_OK                     the walk finished its budget or the file. Read
 *                               *out_eof to learn which. A final line WITHOUT
 *                               its newline (a crash's residue) is NOT an
 *                               error and NOT damage: it is not consumed, so
 *                               *io_offset stays parked before it and the next
 *                               call sees the same residue — the 1.7 §5.5
 *                               "torn tail is not damage" rule, reused rather
 *                               than re-derived. eof is still 1 there, which
 *                               is what keeps a torn tail from livelocking a
 *                               pruner that needs a complete scan to delete.
 *   any other non-OK            a card error, or the callback's own verdict
 *                               (both primary, as in the sibling above), or
 *                               VDOG_ERR_INVALID_ARG.
 *
 * Refuses rather than wraps: an offset beyond the reader's 32-bit window is
 * VDOG_ERR_INVALID_ARG, never a silent modulo. */
int vdog_catalog_scan_lines_from(vdog_sd_t *sd, const vdog_catalog_t *cat,
                                 const char *path, uint64_t *io_offset,
                                 uint32_t max_lines, uint8_t *out_eof,
                                 vdog_catalog_line_fn cb, void *arg);

/* [R2-#7] The SAME walk with the card's billing handed back: *out_ops counts
 * every vdog_sd_* call this scan issued (open, each refill seek and read,
 * the offset seek, the close). It is written on every answer the walk can
 * give once the stream exists, so a parked walk prices its own partial work
 * honestly. out_ops may be NULL, which makes this identical in behaviour to
 * the face above; this file implements the walk exactly once and the face
 * above is a call into it, so the two can never disagree. */
int vdog_catalog_scan_lines_from_ops(vdog_sd_t *sd, const vdog_catalog_t *cat,
                                     const char *path, uint64_t *io_offset,
                                     uint32_t max_lines, uint8_t *out_eof,
                                     vdog_catalog_line_fn cb, void *arg,
                                     uint32_t *out_ops);

/* The manifest facts a proven clip declares (plan §4.1 deep verification
 * input; the SAME canonical matcher the pages use — one parser per
 * grammar). ok==0 + rc==VDOG_OK == "not a canonical manifest" (a miss is
 * a successful probe). When ok==1 every facts member is validated
 * against the frozen bounds; clip_id/expected_order (if !NULL) bind the
 * record to the caller's claim exactly like the page matcher.            */
typedef struct {
    uint64_t capture_order;
    uint64_t start_boot_us;
    uint64_t duration_us;
    uint64_t frame_count;
    uint64_t payload_bytes, index_bytes, total_bytes;
    char     payload_sha256[VDOG_SHA256_HEX_CHARS + 1u];
    char     index_sha256[VDOG_SHA256_HEX_CHARS + 1u];
    char     start_utc[VDOG_SEG_CLOCK_UTC_CHARS + 1u]; /* "" => null        */
    char     clock_source[8];
    uint8_t  has_utc, has_uncertainty;
    uint64_t uncertainty_ms;
    uint16_t width, height, nominal_fps;
    /* [S1.7 R1-11] carried in full: manifest.schema.json admits jpeg_quality
     * across the whole UINT53 range, so a proven manifest's claim must never
     * be narrowed on its way to a comparison or a re-emitted row.          */
    uint64_t jpeg_quality;
    uint8_t  recovered;      /* 1 ONLY for close_reason=="recovery" [B1-4] */
    uint8_t  close_recovery;
    char     close_reason[24]; /* the matched spelling (rebuild re-emits it) */
} vdog_manifest_facts_t;
int vdog_catalog_manifest_probe(vdog_sd_t *sd, const vdog_catalog_t *cat,
                                const char *clip_id,
                                vdog_manifest_facts_t *out, uint8_t *ok);


/* The frozen close_reason spelling shared with the finalizer (NULL for a
 * reason outside the published enum, "recovery" included). */
const char *vdog_catalog_close_reason_name(vdog_seg_close_reason_t r);

/* Durable capture_order reservation — inject as
 * vdog_segment_config_t.reserve_order (ctx = the vdog_catalog_t*).
 * Appends + syncs the reserve line BEFORE returning the order, so a
 * crash after the reserve leaves a gap, never a reuse (firmware.md:101-
 * 104). Re-seeds first when init never scanned. */
int vdog_catalog_reserve_order(void *ctx, uint64_t *out_order);

/* Append the clip's journal line AFTER its manifest is published
 * (finalizer step 6; the order is part of the crash contract). [B6]:
 * write/sync failure truncates back to the pre-append size (and ONLY then
 * — [R1-2] a failed size probe before any mutation truncates NOTHING, the
 * journal keeps every byte); a prior crash's torn tail (last byte not
 * '\n') is DISCARDED by truncating back to the last '\n' boundary BEFORE
 * the append, so [R1-4] a torn fragment can never be healed into a second
 * valid copy of a record; a clip line already committed for this clip_id
 * is absorbed (whole-job retry never duplicates a line). total_bytes MUST
 * be payload_bytes + index_bytes (overflow-checked [B4]). */
int vdog_catalog_append(vdog_sd_t *sd, vdog_catalog_t *cat,
                        const vdog_segment_final_t *final,
                        uint64_t total_bytes);

/* Stage 1.7 [B1-3]: the recovered counterpart of vdog_catalog_append —
 * the ONLY way a "recovered":true / "close_reason":"recovery" clip line
 * reaches the journal. Requires final->recovered == 1 AND
 * final->close_reason == VDOG_SEG_CLOSE_RECOVERY (anything else refuses
 * VDOG_ERR_INVALID_ARG with zero I/O); same dedupe/truncate-back/
 * torn-line semantics as the live append. */
int vdog_catalog_append_recovered(vdog_sd_t *sd, vdog_catalog_t *cat,
                                  const vdog_segment_final_t *final,
                                  uint64_t total_bytes);

/* [R13-1] The ceiling on the backward torn-tail heal: cat_last_nl_boundary
 * reads the ledger backward in VDOG_CATALOG_CHUNK windows until it meets a
 * terminator and REFUSES (VDOG_ERR_CAT_SCAN_INCOMPLETE, zero mutations)
 * rather than read further than this. It is public because the recovery pass
 * prices the walk and decides between healing and reconciling with it.     */
#define VDOG_CATALOG_TAIL_SCAN_MAX 65536ull

/* [R13-2] The cheap answer to "does the ledger end on a terminator?" — one
 * open, one size, one one-byte read, one close, no walk and no mutation. A
 * caller bills its FOUR driver calls (the salvage pass bills them at
 * SAL_TAIL_PROBE_COST) BEFORE asking, and bills the whole-ledger backward
 * walk — the ledger's real bytes plus one window — only when the answer is
 * 0. An absent or empty ledger answers terminated: there is no tail to heal.
 * An inconclusive probe (a short read) is VDOG_ERR_DRIVER, never "terminated".
 */
int vdog_catalog_journal_tail_ok(vdog_sd_t *sd, vdog_catalog_t *cat,
                                 uint8_t *out_terminated);

/* [R13-1] Heal an unterminated journal tail NOW, under the same bounded
 * backward walk (VDOG_CATALOG_TAIL_SCAN_MAX) and the same fail-closed rules an
 * append applies to itself. out_healed is 1 ONLY when a truncation committed,
 * and that fact is recorded on the instance (vdog_catalog_t.tail_healed), so
 * a later report can state a repair that happened. An absent ledger or an
 * already-terminated tail answers 0 with zero mutations, and a tail the bound
 * will not certify answers VDOG_ERR_CAT_SCAN_INCOMPLETE with the ledger
 * untouched — which is the recovery pass's cue to reconcile the journal from
 * ground truth instead of publishing a clip whose row it then cannot write.
 * A caller must pay for the walk (the whole ledger read) before calling: it
 * is bounded, not free.                                                     */
int vdog_catalog_journal_heal(vdog_sd_t *sd, vdog_catalog_t *cat,
                              uint8_t *out_healed);

/* [R2-3] The raw-line counterpart of the two appends above, for a line the
 * caller already built and SEALED (canonical text ending in '\n', no NUL
 * inside, size within the line ceiling): the SAME checked torn-tail +
 * write + truncate-back semantics, never a bare seek-to-EOF that could
 * glue a record under a previous crash's unterminated fragment. Refuses
 * VDOG_ERR_INVALID_ARG with zero I/O on an unsealed or overlong line.   */
int vdog_catalog_append_line(vdog_sd_t *sd, vdog_catalog_t *cat,
                             const char *line, size_t len);

/* One bounded, COMPLETENESS-proven page [H2][H3][Q2a][R1-3]: every row
 * requires the canonical manifest (identity-matched to the journal line)
 * AND both media files at the declared sizes. limit 0 or >
 * VDOG_CATALOG_PAGE_MAX, or cap < limit, refuse with
 * VDOG_ERR_INVALID_ARG before any I/O; a cursor whose syntax is not a
 * clip_id refuses the same way BEFORE any I/O; a well-formed cursor no
 * longer found in the journal answers VDOG_ERR_CAT_CURSOR_EXPIRED. */
int vdog_catalog_page(vdog_sd_t *sd, vdog_catalog_t *cat,
                      const vdog_catalog_cursor_t *after, uint32_t limit,
                      vdog_catalog_entry_t *entries, uint32_t cap,
                      vdog_catalog_page_info_t *out);

/* Convenience for the §9.2 gate + tests: the exact journal path. */
int vdog_catalog_journal_path(const vdog_catalog_t *cat, char *out,
                              size_t cap);

/* The ONE canonical clip directory this catalog reads
 * (<root>clips/<clip_id>/, no trailing separator). [R1-8] The finalizer
 * validates a publication against THIS builder before it touches the disk:
 * a record naming any sibling directory could never be read back by a
 * page, so it refuses with VDOG_ERR_INVALID_ARG and zero driver calls.
 * 0 on success, -1 when the derivation would not fit cap. */
int vdog_catalog_clip_dir_path(const vdog_catalog_t *cat, const char *clip_id,
                               char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_CATALOG_H */
