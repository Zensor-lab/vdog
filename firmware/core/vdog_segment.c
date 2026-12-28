/*
 * vdog portable indexed segment writer implementation (package 1.5,
 * plan §4 — docs/plans/1.5-assignment.md). Pure C11: includes only
 * <string.h> plus its own headers; the card is reached exclusively
 * through the package 1.4 vdog_sd core (QUALIFIED gate, hygiene,
 * chunking, handles all stay single-owner there). No allocation, no
 * threads: calls mutating one context are externally serialized, the
 * same contract the capture core documents.
 */
#include "vdog_segment.h"

#include <string.h>

/* ---- tiny local helpers -------------------------------------------------- */

static int seg_ieq(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    while (*a != '\0' && *b != '\0') {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'Z') { ca = (char)(ca - 'A' + 'a'); }
        if (cb >= 'A' && cb <= 'Z') { cb = (char)(cb - 'A' + 'a'); }
        if (ca != cb) { return 0; }
        ++a; ++b;
    }
    return *a == '\0' && *b == '\0';
}

static size_t seg_strlen(const char *s)
{
    return strlen(s);
}

static void seg_itoa_u64(uint64_t v, char *out /* >= 21 bytes */)
{
    char tmp[21];
    uint32_t n = 0u;
    do {
        tmp[n++] = (char)('0' + (char)(v % 10u));
        v /= 10u;
    } while (v != 0u);
    while (n != 0u) {
        *out++ = tmp[--n];
    }
    *out = '\0';
}

static void seg_hex32_lower(uint32_t v, char out[9])
{
    static const char digits[] = "0123456789abcdef";
    int i;
    for (i = 0; i < 8; ++i) {
        out[i] = digits[(int)((v >> (28 - (4 * i))) & 0xFu)];
    }
    out[8] = '\0';
}

/* ---- exposed validators (plan v2 M1 / L1 / P-series) --------------------- */

int vdog_segment_valid_hex_id(const char *s, size_t n)
{
    size_t i;
    if (s == NULL) {
        return 0;
    }
    for (i = 0u; i < n; ++i) {
        const char c = s[i];
        const int ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) {
            return 0;
        }
    }
    return s[n] == '\0';
}

int vdog_segment_valid_label(const char *s)
{
    size_t i;
    if (s == NULL) {
        return 0;
    }
    for (i = 0u; s[i] != '\0'; ++i) {
        if (i >= VDOG_SEG_VERSION_STR_MAX) {
            return 0;
        }
        const char c = s[i];
        const int ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                       (c >= 'a' && c <= 'z') || c == '.' || c == '_' ||
                       c == '+' || c == '-';
        if (!ok) {
            return 0;
        }
    }
    return i >= 1u;
}

static int seg_days_in_month(unsigned m, unsigned y)
{
    static const uint8_t days[12] = {31u, 28u, 31u, 30u, 31u, 30u,
                                     31u, 31u, 30u, 31u, 30u, 31u};
    if (m == 2u) {
        const uint8_t leap = (uint8_t)(((y % 4u == 0u) && (y % 100u != 0u)) ||
                                       (y % 400u == 0u));
        return (int)(28u + leap);
    }
    if (m < 1u || m > 12u) {
        return 0;
    }
    return (int)days[m - 1u];
}

static int seg_digits(const char *s, size_t pos, size_t count, unsigned *out)
{
    unsigned v = 0u;
    size_t i;
    for (i = 0u; i < count; ++i) {
        const char c = s[pos + i];
        if (c < '0' || c > '9') {
            return 0;
        }
        v = (v * 10u) + (unsigned)(c - '0');
    }
    *out = v;
    return 1;
}

int vdog_segment_valid_clock_utc(const char *s)
{
    unsigned y, mo, d, h, mi, sec, ms;

    if (s == NULL || seg_strlen(s) != VDOG_SEG_CLOCK_UTC_CHARS) {
        return 0;
    }
    /* YYYY-MM-DDTHH:MM:SS.mmmZ — fixed layout, REAL calendar (M1):
     * Feb 30, month 13, 60th second all refused. */
    if (s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' ||
        s[16] != ':' || s[19] != '.' || s[23] != 'Z') {
        return 0;
    }
    if (!seg_digits(s, 0, 4, &y) || !seg_digits(s, 5, 2, &mo) ||
        !seg_digits(s, 8, 2, &d) || !seg_digits(s, 11, 2, &h) ||
        !seg_digits(s, 14, 2, &mi) || !seg_digits(s, 17, 2, &sec) ||
        !seg_digits(s, 20, 3, &ms)) {
        return 0;
    }
    if (y < 1970u || mo < 1u || mo > 12u) {
        return 0;
    }
    if (d < 1u || d > (unsigned)seg_days_in_month(mo, y)) {
        return 0;
    }
    if (h > 23u || mi > 59u || sec > 59u || ms > 999u) {
        return 0;
    }
    return 1;
}

int vdog_segment_validate_clock(const vdog_seg_clock_t *clock)
{
    if (clock == NULL) {
        return VDOG_ERR_SEG_CLOCK;
    }
    switch (clock->source) {
        case VDOG_SEG_CLOCK_UNKNOWN:
            /* strict nullity pairing: BOTH absent */
            if (clock->has_utc != 0u || clock->has_uncertainty != 0u) {
                return VDOG_ERR_SEG_CLOCK;
            }
            return VDOG_OK;
        case VDOG_SEG_CLOCK_PHONE:
        case VDOG_SEG_CLOCK_SNTP:
            /* strict nullity pairing: BOTH present */
            if (clock->has_utc == 0u || clock->has_uncertainty == 0u) {
                return VDOG_ERR_SEG_CLOCK;
            }
            if (!vdog_segment_valid_clock_utc(clock->start_utc)) {
                return VDOG_ERR_SEG_CLOCK;
            }
            if (clock->uncertainty_ms > VDOG_SEG_UINT53_MAX) {                return VDOG_ERR_SEG_CLOCK;
            }
            return VDOG_OK;
        default:
            return VDOG_ERR_SEG_CLOCK;
    }
}

/* ---- config defaults + validation ---------------------------------------- */

void vdog_segment_config_default(vdog_segment_config_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->width = 640u;
    cfg->height = 480u;
    cfg->nominal_fps = 15u;
    cfg->jpeg_quality = 12u;
    cfg->clock.source = VDOG_SEG_CLOCK_UNKNOWN;
    /* 0-limit fields select the documented defaults at init. */
}

static int seg_limits_valid(vdog_segment_config_t *c)
{
    if (c->duration_target_us == 0u) {
        c->duration_target_us = VDOG_SEG_DURATION_TARGET_D;
    }
    if (c->payload_limit == 0u) {
        c->payload_limit = VDOG_SEG_PAYLOAD_MAX;
    }
    if (c->frame_limit == 0u) {
        c->frame_limit = VDOG_SEG_FRAMES_MAX;
    }
    if (c->index_limit == 0u) {
        c->index_limit = VDOG_SEG_INDEX_MAX;
    }
    if (c->sync_period_us == 0u) {
        c->sync_period_us = (uint32_t)VDOG_SEG_SYNC_PERIOD_D;
    }
    if (c->sync_retry_limit == 0u) {
        c->sync_retry_limit = VDOG_SEG_SYNC_RETRY_D;
    }
    if (c->duration_target_us > VDOG_SEG_DURATION_HARD_MAX) {
        return 0;
    }
    /* [R3-H3] Media v1 §5.3 is a CEILING ("at least once a second"), not a
     * suggestion: a longer cadence would let unpersisted frames accumulate
     * past the spec's durability window, so anything above 1 000 000 us is
     * a configuration error at init — never a runtime threshold. */
    if (c->sync_period_us > (uint32_t)VDOG_SEG_SYNC_PERIOD_MAX) {
        return 0;
    }
    if (c->payload_limit > VDOG_SEG_PAYLOAD_MAX ||
        c->frame_limit > VDOG_SEG_FRAMES_MAX ||
        c->index_limit > VDOG_SEG_INDEX_MAX) {
        return 0;
    }
    /* [R1-M2] Minimal viability: a config under which NO legal frame
     * (>=4 B SOI..EOI) or no shortest-possible index line could ever
     * fit is a config error at init, not a runtime drop storm. */
    if (c->payload_limit < 4u || c->index_limit < 64u ||
        c->frame_limit < 1u) {
        return 0;
    }
    if (c->capture_order_start > VDOG_SEG_UINT53_MAX) {
        return 0;
    }
    return 1;
}

