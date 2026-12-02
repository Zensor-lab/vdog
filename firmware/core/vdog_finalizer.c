/* vdog portable core — Stage 1.6 finalizer/publisher implementation.
 * See vdog_finalizer.h for the contract; docs/plans/1.6-assignment.md §4.1
 * and §4.2 for the rulings (B2, B6, M3, M5, Q2, Q3, Q8). */

#include "vdog_finalizer.h"

#include <string.h>

#define FIN_UINT53      VDOG_SEG_UINT53_MAX
#define FIN_CHUNK       512u   /* the ONE RAM window for manifest I/O [M5]  */
#define FIN_MANIFEST_MAX VDOG_PUB_MANIFEST_MAX

static size_t fin_strlen(const char *s)
{
    return (s != NULL) ? strlen(s) : 0u;
}

static int fin_is_hex_lower(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

/* ---- the frozen manifest spellings ------------------------------------- */

static const char *const FIN_CLOCK_SOURCES[] = { "unknown", "phone", "sntp" };

static const char *fin_clock_source_name(vdog_seg_clock_src_t s)
{
    switch (s) {
        case VDOG_SEG_CLOCK_UNKNOWN: return FIN_CLOCK_SOURCES[0];
        case VDOG_SEG_CLOCK_PHONE:   return FIN_CLOCK_SOURCES[1];
        case VDOG_SEG_CLOCK_SNTP:    return FIN_CLOCK_SOURCES[2];
        default:                     return (const char *)0;
    }
}

/* ---------------------------------------------------------------------- */
/* Validation: every bound the manifest will CLAIM is checked BEFORE any
 * byte is written [B2][M5]. A record that could produce a manifest the
 * 1.3 validator would reject never reaches the card.                      */

/* [R2-7] FatFs paths are ASCII case-INSENSITIVE (that is exactly why
 * vdog_sd's prefix gate and vdog_segment's prefix check (seg_ieq,
 * vdog_segment.c:272/829) fold case), so the record's clip_dir must be
 * compared the SAME way — otherwise a card configured with "/VDOG/V1/" is
 * refused a publication it can absolutely honour. Folding only A–Z and
 * demanding equal lengths still rejects every SIBLING directory: two paths
 * that differ in anything but letter case are different paths.            */
static int fin_ieq(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    while (*a != '\0' && *b != '\0') {
        char ca = *a;
        char cb = *b;

        if (ca >= 'A' && ca <= 'Z') {
            ca = (char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return 0;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static int fin_id_matches_dir(const vdog_segment_final_t *f)
{
    size_t dl = fin_strlen(f->clip_dir);
    size_t il = fin_strlen(f->clip_id);

    if (dl == 0u || il != VDOG_SEG_ID_CHARS || dl <= il) {
        return 0;
    }
    if (f->clip_dir[0] != '/') {
        return 0; /* the builder refuses a relative dir too [R1-L4]         */
    }
    if (memcmp(f->clip_dir + (dl - il), f->clip_id, il) != 0) {
        return 0; /* the catalog derives <root>clips/<clip_id>: the record
                   * must name the SAME directory or a page could prove a
                   * manifest that is not this clip's                        */
    }
    return f->clip_dir[dl - il - 1u] == '/';
}

static int fin_validate(const vdog_publish_job_t *job,
                        const vdog_catalog_t *cat, uint64_t *total_out,
                        const vdog_recovered_publish_job_t *rj)
{
    const vdog_segment_final_t *f;
    uint64_t sum;
    size_t i;

    if (job == NULL || job->final == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    f = job->final;
    /* Caller strings [H5]: the ONLY facts not carried by the record. The
     * RECOVERED variant [H2-2] carries NO label strings at all — they
     * stream verbatim from the validated active.json spans.               */
    if (rj == NULL) {
        if (job->firmware_version == NULL ||
            job->hardware_revision == NULL ||
            vdog_segment_valid_label(job->firmware_version) != 1 ||
            vdog_segment_valid_label(job->hardware_revision) != 1) {
            return VDOG_ERR_INVALID_ARG;
        }
    } else {
        if (job->firmware_version != NULL || job->hardware_revision != NULL ||
            rj->label_sd == NULL || rj->label_path == NULL ||
            rj->fw_len == 0ull || rj->fw_len > (uint64_t)VDOG_SEG_ACTIVE_MAX ||
            rj->hw_len == 0ull || rj->hw_len > (uint64_t)VDOG_SEG_ACTIVE_MAX) {
            return VDOG_ERR_INVALID_ARG;
        }
    }
    /* Identity: <32hex>-<8hex>, and the 8-hex suffix is the sequence the
     * writer allocated under THIS boot_id — never re-derived here.        */
    if (vdog_segment_valid_hex_id(f->device_id, VDOG_SEG_ID_HEX_CHARS) != 1 ||
        vdog_segment_valid_hex_id(f->boot_id, VDOG_SEG_ID_HEX_CHARS) != 1) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (fin_strlen(f->clip_id) != VDOG_SEG_ID_CHARS ||
        memcmp(f->clip_id, f->boot_id, VDOG_SEG_ID_HEX_CHARS) != 0 ||
        f->clip_id[VDOG_SEG_ID_HEX_CHARS] != '-') {
        return VDOG_ERR_INVALID_ARG;
    }
    for (i = VDOG_SEG_ID_HEX_CHARS + 1u; i < VDOG_SEG_ID_CHARS; ++i) {
        if (!fin_is_hex_lower(f->clip_id[i])) {
            return VDOG_ERR_INVALID_ARG;
        }
    }
    if (!fin_id_matches_dir(f)) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* [R1-8] The record must name THE directory this catalog reads —
     * <catalog_root>clips/<clip_id>, as the catalog derives it — compared
     * ASCII case-insensitively [R2-7], the way every other path in this
     * stack is compared. A sibling directory (a different root, a different
     * depth, another tree) publishes bytes no page will ever prove, so it
     * refuses with VDOG_ERR_INVALID_ARG and ZERO driver calls, before any
     * mutation.                                                            */
    if (cat != NULL) {
        char want[VDOG_SD_PATH_MAX + 1u];

        if (vdog_catalog_clip_dir_path(cat, f->clip_id, want,
                                       sizeof(want)) != 0 ||
            !fin_ieq(f->clip_dir, want)) {
            return VDOG_ERR_INVALID_ARG;
        }
    }
    /* Digests: the writer streamed them; the manifest only repeats them.  */
    for (i = 0u; i < VDOG_SHA256_HEX_CHARS; ++i) {
        if (!fin_is_hex_lower(f->payload_sha256[i]) ||
            !fin_is_hex_lower(f->index_sha256[i])) {
            return VDOG_ERR_INVALID_ARG;
        }
    }
    if (f->payload_sha256[VDOG_SHA256_HEX_CHARS] != '\0' ||
        f->index_sha256[VDOG_SHA256_HEX_CHARS] != '\0') {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Profile (media-format.md direct bounds, plan v2 L1).                */
    if (f->width == 0u || f->width > VDOG_SEG_DIM_MAX ||
        f->height == 0u || f->height > VDOG_SEG_DIM_MAX ||
        f->nominal_fps == 0u || f->nominal_fps > VDOG_SEG_FPS_MAX) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Counts and sizes [B2].                                              */
    if (f->frame_count == 0u || f->frame_count > VDOG_SEG_FRAMES_MAX) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (f->payload_bytes == 0ull || f->payload_bytes > VDOG_SEG_PAYLOAD_MAX ||
        f->index_bytes == 0ull || f->index_bytes > VDOG_SEG_INDEX_MAX) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (f->duration_us == 0ull || f->duration_us > VDOG_SEG_DURATION_HARD_MAX ||
        f->duration_us <= f->last_t_us) {
        return VDOG_ERR_INVALID_ARG; /* exclusive media end [v2 Q4/M3]      */
    }
    if (rj == NULL) {
        if (f->recovered != 0u) {
            return VDOG_ERR_INVALID_ARG; /* reconstruction is Stage 1.7 [B2] */
        }
        if (vdog_catalog_close_reason_name(f->close_reason) ==
            (const char *)0) {
            return VDOG_ERR_INVALID_ARG; /* includes "recovery"              */
        }
    } else {
        /* [B1-2/B1-3] the recovered entry point is the ONLY producer of
         * recovered manifests and it requires the full recovery pair —
         * partial claims refuse with zero I/O.                             */
        if (f->recovered != 1u ||
            f->close_reason != VDOG_SEG_CLOSE_RECOVERY) {
            return VDOG_ERR_INVALID_ARG;
        }
    }
    if (f->capture_order > FIN_UINT53 || f->start_boot_us > FIN_UINT53) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* The merged drop total [Q3]: the caller owns the merge, the manifest
     * may never claim fewer drops than the writer measured.               */
    if (job->dropped_frames_total > FIN_UINT53 ||
        job->dropped_frames_total < f->dropped_frames) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* "bytes" is payload + index, overflow-checked once, here [B4].       */
    sum = f->payload_bytes + f->index_bytes;
    if (sum < f->payload_bytes || sum > FIN_UINT53) {
        return VDOG_ERR_INVALID_ARG;
    }
    /* Clock: the schema's nullity pairing + a real calendar [B1].         */
    if (vdog_segment_validate_clock(&f->clock) != VDOG_OK ||
        fin_clock_source_name(f->clock.source) == (const char *)0) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (total_out != NULL) {
        *total_out = sum;
    }
    return VDOG_OK;
}
/* ---------------------------------------------------------------------- */
/* The manifest emitter: ONE composition routine, THREE sinks. Measure
 * answers the pre-flight size without touching the card [M5]; WRITE
 * streams the tmp file in fixed 512-byte windows; VERIFY re-runs the SAME
 * composition against the bytes already on the card, so a re-publication
 * is proven byte-identical instead of trusted [B6].                        */

typedef enum {
    FIN_SINK_MEASURE = 0,
    FIN_SINK_WRITE,
    FIN_SINK_VERIFY
} fin_sink_t;

typedef struct {
    fin_sink_t kind;
    vdog_sd_t *sd;
    const vdog_sd_handle_t *h; /* WRITE: the tmp; VERIFY: the published one  */
    uint8_t buf[FIN_CHUNK];    /* WRITE: pending bytes / VERIFY: read window */
    uint32_t n;                /* WRITE: pending count                       */
    uint32_t fill;             /* VERIFY: valid bytes in buf                 */
    uint32_t rpos;             /* VERIFY: next byte to consume               */
    uint8_t reof;              /* VERIFY: the file is exhausted              */
    uint32_t total;            /* bytes composed so far (all sinks)          */
    int err;                   /* first failure; every put is a no-op after  */
} fin_out_t;

static void mo_init(fin_out_t *o, fin_sink_t kind, vdog_sd_t *sd,
                    const vdog_sd_handle_t *h)
{
    memset(o, 0, sizeof(*o));
    o->kind = kind;
    o->sd = sd;
    o->h = h;
}

static int mo_flush(fin_out_t *o)
{
    uint32_t wrote = 0u;
    int rc;

    if (o->kind != FIN_SINK_WRITE || o->n == 0u) {
        return VDOG_OK;
    }
    rc = vdog_sd_write(o->sd, o->h, o->buf, o->n, &wrote);
    if (rc == VDOG_OK && wrote != o->n) {
        rc = VDOG_ERR_DRIVER; /* the driver's word is the only size that
                               * counts; a short commit is never guessed     */
    }
    if (rc != VDOG_OK) {
        o->err = rc;
        o->n = 0u;
        return rc;
    }
    o->n = 0u;
    return VDOG_OK;
}

/* VERIFY pulls the next file byte through the SAME buffer (never both
 * directions at once, so the window stays one 512-byte allocation).       */
static int mo_next(fin_out_t *o, uint8_t *c)
{
    uint32_t got = 0u;
    int rc;

    for (;;) {
        if (o->rpos < o->fill) {
            *c = o->buf[o->rpos++];
            return 1;
        }
        if (o->reof != 0u) {
            return 0;
        }
        rc = vdog_sd_read(o->sd, o->h, o->buf, FIN_CHUNK, &got);
        if (rc != VDOG_OK) {
            o->err = rc;
            return 0;
        }
        if (got == 0u) {
            o->reof = 1u;
            continue;
        }
        o->fill = got;
        o->rpos = 0u;
    }
}

static void mo_putc(fin_out_t *o, uint8_t c)
{
    uint8_t want;

    if (o->err != 0) {
        return;
    }
    o->total++;
    if (o->kind == FIN_SINK_MEASURE) {
        return;
    }
    if (o->kind == FIN_SINK_VERIFY) {
        if (mo_next(o, &want) == 0) {
            /* [R2-8] mo_next already recorded WHY it stopped: an SD read
             * error stays an SD error and is never rewritten into a content
             * mismatch (which would tell the caller the bytes differ when
             * the card in fact could not answer).                          */
            if (o->err == 0) {
                o->err = VDOG_ERR_FIN_REPUBLISH_MISMATCH; /* shorter than the
                                                           * canonical bytes */
            }
            return;
        }
        if (want != c) {
            o->err = VDOG_ERR_FIN_REPUBLISH_MISMATCH; /* byte-exact or fail
                                                       * CLOSED [B6]         */
        }
        return;
    }
    o->buf[o->n++] = c;
    if (o->n == FIN_CHUNK) {
        (void)mo_flush(o);
    }
}

static void mo_lit(fin_out_t *o, const char *s)
{
    while (*s != '\0' && o->err == 0) {
        mo_putc(o, (uint8_t)*s++);
    }
}

static void mo_bool(fin_out_t *o, uint8_t v)
{
    mo_lit(o, (v != 0u) ? "true" : "false");
}

static void mo_u64(fin_out_t *o, uint64_t v)
{
    char tmp[20];
    uint32_t t = 0u;

    if (o->err != 0) {
        return;
    }
    if (v == 0ull) {
        mo_putc(o, (uint8_t)'0');
        return;
    }
    while (v != 0ull) {
        tmp[t++] = (char)('0' + (uint32_t)(v % 10ull));
        v /= 10ull;
    }
    while (t != 0u) {
        mo_putc(o, (uint8_t)tmp[--t]);
    }
}

static void mo_quoted(fin_out_t *o, const char *s)
{
    mo_putc(o, (uint8_t)'"');
    while (s != NULL && *s != '\0' && o->err == 0) {
        mo_putc(o, (uint8_t)*s++);
    }
    mo_putc(o, (uint8_t)'"');
}

/* [H2-2] Stream a validated active.json label span VERBATIM into the
 * manifest — never buffered beyond one chunk window, and every byte is
 * re-admitted against the label charset on its way through, so a card
 * that mutates the file between validation and publication cannot get a
 * quote, a backslash or any other non-label byte into the immutable
 * completion record. */
static void mo_quoted_file(fin_out_t *o, const vdog_recovered_publish_job_t *rj,
                           uint64_t off, uint64_t len)
{
    uint8_t win[FIN_CHUNK];
    vdog_sd_handle_t h;
    uint64_t left = len;
    uint8_t quoted = 0u;
    int rc;

    if (o->err != 0) {
        return;
    }
    mo_putc(o, (uint8_t)'"');
    quoted = 1u;
    rc = vdog_sd_open_recording(rj->label_sd, rj->label_path, 0u, 0u, &h);
    if (rc != VDOG_OK) {
        o->err = rc;
    }
    if (o->err == VDOG_OK) {
        o->err = vdog_sd_seek(rj->label_sd, &h, off);
    }
    while (o->err == VDOG_OK && left != 0ull) {
        uint32_t want = (left < (uint64_t)FIN_CHUNK) ? (uint32_t)left
                                                     : FIN_CHUNK;
        uint32_t got = 0u;
        uint32_t k;

        o->err = vdog_sd_read(rj->label_sd, &h, win, want, &got);
        if (o->err != VDOG_OK) {
            break;
        }
        if (got != want) {
            o->err = VDOG_ERR_FIN_STATE; /* the span outlived the file      */
            break;
        }
        for (k = 0u; k < got; ++k) {
            uint8_t c = win[k];

            if (!((c >= (uint8_t)'0' && c <= (uint8_t)'9') ||
                  (c >= (uint8_t)'A' && c <= (uint8_t)'Z') ||
                  (c >= (uint8_t)'a' && c <= (uint8_t)'z') ||
                  c == (uint8_t)'.' || c == (uint8_t)'_' ||
                  c == (uint8_t)'+' || c == (uint8_t)'-')) {
                o->err = VDOG_ERR_FIN_STATE; /* mutated under us: refuse    */
                break;
            }
            mo_putc(o, c);
        }
        left -= (uint64_t)got;
    }
    if (quoted != 0u) {
        mo_putc(o, (uint8_t)'"');
    }
    if (rc == VDOG_OK) {
        const int rc2 = vdog_sd_close(rj->label_sd, &h);

        if (o->err == VDOG_OK) {
            o->err = rc2;
        }
    }
}

/* The canonical 16-key manifest (contracts/media-v1/manifest.schema.json):
 * compact separators, frozen key order, exactly one trailing newline —
 * byte-identical to the pinned fixtures. No string in it needs escaping:
 * every one is hex, a fixed-shape timestamp, an enum name, or a validated
 * [0-9A-Za-z._+-] label. rj == NULL is the Stage 1.6 live path (byte-for-
 * byte unchanged); rj != NULL is the Stage 1.7 recovered path (shared
 * emitter [B1-3], streamed labels [H2-2], "recovery"/true pair [B1-4]).  */
static void fin_compose(fin_out_t *o, const vdog_publish_job_t *job,
                        uint64_t total_bytes,
                        const vdog_recovered_publish_job_t *rj)
{
    const vdog_segment_final_t *f = job->final;
    const char *src = fin_clock_source_name(f->clock.source);
    const char *reason = (rj != NULL)
                             ? "recovery"
                             : vdog_catalog_close_reason_name(f->close_reason);

    (void)total_bytes; /* the manifest carries per-file sizes; the TOTAL is
                        * the catalog/ClipSummary projection [B4]           */
    mo_lit(o, "{\"v\":1,\"device_id\":");
    mo_quoted(o, f->device_id);
    mo_lit(o, ",\"boot_id\":");
    mo_quoted(o, f->boot_id);
    mo_lit(o, ",\"clip_id\":");
    mo_quoted(o, f->clip_id);
    mo_lit(o, ",\"capture_order\":");
    mo_u64(o, f->capture_order);
    mo_lit(o, ",\"firmware_version\":");
    if (rj != NULL) {
        mo_quoted_file(o, rj, rj->fw_off, rj->fw_len);
    } else {
        mo_quoted(o, job->firmware_version);
    }
    mo_lit(o, ",\"hardware_revision\":");
    if (rj != NULL) {
        mo_quoted_file(o, rj, rj->hw_off, rj->hw_len);
    } else {
        mo_quoted(o, job->hardware_revision);
    }
    mo_lit(o, ",\"profile\":{\"width\":");
    mo_u64(o, (uint64_t)f->width);
    mo_lit(o, ",\"height\":");
    mo_u64(o, (uint64_t)f->height);
    mo_lit(o, ",\"nominal_fps\":");
    mo_u64(o, (uint64_t)f->nominal_fps);
    mo_lit(o, ",\"jpeg_quality\":");
    mo_u64(o, (uint64_t)f->jpeg_quality);
    mo_lit(o, "},\"clock\":{\"source\":");
    mo_quoted(o, src);
    mo_lit(o, ",\"start_utc\":");
    if (f->clock.source == VDOG_SEG_CLOCK_UNKNOWN || f->clock.has_utc == 0u) {
        mo_lit(o, "null"); /* [B1] strict null pairing                      */
    } else {
        mo_quoted(o, f->clock.start_utc);
    }
    mo_lit(o, ",\"uncertainty_ms\":");
    if (f->clock.source == VDOG_SEG_CLOCK_UNKNOWN ||
        f->clock.has_uncertainty == 0u) {
        mo_lit(o, "null");
    } else {
        mo_u64(o, f->clock.uncertainty_ms);
    }
    mo_lit(o, "},\"start_boot_us\":");
    mo_u64(o, f->start_boot_us);
    mo_lit(o, ",\"duration_us\":");
    mo_u64(o, f->duration_us);
    mo_lit(o, ",\"frame_count\":");
    mo_u64(o, (uint64_t)f->frame_count);
    mo_lit(o, ",\"dropped_frames\":");
    mo_u64(o, job->dropped_frames_total);
    mo_lit(o, ",\"close_reason\":");
    mo_quoted(o, reason);
    mo_lit(o, ",\"recovered\":");
    mo_bool(o, f->recovered);
    mo_lit(o, ",\"files\":{\"video.mjpg\":{\"bytes\":");
    mo_u64(o, f->payload_bytes);
    mo_lit(o, ",\"sha256\":");
    mo_quoted(o, f->payload_sha256);
    mo_lit(o, "},\"frames.jsonl\":{\"bytes\":");
    mo_u64(o, f->index_bytes);
    mo_lit(o, ",\"sha256\":");
    mo_quoted(o, f->index_sha256);
    mo_lit(o, "}}}");
    mo_putc(o, (uint8_t)'\n');
    (void)mo_flush(o);
}

static int fin_measure_with(const vdog_publish_job_t *job,
                            const vdog_recovered_publish_job_t *rj,
                            uint32_t *out_len)
{
    fin_out_t out;
    uint64_t total = 0ull;
    int rc;

    if (job == NULL || out_len == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = fin_validate(job, NULL, &total, rj); /* composition-only: no catalog */
    if (rc != VDOG_OK) {
        return rc;
    }
    mo_init(&out, FIN_SINK_MEASURE, NULL, NULL);
    fin_compose(&out, job, total, rj);
    if (out.err != 0) {
        return out.err;
    }
    *out_len = out.total;
    return VDOG_OK;
}

int vdog_manifest_measure(const vdog_publish_job_t *job, uint32_t *out_len)
{
    return fin_measure_with(job, (const vdog_recovered_publish_job_t *)0,
                            out_len);
}

int vdog_manifest_measure_recovered(const vdog_recovered_publish_job_t *rj,
                                    uint32_t *out_len)
{
    vdog_publish_job_t job;

    if (rj == NULL || rj->final == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(&job, 0, sizeof(job));
    job.final = rj->final;
    job.dropped_frames_total = rj->dropped_frames_total;
    return fin_measure_with(&job, rj, out_len);
}
/* ---------------------------------------------------------------------- */
/* On-disk probes (a MISS is a successful probe, never an error)           */

static int fin_stat(vdog_sd_t *sd, const char *path, uint8_t *exists,
                    uint8_t *is_dir, uint64_t *size)
{
    vdog_sd_stat_t st;
    int rc;

    *exists = 0u;
    *is_dir = 0u;
    *size = 0ull;
    memset(&st, 0, sizeof(st));
    rc = vdog_sd_stat(sd, path, &st);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        return VDOG_OK;
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    *exists = st.exists;
    *is_dir = st.is_dir;
    *size = st.size;
    return VDOG_OK;
}

/* ---------------------------------------------------------------------- */
/* Steps 2-3: the two renames, idempotent from any partial state [B6].     */
/* A .part and its final BOTH present is ambiguous and refused CLOSED —
 * a published clip is never overwritten by a re-run.                      */

static int fin_publish_part(vdog_sd_t *sd, const vdog_segment_final_t *f,
                           const char *part_name, const char *final_name,
                           uint64_t expect_bytes, uint8_t *already)
{
    char part[VDOG_SD_PATH_MAX + 1u];
    char fin[VDOG_SD_PATH_MAX + 1u];
    uint8_t pe = 0u, fe = 0u, pd = 0u, fd = 0u;
    uint64_t ps = 0ull, fsz = 0ull;
    int rc;

    *already = 0u;
    if (vdog_segment_final_path(f, part_name, part, sizeof(part)) !=
        VDOG_OK) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (vdog_segment_final_path(f, final_name, fin, sizeof(fin)) != VDOG_OK) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = fin_stat(sd, part, &pe, &pd, &ps);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = fin_stat(sd, fin, &fe, &fd, &fsz);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (pe == 0u) {
        if (fe == 0u) {
            return VDOG_ERR_FIN_STATE; /* nothing to publish at all          */
        }
        if (fd != 0u || fsz != expect_bytes) {
            return VDOG_ERR_FIN_STATE; /* the volume contradicts the record  */
        }
        *already = 1u; /* an earlier attempt finished this rename           */
        return VDOG_OK;
    }
    if (fe != 0u) {
        return VDOG_ERR_FIN_STATE; /* both spellings: refuse, never clobber  */
    }
    if (pd != 0u || ps != expect_bytes) {
        return VDOG_ERR_FIN_STATE; /* the .part contradicts the record       */
    }
    rc = vdog_sd_rename(sd, part, fin);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        return VDOG_ERR_FIN_NO_DIR; /* the clip dir is gone: publish NEVER
                                     * mkdirs [M3] — the writer owns it       */
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = fin_stat(sd, fin, &fe, &fd, &fsz);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (fe == 0u || fd != 0u || fsz != expect_bytes) {
        return VDOG_ERR_FIN_STATE;
    }
    return VDOG_OK;
}

/* ---------------------------------------------------------------------- */
/* Steps 4-5: manifest.tmp then the RENAME that publishes it. The rename
 * is the SINGLE publication point: before it the clip is invisible, after
 * it the manifest is complete and immutable (nothing ever rewrites it).   */

static int fin_verify_manifest(vdog_sd_t *sd, const vdog_publish_job_t *job,
                               uint64_t total, const char *path,
                               uint64_t on_disk,
                               const vdog_recovered_publish_job_t *rj)
{
    fin_out_t out;
    vdog_sd_handle_t h;
    int rc;

    rc = vdog_sd_open_recording(sd, path, 0u, 0u, &h);
    if (rc != VDOG_OK) {
        return rc;
    }
    mo_init(&out, FIN_SINK_VERIFY, sd, &h);
    fin_compose(&out, job, total, rj);
    if (out.err == VDOG_OK) {
        uint8_t c;

        /* the file must END exactly where the canonical bytes end */
        if (mo_next(&out, &c) != 0 && out.err == 0) {
            out.err = VDOG_ERR_FIN_REPUBLISH_MISMATCH; /* extra bytes       */
        }
    }
    /* [R2-8] A re-publication is only "already correct" if the card also
     * CLOSED the file cleanly: a bounded close failure propagates instead
     * of proceeding to journaling on a half-verified file.                 */
    rc = vdog_sd_close(sd, &h);
    if (out.err != VDOG_OK) {
        return out.err; /* the primary verdict wins over teardown noise     */
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    if (out.total != (uint32_t)on_disk) {
        return VDOG_ERR_FIN_REPUBLISH_MISMATCH;
    }
    return VDOG_OK;
}

static int fin_publish_manifest(vdog_sd_t *sd, const vdog_publish_job_t *job,
                                uint64_t total, uint32_t measured,
                                const char *tmp_path, const char *man_path,
                                uint8_t *freshly,
                                const vdog_recovered_publish_job_t *rj)
{
    uint8_t me = 0u, md = 0u, te = 0u, td = 0u;
    uint64_t msz = 0ull, tsz = 0ull;
    vdog_sd_handle_t h;
    fin_out_t out;
    int rc;

    *freshly = 0u;
    rc = fin_stat(sd, man_path, &me, &md, &msz);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (me != 0u) {
        if (md != 0u) {
            return VDOG_ERR_FIN_STATE; /* a DIRECTORY at the manifest name   */
        }
        if (msz != (uint64_t)measured) {
            return VDOG_ERR_FIN_REPUBLISH_MISMATCH; /* wrong length: the
                                                     * bytes cannot match     */
        }
        rc = fin_verify_manifest(sd, job, total, man_path, msz, rj);
        if (rc != VDOG_OK) {
            return rc; /* fail CLOSED: a published manifest is NEVER
                        * rewritten, whatever the caller believes [B6]       */
        }
        (void)vdog_sd_remove(sd, tmp_path); /* a leftover tmp is invisible
                                             * residue; a bounded failure is
                                             * harmless (never re-published) */
        return VDOG_OK;
    }
    /* Absent. [R1-1] A PRE-EXISTING manifest.json.tmp is NEVER trusted. The
     * probe below decides only whether a SWEEP is needed — never whether
     * the bytes may be reused: a same-size corrupt residue from a crash
     * would otherwise be renamed straight into the clip and become the
     * immutable completion record. Any residue is REMOVED (fail CLOSED if
     * the card will not clear it) and the canonical bytes are written
     * fresh, synced and closed, so the file the rename publishes is
     * byte-for-byte the composition THIS call streamed. An exclusive create
     * closes the probe/remove race: an incumbent answers EXISTS and is
     * swept again, and NOTHING is ever written over a file this call did
     * not create.                                                          */
    rc = fin_stat(sd, tmp_path, &te, &td, &tsz);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (te != 0u) {
        rc = vdog_sd_remove(sd, tmp_path);
        if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
            return rc; /* an uncleareable residue: publish NOTHING          */
        }
    }
    rc = vdog_sd_open_recording(sd, tmp_path, 1u, 1u, &h);
    if (rc == VDOG_ERR_SD_EXISTS) { /* raced in since the probe: drop and
                                     * re-create once, never truncate        */
        rc = vdog_sd_remove(sd, tmp_path);
        if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
            return rc;
        }
        rc = vdog_sd_open_recording(sd, tmp_path, 1u, 1u, &h);
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    {
        mo_init(&out, FIN_SINK_WRITE, sd, &h);
        fin_compose(&out, job, total, rj);
        if (out.err == VDOG_OK) {
            out.err = mo_flush(&out);
        }
        if (out.err == VDOG_OK) {
            out.err = vdog_sd_flush(sd, &h); /* synced BEFORE the rename    */
        }
        rc = vdog_sd_close(sd, &h);
        if (out.err == VDOG_OK) {
            out.err = rc;
        }
        if (out.err != VDOG_OK) {
            (void)vdog_sd_remove(sd, tmp_path); /* never leave a half tmp   */
            return out.err;
        }
    }
    rc = fin_stat(sd, tmp_path, &te, &td, &tsz);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (te == 0u || td != 0u || tsz != (uint64_t)measured) {
        return VDOG_ERR_FIN_STATE; /* the bytes we believe we wrote are not
                                    * the bytes the volume has               */
    }
    rc = vdog_sd_rename(sd, tmp_path, man_path);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        return VDOG_ERR_FIN_NO_DIR; /* the clip dir vanished mid-publish
                                     * [M3]: never mkdir here                 */
    }
    if (rc != VDOG_OK) {
        return rc; /* the tmp survives: a whole-job retry finishes the step  */
    }
    *freshly = 1u;
    return VDOG_OK;
}
/* ---------------------------------------------------------------------- */
/* The publication pipeline (§4.1)                                         */

static void fin_fail(vdog_publish_result_t *res, vdog_publish_result_t *out,
                     int step, int rc)
{
    res->failed_step = step;
    res->first_error = rc;
    *out = *res;
}

/* The shared pipeline. rj == NULL is the Stage 1.6 live job; rj != NULL
 * is the Stage 1.7 RECOVERED job: the same seven steps, the SAME code,
 * with only three inputs different — validation mode, the manifest's
 * label source (streamed [H2-2]) and reason pair [B1-4], and the
 * recovered journal append. remove_active==0 defers step 7 to the
 * caller: salvage re-verifies the whole published clip on its own clock
 * and removes active.json as its LAST act (the recovered clip is not
 "discharged" until that re-read passes).                                   */
static int fin_publish(vdog_sd_t *sd, vdog_catalog_t *cat,
                       const vdog_publish_job_t *job,
                       const vdog_recovered_publish_job_t *rj,
                       uint8_t remove_active, vdog_publish_result_t *out)
{
    vdog_publish_result_t res;
    const vdog_segment_final_t *f;
    uint64_t total = 0ull, dsz = 0ull;
    uint32_t measured = 0u;
    uint8_t already = 0u, freshly = 0u, de = 0u, dd = 0u;
    char dir[VDOG_SD_PATH_MAX + 1u];
    char tmp[VDOG_SD_PATH_MAX + 1u];
    char man[VDOG_SD_PATH_MAX + 1u];
    char act[VDOG_SD_PATH_MAX + 1u];
    int rc;

    if (out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(&res, 0, sizeof(res));
    *out = res;
    if (sd == NULL || cat == NULL || cat->sd != sd) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = fin_validate(job, cat, &total, rj);
    if (rc != VDOG_OK) {
        fin_fail(&res, out, VDOG_PUB_AT_VALIDATE, rc);
        return rc;
    }
    f = job->final;
    if (vdog_sd_state(sd) != VDOG_SD_QUALIFIED) {
        fin_fail(&res, out, VDOG_PUB_AT_VALIDATE, VDOG_ERR_SD_NOT_QUALIFIED);
        return VDOG_ERR_SD_NOT_QUALIFIED;
    }
    memcpy(dir, f->clip_dir, strlen(f->clip_dir) + 1u);
    /* Pre-flight [M3][M5]: the clip directory must ALREADY exist (the
     * writer created it) — publish NEVER creates a directory — and the
     * manifest must fit the frozen ceiling, measured with ZERO bytes
     * written before anything mutates.                                     */
    rc = fin_stat(sd, dir, &de, &dd, &dsz);
    if (rc != VDOG_OK) {
        fin_fail(&res, out, VDOG_PUB_AT_VALIDATE, rc);
        return rc;
    }
    if (de == 0u || dd == 0u) {
        fin_fail(&res, out, VDOG_PUB_AT_VALIDATE, VDOG_ERR_FIN_NO_DIR);
        return VDOG_ERR_FIN_NO_DIR;
    }
    rc = fin_measure_with(job, rj, &measured);
    if (rc != VDOG_OK) {
        fin_fail(&res, out, VDOG_PUB_AT_VALIDATE, rc);
        return rc;
    }
    if (measured == 0u || measured > FIN_MANIFEST_MAX) {
        fin_fail(&res, out, VDOG_PUB_AT_VALIDATE, VDOG_ERR_FIN_PRECHECK);
        return VDOG_ERR_FIN_PRECHECK;
    }
    /* Step 2: video.mjpg.part -> video.mjpg                                 */
    rc = fin_publish_part(sd, f, VDOG_PUB_PAYLOAD_PART, VDOG_PUB_PAYLOAD_NAME,
                          f->payload_bytes, &already);
    if (rc != VDOG_OK) {
        fin_fail(&res, out, VDOG_PUB_AT_RENAME_PAYLOAD, rc);
        return rc;
    }
    res.steps |= VDOG_PUB_STEP_RENAME_PAYLOAD;
    /* Step 3: frames.jsonl.part -> frames.jsonl                             */
    rc = fin_publish_part(sd, f, VDOG_PUB_INDEX_PART, VDOG_PUB_INDEX_NAME,
                          f->index_bytes, &already);
    if (rc != VDOG_OK) {
        fin_fail(&res, out, VDOG_PUB_AT_RENAME_INDEX, rc);
        return rc;
    }
    res.steps |= VDOG_PUB_STEP_RENAME_INDEX;
    /* Steps 4-5: manifest.tmp then the publication rename.                  */
    if (vdog_segment_final_path(f, VDOG_PUB_MANIFEST_TMP, tmp, sizeof(tmp)) !=
        VDOG_OK ||
        vdog_segment_final_path(f, VDOG_PUB_MANIFEST_NAME, man,
                                sizeof(man)) != VDOG_OK ||
        vdog_segment_final_path(f, VDOG_PUB_ACTIVE_NAME, act, sizeof(act)) !=
            VDOG_OK) {
        fin_fail(&res, out, VDOG_PUB_AT_TMP, VDOG_ERR_INVALID_ARG);
        return VDOG_ERR_INVALID_ARG;
    }
    rc = fin_publish_manifest(sd, job, total, measured, tmp, man, &freshly,
                              rj);
    if (rc != VDOG_OK) {
        fin_fail(&res, out, VDOG_PUB_AT_TMP, rc);
        return rc;
    }
    res.steps |= VDOG_PUB_STEP_TMP_WRITTEN | VDOG_PUB_STEP_MANIFEST_PUBLISHED;
    if (freshly != 0u) {
        cat->metrics.publishes++;
    }
    /* A re-publication is counted ONCE, where it is actually absorbed:
     * the journal's clip-line dedupe — never twice
     * for the same whole-job retry.                                        */
    /* Step 6: journal the clip AFTER publication, BEFORE the active.json
     * removal — one repair axis per crash (§5.3). A failure here is
     * retry-safe: the append dedupes and pending counts the gap.           */
    if (rj != NULL) {
        rc = vdog_catalog_append_recovered(sd, cat, f, total);
    } else {
        rc = vdog_catalog_append(sd, cat, f, total);
    }
    if (rc != VDOG_OK) {
        cat->metrics.journal_pending++;
        fin_fail(&res, out, VDOG_PUB_AT_CATALOG, rc);
        return rc;
    }
    res.steps |= VDOG_PUB_STEP_CATALOG_APPENDED;
    if (remove_active == 0u) {
        /* [S1.7] recovered job: step 7 belongs to salvage (re-verify
         * FIRST, then remove). The clip is published + journaled.          */
        res.completed = 1u;
        *out = res;
        return VDOG_OK;
    }
    /* Step 7: remove active.json — the LAST on-disk act.                    */
    rc = vdog_sd_remove(sd, act);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        rc = VDOG_OK; /* already gone: an idempotent re-run                 */
    }
    if (rc != VDOG_OK) {
        if (vdog_sd_state(sd) == VDOG_SD_QUALIFIED) {
            /* [Q2] The clip IS published and complete: a stale active.json
             * is a diagnostic, never a reason to re-run the queue entry.   */
            res.active_remove_err = rc;
            cat->metrics.stale_active_count++;
            res.completed = 1u;
            res.failed_step = VDOG_PUB_NONE;
            res.first_error = VDOG_OK;
            *out = res;
            return VDOG_OK;
        }
        fin_fail(&res, out, VDOG_PUB_AT_REMOVE_ACTIVE, rc);
        return rc; /* the session went un-QUALIFIED: fatal, entry retained  */
    }
    res.steps |= VDOG_PUB_STEP_REMOVE_ACTIVE;
    res.completed = 1u;
    *out = res;
    return VDOG_OK;
}

int vdog_publish_clip(vdog_sd_t *sd, vdog_catalog_t *cat,
                      const vdog_publish_job_t *job,
                      vdog_publish_result_t *out)
{
    /* [B1-2] the LIVE entry: rj NULL — fin_validate keeps refusing any
     * recovered / RECOVERY record, so this path's behavior is
     * byte-identical to Stage 1.6.                                          */
    return fin_publish(sd, cat, job, (const vdog_recovered_publish_job_t *)0,
                       1u, out);
}

int vdog_publish_recovered_clip(vdog_sd_t *sd, vdog_catalog_t *cat,
                                const vdog_recovered_publish_job_t *job,
                                vdog_publish_result_t *out)
{
    vdog_publish_job_t job_live;

    /* [B1-3] the ONLY producer of "recovered":true manifests: the SAME
     * fin_publish, validation + reason pair + streamed labels switched by
     * rj; step 7 (active.json removal) deferred to salvage.                */
    if (job == NULL || job->final == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(&job_live, 0, sizeof(job_live));
    job_live.final = job->final;
    job_live.dropped_frames_total = job->dropped_frames_total;
    return fin_publish(sd, cat, &job_live, job, 0u, out);
}

/* ---------------------------------------------------------------------- */
/* Incremental handoff drain (§6.1): whole records, bounded retries, no
 * queue growth, nothing ever half-consumed.                                */

int vdog_catalog_drain(vdog_segment_t *w, vdog_sd_t *sd,
                       vdog_catalog_t *cat,
                       const char *firmware_version,
                       const char *hardware_revision,
                       uint64_t capture_drops,
                       uint32_t max_records,
                       uint32_t max_retries)
{
    vdog_publish_result_t res;
    uint32_t done;

    if (w == NULL || sd == NULL || cat == NULL || cat->sd != sd ||
        max_records == 0u || max_retries > 16u) {
        return VDOG_ERR_INVALID_ARG;
    }
    for (done = 0u; done < max_records; ++done) {
        vdog_segment_final_t f;
        vdog_publish_job_t job;
        int rc = VDOG_OK;
        uint32_t attempt;

        memset(&f, 0, sizeof(f));
        rc = vdog_segment_finalized(w, &f);
        if (rc == VDOG_ERR_SEG_STATE) {
            return VDOG_OK; /* the queue is empty: fully drained            */
        }
        if (rc != VDOG_OK) {
            return rc;
        }
        memset(&job, 0, sizeof(job));
        job.final = &f;
        job.firmware_version = firmware_version;
        job.hardware_revision = hardware_revision;
        /* [R1-7] The merged drop total is SNAPSHOTED per clip_id for the
         * life of the queue entry. A live capture-drop counter that moves
         * between drain passes must not be able to change the canonical
         * manifest bytes of a clip whose steps 4-5 already published —
         * otherwise the byte comparison rejects its OWN record and the
         * entry strands forever. The snapshot clears when the record is
         * consumed, or when the queue head moves on without it.            */
        if (cat->have_drops != 0u && strcmp(cat->drain_id, f.clip_id) != 0) {
            cat->have_drops = 0u; /* abandoned: recompute honestly          */
        }
        if (cat->have_drops == 0u) {
            /* [R2-6] The sum is bounded ONLY when it is first formed. On a
             * retry after a bounded step-6 failure the latched snapshot is
             * the answer — a live counter that has since climbed past UINT53
             * with this clip's own drops must not reject a drain that can
             * still journal the record whose bytes are already decided.   */
            if (capture_drops > FIN_UINT53 - f.dropped_frames) {
                return VDOG_ERR_INVALID_ARG; /* the sum would not be JSON-safe */
            }
            memcpy(cat->drain_id, f.clip_id, sizeof(cat->drain_id));
            cat->drain_drops = f.dropped_frames + capture_drops;
            cat->have_drops = 1u;
        }
        job.dropped_frames_total = cat->drain_drops;
        for (attempt = 0u; attempt <= max_retries; ++attempt) {
            /* [Q8] The card leaving QUALIFIED aborts the WHOLE drain at
             * once: a retry against a dead card can only lie.              */
            if (vdog_sd_state(sd) != VDOG_SD_QUALIFIED) {
                return VDOG_ERR_SD_NOT_QUALIFIED;
            }
            rc = vdog_publish_clip(sd, cat, &job, &res);
            if (rc == VDOG_OK) {
                break;
            }
            if (vdog_sd_state(sd) != VDOG_SD_QUALIFIED) {
                return rc;
            }
        }
        if (rc != VDOG_OK) {
            return rc; /* RETAINED on the queue: the §5.1 shape Stage 1.7
                        * harvests, never silently dropped                   */
        }
        vdog_segment_finalized_consume(w); /* ONLY after the WHOLE record
                                            * is published [§6.1]            */
        cat->have_drops = 0u; /* [R1-7] entry consumed: snapshot released   */
        cat->drain_id[0] = '\0';
    }
    return VDOG_OK; /* the caller's budget is spent; the queue is unchanged */
}
