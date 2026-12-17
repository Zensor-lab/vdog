/*
 * vdog portable core — Stage 1.7 boot salvage (docs/plans/1.7-assignment.md
 * v2 §3-§6). ONE bounded, resumable pass at boot, before the card is mounted
 * for business: replay the tombstones, classify every clip directory,
 * VERIFY (not trust) any partial writer output against the media grammar,
 * publish proven prefixes through the SHARED finalizer pipeline, quarantine
 * the unprovable behind a CRC tombstone + ONE atomic directory rename,
 * rebuild a damaged catalog from ground truth, and only then decide the
 * mount.
 *
 * The live-writer contract is untouched: nothing here ever opens a writer,
 * and vdog_publish_clip / vdog_catalog_append still refuse recovered
 * records. vdog_publish_recovered_clip + vdog_catalog_append_recovered are
 * the ONLY producers of "recovered":true records, and this module is the
 * ONLY caller of both.
 *
 * HARD RULES (plan Q5 + the Round-2 findings, non-negotiable):
 *  - every recovered clip pays a FULL verification: streaming SHA-256 of
 *    both files, every index line's CRC32 over its declared payload slice,
 *    the index chain (seq/offset/size/t_us), and the MJPEG marker chain
 *    (SOI ... SOF ... SOS ... EOI exactly at the slice end, FF00-stuffed
 *    scan data, legal RST0..RST7) with the SOF dimensions bound to the
 *    record's own profile [R1-6];
 *  - a damaged TAIL cuts the prefix at the last fully verified frame — the
 *    frames already proven are kept, truncated into existence and published
 *    [R1-1]. Truncation is issued on *.part paths ONLY, never on a final;
 *  - a HEALTHY boot performs ZERO media-file reads: media bytes are opened
 *    only for a directory that still carries active.json or a .part file,
 *    and the journal is censused in ONE pass, never once per clip [R1-12];
 *  - quarantine is tombstone-first at <root>tombstones/<clip_id>.json, then
 *    ONE directory rename into <root>quarantine/<clip_id>/, then the CRC
 *    sidecar, then the tombstone [R1-2] — a crash at any of those boundaries
 *    converges on the next boot's replay;
 *  - an incomplete scan NEVER replaces the catalog and NEVER allows the
 *    mount: the pass answers VDOG_ERR_SALVAGE_BUDGET with resumed=1 and
 *    advances on the next call [R1-5].
 */
#ifndef VDOG_SALVAGE_H_
#define VDOG_SALVAGE_H_

#include <stdbool.h>
#include <stdint.h>

#include "vdog_catalog.h"
#include "vdog_hash.h"
#include "vdog_sd.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------- */
/* Errors — disjoint verified block: -120..-129 in use, -130..-139
 * reserved for later stages (used ranges end at -119).                    */
#define VDOG_ERR_SALVAGE_BASE            (-120)
#define VDOG_ERR_SALVAGE_BUDGET          (-120) /* byte/pass ceiling hit      */
#define VDOG_ERR_SALVAGE_NO_PREFIX       (-121) /* scan could not complete    */
#define VDOG_ERR_SALVAGE_BAD_HEADER      (-122) /* SOI/marker grammar failed  */
#define VDOG_ERR_SALVAGE_FRAME           (-123) /* frame CRC/EOI failed       */
#define VDOG_ERR_SALVAGE_INDEX           (-124) /* index chain failed         */
#define VDOG_ERR_SALVAGE_QUARANTINE_FULL (-125) /* > _MAX unprovable clips    */
#define VDOG_ERR_SALVAGE_NO_SPACE        (-126) /* pre-flight headroom failed */
#define VDOG_ERR_SALVAGE_PUBLISH         (-127) /* publish step failed        */
#define VDOG_ERR_SALVAGE_JOURNAL         (-128) /* rebuild could not complete */
#define VDOG_ERR_SALVAGE_NOT_READY       (-129) /* sd state refuses salvage   */
#define VDOG_ERR_SALVAGE_DEFER_FULL      (-130) /* [R5-4] owed fixation,    */
                                       /* queue full: NOT quarantine */

