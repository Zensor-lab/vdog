/*
 * vdog portable indexed segment writer (package 1.5 —
 * docs/plans/1.5-assignment.md). Pure C11, host-tested; the identical
 * sources build in the host `native` test environment and for the
 * target through the components/vdog_sd registration (plan v2 §11
 * D-15.1). The card is reached ONLY
 * through an already-QUALIFIED vdog_sd_t (package 1.4): the QUALIFIED
 * gate, path hygiene, chunking, handle ownership and latency truth
 * stay single-owner in that module — this writer adds clip identity,
 * the media-v1 byte stream, incremental integrity and cutover policy,
 * and it links no SDK, claims no pin and mounts nothing.
 *
 * Contract implemented verbatim from docs/specs/media-format.md
 * §1/§3/§5 (frozen contracts/media-v1/ schemas + the frozen
 * contracts/fixtures/media/ corpus are the oracle):
 *   - clip identity: clip_id = <boot_id>-<8 lowercase hex seq>, seq
 *     advancing EXACTLY ONCE per begin attempt INCLUDING failed
 *     attempts — IDs are never reused; seq exhaustion is bounded and
 *     demands a fresh boot id (§1).
 *   - capture_order is reserved BEFORE the active clip opens
 *     (injected reserve hook — Stage 1.6's card catalog — with the
 *     approved sequential fallback for Part A, plan v2 Q5); every
 *     emitted integer stays <= 9007199254740991 (UINT53_MAX, §2).
 *   - active.json is published atomically (tmp + rename; the tmp
 *     handle is flushed and CLOSED before the rename — plan v2 B2)
 *     with start_boot_us = the FIRST accepted frame's capture time,
 *     and only THEN do frame bytes land; a failed publication writes
 *     ZERO frame bytes under the ID and disposes its own artifacts
 *     (§5.1). begin() itself performs ZERO disk writes (plan v2 M2:
 *     mkdir/publish happen on frame 0), so begin->close(0 frames)
 *     touches no card while still consuming the clip id.
 *   - payload then index, never the reverse: the JPEG stream is the
 *     exact concatenation of complete validated payloads with NO
 *     padding and NO separators, and each index line
 *     {"v":1,"seq":..,"offset":..,"size":..,"t_us":..,"crc32":"8hex"}
 *     lands ONLY after its payload fully committed (§3, §5.2). On any
 *     append-path write failure BOTH files are truncated back to
 *     their pre-frame boundaries and the streaming digests never saw
 *     the failed attempt (plan v2 B1).
 *   - t_us is the TRUE capture time relative to the segment's first
 *     retained frame; the first is zero, later values strictly
 *     increase; ties/backwards are dropped with counters (distinct
 *     drop returns — plan v2 L2), capture time is never falsified
 *     (§3). The caller owns capture-buffer release (package 1.3
 *     ownership); the writer never buffers a segment: RAM stays
 *     O(1) — one frame + one line (§5, plan §1.5).
 *   - sync cadence at most every sync_period (default 1s): payload
 *     first, then index; persisted_frames is the acknowledgement
 *     point (plan v2 M4: 0 = none, N = frames 0..N-1) (§5.3).
 *   - close-before-cross cutovers: the duration target (default 60s;
 *     hard 120s with STRICT last_t_us < duration_us <= 120 000 000 —
 *     plan v2 B4), the 256 MiB payload cap, 3600 frames (frozen
 *     close_reason "size" — plan v2 Q1) and the 1 843 200 B index
 *     bound are all checked BEFORE the crossing frame appends; the
 *     crossing frame then starts the next segment (§2, §5.4).
 *   - 0-frame segments are DISPOSED, never finalized: this segment's
 *     artifacts + the empty directory go, IDs stay consumed (§4).
 *   - close("recovery") is REFUSED (plan v2 H3): recovered segments
 *     are Stage 1.7 reconstructions, and the schema couples
 *     recovered===(close_reason=="recovery").
 *
 * Explicitly NOT here (documented seams, plan §5): payload/index
 * rename, manifest publishing, active.json removal after the
 * manifest, catalog journaling (Stage 1.6); crash recovery,
 * quarantine, tombstones (Stage 1.7); eviction policy (Stage 1.8 —
 * headroom_ok hook); clock policy (Stage 1.9 — map_clock hook).
 */
