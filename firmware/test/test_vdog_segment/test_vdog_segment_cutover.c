/*
 * Cutover + envelope battery for the vdog indexed segment writer
 * (package 1.5, plan §4.5 C/S series). Close-before-cross: every bound
 * fires BEFORE the crossing frame lands, the crossing frame becomes
 * frame 0 of the next segment, and the frozen record carries the
 * media-v1 close reason. Runner + shared fixtures live in
 * test_vdog_segment.c (one runner TU owns setUp/tearDown).
 */
#include <stdio.h>
#include <string.h>

#include "unity.h"

#include "fake_fs.h"
#include "vdog_hash.h"
#include "vdog_sd.h"
#include "vdog_segment.h"

/* shared fixtures from test_vdog_segment.c (same package, one runner) */
extern vdog_sd_t *seg_sd(void);
extern vdog_segment_t *seg_writer(void);
extern void seg_up_card(void);
extern void seg_default_cfg(vdog_segment_config_t *c);
extern uint8_t *seg_frame_buf(void);
extern void seg_mkframe(uint8_t *b, uint32_t len, uint32_t seed);

static int app1(uint32_t len, uint64_t t_us, uint8_t *cut)
{
    seg_mkframe(seg_frame_buf(), len, (uint32_t)(t_us & 0xFFu));
    return vdog_segment_append(seg_writer(), seg_frame_buf(), len, t_us, cut);
}

/* Fresh card + writer with a config mutation applied BEFORE init. */
static void seg_ready_with(void (*mutate)(vdog_segment_config_t *))
{
    vdog_segment_config_t c;
    seg_up_card();
    seg_default_cfg(&c);
    if (mutate != NULL) {
        mutate(&c);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
}

static void index_of(vdog_segment_final_t *fin, uint8_t *buf, uint32_t cap,
                     char *out)
{
    char path[VDOG_SD_PATH_MAX + 32u];
    int n;
    strcpy(path, fin->clip_dir);
    strcat(path, "/frames.jsonl.part");
    n = ffs_read_back(path, buf, cap - 1u);
    TEST_ASSERT_TRUE(n > 0);
    buf[n] = '\0';
    (void)out;
}

/* ---- C — cutover policy ---------------------------------------------------- */

static void mut_duration(vdog_segment_config_t *c)
{
    c->duration_target_us = 200000ull;
}

void test_cutover_time_target(void)
{
    vdog_segment_final_t fin;
    uint8_t cut = 9u;

    seg_ready_with(mut_duration);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(0u, cut);
    /* crossing the 200 ms target: the frame does NOT land in segment 0  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(410u, 1250000ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(1u, cut);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(1u, fin.frame_count);
    TEST_ASSERT_EQUAL_UINT64(0u, fin.last_t_us);
    /* [v2 M3] auto-cutover measures the TRIGGERING frame's t as close.   */
    TEST_ASSERT_EQUAL_UINT64(250000ull, fin.duration_us);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_DURATION, (int)fin.close_reason);
    TEST_ASSERT_TRUE(fin.last_t_us < fin.duration_us);
    TEST_ASSERT_TRUE(fin.duration_us <= VDOG_SEG_DURATION_HARD_MAX);
    /* the crossing frame is frame 0 of the next segment (media §5.4)     */
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(1u, fin.frame_count);
    {
        uint8_t buf[512];
        index_of(&fin, buf, sizeof(buf), NULL);
        TEST_ASSERT_NOT_NULL(strstr((char *)buf, "\"t_us\":0")); /* re-anchored */
    }
}

static void mut_target_hard(vdog_segment_config_t *c)
{
    c->duration_target_us = VDOG_SEG_DURATION_HARD_MAX; /* exactly the cap */
}

