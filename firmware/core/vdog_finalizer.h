/*
 * vdog portable core — Stage 1.6 finalizer/publisher
 * (docs/plans/1.6-assignment.md §4.1). Turns one finalized Stage 1.5
 * segment into a published, immutable clip:
 *
 *   1 validate everything the manifest will claim (frozen schema bounds)
 *   2 rename video.mjpg.part   -> video.mjpg
 *   3 rename frames.jsonl.part -> frames.jsonl
 *   4 write manifest.json.tmp (canonical, chunked, <= 16 KiB pre-flight)
 *   5 sync, close, RENAME manifest.json.tmp -> manifest.json   <- the
 *       SINGLE publication point: invisible before, complete+immutable
 *       after; nothing ever rewrites it
 *   6 journal the clip in the catalog (after publication, before active
 *     removal — one repair axis per crash, §5.3)
 *   7 remove active.json (last on-disk act)
 *
 * Every fact comes from the caller-owned vdog_segment_final_t (identity,
 * profile, digests — NEVER rehashed here) plus the two immutable release
 * strings; the caller-merged dropped total is validated, never invented.
 * Whole-job retry is IDEMPOTENT from any partial state (§4.1 [B6]);
 * there are ZERO internal retries — retries are the caller's
 * vdog_catalog_drain budget [Q8]. Zero heap, ≤512-byte stack chunks, no
 * platform headers.
 */
#ifndef VDOG_FINALIZER_H
#define VDOG_FINALIZER_H

#include <stddef.h>
#include <stdint.h>

#include "vdog_sd.h"
#include "vdog_segment.h"
#include "vdog_catalog.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Disjoint Stage 1.6 error block [M1] (see vdog_catalog.h; the -100..-119
 * range is verified pairwise-disjoint against every landed code). */
#define VDOG_ERR_FIN_NO_DIR             (-100)
#define VDOG_ERR_FIN_PRECHECK           (-101)
#define VDOG_ERR_FIN_TOO_LONG           (-102)
#define VDOG_ERR_FIN_REPUBLISH_MISMATCH (-103)
#define VDOG_ERR_FIN_STATE              (-104)

/* The media-v1 fixed file names the pipeline renames/publishes. */
#define VDOG_PUB_PAYLOAD_PART "video.mjpg.part"
#define VDOG_PUB_PAYLOAD_NAME "video.mjpg"
#define VDOG_PUB_INDEX_PART   "frames.jsonl.part"
#define VDOG_PUB_INDEX_NAME   "frames.jsonl"
#define VDOG_PUB_MANIFEST_TMP "manifest.json.tmp"
#define VDOG_PUB_MANIFEST_NAME "manifest.json"
#define VDOG_PUB_ACTIVE_NAME   "active.json"
#define VDOG_PUB_MANIFEST_MAX 16384u /* media-format.md manifest ceiling   */

/* Published facts ALL come from the finalized record (never from a
 * possibly-restaled config after a settings cutover [H5]); these two are
 * the only caller strings, and the drop total is the caller's merge of
 * writer + capture-side drops [Q3]. */
typedef struct {
    const vdog_segment_final_t *final;
    const char *firmware_version;   /* vdog_segment_valid_label           */
    const char *hardware_revision;  /* vdog_segment_valid_label           */
    uint64_t dropped_frames_total;  /* >= final->dropped_frames, <= UINT53 */
} vdog_publish_job_t;

/* Completed-step bits (published facts in the order the pipeline made
 * them true). */
#define VDOG_PUB_STEP_RENAME_PAYLOAD   0x00000001u
#define VDOG_PUB_STEP_RENAME_INDEX     0x00000002u
#define VDOG_PUB_STEP_TMP_WRITTEN      0x00000004u
#define VDOG_PUB_STEP_MANIFEST_PUBLISHED 0x00000008u
#define VDOG_PUB_STEP_CATALOG_APPENDED 0x00000010u
#define VDOG_PUB_STEP_REMOVE_ACTIVE    0x00000020u
#define VDOG_PUB_STEP_ALL              0x0000003Fu

/* Which step failed (0 = none) — for evidence + tests. */
enum {
    VDOG_PUB_NONE = 0,
    VDOG_PUB_AT_VALIDATE = 1,
    VDOG_PUB_AT_RENAME_PAYLOAD = 2,
    VDOG_PUB_AT_RENAME_INDEX = 3,
    VDOG_PUB_AT_TMP = 4,
    VDOG_PUB_AT_PUBLISH = 5,
    VDOG_PUB_AT_CATALOG = 6,
    VDOG_PUB_AT_REMOVE_ACTIVE = 7
};