#ifndef VDOG_SEGMENT_H
#define VDOG_SEGMENT_H

#include <stddef.h>
#include <stdint.h>

#include "vdog_hash.h"
#include "vdog_sd.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef VDOG_OK
#define VDOG_OK 0
#endif
#ifndef VDOG_ERR_INVALID_ARG
#define VDOG_ERR_INVALID_ARG (-1)
#endif

/* Module status codes (portable range -84..-99; vdog_sd owns
 * -64..-83). A host test asserts pairwise uniqueness across every
 * public VDOG_ERR_* code in the core. */
#define VDOG_ERR_SEG_STATE          (-84) /* wrong writer lifecycle state     */
#define VDOG_ERR_SEG_NO_HEADROOM    (-85) /* headroom_ok hook denied begin    */
#define VDOG_ERR_SEG_ORDER          (-86) /* reservation failed / >UINT53     */
#define VDOG_ERR_SEG_SEQ_EXHAUSTED  (-87) /* boot_id sequence overflowed      */
#define VDOG_ERR_SEG_ACTIVE_PUBLISH (-88) /* active.json publish failed; the
                                           * segment disposed itself and zero
                                           * frame bytes were written         */
#define VDOG_ERR_SEG_WRITE          (-89) /* append-path write failed; the
                                           * failed frame was repaired away
                                           * (both files back at the pre-frame
                                           * boundary, digests clean) — state
                                           * stays ACTIVE                     */
#define VDOG_ERR_SEG_SYNC           (-90) /* sync pass failed; retryable
                                           * until the retry/stall budgets
                                           * fault-close the segment          */
#define VDOG_ERR_SEG_FAULTED        (-91) /* writer in FAULT                  */
#define VDOG_ERR_SEG_CONFIG         (-92) /* config rejected at init          */
#define VDOG_ERR_SEG_CLOCK          (-93) /* clock invalid, map_clock failed,
                                           * or stale phone/sntp reuse refused
                                           * across cutover (plan v2 H2)      */
#define VDOG_ERR_SEG_ID_EXISTS      (-94) /* clip dir / active name collided
                                           * (existing IDs are never adopted) */
/* Drop returns (plan v2 L2): DISTINCT from every storage error so the
 * caller never confuses a bad frame with a bad card. */
#define VDOG_SEG_DROPPED_TS         (-95) /* timestamp tie/backwards          */
#define VDOG_SEG_DROPPED_SIZE       (-96) /* zero-length / over-max frame     */
#define VDOG_SEG_DROPPED_MALFORMED  (-97) /* SOI/EOI signature sanity failed  */

/* Media-v1 bounds (media-format.md §2) — re-checked by the writer even
 * though the 1.3 validator enforces them at the source. */
#define VDOG_SEG_FRAME_MAX_BYTES    2097152ull
#define VDOG_SEG_PAYLOAD_MAX        268435456ull /* 256 MiB                   */
#define VDOG_SEG_FRAMES_MAX         3600u
#define VDOG_SEG_INDEX_MAX          1843200ull
#define VDOG_SEG_ACTIVE_MAX         16384u
#define VDOG_SEG_LINE_MAX           512u /* index line incl. newline          */
#define VDOG_SEG_DIM_MAX            1600u /* direct 1..1600 check (plan L1)   */
#define VDOG_SEG_FPS_MAX            30u
#define VDOG_SEG_DURATION_HARD_MAX  120000000ull
#define VDOG_SEG_DURATION_TARGET_D  60000000ull /* default 60 s               */
#define VDOG_SEG_SYNC_PERIOD_D      1000000ull  /* default <=1 s              */
#define VDOG_SEG_SYNC_PERIOD_MAX    1000000ull  /* media §5.3 ceiling: a
                                                 * LONGER cadence is a config
                                                 * error, never a threshold  */