int vdog_segment_init(vdog_segment_t *w, vdog_sd_t *sd,
                      const vdog_segment_config_t *cfg)
{
    if (w == NULL || sd == NULL || cfg == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* The sd core must be configured (prefix readable) before the
     * writer can prove it will only ever emit media-v1 paths; the
     * QUALIFIED gate itself is enforced by vdog_sd on every call. */
    if (vdog_sd_state(sd) == VDOG_SD_UNINIT || sd->cfg.record_prefix == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* [B3-2] (lead-ratified): the recording prefix may be EITHER the
     * storage root "/vdog/v1/" — the Stage 1.6 mode, where the catalog
     * owns <root>catalog.jsonl and the writer keeps the clips tree — OR
     * today's clips tree "/vdog/v1/clips/" (100 % of the Stage 1.5
     * suites keep running unchanged). Anything else is a foreign tree
     * and the writer refuses to emit media-v1 paths into it. */
    if (!seg_ieq(sd->cfg.record_prefix, VDOG_SEG_CLIP_PREFIX) &&
        !seg_ieq(sd->cfg.record_prefix, "/vdog/v1/")) {
        return VDOG_ERR_SEG_CONFIG; /* foreign prefix: not a media tree   */
    }
    if (cfg->now_us == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (!vdog_segment_valid_hex_id(cfg->device_id, VDOG_SEG_ID_HEX_CHARS) ||
        !vdog_segment_valid_hex_id(cfg->boot_id, VDOG_SEG_ID_HEX_CHARS)) {
        return VDOG_ERR_SEG_CONFIG;
    }
    if (cfg->width < 1u || cfg->width > VDOG_SEG_DIM_MAX ||
        cfg->height < 1u || cfg->height > VDOG_SEG_DIM_MAX ||
        cfg->nominal_fps < 1u || cfg->nominal_fps > VDOG_SEG_FPS_MAX) {
        return VDOG_ERR_SEG_CONFIG; /* DIRECT bound (plan v2 L1)           */
    }
    if (!vdog_segment_valid_label(cfg->firmware_version) ||
        !vdog_segment_valid_label(cfg->hardware_revision)) {
        return VDOG_ERR_SEG_CONFIG;
    }
    if (cfg->map_clock == NULL &&
        vdog_segment_validate_clock(&cfg->clock) != VDOG_OK) {
        return VDOG_ERR_SEG_CONFIG; /* the static mapping is what ships    */
    }
    memset(w, 0, sizeof(*w));
    w->cfg = *cfg;
    if (!seg_limits_valid(&w->cfg)) {
        memset(w, 0, sizeof(*w));
        return VDOG_ERR_SEG_CONFIG;
    }
    w->sd = sd;
    w->state = VDOG_SEGMENT_IDLE;
    w->inited = 1u;
    return VDOG_OK;
}

/* ---- path + serialization helpers ---------------------------------------- */

static int seg_child(const vdog_segment_t *w, const char *name, char *out,
                     size_t cap)
{
    const size_t dl = seg_strlen(w->clip_dir);
    const size_t nl = seg_strlen(name);
    if (dl + 1u + nl + 1u > cap) {
        return 0;
    }
    memcpy(out, w->clip_dir, dl);
    out[dl] = '/';
    memcpy(out + dl + 1u, name, nl + 1u);
    return 1;
}

#define ACTIVE_NAME      "active.json"
#define ACTIVE_TMP_NAME  "active.json.tmp"
#define PAYLOAD_NAME     "video.mjpg.part"
#define INDEX_NAME       "frames.jsonl.part"

/* The active.json serializer: streams the byte-exact record through a
 * fixed 512-byte accumulator (plan v2 M1: NO multi-KiB stack buffer on
 * the target) into either an open handle or a measure-only sink. Key
 * order is the frozen fixture order; the record is compact single-line
 * JSON with one trailing newline. */
typedef struct {
    const vdog_segment_t *w;
    const vdog_sd_handle_t *h; /* NULL => measure only */
    char acc[VDOG_SEG_LINE_MAX];
    uint32_t n;
    uint64_t total;
    int err;
} act_t;

static void act_flush(act_t *o)
{
    if (o->err != 0 || o->n == 0u) {
        return;
    }
    if (o->h == NULL) {
        o->n = 0u; /* measure mode */
        return;
    }
    {
        uint32_t written = 0u;
        const int rc = vdog_sd_write(o->w->sd, o->h, (const uint8_t *)o->acc,
                                     o->n, &written);
        if (rc != VDOG_OK || written != o->n) {
            o->err = VDOG_ERR_SEG_ACTIVE_PUBLISH;
        }
        o->n = 0u;
    }
}

/* [R3-B1] Every loop here is ERROR-CLOSED: once act_flush() has set err,
 * serialization STOPS on the spot (the accumulator no longer drains, so a
 * plain "copy until len is 0" would spin forever copying zero bytes and
 * append would never return to run publication rollback). The zero-take
 * case is additionally a hard fault of its own: the accumulator must never
 * be full-and-not-flushed while healthy. */
static void act_put(act_t *o, const char *s, size_t len)
{
    while (len != 0u && o->err == 0) {
        const size_t room = (size_t)(VDOG_SEG_LINE_MAX - o->n);
        const size_t take = (room > len) ? len : room;
        if (take == 0u) {
            act_flush(o); /* full accumulator: commit and keep going      */
            if (o->n != 0u && o->err == 0) {
                o->err = VDOG_ERR_SEG_ACTIVE_PUBLISH; /* never drained    */
                return;
            }
            continue;
        }
        memcpy(o->acc + o->n, s, take);
        o->n += (uint32_t)take;
        o->total += take;
        s += take;
        len -= take;
        if (o->n == (uint32_t)VDOG_SEG_LINE_MAX) {
            act_flush(o);
        }
    }
}

static void act_str(act_t *o, const char *s)
{
    act_put(o, s, seg_strlen(s));
}

static void act_u64(act_t *o, uint64_t v)
{
    char tmp[21];
    seg_itoa_u64(v, tmp);
    act_str(o, tmp);
}

static const char *seg_clock_source_name(vdog_seg_clock_src_t src)
{
    switch (src) {
        case VDOG_SEG_CLOCK_PHONE: return "phone";
        case VDOG_SEG_CLOCK_SNTP:  return "sntp";
        default:                   return "unknown";
    }
}

static void act_emit_active(act_t *o, const vdog_segment_t *w,
                            uint64_t capture_order, uint64_t start_boot_us,
                            const vdog_seg_clock_t *clk)
{
    act_str(o, "{\"v\":1,\"device_id\":\"");
    act_str(o, w->cfg.device_id);
    act_str(o, "\",\"boot_id\":\"");
    act_str(o, w->cfg.boot_id);
    act_str(o, "\",\"clip_id\":\"");
    act_str(o, w->clip_id);
    act_str(o, "\",\"capture_order\":");
    act_u64(o, capture_order);
    act_str(o, ",\"firmware_version\":\"");
    act_str(o, w->cfg.firmware_version);
    act_str(o, "\",\"hardware_revision\":\"");
    act_str(o, w->cfg.hardware_revision);
    act_str(o, "\",\"profile\":{\"width\":");
    act_u64(o, (uint64_t)w->cfg.width);
    act_str(o, ",\"height\":");
    act_u64(o, (uint64_t)w->cfg.height);
    act_str(o, ",\"nominal_fps\":");
    act_u64(o, (uint64_t)w->cfg.nominal_fps);
    act_str(o, ",\"jpeg_quality\":");
    act_u64(o, (uint64_t)w->cfg.jpeg_quality);
    act_str(o, "},\"clock\":{\"source\":\"");
    act_str(o, seg_clock_source_name(clk->source));
    act_str(o, "\",\"start_utc\":");
    if (clk->has_utc != 0u) {
        act_str(o, "\"");
        act_str(o, clk->start_utc);
        act_str(o, "\"");
    } else {
        act_str(o, "null");
    }
    act_str(o, ",\"uncertainty_ms\":");
    if (clk->has_uncertainty != 0u) {
        act_u64(o, clk->uncertainty_ms);
    } else {
        act_str(o, "null");
    }
    act_str(o, "},\"start_boot_us\":");
    act_u64(o, start_boot_us);
    act_str(o, "}\n");
}

/* The frame index line, media §3 byte-exact compact form. Returns the
 * line length (incl. newline) or 0 if even the worst case overflowed
 * the 512-byte contract bound (checked by the caller BEFORE any
 * append — the boundary then triggers the index-size cutover). */
static uint32_t build_index_line(char *buf, uint32_t cap, uint32_t seq,
                                 uint64_t offset, uint32_t size,
                                 uint64_t t_us, uint32_t crc)
{
    /* {"v":1,"seq":N,"offset":N,"size":N,"t_us":N,"crc32":"8hex"}\n */
    uint32_t need = 8u /* {"v":1,  */ + 8u /* "seq": */ + 10u + 1u +
                    10u /* "offset": */ + 20u + 1u + 8u /* "size": */ + 10u +
                    1u + 8u /* "t_us": */ + 20u + 1u + 10u /* "crc32":" */ +
                    8u + 2u /* "} */ + 1u /* \n */ + 2u;
    uint32_t n = 0u;
    char num[21];
    char hex[9];
    if (need > cap) {
        return 0u;
    }
#define LINE_PUT(s)                                                             \
    do {                                                                        \
        const char *sp_ = (s);                                                  \
        const uint32_t sl_ = (uint32_t)seg_strlen(sp_);                         \
        memcpy(buf + n, sp_, sl_);                                              \
        n += sl_;                                                               \
    } while (0)
    LINE_PUT("{\"v\":1,\"seq\":");
    seg_itoa_u64((uint64_t)seq, num);
    LINE_PUT(num);
    LINE_PUT(",\"offset\":");
    seg_itoa_u64(offset, num);
    LINE_PUT(num);
    LINE_PUT(",\"size\":");
    seg_itoa_u64((uint64_t)size, num);
    LINE_PUT(num);
    LINE_PUT(",\"t_us\":");
    seg_itoa_u64(t_us, num);
    LINE_PUT(num);
    LINE_PUT(",\"crc32\":\"");
    seg_hex32_lower(crc, hex);
    LINE_PUT(hex);
    LINE_PUT("\"}\n");
#undef LINE_PUT
    return (n <= cap) ? n : 0u;
}

/* Resolve THIS segment's clock snapshot (plan v2 H2). */
static int resolve_clock(vdog_segment_t *w, uint64_t start_boot_us)
{
    if (w->cfg.map_clock != NULL) {
        vdog_seg_clock_t fresh;
        memset(&fresh, 0, sizeof(fresh));
        if (w->cfg.map_clock(w->cfg.map_clock_ctx, start_boot_us, &fresh) !=
            VDOG_OK) {
            return VDOG_ERR_SEG_CLOCK;
        }
        if (vdog_segment_validate_clock(&fresh) != VDOG_OK) {
            return VDOG_ERR_SEG_CLOCK;
        }
        w->clock_snap = fresh;
        return VDOG_OK;
    }
    /* No hook: a phone/sntp mapping is NEVER reused beyond its first
     * segment (stale UTC across an auto-cutover is a lie — plan v2
     * H2). Unknown stays legal indefinitely. */
    if (w->segments_published > 0u &&
        w->cfg.clock.source != VDOG_SEG_CLOCK_UNKNOWN) {
        return VDOG_ERR_SEG_CLOCK;
    }
    w->clock_snap = w->cfg.clock;
    return VDOG_OK;
}

/* ---- artifact disposal + fault plumbing ----------------------------------- */

/* Close the segment's open handles (flushed only when asked — the
 * plan v2 B2 order is flush, CLOSE, then any remove/rename).
 * [R3-H1] Returns the FIRST failing vdog_sd verdict (VDOG_OK when both
 * closes answered OK, including when nothing was open): a failed close is a
 * durability verdict in its own right — the volume commits dirty bytes
 * during the close — and a FATAL one takes the whole SD session with it.
 * Discarding it would let finalize publish a handoff record for bytes the
 * card never acknowledged. CALLERS THAT ARE ALREADY CLEANING UP (dispose,
 * fault, abort) keep discarding it; finalize must not. */
static int close_handles(vdog_segment_t *w, uint8_t flush_first)
{
    int rc = VDOG_OK;

    if (w->ph_open) {
        if (flush_first) {
            (void)vdog_sd_flush(w->sd, &w->ph);
        }
        {
            const int c = vdog_sd_close(w->sd, &w->ph);
            if (c != VDOG_OK && rc == VDOG_OK) {
                rc = c;
            }
        }
        w->ph_open = 0u; /* the sd core always frees the slot              */
    }
    if (w->ih_open) {
        if (flush_first) {
            (void)vdog_sd_flush(w->sd, &w->ih);
        }
        {
            const int c = vdog_sd_close(w->sd, &w->ih);
            if (c != VDOG_OK && rc == VDOG_OK) {
                rc = c;
            }
        }
        w->ih_open = 0u;
    }
    return rc;
}

static void remove_one(vdog_segment_t *w, const char *path)
{
    unsigned attempt;
    int rc = VDOG_ERR_INVALID_ARG;
    for (attempt = 0u; attempt < 2u; ++attempt) {
        rc = vdog_sd_remove(w->sd, path);
        if (rc == VDOG_OK || rc == VDOG_ERR_SD_NOT_FOUND) {
            return; /* gone (or never landed): both are clean           */
        }
    }
    w->m.stray_artifacts += 1u; /* 1.7 owns the residue; state stays honest       */
    (void)rc;
}

/* Remove ONLY what THIS segment created, in the safe order: close
 * first (B2), files before the directory (a non-empty directory
 * refuses and is recorded as a stray). */
static void dispose_created(vdog_segment_t *w)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    (void)close_handles(w, 0u);
    if (w->made_payload && seg_child(w, PAYLOAD_NAME, path, sizeof(path))) {
        remove_one(w, path);
    }
    if (w->made_index && seg_child(w, INDEX_NAME, path, sizeof(path))) {
        remove_one(w, path);
    }
    if (w->made_active && seg_child(w, ACTIVE_NAME, path, sizeof(path))) {
        remove_one(w, path);
    }
    if (w->made_tmp && seg_child(w, ACTIVE_TMP_NAME, path, sizeof(path))) {
        remove_one(w, path);
    }
    if (w->made_dir) {
        remove_one(w, w->clip_dir);
    }
    w->made_dir = 0u;
    w->made_tmp = 0u;
    w->made_active = 0u;
    w->made_payload = 0u;
    w->made_index = 0u;
    w->published = 0u;
}

static void enter_fault(vdog_segment_t *w)
{
    (void)close_handles(w, 0u);
    /* Conservative: after a fault the next publish re-walks the prefix
     * (EXISTS is OK), so a remount in between cannot be missed. */
    w->prefix_ready = 0u;
    w->state = VDOG_SEGMENT_FAULT;
}

/* Open the two .part files (exclusive-new: an existing name means the
 * ID was NOT free and is refused, never truncated over). */
static int open_parts(vdog_segment_t *w)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    char ipath[VDOG_SD_PATH_MAX + 1u];
    int rc;

    if (!seg_child(w, PAYLOAD_NAME, path, sizeof(path)) ||
        !seg_child(w, INDEX_NAME, ipath, sizeof(ipath))) {
        return VDOG_ERR_SEG_ACTIVE_PUBLISH;
    }
    rc = vdog_sd_open_recording(w->sd, path, 1u, 1u, &w->ph);
    if (rc != VDOG_OK) {
        return (rc == VDOG_ERR_SD_EXISTS) ? VDOG_ERR_SEG_ID_EXISTS : rc;
    }
    w->made_payload = 1u;
    w->ph_open = 1u;
    rc = vdog_sd_open_recording(w->sd, ipath, 1u, 1u, &w->ih);
    if (rc != VDOG_OK) {
        return (rc == VDOG_ERR_SD_EXISTS) ? VDOG_ERR_SEG_ID_EXISTS : rc;
    }
    w->made_index = 1u;
    w->ih_open = 1u;
    return VDOG_OK;
}