/* Every unprovable clip is archived under <root>quarantine/<clip_id>/ and
 * every destructive intent is recorded at <root>tombstones/<clip_id>.json
 * (plan §3 Q1/Q2 RATIFIED, verbatim). The bound keeps one boot's mutations
 * bounded: it is counted against the entries ALREADY ON THE CARD, so the cap
 * holds across boots, not merely within one pass [R1-2].                   */
#define VDOG_SALVAGE_QUARANTINE_MAX 32u
#define VDOG_SALVAGE_CANDIDATE_MAX  64u

/* The report artifact stays in the recovery tree; the quarantine and the
 * tombstone tree are the plan-ratified siblings (plan §3). */
#define VDOG_SALVAGE_DIR_REL          "recovery"
#define VDOG_SALVAGE_QUAR_REL         "quarantine"
#define VDOG_SALVAGE_TOMB_REL         "tombstones"

/* [R12-2] This build HAS the rotation's fold CHECKPOINT: a parking fold
 * that was already PAID in this rotation answers from the checkpoint
 * instead of re-reading the archive. The battery reads the checkpoint
 * through this macro, so the same case still measures the OBSERVABLE
 * behaviour (the completed replacement survives an equal grant) against a
 * baseline that predates the fields.                                       */
#define VDOG_SALVAGE_FOLD_CKPT 1
#define VDOG_SALVAGE_SIDECAR_SUFFIX   ".json"
#define VDOG_SALVAGE_TOMB_SUFFIX      ".json"
#define VDOG_SALVAGE_TOMB_TMP_SUFFIX  ".json.tmp"
#define VDOG_SALVAGE_REPORT_NAME      "report.json"
#define VDOG_SALVAGE_REPORT_TMP       "report.json.tmp"

/* The frozen quarantine reason vocabulary (plan §3 sidecar grammar). */
#define VDOG_SALVAGE_R_AMBIGUOUS      "ambiguous-names"
#define VDOG_SALVAGE_R_NO_INFO        "no-manifest-no-active"
#define VDOG_SALVAGE_R_FINAL_BAD      "final-inconsistent"
#define VDOG_SALVAGE_R_PROFILE        "profile-disagree"
#define VDOG_SALVAGE_R_DIMENSIONS     "dimensions-disagree"
#define VDOG_SALVAGE_R_ZERO_FRAME     "zero-frame-final"
#define VDOG_SALVAGE_R_MANIFEST_FOREIGN "manifest-foreign"
/* The two tombstone intents: "pruned" is Stage 1.8's and MUST be replayed
 * here; "quarantined" is this stage's and carries the reason in "detail".  */
#define VDOG_SALVAGE_R_PRUNED         "pruned"
#define VDOG_SALVAGE_R_QUARANTINED    "quarantined"
#define VDOG_SALVAGE_REASON_CHARS     24u

typedef enum {
    VDOG_SALVAGE_VERDICT_CLEAN = 0,        /* nothing to do / nothing found  */
    VDOG_SALVAGE_VERDICT_RECOVERED = 1,    /* >= 1 clip published/quarantined */
    VDOG_SALVAGE_VERDICT_UNRECOVERABLE = 2,/* partials existed, none provable */
    VDOG_SALVAGE_VERDICT_STORAGE_FAULT = 3 /* card IO: no autoformat, ever    */
} vdog_salvage_verdict_t;

typedef struct {
    /* Required: the SAME storage-root prefix vdog_catalog_init takes (the
     * one the boot config used). Must end with '/' and keep every derived
     * path inside VDOG_SD_PATH_MAX.                                         */
    const char *storage_prefix;
    uint64_t    budget_bytes;   /* 0 => default: PAYLOAD_MAX + INDEX_MAX    */
    uint8_t     verify_hash;    /* MUST be 1 (plan Q5 forces full SHA-256)  */
    uint32_t    max_candidates; /* 0 => VDOG_SALVAGE_CANDIDATE_MAX          */
    uint8_t     dry_run;        /* 1: classify + count ONLY, zero mutations */
} vdog_salvage_cfg_t;

void vdog_salvage_cfg_default(vdog_salvage_cfg_t *cfg);

