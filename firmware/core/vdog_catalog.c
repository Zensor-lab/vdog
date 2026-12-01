/* vdog portable core — Stage 1.6 card catalog implementation.
 * See vdog_catalog.h for the contract; docs/plans/1.6-assignment.md §4.3
 * for the design rulings (B4, H2, H3, H4/Q5, Q2a). */

#include "vdog_catalog.h"

#include <string.h>

#include "vdog_hash.h"

#define CAT_UINT53 VDOG_SEG_UINT53_MAX

/* ---- canonical close_reason names (the manifest enum, frozen) ----------
 * Shared with the finalizer so the journal and the manifest can never
 * render two different spellings for one reason. "recovery" is NOT in
 * this table: Stage 1.6 never journals a recovered clip.                */
static const char *const CAT_CLOSE_REASONS[] = {
    "duration", "size", "settings", "clock_change", "shutdown",
    "storage_fault", "ota"
};

#define CAT_REASON_N (sizeof(CAT_CLOSE_REASONS) / sizeof(CAT_CLOSE_REASONS[0]))

const char *vdog_catalog_close_reason_name(vdog_seg_close_reason_t r)
{
    if ((unsigned)r < (unsigned)CAT_REASON_N) {
        return CAT_CLOSE_REASONS[(unsigned)r];
    }
    return (const char *)0;
}

static int is_hex_lower(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

/* <32 lower hex>-<8 lower hex> (the frozen clip_id grammar) */
static int cat_clip_id_ok(const char *s)
{
    unsigned i;

    for (i = 0u; i < VDOG_SEG_ID_HEX_CHARS; ++i) {
        if (!is_hex_lower(s[i])) {
            return 0;
        }
    }
    if (s[VDOG_SEG_ID_HEX_CHARS] != '-') {
        return 0;
    }
    for (i = VDOG_SEG_ID_HEX_CHARS + 1u; i < VDOG_SEG_ID_CHARS; ++i) {
        if (!is_hex_lower(s[i])) {
            return 0;
        }
    }
    return s[VDOG_SEG_ID_CHARS] == '\0';
}

/* Structural check of the fixed 24-char RFC3339-ms-Z form. The writer
 * calendar-validated its own stamps; a FOREIGN card failing even this
 * shape is treated as a bad line, never half-trusted.                   */
static int cat_utc_ok(const char *s)
{
    /* ONE grammar for the whole project: the writer's public RFC3339-ms-Z
     * validator (fixed layout + real calendar) is the same oracle the
     * active.json path uses, so a stamp the writer emitted can never be a
     * "bad line" here. A FOREIGN card failing even this shape is skipped,
     * never half-trusted.                                                   */
    return vdog_segment_valid_clock_utc(s);
}

/* ---------------------------------------------------------------------- */
/* The chunked stream reader: the ONE RAM window every scan uses [H4].    */

typedef struct {
    vdog_sd_t *sd;
    vdog_sd_handle_t h;
    uint8_t open;
    uint8_t buf[VDOG_CATALOG_CHUNK];
    uint32_t fill;
    uint32_t pos;
    uint8_t eof;
} cat_stream_t;

static int cs_open(cat_stream_t *st, vdog_sd_t *sd, const char *path,
                   uint8_t *exists)
{
    int rc;

    memset(st, 0, sizeof(*st));
    st->sd = sd;
    *exists = 0u;
    rc = vdog_sd_open_recording(sd, path, 0u, 0u, &st->h);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        return VDOG_OK; /* an absent journal is an empty journal            */
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    st->open = 1u;
    *exists = 1u;
    return VDOG_OK;
}

static int cs_get(cat_stream_t *st, uint8_t *c, uint8_t *ok)
{
    uint32_t got = 0u;
    int rc;

    for (;;) {
        if (st->pos < st->fill) {
            *c = st->buf[st->pos++];
            *ok = 1u;
            return VDOG_OK;
        }
        if (st->eof != 0u) {
            *ok = 0u;
            return VDOG_OK;
        }
        rc = vdog_sd_read(st->sd, &st->h, st->buf, VDOG_CATALOG_CHUNK, &got);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (got == 0u) {
            st->eof = 1u;
            continue;
        }
        st->fill = got;
        st->pos = 0u;
    }
}

static void cs_close(cat_stream_t *st)
{
    if (st->open != 0u) {
        (void)vdog_sd_close(st->sd, &st->h);
        st->open = 0u;
    }
}

/* One journal line, newline stripped. found==0 only on a clean EOF with
 * nothing pending; torn==1 marks a final line WITHOUT its newline (a
 * crash's residue); overflow==1 marks a line beyond cap. Both are skipped
 * and counted by the callers — never emitted, never fatal.               */
static int cat_line_next(cat_stream_t *st, char *line, uint32_t cap,
                         uint8_t *found, uint8_t *torn, uint8_t *overflow)
{
    uint32_t n = 0u;
    uint8_t any = 0u;
    uint8_t over = 0u;
    uint8_t c;
    uint8_t ok;
    int rc;

    *found = 0u;
    *torn = 0u;
    *overflow = 0u;
    for (;;) {
        rc = cs_get(st, &c, &ok);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (ok == 0u) {
            if (any != 0u) {
                line[n] = '\0';
                *found = 1u;
                *torn = 1u; /* bytes with no terminator: crash residue     */
            }
            return VDOG_OK;
        }
        any = 1u;
        if (c == (uint8_t)'\n') {
            line[n] = '\0';
            *found = 1u;
            *overflow = over;
            return VDOG_OK;
        }
        if (n + 1u < cap) {
            line[n++] = (char)c;
        } else {
            over = 1u; /* keep draining to the newline, never emit it       */
        }
    }
}

/* ---------------------------------------------------------------------- */
/* Canonical builders + the strict parser (all-or-nothing grammar)         */

#define CAT_NEEDLE_CRC   ",\"crc32\":\""
#define CAT_NEEDLE_LEN   10u              /* strlen(CAT_NEEDLE_CRC)          */
#define CAT_CRC_DIGITS   8u
#define CAT_TAIL_LEN     (CAT_NEEDLE_LEN + CAT_CRC_DIGITS + 2u) /* …"x}",…  */

static void cat_put_str(char *s, size_t cap, size_t *n, const char *lit)
{
    size_t k = 0u;

    while (lit[k] != '\0' && *n + 1u < cap) {
        s[(*n)++] = lit[k++];
    }
    s[*n] = '\0';
    if (lit[k] != '\0') {
        *n = cap; /* overflow marker: the caller rejects the whole line     */
    }
}

static void cat_put_u64(char *s, size_t cap, size_t *n, uint64_t v)
{
    char tmp[20];
    uint32_t t = 0u;

    if (v == 0ull) {
        cat_put_str(s, cap, n, "0");
        return;
    }
    while (v != 0ull) {
        tmp[t++] = (char)('0' + (uint32_t)(v % 10ull));
        v /= 10ull;
    }
    while (t != 0u && *n + 1u < cap) {
        s[(*n)++] = tmp[--t];
    }
    s[*n] = '\0';
    if (t != 0u) {
        *n = cap;
    }
}

/* Seals a body of body_len bytes with the canonical crc suffix + newline. */
static int cat_seal(char *line, size_t cap, size_t body_len)
{
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    size_t n = body_len;

    cat_put_str(line, cap, &n, CAT_NEEDLE_CRC);
    if (n == cap) {
        return -1;
    }
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)line, body_len), hex);
    cat_put_str(line, cap, &n, hex);
    cat_put_str(line, cap, &n, "\"}\n");
    return (n == cap) ? -1 : 0;
}