void test_cutover_hard_cap(void)
{
    vdog_segment_final_t fin;
    uint8_t cut = 9u;

    seg_ready_with(mut_target_hard);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 5000ull, &cut));
    /* just below the hard bound: still lands (rel < target AND < hard)   */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 5000ull + 119999999ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(0u, cut);
    /* crossing 120 s: the hard bound cuts regardless of the target       */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 5000ull + 120000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(1u, cut);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT64(VDOG_SEG_DURATION_HARD_MAX, fin.duration_us);
    TEST_ASSERT_EQUAL_UINT64(119999999ull, fin.last_t_us);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_DURATION, (int)fin.close_reason);
}

static void mut_payload850(vdog_segment_config_t *c)
{
    c->payload_limit = 850ull;
}

void test_cutover_payload_limit(void)
{
    vdog_segment_final_t fin;
    uint8_t cut = 9u;

    seg_ready_with(mut_payload850);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(411u, 1066667ull, &cut)); /* 811 fit */
    TEST_ASSERT_EQUAL_UINT8(0u, cut);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(422u, 1133334ull, &cut)); /* crosses */
    TEST_ASSERT_EQUAL_UINT8(1u, cut);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT64(811ull, fin.payload_bytes);
    TEST_ASSERT_EQUAL_UINT32(2u, fin.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_SIZE, (int)fin.close_reason);
    /* [v2 Q1] the size trigger is a "size" close, never "duration".      */
}

static void mut_frames2(vdog_segment_config_t *c)
{
    c->frame_limit = 2u;
}

/* [R1-M2] A frame that could never fit even an EMPTY segment is a SIZE
 * drop, never a cutover into a segment where it still cannot fit.        */
static void mut_payload500(vdog_segment_config_t *c)
{
    c->payload_limit = 500ull;
}

void test_cutover_oversized_frame_drops_size(void)
{
    vdog_segment_metrics_t m;
    unsigned snap[FFS_OP_COUNT];
    uint8_t cut = 9u;

    seg_ready_with(mut_payload500);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(0u, cut);
    ffs_counters_snapshot(snap);
    /* 600 B > the WHOLE payload_limit: honest size drop, no finalize,
     * no cutover, zero driver traffic for the doomed frame.              */
    TEST_ASSERT_EQUAL_INT(VDOG_SEG_DROPPED_SIZE, app1(600u, 1066667ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(0u, cut);
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(seg_writer()));
    /* the healthy frame after it still lands in the same segment          */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(100u, 1133334ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(1u, m.frames_dropped_size);
    TEST_ASSERT_EQUAL_UINT64(0u, m.cutovers);
    TEST_ASSERT_EQUAL_UINT64(2u, m.frames_retained);
}

void test_cutover_frame_limit(void)
{
    vdog_segment_final_t fin;
    vdog_segment_metrics_t m;
    uint8_t cut = 9u;

    seg_ready_with(mut_frames2);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1066667ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(0u, cut);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1133334ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(1u, cut);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(2u, fin.frame_count);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_SIZE, (int)fin.close_reason);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(1u, m.cutovers);
}

static void mut_index100(vdog_segment_config_t *c)
{
    c->index_limit = 100ull;
}

static void mut_dur_over(vdog_segment_config_t *c)
{
    c->duration_target_us = VDOG_SEG_DURATION_HARD_MAX + 1ull;
}
static void mut_frames_over(vdog_segment_config_t *c)
{
    c->frame_limit = VDOG_SEG_FRAMES_MAX + 1u;
}
static void mut_index_over(vdog_segment_config_t *c)
{
    c->index_limit = VDOG_SEG_INDEX_MAX + 1ull;
}
static void mut_pay_over(vdog_segment_config_t *c)
{
    c->payload_limit = VDOG_SEG_PAYLOAD_MAX + 1ull;
}
static void mut_dim_over(vdog_segment_config_t *c) { c->height = 1601u; }
/* [R1-M2] Minimal viability: a limit under which NO legal frame (>=4 B
 * SOI..EOI) or no shortest index line could ever fit is a CONFIG error at
 * init, never a runtime drop storm (0 stays the "use default" sentinel). */
static void mut_pay_tiny(vdog_segment_config_t *c) { c->payload_limit = 3ull; }
static void mut_index_tiny(vdog_segment_config_t *c) { c->index_limit = 63ull; }
/* [R3-H3] Media v1 §5.3 "at least once a second" is a CEILING: a longer
 * cadence would let unpersisted frames outlive the spec's durability window,
 * so > 1 000 000 us is refused at init instead of silently becoming the
 * append threshold (the old code defaulted 0 to 1 s but accepted larger). */
static void mut_sync_over(vdog_segment_config_t *c)
{
    c->sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX + 1u;
}

void test_cutover_index_limit(void)
{
    vdog_segment_final_t fin;
    uint8_t cut = 9u;

    seg_ready_with(mut_index100);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut)); /* ~75 B  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1066667ull, &cut)); /* crosses */
    TEST_ASSERT_EQUAL_UINT8(1u, cut);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(1u, fin.frame_count);
    TEST_ASSERT_TRUE(fin.index_bytes <= 100ull);
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_SIZE, (int)fin.close_reason);
}