typedef struct {
    char     clip_id[VDOG_SEG_ID_CHARS + 1u]; /* validated dir name          */
    uint8_t  has_active;     /* active.json present                          */
    uint8_t  active_ok;      /* ... and passes the shared full validator     */
    uint8_t  has_manifest;   /* manifest.json present                        */
    uint8_t  manifest_ok;    /* ... and the canonical matcher proves it      */
    uint8_t  has_parts;      /* video.mjpg.part / frames.jsonl.part          */
    uint8_t  has_finals;     /* video.mjpg AND frames.jsonl present          */
    uint8_t  media_ok;       /* full scan-CRC-SHA-grammar verification passed*/
    /* [R1-9] the declared finals are actually ON the card as files at the
     * manifest's exact sizes (0 = not proven, 1 = proven, 2 = proven absent/
     * short: an unprovable clip that must never be journalled).            */
    uint8_t  media_proof;
    uint64_t capture_order;  /* from the trusted source actually checked     */
    uint64_t scanned_bytes;  /* media bytes read by verification (0 = none)  */
    uint64_t payload_bytes;  /* proven values (valid when media_ok)          */
    uint64_t index_bytes;
    uint64_t frame_count;
    uint8_t  published;      /* recovered publication completed              */
    uint8_t  preserved;      /* a complete clip kept verbatim (row ensured)  */
    uint8_t  quarantined;    /* archived under <root>quarantine/             */
    uint8_t  truncated;      /* [R1-1] .part file(s) cut to the kept prefix  */
    uint8_t  disposed;       /* writer residue removed (no clip published)   */
    char     reason[VDOG_SALVAGE_REASON_CHARS]; /* disposition/quarantine     */
    int      first_error;    /* first non-OK rc touching THIS candidate      */
} vdog_salvage_candidate_t;

typedef struct {
    vdog_salvage_verdict_t verdict;
    int      first_error;        /* first non-OK rc of the whole pass        */
    uint8_t  mount_allowed;      /* vdog_sd_mount() is lawful right now      */
    uint8_t  needs_format;       /* ONLY advisory: the operator decides      */
    uint8_t  catalog_rebuilt;    /* ground-truth journal rebuild ran         */
    uint8_t  journal_exists;
    uint8_t  journal_damaged;    /* damaged lines existed (archived)         */
    uint8_t  torn_tail_healed;   /* a no-LF tail will self-heal on append    */
    uint8_t  resumed;            /* [R1-5] a bounded call stopped early      */
    uint32_t dirs_scanned;       /* dirs under clips/ (id-shape or not)      */
    uint32_t dirs_seen;          /* entries the clips/ pass actually saw     */
    uint32_t junk_dirs;          /* names outside the clip-id grammar        */
    uint32_t clips_published;    /* already-complete clip dirs seen          */
    uint32_t candidates_total;   /* dirs with partial writer output          */
    uint32_t clips_recovered;    /* recovered + published this pass          */
    uint32_t clips_quarantined;  /* archived this pass                       */
    uint32_t tombstones_replayed;/* tombstones converged (either intent)     */
    uint32_t tombstones_bad;     /* malformed tombstones deleted + counted   */
    uint32_t quarantine_full;    /* [R1-2] cap refusals against on-card dirs */
    uint32_t media_truncations;  /* [R1-1] .part truncations issued          */
    uint32_t journal_archived;   /* damaged journals rotated to .damaged-N   */
    uint64_t bytes_scanned;      /* media bytes read (ALWAYS 0 when CLEAN)   */
    uint64_t budget_bytes;       /* the effective budget                     */
    uint8_t  budget_hit;         /* the pass stopped on budget (retry later) */
    uint32_t n_candidates;       /* entries filled in candidate[]            */
    vdog_salvage_candidate_t
        candidate[VDOG_SALVAGE_CANDIDATE_MAX];
} vdog_salvage_report_t;

/* ---------------------------------------------------------------------- */
/* [R1-5] Caller-owned resumable session. A boot pass is bounded by
 * cfg->budget_bytes PER CALL: when it runs out the pass is NOT abandoned —
 * the session keeps its phase and cursor, the caller re-invokes
 * vdog_salvage_boot() with the same session and report until it returns
 * VDOG_OK. Until then report->resumed == 1, report->budget_hit == 1 and
 * report->mount_allowed == 0: an incomplete scan NEVER replaces the catalog
 * and NEVER lets the card be mounted for business.                        */