#define VDOG_SEG_SYNC_RETRY_D       3u          /* default retry budget       */
#define VDOG_SEG_VERSION_STR_MAX    4096u       /* schema per-field cap       */
#define VDOG_SEG_CLOCK_UTC_CHARS    24u   /* YYYY-MM-DDTHH:MM:SS.mmmZ         */
#define VDOG_SEG_UINT53_MAX         9007199254740991ull
#define VDOG_SEG_CLIP_PREFIX        "/vdog/v1/clips/"
#define VDOG_SEG_ID_CHARS           41u   /* <32 hex>-<8 hex>                 */
#define VDOG_SEG_ID_HEX_CHARS       32u

/* [R5-1] One index line waiting for the payload it names to become
 * durable. Exactly the fields build_index_line() needs, so the line is
 * regenerated byte-for-byte at commit time (the G-series fixtures pin the
 * format) while the staging cost stays 32 B/frame. The cap bounds the
 * writer's fixed memory: an append that would overflow the stage commits
 * a sync pass first, so no unbounded backlog of un-acked lines can form. */
#define VDOG_SEG_IDX_STAGE_MAX      64u
/* [R8-1] Fixed handoff queue depth: one append can publish TWO records
 * (a cutover plus an immediate budget fault-close of the fresh
 * segment), so the writer must hold both until Stage 1.6 drains them.
 * No heap, bounded (plan §1.5 "no whole-segment buffer"). */
#define VDOG_SEG_FINAL_Q_DEPTH      2u
typedef struct {
    uint32_t seq;
    uint64_t offset;
    uint32_t size;
    uint64_t rel_t_us;
    uint32_t crc32;
} vdog_seg_idx_rec_t;

typedef enum {
    VDOG_SEG_CLOCK_UNKNOWN = 0, /* start_utc absent, uncertainty absent     */
    VDOG_SEG_CLOCK_PHONE,       /* both required (schema nullity pairing)   */
    VDOG_SEG_CLOCK_SNTP         /* both required                            */
} vdog_seg_clock_src_t;

typedef struct {
    vdog_seg_clock_src_t source;
    /* Fixed storage: a clock snapshot can never dangle on a caller
     * buffer (the final record outlives every callback scope).        */
    char start_utc[VDOG_SEG_CLOCK_UTC_CHARS + 1u];
    uint8_t has_utc;
    uint64_t uncertainty_ms;
    uint8_t has_uncertainty;
} vdog_seg_clock_t;

/* The frozen manifest close_reason enum MINUS "recovery" (refused —
 * plan v2 H3): recovery is only ever a Stage 1.7 reconstruction. */
typedef enum {
    VDOG_SEG_CLOSE_DURATION = 0,
    VDOG_SEG_CLOSE_SIZE,
    VDOG_SEG_CLOSE_SETTINGS,
    VDOG_SEG_CLOSE_CLOCK_CHANGE,
    VDOG_SEG_CLOSE_SHUTDOWN,
    VDOG_SEG_CLOSE_STORAGE_FAULT,
    VDOG_SEG_CLOSE_OTA,
    VDOG_SEG_CLOSE_RECOVERY /* present ONLY so a caller passing it is
                             * refused with VDOG_ERR_INVALID_ARG       */
} vdog_seg_close_reason_t;