/* ---- frame-0 publication (plan v2 M2: begin() itself is disk-free) ------ */

/* Publish active.json atomically: ensure the prefix tree once, mkdir
 * the clip dir (fail closed on EXISTS — media §5.1 "reject existing
 * IDs"), stream the record into <dir>/active.json.tmp in fixed
 * ≤512-byte chunks (NO multi-KiB stack buffer on the ESP32-S3 [v2
 * M1]), SYNC + CLOSE the tmp handle FIRST (plan v2 B2 — the pinned
 * target has FF_FS_LOCK=0: renaming an OPEN file is silent
 * corruption), then rename it into place. The exact record length is
 * computed BEFORE the first open [v2 M1]: over 16 384 B is refused
 * with ZERO tmp driver calls — never truncated, never partial. */
static int publish_active(vdog_segment_t *w, uint64_t start_boot_us)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    char final[VDOG_SD_PATH_MAX + 1u];
    act_t out;
    vdog_sd_handle_t th;
    int rc;

    if (!seg_child(w, ACTIVE_TMP_NAME, path, sizeof(path)) ||
        !seg_child(w, ACTIVE_NAME, final, sizeof(final))) {
        return VDOG_ERR_SEG_ACTIVE_PUBLISH;
    }
    if (w->prefix_ready == 0u) {
        rc = vdog_sd_ensure_prefix(w->sd);
        if (rc != VDOG_OK) {
            return (rc == VDOG_ERR_SD_NOT_QUALIFIED) ? VDOG_ERR_SEG_STATE
                                                      : VDOG_ERR_SEG_ACTIVE_PUBLISH;
        }
        /* [B3-2] Storage-root mode: the recording gate is the ROOT
         * ("/vdog/v1/"), so the clips tree is the one directory this
         * writer must create before a clip dir can exist beneath it. The
         * pinned mkdir primitive is non-recursive and the parent is not
         * guaranteed by the gate, so create it explicitly; EXISTS is the
         * ordinary answer from the second segment onward [v2 B3]. The
         * name is the clip dir's own parent — derived from the frozen
         * builder's output, never from string guessing. */
        if (!seg_ieq(w->sd->cfg.record_prefix, VDOG_SEG_CLIP_PREFIX)) {
            char clips[VDOG_SD_PATH_MAX + 1u];
            size_t dl = seg_strlen(w->clip_dir);
            size_t par = dl;

            while (par > 0u && w->clip_dir[par - 1u] != '/') {
                par--;
            }
            if (par < 2u || par - 1u > VDOG_SD_PATH_MAX) {
                return VDOG_ERR_SEG_ACTIVE_PUBLISH; /* unrepresentable */
            }
            memcpy(clips, w->clip_dir, par - 1u);
            clips[par - 1u] = '\0';
            rc = vdog_sd_mkdir(w->sd, clips);
            if (rc != VDOG_OK && rc != VDOG_ERR_SD_EXISTS) {
                return (rc == VDOG_ERR_SD_NOT_QUALIFIED) ? VDOG_ERR_SEG_STATE
                                                          : VDOG_ERR_SEG_ACTIVE_PUBLISH;
            }
        }
        w->prefix_ready = 1u;
    }
    /* Measure the exact record first (h == NULL sink): zero tmp/dir
     * driver calls on an oversized record [v2 M1]. */
    memset(&out, 0, sizeof(out));
    out.w = w;
    out.h = NULL;
    act_emit_active(&out, w, w->capture_order, start_boot_us, &w->clock_snap);
    if (out.err != 0 || out.total == 0u || out.total > VDOG_SEG_ACTIVE_MAX) {
        return VDOG_ERR_SEG_ACTIVE_PUBLISH;
    }
    if (!w->made_dir) {
        rc = vdog_sd_mkdir(w->sd, w->clip_dir);
        if (rc == VDOG_ERR_SD_EXISTS) {
            return VDOG_ERR_SEG_ID_EXISTS; /* never adopt an existing ID  */
        }
        if (rc != VDOG_OK) {
            return (rc == VDOG_ERR_SD_NOT_QUALIFIED) ? VDOG_ERR_SEG_STATE
                                                      : VDOG_ERR_SEG_ACTIVE_PUBLISH;
        }
        w->made_dir = 1u;
    }
    rc = vdog_sd_open_recording(w->sd, path, 1u, 1u, &th);
    if (rc != VDOG_OK) {
        return (rc == VDOG_ERR_SD_EXISTS) ? VDOG_ERR_SEG_ID_EXISTS
              : ((rc == VDOG_ERR_SD_NOT_QUALIFIED) ? VDOG_ERR_SEG_STATE
                                                   : VDOG_ERR_SEG_ACTIVE_PUBLISH);
    }
    w->made_tmp = 1u;
    memset(&out, 0, sizeof(out));
    out.w = w;
    out.h = &th;
    act_emit_active(&out, w, w->capture_order, start_boot_us, &w->clock_snap);
    act_flush(&out);
    if (out.err != 0 || out.total > VDOG_SEG_ACTIVE_MAX) {
        (void)vdog_sd_close(w->sd, &th);
        return VDOG_ERR_SEG_ACTIVE_PUBLISH;
    }
    rc = vdog_sd_flush(w->sd, &th);
    if (rc != VDOG_OK) {
        (void)vdog_sd_close(w->sd, &th);
        return VDOG_ERR_SEG_ACTIVE_PUBLISH;
    }
    rc = vdog_sd_close(w->sd, &th);
    if (rc != VDOG_OK) {
        return VDOG_ERR_SEG_ACTIVE_PUBLISH;
    }
    /* Rename AFTER the tmp handle is fully closed (B2): the stub and
     * the core both refuse rename of an OPEN path, so reaching the
     * driver here while th is live is structurally impossible. */
    rc = vdog_sd_rename(w->sd, path, final);
    if (rc != VDOG_OK) {
        return (rc == VDOG_ERR_SD_EXISTS) ? VDOG_ERR_SEG_ID_EXISTS
                                          : VDOG_ERR_SEG_ACTIVE_PUBLISH;
    }
    w->made_tmp = 0u; /* renamed: it is the active record now             */
    w->made_active = 1u;
    w->published = 1u;
    return VDOG_OK;
}

/* Worst-case serialized length of the active record with the digits
 * that are still UNKNOWN at begin (start_boot_us: 20; hook-resolved
 * clock: a phone/sntp shape with UINT53_MAX uncertainty). [v2 M1]:
 * begin refuses when even the narrowest legal record exceeds 16 KiB —
 * deterministically, with ZERO driver calls. */
static uint64_t active_record_max_len(const vdog_segment_t *w)
{
    act_t out;
    vdog_seg_clock_t worst;

    memset(&out, 0, sizeof(out));
    out.w = w;
    out.h = NULL; /* measure-only sink */
    memset(&worst, 0, sizeof(worst));
    if (w->cfg.map_clock != NULL) {
        worst.source = VDOG_SEG_CLOCK_PHONE; /* widest name+fields        */
        worst.has_utc = 1u;
        memcpy(worst.start_utc, "2000-01-01T00:00:00.000Z",
               VDOG_SEG_CLOCK_UTC_CHARS + 1u);
        worst.has_uncertainty = 1u;
        worst.uncertainty_ms = VDOG_SEG_UINT53_MAX; /* 16 digits          */
    } else {
        worst = w->cfg.clock;
    }
    /* [R1-L3] Emitted integers are capped at UINT53_MAX (frames above
     * it are refused): measuring with 20 digits would understate the
     * bound the writer can actually emit. */
    act_emit_active(&out, w, w->next_order, (uint64_t)VDOG_SEG_UINT53_MAX,
                    &worst);
    return out.total;
}

/* ---- lifecycle ------------------------------------------------------------ */

/* Fill the id/dir for a freshly consumed seq (pure, no I/O). */
static int hex_prefix_ok(const char *s, size_t n)
{
    size_t i;
    for (i = 0u; i < n; ++i) {
        const char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return 0;
        }
    }
    return 1;
}

static int make_ids(vdog_segment_t *w, uint32_t seq)
{
    size_t plen;

    memcpy(w->clip_id, w->cfg.boot_id, VDOG_SEG_ID_HEX_CHARS);
    w->clip_id[VDOG_SEG_ID_HEX_CHARS] = '-';
    seg_hex32_lower(seq, &w->clip_id[VDOG_SEG_ID_HEX_CHARS + 1u]);
    plen = seg_strlen(VDOG_SEG_CLIP_PREFIX);
    if (plen + seg_strlen(w->clip_id) + 1u > sizeof(w->clip_dir)) {
        return 0;
    }
    memcpy(w->clip_dir, VDOG_SEG_CLIP_PREFIX, plen);
    memcpy(w->clip_dir + plen, w->clip_id, seg_strlen(w->clip_id) + 1u);
    /* Re-validate the WHOLE constructed id before anything sees it (a
     * corrupted boot_id can never leak into a path). */
    return seg_strlen(w->clip_id) == VDOG_SEG_ID_CHARS &&
           w->clip_id[VDOG_SEG_ID_HEX_CHARS] == '-' &&
           hex_prefix_ok(w->clip_id, VDOG_SEG_ID_HEX_CHARS) &&
           hex_prefix_ok(w->clip_id + VDOG_SEG_ID_HEX_CHARS + 1u, 8u);
}