typedef struct {
    vdog_sd_t *sd;                   /* the card this session owns           */
    vdog_catalog_t *cat;             /* the catalog it reconciles            */
    const vdog_salvage_report_t *rep;/* the report it fills (identity gate)  */
    const char *prefix;              /* cfg->storage_prefix at start         */
    uint32_t phase;                  /* SAL_PH_* (private numbering)         */
    uint32_t cursor;                 /* next clips/ entry to classify        */
    char cursor_key[VDOG_SD_NAME_MAX]; /* [R2-4] last clips/ entry COMPLETED */
    uint8_t have_key;                /* cursor_key names a real entry        */
    char tomb_key[VDOG_SD_NAME_MAX]; /* [R2-6] last tombstones/ entry seen   */
    uint8_t tomb_have;               /* tomb_key names a real entry          */
    /* [R3-5] fixations DEFERRED by a stale-row conflict: revisited after
     * the ground-truth rebuild commits, so recovery completes within the
     * SAME boot. defer_row names the report row already filled in.         */
#define SAL_DEFER_MAX 4u
    char defer_id[SAL_DEFER_MAX][VDOG_SD_NAME_MAX];
    uint8_t defer_row[SAL_DEFER_MAX];  /* index into report->candidate[]     */
    uint8_t n_defer;
    uint8_t defer_failed; /* [R4-4] a fixation could not be queued:    *
                           * the mount stays refused until it can.     */
    uint8_t rebuilt_ever; /* [R5-2] a truthful journal committed AT SOME
                           * POINT of this pass: the FINISH report of a
                           * later resumed call must still say so.        */
    uint8_t rb_active;    /* [R6-2] a rebuild .tmp is IN FLIGHT: a byte-
                           * budget stop keeps it (with the cursor below)
                           * instead of discarding progress; a FRESH boot
                           * always discards the orphan.                   */
    uint64_t rb_order;    /* [R6-2] last row emitted into .tmp            */
    char     rb_id[VDOG_SD_NAME_MAX];
    uint8_t  rb_haveman;  /* [R6-2] manifest watermark state of .tmp      */
    uint64_t rb_maxman;
    uint8_t  rb_pend_have; /* [R15-2] a selected candidate is IN FLIGHT: its
                            * row is neither in .tmp nor skipped, and the
                            * grant already PAID to select it, so a resume
                            * continues THAT candidate instead of paying to
                            * find it again                                  */
    uint64_t rb_pend_order;
    char     rb_pend_id[VDOG_SD_NAME_MAX];
    /* [R16-1] What the seal owes the card. A pass whose replay the torn tail
     * interrupted has visited only SOME intents, and an intent whose clip
     * directory is already gone is no clip scan's business at all — so the
     * rebuild walks the tombstone tree ITSELF before it seals the watermark
     * line, and parks that walk like every other one: an equal grant
     * continues it instead of re-buying the listing.                      */
    uint8_t  rb_rows_done;/* [R16-1] every row is durable in .tmp: a resume
                           * goes straight to the fold and the seal, never
                           * through a second whole listing pass            */
    uint8_t  rb_tomb_state; /* [R16-1] 0 = fold not started, 1 = walking
                             * from rb_tomb_key, 2 = THIS rebuild has seen
                             * the whole tree                               */
    uint8_t  rb_tomb_have;/* [R16-1] rb_tomb_order is a real order         */
    uint64_t rb_tomb_order; /* [R16-1] max capture_order over every
                             * outstanding tombstone walked so far         */
    char     rb_tomb_key[VDOG_SD_NAME_MAX]; /* parked fold position        */
    /* [R17-2] the page that walk was handed, and the entry in it it could
     * not finish. A grant that stops inside ONE intent's read must come back
     * to that entry: without this the retry re-lists the whole tree (a
     * 546-name tombstone directory made every equal grant spend itself on the
     * listing and the seal never arrived). The identity is the parked cursor
     * — the SAME convention the sweep's cached page uses (sweep_rk) — so a
     * page the walk cannot prove is its own is listed again, never trusted.
     * Cleared with the .tmp, with the cursor, and when a foreign session
     * takes the shared scan buffers.                                       */
    uint8_t  rb_tomb_pg_ok; /* 1 = g_ents[0..rb_tomb_pg_n) is THIS page      */
    uint32_t rb_tomb_pg_n;  /* entries that page delivered                   */
    uint32_t rb_tomb_pg_total; /* window total its listing reported          */
    uint32_t rb_tomb_pg_i;  /* the entry the paused grant could NOT finish   */
    uint8_t  rb_tomb_pg_rk_ok; /* 1 = rb_tomb_pg_rk is the cursor that page
                                * was delivered against                     */
    char     rb_tomb_pg_rk[VDOG_SD_NAME_MAX]; /* parked delivery cursor      */
    uint8_t  pg_open;     /* [R6-7] open dir cursor for sweep paging      */
    vdog_sd_dir_t pg_d;
    char     pg_dir[VDOG_SD_PATH_MAX];
    char     pg_key[VDOG_SD_NAME_MAX];
    uint32_t pg_total;    /* [R6-7] entries counted from the head         */
    uint32_t pg_after;    /* [R6-7] entries past the cursor key           */
    /* [R9-1] a listing that stops BELOW a full page parks the caller's
     * ORIGINAL cursor key (not the last name the driver read) plus the
     * buffered entry count, so the retry with the same key continues the
     * parked handle at the driver position and FILLS g_ents onward from
     * pg_kept — no prefix re-walk, no skipped entries. 0/"" when the park
     * is a DELIVERED page (then pg_key is the last PROCESSED name).      */
    uint32_t pg_kept;     /* [R9-1] g_ents slots already filled            */
    uint8_t  pg_inpage;   /* [R9-1] 1 = partial-page park (in progress)    */
    /* [R9-#2] the registry generation this cursor was parked AT. A parked
     * handle is mine ONLY while the release ledger still names it at THIS
     * number: a foreign release bumps the cell, and I discover that myself
     * at my next look (sal_park_self_check) instead of being written to by
     * a session that has no right to my storage - and may not even exist
     * any more. Bytes I own, cleared by me, never by the holder of the
     * cell.                                                                */
    uint32_t pg_gen;      /* [R9-#2] sweep-page listing's token            */
    uint8_t  jprobe_left; /* [R6-7] targeted census probes left this pass */
    uint8_t  rb_ready;    /* [R7-1] .tmp COMPLETE+synced: only the swap
                           * remains; a retry skips ALL append work        */
    uint8_t  sel_have;    /* [R7-2] the selection scan PAUSED mid-tree:
                           * position and batch below are live             */
    uint32_t sel_skip;    /* [R7-2] page offset when the scan paused       */
    uint32_t sel_k;       /* [R7-2] batch entries held in g_sel            */
    uint32_t sel_i;       /* [R7-2] entry index inside the paused page     */
    /* [R9-2] the LISTING cursor and the SELECTION cursor are SEPARATE:
     * sel_pg_ok says g_ents still holds the FULLY LISTED page the paused
     * selection cursor (sel_i) walks. A later, smaller grant that stops
     * in a LISTING phase can then never reset sel_i — the cached page is
     * reused, entries already selected are never selected twice, and the
     * batch in g_sel stays exactly one entry per chosen clip.            */
    uint8_t  sel_pg_ok;   /* 1 = g_ents holds the fully listed page        */
    uint32_t sel_pg_n;    /* entries in that cached page                   */
    uint32_t sel_pg_total;/* window total reported by its listing          */
    uint32_t sel_k0;      /* [R9-2] batch size when THIS page's scan began:
                           * picks after it belong to a page that died and
                           * roll back on a forced re-listing              */
    /* [R8-3] the rebuild SELECTION listing parks across budget stops:
     * the open handle AND the exact enumeration position survive, so
     * equal grants advance strictly forward instead of restarting the
     * same directory listing at entry zero.                              */
    uint8_t  rp_open;     /* a selection listing is PAUSED below          */
    vdog_sd_dir_t rp_d;
    char     rp_dir[VDOG_SD_PATH_MAX];
    uint32_t rp_skip;     /* the listing's skip window when it paused      */
    uint32_t rp_seen;     /* raw entries already consumed in this window   */
    uint32_t rp_kept;     /* ents[] slots already filled                    */
    uint32_t rp_total;    /* running total for the caller                   */
    uint32_t rp_gen;      /* [R9-#2] the selection listing's registry token
                           * (the same rule pg_gen carries)                 */
    /* [R8-1] the journal probe is RESUMABLE: each paid phase records its
     * completion; until probe_done stands, every resume re-enters the
     * probe so a first-call BUDGET stop can never skip the archive scan,
     * the residue check or the rebuild obligation they discovered.       */
    uint8_t  probe_done;
    uint8_t  jp_fold;     /* live-journal watermark fold paid              */
    uint8_t  jp_suspect;  /* [R8-1] that fold saw a claim-less line        */
    uint8_t  jp_health;   /* journal health scan paid                      */
    uint8_t  jp_damaged;  /* [R8-1] health facts persist for replay        */
    uint8_t  jp_torn;     /*     onto every resumed call's fresh report    */
    uint8_t  jp_res_i;    /* next residue slot (0..4)                      */
    uint8_t  jp_arch_i;   /* next archive slot (0..10)                     */
    uint64_t journal_bytes_saved; /* [R8-7] the size persists: a RESUMED
                                   * pass still charges real journal bytes */
    uint8_t  jsize_valid; /* [R9-6] the saved size is TRUSTWORTHY: every
                           * mutation of the journal (append, truncate,
                           * swap-commit, health-heal) clears it, and the
                           * next scan re-stats and bills the REAL bytes */
    uint8_t  rb_rotated;  /* [R8-8] this swap already paid sal_rotate(): a
                           * failed final rename retries the rename ONLY   */

    uint8_t  rb_chain_i;  /* [R8-8] sal_rotate shift-loop resume: the slot
                           * whose rename last failed (8..0), 255 = the
                           * chain completed and only the idempotent
                           * journal move stands                          */
    uint8_t  rb_parked;   /* [R11-1] the slot-9 PARKING step of THIS
                           * rotation has run: a resume continues the
                           * SHIFT LOOP ONLY. Resuming on rb_chain_i
                           * alone re-entered the park after a mid-shift
                           * failure and moved the archive the loop had
                           * just shifted into slot 9 out to .old, where
                           * the post-commit sweep deletes it.            */
    /* [R12-2] the parking FOLDS' progress, checkpointed. Deciding how to
     * park slot 9 folds the durable watermark out of up to three files
     * (slot 9, the existing park, the backup), each billed at its real
     * size + one window. Without this, a grant that stops in fold 2
     * re-paid folds 0..1 on every call and equal grants livelocked: the
     * pass could never get past the folds it had already bought. Bit i of
     * rb_fold_have says fold i found an order; rb_fold_stage is how many
     * folds have been PAID in this rotation (0..3). Cleared before the
     * first rename of the block (the files are about to move) and when the
     * rotation completes or is discarded.                                 */
    uint64_t rb_fold_order[3];
    uint8_t  rb_fold_stage;
    uint8_t  rb_fold_have;  /* bit 0 = slot 9, 1 = park, 2 = backup          */
    uint8_t  pg_past;     /* [R8-3] key already passed at the park point   */
    uint8_t  pg_mode;     /* [R8-3] which sweep owns the park (token)      */
    uint32_t sweep_ei;    /* [R7-5] entry index inside the paused sweep    */
    char     sweep_rk[VDOG_SD_NAME_MAX]; /* the page key sweep_ei belongs to */
    uint8_t  sweep_rk_valid;             /* the pair above is a REAL pause  */
    uint8_t  sweep_rk_act;               /* the acting mode of that pause   */
    uint8_t  sw_pg_valid; /* [R9-2] g_ents still holds the delivered page
                           * the paused sweep entry cursor walks: an entry
                           * resume runs NO listing at all                 */
    uint32_t sw_pg_n;     /* entries in that cached page                   */
    uint32_t sw_pg_total; /* window total its listing reported             */
    uint32_t census_n;    /* [R7-7] census rows: PERSIST across resumed
                           * calls; zeroed at init and by every journal
                           * mutation, so it can never answer stale        */
    uint8_t  census_valid;    /* [R7-7] the persisted census is a real scan */
    uint8_t  census_overflow; /* [R7-7] table-overflow latch, persisted too */
    uint8_t journal_state; /* [R5-2] 0 unknown, 1 exists, 2 absent: the
                            * journal-exists FACT must survive a phase
                            * resume (the probe lives in an earlier phase
                            * than the rows scan that consumes it).        */
    uint8_t swap_done;    /* [R5-2] the replacement journal COMMITTED: *
                           * the owed fixations drain without ever     *
                           * re-spending a rebuild attempt.            */
    uint8_t defer_cursor; /* [R5-2] next queued fixation to attempt    */
    /* [R3-2] verifier checkpoint of the candidate that last met the byte
     * budget: the last VERIFIED frame boundary, so repeated equal grants
     * advance instead of restarting the same reads from byte 0. Keyed by
     * the payload path; the skip-to-boundary re-read is free of charge.    */
    char     vf_key[VDOG_SD_PATH_MAX];
    uint8_t  vf_active;
    uint64_t vf_frames, vf_payload, vf_index, vf_last_t;
    vdog_sha256_t vf_psha, vf_xsha;
    /* [R5-3] MID-FRAME checkpoint: a legal frame LARGER than one grant
     * advances strictly across equal-grant calls instead of restarting
     * the same frame from byte 0 forever. Valid only while vf_inframe;
     * the blob holds an opaque sal_jpg_t (size pinned by the core).   */
    uint8_t  vf_inframe;
    uint32_t vf_off;        /* payload bytes of the open frame proven   */
    vdog_crc32_t vf_crc;    /* running frame CRC at vf_off              */
    vdog_sha256_t vf_pmid;  /* payload digest after vf_off bytes        */
    vdog_sha256_t vf_pstart;/* payload digest at the frame's first byte */
    uint64_t vf_jpg_state[4];
    uint32_t enum_n;                 /* entries remembered from the listing  */
    uint32_t enum_total;             /* entries the listing actually saw     */
    uint32_t tomb_rounds;            /* bounded replay rounds this session   */
    uint32_t reconcile_left;         /* rebuild attempts still allowed       */
    uint64_t watermark;              /* max capture_order harvested so far   */
    uint64_t budget_left;            /* bytes left in THIS call              */
    uint8_t  started;                /* phase 0 has run (report is live)     */
    uint8_t  have_listing;           /* the clips/ listing is cached         */
    uint8_t  enumerated;             /* the clips/ pass saw EVERY entry      */
    uint8_t  have_order;             /* the watermark has a real claim       */
    uint8_t  need_reconcile;         /* a rebuild is required before mount   */
    /* [R13-1] Set when the LEDGER ITSELF refused the bounded torn-tail heal
     * (its unterminated tail is past VDOG_CATALOG_TAIL_SCAN_MAX, so no
     * append could certify a boundary). The pass then replaces the ledger
     * through the ordinary reconcile path and — because a candidate can be
     * stopped BEFORE its publication by that refusal — re-sweeps the action
     * phase ONCE so a paused candidate still publishes on the truthful
     * ledger instead of stranding. Cleared by that re-sweep.               */
    uint8_t  tail_reconcile;
    /* [R14-1] The phase the ledger refusal INTERRUPTED (recorded by
     * sal_tail_pause before it rewinds to RECONCILE). A refusal during the
     * TOMBSTONE REPLAY owns unfinished intents — a pruned directory still
     * standing, a quarantine move still owed, a capture_order whose
     * reservation never committed — so the reconcile branch resumes THIS
     * phase and lets replay finish BEFORE the mount is allowed. Re-sweeping
     * ACT alone there let a clip the card had pruned come back in the
     * rebuilt catalog. Fresh passes start it at the tombstone replay.      */
    uint8_t  resume_phase;
    /* [R14-3] "This PASS healed a torn tail." Set when a heal this pass
     * performed COMMITTED, and kept across that pass's own budget resumes;
     * cleared when a fresh pass starts. report.torn_tail_healed comes from
     * THIS and never from the catalog's sticky record alone: vdog_catalog_t
     * remembers every heal it ever committed, so a direct
     * vdog_catalog_journal_heal() by an earlier caller used to make every
     * later boot report a repair it had not performed. [R15-4] It is set ONLY
     * across a catalog call THIS pass made (sal_heal_before/sal_heal_note
     * bracket every journal write of the pass, and the heal
     * sal_journal_torn_prepay performs sets it directly), so a pass that
     * paused while an unrelated caller healed the ledger still reports 0: the
     * card got better, the pass did not do it.                             */
    uint8_t  pass_healed;
    uint8_t  busy;                   /* one pass at a time (re-entrance)     */
    uint8_t  dry_run;                /* the cfg->dry_run this session runs   */
} vdog_salvage_t;