static int cat_build_reserve(char *out, size_t cap, uint64_t order)
{
    size_t n = 0u;

    cat_put_str(out, cap, &n, "{\"v\":1,\"op\":\"reserve\",\"capture_order\":");
    if (n == cap) {
        return -1;
    }
    cat_put_u64(out, cap, &n, order);
    if (n == cap) {
        return -1;
    }
    return cat_seal(out, cap, n);
}

/* The clip line's field ORDER is frozen (header contract). */
static int cat_build_clip(char *out, size_t cap,
                          const vdog_segment_final_t *f, uint64_t total_bytes)
{
    const char *reason = vdog_catalog_close_reason_name(f->close_reason);
    size_t n = 0u;

    if (reason == (const char *)0) {
        return -1;
    }
    cat_put_str(out, cap, &n, "{\"v\":1,\"op\":\"clip\",\"clip_id\":\"");
    cat_put_str(out, cap, &n, f->clip_id);
    cat_put_str(out, cap, &n, "\",\"capture_order\":");
    cat_put_u64(out, cap, &n, f->capture_order);
    cat_put_str(out, cap, &n, ",\"start_boot_us\":");
    cat_put_u64(out, cap, &n, f->start_boot_us);
    cat_put_str(out, cap, &n, ",\"start_utc\":");
    if (f->clock.source == VDOG_SEG_CLOCK_UNKNOWN || f->clock.has_utc == 0u) {
        cat_put_str(out, cap, &n, "null");
    } else {
        cat_put_str(out, cap, &n, "\"");
        cat_put_str(out, cap, &n, f->clock.start_utc);
        cat_put_str(out, cap, &n, "\"");
    }
    cat_put_str(out, cap, &n, ",\"duration_us\":");
    cat_put_u64(out, cap, &n, f->duration_us);
    cat_put_str(out, cap, &n, ",\"frame_count\":");
    cat_put_u64(out, cap, &n, (uint64_t)f->frame_count);
    cat_put_str(out, cap, &n, ",\"bytes\":");
    cat_put_u64(out, cap, &n, total_bytes);
    cat_put_str(out, cap, &n, ",\"close_reason\":\"");
    cat_put_str(out, cap, &n, reason);
    cat_put_str(out, cap, &n, "\",\"recovered\":false");
    if (n == cap) {
        return -1;
    }
    return cat_seal(out, cap, n);
}