typedef struct {
    char device_id[VDOG_SEG_ID_HEX_CHARS + 1u]; /* ^[0-9a-f]{32}$            */
    char boot_id[VDOG_SEG_ID_HEX_CHARS + 1u];   /* ^[0-9a-f]{32}$ per boot   */
    uint16_t width, height;      /* DIRECT 1..VDOG_SEG_DIM_MAX (plan v2 L1)  */
    uint16_t nominal_fps;        /* 1..VDOG_SEG_FPS_MAX                      */
    uint32_t jpeg_quality;       /* driver quality parameter, >=0 (schema)   */
    vdog_seg_clock_t clock;      /* static mapping when map_clock == NULL    */
    const char *firmware_version;   /* 1..4096, charset [0-9A-Za-z._+-]      */
    const char *hardware_revision;  /* same rule; BOTH strings are borrowed
                                     * from init onward: the writer stores
                                     * the pointers and re-reads them at
                                     * every active.json publish, so they
                                     * must outlive the vdog_segment_t      */
    uint32_t clip_seq_start;     /* default 0; seq never reused in a boot    */
    uint64_t capture_order_start;/* <= UINT53_MAX (sequential fallback seed) */
    /* 0 in any limit/period field below selects the documented default. */
    uint64_t duration_target_us; /* default 60 s; bounds 1..120 000 000      */
    uint64_t payload_limit;      /* default 268435456                        */
    uint32_t frame_limit;        /* default 3600                             */
    uint64_t index_limit;        /* default 1843200                          */
    uint32_t sync_period_us;     /* default 1 000 000; 1..VDOG_SEG_SYNC_PERIOD_MAX
                                  * (media §5.3 is a ceiling: a longer cadence
                                  * is rejected at init [R3-H3])             */
    uint32_t sync_retry_limit;   /* default 3 consecutive sync failures      */
    uint64_t max_unpersisted_us; /* 0 = disabled; otherwise a completed sync
                                  * pass must land within this of the first
                                  * unpersisted append or the segment
                                  * fault-closes storage_fault (plan v2 M4).
                                  * [R3-M1] The window is measured from the
                                  * FIRST dirty frame (never re-stamped) to
                                  * the COMPLETION of the pass that acks it;
                                  * an unstampable start is a breach too.  */
    vdog_sd_now_us_fn now_us;    /* REQUIRED (same contract as the sd core)  */
    void *now_ctx;
    /* OPTIONAL durable reservation hook (Stage 1.6 card catalog): fills
     * *out with the next reserved capture_order (<= UINT53_MAX) or a
     * bounded nonzero. NULL => sequential from capture_order_start —
     * approved for Part A ONLY (plan v2 Q5); the target integration
     * MUST inject the durable hook at 1.6. Validated on BOTH paths.  */
    int (*reserve_order)(void *ctx, uint64_t *out);
    void *reserve_ctx;
    /* OPTIONAL pre-begin headroom gate (Stage 1.8 policy): bounded
     * nonzero denies begin with VDOG_ERR_SEG_NO_HEADROOM before any
     * state or disk change. NULL => allowed.                          */
    int (*headroom_ok)(void *ctx);
    void *headroom_ctx;
    /* OPTIONAL clock-mapping hook (Stage 1.9 seam, plan v2 H2): called
     * with each segment's start_boot_us on its FIRST frame to resolve
     * that segment's clock. When NULL, config.clock may be reused only
     * while source == unknown — a phone/sntp start_utc is NEVER reused
     * stale across an auto-cutover (the second segment's frame-0
     * refuses bounded with VDOG_ERR_SEG_CLOCK).                       */
    int (*map_clock)(void *ctx, uint64_t start_boot_us,
                     vdog_seg_clock_t *out);
    void *map_clock_ctx;
} vdog_segment_config_t;

typedef enum {
    VDOG_SEGMENT_IDLE = 0,    /* configured, no segment begun yet             */
    VDOG_SEGMENT_ACTIVE,     /* a segment is open (frame 0 may be pending)   */
    VDOG_SEGMENT_FINALIZED,  /* closed with >=1 frame; record readable       */
    VDOG_SEGMENT_FAULT       /* repair/durability budget exhausted           */
} vdog_segment_state_t;

/* The Stage 1.5 -> 1.6 handoff record (plan v2 H4): everything 1.6
 * needs to rename, publish the manifest and journal the catalog
 * WITHOUT re-deriving any fact the writer already streamed. */