int vdog_segment_begin(vdog_segment_t *w)
{
    uint32_t seq;
    uint64_t order;

    if (w == NULL || w->inited == 0u) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (w->state == VDOG_SEGMENT_ACTIVE) {
        return VDOG_ERR_SEG_STATE; /* one segment at a time                */
    }
    if (w->state == VDOG_SEGMENT_FAULT) {
        return VDOG_ERR_SEG_FAULTED;
    }
    /* Stage 1.8 policy seam: denial happens BEFORE any consumption. */
    if (w->cfg.headroom_ok != NULL &&
        w->cfg.headroom_ok(w->cfg.headroom_ctx) != VDOG_OK) {
        return VDOG_ERR_SEG_NO_HEADROOM;
    }
    /* Seq cursor: consumed by EVERY begin attempt, failure included
     * (plan v2 Q2: an ID is never handed out twice). */
    if (!w->have_seq) {
        w->next_seq = w->cfg.clip_seq_start;
        w->have_seq = 1u;
    } else {
        if (w->next_seq == 0xFFFFFFFFu) {
            return VDOG_ERR_SEG_SEQ_EXHAUSTED; /* fresh boot_id required  */
        }
        w->next_seq += 1u;
    }
    seq = w->next_seq;
    if (!w->have_order) {
        w->next_order = w->cfg.capture_order_start;
        w->have_order = 1u;
    }
    if (w->cfg.reserve_order != NULL) {
        if (w->cfg.reserve_order(w->cfg.reserve_ctx, &order) != VDOG_OK ||
            order > VDOG_SEG_UINT53_MAX) {
            /* seq stays consumed: reservation failure is a begin attempt */
            return VDOG_ERR_SEG_ORDER;
        }
        w->next_order = order; /* the durable hook owns the cursor        */
    } else {
        /* Approved Part A fallback (plan v2 Q5): strictly sequential.
         * UINT53_MAX is checked on THIS path too. */
        if (w->next_order > VDOG_SEG_UINT53_MAX) {
            return VDOG_ERR_SEG_ORDER;
        }
        order = w->next_order;
    }
    {
        /* [R1-L7] A failed begin() must not perturb what a prior
         * ACTIVE/FINALIZED segment reports through
         * vdog_segment_current_id(): measure with the candidate IDs,
         * but restore the previous ones on every refusal. */
        char keep_id[VDOG_SEG_ID_CHARS + 1u];
        char keep_dir[VDOG_SD_PATH_MAX + 1u];
        memcpy(keep_id, w->clip_id, sizeof(keep_id));
        memcpy(keep_dir, w->clip_dir, sizeof(keep_dir));
        if (!make_ids(w, seq)) {
            memcpy(w->clip_id, keep_id, sizeof(w->clip_id));
            memcpy(w->clip_dir, keep_dir, sizeof(w->clip_dir));
            return VDOG_ERR_SEG_CONFIG; /* cannot happen: ids are internal     */
        }
        /* [v2 M1] The 16 KiB active invariant is decided HERE, before any
         * disk involvement, using the widest digits still unknown (the
         * frame-0 t_us and a hook-supplied clock): a record that could
         * never be legal denies begin with ZERO driver calls — never
         * truncated, never partially written. */
        if (active_record_max_len(w) > (uint64_t)VDOG_SEG_ACTIVE_MAX) {
            memcpy(w->clip_id, keep_id, sizeof(w->clip_id));
            memcpy(w->clip_dir, keep_dir, sizeof(w->clip_dir));
            return VDOG_ERR_SEG_CONFIG;
        }
    }
    w->capture_order = order;
    w->next_order = order + 1u;
    w->start_boot_us = 0u; /* latched by the FIRST accepted frame (H4)    */
    w->base_abs_t_us = 0u;
    w->have_ts = 0u;
    w->seq = 0u;
    w->payload_bytes = 0u;
    w->index_bytes = 0u;
    w->persisted_frames = 0u;
    w->persisted_index_bytes = 0u;
    w->emitted_index_bytes = 0u; /* [R6-1] a fresh segment emitted nothing */
    w->idx_stage_n = 0u; /* [R5-1] a fresh segment stages nothing yet     */
    w->sync_fail_streak = 0u;
    w->have_last_sync = 0u;
    w->have_unpersisted = 0u;
    w->have_dirty = 0u;          /* [R3-M1] fresh budget window per segment */
    w->unpersisted_unknown = 0u;
    w->unpersisted_breach = 0u;
    w->published = 0u;
    w->ph_open = 0u;
    w->ih_open = 0u;
    w->made_dir = 0u;
    w->made_tmp = 0u;
    w->made_active = 0u;
    w->made_payload = 0u;
    w->made_index = 0u;
    w->seg_dropped_ts = 0u;
    w->seg_dropped_size = 0u;
    w->seg_dropped_bad = 0u;
    vdog_sha256_init(&w->payload_sha);
    vdog_sha256_init(&w->index_sha);
    w->m.begins += 1u;
    w->state = VDOG_SEGMENT_ACTIVE; /* ZERO disk writes until frame 0     */
    return VDOG_OK;
}

/* ---- sync pass ------------------------------------------------------------ */

/* [R5-1] Commit the staged index lines into the index handle. Called ONLY
 * after the payload flush of the same pass answered OK, so every line this
 * writes names bytes the medium already holds — Media v1 §5.3 becomes an
 * invariant of the ordering rather than something a cleanup close has to
 * undo. [R6-1] The rollback boundary is w->emitted_index_bytes — what is
 * ACTUALLY in the file — not the (possibly older) acknowledgement: a
 * previous batch may already be emitted-but-unacked (its flush or clock
 * stamp failed after the records left staging), and truncating to the ack
 * would erase lines whose records are gone while the digest snapshot
 * still covered them. The rollback's truncate AND seek returns are
 * checked: a boundary that cannot be verified FAULTS the writer, never a
 * retry on sand. */
static int index_emit_rollback(vdog_segment_t *w, uint64_t boundary,
                               const vdog_sha256_t *save)
{
    int t1, t2;

    t1 = vdog_sd_truncate(w->sd, &w->ih, boundary);
    t2 = vdog_sd_seek(w->sd, &w->ih, boundary);
    w->index_sha = *save; /* the digest never saw the ghost bytes        */
    w->emitted_index_bytes = boundary;
    if (t1 != VDOG_OK || t2 != VDOG_OK) {
        /* Unverified boundary: a retry could append onto ghost bytes.
         * Fail closed exactly like a failed payload repair (B1).        */
        enter_fault(w);
        return VDOG_ERR_SEG_FAULTED;
    }
    return VDOG_ERR_SEG_WRITE;
}

static int index_emit_staged(vdog_segment_t *w)
{
    const vdog_sha256_t save = w->index_sha; /* O(1) struct-copy snapshot  */
    const uint64_t emitted_before = w->emitted_index_bytes;
    uint32_t i;

    for (i = 0u; i < w->idx_stage_n; ++i) {
        const vdog_seg_idx_rec_t *r = &w->idx_stage[i];
        char line[VDOG_SEG_LINE_MAX];
        uint32_t wr = 0u;
        const uint32_t n = build_index_line(line, (uint32_t)sizeof(line),
                                            r->seq, r->offset, r->size,
                                            r->rel_t_us, r->crc32);
        if (n == 0u) {
            /* [R6-1] Roll back ONLY the bytes this emit wrote, to the
             * verified pre-emit file boundary, and trust nothing: a
             * failed truncate/seek faults instead of returning.        */
            return index_emit_rollback(w, emitted_before, &save);
        }
        if (vdog_sd_write(w->sd, &w->ih, (const uint8_t *)line, n, &wr) !=
                VDOG_OK ||
            wr != n) {
            return index_emit_rollback(w, emitted_before, &save);
        }
        vdog_sha256_update(&w->index_sha, (const uint8_t *)line, n);
        w->emitted_index_bytes += (uint64_t)n; /* now IN the file         */
    }
    w->idx_stage_n = 0u;
    return VDOG_OK;
}

/* One payload-then-index sync pass (plan v2 M4/B2 ordering: payload
 * bytes are durable before the index line that names them). Returns
 * VDOG_OK or VDOG_ERR_SEG_SYNC. [R1-H1] A session that left QUALIFIED
 * under us is an immediate fatal breach, never a retryable pass.
 * [R3-H2] Media v1 §5.3 ordering is STRICT: "flush the media file and
 * synchronize it, THEN flush and synchronize the index". A payload sync
 * that fails (retryably, card still QUALIFIED) aborts the pass WITHOUT
 * touching the index — and since [R5-1] the un-acked lines are not even
 * in the index file to be synced, because index_emit_staged() only runs
 * once this flush has answered OK.
 * [R4-F2] The card is written FIRST and the writer clock is sampled on
 * COMPLETION for the durability verdict: a dead clock must never skip
 * flushes the medium could still take. An unstampable pass keeps every
 * prior acknowledgement byte-for-byte ([R1-H2]: no burned sync_passes, no
 * reset streak, no rewritten persisted_frames) and leaves the pending
 * window armed, so the durability budget stays fail-safe.
 * [R4-F4] The completion stamp is the DEADLINE clock: a pass that starts
 * inside the window but finishes past the deadline is a breach, so the
 * verdict is latched from the post-flush sample before anything is
 * cleared. [R5-4] It is NOT the cadence anchor: the next-due clock is the
 * pass START sample, so a slow flush cannot stretch the following
 * interval beyond sync_period_us (media §5.3 "at least once a second"). */