/* ---- strict walk over the canonical grammar ---------------------------- */

typedef struct {
    const char *s;
    size_t n;   /* exclusive end (== crc body start: the tail is verified
                * separately, so the walk can never read into it)          */
    size_t p;
    int bad;
} cat_walk_t;

static void cw_eat(cat_walk_t *w, const char *lit)
{
    size_t k = 0u;

    while (lit[k] != '\0') {
        if (w->p + k >= w->n || w->s[w->p + k] != lit[k]) {
            w->bad = 1;
            return;
        }
        k++;
    }
    w->p += k;
}

/* Canonical nonnegative decimal only: "0" | [1-9][0-9]*, value <= max.
 * Leading zeros, signs, exponents and fraction dots are all ONE bad line. */
static void cw_u64(cat_walk_t *w, uint64_t max, uint64_t *out)
{
    uint64_t v = 0ull;

    if (w->p >= w->n || w->s[w->p] < '0' || w->s[w->p] > '9') {
        w->bad = 1;
        return;
    }
    if (w->s[w->p] == '0') {
        w->p++;
        if (w->p < w->n && w->s[w->p] >= '0' && w->s[w->p] <= '9') {
            w->bad = 1; /* "0…" is not canonical notation                   */
            return;
        }
        *out = 0ull;
        return;
    }
    while (w->p < w->n && w->s[w->p] >= '0' && w->s[w->p] <= '9') {
        if (v > (max / 10ull)) {
            w->bad = 1;
            return;
        }
        v = v * 10ull + (uint64_t)(w->s[w->p] - '0');
        if (v > max) {
            w->bad = 1;
            return;
        }
        w->p++;
    }
    *out = v;
}

static void cw_str(cat_walk_t *w, char *out, size_t cap)
{
    size_t n = 0u;

    cw_eat(w, "\"");
    if (w->bad != 0) {
        return;
    }
    while (w->p < w->n && w->s[w->p] != '"') {
        if (w->s[w->p] == '\\' || (unsigned char)w->s[w->p] < 0x20u) {
            w->bad = 1; /* escapes/controls never appear in canonical lines */
            return;
        }
        if (n + 1u >= cap) {
            w->bad = 1;
            return;
        }
        out[n++] = w->s[w->p++];
    }
    out[n] = '\0';
    cw_eat(w, "\"");
}

/* Returns 0 for a trusted line (fields filled), -1 for a line that must be
 * skipped + counted. entry may be NULL (a reserve-only scan then refuses a
 * clip line as "not what I came for" — callers pass what they need).      */