/* [R3-M2] The impossible-fit guard must judge the FRAME-0 form of the index
 * line (seq 0, offset 0, rel_t 0), not the current clip's line. With this
 * 66-byte cap a 434-byte fixture frame is exactly 66 bytes as frame 0
 * ({"v":1,"seq":0,"offset":0,"size":434,"t_us":0,"crc32":"xxxxxxxx"}\n), so
 * the frame CAN fit a segment — but the next frame's current-clip line is
 * 72 bytes (seq 1, offset 434, rel_t 66667) and the old early guard dropped
 * it with SIZE even though it fits as frame 0 of the next clip. */
static void mut_index66(vdog_segment_config_t *c)
{
    c->index_limit = 66ull;
}

void test_cutover_index_cap_frame0_form(void)
{
    vdog_segment_final_t fin;
    vdog_segment_metrics_t m;
    unsigned snap[FFS_OP_COUNT];
    uint8_t cut = 9u;

    seg_ready_with(mut_index66);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    /* frame 0: its frame-0 line is exactly the cap -> lands                */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(434u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(0u, cut);
    /* frame 1: the CURRENT-clip line (72 B) busts the cap, but the frame is
     * representable in a fresh segment -> CUTOVER, never a size drop.      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(435u, 1066667ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(1u, cut);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(1u, fin.frame_count); /* only frame 0          */
    TEST_ASSERT_EQUAL_UINT64(434ull, fin.payload_bytes);
    TEST_ASSERT_EQUAL_UINT64(66ull, fin.index_bytes); /* exactly the cap    */
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_SIZE, (int)fin.close_reason);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(1u, m.cutovers);
    TEST_ASSERT_EQUAL_UINT64(0u, m.frames_dropped_size); /* THE regression   */
    TEST_ASSERT_EQUAL_UINT64(2u, m.frames_retained);
    /* the crossing frame now lives in the new clip as its frame 0          */
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_ACTIVE, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    /* [R8-1] BOTH handoffs wait in the queue, oldest first: the cutover
     * record (peek is stable until consumed [v2 H4]), then the close
     * record — the old single-slot replace silently lost the cutover.  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(1u, fin.frame_count);
    TEST_ASSERT_EQUAL_UINT64(434ull, fin.payload_bytes); /* the CUTOVER clip */
    TEST_ASSERT_EQUAL_INT((int)VDOG_SEG_CLOSE_SIZE, (int)fin.close_reason);
    vdog_segment_finalized_consume(seg_writer());
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_UINT32(1u, fin.frame_count);
    TEST_ASSERT_EQUAL_UINT64(435ull, fin.payload_bytes); /* the close clip   */
    TEST_ASSERT_EQUAL_UINT64(66ull, fin.index_bytes);
    vdog_segment_finalized_consume(seg_writer());
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE,
                          vdog_segment_finalized(seg_writer(), &fin));
    /* and a frame whose FRAME-0 line alone busts the cap is still an
     * honest impossible-fit SIZE drop with zero driver traffic            */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_SEG_DROPPED_SIZE, app1(1000u, 2000000ull, &cut));
    TEST_ASSERT_EQUAL_UINT8(0u, cut);
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(1u, m.frames_dropped_size);
    TEST_ASSERT_EQUAL_UINT64(1u, m.cutovers); /* still the ONE cutover      */
    TEST_ASSERT_EQUAL_UINT64(2u, m.frames_retained); /* the doomed frame
                                                      * landed nowhere      */
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
}

