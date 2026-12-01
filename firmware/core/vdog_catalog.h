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
#define VDOG_ERR_CAT_SCAN_INCOMPLETE (-114) /* [R2-3] the active.json seed
                                              * scan ran out of budget before
                                              * EOF, so it proves NOTHING and
                                              * seeding refuses rather than
                                              * committing a cursor that could
                                              * reissue a live order         */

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