static int cat_parse(const char *line, size_t len, uint8_t *is_reserve,
                     uint64_t *order, vdog_catalog_entry_t *entry)
{
    cat_walk_t w;
    size_t body;
    size_t k;
    char want[VDOG_CRC32_HEX_CHARS + 1u];
    char got[VDOG_CRC32_HEX_CHARS + 1u];
    uint64_t scratch = 0ull;
    const char *reason;

    *is_reserve = 0u;
    *order = 0ull;
    if (entry != (vdog_catalog_entry_t *)0) {
        memset(entry, 0, sizeof(*entry));
    }
    if (len < CAT_TAIL_LEN + 2u || len > VDOG_CATALOG_LINE_MAX) {
        return -1;
    }
    /* The crc tail sits at a DETERMINISTIC offset — a line whose tail is
     * not exactly ,"crc32":"<8 hex>"} is not one of ours.                 */
    body = len - CAT_TAIL_LEN;
    for (k = 0u; k < CAT_NEEDLE_LEN; ++k) {
        if (line[body + k] != CAT_NEEDLE_CRC[k]) {
            return -1;
        }
    }
    if (line[len - 1u] != '}' || line[len - 2u] != '"') {
        return -1;
    }
    for (k = 0u; k < CAT_CRC_DIGITS; ++k) {
        if (!is_hex_lower(line[body + CAT_NEEDLE_LEN + k])) {
            return -1;
        }
        got[k] = line[body + CAT_NEEDLE_LEN + k];
    }
    got[CAT_CRC_DIGITS] = '\0';
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)line, body), want);
    if (memcmp(want, got, CAT_CRC_DIGITS) != 0) {
        return -1; /* crc mismatch: the line is untrusted, not repairable   */
    }

    w.s = line;
    w.n = body;
    w.p = 0u;
    w.bad = 0;
    cw_eat(&w, "{\"v\":1,\"op\":\"");
    if (w.bad != 0) {
        return -1;
    }
    if (w.p + 8u <= w.n && memcmp(w.s + w.p, "reserve\"", 8u) == 0) {
        w.p += 8u;
        *is_reserve = 1u;
        cw_eat(&w, ",\"capture_order\":");
        cw_u64(&w, CAT_UINT53, order);
        if (w.bad != 0 || w.p != w.n) {
            return -1;
        }
        return 0;
    }
    if (entry == (vdog_catalog_entry_t *)0) {
        return -1;
    }
    if (w.p + 5u > w.n || memcmp(w.s + w.p, "clip\"", 5u) != 0) {
        return -1;
    }
    w.p += 5u;
    cw_eat(&w, ",\"clip_id\":\"");
    if (w.bad != 0 || w.p + VDOG_SEG_ID_CHARS > w.n) {
        return -1;
    }
    memcpy(entry->clip_id, w.s + w.p, VDOG_SEG_ID_CHARS);
    entry->clip_id[VDOG_SEG_ID_CHARS] = '\0';
    if (!cat_clip_id_ok(entry->clip_id)) {
        return -1;
    }
    w.p += VDOG_SEG_ID_CHARS;
    cw_eat(&w, "\",\"capture_order\":");
    cw_u64(&w, CAT_UINT53, &scratch);
    *order = scratch; /* a clip line reserves its order too: the seeding
                       * scan must see it even if its reserve line was lost */
    cw_eat(&w, ",\"start_boot_us\":");
    cw_u64(&w, CAT_UINT53, &scratch); /* structural only: not projected    */
    (void)scratch;
    cw_eat(&w, ",\"start_utc\":");
    if (w.bad != 0) {
        return -1;
    }
    if (w.p + 4u <= w.n && memcmp(w.s + w.p, "null", 4u) == 0) {
        w.p += 4u;
    } else {
        cw_str(&w, entry->start_utc, sizeof(entry->start_utc));
        if (w.bad != 0 || !cat_utc_ok(entry->start_utc)) {
            return -1;
        }
    }
    cw_eat(&w, ",\"duration_us\":");
    cw_u64(&w, CAT_UINT53, &entry->duration_us);
    cw_eat(&w, ",\"frame_count\":");
    cw_u64(&w, CAT_UINT53, &entry->frame_count);
    cw_eat(&w, ",\"bytes\":");
    cw_u64(&w, CAT_UINT53, &entry->bytes);
    cw_eat(&w, ",\"close_reason\":\"");
    reason = (const char *)0;
    for (k = 0u; k < CAT_REASON_N; ++k) {
        size_t rl = strlen(CAT_CLOSE_REASONS[k]);

        if (w.p + rl + 1u <= w.n && memcmp(w.s + w.p, CAT_CLOSE_REASONS[k],
                                           rl) == 0 &&
            w.s[w.p + rl] == '"') {
            reason = CAT_CLOSE_REASONS[k];
            w.p += rl + 1u;
            break;
        }
    }
    if (reason == (const char *)0) {
        return -1;
    }
    cw_eat(&w, ",\"recovered\":false");
    if (w.bad != 0 || w.p != w.n) {
        return -1; /* trailing junk inside the crc body is a bad line       */
    }
    /* A clip line whose own numbers are impossible is as untrusted as one
     * whose crc is wrong: frame_count must fit the frozen contract.        */
    return (entry->frame_count == 0ull || entry->frame_count > VDOG_SEG_FRAMES_MAX ||
            entry->duration_us == 0ull ||
            entry->duration_us > VDOG_SEG_DURATION_HARD_MAX) ? -1 : 0;
}
/* ---------------------------------------------------------------------- */
/* Paths (every one derived from the storage root; nothing is guessed)     */

static int cat_join(const vdog_catalog_t *cat, const char *rel, char *out,
                    size_t cap)
{
    size_t pl, rl;

    if (cat == NULL || rel == NULL || out == NULL || cat->prefix[0] == '\0') {
        return -1;
    }
    pl = strlen(cat->prefix);
    rl = strlen(rel);
    if (pl + rl + 1u > cap) {
        return -1; /* the derivation would not fit the frozen path budget   */
    }
    memcpy(out, cat->prefix, pl);
    memcpy(out + pl, rel, rl + 1u);
    return 0;
}

int vdog_catalog_journal_path(const vdog_catalog_t *cat, char *out,
                              size_t cap)
{
    return cat_join(cat, VDOG_CATALOG_JOURNAL_NAME, out, cap);
}