void test_cutover_reason_codes_begin_again(void)
{
    const vdog_seg_close_reason_t reasons[] = {
        VDOG_SEG_CLOSE_DURATION, VDOG_SEG_CLOSE_SIZE, VDOG_SEG_CLOSE_SETTINGS,
        VDOG_SEG_CLOSE_CLOCK_CHANGE, VDOG_SEG_CLOSE_SHUTDOWN,
        VDOG_SEG_CLOSE_OTA
    };
    vdog_segment_final_t fin;
    unsigned i;
    uint8_t cut;

    seg_up_card();
    for (i = 0u; i < sizeof(reasons) / sizeof(reasons[0]); ++i) {
        vdog_segment_config_t c;
        char boot[VDOG_SEG_ID_HEX_CHARS + 1u];
        seg_default_cfg(&c);
        snprintf(boot, sizeof(boot),
                 "000000000000000000000000000000%02x", i);
        strcpy(c.boot_id, boot); /* fresh boot per reason: fresh seq space  */
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_init(seg_writer(), seg_sd(), &c));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull + i, &cut));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_close(seg_writer(), reasons[i]));
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
        TEST_ASSERT_EQUAL_INT((int)reasons[i], (int)fin.close_reason);
        vdog_segment_finalized_consume(seg_writer());
    }
    /* recovery is a 1.7 verdict a LIVE writer may never claim [v2 H3]    */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_RECOVERY));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_segment_close(seg_writer(),
                                             (vdog_seg_close_reason_t)99));
}

/* ---- S — input envelope ---------------------------------------------------- */

