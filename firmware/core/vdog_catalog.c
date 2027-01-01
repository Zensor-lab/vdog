/* vdog portable core — Stage 1.6 card catalog implementation.
 * See vdog_catalog.h for the contract; docs/plans/1.6-assignment.md §4.3
 * for the design rulings (B4, H2, H3, H4/Q5, Q2a). */

#include "vdog_catalog.h"

#include <string.h>

#include "vdog_hash.h"


#define CAT_UINT53 VDOG_SEG_UINT53_MAX
/* [S1.7] The manifest PROBE binds nothing: UINT64_MAX is no legal order,
 * frame count, duration or total (all <= UINT53), and the sentinel UTC
 * pointer is no string — a real row can never look like the wildcard. */
#define CAT_BIND_WILD UINT64_C(18446744073709551615)
#define CAT_UTC_WILD  ((const char *)-1)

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
    uint32_t base; /* file offset of buf[0] (the window's place in the file) */
    uint8_t eof;
    uint8_t seek_needed; /* cs_back moved the logical position off the
                          * driver's read cursor: re-seek before the next
                          * chunk read (a pure sequential walk never sets it) */
    uint32_t total; /* bytes consumed from the file (coarse bound checks)    */
    uint32_t ops; /* [R2-#7] every vdog_sd_* call THIS scan issued: open,
                   * seek, read, close - the card's own billing for a walk
                   * that used to be invisible to the pruner's ledger        */
    uint32_t *ops_out; /* [R2-#7] where to publish the running count (NULL
                        * for the faces that do not bill)                     */
} cat_stream_t;

/* [R2-#7] Count one driver call the scan actually made, and hand the running
 * figure to a caller that bills for it. Legacy faces pass no sink and are
 * counted only into the stream's own figure, which no one reads. */
static void cs_ops_bill(cat_stream_t *st)
{
    st->ops++;
    if (st->ops_out != NULL) {
        *st->ops_out = st->ops;
    }
}

static int cs_open(cat_stream_t *st, vdog_sd_t *sd, const char *path,
                   uint8_t *exists, uint32_t *ops_out)
{
    int rc;

    memset(st, 0, sizeof(*st));
    st->sd = sd;
    st->ops_out = ops_out; /* [R2-#7] NULL for the unbillled faces           */
    *exists = 0u;
    rc = vdog_sd_open_recording(sd, path, 0u, 0u, &st->h);
    cs_ops_bill(st); /* [R2-#7] the open was asked whatever it answered       */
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
            st->total++;
            *ok = 1u;
            return VDOG_OK;
        }
        if (st->eof != 0u) {
            *ok = 0u;
            return VDOG_OK;
        }
        { /* the window starts where the logical cursor stands            */
            const uint32_t want = st->base + st->pos;

            if (st->seek_needed != 0u) {
                rc = vdog_sd_seek(st->sd, &st->h, want);
                cs_ops_bill(st); /* [R2-#7] a refill re-seek is a card call   */
                if (rc != VDOG_OK) {
                    return rc;
                }
                st->seek_needed = 0u;
            }
            rc = vdog_sd_read(st->sd, &st->h, st->buf, VDOG_CATALOG_CHUNK,
                              &got);
            cs_ops_bill(st); /* [R2-#7] and the chunk read is another         */
            if (rc != VDOG_OK) {
                return rc;
            }
            if (got == 0u) {
                st->eof = 1u;
                continue;
            }
            st->base = want;
            st->fill = got;
            st->pos = 0u;
        }
    }
}

/* Gives back the ONE most recently consumed byte (the canonical walk needs
 * a one-byte lookahead to end a number at its delimiter, and an enum probe
 * gives back a whole candidate). Inside the window that is one decrement;
 * AT the window edge the byte lives in an EARLIER chunk, so the window is
 * dropped and re-read from the byte being returned. Without that the
 * rollback would silently hand the matcher the first byte of the NEW chunk
 * instead of the last byte of the old one, and a perfectly legal record
 * whose probe happened to straddle a 512-byte boundary would be refused.
 * The re-read is bounded: consecutive gives-backs before the next read
 * collapse into ONE chunk read. */
static void cs_back(cat_stream_t *st)
{
    if (st->pos != 0u) {
        st->pos--;
    } else if (st->base != 0u) {
        st->base--; /* the next read starts AT the byte we are returning    */
        st->fill = 0u;
        st->pos = 0u;
        st->eof = 0u;
        st->seek_needed = 1u;
    }
    if (st->total != 0u) {
        st->total--;
    }
}

/* [R1-10] The close result is NOT disposable: a close that fails after a
 * fully successful scan means the bytes the caller is about to trust were
 * never cleanly released, so cat_scan propagates it. */
static int cs_close(cat_stream_t *st)
{
    int rc = VDOG_OK;

    if (st->open != 0u) {
        rc = vdog_sd_close(st->sd, &st->h);
        cs_ops_bill(st); /* [R2-#7] the close is part of the visit's price    */
        st->open = 0u;
    }
    return rc;
}


/* One journal line, newline stripped. found==0 only on a clean EOF with
 * nothing pending; torn==1 marks a final line WITHOUT its newline (a
 * crash's residue); overflow==1 marks a line beyond cap. Both are skipped
 * and counted by the callers — never emitted, never fatal.
 * [R1-F9] drain_max bounds ONE line's consumption when the caller passes a
 * nonzero cap (NULL gave_up means the legacy unbounded faces: they drain a
 * too-long line to its newline however far that is). A caller that must
 * answer WITHIN its grant — the pruner's offset-resumable walk — passes a
 * cap and gets gave_up==1 when a no-newline run exceeds it: the record is
 * REFUSED inside a fixed bound instead of occupying the whole call, and the
 * caller converts that into its own bounded-refusal verdict. */