static int do_sync_pass(vdog_segment_t *w)
{
    uint64_t start = 0u;
    uint64_t now = 0u;
    int have_start;
    int have_now;

    if (vdog_sd_state(w->sd) != VDOG_SD_QUALIFIED) {
        w->m.sync_failures += 1u;
        w->sync_fail_streak += 1u;
        enter_fault(w);
        return VDOG_ERR_SEG_SYNC;
    }
    have_start = (w->cfg.now_us(w->cfg.now_ctx, &start) == VDOG_OK);
    if (!have_start) {
        w->m.clock_failures += 1u; /* [R5-4] no anchor: the pass is still
                                    * worth running, the ack below is not  */
    }
    if (w->ph_open) {
        if (vdog_sd_flush(w->sd, &w->ph) != VDOG_OK) {
            /* [R3-H2] The index is NOT synced on this leg — and nothing
             * un-acked is even in the file to sync [R5-1]. The ack below
             * must not advance. */
            w->m.sync_failures += 1u;
            w->sync_fail_streak += 1u;
            return VDOG_ERR_SEG_SYNC;
        }
    }
    if (w->ih_open && w->idx_stage_n != 0u) {
        /* The payload is durable now: name it. */
        if (index_emit_staged(w) != VDOG_OK) {
            w->m.sync_failures += 1u;
            w->sync_fail_streak += 1u;
            return VDOG_ERR_SEG_SYNC;
        }
    }
    if (w->ih_open) {
        if (vdog_sd_flush(w->sd, &w->ih) != VDOG_OK) {
            w->m.sync_failures += 1u;
            w->sync_fail_streak += 1u;
            return VDOG_ERR_SEG_SYNC;
        }
    }
    /* [R4-F2] The completion clock is the LAST thing this pass needs:
     * everything the medium could take is already committed. A failure
     * here costs the acknowledgement, never the flush. */
    have_now = (w->cfg.now_us(w->cfg.now_ctx, &now) == VDOG_OK);
    if (!have_now) {
        w->m.clock_failures += 1u;
    }
    if (!have_start || !have_now) {
        w->m.sync_failures += 1u;
        w->sync_fail_streak += 1u;
        return VDOG_ERR_SEG_SYNC; /* committed, NOT acknowledged          */
    }
    /* [R4-F4] Deadline check on the COMPLETION time, latched before the
     * pending state is cleared: both callers read it in durability_check. */
    if (w->cfg.max_unpersisted_us != 0u && w->have_unpersisted != 0u &&
        now >= w->unpersisted_since_us &&
        (now - w->unpersisted_since_us) >= w->cfg.max_unpersisted_us) {
        w->unpersisted_breach = 1u;
    }
    /* [R7-2] An unknown dirty start can NEVER be silently erased by this
     * (or any later) successful pass: if frames were dirty while the
     * clock could not stamp the window's START (have_dirty set,
     * have_unpersisted clear), the elapsed budget was never provable, so
     * the verdict latches BEFORE the pending bookkeeping is cleared —
     * mirroring the deadline latch above and the finalize-side check in
     * [R5-3]. The next durability_check (the forced drain runs one right
     * after this pass; the cadence path reaches it through the append
     * gate) fault-closes on the latched breach. */
    if (w->cfg.max_unpersisted_us != 0u && w->have_dirty != 0u &&
        w->have_unpersisted == 0u) {
        w->unpersisted_breach = 1u;
    }
    w->m.sync_passes += 1u;
    w->sync_fail_streak = 0u;
    w->persisted_frames = w->seq; /* frames 0..N-1 acknowledged           */
    /* Everything staged went into the file and was synced by this pass.  */
    w->persisted_index_bytes = w->index_bytes;
    w->have_unpersisted = 0u;
    w->have_dirty = 0u;
    /* [R5-4] The cadence clock is the pass START: anchoring it on the
     * completion stamp made the gap between sync STARTS grow by the prior
     * flush duration (plus the wait to the next append), silently pushing
     * the "at least once a second" guarantee past one second. */
    w->last_sync_us = start;
    w->have_last_sync = 1u;
    return VDOG_OK;
}

static int finalize_segment(vdog_segment_t *w, vdog_seg_close_reason_t reason,
                            uint8_t have_close_us, uint64_t close_us);
static int durability_check(vdog_segment_t *w);

int vdog_segment_sync(vdog_segment_t *w)
{
    int rc;

    if (w == NULL || w->inited == 0u) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (w->state == VDOG_SEGMENT_FAULT) {
        return VDOG_ERR_SEG_FAULTED;
    }
    if (w->state != VDOG_SEGMENT_ACTIVE) {
        return VDOG_ERR_SEG_STATE; /* the S-battery lifecycle contract    */
    }
    if (!w->published) {
        return VDOG_OK; /* nothing on the card yet: nothing to ack        */
    }
    rc = do_sync_pass(w);
    if (w->state == VDOG_SEGMENT_FAULT) {
        return rc; /* session died under the pass [R1-H1]                    */
    }
    /* [R1-H1] A manual sync pays the SAME durability enforcement the
     * cadence path owes: stall budget and retry limit stay armed.          */
    {
        const int drc = durability_check(w);
        return (rc != VDOG_OK) ? rc : drc;
    }
}

static int finalize_segment(vdog_segment_t *w, vdog_seg_close_reason_t reason,
                            uint8_t have_close_us, uint64_t close_us);
static int durability_check(vdog_segment_t *w);

/* Durability budgets (plan v2 M4): too many consecutive sync failures,
 * or unpersisted appends older than the stall bound, FAULT-CLOSE the
 * segment with close_reason storage_fault (the plan's "slow writes
 * stay bounded" enforced ACTIVELY). 0 frames => dispose instead (media
 * §4: never finalize empty), but the verdict (FAULT) is the same. */
static int durability_check(vdog_segment_t *w)
{
    uint64_t now = 0u;
    int breach = 0;

    /* [R7-1] A terminal FAULT is final: never run budget arithmetic on
     * top of it, and above all never reach finalize_segment() — a
     * faulted writer may hold closed handles and an uncommitted stage,
     * where a "finalize" would skip the I/O and could publish a bogus
     * record with digests that do not match the files.                 */
    if (w->state != VDOG_SEGMENT_ACTIVE) {
        return VDOG_ERR_SEG_FAULTED;
    }
    if (vdog_sd_state(w->sd) != VDOG_SD_QUALIFIED) {
        /* [R1-H1] The session died under us: no budget arithmetic can
         * make durability true — fatal immediately, never swallowed.    */
        enter_fault(w);
        return VDOG_ERR_SEG_FAULTED;
    }
    if (w->sync_fail_streak > w->cfg.sync_retry_limit) {
        breach = 1;
    }
    /* [R3-M1] Three distinct budget states are checked, and the pending
     * state is never trusted to still be set here: a sync pass that
     * COMPLETED past the deadline latched its verdict inside do_sync_pass()
     * before clearing the pending bookkeeping (both callers read it only
     * afterwards, so a late-but-successful sync can no longer slip
     * through). */
    if (w->unpersisted_breach != 0u) {
        breach = 1;
    }
    if (!breach && w->cfg.max_unpersisted_us != 0u && w->have_dirty != 0u) {
        if (w->unpersisted_unknown != 0u) {
            /* The clock was unreadable when the FIRST dirty frame landed, so
             * the window the caller asked for has no start point. Stamping
             * it now would silently shorten that window (a later append
             * would start the timer late), so an unknown start is handled
             * explicitly: what cannot be proven did not happen in time. */
            breach = 1;
        } else if (w->have_unpersisted != 0u &&
                   w->cfg.now_us(w->cfg.now_ctx, &now) == VDOG_OK) {
            if (now >= w->unpersisted_since_us &&
                (now - w->unpersisted_since_us) >= w->cfg.max_unpersisted_us) {
                breach = 1;
            }
        }
    }
    if (!breach) {
        return VDOG_OK;
    }
    if (w->seq == 0u) {
        dispose_created(w);
        w->state = VDOG_SEGMENT_FAULT;
        return VDOG_ERR_SEG_SYNC;
    }
    (void)finalize_segment(w, VDOG_SEG_CLOSE_STORAGE_FAULT, 0u, 0u);
    /* finalize already syncs; if THAT failed it entered FAULT itself.
     * Either way the caller's next call sees the faulted writer.      */
    w->state = VDOG_SEGMENT_FAULT;
    return VDOG_ERR_SEG_SYNC;
}

/* ---- finalize + close ------------------------------------------------------ */

static uint64_t seg_ceil_div(uint64_t a, uint64_t b)
{
    return (b == 0u) ? 0u : ((a + b - 1u) / b);
}

/* Freeze the streaming state into the 1.6 handoff record and leave the
 * segment FINALIZED. Digests come from the INCREMENTAL states — the
 * clip is never re-read (firmware.md §4). close_us: the triggering
 * frame's t_us for auto-cutovers, now_us() for an explicit close
 * [v2 M3]; have_close_us=0 falls back to now_us() internally.
 * [R1-B2] The record is built in a LOCAL and copied into w->last ONLY
 * after every flush, close and digest succeeded: a failed finalize can
 * never half-zero a still-unconsumed prior record. */