typedef struct {
    char clip_id[VDOG_SEG_ID_CHARS + 1u];
    char clip_dir[VDOG_SD_PATH_MAX + 1u]; /* <prefix><clip_id>               */
    char boot_id[VDOG_SEG_ID_HEX_CHARS + 1u];
    char device_id[VDOG_SEG_ID_HEX_CHARS + 1u];
    uint64_t capture_order;
    uint64_t start_boot_us;
    vdog_seg_clock_t clock; /* the RESOLVED snapshot of THIS segment         */
    uint64_t payload_bytes;
    uint64_t index_bytes;
    char payload_sha256[VDOG_SHA256_HEX_CHARS + 1u]; /* 64 lowercase hex     */
    char index_sha256[VDOG_SHA256_HEX_CHARS + 1u];
    uint32_t frame_count;
    uint64_t last_t_us;    /* final index t_us (relative, < 120 s)           */
    uint64_t duration_us;  /* exclusive media end: last_t < d <= 120 s
                            * (measured close per plan v2 Q4/M3)             */
    uint64_t dropped_frames; /* writer-side drops ONLY; the caller merges
                              * capture-core drops for the manifest          */
    vdog_seg_close_reason_t close_reason;
    uint8_t recovered;     /* constant 0 in 1.5 (recovery belongs to 1.7)   */
    uint16_t width, height, nominal_fps;
    uint32_t jpeg_quality;
} vdog_segment_final_t;

typedef struct {
    uint64_t frames_retained;     /* index lines committed across segments   */
    uint64_t frames_dropped_ts;   /* timestamp tie/backwards (writer-side)   */
    uint64_t frames_dropped_size; /* zero-len / oversize (writer-side)       */
    uint64_t frames_dropped_bad;  /* SOI/EOI signature failures (defence)    */
    uint64_t begins;              /* begin attempts (each consumed a seq)    */
    uint64_t cutovers;            /* auto-cutovers completed                 */
    uint64_t sync_passes;         /* completed payload+index sync passes     */
    uint64_t sync_failures;       /* failed sync attempts                    */
    uint64_t clock_failures;      /* now_us() failures handled explicitly    */
    uint64_t write_repairs;       /* both-file truncate repairs (B1)         */
    uint64_t stray_artifacts;              /* disposal artifacts a remove kept failing */
    uint64_t payload_bytes_total; /* committed across segments               */
    uint64_t index_bytes_total;
    uint64_t final_evictions;   /* [R8-1] handoff records dropped by the
                                 * bounded queue when a caller stopped
                                 * draining (must stay 0 in healthy use) */
} vdog_segment_metrics_t;

/* Caller-allocated context (static or heap); no allocation inside.
 * Size is bounded and fixed: no per-segment arrays — the segment's
 * entire RAM is two streaming digest states, two handles, one 512-byte
 * line buffer and the bookkeeping below (plan §1.5 "no whole-segment
 * buffer"). */