void test_s_frame_size_gate(void)
{
    vdog_segment_metrics_t m;
    unsigned snap[FFS_OP_COUNT];
    uint8_t cut;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    ffs_counters_snapshot(snap);
    /* zero-length and over-max frames are SIZE drops decided BEFORE any
     * buffer read or driver call (distinct returns [v2 L2]).             */
    TEST_ASSERT_EQUAL_INT(VDOG_SEG_DROPPED_SIZE,
                          vdog_segment_append(seg_writer(), seg_frame_buf(),
                                              0u, 1ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEG_DROPPED_SIZE,
                          vdog_segment_append(seg_writer(), NULL, 10u, 2ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEG_DROPPED_SIZE,
                          vdog_segment_append(seg_writer(), seg_frame_buf(),
                                              (size_t)VDOG_SEG_FRAME_MAX_BYTES + 1u,
                                              3ull, &cut));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(3u, m.frames_dropped_size);
    TEST_ASSERT_EQUAL_UINT64(0u, m.frames_dropped_ts);
    TEST_ASSERT_EQUAL_UINT64(0u, m.frames_dropped_bad);
}

void test_s_malformed_gate(void)
{
    static const uint8_t junk[6] = { 0x00u, 0x11u, 0x22u, 0x33u, 0x44u, 0xFFu };
    vdog_segment_metrics_t m;
    uint8_t cut;

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    /* SOI/EOI second opinion (the 1.3 validator stays the source of
     * truth): wrong head, wrong tail, too-short all DROPPED_MALFORMED.   */
    TEST_ASSERT_EQUAL_INT(VDOG_SEG_DROPPED_MALFORMED,
                          vdog_segment_append(seg_writer(), junk,
                                              sizeof(junk), 1ull, &cut));
    seg_mkframe(seg_frame_buf(), 400u, 1u);
    seg_frame_buf()[399] = 0x00u;
    TEST_ASSERT_EQUAL_INT(VDOG_SEG_DROPPED_MALFORMED,
                          vdog_segment_append(seg_writer(), seg_frame_buf(),
                                              400u, 2ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_SEG_DROPPED_MALFORMED,
                          vdog_segment_append(seg_writer(), seg_frame_buf(),
                                              3u, 3ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_metrics(seg_writer(), &m));
    TEST_ASSERT_EQUAL_UINT64(3u, m.frames_dropped_bad);
    TEST_ASSERT_EQUAL_UINT64(0u, m.frames_retained);
}

void test_s_limits_gate(void)
{
    vdog_segment_config_t c;

    seg_up_card();
#define REJECT(MUT)                                                             \
    do {                                                                        \
        seg_default_cfg(&c);                                                    \
        MUT(&c);                                                                \
        TEST_ASSERT_EQUAL_INT_MESSAGE(                                          \
            VDOG_ERR_SEG_CONFIG,                                                \
            vdog_segment_init(seg_writer(), seg_sd(), &c), #MUT);               \
    } while (0)
    /* 0 means "use default" (frozen policy); OUT-of-range rejects:       */
    REJECT(mut_dur_over);
    REJECT(mut_pay_over);
    REJECT(mut_frames_over);
    REJECT(mut_index_over);
    REJECT(mut_dim_over);
    REJECT(mut_pay_tiny);   /* [R1-M2] no frame could ever fit            */
    REJECT(mut_index_tiny); /* [R1-M2] no index line could ever fit       */
    REJECT(mut_sync_over);  /* [R3-H3] cadence ceiling is 1 s             */
#undef REJECT
    /* bounds themselves are inclusive */
    seg_default_cfg(&c);
    c.duration_target_us = VDOG_SEG_DURATION_HARD_MAX;
    c.payload_limit = VDOG_SEG_PAYLOAD_MAX;
    c.frame_limit = VDOG_SEG_FRAMES_MAX;
    c.height = VDOG_SEG_DIM_MAX;
    c.sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX; /* [R3-H3] the
                                                            * ceiling fits  */
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
    /* 0 still means "take the documented default" (never "no ceiling")    */
    seg_default_cfg(&c);
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_init(seg_writer(), seg_sd(), &c));
}

void test_s_init_envelope(void)
{
    vdog_segment_config_t c;

    seg_up_card();
    seg_default_cfg(&c);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_segment_init(NULL, seg_sd(), &c));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_segment_init(seg_writer(), NULL, &c));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_segment_init(seg_writer(), seg_sd(), NULL));
    c.now_us = NULL;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_segment_init(seg_writer(), seg_sd(), &c));
    c.now_us = ffs_now_us;

    strcpy(c.device_id, "0123456789ABCDEF0123456789abcdef"); /* uppercase */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_CONFIG,
                          vdog_segment_init(seg_writer(), seg_sd(), &c));
    strcpy(c.device_id, "0123456789abcdef0123456789abcdef");
    c.width = 0u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_CONFIG,
                          vdog_segment_init(seg_writer(), seg_sd(), &c));
    c.width = VDOG_SEG_DIM_MAX + 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_CONFIG,
                          vdog_segment_init(seg_writer(), seg_sd(), &c));
    c.width = 64u;
    c.nominal_fps = VDOG_SEG_FPS_MAX + 1u;
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_CONFIG,
                          vdog_segment_init(seg_writer(), seg_sd(), &c));
    c.nominal_fps = 15u;
    c.firmware_version = "bad version!"; /* '!' outside [0-9A-Za-z._+-]    */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_CONFIG,
                          vdog_segment_init(seg_writer(), seg_sd(), &c));
    c.firmware_version = "0.1.0";
    c.clock.source = VDOG_SEG_CLOCK_PHONE; /* phone must pair utc+unc      */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_CONFIG,
                          vdog_segment_init(seg_writer(), seg_sd(), &c));
    c.clock.source = VDOG_SEG_CLOCK_UNKNOWN;
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_init(seg_writer(), seg_sd(), &c));
}