typedef struct {
    uint32_t steps;          /* VDOG_PUB_STEP_* bitmask actually achieved  */
    int      failed_step;    /* VDOG_PUB_AT_* of the first failure          */
    int      first_error;    /* underlying rc at the failed step            */
    int      active_remove_err; /* nonzero + REMOVE_ACTIVE unset = the
                                 * NON-FATAL [Q2] diagnostic (publication
                                 * already happened; clip is complete)     */
    uint8_t  completed;      /* 1 = clip fully published (bit 7 tolerated
                              * per the [Q2] ruling)                        */
} vdog_publish_result_t;

/* Publish one finalized segment. Pure: zero internal retries [Q8], zero
 * mkdirs [M3], zero media re-reads (digests were streamed by the writer).
 * Whole-job re-invocation from any partial state is safe [B6]:
 * already-renamed sources are stat-verified against the expected sizes,
 * an already-published manifest is stream-compared BYTE-EXACTLY against
 * the canonical bytes (mismatch fails CLOSED — it is never overwritten),
 * the catalog append dedupes, and the active.json removal is idempotent.
 *
 * Step-7 outcomes [Q2 ruling]: a remove failure while the card stayed
 * QUALIFIED is NON-FATAL (result reports active_remove_err +
 * STEP_REMOVE_ACTIVE unset, returns VDOG_OK, caller consumes the queue
 * entry); a failure that left the session not QUALIFIED propagates the
 * fatal sd error (queue entry retained). */
int vdog_publish_clip(vdog_sd_t *sd, vdog_catalog_t *cat,
                      const vdog_publish_job_t *job,
                      vdog_publish_result_t *out);

/* Incremental handoff drain (plan §6.1 — "incremental cutover without
 * queue expansion"): PEEK oldest, publish the WHOLE record, POP on
 * success, until the queue is empty (VDOG_ERR_SEG_STATE) or max_records
 * are done. Whole-job retries per record are bounded by max_retries
 * [Q8]; retries ABORT immediately once the card leaves QUALIFIED. On a
 * persisting failure the entry is RETAINED (a §5.1 on-disk shape for
 * Stage 1.7) and the bounded rc returns. capture_drops carries the live
 * capture-core drops for the manifest merge [Q3]. Returns VDOG_OK when
 * the queue was fully drained within budget. */
int vdog_catalog_drain(vdog_segment_t *w, vdog_sd_t *sd,
                       vdog_catalog_t *cat,
                       const char *firmware_version,
                       const char *hardware_revision,
                       uint64_t capture_drops,
                       uint32_t max_records,
                       uint32_t max_retries);

/* Compose the canonical manifest bytes (measure-only; returns the length
 * or a negative error). Exported for the byte-exact golden tests and the
 * pre-flight; identical bytes vdog_publish_clip writes. */
int vdog_manifest_measure(const vdog_publish_job_t *job, uint32_t *out_len);

/* ---------------------------------------------------------------------- */
/* Stage 1.7 RECOVERED publication (plan §4.4) — the SHARED canonical
 * emitter, recovery entry points. The live-writer paths above KEEP their
 * refusals (recovered!=0 or close_reason==RECOVERY never pass
 * vdog_publish_clip); this is the ONLY route to a "recovered":true /
 * "close_reason":"recovery" manifest.                                       */

typedef struct {
    const vdog_segment_final_t *final; /* MUST carry recovered==1 AND
                                          close_reason==VDOG_SEG_CLOSE_
                                          RECOVERY (else INVALID_ARG)      */
    uint64_t dropped_frames_total;     /* >= final->dropped_frames          */
    /* The two <=4 KiB labels are NEVER buffered [H2-2]: they stream
     * VERBATIM from the already-validated active.json at these byte
     * spans (offset of the first character after the opening quote +
     * exact length), each byte re-admitted against the label charset on
     * its way through the window.                                           */
    const char *label_path;            /* e.g. <clipdir>/active.json        */
    vdog_sd_t *label_sd;               /* the card the spans live on        */
    uint64_t fw_off, fw_len;
    uint64_t hw_off, hw_len;
} vdog_recovered_publish_job_t;

int vdog_publish_recovered_clip(vdog_sd_t *sd, vdog_catalog_t *cat,
                                const vdog_recovered_publish_job_t *job,
                                vdog_publish_result_t *out);
int vdog_manifest_measure_recovered(const vdog_recovered_publish_job_t *job,
                                    uint32_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_FINALIZER_H */