static int finalize_segment(vdog_segment_t *w, vdog_seg_close_reason_t reason,
                            uint8_t have_close_us, uint64_t close_us)
{
    vdog_segment_final_t rec;
    uint8_t dig[VDOG_SHA256_DIGEST_BYTES];
    uint64_t last_t;
    uint64_t measured = 0u;
    uint64_t frame_us;
    int breach_latched = 0; /* [R5-3] budget blown during the final flushes  */

    /* [R7-1] Defense in depth: finalize is an I/O-and-staging operation
     * that assumes LIVE handles. A writer already terminal-FAULTed (a
     * failed emit rollback closes both handles), so running the tail on
     * top of it would skip every flush, advance persisted_frames, and
     * publish a record whose digests do not match the files. Same for
     * any state with staged records but closed handles: those bytes can
     * never reach the index, so no honest record exists to publish. The
     * verdict is the terminal FAULT itself — the prior unconsumed record
     * survives untouched [R1-B2]. */
    if (w->state == VDOG_SEGMENT_FAULT ||
        (w->idx_stage_n != 0u && (!w->ph_open || !w->ih_open))) {
        return VDOG_ERR_SEG_FAULTED;
    }

    /* The handoff identity block: every fact 1.6 needs, straight from
     * the live segment (plan v2 H4). */
    memset(&rec, 0, sizeof(rec));
    memcpy(rec.clip_id, w->clip_id, sizeof(rec.clip_id));
    memcpy(rec.clip_dir, w->clip_dir, sizeof(rec.clip_dir));
    memcpy(rec.boot_id, w->cfg.boot_id, sizeof(rec.boot_id));
    memcpy(rec.device_id, w->cfg.device_id, sizeof(rec.device_id));
    rec.capture_order = w->capture_order;
    rec.start_boot_us = w->start_boot_us;
    rec.clock = w->clock_snap;
    rec.payload_bytes = w->payload_bytes;
    rec.index_bytes = w->index_bytes;
    rec.dropped_frames =
        w->seg_dropped_ts + w->seg_dropped_size + w->seg_dropped_bad;
    rec.width = w->cfg.width;
    rec.height = w->cfg.height;
    rec.nominal_fps = w->cfg.nominal_fps;
    rec.jpeg_quality = w->cfg.jpeg_quality;

    /* B2 order: every handle flushed+synced and CLOSED before any
     * later stage may rename or remove anything. */
    if (w->ph_open) {
        if (vdog_sd_flush(w->sd, &w->ph) != VDOG_OK) {
            /* [R5-1] Nothing has to be undone here: the un-acked index
             * lines were never written (index_emit_staged() runs only
             * after THIS flush answers OK), so the index handle still
             * holds nothing beyond w->persisted_index_bytes and the
             * production close — which SYNCS a wrote handle — can only
             * re-commit bytes whose payload is already durable. That is
             * why this path no longer depends on a truncate answering:
             * the invariant is structural, not a cleanup. (A payload
             * ahead of the index is always a legal state.) */
            (void)close_handles(w, 0u);
            w->m.sync_failures += 1u;
            w->state = VDOG_SEGMENT_FAULT;
            return VDOG_ERR_SEG_SYNC;
        }
    }
    /* [R5-1] The payload is durable: this is the ONLY place the staged
     * index lines enter the index handle, so §5.3 holds even if every
     * later step dies or the session is torn down from here. */
    if (w->ih_open && w->idx_stage_n != 0u) {
        if (index_emit_staged(w) != VDOG_OK) {
            (void)close_handles(w, 0u);
            w->m.sync_failures += 1u;
            w->state = VDOG_SEGMENT_FAULT;
            return VDOG_ERR_SEG_SYNC;
        }
    }
    if (w->ih_open) {
        if (vdog_sd_flush(w->sd, &w->ih) != VDOG_OK) {
            /* The payload above answered OK: it is durable, so the index
             * close may sync whatever survived without ever naming bytes
             * the medium never received. */
            (void)close_handles(w, 0u);
            w->m.sync_failures += 1u;
            w->state = VDOG_SEGMENT_FAULT;
            return VDOG_ERR_SEG_SYNC;
        }
    }
    /* [R3-H1] A close that fails AFTER both flushes answered OK is still a
     * durability verdict — the volume lands dirty bytes during the close,
     * and a FATAL close takes the whole SD session with it. The handoff
     * record is therefore NOT published (the still-unconsumed prior record
     * survives [R1-B2]) and the segment faults: the payload/index pair may
     * still be open on the volume, so nothing about it can be trusted for
     * 1.6. */
    {
        const int crc = close_handles(w, 0u);
        if (crc != VDOG_OK) {
            w->m.sync_failures += 1u;
            enter_fault(w); /* idempotent closes + prefix re-walk           */
            return VDOG_ERR_SEG_SYNC;
        }
    }
    /* [R5-3] The final flushes are a durability verdict exactly like a
     * cadence pass's, so the shared finalization path enforces the
     * unpersisted budget before it clears the pending state: a window that
     * blew max_unpersisted_us while the last flushes ran must never be
     * recorded under the CALLER's reason (SHUTDOWN / DURATION / SIZE /
     * SETTINGS / CLOCK_CHANGE / OTA). Same fail-closed rule as
     * do_sync_pass/durability_check — an unknown window start or an
     * unstampable completion cannot PROVE the budget was met, so it is a
     * breach — and the verdict carries the reason the budget owns:
     * storage_fault. The record is still produced (durability facts are
     * not lost by a breach) and the writer faults, mirroring
     * durability_check's fault-close. */
    if (w->cfg.max_unpersisted_us != 0u && w->have_dirty != 0u) {
        uint64_t done = 0u;
        int breach = 0;

        if (w->unpersisted_unknown != 0u || w->have_unpersisted == 0u) {
            breach = 1; /* no start point / no stamp: unprovable window    */
        } else if (w->cfg.now_us(w->cfg.now_ctx, &done) != VDOG_OK) {
            w->m.clock_failures += 1u;
            breach = 1; /* the budget can never depend on a clock that lied */
        } else if (done >= w->unpersisted_since_us &&
                   (done - w->unpersisted_since_us) >=
                       w->cfg.max_unpersisted_us) {
            breach = 1;
        }
        if (breach != 0) {
            w->m.sync_failures += 1u;
            w->unpersisted_breach = 1u;
            /* The record is still produced — but under the reason the
             * budget owns. Normal flow continues; the tail turns this
             * into a fault-close with VDOG_ERR_SEG_SYNC.                */
            reason = VDOG_SEG_CLOSE_STORAGE_FAULT;
            breach_latched = 1;
        }
    }
    /* [R4-F5] Every byte this segment ever buffered is now flush- AND
     * close-durable: the acknowledgement must say so, or a finalized clip
     * would report the older cadence ack and a power-loss verdict could
     * doubt frames the card actually holds. */
    w->persisted_frames = w->seq;
    w->persisted_index_bytes = w->index_bytes;
    w->have_unpersisted = 0u;
    w->have_dirty = 0u;

    /* Duration (plan v2 Q4 + M3): measured close span when the clock
     * is honest and ahead, else the non-inflating fallback from the
     * last real t plus one nominal frame period. Always STRICTLY
     * above last_t and never above the 120 s hard bound.
     * [R1-B1 guard] The subtraction is guarded: last_abs_t_us can only
     * ever be >= base_abs_t_us (both set together on accepted frames,
     * monotonic-checked before), but the writer never underflows on a
     * state it cannot prove. */
    last_t = (w->last_abs_t_us >= w->base_abs_t_us)
                 ? (w->last_abs_t_us - w->base_abs_t_us)
                 : 0u;
    if (have_close_us == 0u) {
        if (w->cfg.now_us(w->cfg.now_ctx, &close_us) != VDOG_OK) {
            close_us = 0u; /* frozen clock: measured falls back below    */
            w->m.clock_failures += 1u;
        }
    }
    if (close_us > w->start_boot_us) {
        measured = close_us - w->start_boot_us;
    }
    frame_us = seg_ceil_div(1000000ull, (uint64_t)w->cfg.nominal_fps);
    /* A legitimate EARLY measured close is never inflated [v2 M3]; the
     * fallback (stale/frozen clock) adds ONE nominal frame period,
     * never more, and the hard bound always holds. */
    if (measured > last_t) {
        rec.duration_us = (measured > VDOG_SEG_DURATION_HARD_MAX)
                              ? VDOG_SEG_DURATION_HARD_MAX
                              : measured;
    } else {
        uint64_t fb = last_t + frame_us;
        rec.duration_us = (fb > VDOG_SEG_DURATION_HARD_MAX)
                              ? VDOG_SEG_DURATION_HARD_MAX
                              : fb;
    }
    if (vdog_sha256_finish(&w->payload_sha, dig) != VDOG_OK ||
        vdog_sha256_to_hex(dig, rec.payload_sha256) != VDOG_OK ||
        vdog_sha256_finish(&w->index_sha, dig) != VDOG_OK ||
        vdog_sha256_to_hex(dig, rec.index_sha256) != VDOG_OK) {
        /* Cannot happen on live contexts; honesty over hope. The prior
         * record (if any) is untouched [R1-B2].                         */
        w->state = VDOG_SEGMENT_FAULT;
        return VDOG_ERR_SEG_WRITE;
    }
    rec.frame_count = w->seq;
    rec.last_t_us = last_t;
    rec.close_reason = reason;
    rec.recovered = 0u;

    /* Every durable step above answered OK: the record becomes visible
     * atomically from here — never a half-written one [R1-B2]. [R8-1]
     * It enters the bounded handoff FIFO (capture order, oldest first):
     * a single append CAN publish twice (this cutover record, then the
     * fresh segment's budget fault-close record), and the caller may
     * not have harvested the first one yet — the queue is the only
     * place both survive. If both slots hold unconsumed records the
     * OLDEST is evicted and counted: bounded memory, never a silent
     * overwrite, never an overflow. */
    if (w->final_q_len >= (uint8_t)VDOG_SEG_FINAL_Q_DEPTH) {
        memset(&w->final_q[w->final_q_head], 0,
               sizeof(w->final_q[w->final_q_head])); /* evicted is gone */
        w->final_q_head = (uint8_t)((w->final_q_head + 1u) %
                                    (uint8_t)VDOG_SEG_FINAL_Q_DEPTH);
        w->final_q_len -= 1u;
        w->m.final_evictions += 1u;
    }
    w->final_q[(unsigned)((w->final_q_head + w->final_q_len) %
                          (uint8_t)VDOG_SEG_FINAL_Q_DEPTH)] = rec;
    w->final_q_len += 1u;
    w->last = rec;    /* mirror: most recent publish (diagnostic)      */
    w->has_final = 1u; /* mirror: queue non-empty                        */
    w->m.payload_bytes_total += w->payload_bytes;
    w->m.index_bytes_total += w->index_bytes;
    w->segments_published += 1u; /* stale-clock gate (H2)                  */
    /* The artifacts STAY where they are: payload/index rename, active
     * removal and the manifest belong to Stage 1.6 (plan §5). */
    w->made_dir = 0u;
    w->made_active = 0u;
    w->made_payload = 0u;
    w->made_index = 0u;
    w->made_tmp = 0u;
    if (breach_latched != 0) {
        /* [R5-3] The record exists (durability facts are never lost by a
         * breach), but the writer FAULTS and the caller gets the budget
         * error — mirroring durability_check's fault-close.              */
        w->state = VDOG_SEGMENT_FAULT;
        return VDOG_ERR_SEG_SYNC;
    }
    w->state = VDOG_SEGMENT_FINALIZED;
    return VDOG_OK;
}

int vdog_segment_close(vdog_segment_t *w, vdog_seg_close_reason_t reason)
{
    if (w == NULL || w->inited == 0u) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Plan v2 H3: recovery is a Stage 1.7 reconstruction verdict, never
     * something a live writer can claim (the schema couples
     * recovered===(close_reason=="recovery")). [R1-L2] The enum bound
     * is checked UNSIGNED so a negative (or widened) reason can never
     * slip through a signed comparison. */
    if (reason == VDOG_SEG_CLOSE_RECOVERY ||
        (unsigned)reason > (unsigned)VDOG_SEG_CLOSE_OTA) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (w->state == VDOG_SEGMENT_FAULT) {
        return VDOG_ERR_SEG_FAULTED;
    }
    if (w->state == VDOG_SEGMENT_IDLE || w->state == VDOG_SEGMENT_FINALIZED) {
        return VDOG_OK; /* idempotent: nothing open, nothing to freeze     */
    }
    if (w->seq == 0u) {
        /* 0-frame segments are DISPOSED, never finalized (media §4):
         * this segment's artifacts (frame-0 pending => none) and the
         * empty directory go; the consumed ID stays burned (Q2). */
        dispose_created(w);
        w->state = VDOG_SEGMENT_IDLE;
        return VDOG_OK;
    }
    return finalize_segment(w, reason, 0u, 0u);
}

int vdog_segment_abort(vdog_segment_t *w)
{
    if (w == NULL || w->inited == 0u) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (w->state == VDOG_SEGMENT_FAULT) {
        return VDOG_OK; /* idempotent                                       */
    }
    if (w->state != VDOG_SEGMENT_ACTIVE) {
        return VDOG_OK; /* IDLE/FINALIZED hold nothing open; the last
                         * finalized record stays readable until consume    */
    }
    if (w->seq == 0u) {
        /* Nothing ever became durable (frame-0 pending or never
         * published): DISPOSE this segment's artifacts like an empty
         * close and stay usable — the consumed ID stays burned [v2 Q2]. */
        (void)close_handles(w, 0u);
        dispose_created(w);
        w->made_dir = 0u;
        w->made_tmp = 0u;
        w->made_active = 0u;
        w->made_payload = 0u;
        w->made_index = 0u;
        w->state = VDOG_SEGMENT_IDLE;
        return VDOG_OK;
    }
    /* Fault path: frames ARE durable; dropping them now would break the
     * payload/index pairing. Close WITHOUT another sync pass (the
     * caller already holds a storage verdict; never pay a second
     * stall), keep the last finalized record. */
    (void)close_handles(w, 0u);
    w->made_dir = 0u; /* residue is 1.7 territory, not ours to chase      */
    w->made_tmp = 0u;
    w->made_active = 0u;
    w->made_payload = 0u;
    w->made_index = 0u;
    w->state = VDOG_SEGMENT_FAULT;
    return VDOG_OK;
}

/* ---- the hot path ---------------------------------------------------------- */