typedef struct {
    vdog_segment_config_t cfg;
    vdog_sd_t *sd;
    vdog_segment_state_t state;
    uint8_t inited;
    /* allocator cursor (in-memory until frame 0 — plan v2 M2) */
    uint32_t next_seq;
    uint8_t have_seq;
    uint64_t next_order;
    uint8_t have_order;
    uint64_t segments_published; /* stale-clock gate (plan v2 H2)           */
    /* live segment (frame-0-published facts) */
    char clip_id[VDOG_SEG_ID_CHARS + 1u];
    char clip_dir[VDOG_SD_PATH_MAX + 1u];
    uint64_t capture_order;
    uint64_t start_boot_us;
    uint64_t base_abs_t_us;
    uint64_t last_abs_t_us;
    uint8_t have_ts;             /* last_abs_t_us valid (>=1 retained frame) */
    uint32_t seq;                /* frames retained in THIS segment          */
    uint64_t payload_bytes;
    uint64_t index_bytes;
    vdog_sha256_t payload_sha;
    vdog_sha256_t index_sha;
    vdog_sd_handle_t ph;         /* video.mjpg.part handle                    */
    vdog_sd_handle_t ih;         /* frames.jsonl.part handle                  */
    uint8_t ph_open, ih_open;
    uint8_t published;           /* active.json renamed into place            */
    uint8_t prefix_ready;        /* vdog_sd_ensure_prefix done once (B3)      */
    /* creation ledger (dispose removes ONLY what THIS segment created) */
    uint8_t made_dir, made_tmp, made_active, made_payload, made_index;
    vdog_seg_clock_t clock_snap; /* resolved for THIS segment (H2)            */
    /* persistence (plan v2 M4) */
    uint32_t persisted_frames;   /* frames 0..N-1 acked by a full sync        */
    /* [R4-F1][R5-1] Index bytes actually IN THE FILE, i.e. the last line
     * boundary whose payload was made durable by a completed pass. The
     * writer's index invariant is structural, not a cleanup: an index line
     * reaches the index handle ONLY after the payload it names is durable
     * (index_emit_staged() runs after a successful payload flush), so at
     * every other moment — including any teardown or error close, which
     * the production adapter services with a SYNCING close
     * (components/vdog_sd/vdog_sd_idf.c drv_file_close) — the index file
     * holds nothing beyond w->persisted_index_bytes. Media v1 §5.3
     * payload-before-index therefore cannot be violated by a closing sync,
     * with no reliance on a truncate answering in time. */
    uint64_t persisted_index_bytes;
    /* [R6-1] The index length ACTUALLY IN THE FILE (buffered on the
     * handle), tracked separately from the acknowledgement: a batch can
     * be emitted (staged records consumed) and then fail its flush or
     * its completion stamp, leaving emitted_index_bytes ahead of
     * persisted_index_bytes with the records already gone from staging.
     * A partial-emit rollback therefore truncates to THIS boundary — the
     * pre-emit digest snapshot matches it exactly — and can never erase
     * an already-emitted batch. begin() resets it to 0. */
    uint64_t emitted_index_bytes;
    /* [R5-1] The lines waiting for their payload to go durable. Records,
     * not text: a line is regenerated byte-exactly from these fields by
     * build_index_line() at commit time, which keeps the staging cost at
     * 32 B/frame instead of VDOG_SEG_LINE_MAX/frame. The count is bounded:
     * an append that would overflow the stage commits a pass FIRST (the
     * payload of everything staged is already written), so the buffer is
     * fixed-size and no unbounded backlog can form. */
    vdog_seg_idx_rec_t idx_stage[VDOG_SEG_IDX_STAGE_MAX];
    uint32_t idx_stage_n;
    uint32_t sync_fail_streak;
    uint64_t last_sync_us;
    uint8_t have_last_sync;
    uint64_t unpersisted_since_us;
    uint8_t have_unpersisted;    /* the stamp above is valid                  */
    /* [R3-M1] Unpersisted-age budget (durability_check). `have_dirty` says
     * at least one retained frame is unacknowledged (set whether or not
     * the clock answered, so a later append can never start the window
     * late); `unpersisted_unknown` says the first dirty frame could not be
     * stamped (an unprovable window is a breach, never a skipped one);
     * `unpersisted_breach` latches a pass that COMPLETED past the deadline
     * — do_sync_pass clears the pending bookkeeping itself, so both
     * callers must be able to read the verdict afterwards. */
    uint8_t have_dirty;
    uint8_t unpersisted_unknown;
    uint8_t unpersisted_breach;
    /* per-segment drop counters (merged into the final record) */
    uint64_t seg_dropped_ts, seg_dropped_size, seg_dropped_bad;
    /* [R8-1] Handoff FIFO (plan v2 H4): finalized records PENDING
     * harvest by Stage 1.6, oldest at final_q_head. A single
     * vdog_segment_append() can publish twice — a cutover record and
     * the fresh segment's budget fault-close record — and "replace the
     * last one" semantics permanently lost the older clip. Records are
     * ENQUEUED only by finalize_segment()'s all-OK tail, so a failed
     * finalize never disturbs the queue [R1-B2]. The queue survives
     * begin() (records outlive the segment that made them) and abort().
     * If it is FULL at publish time the OLDEST pending record is
     * evicted and counted in metrics.final_evictions — never a silent
     * overwrite, never an overflow (a caller that stops draining loses
     * only the oldest handoff, explicitly and observably). */
    vdog_segment_final_t final_q[VDOG_SEG_FINAL_Q_DEPTH];
    uint8_t final_q_head; /* index of the oldest pending record  */
    uint8_t final_q_len;  /* pending count: 0..VDOG_SEG_FINAL_Q_DEPTH */
    /* mirrors (diagnostic): queue non-empty / most recent publish.
     * The queue is authoritative; these never gate anything. */
    uint8_t has_final;
    vdog_segment_final_t last;
    vdog_segment_metrics_t m;
} vdog_segment_t;