void test_s_state_machine(void)
{
    vdog_segment_final_t fin;
    uint8_t cut;
    unsigned snap[FFS_OP_COUNT];

    seg_up_card();
    ffs_counters_snapshot(snap);
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE,
                          vdog_segment_append(seg_writer(), seg_frame_buf(),
                                              400u, 0ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE, vdog_segment_sync(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE,
                          vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_STATE, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_SEGMENT_IDLE, vdog_segment_state(seg_writer()));
    TEST_ASSERT_EQUAL_INT(0, ffs_any_call_since(snap)); /* zero media I/O   */
}

void test_s_id_validators(void)
{
    TEST_ASSERT_TRUE(
        vdog_segment_valid_hex_id("0123456789abcdef0123456789abcdef", 32u));
    /* the 41-char CLIP id carries '-', so it is NOT a valid hex id:
     * the writer validates the two halves separately (internal) */
    TEST_ASSERT_FALSE(
        vdog_segment_valid_hex_id("b8923b565f8f13e7a4938196677b17b0-00000000",
                                  VDOG_SEG_ID_CHARS));
    TEST_ASSERT_EQUAL_INT(0, vdog_segment_valid_hex_id(
        "b8923B565f8f13e7a4938196677b17b0-00000000", VDOG_SEG_ID_CHARS));
    TEST_ASSERT_EQUAL_INT(0, vdog_segment_valid_hex_id(
        "b8923b565f8f13e7a4938196677b17b0-0000000", 40u));    /* too short */
    TEST_ASSERT_EQUAL_INT(0, vdog_segment_valid_hex_id(
        "b8923b565f8f13e7a4938196677b17b0-000000000", 42u));  /* too long  */
    TEST_ASSERT_EQUAL_INT(0, vdog_segment_valid_hex_id(
        "b8923b565f8f13e7a4938196677b17b0x00000000", VDOG_SEG_ID_CHARS));
    TEST_ASSERT_EQUAL_INT(0, vdog_segment_valid_hex_id(NULL, 32u));
}

void test_s_label_clock_validators(void)
{
    TEST_ASSERT_TRUE(vdog_segment_valid_label("0.1.0"));
    TEST_ASSERT_TRUE(vdog_segment_valid_label("aZ0.9_+-x"));
    TEST_ASSERT_EQUAL_INT(0, vdog_segment_valid_label(""));
    TEST_ASSERT_EQUAL_INT(0, vdog_segment_valid_label("bad version!"));
    TEST_ASSERT_EQUAL_INT(0, vdog_segment_valid_label("0.1.0 "));
    {
        char big[VDOG_SEG_VERSION_STR_MAX + 2u];
        memset(big, 'a', sizeof(big) - 1u);
        big[VDOG_SEG_VERSION_STR_MAX + 1u] = '\0'; /* 4097 chars: refuse   */
        TEST_ASSERT_EQUAL_INT(0, vdog_segment_valid_label(big));
        big[VDOG_SEG_VERSION_STR_MAX] = '\0';      /* 4096 = cap: accept   */
        TEST_ASSERT_TRUE(vdog_segment_valid_label(big));
    }
    TEST_ASSERT_TRUE(vdog_segment_valid_clock_utc("2026-01-02T03:04:05.678Z"));
    /* [R1-M1 calendar] the REAL Gregorian rules, boundary years included */
    TEST_ASSERT_TRUE(vdog_segment_valid_clock_utc("2000-02-29T00:00:00.000Z"));
    TEST_ASSERT_TRUE(vdog_segment_valid_clock_utc("2024-02-29T23:59:59.999Z"));
    TEST_ASSERT_EQUAL_INT(0,
        vdog_segment_valid_clock_utc("2025-02-29T00:00:00.000Z"));
    TEST_ASSERT_EQUAL_INT(0,
        vdog_segment_valid_clock_utc("2100-02-29T00:00:00.000Z"));
    TEST_ASSERT_EQUAL_INT(0,
        vdog_segment_valid_clock_utc("2024-02-30T00:00:00.000Z"));
    TEST_ASSERT_EQUAL_INT(0,
        vdog_segment_valid_clock_utc("2024-13-01T00:00:00.000Z"));
    TEST_ASSERT_EQUAL_INT(0,
        vdog_segment_valid_clock_utc("2024-01-01T24:00:00.000Z"));
    TEST_ASSERT_EQUAL_INT(0,
        vdog_segment_valid_clock_utc("2024-01-01T00:60:00.000Z"));
    TEST_ASSERT_EQUAL_INT(0,
        vdog_segment_valid_clock_utc("2024-01-01T00:00:60.000Z"));
    TEST_ASSERT_EQUAL_INT(0, vdog_segment_valid_clock_utc(NULL));
    TEST_ASSERT_EQUAL_INT(0,
        vdog_segment_valid_clock_utc("2026-01-02 03:04:05.678Z"));
    TEST_ASSERT_EQUAL_INT(0,
        vdog_segment_valid_clock_utc("2026-01-02T03:04:05.678"));
    TEST_ASSERT_EQUAL_INT(0, vdog_segment_valid_clock_utc("x"));
    {
        vdog_seg_clock_t ck;
        memset(&ck, 0, sizeof(ck));
        TEST_ASSERT_EQUAL_INT(VDOG_OK,
                              vdog_segment_validate_clock(&ck)); /* unknown */
        ck.source = VDOG_SEG_CLOCK_PHONE;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_CLOCK,
                              vdog_segment_validate_clock(&ck));
        strcpy(ck.start_utc, "2026-01-02T03:04:05.678Z");
        ck.has_utc = 1u;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_CLOCK,
                              vdog_segment_validate_clock(&ck));
        ck.uncertainty_ms = 250ull; /* nullity pairing is bidirectional    */
        ck.has_uncertainty = 1u;
        TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_validate_clock(&ck));
        ck.uncertainty_ms = VDOG_SEG_UINT53_MAX + 1ull;
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_SEG_CLOCK,
                              vdog_segment_validate_clock(&ck));
    }
}