/* Zeroes the session; call before the first vdog_salvage_boot(). */
void vdog_salvage_init(vdog_salvage_t *sal);

/* THE boot entry (plan §5). sd must be READY (first mount) or QUALIFIED
 * (a resumed call after an earlier phase). Phases: tombstone replay ->
 * enumerate+classify -> reconcile (if required) -> quarantine/publish ->
 * report -> mount decision. NEVER formats, NEVER touches a directory whose
 * name it has not validated, and a HEALTHY pass reads ZERO media bytes.
 * Returns VDOG_OK when the pass COMPLETED (see report->verdict),
 * VDOG_ERR_SALVAGE_BUDGET when the caller must call again with the SAME
 * session and report, or the primary card/argument error.                */
int vdog_salvage_boot(vdog_salvage_t *sal, vdog_sd_t *sd, vdog_catalog_t *cat,
                      const vdog_salvage_cfg_t *cfg,
                      vdog_salvage_report_t *report);

/* One-shot convenience over a fresh session: the whole pass in one call.
 * It returns VDOG_ERR_SALVAGE_BUDGET (mount_allowed == 0, journal untouched)
 * when the card needed more budget than cfg->budget_bytes allows — the
 * caller then drives the resumable loop with its own session.             */
int vdog_salvage_mount(vdog_sd_t *sd, vdog_catalog_t *cat,
                       const vdog_salvage_cfg_t *cfg,
                       vdog_salvage_report_t *report);

