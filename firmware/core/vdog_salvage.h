/*
 * vdog portable core — Stage 1.7 boot salvage (docs/plans/1.7-assignment.md
 * v2 §4-§6). ONE bounded pass at boot, before the card is mounted for
 * business: classify every clip directory, VERIFY (not trust) any partial
 * writer output against the media grammar, publish proven prefixes through
 * the SHARED finalizer pipeline, quarantine the unprovable, rebuild a
 * damaged catalog from ground truth, and only then decide the mount.
 *
 * The live-writer contract is untouched: nothing here ever opens a writer,
 * and vdog_publish_clip / vdog_catalog_append still refuse recovered
 * records. vdog_publish_recovered_clip + vdog_catalog_append_recovered are
 * the ONLY producers of "recovered":true records, and this module is the
 * ONLY caller of both.
 *
 * HARD RULES (plan Q5, non-negotiable):
 *  - every recovered clip pays a FULL verification: streaming SHA-256 of
 *    both files, every index line's CRC32 over its declared payload slice,
 *    the index chain (seq/offset/size/t_us), and the MJPEG frame grammar
 *    (SOI ... SOF ... SOS ... EOI, entropy data FF00-stuffed);
 *  - a HEALTHY boot performs ZERO media-file reads: media bytes are opened
 *    only for a directory that still carries active.json or a .part file;
 *  - quarantine is tombstone-first: the marker is fsynced before any byte
 *    moves, so a crash mid-move can never resurrect unproven bytes.
 */
#ifndef VDOG_SALVAGE_H_
#define VDOG_SALVAGE_H_

#include <stdbool.h>
#include <stdint.h>

#include "vdog_catalog.h"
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

/* Unprovable clips are archived under <root>recovery/quarantine/<clip_id>/;
 * the bound keeps one boot's mutations bounded (extra dirs stay untouched
 * for the next boot — never a silent give-up).                              */
#define VDOG_SALVAGE_QUARANTINE_MAX 32u
#define VDOG_SALVAGE_CANDIDATE_MAX  64u

/* Every recovery-tree name lives under <catalog-root>recovery/. */
#define VDOG_SALVAGE_DIR_REL        "recovery"
#define VDOG_SALVAGE_UNRECOVERABLE  "unrecoverable.bin"
#define VDOG_SALVAGE_TOMBSTONE      "unrecoverable"
#define VDOG_SALVAGE_REPORT_NAME    "report.json"
#define VDOG_SALVAGE_REPORT_TMP     "report.json.tmp"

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
    uint64_t capture_order;  /* from the trusted source actually checked     */
    uint64_t scanned_bytes;  /* media bytes read by verification (0 = none)  */
    uint64_t payload_bytes;  /* proven values (valid when media_ok)          */
    uint64_t index_bytes;
    uint64_t frame_count;
    uint8_t  published;      /* recovered publication completed              */
    uint8_t  quarantined;    /* archived under recovery/quarantine/          */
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
    uint32_t dirs_scanned;       /* dirs under clips/ (id-shape or not)      */
    uint32_t junk_dirs;          /* names outside the clip-id grammar        */
    uint32_t clips_published;    /* already-complete clip dirs seen          */
    uint32_t candidates_total;   /* dirs with partial writer output          */
    uint32_t clips_recovered;    /* recovered + published this pass          */
    uint32_t clips_quarantined;  /* archived this pass                       */
    uint64_t bytes_scanned;      /* media bytes read (ALWAYS 0 when CLEAN)   */
    uint64_t budget_bytes;       /* the effective budget                     */
    uint8_t  budget_hit;         /* the pass stopped on budget (retry later) */
    uint32_t n_candidates;       /* entries filled in candidate[]            */
    vdog_salvage_candidate_t
        candidate[VDOG_SALVAGE_CANDIDATE_MAX];
} vdog_salvage_report_t;

/* THE boot entry (plan §5.5). sd must be READY (first mount) or QUALIFIED
 * (re-scan after an unmount). Phases: journal health -> prefix scan ->
 * verify -> rebuild (if damaged) -> quarantine -> publish -> report ->
 * mount decision. NEVER formats, NEVER touches a directory it has not
 * validated the name of, and a HEALTHY pass reads ZERO media bytes.
 * Returns VDOG_OK when the pass completed (see report->verdict) or the
 * primary card/argument error. */
int vdog_salvage_mount(vdog_sd_t *sd, vdog_catalog_t *cat,
                       const vdog_salvage_cfg_t *cfg,
                       vdog_salvage_report_t *report);

/* Classification only: identical scan and verification, ZERO mutations
 * (no rebuild, no quarantine, no publish, no report file, no mount).
 * Verification still runs (dry runs prove what a real pass WOULD do), so
 * report->bytes_scanned is honest. */
int vdog_salvage_dry_run(vdog_sd_t *sd, vdog_catalog_t *cat,
                         const vdog_salvage_cfg_t *cfg,
                         vdog_salvage_report_t *report);

/* Device-local diagnostic record at <root>recovery/report.json
 * (atomic tmp+rename+fsync). Canonical compact JSON; NOT a published
 * media artifact and NOT part of any frozen contract. */
int vdog_salvage_report_write(vdog_sd_t *sd, const vdog_catalog_t *cat,
                              const vdog_salvage_report_t *report);

#ifdef __cplusplus
}
#endif
#endif /* VDOG_SALVAGE_H_ */