void test_s_final_path_builder(void)
{
    vdog_segment_final_t fin;
    uint8_t cut;
    char path[VDOG_SD_PATH_MAX + 1u];

    seg_up_card();
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_begin(seg_writer()));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, app1(400u, 1000000ull, &cut));
    TEST_ASSERT_EQUAL_INT(VDOG_OK,
                          vdog_segment_close(seg_writer(), VDOG_SEG_CLOSE_SHUTDOWN));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_finalized(seg_writer(), &fin));
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_final_path(&fin, "video.mjpg",
                                                           path, sizeof(path)));
    {
        char want[VDOG_SD_PATH_MAX + 1u];
        strcpy(want, fin.clip_dir);
        strcat(want, "/video.mjpg");
        TEST_ASSERT_EQUAL_STRING(want, path);
    }
    TEST_ASSERT_EQUAL_INT(VDOG_OK, vdog_segment_final_path(&fin, "frames.jsonl",
                                                           path, sizeof(path)));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_segment_final_path(&fin, "video.mjpg", path, 4u));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_segment_final_path(NULL, "video.mjpg", path,
                                                  sizeof(path)));
    /* [R1-L4] The builder is 1.6's only path source: separators, dot
     * components and a non-absolute/empty clip_dir never compose.        */
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_segment_final_path(&fin, "a/b", path,
                                                  sizeof(path)));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_segment_final_path(&fin, "a\\b", path,
                                                  sizeof(path)));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_segment_final_path(&fin, ".", path,
                                                  sizeof(path)));
    TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                          vdog_segment_final_path(&fin, "..", path,
                                                  sizeof(path)));
    {
        vdog_segment_final_t bad = fin;
        bad.clip_dir[0] = '\0';
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                              vdog_segment_final_path(&bad, "video.mjpg", path,
                                                      sizeof(path)));
        strcpy(bad.clip_dir, "vdog/v1/clips/x"); /* relative: refused     */
        TEST_ASSERT_EQUAL_INT(VDOG_ERR_INVALID_ARG,
                              vdog_segment_final_path(&bad, "video.mjpg", path,
                                                      sizeof(path)));
    }
}