static int cat_manifest_path(const vdog_catalog_t *cat, const char *clip_id,
                             char *out, size_t cap)
{
    size_t pl, il;
    char *p;

    if (cat == NULL || clip_id == NULL || out == NULL) {
        return -1;
    }
    pl = strlen(cat->prefix);
    il = strlen(VDOG_CATALOG_CLIPS_DIR) + 1u + VDOG_SEG_ID_CHARS + 1u +
         strlen(VDOG_CATALOG_MANIFEST_NAME);
    if (pl + il + 1u > cap) {
        return -1;
    }
    p = out;
    memcpy(p, cat->prefix, pl);
    p += pl;
    memcpy(p, VDOG_CATALOG_CLIPS_DIR, strlen(VDOG_CATALOG_CLIPS_DIR));
    p += strlen(VDOG_CATALOG_CLIPS_DIR);
    *p++ = '/';
    memcpy(p, clip_id, VDOG_SEG_ID_CHARS);
    p += VDOG_SEG_ID_CHARS;
    *p++ = '/';
    memcpy(p, VDOG_CATALOG_MANIFEST_NAME, strlen(VDOG_CATALOG_MANIFEST_NAME));
    p += strlen(VDOG_CATALOG_MANIFEST_NAME);
    *p = '\0';
    return 0;
}

/* ---- manifest proof [H2]: a page emits a clip ONLY when its manifest
 * is a proven regular file inside the frozen size window. Anything that
 * is not a bounded "not there" propagates — a page never silently claims
 * an empty card because the card went away mid-scan.                     */
static int cat_manifest_proven(const vdog_catalog_t *cat, const char *clip_id,
                              uint8_t *proven)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    vdog_sd_stat_t st;
    int rc;

    *proven = 0u;
    if (cat_manifest_path(cat, clip_id, path, sizeof(path)) != 0) {
        return VDOG_OK; /* unrepresentable => cannot be a published clip   */
    }
    memset(&st, 0, sizeof(st));
    rc = vdog_sd_stat(cat->sd, path, &st);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        return VDOG_OK;
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    if (st.exists == 0u || st.is_dir != 0u) {
        return VDOG_OK;
    }
    *proven = (st.size >= VDOG_CATALOG_MANIFEST_MIN &&
               st.size <= VDOG_CATALOG_MANIFEST_MAX) ? 1u : 0u;
    return VDOG_OK;
}

/* ---------------------------------------------------------------------- */
/* Journal streaming (the one O(1)-RAM scan shared by init, dedupe and
 * paging — plan §4.3 [H4]: NO tail-scan shortcut, the whole journal is
 * the source of truth).                                                   */

typedef int (*cat_line_cb)(void *arg, const char *line, size_t len,
                           uint8_t trusted, uint8_t *stop);

static int cat_scan(vdog_catalog_t *cat, cat_line_cb cb, void *arg)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    char line[VDOG_CATALOG_LINE_MAX + 1u];
    cat_stream_t st;
    uint8_t exists, found, torn, over, stop;
    int rc;

    if (vdog_catalog_journal_path(cat, path, sizeof(path)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = cs_open(&st, cat->sd, path, &exists);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists == 0u) {
        return VDOG_OK; /* no journal yet: zero lines is a clean answer     */
    }
    stop = 0u;
    for (;;) {
        rc = cat_line_next(&st, line, (uint32_t)sizeof(line), &found, &torn,
                           &over);
        if (rc != VDOG_OK) {
            cs_close(&st);
            return rc;
        }
        if (found == 0u) {
            break;
        }
        rc = cb(arg, line, strlen(line), (torn == 0u && over == 0u) ? 1u : 0u,
                &stop);
        if (rc != VDOG_OK) {
            cs_close(&st);
            return rc;
        }
        if (stop != 0u) {
            break;
        }
    }
    cs_close(&st);
    return VDOG_OK;
}

/* ---- reservation cursor seeding ---------------------------------------- */

static int cat_append_line(vdog_catalog_t *cat, const char *line, size_t len);

typedef struct {
    uint8_t have;
    uint64_t max;
    uint64_t bad;
} cat_order_scan_t;

static int order_scan_cb(void *arg, const char *line, size_t len,
                         uint8_t trusted, uint8_t *stop)
{
    cat_order_scan_t *s = (cat_order_scan_t *)arg;
    vdog_catalog_entry_t e;
    uint8_t is_reserve;
    uint64_t order;

    (void)stop;
    if (trusted == 0u ||
        cat_parse(line, len, &is_reserve, &order, &e) != 0) {
        s->bad++; /* untrusted lines carry NO reservation claim             */
        return VDOG_OK;
    }
    if (s->have == 0u || order > s->max) {
        s->max = order;
    }
    s->have = 1u;
    return VDOG_OK;
}