/* ---- lifecycle ----------------------------------------------------------- */

/* Fill cfg with the documented defaults (caller then overrides). */
void vdog_segment_config_default(vdog_segment_config_t *cfg);

/* Validate cfg (ids, dims DIRECT 1..1600, fps, clock nullity + REAL
 * calendar dates, string charset/length, limit ranges, UINT53_MAX on
 * capture_order_start) and bind to an ALREADY-INITIALIZED sd core
 * whose record prefix is the media clip prefix. Returns VDOG_OK,
 * VDOG_ERR_INVALID_ARG for NULL args / an unusable sd, or
 * VDOG_ERR_SEG_CONFIG naming nothing else. Zero driver calls. */
int vdog_segment_init(vdog_segment_t *w, vdog_sd_t *sd,
                      const vdog_segment_config_t *cfg);

/* Allocate the next clip id + capture order and enter ACTIVE with
 * ZERO disk writes (plan v2 M2): headroom gate, seq consumption
 * (always, even on later failure — Q2) and reservation run first;
 * every refusal path leaves the writer exactly as it was and the
 * seq consumed. VDOG_OK, VDOG_ERR_SEG_NO_HEADROOM,
 * VDOG_ERR_SEG_SEQ_EXHAUSTED, VDOG_ERR_SEG_ORDER,
 * VDOG_ERR_SEG_STATE. */
int vdog_segment_begin(vdog_segment_t *w);

/* The hot path (never buffers; caller keeps ownership of data and of
 * the 1.3 capture-buffer release). t_us is the ABSOLUTE capture time;
 * the writer stores base on frame 0 and emits relative values.
 * *cut (optional) is set 1 whenever a finalize_segment() inside this
 * call PUBLISHED a record — i.e. one is ready to harvest via
 * vdog_segment_finalized() [R1-M5] — on EVERY path that can publish:
 * a direct cutover (even if the fresh begin() or the frame-0 publish
 * afterwards failed), the full-stage forced drain's budget fault-close,
 * and the cadence-path budget fault-close [R7-3]. It stays 0 whenever
 * no record was published. A single call CAN publish two records
 * (cutover then fresh-segment fault-close): drain finalized()+
 * finalized_consume() until VDOG_ERR_SEG_STATE to harvest both
 * [R8-1]. It does NOT by itself claim the triggering frame landed (on
 * VDOG_OK after a cutover it did).
 * Returns VDOG_OK, a distinct drop return (L2), or one of
 * VDOG_ERR_SEG_* — see the code comments above. */
int vdog_segment_append(vdog_segment_t *w, const uint8_t *data, size_t len,
                        uint64_t t_us, uint8_t *cut);

/* Force one payload-then-index sync pass now (same rules as the
 * cadence, durability budget enforced afterwards [R1-H1]).
 * VDOG_OK / VDOG_ERR_SEG_SYNC / VDOG_ERR_SEG_STATE /
 * VDOG_ERR_SEG_FAULTED. */
int vdog_segment_sync(vdog_segment_t *w);