/* Repair a failed append-path frame (plan v2 B1): truncate+seek BOTH
 * files back to the pre-frame boundaries and restore both streaming
 * digest states, so payload length always equals the sum of committed
 * index lines and the digests never saw the failed attempt. If the
 * repair itself fails, or the sd has left QUALIFIED (the session died
 * under us), that is FAULT territory. */
/* Repair after a frame whose PAYLOAD write failed. [R5-1] The index needs
 * no undo here: an index line only ever leaves the staging records after
 * its payload write answered OK, so a frame that failed on the payload
 * never reached the index file or the index digest at all. The payload is
 * truncated+seeked back to its pre-frame boundary, the payload digest is
 * restored, and the writer stays ACTIVE (plan v2 B1: a failed frame leaves
 * no trace in the media, the index or the digests). */
static int repair_frame(vdog_segment_t *w, uint64_t pay_before,
                        const vdog_sha256_t *p_save, int failed_rc)
{
    int t1, t2;

    t1 = vdog_sd_truncate(w->sd, &w->ph, pay_before);
    t2 = vdog_sd_seek(w->sd, &w->ph, pay_before);
    w->payload_bytes = pay_before;
    w->payload_sha = *p_save;
    w->m.write_repairs += 1u;
    if (t1 != VDOG_OK || t2 != VDOG_OK ||
        vdog_sd_state(w->sd) != VDOG_SD_QUALIFIED ||
        failed_rc == VDOG_ERR_SD_HANDLE ||
        failed_rc == VDOG_ERR_SD_NOT_QUALIFIED) {
        /* The sd left QUALIFIED or the repair could not complete: the
         * writer cannot guarantee the payload/index pairing — fault. */
        enter_fault(w);
        return VDOG_ERR_SEG_FAULTED;
    }
    return VDOG_ERR_SEG_WRITE;
}

/* Commit one validated frame into the CURRENT published segment. The
 * streaming payload digest sees the bytes ONLY after the write that
 * carries them has answered OK; a payload-write failure truncates the
 * payload back to its pre-frame boundary and restores that digest, so a
 * repaired frame leaves no trace in the media, the index, or the digests
 * (plan v2 B1). [R5-1] The index line is NOT written here: it is STAGED as
 * a record and reaches the index handle only from index_emit_staged(),
 * after a sync pass has made this frame's payload durable. That ordering
 * is what keeps Media v1 §5.3 true through a fatal flush or an error
 * teardown, where the driver's close syncs whatever the handles hold.
 * The caller keeps buffer ownership throughout. */
static int write_frame(vdog_segment_t *w, const uint8_t *data, uint32_t len,
                       const vdog_seg_idx_rec_t *rec, uint32_t line_len)
{
    vdog_sha256_t p_save;
    const uint64_t pay_before = w->payload_bytes;
    uint32_t wr = 0u;
    int rc;

    /* Fixed memory: the stage cannot grow past the cap. Its entries all
     * describe frames whose payload is already written, so committing a
     * pass here is always meaningful — and if that pass fails, nothing of
     * THIS frame touched the card yet and the caller simply retries.
     * [R6-2] The forced drain is a durability event like any cadence
     * pass, so durability_check runs on EVERY face of it: a bounded
     * drain failure must not loop forever past sync_retry_limit or the
     * unpersisted budget without the active fault-close, and a drain
     * that completed past the deadline (latched verdict) must reject the
     * incoming frame BEFORE a single byte of it is written. */
    if (w->idx_stage_n >= VDOG_SEG_IDX_STAGE_MAX) {
        int drc;
        rc = do_sync_pass(w);
        if (w->state != VDOG_SEGMENT_ACTIVE) {
            /* [R7-1] A terminal FAULT (fatal flush, failed emit rollback)
             * is FINAL: running the budget path on top of it could reach
             * finalize_segment with closed handles and an uncommitted
             * stage, which would publish a bogus record. Preserve the
             * terminal verdict, do not run durability_check.            */
            return VDOG_ERR_SEG_FAULTED;
        }
        drc = durability_check(w); /* BOTH faces: failure AND success     */
        if (drc != VDOG_OK) {
            return drc; /* budget breach fault-closed; frame NOT written   */
        }
        if (rc != VDOG_OK) {
            return VDOG_ERR_SEG_SYNC; /* bounded drain failure: retry     */
        }
    }

    p_save = w->payload_sha; /* struct-copy snapshot: O(1), tiny          */

    rc = vdog_sd_write(w->sd, &w->ph, data, len, &wr);
    if (rc != VDOG_OK || wr != len) {
        return repair_frame(w, pay_before, &p_save, rc);
    }
    vdog_sha256_update(&w->payload_sha, data, len); /* ONLY after OK     */
    w->payload_bytes = pay_before + (uint64_t)len;

    /* Staged, byte-reproducible: nothing in the index file yet. */
    w->idx_stage[w->idx_stage_n] = *rec;
    w->idx_stage_n += 1u;
    w->index_bytes += (uint64_t)line_len;
    w->seq += 1u;
    w->m.frames_retained += 1u;
    if (w->persisted_frames < w->seq && w->have_dirty == 0u) {
        uint64_t now = 0u;
        /* [R3-M1] The dirty state is recorded whether or not the clock
         * answers: this frame is the window's start point and it is NEVER
         * re-stamped by a later append (that would start the timer late).
         * A failed stamp is latched as "unknown start" and durability_check
         * handles it as a breach rather than a silently skipped budget. */
        w->have_dirty = 1u;
        if (w->cfg.now_us(w->cfg.now_ctx, &now) == VDOG_OK) {
            w->unpersisted_since_us = now;
            w->have_unpersisted = 1u;
            w->unpersisted_unknown = 0u;
        } else {
            w->m.clock_failures += 1u;
            w->unpersisted_unknown = 1u;
        }
    }
    return VDOG_OK;
}

/* One internal cutover: freeze the current segment with REASON, then
 * allocate the next. [R1-M5] *cut (when given) is set as soon as
 * finalize_segment SUCCEEDS — even if begin() or the frame-0 publish
 * afterwards fails — so callers reliably know to harvest the frozen
 * record via vdog_segment_finalized(). [R6-4] It is ALSO set whenever
 * finalize PUBLISHED a record, even if it then returned
 * VDOG_ERR_SEG_SYNC under the [R5-3] storage-fault verdict: a caller
 * that checks *cut must never miss a published record. No record
 * published (flush/close failure before the tail) => *cut stays 0. */