static int cat_seed(vdog_catalog_t *cat)
{
    cat_order_scan_t s;
    int rc;

    memset(&s, 0, sizeof(s));
    rc = cat_scan(cat, order_scan_cb, &s);
    if (rc != VDOG_OK) {
        cat->metrics.bad_lines += s.bad;
        return rc;
    }
    cat->metrics.bad_lines += s.bad;
    cat->next_order = (s.have != 0u) ? (s.max + 1ull) : 0ull;
    cat->have_order = 1u;
    return VDOG_OK;
}

/* ---------------------------------------------------------------------- */
/* Public: configure + seed                                                 */

int vdog_catalog_init(vdog_catalog_t *cat, vdog_sd_t *sd,
                      const char *storage_root_prefix)
{
    size_t pl;
    char path[VDOG_SD_PATH_MAX + 1u];
    int rc;

    if (cat == NULL || sd == NULL || storage_root_prefix == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    pl = strlen(storage_root_prefix);
    /* The root must be a canonical directory spelling with its trailing
     * '/': the journal and the clips tree are derived by CONCATENATION,
     * so this is the one place the shape is pinned [B3-2].                */
    if (pl == 0u || pl > VDOG_SD_PATH_MAX ||
        storage_root_prefix[pl - 1u] != '/' ||
        storage_root_prefix[0] != '/' ||
        strstr(storage_root_prefix, "//") != NULL ||
        strstr(storage_root_prefix, "..") != NULL ||
        /* A root that IS the clips tree would put catalog.jsonl INSIDE the
         * tree it enumerates: the journal lives BESIDE clips/, never under
         * it (§4.3).                                                        */
        (pl >= sizeof(VDOG_CATALOG_CLIPS_DIR) &&
         memcmp(storage_root_prefix + pl - sizeof(VDOG_CATALOG_CLIPS_DIR),
                VDOG_CATALOG_CLIPS_DIR "/",
                sizeof(VDOG_CATALOG_CLIPS_DIR) - 1u) == 0)) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(cat, 0, sizeof(*cat));
    cat->sd = sd;
    memcpy(cat->prefix, storage_root_prefix, pl + 1u);
    if (vdog_catalog_journal_path(cat, path, sizeof(path)) != 0) {
        memset(cat, 0, sizeof(*cat));
        return VDOG_ERR_INVALID_ARG; /* journal name would not fit          */
    }
    rc = cat_seed(cat);
    if (rc != VDOG_OK) {
        cat->have_order = 0u; /* reserve_order re-seeds lazily on demand     */
        return rc;
    }
    return VDOG_OK;
}

/* ---------------------------------------------------------------------- */
/* Durable reservation (the writer's reserve_order hook) [Q5 Option A]     */

int vdog_catalog_reserve_order(void *ctx, uint64_t *out_order)
{
    vdog_catalog_t *cat = (vdog_catalog_t *)ctx;
    char line[VDOG_CATALOG_LINE_MAX + 1u];
    uint64_t order;
    int rc;

    if (cat == NULL || out_order == NULL || cat->sd == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (vdog_sd_state(cat->sd) != VDOG_SD_QUALIFIED) {
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    if (cat->have_order == 0u) {
        rc = cat_seed(cat); /* init never got to scan: seed now              */
        if (rc != VDOG_OK) {
            return rc;
        }
    }
    if (cat->next_order > CAT_UINT53) {
        return VDOG_ERR_SEG_ORDER; /* the reservation space is exhausted     */
    }
    order = cat->next_order;
    if (cat_build_reserve(line, sizeof(line), order) != 0) {
        return VDOG_ERR_CAT_LINE_TOO_LONG;
    }
    rc = cat_append_line(cat, line, strlen(line));
    if (rc != VDOG_OK) {
        return rc; /* NOT reserved: the cursor does not advance, so the
                    * order can never be handed out twice [B6]              */
    }
    cat->next_order = order + 1ull;
    *out_order = order;
    return VDOG_OK;
}
/* ---------------------------------------------------------------------- */
/* Durable append (write + flush) with crash hygiene [B6]:                  */
/*   * a torn tail (last byte != '\n', a crash's residue) is healed with a  */
/*     leading newline BEFORE the new line, so a half line can never splice  */
/*     with ours and poison TWO records;                                     */
/*   * ANY failure truncates back to the pre-append size, so a partial line  */
/*     never survives to be counted as a reservation.                        */

static int cat_append_line(vdog_catalog_t *cat, const char *line, size_t len)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    vdog_sd_handle_t h;
    uint64_t pre = 0ull;
    uint32_t wrote = 0u;
    uint8_t last = 0u;
    uint32_t got = 0u;
    int rc;

    if (vdog_catalog_journal_path(cat, path, sizeof(path)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = vdog_sd_open_recording(cat->sd, path, 0u, 1u, &h);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        rc = vdog_sd_open_recording(cat->sd, path, 1u, 1u, &h); /* exclusive */
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = vdog_sd_size(cat->sd, &h, &pre);
    if (rc == VDOG_OK && pre > 0ull) {
        rc = vdog_sd_seek(cat->sd, &h, pre - 1ull);
        if (rc == VDOG_OK) {
            rc = vdog_sd_read(cat->sd, &h, &last, 1u, &got);
        }
        if (rc == VDOG_OK && got == 1u && last != (uint8_t)'\n') {
            cat->metrics.torn_lines++; /* heal: the residue stays ONE bad
                                        * line and our line starts clean    */
            last = (uint8_t)'\n';
            wrote = 0u;
            /* Position EXPLICITLY (the probe read above moved the handle's
             * offset): the heal byte is APPENDED at the old end, never
             * written over the residue.                                     */
            rc = vdog_sd_seek(cat->sd, &h, pre);
            if (rc == VDOG_OK) {
                rc = vdog_sd_write(cat->sd, &h, &last, 1u, &wrote);
            }
            if (rc == VDOG_OK && wrote != 1u) {
                rc = VDOG_ERR_DRIVER;
            }
            if (rc == VDOG_OK) {
                pre += 1ull;
            }
        }
    }
    if (rc == VDOG_OK) {
        rc = vdog_sd_seek(cat->sd, &h, pre);
    }
    if (rc == VDOG_OK) {
        wrote = 0u;
        rc = vdog_sd_write(cat->sd, &h, (const uint8_t *)line, (uint32_t)len,
                           &wrote);
        if (rc == VDOG_OK && wrote != (uint32_t)len) {
            rc = VDOG_ERR_DRIVER; /* a short commit is the driver's word,
                                   * never re-tried or guessed here         */
        }
    }
    if (rc == VDOG_OK) {
        rc = vdog_sd_flush(cat->sd, &h);
    }
    if (rc != VDOG_OK) {
        (void)vdog_sd_truncate(cat->sd, &h, pre); /* rollback to the size
                                                   * measured on entry       */
        (void)vdog_sd_close(cat->sd, &h);
        cat->metrics.journal_append_fails++;
        return rc;
    }
    rc = vdog_sd_close(cat->sd, &h);
    if (rc != VDOG_OK) {
        cat->metrics.journal_append_fails++;
    }
    return rc;
}
/* ---- clip journaling (finalizer step 6) -------------------------------- */

typedef struct {
    const char *want;
    uint8_t found;
} cat_dup_scan_t;

static int dup_scan_cb(void *arg, const char *line, size_t len,
                       uint8_t trusted, uint8_t *stop)
{
    cat_dup_scan_t *s = (cat_dup_scan_t *)arg;
    vdog_catalog_entry_t e;
    uint8_t is_reserve;
    uint64_t order;

    if (trusted == 0u ||
        cat_parse(line, len, &is_reserve, &order, &e) != 0 ||
        is_reserve != 0u) {
        return VDOG_OK;
    }
    if (strcmp(e.clip_id, s->want) == 0) {
        s->found = 1u;
        *stop = 1u;
    }
    return VDOG_OK;
}

int vdog_catalog_append(vdog_sd_t *sd, vdog_catalog_t *cat,
                        const vdog_segment_final_t *final,
                        uint64_t total_bytes)
{
    cat_dup_scan_t dup;
    uint64_t sum;
    char line[VDOG_CATALOG_LINE_MAX + 1u];
    int rc;

    if (sd == NULL || cat == NULL || final == NULL || cat->sd != sd) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (final->recovered != 0u) {
        return VDOG_ERR_INVALID_ARG; /* reconstruction is Stage 1.7 [B2]     */
    }
    if (!cat_clip_id_ok(final->clip_id)) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* [B4] "bytes" is payload + index, overflow-checked HERE so no page can
     * ever report a wrapped size.                                           */
    sum = final->payload_bytes + final->index_bytes;
    if (sum < final->payload_bytes || sum != total_bytes ||
        total_bytes > CAT_UINT53) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (cat_build_clip(line, sizeof(line), final, total_bytes) != 0) {
        return VDOG_ERR_CAT_LINE_TOO_LONG;
    }
    /* [B6] whole-job retry idempotency: a clip line already committed for
     * this id is ABSORBED — a re-publication never duplicates a line.      */
    memset(&dup, 0, sizeof(dup));
    dup.want = final->clip_id;
    rc = cat_scan(cat, dup_scan_cb, &dup);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (dup.found != 0u) {
        cat->metrics.republishes++;
        if (cat->metrics.journal_pending > 0ull) {
            cat->metrics.journal_pending--;
        }
        return VDOG_OK;
    }
    rc = cat_append_line(cat, line, strlen(line));
    if (rc == VDOG_OK && cat->metrics.journal_pending > 0ull) {
        cat->metrics.journal_pending--;
    }
    return rc;
}
/* ---------------------------------------------------------------------- */
/* Manifest-proven pages [H2][H3]                                          */

typedef struct {
    const vdog_catalog_t *cat;
    const char *cursor; /* NULL = from the beginning                        */
    uint8_t past;       /* the cursor position has been passed              */
    uint8_t cursor_hit; /* the cursor's clip_id was found in the journal    */
    vdog_catalog_entry_t *entries;
    uint32_t cap;
    uint32_t n;
    uint32_t limit;
    uint8_t has_more;
    uint64_t bad;
    char last_id[VDOG_SEG_ID_CHARS + 1u];
} cat_page_scan_t;

static int page_cb(void *arg, const char *line, size_t len, uint8_t trusted,
                   uint8_t *stop)
{
    cat_page_scan_t *s = (cat_page_scan_t *)arg;
    vdog_catalog_entry_t e;
    uint8_t is_reserve, proven;
    uint64_t order;
    int rc;

    if (trusted == 0u ||
        cat_parse(line, len, &is_reserve, &order, &e) != 0) {
        s->bad++; /* reserve / malformed / bad-crc lines: skipped, never
                   * emitted, never fatal — "incomplete clips never appear"
                   * is a READ-time rule [H2]                                */
        return VDOG_OK;
    }
    if (is_reserve != 0u) {
        return VDOG_OK;
    }
    if (s->past == 0u) {
        /* EXACT-position cursor [H3]: the match is by clip_id AT ITS
         * JOURNAL POSITION, never by strcmp (a <32hex-boot>-<seq> id is
         * not lexicographic across reboots).                                */
        if (strcmp(e.clip_id, s->cursor) == 0) {
            s->past = 1u;
            s->cursor_hit = 1u;
        }
        return VDOG_OK;
    }
    rc = cat_manifest_proven(s->cat, e.clip_id, &proven);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (proven == 0u) {
        return VDOG_OK; /* journaled but no proven manifest: invisible      */
    }
    if (s->n < s->limit && s->n < s->cap) {
        s->entries[s->n++] = e;
        memcpy(s->last_id, e.clip_id, VDOG_SEG_ID_CHARS + 1u);
        return VDOG_OK; /* the NEXT proven candidate sets has_more          */
    }
    s->has_more = 1u;
    *stop = 1u;
    return VDOG_OK;
}

int vdog_catalog_page(vdog_sd_t *sd, vdog_catalog_t *cat,
                      const vdog_catalog_cursor_t *after, uint32_t limit,
                      vdog_catalog_entry_t *entries, uint32_t cap,
                      vdog_catalog_page_info_t *out)
{
    cat_page_scan_t s;
    int rc;

    if (sd == NULL || cat == NULL || out == NULL || cat->sd != sd) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Every argument refusal happens BEFORE any driver call [H2].          */
    if (limit == 0u || limit > VDOG_CATALOG_PAGE_MAX) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (entries == NULL || cap < limit) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (after != NULL && after->clip_id[0] != '\0' &&
        !cat_clip_id_ok(after->clip_id)) {
        return VDOG_ERR_INVALID_ARG; /* malformed cursor SYNTAX is an
                                      * argument error, not an expiry        */
    }
    memset(out, 0, sizeof(*out));
    memset(&s, 0, sizeof(s));
    s.cat = cat;
    s.entries = entries;
    s.cap = cap;
    s.limit = limit;
    s.cursor = (after != NULL && after->clip_id[0] != '\0') ? after->clip_id
                                                            : (const char *)0;
    s.past = (s.cursor == NULL) ? 1u : 0u;
    rc = cat_scan(cat, page_cb, &s);
    cat->metrics.bad_lines += s.bad;
    if (rc != VDOG_OK) {
        return rc;
    }
    if (s.cursor != NULL && s.cursor_hit == 0u) {
        cat->metrics.cursor_expired++;
        return VDOG_ERR_CAT_CURSOR_EXPIRED; /* DISTINCT from an empty page
                                             * [H3]: the token is stale      */
    }
    out->n = s.n;
    out->has_more = s.has_more;
    if (s.has_more != 0u) {
        memcpy(out->next_cursor.clip_id, s.last_id, VDOG_SEG_ID_CHARS + 1u);
    } /* else the cursor stays ZEROED — never a stale token [H3]            */
    return VDOG_OK;
}