/* Close the ACTIVE segment. 0 frames => dispose (no record); >=1
 * frames => finalize (digests frozen from the streaming states — the
 * clip is NEVER re-read), record readable via vdog_segment_finalized.
 * VDOG_SEG_CLOSE_RECOVERY is refused (plan v2 H3). Closing NEW /
 * FINALIZED is an idempotent VDOG_OK; FAULT answers
 * VDOG_ERR_SEG_FAULTED. */
int vdog_segment_close(vdog_segment_t *w, vdog_seg_close_reason_t reason);

/* Fault-path teardown: close whatever is open WITHOUT extra syncs
 * (a caller that already saw a storage fault must not pay another
 * stall), enter FAULT, keep the last finalized record. Idempotent. */
int vdog_segment_abort(vdog_segment_t *w);

/* ---- queries ------------------------------------------------------------- */

vdog_segment_state_t vdog_segment_state(const vdog_segment_t *w);
/* Copies the OLDEST finalized record still pending harvest [R8-1].
 * Repeated calls without consume return the SAME record (peek — plan
 * v2 H4 "copies the record until consumed"). VDOG_OK or
 * VDOG_ERR_INVALID_ARG; VDOG_ERR_SEG_STATE when the queue is empty.
 * A single append can leave TWO records pending (cutover + fresh
 * segment storage fault): callers must DRAIN — finalized() then
 * vdog_segment_finalized_consume() repeatedly — until finalized()
 * returns VDOG_ERR_SEG_STATE, so no clip handoff is ever missed. */
int vdog_segment_finalized(const vdog_segment_t *w,
                           vdog_segment_final_t *out);
/* Pops the oldest pending record (Stage 1.6 calls it once it has
 * consumed THAT handoff). Idempotent on an empty queue. */
void vdog_segment_finalized_consume(vdog_segment_t *w);
int vdog_segment_metrics(const vdog_segment_t *w,
                         vdog_segment_metrics_t *out);
/* Frames 0..N-1 persisted; N==seq means everything retained is acked. */
uint32_t vdog_segment_persisted_frames(const vdog_segment_t *w);
/* Current-clip frames retained in THIS segment. Exact state
 * semantics (Stage 1.12 B5.4 / CF-L2): NULL or uninitialised -> 0;
 * state other than VDOG_SEGMENT_ACTIVE (IDLE, FINALIZED, FAULT) ->
 * 0; ACTIVE -> w->seq. Never cumulative across segments. */
uint32_t vdog_segment_current_frames(const vdog_segment_t *w);
/* Copy the current segment id (valid while ACTIVE/FINALIZED until
 * consumed). VDOG_OK / VDOG_ERR_SEG_STATE. out may be NULL parts. */
int vdog_segment_current_id(const vdog_segment_t *w, char clip_id_out[
                                VDOG_SEG_ID_CHARS + 1u],
                            char clip_dir_out[VDOG_SD_PATH_MAX + 1u]);

/* Final-name path builder for the 1.6 handoff (plan v2 H4): builds
 * <clip_dir>/<name> into out (cap >= VDOG_SD_PATH_MAX + 1). 1.6 uses
 * this for video.mjpg / frames.jsonl / manifest.json — every final
 * path derives from the record, never from string guessing. */
int vdog_segment_final_path(const vdog_segment_final_t *f, const char *name,
                            char *out, size_t cap);

/* ---- exposed validators (used by init AND the host P-series) ------------ */

/* Strict lowercase-hex id of exactly n chars. 1 = valid. */
int vdog_segment_valid_hex_id(const char *s, size_t n);
/* Real calendar RFC3339 ms+Z (month/day with leap rule, 23:59:59.999
 * bounds — plan v2 M1). 1 = valid. */
int vdog_segment_valid_clock_utc(const char *s);
/* Full clock nullity pairing + date check. VDOG_OK / VDOG_ERR_SEG_CLOCK. */
int vdog_segment_validate_clock(const vdog_seg_clock_t *clock);
/* Charset [0-9A-Za-z._+-], 1..4096. 1 = valid. */
int vdog_segment_valid_label(const char *s);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_SEGMENT_H */