/* Classification only: identical scan and verification, ZERO mutations
 * (no replay, no rebuild, no quarantine, no publish, no report file, no
 * mount). Verification still runs (dry runs prove what a real pass WOULD
 * do), so report->bytes_scanned is honest.                                */
int vdog_salvage_dry_run(vdog_sd_t *sd, vdog_catalog_t *cat,
                         const vdog_salvage_cfg_t *cfg,
                         vdog_salvage_report_t *report);

/* Device-local diagnostic record at <root>recovery/report.json
 * (atomic tmp+rename+fsync). Canonical compact JSON; NOT a published
 * media artifact and NOT part of any frozen contract. */
int vdog_salvage_report_write(vdog_sd_t *sd, const vdog_catalog_t *cat,
                              const vdog_salvage_report_t *report);

/* The ONE exported writer of a <root>tombstones/ deletion intent (§6.2)
 * [M4]. Thin over the pass's own static, so the grammar 1.7's replay judges
 * keeps ONE implementation: same field order, same CRC over the bytes before
 * the CRC field, same tmp+flush+sync+close+rename durability.
 *
 * Validates before it touches the card: `clip_id` must be one of ours,
 * `reason` must be exactly VDOG_SALVAGE_R_PRUNED or
 * VDOG_SALVAGE_R_QUARANTINED (a third word would be read back and ignored,
 * which is a silent no-op), `detail` is NULL or a no-escape, no-control-byte
 * string below VDOG_SALVAGE_REASON_CHARS, and `*order` must be JSON-
 * expressible. A pre-existing intent for the same clip is a documented NO-OP
 * returning VDOG_OK - it is never overwritten, so no caller can rewrite a
 * live intent. Zero driver calls on every refusal. */
int vdog_salvage_write_tombstone(vdog_sd_t *sd, const vdog_catalog_t *cat,
                                 const char *clip_id, const char *reason,
                                 const char *detail, const uint64_t *order);

#ifdef __cplusplus
}
#endif
#endif /* VDOG_SALVAGE_H_ */