static int cutover_to(vdog_segment_t *w, vdog_seg_close_reason_t reason,
                      uint64_t trigger_t_us, uint8_t *cut)
{
    const uint64_t published_before = w->segments_published;
    int rc = finalize_segment(w, reason, 1u, trigger_t_us);
    if (cut != NULL && w->segments_published != published_before) {
        *cut = 1u; /* a record exists to harvest, verdict or not         */
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    w->m.cutovers += 1u;
    return vdog_segment_begin(w);
}

int vdog_segment_append(vdog_segment_t *w, const uint8_t *data, size_t len,
                        uint64_t t_us, uint8_t *cut)
{
    uint32_t crc;
    uint32_t n;
    char line[VDOG_SEG_LINE_MAX];
    int guard;
    int rc;
    uint64_t pub_before; /* [R7-3] publication watermark for *cut         */

    if (w == NULL || w->inited == 0u) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (cut != NULL) {
        *cut = 0u;
    }
    pub_before = w->segments_published;
    if (w->state == VDOG_SEGMENT_FAULT) {
        return VDOG_ERR_SEG_FAULTED;
    }
    if (w->state != VDOG_SEGMENT_ACTIVE) {
        return VDOG_ERR_SEG_STATE;
    }
    if (data == NULL || len == 0u || len > (size_t)VDOG_SEG_FRAME_MAX_BYTES) {
        w->m.frames_dropped_size += 1u;
        w->seg_dropped_size += 1u;
        return VDOG_SEG_DROPPED_SIZE; /* DISTINCT from any storage error  */
    }
    /* O(1) SOI/EOI sanity (plan v2 L2): a cheap second opinion, not a
     * re-parse — the 1.3 validator is the source of truth. */
    if (len < 4u || data[0] != 0xFFu || data[1] != 0xD8u ||
        data[len - 2u] != 0xFFu || data[len - 1u] != 0xD9u) {
        w->m.frames_dropped_bad += 1u;
        w->seg_dropped_bad += 1u;
        return VDOG_SEG_DROPPED_MALFORMED;
    }
    if (w->have_ts != 0u && t_us <= w->last_abs_t_us) {
        w->m.frames_dropped_ts += 1u;
        w->seg_dropped_ts += 1u;
        return VDOG_SEG_DROPPED_TS; /* capture time is never falsified   */
    }
    if (t_us > VDOG_SEG_UINT53_MAX) {
        /* Emitted integers stay <= UINT53_MAX [v2 M1]: this frame could
         * never appear in a schema-valid record. */
        w->m.frames_dropped_ts += 1u;
        w->seg_dropped_ts += 1u;
        return VDOG_SEG_DROPPED_TS;
    }
    crc = vdog_crc32_buf(data, len);

    /* Close-before-cross: every bound is checked BEFORE the crossing
     * frame lands, and the crossing frame starts the next segment
     * (media §2/§5.4). At most two cutovers can trigger (duration
     * then size); the guard bounds the loop regardless.
     * [R3-M2] The "could this frame EVER fit" test is a property of the
     * FRAME, so it is measured on the FRAME-0 form of the line (seq 0,
     * offset 0, rel_t 0). Judging it on the current clip's line made a
     * frame that fits a fresh segment drop with SIZE (e.g. a 66-byte index
     * cap: frame 0 of clip N fits, the same JPEG's clip-N line does not).
     * The CURRENT-clip line stays the cutover trigger below: it is the
     * honest answer to "does it still fit HERE". */
    {
        const uint32_t n0 = build_index_line(line, (uint32_t)sizeof(line), 0u,
                                             0ull, (uint32_t)len, 0ull, crc);
        if (n0 == 0u) {
            return VDOG_ERR_SEG_CONFIG; /* unrepresentable line             */
        }
        if ((uint64_t)len > w->cfg.payload_limit ||
            (uint64_t)n0 > w->cfg.index_limit) {
            /* [R1-M2] A frame that could NEVER fit even an EMPTY
             * segment: honest SIZE drop decided BEFORE any cutover —
             * never a finalize into a segment where it still cannot
             * fit. */
            w->m.frames_dropped_size += 1u;
            w->seg_dropped_size += 1u;
            return VDOG_SEG_DROPPED_SIZE;
        }
    }
    for (guard = 0; guard < 3; ++guard) {
        const uint64_t rel = (w->have_ts != 0u) ? (t_us - w->base_abs_t_us)
                                                : 0u;
        n = build_index_line(line, (uint32_t)sizeof(line), w->seq,
                             w->payload_bytes, (uint32_t)len, rel, crc);
        if (n == 0u) {
            return VDOG_ERR_SEG_CONFIG; /* unrepresentable line         */
        }
        if (w->have_ts != 0u &&
            (rel >= w->cfg.duration_target_us ||
             rel >= VDOG_SEG_DURATION_HARD_MAX)) {
            rc = cutover_to(w, VDOG_SEG_CLOSE_DURATION, t_us, cut);
            if (rc != VDOG_OK) {
                return rc;
            }
            continue;
        }
        if (w->seq >= 1u &&
            (w->seq >= w->cfg.frame_limit ||
             w->payload_bytes + (uint64_t)len > w->cfg.payload_limit ||
             w->index_bytes + (uint64_t)n > w->cfg.index_limit)) {
            rc = cutover_to(w, VDOG_SEG_CLOSE_SIZE, t_us, cut);
            if (rc != VDOG_OK) {
                return rc;
            }
            continue;
        }
        break;
    }
    if (guard >= 3) {
        return VDOG_ERR_SEG_STATE; /* cannot happen: guard bound          */
    }

    /* Lazy frame 0 (plan v2 M2): nothing touches the card until the
     * FIRST accepted frame — begin() alone writes zero bytes, so a
     * begin->close(0 frames) cycle leaves no directory behind. */
    if (w->published == 0u) {
        if (w->seq != 0u) {
            return VDOG_ERR_SEG_STATE; /* cannot happen                   */
        }
        rc = resolve_clock(w, t_us);
        if (rc != VDOG_OK) {
            return rc; /* stale-clock refusal before any disk write (H2)  */
        }
        w->start_boot_us = t_us; /* FIRST accepted frame defines t=0     */
        w->base_abs_t_us = t_us;
        rc = publish_active(w, t_us);
        if (rc != VDOG_OK) {
            dispose_created(w);
            /* [R1-H3] The publish failed: this clip_id is BURNED (it
             * touched, or could have touched, the card). The writer
             * leaves ACTIVE so a later append can never reuse it — the
             * caller must begin() a fresh ID. Nothing was ever durable
             * here, so this is not FAULT territory: the sd QUALIFIED
             * gate keeps refusing every later call meanwhile.            */
            w->state = VDOG_SEGMENT_IDLE;
            /* Keep the typed verdict: STATE = the card left QUALIFIED,
             * ID_EXISTS = the name is taken, else the publish itself
             * was refused. Never flatten the distinction.              */
            return rc;
        }
        rc = open_parts(w);
        if (rc != VDOG_OK) {
            dispose_created(w);
            w->state = VDOG_SEGMENT_IDLE; /* [R1-H3] fresh ID needed     */
            return (rc == VDOG_ERR_SEG_ID_EXISTS) ? rc
                                                  : VDOG_ERR_SEG_ACTIVE_PUBLISH;
        }
    } else if (w->seq == 0u && w->have_ts == 0u &&
               t_us != w->base_abs_t_us) {
        /* [R1-B1] active.json is published (anchored at base_abs_t_us)
         * but NO frame is durable: a retry at the SAME anchor is the
         * only honest continuation (v2 B1). A different t_us would be
         * written under a record that does not describe it — and a
         * smaller one would underflow the relative clock. Burn the clip
         * and require a fresh begin(). (A failed repair that left the
         * session dead already FAULTED inside repair_frame.)            */
        dispose_created(w);
        w->state = VDOG_SEGMENT_IDLE;
        return VDOG_ERR_SEG_STATE;
    }
    {
        /* [R5-1] The staging record carries EXACTLY the fields the line
         * above was built from, so index_emit_staged() regenerates the
         * byte-for-byte same line (the G-series fixtures pin that format)
         * when — and only when — this frame's payload is durable. */
        vdog_seg_idx_rec_t rec;
        rec.seq = w->seq;
        rec.offset = w->payload_bytes;
        rec.size = (uint32_t)len;
        rec.rel_t_us = (w->have_ts != 0u) ? (t_us - w->base_abs_t_us) : 0u;
        rec.crc32 = crc;
        rc = write_frame(w, data, (uint32_t)len, &rec, n);
    }
    if (rc != VDOG_OK) {
        /* Clean repair (v2 B1): both files sit back at the pre-frame
         * boundary, the digests never saw the ghost bytes, state stays
         * ACTIVE — and a retry at a DIFFERENT anchor than the published
         * active.json is refused above [R1-B1]. A failed repair or a
         * dead session already FAULTED inside repair_frame.
         * [R7-3] The full-stage forced drain inside write_frame runs the
         * budget check too: if it fault-closed with a storage_fault
         * record, that record was PUBLISHED during this call and *cut
         * must say so even though this append failed.                  */
        if (cut != NULL && w->segments_published != pub_before) {
            *cut = 1u;
        }
        return rc;
    }
    w->last_abs_t_us = t_us;
    w->have_ts = 1u;

    /* Sync cadence (media §5.3): at most every sync_period, payload
     * THEN index. Clock faces are handled explicitly [v2 M4]: a
     * regression or a now_us() failure is NEVER silently treated as
     * "not yet due" — both force the pass (durability never depends on
     * a clock that lied). [R1-H1] A fatal sync (session died) is
     * propagated, never discarded; and the durability budget is
     * checked on EVERY append that still has unpersisted frames — not
     * only when the cadence pass fired. */
    {
        uint64_t now = 0u;
        int due = 1;

        if (w->cfg.now_us(w->cfg.now_ctx, &now) == VDOG_OK) {
            if (w->have_last_sync != 0u && now >= w->last_sync_us) {
                due = ((now - w->last_sync_us) >=
                       (uint64_t)w->cfg.sync_period_us)
                          ? 1
                          : 0;
            }
        } else {
            w->m.clock_failures += 1u; /* failed clock: sync anyway    */
        }
        if (due != 0) {
            rc = do_sync_pass(w);
            if (w->state == VDOG_SEGMENT_FAULT) {
                /* [R7-3] Uniform publication accounting (no publish is
                 * possible on this face, but *cut never lies either
                 * way).                                                */
                if (cut != NULL && w->segments_published != pub_before) {
                    *cut = 1u;
                }
                return rc; /* card gone mid-append: say so, immediately  */
            }
        }
        if (due != 0 || w->have_dirty != 0u) {
            /* [R7-2] The gate is have_dirty, NOT have_unpersisted: when
             * the clock failed on the FIRST dirty frame the window has
             * no start stamp (have_unpersisted = 0), and gating on it
             * let the writer accept frames forever on an unprovable,
             * never-checked budget while cadence was not due. Whatever
             * is dirty is whatever the budget must judge.              */
            const int drc = durability_check(w);
            /* [R7-3] *cut follows PUBLICATION, uniformly, on every
             * return path of this call: the budget fault-close above
             * publishes a storage_fault record just like a direct
             * cutover, and a caller checking *cut may never miss it.  */
            if (cut != NULL && w->segments_published != pub_before) {
                *cut = 1u;
            }
            return drc;
        }
    }
    /* [R7-3] Uniform publication accounting on the success face too (the
     * forced drain inside write_frame may have published this call). */
    if (cut != NULL && w->segments_published != pub_before) {
        *cut = 1u;
    }
    return VDOG_OK;
}

/* ---- queries --------------------------------------------------------------- */

vdog_segment_state_t vdog_segment_state(const vdog_segment_t *w)
{
    return (w == NULL || w->inited == 0u) ? VDOG_SEGMENT_IDLE : w->state;
}

int vdog_segment_finalized(const vdog_segment_t *w, vdog_segment_final_t *out)
{
    if (w == NULL || out == NULL || w->inited == 0u) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* [R8-1] PEEK the OLDEST pending handoff (capture order). Both the
     * cutover record and a same-append storage_fault record are
     * recoverable: drain with finalized_consume() until STATE. */
    if (w->final_q_len == 0u) {
        return VDOG_ERR_SEG_STATE;
    }
    *out = w->final_q[w->final_q_head];
    return VDOG_OK;
}

void vdog_segment_finalized_consume(vdog_segment_t *w)
{
    if (w == NULL) {
        return;
    }
    /* [R8-1] POP the oldest pending record (idempotent on empty). */
    if (w->final_q_len == 0u) {
        return;
    }
    memset(&w->final_q[w->final_q_head], 0,
           sizeof(w->final_q[w->final_q_head]));
    w->final_q_head = (uint8_t)((w->final_q_head + 1u) %
                                (uint8_t)VDOG_SEG_FINAL_Q_DEPTH);
    w->final_q_len -= 1u;
    if (w->final_q_len == 0u) {
        w->has_final = 0u; /* mirror: nothing pending any more          */
    }
}

int vdog_segment_metrics(const vdog_segment_t *w, vdog_segment_metrics_t *out)
{
    if (w == NULL || out == NULL || w->inited == 0u) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out = w->m;
    return VDOG_OK;
}

uint32_t vdog_segment_persisted_frames(const vdog_segment_t *w)
{
    return (w == NULL || w->inited == 0u) ? 0u : w->persisted_frames;
}

uint32_t vdog_segment_current_frames(const vdog_segment_t *w)
{
    if (w == NULL || w->inited == 0u || w->state != VDOG_SEGMENT_ACTIVE) {
        return 0u;
    }
    return w->seq;
}

int vdog_segment_current_id(const vdog_segment_t *w,
                            char clip_id_out[VDOG_SEG_ID_CHARS + 1u],
                            char clip_dir_out[VDOG_SD_PATH_MAX + 1u])
{
    if (w == NULL || w->inited == 0u) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (w->state != VDOG_SEGMENT_ACTIVE &&
        w->state != VDOG_SEGMENT_FINALIZED) {
        return VDOG_ERR_SEG_STATE;
    }
    if (clip_id_out != NULL) {
        memcpy(clip_id_out, w->clip_id, sizeof(w->clip_id));
    }
    if (clip_dir_out != NULL) {
        memcpy(clip_dir_out, w->clip_dir, sizeof(w->clip_dir));
    }
    return VDOG_OK;
}

/* Final-name path builder for the 1.6 handoff (plan v2 H4): 1.6
 * renames video.mjpg.part -> video.mjpg and frames.jsonl.part ->
 * frames.jsonl and publishes manifest.json beside the still-present
 * active.json — every final path comes from THIS builder over the
 * record's clip_dir, never from string guessing. out must hold
 * VDOG_SD_PATH_MAX + 1 bytes. */
int vdog_segment_final_path(const vdog_segment_final_t *f, const char *name,
                            char *out, size_t cap)
{
    size_t dl;
    size_t nl;
    size_t i;

    if (f == NULL || name == NULL || out == NULL || cap == 0u) {
        return VDOG_ERR_INVALID_ARG;
    }
    dl = seg_strlen(f->clip_dir);
    nl = seg_strlen(name);
    if (name[0] == '\0' || dl + 1u + nl + 1u > cap) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* [R1-L4] The builder is 1.6's only path source: reject an empty or
     * relative clip_dir and any name that is not a bare single component
     * (no separators, no traversal) before a byte is composed. */
    if (f->clip_dir[0] != '/') {
        return VDOG_ERR_INVALID_ARG;
    }
    for (i = 0u; i < nl; ++i) {
        const char c = name[i];
        if (c == '/' || c == '\\') {
            return VDOG_ERR_INVALID_ARG;
        }
    }
    if ((nl == 1u && name[0] == '.') ||
        (nl == 2u && name[0] == '.' && name[1] == '.')) {
        return VDOG_ERR_INVALID_ARG;
    }
    memcpy(out, f->clip_dir, dl);
    out[dl] = '/';
    memcpy(out + dl + 1u, name, nl + 1u);
    return VDOG_OK;
}