static int cat_line_next(cat_stream_t *st, char *line, uint32_t cap,
                         uint8_t *found, uint8_t *torn, uint8_t *overflow,
                         uint32_t drain_max, uint8_t *gave_up)
{
    uint32_t n = 0u;
    uint32_t start;
    uint8_t any = 0u;
    uint8_t over = 0u;
    uint8_t c;
    uint8_t ok;
    int rc;

    *found = 0u;
    *torn = 0u;
    *overflow = 0u;
    if (gave_up != NULL) {
        *gave_up = 0u;
    }
    start = st->total;
    for (;;) {
        if (gave_up != NULL && drain_max != 0u &&
            (st->total - start) > drain_max) {
            /* A line this long has NO legal shape (VDOG_CATALOG_LINE_MAX
             * is the grammar's own bound): stop inside the grant rather
             * than drain a damaged run to a newline that may never come. */
            *gave_up = 1u;
            return VDOG_OK;
        }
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

/* [R1-F9] The fixed bound for the pruner's grant-respecting scan: a legal
 * line never exceeds VDOG_CATALOG_LINE_MAX, so twice that plus terminators
 * with NO newline is proof the run can never become a record. Generous
 * above the grammar, bounded for the caller.                              */
#define CAT_SCAN_DRAIN_MAX (2u * (VDOG_CATALOG_LINE_MAX + 1u))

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
    /* Never write at out[cap] (one past the last usable byte) once the
     * capacity is exhausted, and never write at all when cap == 0. */
    if (cap != 0u && *n < cap) {
        s[*n] = '\0';
    }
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
    if (cap != 0u && *n < cap) {
        s[*n] = '\0';
    }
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

/* The clip line's field ORDER is frozen (header contract). The live 1.6
 * append pins reason-by-enum + recovered=false; the Stage 1.7 recovered
 * append shares this ONE builder, parameterized [B1] — both spellings
 * still flow through identical put/seal code. */
static int cat_build_clip_rec(char *out, size_t cap,
                              const vdog_segment_final_t *f,
                              const char *reason, uint8_t recovered,
                              uint64_t total_bytes)
{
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
    cat_put_str(out, cap, &n, "\",\"recovered\":");
    cat_put_str(out, cap, &n, (recovered != 0u) ? "true" : "false");
    if (n == cap) {
        return -1;
    }
    return cat_seal(out, cap, n);
}

static int cat_build_clip(char *out, size_t cap,
                          const vdog_segment_final_t *f, uint64_t total_bytes)
{
    return cat_build_clip_rec(out, cap, f,
                              vdog_catalog_close_reason_name(f->close_reason),
                              0u, total_bytes);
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
    /* [R2-2] media-format.md:108 — a journaled duration is the exclusive
     * media end: 1..120 s. A row claiming more is not a media-v1 clip.    */
    cw_u64(&w, VDOG_SEG_DURATION_HARD_MAX, &entry->duration_us);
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
            (void)memcpy(entry->close_reason, reason, rl + 1u);
            w.p += rl + 1u;
            break;
        }
    }
    entry->recovered = 0u;
    if (reason == (const char *)0) {
        /* [B1-4] the ONLY other legal spelling is the recovery pair: a
         * "recovery" close_reason MUST be followed by "recovered":true
         * and vice versa — enforced HERE, at the grammar level, so no
         * page, seed or dedupe can ever see a mismatched row.            */
        /* strlen("recovery\"") is NINE bytes: r-e-c-o-v-e-r-y-quote. */
        if (w.p + 9u <= w.n && memcmp(w.s + w.p, "recovery\"", 9u) == 0) {
            w.p += 9u;
            entry->recovered = 1u;
            (void)memcpy(entry->close_reason, "recovery", 9u);
            cw_eat(&w, ",\"recovered\":true");
        } else {
            return -1; /* the recovery pair is all-or-nothing [B1-4]        */
        }
    } else if (entry->recovered == 0u) {
        cw_eat(&w, ",\"recovered\":false");
    }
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

/* <root>clips/<clip_id>/<child> — the ONE way a clip artifact path is
 * derived (the manifest, both media files, active.json). Nothing here is
 * ever guessed from a caller string. */
static int cat_clip_child_path(const vdog_catalog_t *cat, const char *clip_id,
                               const char *child, char *out, size_t cap)
{
    size_t pl, xl, cl;
    char *p;

    if (cat == NULL || clip_id == NULL || child == NULL || out == NULL ||
        cat->prefix[0] == '\0') {
        return -1;
    }
    pl = strlen(cat->prefix);
    cl = strlen(child);
    xl = strlen(VDOG_CATALOG_CLIPS_DIR) + 1u + VDOG_SEG_ID_CHARS + 1u;
    if (pl + xl + cl + 1u > cap) {
        return -1; /* the derivation would not fit the frozen path budget   */
    }
    p = out;
    memcpy(p, cat->prefix, pl);
    p += pl;
    memcpy(p, VDOG_CATALOG_CLIPS_DIR "/", strlen(VDOG_CATALOG_CLIPS_DIR) + 1u);
    p += strlen(VDOG_CATALOG_CLIPS_DIR) + 1u;
    memcpy(p, clip_id, VDOG_SEG_ID_CHARS);
    p += VDOG_SEG_ID_CHARS;
    *p++ = '/';
    memcpy(p, child, cl + 1u);
    return 0;
}

int vdog_catalog_clip_dir_path(const vdog_catalog_t *cat, const char *clip_id,
                               char *out, size_t cap)
{
    size_t pl;
    char *p;

    if (cat == NULL || clip_id == NULL || out == NULL ||
        cat->prefix[0] == '\0' || strlen(clip_id) != VDOG_SEG_ID_CHARS) {
        return -1;
    }
    pl = strlen(cat->prefix);
    if (pl + strlen(VDOG_CATALOG_CLIPS_DIR) + 1u + VDOG_SEG_ID_CHARS + 1u >
        cap) {
        return -1;
    }
    p = out;
    memcpy(p, cat->prefix, pl);
    p += pl;
    memcpy(p, VDOG_CATALOG_CLIPS_DIR "/", strlen(VDOG_CATALOG_CLIPS_DIR) + 1u);
    p += strlen(VDOG_CATALOG_CLIPS_DIR) + 1u;
    memcpy(p, clip_id, VDOG_SEG_ID_CHARS + 1u);
    return 0;
}

/* ---- [R1-3] the completeness proof -------------------------------------
 * Streams the clip's manifest.json through the canonical media-v1 grammar
 * (fin_compose is its ONLY writer, so any deviation is a foreign or
 * damaged file) and checks the IDENTITY the journal line claims. O(1) RAM:
 * ONE 512-byte window, per-character comparisons, nothing reassembled.
 * NO media rehash - firmware.md:108 keeps the digests the writer streamed,
 * so a page proves PRESENCE + DECLARED SIZE, never content.
 * *proven == 0 answers every shape/identity/size mismatch: that is a MISS
 * (the row stays invisible); a driver rc is real trouble and propagates. */

/* Peeks ONE byte without consuming it (the canonical walk needs a one-byte
 * lookahead to choose between two value shapes). */
static int cs_peek(cat_stream_t *st, uint8_t *c, uint8_t *ok)
{
    const int rc = cs_get(st, c, ok);

    if (rc == VDOG_OK && *ok != 0u) {
        cs_back(st);
    }
    return rc;
}

static int cs_lit_s(cat_stream_t *st, const char *lit, uint8_t *shape)
{
    *shape = 1u;
    for (; *lit != '\0'; ++lit) {
        uint8_t c;
        uint8_t ok;
        int rc = cs_get(st, &c, &ok);

        if (rc != VDOG_OK) {
            return rc;
        }
        if (ok == 0u || c != (uint8_t)*lit) {
            *shape = 0u; /* not our canonical rendering                      */
            return VDOG_OK;
        }
    }
    return VDOG_OK;
}

/* "<n bytes>" - every byte must equal expect[i] when expect is given, or
 * be lower-case hex when hex_only is set. Captures the bytes into out
 * (a caller-owned buffer of n+1) when out is non-NULL. */
static int cs_quoted_fixed(cat_stream_t *st, const char *expect, size_t n,
                           int hex_only, char *out, uint8_t *shape)
{
    size_t i;
    uint8_t c;
    uint8_t ok;
    int rc;

    *shape = 1u;
    rc = cs_get(st, &c, &ok);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (ok == 0u || c != (uint8_t)'"') {
        *shape = 0u;
        return VDOG_OK;
    }
    for (i = 0u; i < n; ++i) {
        rc = cs_get(st, &c, &ok);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (ok == 0u) {
            *shape = 0u;
            return VDOG_OK;
        }
        if (expect != NULL) {
            if (c != (uint8_t)expect[i]) {
                *shape = 0u;
                return VDOG_OK;
            }
        } else if (hex_only != 0 && !is_hex_lower((char)c)) {
            *shape = 0u;
            return VDOG_OK;
        }
        if (out != NULL) {
            out[i] = (char)c;
        }
    }
    if (out != NULL) {
        out[n] = '\0';
    }
    rc = cs_get(st, &c, &ok);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (ok == 0u || c != (uint8_t)'"') {
        *shape = 0u;
        return VDOG_OK;
    }
    return VDOG_OK;
}

/* A vdog_segment_valid_label string, quoted (the frozen [0-9A-Za-z._+-]
 * charset, 1..VDOG_SEG_VERSION_STR_MAX bytes). */
static int cs_quoted_label(cat_stream_t *st, uint8_t *shape)
{
    uint8_t c;
    uint8_t ok;
    size_t n = 0u;
    int rc;

    *shape = 1u;
    rc = cs_get(st, &c, &ok);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (ok == 0u || c != (uint8_t)'"') {
        *shape = 0u;
        return VDOG_OK;
    }
    for (;;) {
        rc = cs_get(st, &c, &ok);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (ok == 0u) {
            *shape = 0u;
            return VDOG_OK;
        }
        if (c == (uint8_t)'"') {
            break;
        }
        if (!((c >= (uint8_t)'0' && c <= (uint8_t)'9') ||
              (c >= (uint8_t)'A' && c <= (uint8_t)'Z') ||
              (c >= (uint8_t)'a' && c <= (uint8_t)'z') ||
              c == (uint8_t)'.' || c == (uint8_t)'_' || c == (uint8_t)'+' ||
              c == (uint8_t)'-') ||
            ++n > (size_t)VDOG_SEG_VERSION_STR_MAX) {
            *shape = 0u;
            return VDOG_OK;
        }
    }
    if (n == 0u) {
        *shape = 0u; /* an empty label is never a release string            */
    }
    return VDOG_OK;
}

/* One of the frozen enum spellings, quoted (the walk rolls its probe back
 * so the next candidate starts where this one did). */
/* `which` (optional, may be NULL) reports WHICH spelling matched, 1-based,
 * so a caller can enforce rules that DEPEND on the enum value — the clock
 * nullity pairing does [R2-2]. 0 means no spelling matched. */
static int cs_quoted_one_of(cat_stream_t *st, const char *const *names,
                            size_t count, uint8_t *shape, uint8_t *which)
{
    uint8_t c;
    uint8_t ok;
    size_t k;
    int rc;

    *shape = 0u;
    if (which != NULL) {
        *which = 0u;
    }
    rc = cs_get(st, &c, &ok);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (ok == 0u) {
        return VDOG_OK;
    }
    if (c != (uint8_t)'"') {
        cs_back(st);
        return VDOG_OK;
    }
    for (k = 0u; k < count; ++k) {
        const char *nm = names[k];
        size_t i = 0u;

        uint8_t matched = 1u;

        while (nm[i] != '\0') {
            rc = cs_get(st, &c, &ok);
            if (rc != VDOG_OK) {
                return rc;
            }
            if (ok == 0u || c != (uint8_t)nm[i]) {
                /* The probe took i matching bytes PLUS this one: every one
                 * of them goes back, or the next candidate starts mid-word
                 * and a legal enum value could never be recognised.        */
                size_t back = i + ((ok == 0u) ? 0u : 1u);

                while (back != 0u) {
                    cs_back(st);
                    back--;
                }
                matched = 0u;
                break;
            }
            i++;
        }
        if (matched == 0u) {
            continue; /* next spelling, from the very same offset            */
        }
        /* the whole spelling matched: the closing quote settles it          */
        rc = cs_get(st, &c, &ok);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (ok != 0u && c == (uint8_t)'"') {
            *shape = 1u;
            if (which != NULL) {
                *which = (uint8_t)(k + 1u);
            }
            return VDOG_OK;
        }
        if (ok != 0u) {
            cs_back(st);
        }
        while (i != 0u) { /* give this candidate's bytes back               */
            cs_back(st);
            i--;
        }
    }
    /* Nothing matched: the opening quote this probe consumed goes back too,
     * so an alternative spelling ("recovery" beside the reason table) can
     * still be read from the very same offset. */
    cs_back(st);
    return VDOG_OK;
}

/* null | canonical decimal (the same "0" | [1-9][0-9]* grammar cw_u64
 * enforces, up to max). */
static int cs_null_or_u64(cat_stream_t *st, uint64_t max, uint64_t *out,
                          uint8_t *is_null, uint8_t *shape)
{
    uint8_t c;
    uint8_t ok;
    uint64_t v;
    int rc;

    *is_null = 0u;
    rc = cs_get(st, &c, &ok);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (ok == 0u) {
        *shape = 0u;
        return VDOG_OK;
    }
    if (c == (uint8_t)'n') { /* only the exact word "null"                  */
        const char *rest = "ull";
        size_t i;

        for (i = 0u; i < 3u; ++i) {
            rc = cs_get(st, &c, &ok);
            if (rc != VDOG_OK) {
                return rc;
            }
            if (ok == 0u || c != (uint8_t)rest[i]) {
                while (i != 0u) {
                    cs_back(st);
                    i--;
                }
                *shape = 0u;
                return VDOG_OK;
            }
        }
        *shape = 1u;
        *is_null = 1u;
        *out = 0ull;
        return VDOG_OK;
    }
    if (c < (uint8_t)'0' || c > (uint8_t)'9') {
        *shape = 0u;
        return VDOG_OK;
    }
    v = (uint64_t)(c - (uint8_t)'0');
    if (c == (uint8_t)'0') { /* a leading zero is never canonical notation   */
        rc = cs_get(st, &c, &ok);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (ok != 0u) {
            if (c >= (uint8_t)'0' && c <= (uint8_t)'9') {
                *shape = 0u;
                return VDOG_OK;
            }
            cs_back(st);
        }
        *shape = 1u;
        *out = 0ull;
        return VDOG_OK;
    }
    for (;;) {
        rc = cs_get(st, &c, &ok);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (ok == 0u) {
            break;
        }
        if (c < (uint8_t)'0' || c > (uint8_t)'9') {
            cs_back(st);
            break;
        }
        if (v > (max / 10ull)) {
            *shape = 0u;
            return VDOG_OK;
        }
        v = v * 10ull + (uint64_t)(c - (uint8_t)'0');
        if (v > max) {
            *shape = 0u;
            return VDOG_OK;
        }
    }
    *shape = 1u;
    *out = v;
    return VDOG_OK;
}

/* Streams one clip's manifest.json and proves it is THIS clip's canonical
 * completion record. The two declared media sizes come back for the size
 * proof that follows; *proven == 0 is a MISS, never an error.
 * [B1-4] row_recovered carries the journal row's recovered flag: the
 * manifest must carry the SAME flag AND the pairing
 * recovered == (close_reason == "recovery") or the row is unproven.
 * facts (optional, Stage 1.7 probe) receives every validated member. */
static int cat_manifest_stream_ok(const vdog_catalog_t *cat,
                                  const char *man_path, const char *clip_id,
                                  uint64_t order, uint64_t frame_count,
                                  uint64_t total_bytes,
                                  const char *row_utc, uint64_t row_duration,
                                  uint8_t row_recovered,
                                  vdog_manifest_facts_t *facts,
                                  uint8_t *proven,
                                  uint64_t *payload_out,
                                  uint64_t *index_out)
{
    static const char *const SRC[] = { "unknown", "phone", "sntp" };
    cat_stream_t st;
    uint8_t exists, shape, is_null;
    uint8_t src = 0u;
    uint64_t v = 0ull;
    uint64_t payload = 0ull;
    uint64_t index = 0ull;
    uint64_t boot_us = 0ull;
    uint64_t duration = 0ull;
    uint64_t frames = 0ull;
    uint64_t uncertainty = 0ull;
    uint64_t quality = 0ull;
    uint16_t w_px = 0u, h_px = 0u, fps = 0u;
    uint8_t unc_null = 0u;
    char utc[VDOG_SEG_CLOCK_UTC_CHARS + 1u];
    char p_sha[VDOG_SHA256_HEX_CHARS + 1u];
    char i_sha[VDOG_SHA256_HEX_CHARS + 1u];
    int rc;

    *proven = 0u;
    *payload_out = 0ull;
    *index_out = 0ull;
    if (facts != NULL) {
        memset(facts, 0, sizeof(*facts));
    }
    rc = cs_open(&st, cat->sd, man_path, &exists, NULL);
    if (rc != VDOG_OK || exists == 0u) {
        return rc;
    }
#define CAT_STEP(call)                                                      \
    do {                                                                    \
        rc = (call);                                                        \
        if (rc != VDOG_OK || shape == 0u) {                                 \
            goto done;                                                      \
        }                                                                   \
    } while (0)

    CAT_STEP(cs_lit_s(&st, "{\"v\":1,\"device_id\":", &shape));
    CAT_STEP(cs_quoted_fixed(&st, NULL, VDOG_SEG_ID_HEX_CHARS, 1, NULL,
                             &shape));
    /* [R1-3] IDENTITY: the boot_id IS this clip_id's own 32-hex prefix, and
     * the clip_id must be the journal line's - a manifest copied from
     * another clip can never prove this row.                                */
    CAT_STEP(cs_lit_s(&st, ",\"boot_id\":", &shape));
    CAT_STEP(cs_quoted_fixed(&st, clip_id, VDOG_SEG_ID_HEX_CHARS, 1, NULL,
                             &shape));
    CAT_STEP(cs_lit_s(&st, ",\"clip_id\":", &shape));
    CAT_STEP(cs_quoted_fixed(&st, clip_id, VDOG_SEG_ID_CHARS, 0, NULL,
                             &shape));
    CAT_STEP(cs_lit_s(&st, ",\"capture_order\":", &shape));
    CAT_STEP(cs_null_or_u64(&st, CAT_UINT53, &v, &is_null, &shape));
    if (is_null != 0u || (order != CAT_BIND_WILD && v != order)) {
        goto done;
    }
    if (facts != NULL) {
        facts->capture_order = v;
    }
    CAT_STEP(cs_lit_s(&st, ",\"firmware_version\":", &shape));
    CAT_STEP(cs_quoted_label(&st, &shape));
    CAT_STEP(cs_lit_s(&st, ",\"hardware_revision\":", &shape));
    CAT_STEP(cs_quoted_label(&st, &shape));
    CAT_STEP(cs_lit_s(&st, ",\"profile\":{\"width\":", &shape));
    CAT_STEP(cs_null_or_u64(&st, (uint64_t)VDOG_SEG_DIM_MAX, &v, &is_null,
                            &shape));
    if (is_null != 0u || v == 0ull) {
        goto done;
    }
    w_px = (uint16_t)v;
    CAT_STEP(cs_lit_s(&st, ",\"height\":", &shape));
    CAT_STEP(cs_null_or_u64(&st, (uint64_t)VDOG_SEG_DIM_MAX, &v, &is_null,
                            &shape));
    if (is_null != 0u || v == 0ull) {
        goto done;
    }
    h_px = (uint16_t)v;
    CAT_STEP(cs_lit_s(&st, ",\"nominal_fps\":", &shape));
    CAT_STEP(cs_null_or_u64(&st, (uint64_t)VDOG_SEG_FPS_MAX, &v, &is_null,
                            &shape));
    if (is_null != 0u || v == 0ull) {
        goto done;
    }
    fps = (uint16_t)v;
    CAT_STEP(cs_lit_s(&st, ",\"jpeg_quality\":", &shape));
    /* [R2-2][R2-1] media-v1 manifest.schema.json:178 assigns jpeg_quality NO
     * range but nonnegativity (it is the esp32-camera driver parameter, not
     * a percentage), and that is what the writer and finalizer emit — so
     * 0 and anything up to the frozen integer ceiling are LEGAL here.      */
    CAT_STEP(cs_null_or_u64(&st, CAT_UINT53, &v, &is_null, &shape));
    if (is_null != 0u) {
        goto done;
    }
    quality = v;
    CAT_STEP(cs_lit_s(&st, "},\"clock\":{\"source\":", &shape));
    CAT_STEP(cs_quoted_one_of(&st, SRC, 3u, &shape, &src));
    CAT_STEP(cs_lit_s(&st, ",\"start_utc\":", &shape));
    {
        uint8_t utc_null = 0u;
        uint8_t pc;
        uint8_t ok;

        /* PEAK first: "null" and a quoted stamp share no first byte, and a
         * failed literal match must never have eaten the opening quote.   */
        CAT_STEP(cs_peek(&st, &pc, &ok));
        if (ok == 0u) {
            goto done; /* the value is not there at all                     */
        }
        if (pc == (uint8_t)'n') {
            CAT_STEP(cs_lit_s(&st, "null", &shape));
            utc_null = 1u;
        } else {
            memset(utc, 0, sizeof(utc));
            CAT_STEP(cs_quoted_fixed(&st, NULL, VDOG_SEG_CLOCK_UTC_CHARS, 0,
                                     utc, &shape));
            if (vdog_segment_valid_clock_utc(utc) != 1) {
                goto done; /* a stamp the writer could never have emitted    */
            }
        }
        CAT_STEP(cs_lit_s(&st, ",\"uncertainty_ms\":", &shape));
        CAT_STEP(cs_null_or_u64(&st, CAT_UINT53, &v, &is_null, &shape));
        /* [B1][R2-2] the writer's OWN clock rules
         * (vdog_segment_validate_clock): "unknown" pairs with BOTH null,
         * "phone"/"sntp" with BOTH present. The enum word alone proves
         * nothing — a "phone" clock with a null stamp is not a completion
         * manifest, it is a torn or forged one.                            */
        if (src == 1u) { /* "unknown" */
            if (utc_null == 0u || is_null == 0u) {
                goto done;
            }
        } else { /* "phone" or "sntp" */
            if (utc_null != 0u || is_null != 0u) {
                goto done;
            }
        }
        /* [R2-2] the manifest must tell the SAME story as the journal row it
         * is proving: a stamp that differs (or a null where the row has a
         * string) means this file is not THIS clip's manifest.             */
        if (row_utc != CAT_UTC_WILD) {
            if (row_utc == NULL) {
                goto done;
            }
            if (utc_null != 0u) {
                if (row_utc[0] != '\0') {
                    goto done;
                }
            } else {
                if (row_utc[0] == '\0' || strcmp(utc, row_utc) != 0) {
                    goto done;
                }
            }
        }
        unc_null = is_null;
        uncertainty = (is_null != 0u) ? 0ull : v;
        if (facts != NULL) {
            (void)memcpy(facts->clock_source, SRC[src - 1u],
                         strlen(SRC[src - 1u]) + 1u);
            if (utc_null == 0u) {
                (void)memcpy(facts->start_utc, utc, sizeof(facts->start_utc));
                facts->has_utc = 1u;
            }
            facts->has_uncertainty = (unc_null == 0u) ? 1u : 0u;
            facts->uncertainty_ms = uncertainty;
        }
    }
    CAT_STEP(cs_lit_s(&st, "},\"start_boot_us\":", &shape));
    CAT_STEP(cs_null_or_u64(&st, CAT_UINT53, &v, &is_null, &shape));
    if (is_null != 0u) {
        goto done;
    }
    boot_us = v;
    CAT_STEP(cs_lit_s(&st, ",\"duration_us\":", &shape));
    /* [R2-2] media-format.md:108 / the frozen schema: duration_us is the
     * exclusive media end, at least 1 and AT MOST 120 s — and it must equal
     * the row's own word, or the row and the manifest are not the same clip.
     * An unbounded duration also lets a "clip" describe a day of media no
     * page could ever serve.                                                */
    CAT_STEP(cs_null_or_u64(&st, VDOG_SEG_DURATION_HARD_MAX, &v, &is_null,
                            &shape));
    if (is_null != 0u || v == 0ull || v > VDOG_SEG_DURATION_HARD_MAX ||
        (row_duration != CAT_BIND_WILD && v != row_duration)) {
        goto done;
    }
    duration = v;
    CAT_STEP(cs_lit_s(&st, ",\"frame_count\":", &shape));
    CAT_STEP(cs_null_or_u64(&st, (uint64_t)VDOG_SEG_FRAMES_MAX, &v, &is_null,
                            &shape));
    if (is_null != 0u ||
        (frame_count != CAT_BIND_WILD && v != frame_count)) {
        goto done;
    }
    frames = v; /* the PARSED word: a probe binds with a wildcard [S1.7] */
    CAT_STEP(cs_lit_s(&st, ",\"dropped_frames\":", &shape));
    CAT_STEP(cs_null_or_u64(&st, CAT_UINT53, &v, &is_null, &shape));
    if (is_null != 0u) {
        goto done;
    }
    {
        uint8_t rec;

        CAT_STEP(cs_lit_s(&st, ",\"close_reason\":", &shape));
        {
            uint8_t which = 0u;

            rc = cs_quoted_one_of(&st, CAT_CLOSE_REASONS, CAT_REASON_N,
                                  &shape, &which);
            if (rc != VDOG_OK) {
                goto done;
            }
            if (which == 0u) {
                /* [B1-4] the ONLY other legal spelling is the recovery pair;
                 * the probe above rolled back, so the quote is still ahead.  */
                CAT_STEP(cs_lit_s(&st, "\"recovery\"", &shape));
                rec = 1u;
                if (facts != NULL) {
                    (void)memcpy(facts->close_reason, "recovery", 9u);
                }
            } else {
                const char *nm = CAT_CLOSE_REASONS[(size_t)which - 1u];

                rec = 0u;
                if (facts != NULL) {
                    (void)memcpy(facts->close_reason, nm, strlen(nm) + 1u);
                }
            }
        }
        CAT_STEP(cs_lit_s(&st,
                          (rec != 0u) ? ",\"recovered\":true"
                                      : ",\"recovered\":false",
                          &shape));
        /* [B1-4] BOTH directions: pairing inside the record (the literals
         * above ARE the pairing) AND journal row <-> manifest equality —
         * a row claiming recovery for a plainly-closed manifest (or vice
         * versa) is UNPROVEN, never served. (0xFF = probe: report, do not
         * bind — the row was never in question for a bare probe.)          */
        if (row_recovered != 0xFFu && rec != row_recovered) {
            goto done;
        }
        if (facts != NULL) {
            facts->recovered = rec;
            facts->close_recovery = rec;
        }
    }
    CAT_STEP(cs_lit_s(&st, ",\"files\":{\"video.mjpg\":{\"bytes\":", &shape));
    CAT_STEP(cs_null_or_u64(&st, VDOG_SEG_PAYLOAD_MAX, &payload, &is_null,
                            &shape));
    if (is_null != 0u || payload == 0ull) {
        goto done;
    }
    CAT_STEP(cs_lit_s(&st, ",\"sha256\":", &shape));
    CAT_STEP(cs_quoted_fixed(&st, NULL, VDOG_SHA256_HEX_CHARS, 1, p_sha,
                             &shape));
    CAT_STEP(cs_lit_s(&st, "},\"frames.jsonl\":{\"bytes\":", &shape));
    CAT_STEP(cs_null_or_u64(&st, VDOG_SEG_INDEX_MAX, &index, &is_null,
                            &shape));
    if (is_null != 0u || index == 0ull) {
        goto done;
    }
    /* [B4] the journal's "bytes" IS payload + index - the two files the
     * manifest declares must add up to exactly what the row claims.        */
    if (payload + index < payload ||
        (total_bytes != CAT_BIND_WILD && payload + index != total_bytes)) {
        goto done;
    }
    CAT_STEP(cs_lit_s(&st, ",\"sha256\":", &shape));
    CAT_STEP(cs_quoted_fixed(&st, NULL, VDOG_SHA256_HEX_CHARS, 1, i_sha,
                             &shape));
    CAT_STEP(cs_lit_s(&st, "}}}", &shape));
    /* exactly ONE trailing newline, then EOF: a padded or truncated file
     * is not the canonical rendering.                                       */
    {
        uint8_t c;
        uint8_t ok;

        rc = cs_get(&st, &c, &ok);
        if (rc != VDOG_OK) {
            goto done;
        }
        if (ok == 0u || c != (uint8_t)'\n') {
            goto done;
        }
        rc = cs_get(&st, &c, &ok);
        if (rc != VDOG_OK) {
            goto done;
        }
        if (ok != 0u) {
            goto done; /* trailing junk past the canonical bytes            */
        }
    }
    if (st.total < VDOG_CATALOG_MANIFEST_MIN ||
        st.total > VDOG_CATALOG_MANIFEST_MAX) {
        goto done; /* outside the frozen manifest window by its OWN words   */
    }
    *proven = 1u;
    *payload_out = payload;
    *index_out = index;
    if (facts != NULL) {
        facts->start_boot_us = boot_us;
        facts->duration_us = duration;
        facts->frame_count = frames;
        facts->payload_bytes = payload;
        facts->index_bytes = index;
        facts->total_bytes = payload + index;
        facts->width = w_px;
        facts->height = h_px;
        facts->nominal_fps = fps;
        facts->jpeg_quality = quality;
        (void)memcpy(facts->payload_sha256, p_sha,
                     sizeof(facts->payload_sha256));
        (void)memcpy(facts->index_sha256, i_sha, sizeof(facts->index_sha256));
    }
#undef CAT_STEP
done:
    {
        const int crc = cs_close(&st);

        if (rc == VDOG_OK) {
            rc = crc; /* [R1-10] a failing close is never swallowed          */
        }
    }
    return rc;
}

/* One media file proven: a regular NON-directory file at exactly the byte
 * count the manifest declares [R1-3] (no content rehash - that is the
 * writer's streamed digest, checked once at publication). */
static int cat_media_proven(const vdog_catalog_t *cat, const char *clip_id,
                            const char *name, uint64_t want, uint8_t *proven)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    vdog_sd_stat_t st;
    int rc;

    *proven = 0u;
    if (cat_clip_child_path(cat, clip_id, name, path, sizeof(path)) != 0) {
        return VDOG_OK; /* unrepresentable => cannot be a published clip    */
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
    *proven = (st.size == want) ? 1u : 0u;
    return VDOG_OK;
}

/* The whole [R1-3] proof for one journaled clip. A MISS is proven == 0;
 * anything the card cannot answer truthfully propagates. */
static int cat_clip_complete(const vdog_catalog_t *cat, const char *clip_id,
                             uint64_t order, uint64_t frame_count,
                             uint64_t total_bytes, const char *row_utc,
                             uint64_t row_duration, uint8_t row_recovered,
                             vdog_manifest_facts_t *facts, uint8_t *proven)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    vdog_sd_stat_t st;
    uint64_t payload = 0ull;
    uint64_t index = 0ull;
    uint8_t ok;
    int rc;

    *proven = 0u;
    if (cat_clip_child_path(cat, clip_id, VDOG_CATALOG_MANIFEST_NAME, path,
                            sizeof(path)) != 0) {
        return VDOG_OK;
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
    if (st.size < VDOG_CATALOG_MANIFEST_MIN ||
        st.size > VDOG_CATALOG_MANIFEST_MAX) {
        return VDOG_OK; /* the frozen window is the FIRST bound [H2]        */
    }
    rc = cat_manifest_stream_ok(cat, path, clip_id, order, frame_count,
                                total_bytes, row_utc, row_duration,
                                row_recovered, facts, &ok, &payload, &index);
    if (rc != VDOG_OK || ok == 0u) {
        return rc;
    }
    rc = cat_media_proven(cat, clip_id, VDOG_CATALOG_PAYLOAD_NAME, payload,
                          &ok);
    if (rc != VDOG_OK || ok == 0u) {
        return rc;
    }
    rc = cat_media_proven(cat, clip_id, VDOG_CATALOG_INDEX_NAME, index, &ok);
    if (rc != VDOG_OK || ok == 0u) {
        return rc;
    }
    *proven = 1u;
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
    int crc;

    if (vdog_catalog_journal_path(cat, path, sizeof(path)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = cs_open(&st, cat->sd, path, &exists, NULL);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists == 0u) {
        return VDOG_OK; /* no journal yet: zero lines is a clean answer     */
    }
    stop = 0u;
    for (;;) {
        rc = cat_line_next(&st, line, (uint32_t)sizeof(line), &found, &torn,
                           &over, 0u, NULL);
        if (rc != VDOG_OK) {
            (void)cs_close(&st); /* the READ failure is the primary error    */
            return rc;
        }
        if (found == 0u) {
            break;
        }
        rc = cb(arg, line, strlen(line), (torn == 0u && over == 0u) ? 1u : 0u,
                &stop);
        if (rc != VDOG_OK) {
            (void)cs_close(&st); /* the callback's verdict is primary        */
            return rc;
        }
        if (stop != 0u) {
            break;
        }
    }
    /* [R1-10] A clean scan whose CLOSE failed is NOT a clean scan: the
     * error surfaces instead of being swallowed.                            */
    crc = cs_close(&st);
    return crc;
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

/* ---- [R1-6] the §4.3 active.json fallback --------------------------------
 * A live <root>clips/<id>/active.json is the writer's own durable claim on
 * its capture_order. When the journal (or that line inside it) is missing
 * or damaged, the order it carries must STILL never be reissued — so the
 * seeding scan consults the clips tree too. O(1) RAM: ONE dirent and ONE
 * chunk window at a time, and at most VDOG_CATALOG_ACTIVE_SCAN_MAX
 * directories are probed. */

/* [R2-4][R3-2] The writer's active.json is a BOUNDED canonical JSON record,
 * and only a record that is a WHOLE, WELL-FORMED OBJECT ABOUT ITS OWN
 * DIRECTORY may move the reservation cursor. act_emit_active (vdog_segment.c)
 * writes
 *   {"v":1,"device_id":"..","boot_id":"..","clip_id":"<41>","capture_order":N,
 *    "firmware_version":"..","hardware_revision":"..","profile":{..},
 *    "clock":{..},"start_boot_us":N}\n
 *
 * [R3-2] So the reader is a strict STRUCTURAL JSON parser, not a substring
 * hunt: it walks the document member by member and takes clip_id /
 * capture_order ONLY as members of the TOP-LEVEL object. A claim buried in a
 * nested object or array is a shape the writer never produces, so it proves
 * nothing; every other member is still validated IN FULL (nested containers,
 * strings with escapes, canonical numbers, true/false/null) and skipped
 * without buffering, so trailing garbage cannot hide behind a final '}' and a
 * torn file - the exact crash shape - claims NOTHING. A captured member that
 * appears twice is an ambiguity the writer cannot create, so it proves
 * nothing either.
 * [R3-1] The bound is the WRITER's own ceiling VDOG_SEG_ACTIVE_MAX, read
 * through the same O(1) 512-byte window, so a clip whose release label sits
 * at the schema's 4096-character cap keeps its reservation claim.         */
#define CAT_ACTIVE_MAX VDOG_SEG_ACTIVE_MAX /* the writer's own ceiling        */
#define CAT_ACTIVE_DEPTH_MAX 32u           /* nesting no real record reaches  */
#define CAT_ACTIVE_KEY_MAX 16u             /* both captured names fit; a longer
                                            * key cannot be one of them, and a
                                            * truncated key never matches     */

/* ONE byte of pushback: the parser needs a two-byte lookahead at most, and
 * keeping it here costs no chunk re-read (cs_back at a window edge drops and
 * re-reads a whole 512-byte chunk).                                       */
typedef struct {
    cat_stream_t *st;
    uint8_t have; /* 1 = `byte` was given back and is still unread           */
    uint8_t byte;
    uint8_t over; /* 1 = the document passed the writer's ceiling: it is dead */
} cj_t;

/* [R4-1] The writer's ceiling is enforced HERE, on every byte the parser
 * takes — not only at the loop head, which an unterminated string, a runaway
 * number or a whitespace run never returns to. One byte PAST the cap is still
 * looked at, because the tail check has to be able to SEE the '\n' that
 * follows a '}' landing exactly on byte CAT_ACTIVE_MAX; the latched `over`
 * then refuses the document, so a 16,385-byte active.json claims nothing
 * however it ends, and an oversized file is never scanned past the cap.    */
static int cj_get(cj_t *p, uint8_t *c, uint8_t *ok)
{
    int rc;

    if (p->have != 0u) {
        p->have = 0u;
        *c = p->byte;
        *ok = 1u;
        return VDOG_OK;
    }
    if (p->over != 0u) {
        *ok = 0u; /* past the ceiling: the parser stops reading entirely     */
        return VDOG_OK;
    }
    rc = cs_get(p->st, c, ok);
    if (rc == VDOG_OK && *ok != 0u && p->st->total > CAT_ACTIVE_MAX) {
        p->over = 1u;
    }
    return rc;
}

static void cj_unget(cj_t *p, uint8_t c)
{
    p->have = 1u;
    p->byte = c;
}

static int cj_is_digit(uint8_t c)
{
    return c >= (uint8_t)'0' && c <= (uint8_t)'9';
}

static int cj_is_hex(uint8_t c)
{
    return cj_is_digit(c) != 0 || (c >= (uint8_t)'a' && c <= (uint8_t)'f') ||
           (c >= (uint8_t)'A' && c <= (uint8_t)'F');
}

static int cj_is_space(uint8_t c)
{
    return c == (uint8_t)' ' || c == (uint8_t)'\t' || c == (uint8_t)'\n' ||
           c == (uint8_t)'\r';
}

/* The next byte that is not JSON insignificant whitespace. ok==0 only at a
 * clean EOF; a negative rc is an SD failure, never a verdict about the
 * record.                                                                 */
static int cj_ws(cj_t *p, uint8_t *c, uint8_t *ok)
{
    for (;;) {
        const int rc = cj_get(p, c, ok);

        if (rc != VDOG_OK || *ok == 0u) {
            return rc;
        }
        if (cj_is_space(*c) == 0) {
            return VDOG_OK;
        }
    }
}

/* [R4-5] RFC 3629 UTF-8, validated AS THE BYTES ARRIVE. The string reader
 * walks the file one byte at a time, so a sequence that straddles a 512-byte
 * chunk boundary is validated exactly like one inside a chunk: `rem` counts
 * the continuation bytes still owed and `lo`/`hi` bound the NEXT byte, which
 * rejects overlong forms (C0/C1, E0 80, F0 80), UTF-16 surrogates (ED A0..)
 * and anything above U+10FFFF at the LEAD byte instead of after the fact.
 * Returns 1 when a sequence started, 0 when the lead byte is not legal.    */
static int cj_utf8_lead(uint8_t c, uint8_t *rem, uint8_t *lo, uint8_t *hi)
{
    if (c >= (uint8_t)0xc2u && c <= (uint8_t)0xdfu) {
        *rem = 1u; /* 2-byte, and C0/C1 (overlong) are refused              */
        *lo = (uint8_t)0x80u;
        *hi = (uint8_t)0xbfu;
        return 1;
    }
    if (c == (uint8_t)0xe0u) {
        *rem = 2u;
        *lo = (uint8_t)0xa0u; /* E0 80..9F would be overlong                 */
        *hi = (uint8_t)0xbfu;
        return 1;
    }
    if (c >= (uint8_t)0xe1u && c <= (uint8_t)0xecu) {
        *rem = 2u;
        *lo = (uint8_t)0x80u;
        *hi = (uint8_t)0xbfu;
        return 1;
    }
    if (c == (uint8_t)0xedu) {
        *rem = 2u;
        *lo = (uint8_t)0x80u;
        *hi = (uint8_t)0x9fu; /* ED A0.. = U+D800.. surrogates are not UTF-8 */
        return 1;
    }
    if (c >= (uint8_t)0xeeu && c <= (uint8_t)0xefu) {
        *rem = 2u;
        *lo = (uint8_t)0x80u;
        *hi = (uint8_t)0xbfu;
        return 1;
    }
    if (c == (uint8_t)0xf0u) {
        *rem = 3u;
        *lo = (uint8_t)0x90u; /* F0 80..8F would be overlong                 */
        *hi = (uint8_t)0xbfu;
        return 1;
    }
    if (c >= (uint8_t)0xf1u && c <= (uint8_t)0xf3u) {
        *rem = 3u;
        *lo = (uint8_t)0x80u;
        *hi = (uint8_t)0xbfu;
        return 1;
    }
    if (c == (uint8_t)0xf4u) {
        *rem = 3u;
        *lo = (uint8_t)0x80u;
        *hi = (uint8_t)0x8fu; /* F4 90.. would pass U+10FFFF                 */
        return 1;
    }
    return 0; /* 0x80..0xBF alone, 0xC0/0xC1, 0xF5..0xFF                     */
}

/* A JSON string, called just past its opening quote. Bytes are collected up
 * to cap-1; a longer value is REPORTED through *n == cap (never refused -
 * the rest still has to be consumed to reach the close) and stays
 * NUL-terminated, so an over-long value simply cannot match an identity.
 * `esc` marks an escape: an escaped value is not the plain hex clip_id a
 * directory is named after.                                               */
static int cj_string(cj_t *p, char *out, size_t cap, size_t *n, uint8_t *esc,
                     uint8_t *bad)
{
    uint8_t rem = 0u; /* continuation bytes still owed [R4-5]                */
    uint8_t lo = (uint8_t)0x80u;
    uint8_t hi = (uint8_t)0xbfu;
    uint8_t c;
    uint8_t ok;
    int rc;

    *n = 0u;
    *esc = 0u;
    *bad = 0u;
    for (;;) {
        rc = cj_get(p, &c, &ok);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (ok == 0u) {
            *bad = 1u; /* EOF inside a string: a torn record                  */
            return VDOG_OK;
        }
        if (c == (uint8_t)'"') {
            if (rem != 0u) {
                *bad = 1u; /* the quote cut a sequence short: truncated       */
                return VDOG_OK;
            }
            out[(*n < cap) ? *n : (cap - 1u)] = '\0';
            return VDOG_OK;
        }
        if (c < (uint8_t)0x20u) {
            *bad = 1u; /* a raw control byte may not sit inside a string      */
            return VDOG_OK;
        }
        if (c != (uint8_t)'\\') {
            if (rem != 0u) {
                if (c < lo || c > hi) {
                    *bad = 1u; /* a lone or misplaced continuation byte       */
                    return VDOG_OK;
                }
                --rem;
                lo = (uint8_t)0x80u;
                hi = (uint8_t)0xbfu;
            } else if (c >= (uint8_t)0x80u) {
                if (cj_utf8_lead(c, &rem, &lo, &hi) == 0) {
                    *bad = 1u; /* not a legal lead byte                       */
                    return VDOG_OK;
                }
            }
            if (*n + 1u < cap) {
                out[(*n)++] = (char)c;
            } else {
                *n = cap; /* too long to be an identity, still consumed      */
            }
            continue;
        }
        if (rem != 0u) {
            *bad = 1u; /* a backslash inside a multi-byte sequence            */
            return VDOG_OK;
        }
        *esc = 1u;
        rc = cj_get(p, &c, &ok);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (ok == 0u) {
            *bad = 1u;
            return VDOG_OK;
        }
        if (c == (uint8_t)'u') {
            unsigned k;
            unsigned cp = 0u;

            for (k = 0u; k < 4u; ++k) {
                rc = cj_get(p, &c, &ok);
                if (rc != VDOG_OK) {
                    return rc;
                }
                if (ok == 0u || cj_is_hex(c) == 0) {
                    *bad = 1u; /* \u takes exactly four hex digits            */
                    return VDOG_OK;
                }
                cp = (cp << 4) | ((c <= (uint8_t)'9')
                                      ? (unsigned)(c - (uint8_t)'0')
                                      : (unsigned)((c & 0x0fu) + 9u));
            }
            if (cp >= (unsigned)0xd800u && cp <= (unsigned)0xdbffu) {
                /* [R5-2] RFC 8259 s7: a high surrogate escapes only as an
                 * ORDERED PAIR - an immediately following \u whose four
                 * hex digits decode a low surrogate, together naming ONE
                 * character above U+FFFF. A high with no partner (EOF, a
                 * quote, a plain char, a lone low, even a second high) is
                 * not a pair and the writer never emits it. The look-ahead
                 * rides cj_get, so it survives a 512-byte chunk boundary
                 * exactly like the bytes it spans.                          */
                unsigned low = 0u;

                rc = cj_get(p, &c, &ok);
                if (rc != VDOG_OK) {
                    return rc;
                }
                if (ok == 0u || c != (uint8_t)'\\') {
                    *bad = 1u; /* lone high surrogate                          */
                    return VDOG_OK;
                }
                rc = cj_get(p, &c, &ok);
                if (rc != VDOG_OK) {
                    return rc;
                }
                if (ok == 0u || c != (uint8_t)'u') {
                    *bad = 1u; /* \|u after a high: not the partner escape    */
                    return VDOG_OK;
                }
                for (k = 0u; k < 4u; ++k) {
                    rc = cj_get(p, &c, &ok);
                    if (rc != VDOG_OK) {
                        return rc;
                    }
                    if (ok == 0u || cj_is_hex(c) == 0) {
                        *bad = 1u; /* \uD83D\uDE0: truncated second escape    */
                        return VDOG_OK;
                    }
                    low = (low << 4) | ((c <= (uint8_t)'9')
                                            ? (unsigned)(c - (uint8_t)'0')
                                            : (unsigned)((c & 0x0fu) + 9u));
                }
                if (low < (unsigned)0xdc00u || low > (unsigned)0xdfffu) {
                    *bad = 1u; /* reversed, or a second high: not a pair      */
                    return VDOG_OK;
                }
                /* D800..DBFF paired with DC00..DFFF decodes to U+10000..
                 * U+10FFFF by construction: never past the ceiling, never a
                 * surrogate code point.                                     */
            } else if (cp >= (unsigned)0xdc00u && cp <= (unsigned)0xdfffu) {
                *bad = 1u; /* [R5-2] a lone LOW surrogate has no partner to
                            * complete it: UTF-16 debris, not UTF-8           */
                return VDOG_OK;
            }
        } else if (c == (uint8_t)'"' || c == (uint8_t)'\\' ||
                   c == (uint8_t)'/' || c == (uint8_t)'b' ||
                   c == (uint8_t)'f' || c == (uint8_t)'n' ||
                   c == (uint8_t)'r' || c == (uint8_t)'t') {
            /* the seven single-character escapes JSON defines */
        } else {
            *bad = 1u; /* \' \a ... are not escapes                           */
            return VDOG_OK;
        }
        if (*n + 1u < cap) {
            out[(*n)++] = (char)c;
        } else {
            *n = cap;
        }
    }
}

/* `lit` must follow byte for byte: the tails of true / false / null, which
 * have to be spelled exactly and must end on a delimiter the caller gets to
 * see (a literal that runs into EOF is a torn record).                    */
static int cj_lit(cj_t *p, const char *lit, uint8_t *bad)
{
    size_t i = 0u;
    uint8_t c;
    uint8_t ok;
    int rc;

    *bad = 0u;
    for (;;) {
        if (lit[i] == '\0') {
            rc = cj_get(p, &c, &ok);
            if (rc != VDOG_OK) {
                return rc;
            }
            if (ok == 0u) {
                *bad = 1u; /* the literal ran into EOF: torn                  */
                return VDOG_OK;
            }
            cj_unget(p, c); /* the delimiter belongs to the caller           */
            return VDOG_OK;
        }
        rc = cj_get(p, &c, &ok);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (ok == 0u || c != (uint8_t)lit[i]) {
            *bad = 1u; /* tru e, NULL, nul are not literals                   */
            return VDOG_OK;
        }
        ++i;
    }
}

/* A JSON number, called ON its first character (which is '-' or a digit).
 * `plain` marks the canonical unsigned-integer form - no sign, no fraction,
 * no exponent, no leading zero - which is the only form capture_order may
 * take; `val` saturates just above CAT_UINT53 so a nonsense claim is refused
 * without overflowing. The delimiter that ended the number is given back.  */
#define CJ_NUMBER_DIGIT()                                                   \
    do {                                                                    \
        rc = cj_get(p, &c, &ok);                                            \
        if (rc != VDOG_OK) {                                                \
            return rc;                                                      \
        }                                                                   \
        if (ok == 0u) {                                                     \
            *bad = 1u; /* digits ran into EOF: torn                         */\
            return VDOG_OK;                                                 \
        }                                                                   \
    } while (0)

static int cj_number(cj_t *p, uint8_t first, uint64_t *val, uint8_t *plain,
                     uint8_t *bad)
{
    uint8_t c = first;
    uint8_t ok;
    int rc;

    *val = 0ull;
    *plain = 1u;
    *bad = 0u;
    if (c == (uint8_t)'-') {
        *plain = 0u;
        CJ_NUMBER_DIGIT();
    }
    if (c == (uint8_t)'0') { /* the integer part is 0 | [1-9][0-9]*         */
        CJ_NUMBER_DIGIT();
        if (cj_is_digit(c) != 0) {
            *bad = 1u; /* 07 is not a JSON number                            */
            return VDOG_OK;
        }
    } else {
        if (cj_is_digit(c) == 0) {
            *bad = 1u; /* '-', '.' or a letter is not a number               */
            return VDOG_OK;
        }
        for (;;) {
            if (*val > (CAT_UINT53 / 10ull)) {
                *val = CAT_UINT53 + 1ull; /* beyond any legal claim          */
            } else {
                *val = *val * 10ull + (uint64_t)(c - (uint8_t)'0');
                if (*val > CAT_UINT53) {
                    *val = CAT_UINT53 + 1ull;
                }
            }
            CJ_NUMBER_DIGIT();
            if (cj_is_digit(c) == 0) {
                break;
            }
        }
    }
    if (c == (uint8_t)'.') { /* optional fraction */
        *plain = 0u;
        CJ_NUMBER_DIGIT();
        if (cj_is_digit(c) == 0) {
            *bad = 1u; /* "1." is not a number                               */
            return VDOG_OK;
        }
        for (;;) {
            CJ_NUMBER_DIGIT();
            if (cj_is_digit(c) == 0) {
                break;
            }
        }
    }
    if (c == (uint8_t)'e' || c == (uint8_t)'E') { /* optional exponent */
        *plain = 0u;
        CJ_NUMBER_DIGIT();
        if (c == (uint8_t)'+' || c == (uint8_t)'-') {
            CJ_NUMBER_DIGIT();
        }
        if (cj_is_digit(c) == 0) {
            *bad = 1u; /* "1e" / "1e+x" are not numbers                      */
            return VDOG_OK;
        }
        for (;;) {
            CJ_NUMBER_DIGIT();
            if (cj_is_digit(c) == 0) {
                break;
            }
        }
    }
    cj_unget(p, c);
    return VDOG_OK;
}

/* Parses ONE value at the cursor (called with its first byte unread).
 * pushed==1 means the value was a container whose opening byte has just been
 * consumed: the caller must then drive the loop over its elements. bad==1 is
 * a structural refusal; a negative rc is an SD failure.                   */
static int cj_value(cj_t *p, uint8_t *kind, uint8_t *seen, uint8_t *depth,
                    uint8_t *pushed, uint8_t *bad)
{
    char scratch[CAT_ACTIVE_KEY_MAX];
    uint64_t v;
    size_t n;
    uint8_t plain;
    uint8_t esc;
    uint8_t c;
    uint8_t ok;
    int rc;

    *pushed = 0u;
    *bad = 0u;
    rc = cj_ws(p, &c, &ok);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (ok == 0u) {
        *bad = 1u; /* a value had to stand here                              */
        return VDOG_OK;
    }
    if (c == (uint8_t)'{' || c == (uint8_t)'[') {
        if (*depth >= CAT_ACTIVE_DEPTH_MAX) {
            *bad = 1u; /* deeper than any record the writer emits            */
            return VDOG_OK;
        }
        kind[*depth] = (c == (uint8_t)'{') ? (uint8_t)'O' : (uint8_t)'A';
        seen[*depth] = 0u; /* an empty container is still legal              */
        ++(*depth);
        *pushed = 1u;
        return VDOG_OK;
    }
    if (c == (uint8_t)'"') {
        return cj_string(p, scratch, sizeof(scratch), &n, &esc, bad);
    }
    if (c == (uint8_t)'t') {
        return cj_lit(p, "rue", bad);
    }
    if (c == (uint8_t)'f') {
        return cj_lit(p, "alse", bad);
    }
    if (c == (uint8_t)'n') {
        return cj_lit(p, "ull", bad);
    }
    if (c == (uint8_t)'-' || cj_is_digit(c) != 0) {
        return cj_number(p, c, &v, &plain, bad);
    }
    *bad = 1u; /* '}' ']' ',' ':' and stray letters are not values           */
    return VDOG_OK;
}

/* [R3-2] The two positions the walk alternates between: an ELEMENT (a member
 * or an array item has to start here) and a SEPARATOR (an element just
 * finished, so ',' or the container's own close has to come). Keeping this
 * explicit is what makes "1 2", a missing comma, a trailing comma or a
 * mismatched bracket a refusal instead of a shrug.                        */
#define CJ_ELEM 0u
#define CJ_SEP 1u

/* Reads <clips>/<dir_name>/active.json and reports the capture_order it
 * CLAIMS. found==0 for anything that is not a whole, well-formed top-level
 * object ABOUT THIS DIRECTORY - including a claim that only appears nested.
 * A negative rc is an SD failure; a structural failure is never fatal, it
 * simply claims nothing.                                                  */
static int cat_active_order(const vdog_catalog_t *cat, const char *dir_name,
                            uint64_t *out, uint8_t *found)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    char key[CAT_ACTIVE_KEY_MAX];
    char val[VDOG_SEG_ID_CHARS + 2u];
    cat_stream_t st;
    uint8_t kind[CAT_ACTIVE_DEPTH_MAX];
    uint8_t seen[CAT_ACTIVE_DEPTH_MAX];
    cj_t p;
    uint64_t v;
    size_t n;
    uint8_t exists;
    uint8_t depth;
    uint8_t pushed;
    uint8_t phase;
    uint8_t have_id;
    uint8_t have_order;
    uint8_t plain;
    uint8_t esc;
    uint8_t ok;
    uint8_t c;
    uint8_t bad;
    int rc;

    *found = 0u;
    if (cat_clip_child_path(cat, dir_name, VDOG_CATALOG_ACTIVE_NAME, path,
                            sizeof(path)) != 0) {
        return VDOG_OK; /* not representable => it claims nothing             */
    }
    rc = cs_open(&st, cat->sd, path, &exists, NULL);
    if (rc != VDOG_OK || exists == 0u) {
        return rc;
    }
#define ACTIVE_REFUSE()                                                     \
    do {                                                                    \
        (void)cs_close(&st);                                                \
        return VDOG_OK; /* structurally not a claim: nothing moves          */\
    } while (0)
#define ACTIVE_STEP(call)                                                   \
    do {                                                                    \
        rc = (call);                                                        \
        if (rc != VDOG_OK) {                                                \
            (void)cs_close(&st); /* the SD verdict stays primary            */\
            return rc;                                                      \
        }                                                                   \
    } while (0)

    p.st = &st;
    p.have = 0u;
    p.over = 0u; /* [R4-1] the ceiling latch starts open                     */
    have_id = 0u;
    have_order = 0u;
    v = 0ull;

    /* The document is exactly one object, and nothing but that object.    */
    ACTIVE_STEP(cj_ws(&p, &c, &ok));
    if (ok == 0u || c != (uint8_t)'{') {
        ACTIVE_REFUSE();
    }
    kind[0] = (uint8_t)'O';
    seen[0] = 0u;
    depth = 1u;
    phase = CJ_ELEM;

    for (;;) {
        if (p.over != 0u) {
            ACTIVE_REFUSE(); /* [R4-1] past the writer's ceiling: not its record */
        }
        if (depth == 0u) {
            /* The object closed: at most ONE '\n' may follow, then EOF. Any
             * other byte is trailing garbage, even one whose last byte is
             * '}' - a second object is not one record.                    */
            ACTIVE_STEP(cj_get(&p, &c, &ok));
            if (ok == 0u) {
                break; /* the file ended exactly where its object ended      */
            }
            if (c != (uint8_t)'\n') {
                ACTIVE_REFUSE();
            }
            ACTIVE_STEP(cj_get(&p, &c, &ok));
            if (ok != 0u) {
                ACTIVE_REFUSE();
            }
            break;
        }
        if (phase == CJ_SEP) {
            /* an element just ended: exactly one separator has to follow   */
            ACTIVE_STEP(cj_ws(&p, &c, &ok));
            if (ok == 0u) {
                ACTIVE_REFUSE(); /* a value ran into EOF: still open         */
            }
            if (c == (uint8_t)',') {
                phase = CJ_ELEM;
                continue;
            }
            if (c == (uint8_t)'}' && kind[depth - 1u] == (uint8_t)'O') {
                --depth;
                phase = CJ_SEP; /* the closed container was the parent's
                                 * element: its own separator comes next    */
                continue;
            }
            if (c == (uint8_t)']' && kind[depth - 1u] == (uint8_t)'A') {
                --depth;
                phase = CJ_SEP;
                continue;
            }
            ACTIVE_REFUSE(); /* "1 2", a bad bracket, junk after a value    */
        }
        if (kind[depth - 1u] == (uint8_t)'O') {
            /* an object position: "key" : value, or the '}' that closes it */
            ACTIVE_STEP(cj_ws(&p, &c, &ok));
            if (ok == 0u) {
                ACTIVE_REFUSE();
            }
            if (c == (uint8_t)'}') {
                if (seen[depth - 1u] != 0u) {
                    ACTIVE_REFUSE(); /* a comma then a close: not JSON       */
                }
                --depth;
                phase = CJ_SEP;
                continue;
            }
            if (c != (uint8_t)'"') {
                ACTIVE_REFUSE(); /* unquoted keys are not JSON               */
            }
            ACTIVE_STEP(cj_string(&p, key, sizeof(key), &n, &esc, &bad));
            if (bad != 0u) {
                ACTIVE_REFUSE();
            }
            if (depth == 1u && esc != 0u) {
                /* [R4-4] Media v1 keys are plain ASCII identifiers, so an
                 * ESCAPED top-level key is not a member the writer emitted.
                 * Accepting it would let "capture_\u006frder" sit beside the
                 * real "capture_order" as a second, invisible claim.       */
                ACTIVE_REFUSE();
            }
            ACTIVE_STEP(cj_ws(&p, &c, &ok));
            if (ok == 0u || c != (uint8_t)':') {
                ACTIVE_REFUSE(); /* a member without its colon               */
            }
            seen[depth - 1u] = 1u; /* whatever follows, this frame has one
                                    * member: a bare close is no longer legal */
            if (depth != 1u || esc != 0u || n >= sizeof(key)) {
                /* Not a captured member: its name and value are still fully
                 * validated, then skipped. Anything nested in here - an
                 * object or array carrying its own clip_id and
                 * capture_order - is deliberately NOT read as a claim.    */
                ACTIVE_STEP(cj_value(&p, kind, seen, &depth, &pushed, &bad));
                if (bad != 0u) {
                    ACTIVE_REFUSE();
                }
                phase = (pushed != 0u) ? CJ_ELEM : CJ_SEP;
            } else if (strcmp(key, "clip_id") == 0) {
                /* IDENTITY: this directory, spelled plainly [R2-4].        */
                if (have_id != 0u) {
                    ACTIVE_REFUSE(); /* emitted exactly once by the writer  */
                }
                ACTIVE_STEP(cj_ws(&p, &c, &ok));
                if (ok == 0u || c != (uint8_t)'"') {
                    ACTIVE_REFUSE(); /* clip_id is a string, never a number */
                }
                ACTIVE_STEP(cj_string(&p, val, sizeof(val), &n, &esc, &bad));
                if (bad != 0u || esc != 0u) {
                    ACTIVE_REFUSE();
                }
                if (n != VDOG_SEG_ID_CHARS || strcmp(val, dir_name) != 0) {
                    ACTIVE_REFUSE(); /* another clip cannot speak for this  */
                }
                have_id = 1u;
                phase = CJ_SEP;
            } else if (strcmp(key, "capture_order") == 0) {
                /* THE CLAIM: canonical unsigned decimal, bounded, at the
                 * top level only [R3-2].                                    */
                if (have_order != 0u) {
                    ACTIVE_REFUSE(); /* which one would we believe?         */
                }
                ACTIVE_STEP(cj_ws(&p, &c, &ok));
                if (ok == 0u) {
                    ACTIVE_REFUSE();
                }
                if (c != (uint8_t)'-' && cj_is_digit(c) == 0) {
                    ACTIVE_REFUSE(); /* an order is a number, never a string */
                }
                ACTIVE_STEP(cj_number(&p, c, &v, &plain, &bad));
                if (bad != 0u || plain == 0u || v > CAT_UINT53) {
                    ACTIVE_REFUSE();
                }
                have_order = 1u;
                phase = CJ_SEP;
            } else {
                ACTIVE_STEP(cj_value(&p, kind, seen, &depth, &pushed, &bad));
                if (bad != 0u) {
                    ACTIVE_REFUSE();
                }
                phase = (pushed != 0u) ? CJ_ELEM : CJ_SEP;
            }
        } else {
            /* an array position: any value, or the ']' that closes it      */
            ACTIVE_STEP(cj_ws(&p, &c, &ok));
            if (ok == 0u) {
                ACTIVE_REFUSE();
            }
            if (c == (uint8_t)']') {
                if (seen[depth - 1u] != 0u) {
                    ACTIVE_REFUSE(); /* a comma then a close: not JSON       */
                }
                --depth;
                phase = CJ_SEP;
                continue;
            }
            cj_unget(&p, c);
            seen[depth - 1u] = 1u; /* this frame has an element now (the
                                    * frame index is taken BEFORE a push)   */
            ACTIVE_STEP(cj_value(&p, kind, seen, &depth, &pushed, &bad));
            if (bad != 0u) {
                ACTIVE_REFUSE();
            }
            phase = (pushed != 0u) ? CJ_ELEM : CJ_SEP;
        }
    }
        if (p.over != 0u) {
            ACTIVE_REFUSE();
        }
#undef ACTIVE_REFUSE
#undef ACTIVE_STEP
    rc = cs_close(&st);
    if (rc != VDOG_OK) {
        return rc; /* "it claims this order" requires the read to have ended
                    * cleanly: a close that failed proves nothing [R2-8]     */
    }
    if (have_id == 0u || have_order == 0u) {
        return VDOG_OK; /* a well-formed object that is not about this clip,
                         * or carries no order, moves nothing                 */
    }
    *out = v;
    *found = 1u;
    return VDOG_OK;
}

static int cat_seed_active(vdog_catalog_t *cat, uint64_t *max, uint8_t *have)
{
    char dir[VDOG_SD_PATH_MAX + 1u];
    vdog_sd_dir_t d;
    vdog_sd_dirent_t e;
    vdog_sd_stats_t stats0;
    vdog_sd_stats_t stats;
    uint8_t found;
    uint32_t examined = 0u; /* [R2-3] EVERY entry, not only the useful ones  */
    uint32_t raw;           /* [R3-3] raw driver yields this scan cost       */
    uint8_t exhausted;
    int rc;
    int crc;

    if (cat_join(cat, VDOG_CATALOG_CLIPS_DIR, dir, sizeof(dir)) != 0) {
        return VDOG_OK; /* no derivable clips tree: nothing to consult       */
    }
    rc = vdog_sd_dir_open(cat->sd, dir, &d);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        return VDOG_OK; /* no clips tree yet (a blank card)                  */
    }
    if (rc == VDOG_ERR_SD_NO_ENTRY) {
        return VDOG_OK; /* a driver without enumeration cannot be asked      */
    }
    if (rc != VDOG_OK) {
        return rc; /* fail CLOSED: an unknown card is not a zero claim       */
    }
    /* [R3-3] Budget the RAW work, not the filtered view. vdog_sd_dir_read()
     * refuses entries INSIDE the driver (overlong / non-canonical names,
     * "." / "..") and never shows them to this loop, so counting only what
     * it hands back understates what a hostile card costs: it can spend the
     * whole enumeration on names the core throws away and this scan still
     * believes it examined almost nothing. The driver counts EVERY raw
     * entry it looked at into stats.dir_entries, so the delta is the work
     * actually done — and the budget that has to cover it.                 */
    if (vdog_sd_stats(cat->sd, &stats0) != VDOG_OK) {
        (void)vdog_sd_dir_close(cat->sd, &d);
        return VDOG_ERR_DRIVER; /* no meter: the scan cannot be bounded      */
    }
    exhausted = 0u;
    for (;;) {
        uint64_t order = 0ull;
        uint8_t hit = 0u;

        rc = vdog_sd_dir_read(cat->sd, &d, &e, &found);
        if (rc != VDOG_OK) {
            (void)vdog_sd_dir_close(cat->sd, &d);
            return rc;
        }
        /* [R4-2] Charge the RAW work FIRST, before the EOF verdict. The call
         * that ANSWERS EOF may have spent its whole internal scan on entries
         * the sd core filtered away, and a suffix of those names right before
         * EOF would otherwise never be billed: the scan would "complete" on
         * an enumeration it never actually weighed.                        */
        if (vdog_sd_stats(cat->sd, &stats) != VDOG_OK) {
            (void)vdog_sd_dir_close(cat->sd, &d);
            return VDOG_ERR_DRIVER;
        }
        raw = stats.dir_entries - stats0.dir_entries;
        if (raw > VDOG_CATALOG_ACTIVE_SCAN_MAX) {
            exhausted = 1u; /* [R3-3] the RAW walk outran the budget: the
                             * entries still behind it were never weighed,
                             * so nothing may be committed on this answer    */
            break;
        }
        if (found == 0u) {
            break; /* TRUE EOF: everything the tree holds has been weighed   */
        }
        /* [R2-3] The budget is about WORK on a hostile card, so it counts
         * every entry the driver hands us — regular files, overlong names,
         * everything. Stopping early used to leave the scan PARTIAL while
         * cat_seed still committed next_order, so a higher order sitting
         * behind the cut could be reissued.                                 */
        if (++examined > VDOG_CATALOG_ACTIVE_SCAN_MAX) {
            exhausted = 1u;
            break;
        }
        if (e.is_dir == 0u) {
            continue;
        }
        rc = cat_active_order(cat, e.name, &order, &hit);
        if (rc != VDOG_OK) {
            (void)vdog_sd_dir_close(cat->sd, &d);
            return rc;
        }
        if (hit != 0u && (*have == 0u || order > *max)) {
            *max = order;
            *have = 1u;
            cat->metrics.active_seed_claims++;
        }
    }
    crc = vdog_sd_dir_close(cat->sd, &d);
    if (exhausted != 0u) {
        /* [R2-3] FAIL CLOSED: a scan that never reached EOF proves nothing,
         * so seeding reports rather than committing a cursor that could
         * reissue an order still live under the unexamined tail.           */
        cat->metrics.active_scan_incomplete++;
        return VDOG_ERR_CAT_SCAN_INCOMPLETE;
    }
    return crc;
}

static int cat_seed(vdog_catalog_t *cat)
{
    cat_order_scan_t s;
    uint8_t active_have = 0u;
    uint64_t active_max = 0ull;
    int rc;

    memset(&s, 0, sizeof(s));
    rc = cat_scan(cat, order_scan_cb, &s);
    if (rc != VDOG_OK) {
        cat->metrics.bad_lines += s.bad;
        return rc;
    }
    cat->metrics.bad_lines += s.bad;
    /* [R1-6] BOTH sources: a live active.json outranks a missing or
     * damaged journal line, so a reserve order is never handed out twice
     * across a crash between the reserve and the clip journal.            */
    rc = cat_seed_active(cat, &active_max, &active_have);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (active_have != 0u && (s.have == 0u || active_max > s.max)) {
        s.max = active_max;
        s.have = 1u;
    }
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
/* Durable append (write + flush) with crash hygiene [B6][R1-2][R1-4]:     */
/*   * a torn tail (last byte != '\n', a crash's residue) is DISCARDED by  */
/*     truncating back to the last '\n' BEFORE the append, so a truncated  */
/*     record can never be healed into a second valid copy of itself;      */
/*   * a failure AFTER a measured size and a real write truncates back to  */
/*     the append base; before that, NOTHING is truncated — a bounded      */
/*     size-probe failure must never be able to zero a real journal.       */

/* [R1-4] The offset just past the LAST '\n' at or before `end`, found with
 * backward reads through ONE window (O(1) RAM, bounded work). */
/* [R12-3] THE BACKWARD HEAL IS BOUNDED. The scan below reads the ledger
 * backward in VDOG_CATALOG_CHUNK windows until it finds the last '\n', so a
 * torn tail of T bytes costs T/512 driver reads — work the CALLER cannot see
 * and (for the raw-line append the recovery pass uses) nothing else priced.
 * The cap makes the worst case per call VDOG_CATALOG_TAIL_SCAN_MAX bytes, so
 * the reads are bounded even if a caller's arithmetic about this file is
 * wrong, and a tail longer than the cap (VDOG_CATALOG_TAIL_SCAN_MAX, declared
 * in the header because the recovery prices the walk with it) is REFUSED
 * rather than read: the journal stays exactly as it is (zero mutations
 * happened on this path) and the caller leaves it to the bounded journal
 * reconciliation, which is the honest answer — a 700-byte ledger heals, a
 * pathological one does not get to eat a boot.                            */
static int cat_last_nl_boundary(vdog_catalog_t *cat, vdog_sd_handle_t *h,
                                uint64_t end, uint64_t *cut)
{
    uint8_t buf[VDOG_CATALOG_CHUNK];
    uint64_t pos = end;
    /* The bound is on the BYTES READ, not on the file: a 1 MB ledger with a
     * ten-byte torn tail still heals, and a tail longer than the ceiling is
     * refused instead of eating the boot.                                  */
    const uint64_t floor_pos =
        (end > VDOG_CATALOG_TAIL_SCAN_MAX)
            ? (end - VDOG_CATALOG_TAIL_SCAN_MAX)
            : 0ull;

    while (pos > floor_pos) {
        const uint32_t take = (pos > (uint64_t)VDOG_CATALOG_CHUNK)
                                  ? (uint32_t)VDOG_CATALOG_CHUNK
                                  : (uint32_t)pos;
        uint32_t got = 0u;
        uint32_t i;
        int rc;

        pos -= (uint64_t)take;
        rc = vdog_sd_seek(cat->sd, h, pos);
        if (rc != VDOG_OK) {
            return rc;
        }
        rc = vdog_sd_read(cat->sd, h, buf, take, &got);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (got != take) {
            return VDOG_ERR_DRIVER; /* the driver's word, never guessed     */
        }
        for (i = take; i != 0u; --i) {
            if (buf[i - 1u] == (uint8_t)'\n') {
                *cut = pos + (uint64_t)i;
                return VDOG_OK;
            }
        }
    }
    if (floor_pos != 0ull) {
        /* [R12-3] The bound ran out before a terminator did. Truncating to
         * zero here would delete a ledger far larger than the tail we were
         * willing to read, so the heal REFUSES: the caller leaves the journal
         * exactly as it is and the reservation fails.                       */
        return VDOG_ERR_CAT_SCAN_INCOMPLETE;
    }
    *cut = 0ull; /* no newline anywhere: the whole file is torn residue     */
    return VDOG_OK;
}

static int cat_append_line(vdog_catalog_t *cat, const char *line, size_t len)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    vdog_sd_handle_t h;
    uint64_t pre = 0ull;
    uint64_t base = 0ull;
    uint8_t have_pre = 0u; /* vdog_sd_size answered truthfully              */
    uint8_t mutated = 0u;  /* bytes were written past `base`                */
    uint8_t healed_now = 0u; /* [R14-2] a torn tail was truncated back; the
                              * instance bit waits for a clean flush+close   */
    uint8_t last = 0u;
    uint32_t wrote = 0u;
    uint32_t got = 0u;
    int rc;
    int crc;

    if (vdog_catalog_journal_path(cat, path, sizeof(path)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = vdog_sd_open_recording(cat->sd, path, 0u, 1u, &h);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        rc = vdog_sd_open_recording(cat->sd, path, 1u, 1u, &h); /* exclusive */
        if (rc == VDOG_ERR_SD_NOT_FOUND && cat->root_ready == 0u) {
            /* [R1-5] The parent tree itself is missing — the blank-card
             * shape, where the catalog is initialised before the writer has
             * created anything. The journal is the CATALOG's own file, so
             * creating ITS root is its own birth, not a publication mkdir
             * [M3]: go through the sd core's configured-prefix primitive
             * (which validates the whole prefix purely first, [R1-M1]) and
             * retry the exclusive create exactly ONCE.                     */
            rc = vdog_sd_ensure_prefix(cat->sd);
            if (rc == VDOG_OK) {
                cat->root_ready = 1u;
                rc = vdog_sd_open_recording(cat->sd, path, 1u, 1u, &h);
            }
        }
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    /* [R1-2] Everything up to the first WRITE leaves the file byte-for-byte
     * untouched, so NOTHING is ever truncated back without a measured
     * size: a bounded vdog_sd_size() failure closes the handle and
     * returns, and every reservation and clip line already committed
     * survives.                                                            */
    rc = vdog_sd_size(cat->sd, &h, &pre);
    if (rc != VDOG_OK) {
        (void)vdog_sd_close(cat->sd, &h);
        cat->metrics.journal_append_fails++;
        return rc;
    }
    have_pre = 1u;
    base = pre;
    if (pre > 0ull) {
        rc = vdog_sd_seek(cat->sd, &h, pre - 1ull);
        if (rc == VDOG_OK) {
            rc = vdog_sd_read(cat->sd, &h, &last, 1u, &got);
        }
        if (rc != VDOG_OK) {
            (void)vdog_sd_close(cat->sd, &h); /* zero mutations happened    */
            cat->metrics.journal_append_fails++;
            return rc;
        }
        /* [R2-5] A probe that reads NOTHING from a file vdog_sd_size just
         * called nonempty is INCONCLUSIVE, not "the tail is clean": the
         * journal is left exactly as it is and the reservation fails, so a
         * torn tail can never be classified away by a zero-length read.   */
        if (got != 1u) {
            (void)vdog_sd_close(cat->sd, &h);
            cat->metrics.journal_append_fails++;
            return VDOG_ERR_DRIVER;
        }
        if (last != (uint8_t)'\n') {
            uint64_t cut = 0ull;

            rc = cat_last_nl_boundary(cat, &h, pre, &cut);
            if (rc == VDOG_OK) {
                rc = vdog_sd_truncate(cat->sd, &h, cut);
            }
            if (rc != VDOG_OK) {
                (void)vdog_sd_close(cat->sd, &h); /* fail CLOSED            */
                cat->metrics.journal_append_fails++;
                return rc;
            }
            /* [R13-1] The truncate to a certified boundary went through, so
             * the fragment is gone from this handle's view of the file.
             * [R14-2]/[R15-3] NOTHING about the heal is published here — not
             * the instance bit, not metrics.torn_lines: the append still has
             * to write, FLUSH and CLOSE, the production adapter syncs a
             * writing handle during close and can fail at either step, and a
             * counter the caller reports is a claim about the CARD.
             * healed_now carries the fact to the end of the function, where
             * flush AND close answering cleanly are what earn it.           */
            healed_now = 1u;
            base = cut;
        }
    }
    /* From HERE the append is live: a failure must roll back to `base`.    */
    mutated = 1u;
    rc = vdog_sd_seek(cat->sd, &h, base);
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
        int trc = VDOG_OK;
        int crc2;

        if (have_pre != 0u && mutated != 0u) {
            trc = vdog_sd_truncate(cat->sd, &h, base);
        }
        crc2 = vdog_sd_close(cat->sd, &h);
        cat->metrics.journal_append_fails++;
        /* [R1-2] The rollback's own verdict is checked, fail-closed: an
         * unverified rollback reports rather than pretending the journal is
         * back at its pre-append size.
         * [R2-5] But the PRIMARY verdict wins when teardown can only answer
         * HANDLE: a fatal SD fault has already invalidated the handle, so
         * the rollback's symptom must never masquerade as the cause and
         * bury the fatal error the caller has to act on.                   */
        if (trc != VDOG_OK && trc != VDOG_ERR_SD_HANDLE) {
            return trc;
        }
        if (crc2 != VDOG_OK && crc2 != VDOG_ERR_SD_HANDLE) {
            return crc2;
        }
        return rc;
    }
    crc = vdog_sd_close(cat->sd, &h);
    if (crc != VDOG_OK) {
        cat->metrics.journal_append_fails++;
        return crc; /* [R14-2] close failed: the heal is NOT claimed          */
    }
    if (healed_now != 0u) {
        /* [R15-3] EVERY committed-heal result appears together, and only
         * here: the line was written, vdog_sd_flush() answered for it and
         * vdog_sd_close() answered for it. A refusal at either step returns
         * above with tail_healed clear and torn_lines untouched.            */
        cat->tail_healed = 1u;
        cat->metrics.torn_lines++;
    }
    return VDOG_OK;
}
/* [R13-2] The cheap half of the heal: does the ledger end on a terminator?
 * ONE open, ONE size, ONE byte - no backward walk, no mutation. A caller that
 * is about to append uses this to decide whether it owes the walk at all,
 * which is how the recovery pass keeps from billing a clean append a scan it
 * will not take (and from letting a torn one start a scan it has not paid
 * for). An absent ledger counts as terminated: there is no tail to heal.   */
int vdog_catalog_journal_tail_ok(vdog_sd_t *sd, vdog_catalog_t *cat,
                                 uint8_t *out_terminated)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    vdog_sd_handle_t h;
    uint64_t size = 0ull;
    uint8_t last = (uint8_t)'\n';
    uint32_t got = 0u;
    int rc;
    int crc;

    if (sd == NULL || cat == NULL || cat->sd != sd || out_terminated == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out_terminated = 1u;
    if (vdog_catalog_journal_path(cat, path, sizeof(path)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = vdog_sd_open_recording(sd, path, 0u, 0u, &h);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        return VDOG_OK;
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = vdog_sd_size(sd, &h, &size);
    if (rc == VDOG_OK && size > 0ull) {
        rc = vdog_sd_seek(sd, &h, size - 1ull);
        if (rc == VDOG_OK) {
            rc = vdog_sd_read(sd, &h, &last, 1u, &got);
        }
        if (rc == VDOG_OK && got != 1u) {
            /* [R2-5] An inconclusive probe is never "terminated": the
             * caller owes the walk and finds out the hard way.             */
            rc = VDOG_ERR_DRIVER;
        }
    }
    crc = vdog_sd_close(sd, &h);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (crc != VDOG_OK) {
        return crc;
    }
    *out_terminated = (last == (uint8_t)'\n') ? 1u : 0u;
    return VDOG_OK;
}

/* [R13-1] Heal an unterminated ledger tail ON DEMAND, under the same bounded
 * backward walk and the same fail-closed rules as an append's own heal.
 *
 * The recovery pass needs the tail's verdict BEFORE it mutates anything: an
 * append that walks past VDOG_CATALOG_TAIL_SCAN_MAX is REFUSED (the ledger is
 * left byte-for-byte as it is), and a pass that discovered that only after
 * publishing media would have a verified clip with no row and a boot that ends
 * in VDOG_ERR_CAT_SCAN_INCOMPLETE. Calling this first lets the pass route an
 * unhealable ledger through bounded journal reconciliation instead.
 *
 * out_healed is 1 only when a truncation COMMITTED. Nothing is mutated when
 * the tail already ends on a newline, when the file is absent, or when the
 * bounded walk refuses; a refusal returns VDOG_ERR_CAT_SCAN_INCOMPLETE.     */
int vdog_catalog_journal_heal(vdog_sd_t *sd, vdog_catalog_t *cat,
                              uint8_t *out_healed)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    vdog_sd_handle_t h;
    uint64_t pre = 0ull;
    uint8_t did = 0u; /* [R14-2] truncate answered; durable only after close */
    uint8_t last = 0u;
    uint32_t got = 0u;
    int rc;
    int crc;
    int frc = VDOG_OK; /* [R15-3] the flush verdict of a mutated handle     */

    if (sd == NULL || cat == NULL || cat->sd != sd || out_healed == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out_healed = 0u;
    if (vdog_catalog_journal_path(cat, path, sizeof(path)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = vdog_sd_open_recording(sd, path, 0u, 1u, &h);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        return VDOG_OK; /* no ledger, nothing to heal                        */
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = vdog_sd_size(sd, &h, &pre);
    if (rc == VDOG_OK && pre > 0ull) {
        rc = vdog_sd_seek(sd, &h, pre - 1ull);
        if (rc == VDOG_OK) {
            rc = vdog_sd_read(sd, &h, &last, 1u, &got);
        }
        if (rc == VDOG_OK && got != 1u) {
            rc = VDOG_ERR_DRIVER; /* inconclusive probe: never "clean"       */
        }
        if (rc == VDOG_OK && last != (uint8_t)'\n') {
            uint64_t cut = 0ull;

            rc = cat_last_nl_boundary(cat, &h, pre, &cut);
            if (rc == VDOG_OK) {
                rc = vdog_sd_truncate(sd, &h, cut);
            }
            if (rc == VDOG_OK) {
                did = 1u; /* the truncate the driver ANSWERED for — but see
                           * [R14-2]/[R15-3] below: the answer is not durable
                           * until the handle is FLUSHED and CLOSED, so
                           * nothing is claimed yet                          */
            }
        }
    }
    if (rc == VDOG_OK && did != 0u) {
        /* [R15-3] plan §5.5 requires the flush AND the close to answer for a
         * committed truncation, and the production adapter treats them as
         * two separate driver steps that can each fail. A truncate lives in
         * the handle until a sync lands it, so asking only the close let a
         * scripted flush refusal walk out as VDOG_OK with a heal reported.
         * Only a handle this call MUTATED owes the flush: a clean or absent
         * tail is left exactly as it was, with no extra driver step.       */
        frc = vdog_sd_flush(sd, &h);
    }
    crc = vdog_sd_close(sd, &h);
    if (rc != VDOG_OK) {
        return rc; /* the heal's own verdict wins over teardown noise         */
    }
    /* [R14-2] The claim waits for the durability verdict. A truncate lives
     * in the handle until close lands it (the production adapter syncs a
     * writing handle there and can fail), and a heal the caller is told
     * about has to be a heal the CARD has. So a failing close returns its
     * error with NOTHING recorded: no instance bit, no out_healed.          */
    if (frc != VDOG_OK) {
        return frc; /* [R15-3] the flush refused: nothing is claimed        */
    }
    if (crc != VDOG_OK) {
        return crc;
    }
    if (did != 0u) {
        cat->tail_healed = 1u; /* [R13-1] committed, FLUSHED and CLOSED: it
                                * may now be REPORTED as healed              */
        cat->metrics.torn_lines++;
        *out_healed = 1u;
    }
    return VDOG_OK;
}

int vdog_catalog_append_line(vdog_sd_t *sd, vdog_catalog_t *cat,
                             const char *line, size_t len)
{
    if (sd == NULL || cat == NULL || cat->sd != sd || line == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (len == 0u || len > (size_t)(VDOG_CATALOG_LINE_MAX + 1u) ||
        line[len - 1u] != '\n' || memchr(line, '\0', len) != NULL) {
        return VDOG_ERR_INVALID_ARG; /* a sealed canonical line ONLY         */
    }
    return cat_append_line(cat, line, len);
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
    if (final->recovered != 0u ||
        final->close_reason == VDOG_SEG_CLOSE_RECOVERY) {
        return VDOG_ERR_INVALID_ARG; /* the recovery PAIR is 1.7's alone [B1-2];
                                      * a lone "recovery" reason is a half a
                                      * claim and never reaches the journal   */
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
    uint64_t unproven; /* [R1-3] rows refused for missing manifest/media     */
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
    /* [R1-3] A row is emitted ONLY when the clip is provably COMPLETE on
     * the card: the canonical manifest (identity-matched to this line) AND
     * both media files at the manifest's declared sizes. A size probe
     * alone is NOT proof — a same-length garbage manifest never appears. */
    rc = cat_clip_complete(s->cat, e.clip_id, order, e.frame_count, e.bytes,
                           e.start_utc, e.duration_us, e.recovered,
                           (vdog_manifest_facts_t *)0, &proven);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (proven == 0u) {
        s->unproven++; /* journaled but not complete: INVISIBLE [H2]        */
        return VDOG_OK;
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
    cat->metrics.unproven_rows += s.unproven;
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

/* ====================================================================== */
/* Stage 1.7 recovery surface (plan §4.5). Everything above stays the
 * Stage 1.6 contract, byte-for-byte; these entry points are additive.     */

int vdog_catalog_id_ok(const char *clip_id)
{
    return (clip_id != NULL && cat_clip_id_ok(clip_id) != 0) ? 1 : 0;
}

int vdog_catalog_rel_path(const vdog_catalog_t *cat, const char *rel,
                          char *out, size_t cap)
{
    return cat_join(cat, rel, out, cap);
}

int vdog_catalog_build_reserve_line(uint64_t order, char *out, size_t cap)
{
    if (out == NULL || order > CAT_UINT53) {
        return -1;
    }
    return cat_build_reserve(out, cap, order);
}

int vdog_catalog_build_clip_line(const vdog_segment_final_t *f,
                                 uint8_t recovered, uint64_t total_bytes,
                                 char *out, size_t cap)
{
    if (f == NULL || out == NULL || !cat_clip_id_ok(f->clip_id)) {
        return -1;
    }
    if (recovered != 0u) {
        if (f->close_reason != VDOG_SEG_CLOSE_RECOVERY) {
            return -1; /* [B1-4] the pair is all-or-nothing                 */
        }
        return cat_build_clip_rec(out, cap, f, "recovery", 1u, total_bytes);
    }
    if (f->close_reason == VDOG_SEG_CLOSE_RECOVERY) {
        return -1;
    }
    return cat_build_clip_rec(out, cap, f,
                              vdog_catalog_close_reason_name(f->close_reason),
                              0u, total_bytes);
}

/* [S1.7 R1-10] The RECOVERED dedupe is NOT the live one. Absorbing on
 * clip_id alone let a stale row (say a "recovered":false line an earlier
 * boot wrote for the same id) satisfy the dedupe, so salvage discharged
 * active.json and the clip vanished from /clips: the page matcher refuses a
 * row whose projection disagrees with the manifest it proves, and the only
 * evidence that the clip was ever published was gone. A recovered line is
 * therefore absorbed ONLY when the committed row states exactly the same
 * projection; anything else is a conflict the caller must reconcile from
 * ground truth, never quietly paper over.                                  */
typedef struct {
    vdog_catalog_entry_t want;
    uint64_t order;
    uint8_t found;
    uint8_t conflict;
} cat_dup_rec_t;

static int dup_rec_cb(void *arg, const char *line, size_t len, uint8_t trusted,
                      uint8_t *stop)
{
    cat_dup_rec_t *s = (cat_dup_rec_t *)arg;
    vdog_catalog_entry_t e;
    uint8_t is_reserve;
    uint64_t order;

    if (trusted == 0u ||
        cat_parse(line, len, &is_reserve, &order, &e) != 0 ||
        is_reserve != 0u || strcmp(e.clip_id, s->want.clip_id) != 0) {
        return VDOG_OK;
    }
    if (order == s->order &&
        e.frame_count == s->want.frame_count && e.bytes == s->want.bytes &&
        e.duration_us == s->want.duration_us &&
        e.recovered == s->want.recovered &&
        strcmp(e.close_reason, s->want.close_reason) == 0 &&
        strcmp(e.start_utc, s->want.start_utc) == 0) {
        s->found = 1u;
    } else {
        s->conflict = 1u; /* same id, different projection: NOT absorbable   */
    }
    *stop = 1u;
    return VDOG_OK;
}

int vdog_catalog_append_recovered(vdog_sd_t *sd, vdog_catalog_t *cat,
                                  const vdog_segment_final_t *final,
                                  uint64_t total_bytes)
{
    cat_dup_rec_t dup;
    uint64_t sum;
    char line[VDOG_CATALOG_LINE_MAX + 1u];
    int rc;

    if (sd == NULL || cat == NULL || final == NULL || cat->sd != sd) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (final->recovered != 1u ||
        final->close_reason != VDOG_SEG_CLOSE_RECOVERY) {
        return VDOG_ERR_INVALID_ARG; /* the ONLY way a recovery line lands   */
    }
    if (!cat_clip_id_ok(final->clip_id)) {
        return VDOG_ERR_INVALID_ARG;
    }
    sum = final->payload_bytes + final->index_bytes;
    if (sum < final->payload_bytes || sum != total_bytes ||
        total_bytes > CAT_UINT53) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (cat_build_clip_rec(line, sizeof(line), final, "recovery", 1u,
                           total_bytes) != 0) {
        return VDOG_ERR_CAT_LINE_TOO_LONG;
    }
    memset(&dup, 0, sizeof(dup));
    (void)memcpy(dup.want.clip_id, final->clip_id, sizeof(dup.want.clip_id));
    dup.order = final->capture_order;
    dup.want.frame_count = (uint64_t)final->frame_count;
    dup.want.bytes = total_bytes;
    dup.want.duration_us = final->duration_us;
    dup.want.recovered = 1u;
    (void)memcpy(dup.want.close_reason, "recovery", 9u);
    if (final->clock.has_utc != 0u) {
        (void)memcpy(dup.want.start_utc, final->clock.start_utc,
                     sizeof(dup.want.start_utc));
    }
    rc = cat_scan(cat, dup_rec_cb, &dup);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (dup.conflict != 0u) {
        return VDOG_ERR_INVALID_ARG; /* reconcile from ground truth first     */
    }
    if (dup.found != 0u) {
        cat->metrics.republishes++;
        if (cat->metrics.journal_pending > 0ull) {
            cat->metrics.journal_pending--;
        }
        return VDOG_OK; /* [B6] idempotent re-journal, never a duplicate     */
    }
    rc = cat_append_line(cat, line, strlen(line));
    if (rc == VDOG_OK && cat->metrics.journal_pending > 0ull) {
        cat->metrics.journal_pending--;
    }
    return rc;
}

int vdog_catalog_journal_health(vdog_catalog_t *cat,
                                vdog_catalog_health_t *out)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    char line[VDOG_CATALOG_LINE_MAX + 1u];
    cat_stream_t st;
    vdog_catalog_entry_t e;
    uint8_t exists, found, torn, over, last_was_lf;
    int rc;
    int crc;

    if (cat == NULL || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    if (vdog_catalog_journal_path(cat, path, sizeof(path)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = cs_open(&st, cat->sd, path, &exists, NULL);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists == 0u) {
        return VDOG_OK; /* absent: the caller decides if that is damage      */
    }
    out->exists = 1u;
    last_was_lf = 1u;
    for (;;) {
        uint8_t is_reserve;
        uint64_t order;

        rc = cat_line_next(&st, line, (uint32_t)sizeof(line), &found, &torn,
                           &over, 0u, NULL);
        if (rc != VDOG_OK) {
            (void)cs_close(&st);
            out->scan_incomplete = 1u;
            return rc;
        }
        if (found == 0u) {
            break;
        }
        last_was_lf = (torn == 0u) ? 1u : 0u;
        if (torn != 0u) {
            continue; /* a torn tail is counted separately, not "damaged"    */
        }
        if (over != 0u || cat_parse(line, strlen(line), &is_reserve, &order,
                                    &e) != 0) {
            out->damaged_lines++; /* trusted-but-unparseable: DAMAGE [Q6]    */
            continue;
        }
        if (is_reserve != 0u) {
            out->reserve_lines++;
        } else {
            out->clip_lines++;
        }
        if (out->have_order == 0u || order > out->max_order) {
            out->max_order = order;
            out->have_order = 1u;
        }
    }
    out->torn_tail = (last_was_lf == 0u) ? 1u : 0u;
    crc = cs_close(&st);
    return crc;
}

int vdog_catalog_manifest_probe(vdog_sd_t *sd, const vdog_catalog_t *cat,
                                const char *clip_id,
                                vdog_manifest_facts_t *out, uint8_t *ok)
{
    char path[VDOG_SD_PATH_MAX + 1u];
    vdog_sd_stat_t st;
    uint64_t payload = 0ull;
    uint64_t index = 0ull;
    int rc;

    if (sd == NULL || cat == NULL || cat->sd != sd || out == NULL ||
        ok == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    *ok = 0u;
    memset(out, 0, sizeof(*out));
    if (clip_id == NULL || !cat_clip_id_ok(clip_id)) {
        return VDOG_ERR_INVALID_ARG; /* NEVER path an unvalidated name        */
    }
    if (cat_clip_child_path(cat, clip_id, VDOG_CATALOG_MANIFEST_NAME, path,
                            sizeof(path)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(&st, 0, sizeof(st));
    rc = vdog_sd_stat(cat->sd, path, &st);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        return VDOG_OK; /* absent: a MISS, never an error                    */
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    if (st.exists == 0u || st.is_dir != 0u) {
        return VDOG_OK;
    }
    if (st.size < VDOG_CATALOG_MANIFEST_MIN ||
        st.size > VDOG_CATALOG_MANIFEST_MAX) {
        return VDOG_OK;
    }
    return cat_manifest_stream_ok(cat, path, clip_id, CAT_BIND_WILD,
                                  CAT_BIND_WILD, CAT_BIND_WILD,
                                  CAT_UTC_WILD, CAT_BIND_WILD, 0xFFu, out,
                                  ok, &payload, &index);
}

/* ---- the shared full active-record.schema.json validator [H2-1] --------
 * ONE canonical active.json parser used by BOTH the catalog seed and
 * Stage 1.7 salvage. Streams through the same 512 B window as every other
 * catalog read (the cj_* ceiling latch kills oversized documents); never
 * buffers a label (records its (offset,len) span instead [H2-2]); refuses
 * unknown members, duplicates, escaped keys/strings, non-canonical
 * numbers and any trailing junk. ok==0 + VDOG_OK == "not a valid active
 * record" (a verdict, not an error); a card READ failure propagates as rc. */

typedef struct {
    cj_t *p;
    cat_stream_t *st;
} av_t;

/* cj_ws ALREADY hands back the first non-whitespace byte (it consumed it),
 * so av_first is the skip itself: asking for one more byte would shift the
 * whole parse by one and refuse every legal record. */
static int av_first(av_t *a, uint8_t *c, uint8_t *ok)
{
    return cj_ws(a->p, c, ok);
}

static int av_number(av_t *a, uint64_t max, uint64_t *val, uint8_t *ok)
{
    uint8_t plain;
    uint8_t bad;
    uint8_t first;
    int rc = av_first(a, &first, ok);

    *val = 0ull;
    if (rc != VDOG_OK || *ok == 0u) {
        return rc;
    }
    if (cj_is_digit(first) == 0) {
        *ok = 0u; /* schema minimum 0: '-', '"', '{', letters are all wrong */
        return VDOG_OK;
    }
    rc = cj_number(a->p, first, val, &plain, &bad);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (bad != 0u || plain == 0u || *val > max) {
        *ok = 0u;
    }
    return VDOG_OK;
}

static int av_number_or_null(av_t *a, uint64_t max, uint64_t *val,
                             uint8_t *is_null, uint8_t *ok)
{
    uint8_t c;
    uint8_t bad;
    int rc = av_first(a, &c, ok);

    *is_null = 0u;
    *val = 0ull;
    if (rc != VDOG_OK || *ok == 0u) {
        return rc;
    }
    if (c == (uint8_t)'n') {
        rc = cj_lit(a->p, "ull", &bad);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (bad != 0u) {
            *ok = 0u;
        } else {
            *is_null = 1u;
        }
        return VDOG_OK;
    }
    if (cj_is_digit(c) == 0) {
        *ok = 0u;
        return VDOG_OK;
    }
    {
        uint8_t plain;

        rc = cj_number(a->p, c, val, &plain, &bad);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (bad != 0u || plain == 0u || *val > max) {
            *ok = 0u;
        }
    }
    return VDOG_OK;
}

/* A plain (unescaped) quoted string into buf; too-long or escaped is a
 * structural refusal, never a truncation. */
static int av_string(av_t *a, char *buf, size_t cap, uint8_t *ok)
{
    uint8_t esc;
    uint8_t bad;
    size_t n;
    uint8_t c;
    int rc = av_first(a, &c, ok);

    if (rc != VDOG_OK || *ok == 0u) {
        return rc;
    }
    if (c != (uint8_t)'"') {
        *ok = 0u;
        return VDOG_OK;
    }
    rc = cj_string(a->p, buf, cap, &n, &esc, &bad);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (bad != 0u || esc != 0u || n == 0u || n >= cap) {
        *ok = 0u;
    }
    return VDOG_OK;
}

/* A validated label SPAN (never buffered): the charset is exactly what
 * vdog_segment_valid_label admits, so the emitter can stream-copy these
 * bytes verbatim and re-admit them independently [H2-2]. */
static int av_label(av_t *a, uint64_t *off, uint64_t *len, uint8_t *ok)
{
    uint8_t c;
    uint64_t n = 0ull;
    int rc = av_first(a, &c, ok);

    *off = 0ull;
    *len = 0ull;
    if (rc != VDOG_OK || *ok == 0u) {
        return rc;
    }
    if (c != (uint8_t)'"') {
        *ok = 0u;
        return VDOG_OK;
    }
    *off = a->st->total; /* next byte taken is the first label character    */
    for (;;) {
        rc = cj_get(a->p, &c, ok);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (*ok == 0u) {
            *ok = 0u; /* unterminated: torn                                */
            return VDOG_OK;
        }
        if (c == (uint8_t)'"') {
            break;
        }
        if (!((c >= (uint8_t)'0' && c <= (uint8_t)'9') ||
              (c >= (uint8_t)'A' && c <= (uint8_t)'Z') ||
              (c >= (uint8_t)'a' && c <= (uint8_t)'z') ||
              c == (uint8_t)'.' || c == (uint8_t)'_' || c == (uint8_t)'+' ||
              c == (uint8_t)'-') ||
            ++n > (uint64_t)VDOG_SEG_VERSION_STR_MAX) {
            *ok = 0u; /* backslash (escapes), any other byte, or oversize    */
            return VDOG_OK;
        }
    }
    if (n == 0ull) {
        *ok = 0u; /* an empty label is never what the writer emitted         */
        return VDOG_OK;
    }
    *len = n;
    return VDOG_OK;
}

/* "}"-terminated exact-key object walkers are inlined at the two call
 * sites (profile / clock) — each demands a different member set, so no
 * shared closer is warranted. */

#define AV_KEY_MAX 20u

int vdog_catalog_validate_active_file(vdog_sd_t *sd,
                                      const vdog_catalog_t *cat,
                                      const char *clip_dir_name,
                                      const char *file_name,
                                      vdog_active_info_t *out,
                                      uint8_t *ok)
{
    static const char *const KEYS[10] = {
        "v", "device_id", "boot_id", "clip_id", "capture_order",
        "firmware_version", "hardware_revision", "profile", "clock",
        "start_boot_us"
    };
    static const char *const PKEYS[4] = {
        "width", "height", "nominal_fps", "jpeg_quality"
    };
    static const char *const CKEYS[3] = {
        "source", "start_utc", "uncertainty_ms"
    };
    static const char *const SRC[3] = { "unknown", "phone", "sntp" };
    char path[VDOG_SD_PATH_MAX + 1u];
    char key[AV_KEY_MAX];
    /* the widest string member is a 41-char clip_id; the 32-hex ids, the
     * clock UTC (24) and the source words fit inside the same scratch */
    char buf[VDOG_SEG_ID_CHARS + 1u];
    cat_stream_t st;
    cj_t p;
    av_t a;
    uint8_t exists, c, ok1, seen_p, seen_c;
    uint16_t seen_top;
    uint8_t src_idx = 0xFFu, unc_null = 0u;
    uint64_t v;
    uint8_t bad;
    int rc;
    int i;

    if (sd == NULL || cat == NULL || cat->sd != sd || out == NULL ||
        ok == NULL || file_name == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    *ok = 0u;
    memset(out, 0, sizeof(*out));
    if (!cat_clip_id_ok(clip_dir_name)) {
        return VDOG_ERR_INVALID_ARG; /* NEVER path an unvalidated name        */
    }
    if (cat_clip_child_path(cat, clip_dir_name, file_name, path,
                            sizeof(path)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = cs_open(&st, cat->sd, path, &exists, NULL);
    if (rc != VDOG_OK || exists == 0u) {
        return rc; /* absent: ok==0 verdict (a miss is never an error)        */
    }
    p.st = &st;
    p.have = 0u;
    p.over = 0u;
    a.p = &p;
    a.st = &st;
#define AV_REFUSE()                                                         \
    do {                                                                    \
        (void)cs_close(&st);                                                \
        *ok = 0u;                                                           \
        return VDOG_OK;                                                     \
    } while (0)
#define AV_STEP(call)                                                       \
    do {                                                                    \
        rc = (call);                                                        \
        if (rc != VDOG_OK) {                                                \
            (void)cs_close(&st);                                            \
            return rc;                                                      \
        }                                                                   \
        if (p.over != 0u) {                                                 \
            AV_REFUSE(); /* past the writer's ceiling: claims nothing       */\
        }                                                                   \
        if (ok1 == 0u) {                                                    \
            AV_REFUSE();                                                    \
        }                                                                   \
    } while (0)

    /* exactly one object, and nothing but that object */
    AV_STEP(av_first(&a, &c, &ok1));
    if (c != (uint8_t)'{') {
        AV_REFUSE();
    }
    seen_top = 0u;
    for (;;) {
        int idx = -1;

        AV_STEP(av_first(&a, &c, &ok1));
        if (c != (uint8_t)'"') {
            AV_REFUSE(); /* '}' here = empty or trailing comma; both refuse  */
        }
        {
            uint8_t esc;
            size_t n;

            rc = cj_string(a.p, key, sizeof(key), &n, &esc, &bad);
            if (rc != VDOG_OK) {
                (void)cs_close(&st);
                return rc;
            }
            if (bad != 0u || esc != 0u || n == 0u || n >= sizeof(key)) {
                AV_REFUSE(); /* escaped/oversized/empty keys are not writer    */
                             /* members                                         */
            }
        }
        for (i = 0; i < 10; ++i) {
            if (strcmp(key, KEYS[i]) == 0) {
                idx = i;
                break;
            }
        }
        if (idx < 0) {
            AV_REFUSE(); /* additionalProperties:false                      */
        }
        if ((seen_top & (uint16_t)(1u << i)) != 0u) {
            AV_REFUSE(); /* every member exactly once                        */
        }
        AV_STEP(av_first(&a, &c, &ok1));
        if (c != (uint8_t)':') {
            AV_REFUSE();
        }
        switch (idx) {
        case 0: /* v */
            AV_STEP(av_number(&a, CAT_UINT53, &v, &ok1));
            if (v != 1ull) {
                AV_REFUSE();
            }
            break;
        case 1: /* device_id */
            AV_STEP(av_string(&a, buf, sizeof(buf), &ok1));
            if (vdog_segment_valid_hex_id(buf, VDOG_SEG_ID_HEX_CHARS) != 1) {
                AV_REFUSE();
            }
            (void)memcpy(out->device_id, buf, sizeof(out->device_id));
            break;
        case 2: /* boot_id */
            AV_STEP(av_string(&a, buf, sizeof(buf), &ok1));
            if (vdog_segment_valid_hex_id(buf, VDOG_SEG_ID_HEX_CHARS) != 1) {
                AV_REFUSE();
            }
            (void)memcpy(out->boot_id, buf, sizeof(out->boot_id));
            break;
        case 3: /* clip_id */
            AV_STEP(av_string(&a, buf, sizeof(buf), &ok1));
            if (!cat_clip_id_ok(buf)) {
                AV_REFUSE();
            }
            (void)memcpy(out->clip_id, buf, sizeof(out->clip_id));
            break;
        case 4: /* capture_order */
            AV_STEP(av_number(&a, CAT_UINT53, &out->capture_order, &ok1));
            break;
        case 5: /* firmware_version (span, never buffered [H2-2]) */
            AV_STEP(av_label(&a, &out->fw_off, &out->fw_len, &ok1));
            break;
        case 6: /* hardware_revision */
            AV_STEP(av_label(&a, &out->hw_off, &out->hw_len, &ok1));
            break;
        case 7: { /* profile */
            AV_STEP(av_first(&a, &c, &ok1));
            if (c != (uint8_t)'{') {
                AV_REFUSE();
            }
            seen_p = 0u;
            for (;;) {
                int k;

                AV_STEP(av_first(&a, &c, &ok1));
                if (c == (uint8_t)'}') {
                    if (seen_p != 0xFu) {
                        AV_REFUSE(); /* all four, always                     */
                    }
                    break;
                }
                if (c != (uint8_t)'"') {
                    AV_REFUSE();
                }
                {
                    uint8_t esc;
                    size_t n;

                    rc = cj_string(a.p, key, sizeof(key), &n, &esc, &bad);
                    if (rc != VDOG_OK) {
                        (void)cs_close(&st);
                        return rc;
                    }
                    if (bad != 0u || esc != 0u || n >= sizeof(key)) {
                        AV_REFUSE();
                    }
                }
                k = -1;
                for (i = 0; i < 4; ++i) {
                    if (strcmp(key, PKEYS[i]) == 0) {
                        k = i;
                        break;
                    }
                }
                if (k < 0 || (seen_p & (uint8_t)(1u << k)) != 0u) {
                    AV_REFUSE(); /* unknown or duplicate profile member      */
                }
                AV_STEP(av_first(&a, &c, &ok1));
                if (c != (uint8_t)':') {
                    AV_REFUSE();
                }
                AV_STEP(av_number(&a, (k <= 1) ? (uint64_t)VDOG_SEG_DIM_MAX
                                    : ((k == 2) ? (uint64_t)VDOG_SEG_FPS_MAX
                                                 : CAT_UINT53),
                                  &v, &ok1));
                if (k <= 2 && v == 0ull) {
                    AV_REFUSE(); /* width/height/fps are >= 1                */
                }
                if (k == 0) {
                    out->width = (uint16_t)v;
                } else if (k == 1) {
                    out->height = (uint16_t)v;
                } else if (k == 2) {
                    out->nominal_fps = (uint16_t)v;
                } else {
                    /* [S1.7 R1-11] NO narrowing cast: the frozen schema
                     * admits the whole UINT53 range here, and a silently
                     * truncated quality would let the recovered manifest
                     * state bytes its active record never claimed.         */
                    out->jpeg_quality = v;
                }
                seen_p |= (uint8_t)(1u << k);
                AV_STEP(av_first(&a, &c, &ok1));
                if (c == (uint8_t)',') {
                    continue;
                }
                if (c != (uint8_t)'}' || seen_p != 0xFu) {
                    AV_REFUSE(); /* junk after a value, or an early close    */
                }
                break;
            }
            break;
        }
        case 8: { /* clock */
            AV_STEP(av_first(&a, &c, &ok1));
            if (c != (uint8_t)'{') {
                AV_REFUSE();
            }
            seen_c = 0u;
            for (;;) {
                int k;

                AV_STEP(av_first(&a, &c, &ok1));
                if (c == (uint8_t)'}') {
                    if (seen_c != 0x7u) {
                        AV_REFUSE(); /* all three, always                    */
                    }
                    break;
                }
                if (c != (uint8_t)'"') {
                    AV_REFUSE();
                }
                {
                    uint8_t esc;
                    size_t n;

                    rc = cj_string(a.p, key, sizeof(key), &n, &esc, &bad);
                    if (rc != VDOG_OK) {
                        (void)cs_close(&st);
                        return rc;
                    }
                    if (bad != 0u || esc != 0u || n >= sizeof(key)) {
                        AV_REFUSE();
                    }
                }
                k = -1;
                for (i = 0; i < 3; ++i) {
                    if (strcmp(key, CKEYS[i]) == 0) {
                        k = i;
                        break;
                    }
                }
                if (k < 0 || (seen_c & (uint8_t)(1u << k)) != 0u) {
                    AV_REFUSE();
                }
                AV_STEP(av_first(&a, &c, &ok1));
                if (c != (uint8_t)':') {
                    AV_REFUSE();
                }
                if (k == 0) { /* source */
                    AV_STEP(av_string(&a, buf, sizeof(buf), &ok1));
                    src_idx = 0xFFu;
                    for (i = 0; i < 3; ++i) {
                        if (strcmp(buf, SRC[i]) == 0) {
                            src_idx = (uint8_t)i;
                            break;
                        }
                    }
                    if (src_idx == 0xFFu) {
                        AV_REFUSE();
                    }
                    (void)memcpy(out->clock_source, SRC[src_idx],
                                 strlen(SRC[src_idx]) + 1u);
                } else if (k == 1) { /* start_utc */
                    uint8_t cc;

                    AV_STEP(av_first(&a, &cc, &ok1));
                    if (cc == (uint8_t)'n') {
                        rc = cj_lit(a.p, "ull", &bad);
                        if (rc != VDOG_OK) {
                            (void)cs_close(&st);
                            return rc;
                        }
                        if (bad != 0u) {
                            AV_REFUSE();
                        }
                        /* null start_utc: has_utc stays 0 (the pairing gate
                         * below is the judge)                                */
                    } else if (cc == (uint8_t)'"') {
                        uint8_t esc;
                        size_t n;

                        rc = cj_string(a.p, out->start_utc,
                                       sizeof(out->start_utc), &n, &esc,
                                       &bad);
                        if (rc != VDOG_OK) {
                            (void)cs_close(&st);
                            return rc;
                        }
                        if (bad != 0u || esc != 0u || n >= sizeof(out->start_utc) ||
                            vdog_segment_valid_clock_utc(out->start_utc) != 1) {
                            AV_REFUSE();
                        }
                        out->has_utc = 1u;
                    } else {
                        AV_REFUSE();
                    }
                } else { /* uncertainty_ms */
                    AV_STEP(av_number_or_null(&a, CAT_UINT53,
                                              &out->uncertainty_ms,
                                              &unc_null, &ok1));
                    out->has_uncertainty = (unc_null == 0u) ? 1u : 0u;
                }
                seen_c |= (uint8_t)(1u << k);
                AV_STEP(av_first(&a, &c, &ok1));
                if (c == (uint8_t)',') {
                    continue;
                }
                if (c != (uint8_t)'}' || seen_c != 0x7u) {
                    AV_REFUSE();
                }
                break;
            }
            /* the writer's own nullity pairing (vdog_segment_validate_clock) */
            if (src_idx == 0u) {
                if (out->has_utc != 0u || out->has_uncertainty != 0u) {
                    AV_REFUSE();
                }
            } else if (out->has_utc == 0u || out->has_uncertainty == 0u) {
                AV_REFUSE();
            }
            break;
        }
        default: /* 9: start_boot_us */
            AV_STEP(av_number(&a, CAT_UINT53, &out->start_boot_us, &ok1));
            break;
        }
        seen_top |= (uint16_t)(1u << idx);
        AV_STEP(av_first(&a, &c, &ok1));
        if (c == (uint8_t)',') {
            continue;
        }
        if (c != (uint8_t)'}' || seen_top != 0x3FFu) {
            AV_REFUSE(); /* junk after a value, or a member set that is not
                          * exactly the schema's ten                          */
        }
        break;
    }
    /* then at most ONE '\n' and EOF — a CLEAN EOF here is the GOOD answer,
     * so these reads go through cj_get directly: AV_STEP's blanket "ok==0
     * means a torn document" rule would refuse every complete record.      */
    rc = cj_get(a.p, &c, &ok1);
    if (rc != VDOG_OK) {
        (void)cs_close(&st);
        return rc;
    }
    if (p.over != 0u) {
        AV_REFUSE();
    }
    if (ok1 != 0u) {
        if (c != (uint8_t)'\n') {
            AV_REFUSE();
        }
        rc = cj_get(a.p, &c, &ok1);
        if (rc != VDOG_OK) {
            (void)cs_close(&st);
            return rc;
        }
        if (p.over != 0u) {
            AV_REFUSE();
        }
        if (ok1 != 0u) {
            AV_REFUSE(); /* trailing junk: not the writer's record            */
        }
    }
    if (strcmp(out->clip_id, clip_dir_name) != 0) {
        AV_REFUSE(); /* IDENTITY: the record speaks for THIS directory        */
    }
    if (memcmp(out->clip_id, out->boot_id, VDOG_SEG_ID_HEX_CHARS) != 0) {
        AV_REFUSE(); /* IDENTITY: the boot_id IS this clip_id's own prefix    */
    }
    {
        const int crc = cs_close(&st);

        *ok = 1u;
        return crc; /* [R1-10] a failing close is never swallowed             */
    }
#undef AV_STEP
#undef AV_REFUSE
}

int vdog_catalog_clip_known(vdog_catalog_t *cat, const char *clip_id,
                            uint8_t *found)
{
    cat_dup_scan_t dup;
    int rc;

    if (cat == NULL || clip_id == NULL || found == NULL ||
        !cat_clip_id_ok(clip_id)) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(&dup, 0, sizeof(dup));
    dup.want = clip_id;
    rc = cat_scan(cat, dup_scan_cb, &dup);
    if (rc != VDOG_OK) {
        return rc;
    }
    *found = (dup.found != 0u) ? 1u : 0u;
    return VDOG_OK;
}

/* [S1.7 R1-4][R1-10][R1-12] The ONE canonical line reader for every
 * catalog-root line file, parsed by the SAME cat_parse the live journal uses
 * (one parser per grammar [H2-1]) so salvage never re-implements the journal
 * grammar and never needs one scan per clip. */
int vdog_catalog_scan_lines(vdog_sd_t *sd, const vdog_catalog_t *cat,
                            const char *path, vdog_catalog_line_fn cb,
                            void *arg)
{
    char line[VDOG_CATALOG_LINE_MAX + 1u];
    cat_stream_t st;
    uint8_t exists, found, torn, over, stop;
    int rc;
    int crc;

    if (sd == NULL || cat == NULL || cat->sd != sd || path == NULL ||
        cb == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = cs_open(&st, sd, path, &exists, NULL);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists == 0u) {
        return VDOG_OK; /* an absent archive is a clean answer: zero lines    */
    }
    stop = 0u;
    for (;;) {
        vdog_catalog_entry_t e;
        uint8_t is_reserve = 0u;
        uint64_t order = 0ull;
        uint8_t trusted = 0u;

        rc = cat_line_next(&st, line, (uint32_t)sizeof(line), &found, &torn,
                           &over, 0u, NULL);
        if (rc != VDOG_OK) {
            (void)cs_close(&st); /* the READ failure is the primary error     */
            return rc;
        }
        if (found == 0u) {
            break;
        }
        if (torn == 0u && over == 0u &&
            cat_parse(line, strlen(line), &is_reserve, &order, &e) == 0) {
            trusted = 1u;
        } else {
            /* not one of ours: it carries NO claim of any kind */
            is_reserve = 0u;
            order = 0ull;
            memset(&e, 0, sizeof(e));
        }
        rc = cb(arg, trusted, is_reserve, order, &e, &stop);
        if (rc != VDOG_OK) {
            (void)cs_close(&st); /* the callback's verdict is primary         */
            return rc;
        }
        if (stop != 0u) {
            break;
        }
    }
    crc = cs_close(&st); /* [R1-10] a failing close is never swallowed        */
    return crc;
}

/* ---- Stage 1.8 [B3] (plan §6.3): the RESUMABLE line walk --------------
 * The sibling above answers "what does the journal say?"; this one also
 * answers "where did I stop, and did I actually get to the end?", which is
 * what a bounded eviction pass needs before it is allowed to delete. It
 * shares every piece of machinery above — ONE open, the ONE chunked reader,
 * the ONE canonical parser — so the on-card format, the two line kinds and
 * vdog_catalog_line_fn stay exactly as they are and no second grammar is
 * born here.                                                             */

/* Positions the reader at an absolute file offset. The window's place in the
 * file must move WITH the driver cursor: cs_get derives its next read
 * position from base + pos, so if the two disagreed a chunk-edge rollback
 * (cs_back) would seek to the wrong byte and hand the parser a byte from the
 * middle of the file. */
static int cs_seek_to(cat_stream_t *st, uint64_t off)
{
    int rc = vdog_sd_seek(st->sd, &st->h, off);

    cs_ops_bill(st); /* [R2-#7] an offset-resumed walk pays its seek          */
    if (rc != VDOG_OK) {
        return rc;
    }
    st->base = (uint32_t)off;
    st->fill = 0u;
    st->pos = 0u;
    st->eof = 0u;
    st->seek_needed = 0u;
    st->total = 0u; /* the caller's offset is absolute; totals stay relative */
    return VDOG_OK;
}

static int cat_scan_lines_impl(vdog_sd_t *sd, const vdog_catalog_t *cat,
                               const char *path, uint64_t *io_offset,
                               uint32_t max_lines, uint8_t *out_eof,
                               vdog_catalog_line_fn cb, void *arg,
                               uint32_t *out_ops)
{
    char line[VDOG_CATALOG_LINE_MAX + 1u];
    cat_stream_t st;
    uint64_t start;
    uint32_t lines = 0u;
    uint8_t exists, found, torn, over, stop, gave_up;
    int rc;
    int crc;

    if (sd == NULL || cat == NULL || cat->sd != sd || path == NULL ||
        cb == NULL || io_offset == NULL || out_eof == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out_eof = 0u; /* until proven otherwise: partial is the unsafe default  */
    if (out_ops != NULL) {
        *out_ops = 0u; /* [R2-#7] nothing asked of the card yet               */
    }
    /* The reader's window position is a 32-bit file offset: a parked offset
     * beyond it is REFUSED, never wrapped — a wrapped resume would re-read
     * lines the caller has already credited itself with. */
    if (*io_offset > 0xFFFFFFFFull) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (max_lines == 0u) {
        return VDOG_ERR_INVALID_ARG; /* a budget that cannot progress    */
    }
    start = *io_offset;
    rc = cs_open(&st, sd, path, &exists, out_ops);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists == 0u) {
        *out_eof = 1u; /* an absent journal IS a clean end of data: a caller
                        * may claim it has seen the whole (empty) file        */
        return VDOG_OK;
    }
    if (start != 0ull) {
        rc = cs_seek_to(&st, start);
        if (rc != VDOG_OK) {
            (void)cs_close(&st); /* the seek verdict is the primary error     */
            return rc;
        }
    }
    stop = 0u;
    for (;;) {
        vdog_catalog_entry_t e;
        uint8_t is_reserve = 0u;
        uint64_t order = 0ull;
        uint8_t trusted = 0u;
        uint32_t before;

        if (lines >= max_lines) {
            /* Budget spent with the file not yet exhausted: PARK. The offset
             * already carries the last complete line's boundary, so the next
             * call resumes exactly here — and eof stays 0, so the caller may
             * NOT claim it has seen the whole journal.                      *
             * [R2-F9] "Parked, call again" is only honest if the reader came
             * down when asked: a close the driver refused means this scan
             * neither finished nor provably paused, so its answer is the
             * driver's verdict, never the shape of progress.
             * [R3-F9] And the answer is the DRIVER'S OWN code, exactly as the
             * exhaustion exit below returns it. Laundering every close
             * refusal into VDOG_ERR_DRIVER threw away which card trouble it
             * was (a stall, an unknown write, a denial), and a caller cannot
             * classify a fault on a code it never got.                       */
            crc = cs_close(&st);
            return (crc != VDOG_OK) ? crc : VDOG_OK;
        }
        before = st.total;
        rc = cat_line_next(&st, line, (uint32_t)sizeof(line), &found, &torn,
                           &over, CAT_SCAN_DRAIN_MAX, &gave_up);
        if (rc != VDOG_OK) {
            (void)cs_close(&st); /* the READ failure is the primary error     */
            return rc;
        }
        if (gave_up != 0u) {
            /* [R1-F9] A no-newline run longer than the grammar's own worst
             * line can never become a record: refuse the WHOLE scan inside a
             * fixed bound (-114, zero mutations, the offset left before the
             * damage) rather than drain it to a newline — or to EOF — and
             * spend the caller's entire call on bytes that judge nothing.
             * The caller that can heal (salvage's bounded tail walk, a
             * later append that settles the line) still gets its chance;
             * a walk that cannot certify the journal claims NO eof.        */
            (void)cs_close(&st);
            return VDOG_ERR_CAT_SCAN_INCOMPLETE;
        }
        if (found == 0u) {
            *out_eof = 1u;
            break; /* clean EOF with nothing pending                          */
        }
        if (torn != 0u) {
            /* Crash residue: NOT consumed, NOT damage, NOT an error (1.7
             * §5.5). The offset stays BEFORE it — the `before` snapshot, not
             * st.total — so a later walk can still see the line if a heal or
             * an append settles it, while eof is reported so a bounded caller
             * is never stranded waiting for a byte that will not arrive.    */
            *io_offset = start + (uint64_t)before;
            *out_eof = 1u;
            break;
        }
        lines++;
        if (over == 0u &&
            cat_parse(line, strlen(line), &is_reserve, &order, &e) == 0) {
            trusted = 1u;
        } else {
            /* Not one of ours: it carries NO claim of any kind. It still
             * advances the offset: it is gone from this walk either way.  */
            is_reserve = 0u;
            order = 0ull;
            memset(&e, 0, sizeof(e));
        }
        rc = cb(arg, trusted, is_reserve, order, &e, &stop);
        if (rc != VDOG_OK) {
            /* The callback's verdict is primary, and the offset does NOT move
             * past a line the callback refused to take: a caller that parks
             * because ITS budget ran out must not permanently lose the row it
             * never processed.                                               */
            (void)cs_close(&st);
            return rc;
        }
        /* The line was delivered: one byte past its newline is exactly where
         * the reader stands, and that is a line BOUNDARY — which is the whole
         * reason the offset may only ever move to here.                     */
        *io_offset = start + (uint64_t)st.total;
        if (stop != 0u) {
            break;
        }
    }
    crc = cs_close(&st); /* [R1-10] a failing close is never swallowed        */
    return crc;
}

/* The published face: the shape every caller has always used, with nothing
 * to bill. [R2-#7] The billing face below is the ONE implementation; this
 * cannot drift from it because it is a call, not a copy. */
int vdog_catalog_scan_lines_from(vdog_sd_t *sd, const vdog_catalog_t *cat,
                                 const char *path, uint64_t *io_offset,
                                 uint32_t max_lines, uint8_t *out_eof,
                                 vdog_catalog_line_fn cb, void *arg)
{
    return cat_scan_lines_impl(sd, cat, path, io_offset, max_lines, out_eof,
                               cb, arg, NULL);
}

/* [R2-#7] The same walk, answering one extra question: HOW MANY vdog_sd_*
 * calls did it issue? The rotator bills the figure through
 * pru_bill_scan_ops() so a journal walk is priced like every other card
 * visit and report.driver_ops_last is the card's billing. out_ops is
 * optional; the walk behaves identically either way. */
int vdog_catalog_scan_lines_from_ops(vdog_sd_t *sd, const vdog_catalog_t *cat,
                                     const char *path, uint64_t *io_offset,
                                     uint32_t max_lines, uint8_t *out_eof,
                                     vdog_catalog_line_fn cb, void *arg,
                                     uint32_t *out_ops)
{
    return cat_scan_lines_impl(sd, cat, path, io_offset, max_lines, out_eof,
                               cb, arg, out_ops);
}
