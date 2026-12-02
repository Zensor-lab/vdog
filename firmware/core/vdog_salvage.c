/* vdog portable core — Stage 1.7 boot salvage implementation.
 * See vdog_salvage.h for the contract; docs/plans/1.7-assignment.md v2
 * §4-§6 for the rulings (B1-B4, H1-H3, M1-M3, L1, Q1-Q10).
 *
 * O(1) RAM by construction: every media byte is verified THROUGH a
 * 512-byte window (never buffered), the two files of a clip are walked
 * INTERLEAVED (index line i declares exactly the next payload slice, so
 * both handles stream forward in lockstep — no seeks, no frame tables),
 * and the MJPEG grammar machine is a streaming automaton. */

#include "vdog_salvage.h"

#include <string.h>

#include "vdog_finalizer.h"
#include "vdog_hash.h"
#include "vdog_segment.h"

#define SAL_WIN 512u /* the verification window (== FIN_CHUNK)            */
#define SAL_LIST_MAX 12u /* file names remembered per candidate dir       */
#define SAL_REBUILD_PASSES_MAX 64u
#define SAL_BUILD_PER_PASS 16u /* selection width per rebuild pass [B2]    */
#define SAL_DEFAULT_CANDIDATES 16u

/* ---------------------------------------------------------------------- */
/* Small pure helpers                                                      */

static int sal_ieq(const char *a, const char *b)
{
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

static int sal_is_hex_lower(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

/* ---------------------------------------------------------------------- */
/* Pass context. One boot-time pass, single instance; the busy latch makes
 * a re-entrant call impossible (it would walk half-mutated state).        */

typedef struct {
    char name[VDOG_SD_NAME_MAX];
    uint8_t is_dir;
} sal_ent_t;

typedef struct {
    vdog_sd_t *sd;
    vdog_catalog_t *cat;
    const vdog_salvage_cfg_t *cfg;
    vdog_salvage_report_t *rep;
    uint64_t budget_left;
    uint8_t dry_run;
} sal_t;

static uint8_t g_salv_busy;


/* ---- card helpers (every one tolerates the idempotent answer) ---------- */

static int sal_stat(vdog_sd_t *sd, const char *path, uint8_t *exists,
                    uint8_t *is_dir, uint64_t *size)
{
    vdog_sd_stat_t st;
    int rc;

    memset(&st, 0, sizeof(st));
    rc = vdog_sd_stat(sd, path, &st);
    if (rc == VDOG_ERR_SD_NOT_FOUND) {
        st.exists = 0u;
        st.is_dir = 0u;
        st.size = 0ull;
        rc = VDOG_OK;
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    if (exists != NULL) {
        *exists = st.exists;
    }
    if (is_dir != NULL) {
        *is_dir = st.is_dir;
    }
    if (size != NULL) {
        *size = st.size;
    }
    return VDOG_OK;
}

static int sal_mkdir_ok(vdog_sd_t *sd, const char *path)
{
    const int rc = vdog_sd_mkdir(sd, path);

    return (rc == VDOG_OK || rc == VDOG_ERR_SD_EXISTS) ? VDOG_OK : rc;
}

static int sal_remove_ok(vdog_sd_t *sd, const char *path)
{
    const int rc = vdog_sd_remove(sd, path);

    return (rc == VDOG_OK || rc == VDOG_ERR_SD_NOT_FOUND) ? VDOG_OK : rc;
}

/* List one directory. The enumeration CLOSES before any mutation (the sd
 * open-dir ledger otherwise refuses rename/remove under it, [H6]). Names
 * beyond cap are counted, never remembered. */
static int sal_list(vdog_sd_t *sd, const char *path, sal_ent_t *ents,
                    uint32_t cap, uint32_t *n_out, uint32_t *total_out)
{
    vdog_sd_dir_t d;
    uint32_t n = 0u;
    uint32_t total = 0u;
    int rc;

    *n_out = 0u;
    *total_out = 0u;
    memset(&d, 0, sizeof(d));
    rc = vdog_sd_dir_open(sd, path, &d);
    if (rc == VDOG_ERR_SD_NO_ENTRY || rc == VDOG_ERR_SD_NOT_FOUND) {
        return VDOG_OK; /* no such dir / no enumeration face: empty answer  */
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    for (;;) {
        vdog_sd_dirent_t de;
        uint8_t found = 0u;

        memset(&de, 0, sizeof(de));
        rc = vdog_sd_dir_read(sd, &d, &de, &found);
        if (rc != VDOG_OK) {
            (void)vdog_sd_dir_close(sd, &d);
            return rc;
        }
        if (found == 0u) {
            break;
        }
        if (de.overlong != 0u || de.name[0] == '\0' ||
            strcmp(de.name, ".") == 0 || strcmp(de.name, "..") == 0) {
            continue; /* the sd core already counted overlong names          */
        }
        ++total;
        if (n < cap) {
            (void)memcpy(ents[n].name, de.name, sizeof(ents[n].name));
            ents[n].is_dir = de.is_dir;
            ++n;
        }
    }
    rc = vdog_sd_dir_close(sd, &d);
    if (rc != VDOG_OK) {
        return rc;
    }
    *n_out = n;
    *total_out = total;
    return VDOG_OK;
}

static int sal_pick(const sal_ent_t *ents, uint32_t n, const char *name)
{
    uint32_t i;

    for (i = 0u; i < n; ++i) {
        if (sal_ieq(ents[i].name, name)) {
            return (int)i;
        }
    }
    return -1;
}

/* ---- the O(1)-RAM windowed reader: budget-metered, optional SHA tap,
 * one-byte pushback so a terminator is never lost ---------------------- */

typedef struct {
    sal_t *S;
    vdog_sd_handle_t h;
    uint8_t opened;
    uint8_t buf[SAL_WIN];
    uint32_t pos;
    uint32_t n;
    uint8_t has_push;
    uint8_t push_c;
    uint64_t delivered; /* fresh bytes handed out (== file bytes consumed)   */
    vdog_sha256_t *sha; /* every FRESH byte delivered by get feeds this     */
} sal_rd_t;

static int sal_rd_open(sal_rd_t *r, sal_t *S, const char *path,
                       vdog_sha256_t *sha)
{
    int rc;

    memset(r, 0, sizeof(*r));
    r->S = S;
    r->sha = sha;
    rc = vdog_sd_open_recording(S->sd, path, 0u, 0u, &r->h);
    if (rc != VDOG_OK) {
        return rc;
    }
    r->opened = 1u;
    return VDOG_OK;
}

static void sal_rd_close(sal_rd_t *r)
{
    if (r->opened != 0u) {
        (void)vdog_sd_close(r->S->sd, &r->h);
    }
}

/* One delivered byte; *ok == 0 is clean EOF. Pushed bytes do NOT re-enter
 * the SHA tap (already hashed on first delivery). */
static int sal_rd_get(sal_rd_t *r, uint8_t *c, uint8_t *ok)
{
    int rc;

    *ok = 0u;
    if (r->has_push != 0u) {
        r->has_push = 0u;
        *c = r->push_c;
        *ok = 1u;
        return VDOG_OK;
    }
    if (r->pos >= r->n) {
        uint32_t got = 0u;
        uint32_t want = SAL_WIN;

        if ((uint64_t)want > r->S->budget_left) {
            want = (uint32_t)r->S->budget_left; /* never charge past zero    */
        }
        if (want == 0u) {
            return VDOG_ERR_SALVAGE_BUDGET;
        }
        rc = vdog_sd_read(r->S->sd, &r->h, r->buf, want, &got);
        if (rc != VDOG_OK) {
            return rc;
        }
        r->pos = 0u;
        r->n = got;
        r->S->budget_left -= (uint64_t)got;
        if (got == 0u) {
            return VDOG_OK; /* EOF */
        }
    }
    *c = r->buf[r->pos++];
    ++r->delivered;
    if (r->sha != NULL) {
        rc = vdog_sha256_update(r->sha, c, 1u);
        if (rc != VDOG_OK) {
            return rc;
        }
    }
    *ok = 1u;
    return VDOG_OK;
}

static void sal_rd_unget(sal_rd_t *r, uint8_t c)
{
    r->has_push = 1u;
    r->push_c = c;
}

static int sal_rd_lit(sal_rd_t *r, const char *lit, uint8_t *ok)
{
    while (*lit != '\0') {
        uint8_t c;
        int rc = sal_rd_get(r, &c, ok);

        if (rc != VDOG_OK) {
            return rc;
        }
        if (*ok == 0u || c != (uint8_t)*lit) {
            *ok = 0u;
            return VDOG_OK;
        }
        ++lit;
    }
    return VDOG_OK;
}

/* Canonical unsigned decimal: '0' alone or [1-9][0-9]*; the terminator is
 * pushed back, never swallowed. */
static int sal_rd_u64(sal_rd_t *r, uint64_t *val, uint8_t *ok)
{
    uint8_t c;
    uint64_t v = 0ull;
    int rc = sal_rd_get(r, &c, ok);

    *val = 0ull;
    if (rc != VDOG_OK || *ok == 0u) {
        return rc;
    }
    if (c == (uint8_t)'0') {
        return VDOG_OK; /* single '0': whatever follows must be a terminator  */
    }
    if (c < (uint8_t)'1' || c > (uint8_t)'9') {
        *ok = 0u;
        return VDOG_OK;
    }
    for (;;) {
        if (v > (UINT64_MAX - (uint64_t)(c - '0')) / 10ull) {
            *ok = 0u; /* overflow: not a writer number                        */
            return VDOG_OK;
        }
        v = v * 10ull + (uint64_t)(c - '0');
        rc = sal_rd_get(r, &c, ok);
        if (rc != VDOG_OK) {
            return rc;
        }
        if (*ok == 0u) {
            *ok = 0u; /* digits ran into EOF: torn                             */
            return VDOG_OK;
        }
        if (c < (uint8_t)'0' || c > (uint8_t)'9') {
            sal_rd_unget(r, c);
            break;
        }
    }
    *val = v;
    return VDOG_OK;
}

/* ---------------------------------------------------------------------- */
/* The MJPEG grammar machine over one frame slice (T.81): SOI, at least
 * one SOF, one SOS, then entropy data where FF is FF00-stuffed and the
 * slice ENDS at FFD9 — restart markers or any trailing byte refuse.      */

typedef struct {
    uint8_t stage; /* 0 need FF, 1 need D8, 2/3 markers, 4 entropy,
                    * 5 saw FFD9 (must be the end)                          */
    uint8_t prev_ff;
    uint8_t bad;
    uint8_t hdr_bad;  /* the refusal happened BEFORE the scan started: that
                       * is a SOI/marker fault (-122), not a data fault (-123) */
} sal_jpg_t;

static void sal_jpg_init(sal_jpg_t *j)
{
    memset(j, 0, sizeof(*j));
}

static void sal_jpg_feed(sal_jpg_t *j, const uint8_t *p, uint32_t n)
{
    uint32_t i;

    for (i = 0u; i < n && j->bad == 0u; ++i) {
        const uint8_t c = p[i];

        j->hdr_bad = (j->stage <= 3u) ? 1u : 0u;
        switch (j->stage) {
        case 0u: /* need the leading FF */
            j->bad = (c == (uint8_t)0xFF) ? 0u : 1u;
            if (c == (uint8_t)0xFF) {
                j->stage = 1u;
            }
            break;
        case 1u: /* need D8 (SOI) */
            if (c != (uint8_t)0xD8) {
                j->bad = 1u;
            } else {
                j->stage = 2u;
            }
            break;
        case 2u: /* segment markers before SOS */
        case 3u: /* ... with an SOF already seen */
            if (j->prev_ff != 0u) {
                j->prev_ff = 0u;
                if (c == (uint8_t)0xDA) {
                    j->stage = 4u;
                } else if (c >= (uint8_t)0xC0 && c <= (uint8_t)0xCF &&
                           c != (uint8_t)0xC4 && c != (uint8_t)0xC8 &&
                           c != (uint8_t)0xCC) {
                    j->stage = 3u; /* SOF (baseline/extended/progressive)    */
                } else if (c == (uint8_t)0xD9) {
                    j->bad = 1u; /* EOI before any scan: empty frame          */
                }
                /* 0x00/0x01/D0-D8/DB/DC/DD/FE/other: filler, skipped        */
            } else {
                j->prev_ff = (c == (uint8_t)0xFF) ? 1u : 0u;
            }
            break;
        default: /* stages 4/5: entropy data until the packed FFD9 */
            if (j->prev_ff != 0u) {
                j->prev_ff = 0u;
                if (j->stage == 5u) {
                    j->bad = 1u; /* any marker after EOI is trailing junk     */
                } else if (c == (uint8_t)0x00) {
                    /* stuffed FF (T.81 §B.1.1.3): plain data byte            */
                } else if (c == (uint8_t)0xD9) {
                    j->stage = 5u; /* the ONLY legal marker after SOS         */
                } else {
                    j->bad = 1u; /* RSTn / second SOS / anything else         */
                }
            } else {
                j->prev_ff = (c == (uint8_t)0xFF) ? 1u : 0u;
            }
            break;
        }
    }
}

static int sal_jpg_done(const sal_jpg_t *j)
{
    return (j->stage == 5u && j->bad == 0u && j->prev_ff == 0u) ? 1 : 0;
}

/* ---------------------------------------------------------------------- */
/* The pair verifier: index chain + per-slice CRC32 + streaming SHA-256
 * + the MJPEG grammar, all in ONE interleaved forward pass [Q5]. The
 * index reader hashes every byte it delivers; the payload reader is
 * hashed slice-by-slice (its bytes never go through the byte pump).     */

typedef struct {
    uint8_t ok;
    uint64_t payload_bytes;
    uint64_t index_bytes;
    uint64_t frame_count;
    uint64_t last_t_us;
    char payload_sha[VDOG_SHA256_HEX_CHARS + 1u];
    char index_sha[VDOG_SHA256_HEX_CHARS + 1u];
} sal_ver_t;

/* Bounded scratch [H1-1]: a recovery pass is ONE sequential walk, so the
 * bulky records exist exactly ONCE. Nothing is trusted from an earlier
 * position in the walk — a candidate is proven, and then published from a
 * FRESH read of its own card bytes (B3 requires that re-derivation anyway),
 * so no per-candidate copy of a 1.8 KB final can ever be needed.           */
static vdog_active_info_t g_active;   /* the active record just read        */
static vdog_manifest_facts_t g_facts; /* the manifest just probed           */
static vdog_segment_final_t g_final;  /* the record being emitted           */

/* What the walk must remember per candidate to finish the job later: the
 * names that carried the proven bytes, the claims each trusted source made,
 * and the digests the verification established (the recovery manifest has to
 * carry them, and they are the evidence the operator is told). Nothing else
 * survives the walk — a later phase re-reads what it needs [B3].           */
typedef struct {
    char payload_sha256[65]; /* the digests verification established        */
    char index_sha256[65];
    uint64_t order_active;   /* the active record's claim (0 = none)        */
    uint64_t order_manifest; /* the trusted manifest's claim (0 = none)     */
    uint64_t last_t_us;      /* proven from the verified index              */
    /* WHICH frozen media spelling carried the proven bytes. The names are
     * the four frozen spellings the walk matched by name, so two bits say
     * everything a 24-byte copy would have said.                            */
    uint8_t shape;           /* SAL_SHAPE_* (NONE until verified)           */
} sal_side_t;

#define SAL_SHAPE_NONE   0u
#define SAL_SHAPE_PARTS  1u /* video.mjpg.part + frames.jsonl.part          */
#define SAL_SHAPE_FINALS 2u /* video.mjpg + frames.jsonl (no active record) */
static sal_side_t g_side[VDOG_SALVAGE_CANDIDATE_MAX];
static uint8_t g_known[VDOG_SALVAGE_CANDIDATE_MAX];
/* 1 = the dir is an already-published clip collected only so a ground-truth
 * rebuild can re-emit its row: it gets NO disposition and costs no media.  */
static uint8_t g_inert[VDOG_SALVAGE_CANDIDATE_MAX];
static sal_ent_t g_ents[VDOG_SALVAGE_CANDIDATE_MAX];


/* Consume exactly n payload bytes through the window: CRC32 + SHA-256 +
 * the grammar machine each see every byte exactly once. */
static int sal_rd_slice(sal_rd_t *r, uint64_t n, vdog_crc32_t *crc,
                        vdog_sha256_t *sha, sal_jpg_t *jpg)
{
    while (n != 0ull) {
        uint32_t take;
        int rc;

        if (r->has_push != 0u) {
            const uint8_t c = r->push_c;

            r->has_push = 0u;
            vdog_crc32_feed(crc, &c, 1u);
            rc = vdog_sha256_update(sha, &c, 1u);
            if (rc != VDOG_OK) {
                return rc;
            }
            sal_jpg_feed(jpg, &c, 1u);
            --n;
            continue;
        }
        if (r->pos >= r->n) {
            uint32_t got = 0u;
            uint32_t want = SAL_WIN;

            if ((uint64_t)want > r->S->budget_left) {
                want = (uint32_t)r->S->budget_left; /* never charge past zero */
            }
            if (want == 0u) {
                return VDOG_ERR_SALVAGE_BUDGET;
            }
            rc = vdog_sd_read(r->S->sd, &r->h, r->buf, want, &got);
            if (rc != VDOG_OK) {
                return rc;
            }
            r->pos = 0u;
            r->n = got;
            r->S->budget_left -= (uint64_t)got;
            if (got == 0u) {
                return VDOG_ERR_SALVAGE_FRAME; /* unexpected EOF              */
            }
        }
        take = r->n - r->pos;
        if ((uint64_t)take > n) {
            take = (uint32_t)n;
        }
        vdog_crc32_feed(crc, r->buf + r->pos, take);
        rc = vdog_sha256_update(sha, r->buf + r->pos, take);
        if (rc != VDOG_OK) {
            return rc;
        }
        sal_jpg_feed(jpg, r->buf + r->pos, take);
        r->pos += take;
        n -= (uint64_t)take;
    }
    return VDOG_OK;
}

/* Fail on ANY leftover byte (pushed or unread): clean EOF means nothing
 * at all remains. */
static int sal_rd_require_eof(sal_rd_t *r)
{
    uint8_t c;
    uint8_t ok;
    int rc;

    if (r->has_push != 0u) {
        return VDOG_ERR_SALVAGE_FRAME;
    }
    rc = sal_rd_get(r, &c, &ok);
    if (rc != VDOG_OK) {
        return rc;
    }
    return (ok == 0u) ? VDOG_OK : VDOG_ERR_SALVAGE_FRAME;
}

#define SAL_LIT(lit)                                                            \
    do {                                                                        \
        rc = sal_rd_lit(&idx, (lit), &ok);                                      \
        if (rc != VDOG_OK) {                                                    \
            goto out;                                                           \
        }                                                                       \
        if (ok == 0u) {                                                         \
            rc = VDOG_ERR_SALVAGE_INDEX;                                        \
            goto out;                                                           \
        }                                                                       \
    } while (0)

#define SAL_NUM(dst)                                                            \
    do {                                                                        \
        rc = sal_rd_u64(&idx, &(dst), &ok);                                     \
        if (rc != VDOG_OK) {                                                    \
            goto out;                                                           \
        }                                                                       \
        if (ok == 0u) {                                                         \
            rc = VDOG_ERR_SALVAGE_INDEX;                                        \
            goto out;                                                           \
        }                                                                       \
    } while (0)

/* Verify <pay_path> against <idx_path> exactly as media-format.md §2/§3
 * pin them (seq==position, offset==running sum, first t_us==0, strict
 * increase, crc32 over the declared slice). VDOG_OK + ver->ok==1 means
 * PROVEN; VDOG_OK + ok==0 is a verdict, any other rc is the primary
 * card/budget error. */
static int sal_verify_pair(sal_t *S, const char *pay_path,
                           const char *idx_path, sal_ver_t *ver)
{
    sal_rd_t pay;
    sal_rd_t idx;
    vdog_crc32_t crc;
    vdog_sha256_t psha;
    vdog_sha256_t isha;
    uint64_t consumed = 0ull;
    uint64_t frames = 0ull;
    uint64_t prev_t = 0ull;
    uint8_t ok;
    int rc;

    memset(ver, 0, sizeof(*ver));
    memset(&pay, 0, sizeof(pay));
    memset(&idx, 0, sizeof(idx));
    vdog_sha256_init(&isha);
    vdog_sha256_init(&psha);
    rc = sal_rd_open(&idx, S, idx_path, &isha); /* every line byte hashed   */
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = sal_rd_open(&pay, S, pay_path, NULL); /* hashed slice-by-slice      */
    if (rc != VDOG_OK) {
        sal_rd_close(&idx);
        return rc;
    }
    for (;;) {
        uint64_t seq = 0ull;
        uint64_t off = 0ull;
        uint64_t size = 0ull;
        uint64_t t_us = 0ull;
        uint32_t want_crc = 0u;
        uint32_t k;
        sal_jpg_t jpg;

        /* clean stop is EOF exactly at a line head; any other first byte
         * (including a pushed-back terminator) is corruption                */
        if (idx.has_push != 0u) {
            rc = VDOG_ERR_SALVAGE_INDEX;
            goto out;
        }
        {
            uint8_t c;

            rc = sal_rd_get(&idx, &c, &ok);
            if (rc != VDOG_OK) {
                goto out;
            }
            if (ok == 0u) {
                break; /* clean EOF between lines                             */
            }
            if (c != (uint8_t)'{') {
                rc = VDOG_ERR_SALVAGE_INDEX;
                goto out;
            }
        }
        SAL_LIT("\"v\":1,\"seq\":");
        SAL_NUM(seq);
        SAL_LIT(",\"offset\":");
        SAL_NUM(off);
        SAL_LIT(",\"size\":");
        SAL_NUM(size);
        SAL_LIT(",\"t_us\":");
        SAL_NUM(t_us);
        SAL_LIT(",\"crc32\":\"");
        for (k = 0u; k < 8u; ++k) {
            uint8_t c;
            uint32_t d;

            rc = sal_rd_get(&idx, &c, &ok);
            if (rc != VDOG_OK) {
                goto out;
            }
            if (ok == 0u || !sal_is_hex_lower((char)c)) {
                rc = VDOG_ERR_SALVAGE_INDEX;
                goto out;
            }
            d = (c >= (uint8_t)'a') ? (uint32_t)(c - (uint8_t)'a' + 10u)
                                    : (uint32_t)(c - (uint8_t)'0');
            want_crc = (want_crc << 4) | d;
        }
        SAL_LIT("\"}\n");
        /* chain + bounds (the frozen media_validate rules) */
        if (seq != frames || off != consumed || size < 12ull ||
            size > VDOG_SEG_PAYLOAD_MAX) {
            rc = VDOG_ERR_SALVAGE_INDEX;
            goto out;
        }
        if (frames == 0ull) {
            if (t_us != 0ull) {
                rc = VDOG_ERR_SALVAGE_INDEX;
                goto out;
            }
        } else if (t_us <= prev_t || t_us >= VDOG_SEG_DURATION_HARD_MAX) {
            rc = VDOG_ERR_SALVAGE_INDEX;
            goto out;
        }
        if (frames >= (uint64_t)VDOG_SEG_FRAMES_MAX) {
            rc = VDOG_ERR_SALVAGE_INDEX; /* a 3601st line: over the cap       */
            goto out;
        }
        prev_t = t_us;
        /* interleaved slice: CRC + SHA + grammar over exactly this slice   */
        vdog_crc32_init(&crc);
        sal_jpg_init(&jpg);
        rc = sal_rd_slice(&pay, size, &crc, &psha, &jpg);
        if (rc != VDOG_OK) {
            goto out;
        }
        /* Grammar FIRST: a broken SOI/marker also breaks the slice CRC, and
         * the operator needs the reason that says WHERE it broke — a header
         * fault is a different story from a corrupted scan.                 */
        if (jpg.bad != 0u) {
            rc = (jpg.hdr_bad != 0u) ? VDOG_ERR_SALVAGE_BAD_HEADER
                                     : VDOG_ERR_SALVAGE_FRAME;
            goto out;
        }
        if (sal_jpg_done(&jpg) == 0) {
            rc = VDOG_ERR_SALVAGE_FRAME; /* no EOI, or junk after it          */
            goto out;
        }
        if (vdog_crc32_finish(&crc) != want_crc) {
            rc = VDOG_ERR_SALVAGE_FRAME;
            goto out;
        }
        consumed += size;
        ++frames;
    }
    /* payload must end EXACTLY where the index stopped */
    rc = sal_rd_require_eof(&pay);
    if (rc != VDOG_OK) {
        goto out;
    }
    /* the index must have stopped at EOF with nothing pushed */
    rc = sal_rd_require_eof(&idx);
    if (rc != VDOG_OK) {
        rc = VDOG_ERR_SALVAGE_INDEX;
        goto out;
    }
    if (frames == 0ull) {
        rc = VDOG_ERR_SALVAGE_INDEX; /* an empty clip is never recoverable    */
        goto out;
    }
    {
        uint8_t d32[32];

        rc = vdog_sha256_finish(&psha, d32);
        if (rc != VDOG_OK) {
            goto out;
        }
        rc = vdog_sha256_to_hex(d32, ver->payload_sha);
        if (rc != VDOG_OK) {
            goto out;
        }
        rc = vdog_sha256_finish(&isha, d32);
        if (rc != VDOG_OK) {
            goto out;
        }
        rc = vdog_sha256_to_hex(d32, ver->index_sha);
        if (rc != VDOG_OK) {
            goto out;
        }
    }
    ver->payload_bytes = consumed;
    ver->index_bytes = idx.delivered; /* every index byte the parser saw      */
    ver->frame_count = frames;
    ver->last_t_us = prev_t;
    ver->ok = 1u;
out:
    sal_rd_close(&pay);
    sal_rd_close(&idx);
    return rc;
}
#undef SAL_LIT
#undef SAL_NUM

/* ---------------------------------------------------------------------- */
/* Classification (phase P1/P2)                                            */

static void sal_fail(sal_t *S, int rc)
{
    if (S->rep->first_error == VDOG_OK) {
        S->rep->first_error = rc;
    }
}

/* One candidate: list the dir, validate the active record, probe the
 * manifest, and (ONLY when writer debris is present) run the pair
 * verification. Zero media bytes are ever opened for an already-published
 * clip — that is the healthy-boot guarantee. */
static int sal_classify(sal_t *S, uint32_t i, const char *dir_name,
                        uint8_t *skip, uint8_t *inert)
{
    vdog_salvage_candidate_t *c = &S->rep->candidate[i];
    char dirpath[VDOG_SD_PATH_MAX + 1u];
    char pay_path[VDOG_SD_PATH_MAX + 1u];
    char idx_path[VDOG_SD_PATH_MAX + 1u];
    static sal_ent_t ents[SAL_LIST_MAX];
    uint32_t n = 0u;
    uint32_t total = 0u;
    int i_pay_part, i_pay_fin, i_idx_part, i_idx_fin;
    int rc;
    uint8_t aok = 0u;
    uint8_t mok = 0u;
    sal_ver_t ver;

    memset(&ver, 0, sizeof(ver));
    if (vdog_catalog_clip_dir_path(S->cat, dir_name, dirpath,
                                   sizeof(dirpath)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = sal_list(S->sd, dirpath, ents, SAL_LIST_MAX, &n, &total);
    if (rc != VDOG_OK) {
        return rc;
    }
    (void)memcpy(c->clip_id, dir_name, strlen(dir_name) + 1u);
    c->has_active = (sal_pick(ents, n, VDOG_PUB_ACTIVE_NAME) >= 0) ? 1u : 0u;
    c->has_manifest =
        (sal_pick(ents, n, VDOG_CATALOG_MANIFEST_NAME) >= 0) ? 1u : 0u;
    i_pay_part = sal_pick(ents, n, VDOG_PUB_PAYLOAD_PART);
    i_pay_fin = sal_pick(ents, n, VDOG_PUB_PAYLOAD_NAME);
    i_idx_part = sal_pick(ents, n, VDOG_PUB_INDEX_PART);
    i_idx_fin = sal_pick(ents, n, VDOG_PUB_INDEX_NAME);
    c->has_parts = (i_pay_part >= 0 || i_idx_part >= 0) ? 1u : 0u;
    c->has_finals = (i_pay_fin >= 0 && i_idx_fin >= 0) ? 1u : 0u;
    if (total > n) {
        c->first_error = VDOG_ERR_SALVAGE_BUDGET; /* too many files to prove  */
        return VDOG_OK;
    }
    /* contradictory spellings (final AND part of the same media) are junk */
    if ((i_pay_part >= 0 && i_pay_fin >= 0) ||
        (i_idx_part >= 0 && i_idx_fin >= 0)) {
        c->first_error = VDOG_ERR_SALVAGE_BAD_HEADER;
        return VDOG_OK;
    }
    /* [Q5] A directory with no active record and no writer .part file is an
     * ALREADY-PUBLISHED clip (finals + manifest) or an orphan the finalizer
     * prune owns: nothing here is unproven writer output. It is still read —
     * one manifest, never a media byte — because a ground-truth rebuild has
     * to be able to re-emit its row from the artifact on the card. NO media
     * is opened and NO disposition follows (g_inert), which is what keeps a
     * healthy boot at zero media opens and a CLEAN verdict. */
    if (c->has_active == 0u && c->has_parts == 0u) {
        if (c->has_manifest == 0u) {
            *skip = 1u; /* nothing to prove, nothing to archive, nothing to
                         * re-emit: not even a row in the report              */
            return VDOG_OK;
        }
        *inert = 1u;
        S->rep->clips_published++; /* already complete: seen, never re-read    */
    }

    if (c->has_active != 0u) {
        rc = vdog_catalog_validate_active_file(S->sd, S->cat, dir_name,
                                               VDOG_PUB_ACTIVE_NAME,
                                               &g_active, &aok);
        if (rc != VDOG_OK) {
            return rc; /* card read failure is primary                        */
        }
        c->active_ok = aok;
        if (aok != 0u) {
            c->capture_order = g_active.capture_order;
            g_side[i].order_active = g_active.capture_order;
        }
    }
    if (c->has_manifest != 0u) {
        rc = vdog_catalog_manifest_probe(S->sd, S->cat, dir_name, &g_facts,
                                         &mok);
        if (rc != VDOG_OK) {
            return rc;
        }
        c->manifest_ok = mok;
        if (mok != 0u) {
            g_side[i].order_manifest = g_facts.capture_order;
            if (c->active_ok == 0u) {
                c->capture_order = g_facts.capture_order;
            }
        }
        /* Is the clip ALREADY served? A proven manifest plus a journal row
         * is the finalizer's own proof of a completed publication, and it
         * decides both the verification skip below and the stale-record
         * discharge in the disposition phase.                                */
        if (mok != 0u) {
            rc = vdog_catalog_clip_known(S->cat, dir_name, &g_known[i]);
            if (rc != VDOG_OK) {
                return rc;
            }
        }
    }

    /* Media verification ONLY for dirs that still carry writer debris, or
     * an active record without a proven manifest (the pending-publish
     * shape). A manifest-ok dir with no parts is a published clip: the
     * matcher already proved it — re-reading media here would break the
     * zero-media-read healthy-boot contract [Q5].                          */
    {
        int pay_i = (i_pay_part >= 0) ? i_pay_part : i_pay_fin;
        int idx_i = (i_idx_part >= 0) ? i_idx_part : i_idx_fin;
        /* [Q5] Media bytes are read ONLY for writer debris: .part files, or
         * an active record whose clip was never journaled. A proven manifest
         * with a journal row already IS the completed publication — re-reading
         * its media would break the zero-media healthy-boot contract.       */
        uint8_t need_verify =
            (c->has_parts != 0u ||
             (c->has_active != 0u &&
              !(c->manifest_ok != 0u && g_known[i] != 0u)))
                ? 1u
                : 0u;

        if (need_verify != 0u && pay_i >= 0 && idx_i >= 0) {
            if (vdog_catalog_clip_dir_path(S->cat, dir_name, pay_path,
                                           sizeof(pay_path)) != 0) {
                return VDOG_ERR_INVALID_ARG;
            }
            (void)strncpy(idx_path, pay_path, sizeof(idx_path) - 1u);
            idx_path[sizeof(idx_path) - 1u] = '\0';
            {
                size_t dl = strlen(pay_path);

                if (dl + 2u + strlen(ents[pay_i].name) >= sizeof(pay_path) ||
                    dl + 2u + strlen(ents[idx_i].name) >= sizeof(idx_path)) {
                    return VDOG_ERR_INVALID_ARG;
                }
                /* pay_path is the dir WITHOUT a separator: the '/' is the
                 * byte that makes it a path, and it must be WRITTEN (a
                 * strcpy past the NUL would be invisible).                   */
                pay_path[dl] = '/';
                pay_path[dl + 1u] = '\0';
                idx_path[dl] = '/';
                idx_path[dl + 1u] = '\0';
                (void)strcpy(pay_path + dl + 1u, ents[pay_i].name);
                (void)strcpy(idx_path + dl + 1u, ents[idx_i].name);
            }
            rc = sal_verify_pair(S, pay_path, idx_path, &ver);
            if (rc == VDOG_ERR_SALVAGE_BUDGET) {
                S->rep->budget_hit = 1u;
                sal_fail(S, rc);
                return VDOG_ERR_SALVAGE_BUDGET; /* stop the whole pass        */
            }
            if (rc != VDOG_OK) {
                c->first_error = rc; /* verification verdict / card error    */
                if (rc == VDOG_ERR_SD_IO || rc == VDOG_ERR_SD_HANDLE) {
                    return rc;
                }
                return VDOG_OK;
            }
            c->media_ok = ver.ok;
            c->scanned_bytes = ver.payload_bytes + ver.index_bytes;
            S->rep->bytes_scanned += c->scanned_bytes;
            if (c->media_ok != 0u) {
                c->payload_bytes = ver.payload_bytes;
                c->index_bytes = ver.index_bytes;
                c->frame_count = ver.frame_count;
                /* The digests verification established are the ones the
                 * recovery manifest must carry and the report tells.         */
                (void)strcpy(g_side[i].payload_sha256, ver.payload_sha);
                (void)strcpy(g_side[i].index_sha256, ver.index_sha);
                g_side[i].last_t_us = ver.last_t_us;
                g_side[i].shape = (c->has_parts != 0u) ? SAL_SHAPE_PARTS
                                                       : SAL_SHAPE_FINALS;
            }
            /* a manifest that DISAGREES with proven bytes is not this
             * clip's manifest: it stops being trusted for this candidate    */
            if (c->manifest_ok != 0u) {
                const vdog_manifest_facts_t *fx = &g_facts;

                if (fx->payload_bytes != ver.payload_bytes ||
                    fx->index_bytes != ver.index_bytes ||
                    fx->frame_count != ver.frame_count ||
                    strcmp(fx->payload_sha256, ver.payload_sha) != 0 ||
                    strcmp(fx->index_sha256, ver.index_sha) != 0) {
                    c->manifest_ok = 0u;
                }
            }
        } else if (need_verify != 0u) {
            c->first_error = VDOG_ERR_SALVAGE_INDEX; /* half a clip          */
        }
    }
    return VDOG_OK;
}

/* May this candidate be RECOVERED-published? Active record valid, writer
 * parts present, bytes fully proven, and either no manifest or a manifest
 * that agrees with the active claim exactly. */
static int sal_can_publish(const vdog_salvage_candidate_t *c, uint32_t i)
{
    if (c->active_ok == 0u || c->media_ok == 0u ||
        (c->has_parts == 0u && c->has_finals == 0u)) {
        return 0;
    }
    if (c->has_manifest != 0u) {
        if (c->manifest_ok == 0u ||
            g_side[i].order_manifest != c->capture_order) {
            return 0;
        }
    }
    return 1;
}

/* ---------------------------------------------------------------------- */
/* Quarantine: tombstone fsynced FIRST, then every remembered file moves
 * under recovery/quarantine/<clip_id>/ — a crash between the two can
 * never resurrect unproven bytes into the serving tree.                   */

static int sal_quarantine(sal_t *S, uint32_t i, const char *dir_name)
{
    char qdir[VDOG_SD_PATH_MAX + 1u];
    char tomb[VDOG_SD_PATH_MAX + 24u];
    char tombfin[VDOG_SD_PATH_MAX + 24u];
    char src[VDOG_SD_PATH_MAX + 1u];
    char dst[VDOG_SD_PATH_MAX + 1u];
    static sal_ent_t ents[SAL_LIST_MAX];
    uint32_t n = 0u;
    uint32_t total = 0u;
    vdog_sd_handle_t h;
    uint32_t k;
    int rc;

    if (S->rep->clips_quarantined >= VDOG_SALVAGE_QUARANTINE_MAX) {
        sal_fail(S, VDOG_ERR_SALVAGE_QUARANTINE_FULL);
        return VDOG_ERR_SALVAGE_QUARANTINE_FULL;
    }
    if (vdog_catalog_rel_path(S->cat, VDOG_SALVAGE_DIR_REL, tomb,
                              sizeof(tomb)) != 0 ||
        vdog_catalog_rel_path(S->cat, VDOG_SALVAGE_DIR_REL, qdir,
                              sizeof(qdir)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = sal_mkdir_ok(S->sd, tomb); /* <root>recovery                       */
    if (rc != VDOG_OK) {
        return rc;
    }
    if (vdog_catalog_rel_path(S->cat, VDOG_SALVAGE_DIR_REL "/quarantine",
                              qdir, sizeof(qdir)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = sal_mkdir_ok(S->sd, qdir); /* <root>recovery/quarantine            */
    if (rc != VDOG_OK) {
        return rc;
    }
    {
        char rel[VDOG_SD_NAME_MAX + 32u];

        if (strlen(dir_name) + strlen(VDOG_SALVAGE_DIR_REL) + 13u >=
            sizeof(rel)) {
            return VDOG_ERR_INVALID_ARG;
        }
        (void)strcpy(rel, VDOG_SALVAGE_DIR_REL "/quarantine/");
        (void)strcat(rel, dir_name);
        if (vdog_catalog_rel_path(S->cat, rel, qdir, sizeof(qdir)) != 0) {
            return VDOG_ERR_INVALID_ARG;
        }
    }
    rc = sal_mkdir_ok(S->sd, qdir); /* the per-clip quarantine folder       */
    if (rc != VDOG_OK) {
        return rc;
    }
    /* Tombstone first: create, fsync, close, THEN the .bin rename. The
     * marker alone condemns the folder on any re-scan.                      */
    {
        size_t ql = strlen(qdir);

        if (ql + strlen(VDOG_SALVAGE_TOMBSTONE) + 2u >= sizeof(tomb)) {
            return VDOG_ERR_INVALID_ARG;
        }
        (void)strcpy(tomb, qdir);
        (void)strcpy(tomb + ql, "/" VDOG_SALVAGE_TOMBSTONE);
        (void)strcpy(tombfin, qdir);
        (void)strcpy(tombfin + ql, "/" VDOG_SALVAGE_UNRECOVERABLE);
    }
    rc = sal_remove_ok(S->sd, tombfin);
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = vdog_sd_open_recording(S->sd, tomb, 1u, 1u, &h);
    if (rc == VDOG_ERR_SD_EXISTS) {
        rc = vdog_sd_open_recording(S->sd, tomb, 0u, 1u, &h);
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    rc = vdog_sd_flush(S->sd, &h);
    if (rc == VDOG_OK) {
        rc = vdog_sd_close(S->sd, &h);
    } else {
        (void)vdog_sd_close(S->sd, &h);
        return rc;
    }
    rc = vdog_sd_rename(S->sd, tomb, tombfin);
    if (rc != VDOG_OK) {
        return rc;
    }
    /* Move every remembered file out of the candidate dir. */
    if (vdog_catalog_clip_dir_path(S->cat, dir_name, src, sizeof(src)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = sal_list(S->sd, src, ents, SAL_LIST_MAX, &n, &total);
    if (rc != VDOG_OK) {
        return rc;
    }
    for (k = 0u; k < n; ++k) {
        size_t sl = strlen(src);
        size_t ql2 = strlen(qdir);
        size_t nl = strlen(ents[k].name);

        if (sl + nl + 2u >= sizeof(src) || ql2 + nl + 2u >= sizeof(dst)) {
            return VDOG_ERR_INVALID_ARG;
        }
        (void)strcpy(src + sl + 1u, ents[k].name);
        src[sl] = '/';
        (void)strcpy(dst, qdir);
        (void)strcpy(dst + ql2 + 1u, ents[k].name);
        dst[ql2] = '/';
        rc = sal_remove_ok(S->sd, dst); /* an interrupted move left one     */
        if (rc != VDOG_OK) {
            return rc;
        }
        rc = vdog_sd_rename(S->sd, src, dst);
        if (rc != VDOG_OK) {
            return rc;
        }
        src[sl] = '\0';
    }
    S->rep->candidate[i].quarantined = 1u;
    ++S->rep->clips_quarantined;
    return VDOG_OK;
}

/* ---------------------------------------------------------------------- */
/* Recovered publication (phase P5) — the shared 1.6 pipeline with the
 * synthesized record; active.json is removed only after the published
 * clip re-proves itself byte-for-byte through the canonical matcher.     */

static uint64_t sal_duration_for(uint64_t last_t, uint16_t fps)
{
    uint64_t step = ((uint64_t)1000000u + (uint64_t)fps - 1ull) /
                    (uint64_t)fps; /* ceil(1e6/fps), fps >= 1 (validated)    */
    uint64_t d = last_t + step;

    if (d <= last_t || d > VDOG_SEG_DURATION_HARD_MAX) {
        d = VDOG_SEG_DURATION_HARD_MAX; /* saturate at the frozen ceiling     */
    }
    return d;
}

static vdog_seg_clock_src_t sal_clock_src(const char *name)
{
    if (strcmp(name, "phone") == 0) {
        return VDOG_SEG_CLOCK_PHONE;
    }
    if (strcmp(name, "sntp") == 0) {
        return VDOG_SEG_CLOCK_SNTP;
    }
    return VDOG_SEG_CLOCK_UNKNOWN;
}

/* The manifest's frozen close_reason spelling back to the enum (the
 * rebuild re-emits the EXACT name the trusted manifest carried). */
static vdog_seg_close_reason_t sal_reason_from_name(const char *name)
{
    if (strcmp(name, "duration") == 0) {
        return VDOG_SEG_CLOSE_DURATION;
    }
    if (strcmp(name, "size") == 0) {
        return VDOG_SEG_CLOSE_SIZE;
    }
    if (strcmp(name, "settings") == 0) {
        return VDOG_SEG_CLOSE_SETTINGS;
    }
    if (strcmp(name, "clock_change") == 0) {
        return VDOG_SEG_CLOSE_CLOCK_CHANGE;
    }
    if (strcmp(name, "shutdown") == 0) {
        return VDOG_SEG_CLOSE_SHUTDOWN;
    }
    if (strcmp(name, "storage_fault") == 0) {
        return VDOG_SEG_CLOSE_STORAGE_FAULT;
    }
    return VDOG_SEG_CLOSE_OTA; /* "ota" (recovery pairs carry recovered==1)  */
}

static int sal_publish(sal_t *S, uint32_t i)
{
    vdog_salvage_candidate_t *c = &S->rep->candidate[i];
    vdog_active_info_t *a = &g_active;
    vdog_segment_final_t *f = &g_final;
    vdog_recovered_publish_job_t rj;
    vdog_publish_result_t res;
    vdog_manifest_facts_t probe;
    char act[VDOG_SD_PATH_MAX + 1u];
    uint8_t pok = 0u;
    uint8_t aok = 0u;
    uint8_t known = 0u;
    int rc;

    /* [B3][H1-1] The record is emitted from a FRESH read of the active
     * file (its label spans and claims must be the ones on the card RIGHT
     * NOW) plus the digests the verification established. Every one of them
     * is checked against the manifest and the journal row below BEFORE the
     * evidence is discharged — a clip that cannot re-prove itself is never
     * published, and its debris stays for the next boot.                    */
    if (c->clip_id[0] == '\0' || c->media_ok == 0u ||
        g_side[i].shape == SAL_SHAPE_NONE ||
        g_side[i].payload_sha256[0] == '\0' ||
        g_side[i].index_sha256[0] == '\0') {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = vdog_catalog_validate_active_file(S->sd, S->cat, c->clip_id,
                                           VDOG_PUB_ACTIVE_NAME, a, &aok);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (aok == 0u || a->capture_order != c->capture_order) {
        c->first_error = VDOG_ERR_SALVAGE_BAD_HEADER;
        sal_fail(S, VDOG_ERR_SALVAGE_BAD_HEADER);
        return VDOG_OK;
    }

    memset(f, 0, sizeof(*f));
    (void)strcpy(f->clip_id, a->clip_id);
    if (vdog_catalog_clip_dir_path(S->cat, a->clip_id, f->clip_dir,
                                   sizeof(f->clip_dir)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    (void)strcpy(f->boot_id, a->boot_id);
    (void)strcpy(f->device_id, a->device_id);
    f->capture_order = a->capture_order;
    f->start_boot_us = a->start_boot_us;
    f->clock.source = sal_clock_src(a->clock_source);
    if (a->has_utc != 0u) {
        (void)strcpy(f->clock.start_utc, a->start_utc);
        f->clock.has_utc = 1u;
    }
    if (a->has_uncertainty != 0u) {
        f->clock.uncertainty_ms = a->uncertainty_ms;
        f->clock.has_uncertainty = 1u;
    }
    f->payload_bytes = c->payload_bytes;
    f->index_bytes = c->index_bytes;
    (void)strcpy(f->payload_sha256, g_side[i].payload_sha256);
    (void)strcpy(f->index_sha256, g_side[i].index_sha256);
    f->frame_count = (uint32_t)c->frame_count;
    f->last_t_us = g_side[i].last_t_us;
    f->duration_us = sal_duration_for(g_side[i].last_t_us, a->nominal_fps);
    f->close_reason = VDOG_SEG_CLOSE_RECOVERY;
    f->recovered = 1u;
    f->width = a->width;
    f->height = a->height;
    f->nominal_fps = a->nominal_fps;
    f->jpeg_quality = a->jpeg_quality;

    if (vdog_catalog_clip_dir_path(S->cat, c->clip_id, act, sizeof(act)) !=
        0) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (strlen(act) + 1u + strlen(VDOG_PUB_ACTIVE_NAME) >= sizeof(act)) {
        return VDOG_ERR_INVALID_ARG;
    }
    (void)strcpy(act + strlen(act), "/" VDOG_PUB_ACTIVE_NAME);

    memset(&rj, 0, sizeof(rj));
    rj.final = f;
    rj.dropped_frames_total = 0ull; /* the writer's counter died with the boot */
    rj.label_sd = S->sd;
    rj.label_path = act;
    rj.fw_off = a->fw_off;
    rj.fw_len = a->fw_len;
    rj.hw_off = a->hw_off;
    rj.hw_len = a->hw_len;

    rc = vdog_publish_recovered_clip(S->sd, S->cat, &rj, &res);
    if (rc != VDOG_OK) {
        c->first_error = (res.first_error != VDOG_OK) ? res.first_error : rc;
        sal_fail(S, VDOG_ERR_SALVAGE_PUBLISH);
        if (rc == VDOG_ERR_SD_IO || rc == VDOG_ERR_SD_HANDLE) {
            return rc; /* card fault: primary error, stop the pass            */
        }
        return VDOG_OK; /* leave the debris exactly as found for next boot    */
    }
    /* Re-verify the WHOLE published clip before discharging evidence.     */
    rc = vdog_catalog_manifest_probe(S->sd, S->cat, c->clip_id, &probe,
                                     &pok);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (pok == 0u || probe.capture_order != f->capture_order ||
        probe.frame_count != (uint64_t)f->frame_count ||
        probe.payload_bytes != f->payload_bytes ||
        probe.index_bytes != f->index_bytes ||
        probe.duration_us != f->duration_us || probe.recovered != 1u ||
        strcmp(probe.payload_sha256, f->payload_sha256) != 0 ||
        strcmp(probe.index_sha256, f->index_sha256) != 0) {
        c->first_error = VDOG_ERR_SALVAGE_PUBLISH;
        sal_fail(S, VDOG_ERR_SALVAGE_PUBLISH);
        return VDOG_OK;
    }
    rc = vdog_catalog_clip_known(S->cat, f->clip_id, &known);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (known == 0u) {
        c->first_error = VDOG_ERR_SALVAGE_JOURNAL;
        sal_fail(S, VDOG_ERR_SALVAGE_JOURNAL);
        return VDOG_OK;
    }
    rc = sal_remove_ok(S->sd, act); /* LAST act: evidence discharged          */
    if (rc != VDOG_OK) {
        return rc;
    }
    c->published = 1u;
    ++S->rep->clips_recovered;
    return VDOG_OK;
}

/* ---------------------------------------------------------------------- */
/* Ground-truth journal rebuild (phase P4, plan B2). Builds the FULL tmp
 * first (K=16 ascending selection passes over the pending set), only then
 * rotates damaged-9<-...<-damaged-0<-journal and swaps the tmp in; a
 * partial tmp is NEVER swapped. Reseeding the cursor reuses the catalog's
 * own full-journal scan so a lost reserve line can never reissue orders. */

typedef struct {
    vdog_sd_t *sd;
    vdog_sd_handle_t h;
    uint8_t opened;
    char win[512];
    uint32_t n;
    int err;
} sal_w_t;

static int sw_open(sal_w_t *w, sal_t *S, const char *path)
{
    int rc;

    memset(w, 0, sizeof(*w));
    w->sd = S->sd;
    rc = vdog_sd_open_recording(S->sd, path, 1u, 1u, &w->h);
    if (rc == VDOG_ERR_SD_EXISTS) {
        rc = sal_remove_ok(S->sd, path);
        if (rc == VDOG_OK) {
            rc = vdog_sd_open_recording(S->sd, path, 1u, 1u, &w->h);
        }
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    w->opened = 1u;
    return VDOG_OK;
}

static void sw_flush_raw(sal_w_t *w)
{
    uint32_t off = 0u;

    while (w->n > off && w->err == VDOG_OK) {
        uint32_t written = 0u;
        const int rc = vdog_sd_write(w->sd, &w->h,
                                     (const uint8_t *)w->win + off,
                                     w->n - off, &written);

        if (rc != VDOG_OK) {
            w->err = rc;
        } else if (written == 0u) {
            w->err = VDOG_ERR_SD_IO;
        } else {
            off += written;
        }
    }
    w->n = 0u;
}

static void sw_puts(sal_w_t *w, const char *s)
{
    while (*s != '\0' && w->err == VDOG_OK) {
        if (w->n >= sizeof(w->win)) {
            sw_flush_raw(w);
        }
        if (w->err == VDOG_OK) {
            w->win[w->n++] = *s++;
        }
    }
}

static void sw_u64(sal_w_t *w, uint64_t v)
{
    char tmp[21];
    uint32_t k = 0u;

    do {
        tmp[k++] = (char)('0' + (char)(v % 10ull));
        v /= 10ull;
    } while (v != 0ull && k < sizeof(tmp));
    while (k > 0u) {
        const char buf[2] = { tmp[k - 1u], '\0' };

        --k;
        sw_puts(w, buf);
    }
}

static void sw_i64(sal_w_t *w, int64_t v)
{
    char buf[2] = { '-', '\0' };

    if (v < 0) {
        sw_puts(w, buf);
        sw_u64(w, (uint64_t)(-(v + 1)) + 1ull);
    } else {
        sw_u64(w, (uint64_t)v);
    }
}

static int sw_finish(sal_w_t *w)
{
    int rc;

    if (w->opened == 0u) {
        return (w->err != VDOG_OK) ? w->err : VDOG_OK;
    }
    if (w->err == VDOG_OK) {
        sw_flush_raw(w);
    }
    rc = vdog_sd_flush(w->sd, &w->h);
    if (w->err == VDOG_OK) {
        w->err = rc;
    }
    rc = vdog_sd_close(w->sd, &w->h);
    if (w->err == VDOG_OK) {
        w->err = rc;
    }
    w->opened = 0u;
    return w->err;
}

static int sal_journal_damaged_path(sal_t *S, uint32_t slot, char *out,
                                    size_t cap)
{
    char rel[64];
    char digits[2] = { '\0', '\0' };

    if (strlen(VDOG_CATALOG_JOURNAL_NAME) + 12u >= sizeof(rel)) {
        return VDOG_ERR_INVALID_ARG;
    }
    (void)strcpy(rel, VDOG_CATALOG_JOURNAL_NAME ".damaged-");
    digits[0] = (char)('0' + (char)(slot % 10u));
    (void)strcat(rel, digits);
    return vdog_catalog_rel_path(S->cat, rel, out, cap);
}

static int sal_rebuild(sal_t *S, const vdog_catalog_health_t *health)
{
    static uint8_t used[VDOG_SALVAGE_CANDIDATE_MAX];
    char tmp[VDOG_SD_PATH_MAX + 1u];
    char journal[VDOG_SD_PATH_MAX + 1u];
    char from[VDOG_SD_PATH_MAX + 1u];
    char to[VDOG_SD_PATH_MAX + 1u];
    char line[VDOG_CATALOG_LINE_MAX + 1u];
    sal_w_t w;
    uint64_t base_order;
    uint64_t m;
    uint32_t items = 0u;
    uint32_t emitted = 0u;
    uint32_t passes = 0u;
    const vdog_manifest_facts_t *fx;
    uint32_t i;
    int rc;

    /* observed truth: the highest order anywhere we can still read */
    base_order = (health->have_order != 0u) ? health->max_order : 0ull;
    m = base_order;
    for (i = 0u; i < S->rep->n_candidates; ++i) {
        const vdog_salvage_candidate_t *c = &S->rep->candidate[i];

        if (g_side[i].order_active > m) {
            m = g_side[i].order_active;
        }
        if (c->manifest_ok != 0u && g_side[i].order_manifest > m) {
            m = g_side[i].order_manifest;
        }
        if (c->manifest_ok != 0u && g_known[i] == 0u) {
            ++items;
        }
    }
    /* Every discarded candidate may have reserved an order we never saw:
     * the watermark must clear that possibility entirely.                   */
    if (m <= UINT64_MAX - (uint64_t)S->rep->candidates_total) {
        m += (uint64_t)S->rep->candidates_total;
    } else {
        return VDOG_ERR_SALVAGE_JOURNAL; /* absurd card: fail closed          */
    }

    if (vdog_catalog_rel_path(S->cat, VDOG_CATALOG_JOURNAL_NAME
                              ".rebuild.tmp",
                              tmp, sizeof(tmp)) != 0 ||
        vdog_catalog_journal_path(S->cat, journal, sizeof(journal)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    rc = sw_open(&w, S, tmp);
    if (rc != VDOG_OK) {
        return rc;
    }
    if (m > base_order) {
        if (vdog_catalog_build_reserve_line(m, line, sizeof(line)) != 0) {
            (void)sw_finish(&w);
            (void)sal_remove_ok(S->sd, tmp);
            return VDOG_ERR_SALVAGE_JOURNAL;
        }
        sw_puts(&w, line);
    }
    (void)memset(used, 0, sizeof(used));
    while (emitted < items) {
        uint32_t k;

        if (++passes > SAL_REBUILD_PASSES_MAX) {
            (void)sw_finish(&w);
            (void)sal_remove_ok(S->sd, tmp);
            S->rep->budget_hit = 1u;
            sal_fail(S, VDOG_ERR_SALVAGE_BUDGET);
            return VDOG_ERR_SALVAGE_BUDGET;
        }
        for (k = 0u; k < SAL_BUILD_PER_PASS; ++k) {
            int best = -1;
            vdog_segment_final_t *f;

            for (i = 0u; i < S->rep->n_candidates; ++i) {
                const vdog_salvage_candidate_t *c = &S->rep->candidate[i];

                if (used[i] != 0u || c->manifest_ok == 0u ||
                    g_known[i] != 0u) {
                    continue;
                }
                if (best < 0 ||
                    g_side[i].order_manifest <
                        g_side[(uint32_t)best].order_manifest ||
                    (g_side[i].order_manifest ==
                         g_side[(uint32_t)best].order_manifest &&
                     strcmp(c->clip_id,
                            S->rep->candidate[(uint32_t)best].clip_id) < 0)) {
                    best = (int)i;
                }
            }
            if (best < 0) {
                break;
            }
            used[(uint32_t)best] = 1u;
            /* [B2][H1-1] A rebuilt row is RE-EMITTED from the artifact on the
             * card: the manifest is re-probed here, never carried over from
             * the walk, so a row can only state what a fresh read proves.   */
            {
                uint8_t bok = 0u;

                rc = vdog_catalog_manifest_probe(
                    S->sd, S->cat,
                    S->rep->candidate[(uint32_t)best].clip_id, &g_facts, &bok);
                if (rc != VDOG_OK) {
                    (void)sw_finish(&w);
                    (void)sal_remove_ok(S->sd, tmp);
                    return rc;
                }
                if (bok == 0u ||
                    g_facts.capture_order !=
                        g_side[(uint32_t)best].order_manifest) {
                    (void)sw_finish(&w);
                    (void)sal_remove_ok(S->sd, tmp);
                    sal_fail(S, VDOG_ERR_SALVAGE_JOURNAL);
                    return VDOG_ERR_SALVAGE_JOURNAL; /* fail CLOSED [B2]      */
                }
            }
            fx = &g_facts;
            f = &g_final;
            memset(f, 0, sizeof(*f));
            (void)memcpy(f->clip_id, S->rep->candidate[(uint32_t)best].clip_id,
                         sizeof(f->clip_id));
            f->capture_order = fx->capture_order;
            f->start_boot_us = fx->start_boot_us;
            f->clock.source =
                sal_clock_src(fx->clock_source);
            if (fx->has_utc != 0u) {
                (void)strcpy(f->clock.start_utc,
                             fx->start_utc);
                f->clock.has_utc = 1u;
            }
            if (fx->has_uncertainty != 0u) {
                f->clock.uncertainty_ms =
                    fx->uncertainty_ms;
                f->clock.has_uncertainty = 1u;
            }
            f->duration_us = fx->duration_us;
            f->frame_count = (uint32_t)fx->frame_count;
            f->payload_bytes = fx->payload_bytes;
            f->index_bytes = fx->index_bytes;
            f->close_reason = (fx->recovered != 0u)
                                  ? VDOG_SEG_CLOSE_RECOVERY
                                  : sal_reason_from_name(
                                        fx->close_reason);
            if (vdog_catalog_build_clip_line(
                    f, fx->recovered,
                    fx->payload_bytes +
                        fx->index_bytes,
                    line, sizeof(line)) != 0) {
                (void)sw_finish(&w);
                (void)sal_remove_ok(S->sd, tmp);
                sal_fail(S, VDOG_ERR_SALVAGE_JOURNAL);
                return VDOG_ERR_SALVAGE_JOURNAL; /* fail CLOSED [B2]          */
            }
            sw_puts(&w, line);
            if (w.err != VDOG_OK) {
                (void)sw_finish(&w);
                (void)sal_remove_ok(S->sd, tmp);
                return w.err;
            }
            ++emitted;
        }
    }
    rc = sw_finish(&w);
    if (rc != VDOG_OK) {
        (void)sal_remove_ok(S->sd, tmp);
        sal_fail(S, VDOG_ERR_SALVAGE_JOURNAL);
        return VDOG_ERR_SALVAGE_JOURNAL;
    }
    /* Rotation. The damaged archive is best-effort history; the journal
     * swap is the only irreversible step and it goes LAST.                  */
    (void)sal_journal_damaged_path(S, 9u, to, sizeof(to));
    (void)sal_remove_ok(S->sd, to);
    for (i = 8u;; --i) {
        uint8_t exists = 0u;

        (void)sal_journal_damaged_path(S, i, from, sizeof(from));
        (void)sal_journal_damaged_path(S, i + 1u, to, sizeof(to));
        if (sal_stat(S->sd, from, &exists, NULL, NULL) != VDOG_OK ||
            exists == 0u) {
            exists = 0u;
        }
        if (exists != 0u) {
            rc = vdog_sd_rename(S->sd, from, to);
            if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
                (void)sal_remove_ok(S->sd, tmp);
                sal_fail(S, VDOG_ERR_SALVAGE_JOURNAL);
                return VDOG_ERR_SALVAGE_JOURNAL;
            }
        }
        if (i == 0u) {
            break;
        }
    }
    if (health->exists != 0u) {
        (void)sal_journal_damaged_path(S, 0u, from, sizeof(from));
        rc = vdog_sd_rename(S->sd, journal, from);
        if (rc != VDOG_OK && rc != VDOG_ERR_SD_NOT_FOUND) {
            (void)sal_remove_ok(S->sd, tmp);
            sal_fail(S, VDOG_ERR_SALVAGE_JOURNAL);
            return VDOG_ERR_SALVAGE_JOURNAL;
        }
    }
    rc = vdog_sd_rename(S->sd, tmp, journal);
    if (rc != VDOG_OK) {
        (void)sal_journal_damaged_path(S, 0u, from, sizeof(from));
        (void)vdog_sd_rename(S->sd, from, journal); /* best-effort restore   */
        (void)sal_remove_ok(S->sd, tmp);
        sal_fail(S, VDOG_ERR_SALVAGE_JOURNAL);
        return VDOG_ERR_SALVAGE_JOURNAL;
    }
    rc = vdog_catalog_init(S->cat, S->sd, S->cfg->storage_prefix);
    if (rc != VDOG_OK) {
        sal_fail(S, VDOG_ERR_SALVAGE_JOURNAL);
        return VDOG_ERR_SALVAGE_JOURNAL;
    }
    S->rep->catalog_rebuilt = 1u;
    return VDOG_OK;
}

/* ---------------------------------------------------------------------- */
/* Disposition (phase P4/P5/P6)                                            */

/* The crash landed AFTER the journal append and BEFORE the active record was
 * removed: the clip is published and served, and the record left behind is
 * stale. Its media is NOT re-read (the row plus a proven manifest is the
 * finalizer's own proof); the leftover artifacts go and the empty dir is
 * rmdir'd. Every remove is idempotent, so a re-run is a no-op. */
static int sal_cleanup_published(sal_t *S, uint32_t i)
{
    vdog_salvage_candidate_t *c = &S->rep->candidate[i];
    char dir[VDOG_SD_PATH_MAX + 1u];
    size_t dl;
    static const char *const DROP[] = {
        VDOG_PUB_ACTIVE_NAME, VDOG_PUB_MANIFEST_TMP, VDOG_PUB_PAYLOAD_PART,
        VDOG_PUB_INDEX_PART
    };
    uint32_t k;
    int rc;

    if (vdog_catalog_clip_dir_path(S->cat, c->clip_id, dir, sizeof(dir)) !=
        0) {
        return VDOG_ERR_INVALID_ARG;
    }
    dl = strlen(dir);
    for (k = 0u; k < 4u; ++k) {
        if (dl + strlen(DROP[k]) + 2u >= sizeof(dir)) {
            return VDOG_ERR_INVALID_ARG;
        }
        dir[dl] = '/';
        (void)strcpy(dir + dl + 1u, DROP[k]);
        rc = sal_remove_ok(S->sd, dir);
        if (rc != VDOG_OK) {
            return rc;
        }
        dir[dl] = '\0';
    }
    (void)vdog_sd_remove(S->sd, dir); /* empty-dir removal is a bonus        */
    S->rep->clips_published++;
    return VDOG_OK;
}

/* An active record with NO media anywhere: the writer died before its
 * first frame was staged — there is nothing to prove and nothing to
 * archive. Remove the record and try the rmdir. */
static int sal_cleanup_empty(sal_t *S, uint32_t i)
{
    vdog_salvage_candidate_t *c = &S->rep->candidate[i];
    char dir[VDOG_SD_PATH_MAX + 1u];
    size_t dl;
    int rc;

    if (vdog_catalog_clip_dir_path(S->cat, c->clip_id, dir, sizeof(dir)) !=
        0) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (c->has_active != 0u) {
        dl = strlen(dir);
        if (dl + strlen(VDOG_PUB_ACTIVE_NAME) + 2u >= sizeof(dir)) {
            return VDOG_ERR_INVALID_ARG;
        }
        (void)strcpy(dir + dl, "/" VDOG_PUB_ACTIVE_NAME);
        dir[dl] = '/';
        rc = sal_remove_ok(S->sd, dir);
        dir[dl] = '\0';
        if (rc != VDOG_OK) {
            return rc;
        }
    }
    (void)vdog_sd_remove(S->sd, dir); /* empty-dir removal is a bonus        */
    return VDOG_OK;
}

static int sal_dispose(sal_t *S)
{
    static uint8_t pending[VDOG_SALVAGE_CANDIDATE_MAX];
    uint32_t i;
    uint32_t todo;
    int rc;

    /* Pass A: immediate dispositions; survivors queue in pending[].       */
    for (i = 0u; i < S->rep->n_candidates; ++i) {
        vdog_salvage_candidate_t *c = &S->rep->candidate[i];

        pending[i] = 0u;
        if (g_inert[i] != 0u) {
            continue; /* already published and served: leave every byte      */
        }
        if (sal_can_publish(c, i) != 0) {
            pending[i] = 1u;
            continue;
        }
        if (c->has_parts != 0u) {
            /* UNPROVEN writer debris is archived regardless of what else
             * the directory happens to carry — a good manifest never
             * launders bytes that failed verification.                      */
            rc = sal_quarantine(S, i, c->clip_id);
            if (rc == VDOG_ERR_SALVAGE_QUARANTINE_FULL) {
                continue; /* stays untouched for the next boot                */
            }
        } else if (c->manifest_ok != 0u && g_known[i] != 0u) {
            /* published, served, and only the active record is left over     */
            rc = sal_cleanup_published(S, i);
        } else if (c->has_finals == 0u && c->has_manifest == 0u) {
            /* an active record and NOTHING staged: the writer died before
             * its first frame — nothing to prove, nothing to archive.       */
            rc = sal_cleanup_empty(S, i);
        } else {
            /* Debris that could not be proven — including a manifest that
             * looks fine next to media that does not. A good manifest never
             * launders unproven bytes, and it never lets the evidence
             * (active.json) be deleted while the bytes stay behind.         */
            rc = sal_quarantine(S, i, c->clip_id);
            if (rc == VDOG_ERR_SALVAGE_QUARANTINE_FULL) {
                continue; /* stays untouched for the next boot                */
            }
        }
        if (rc != VDOG_OK) {
            if (rc == VDOG_ERR_SD_IO || rc == VDOG_ERR_SD_HANDLE ||
                rc == VDOG_ERR_SD_STALL || rc == VDOG_ERR_SD_NO_CARD) {
                return rc; /* a card that cannot answer truthfully is primary */
            }
            /* The filesystem refused the move (DENIED/EXISTS/NOT_FOUND...):
             * the directory keeps its debris for the next boot. The
             * tombstone-first rule already guarantees nothing unproven can
             * be served, so one refused clip never aborts the whole pass.   */
            sal_fail(S, rc);
        }
    }
    /* Pass B: publish survivors in reservation order (order, then id).    */
    todo = 0u;
    for (i = 0u; i < S->rep->n_candidates; ++i) {
        if (pending[i] != 0u) {
            ++todo;
        }
    }
    while (todo != 0u) {
        int best = -1;

        for (i = 0u; i < S->rep->n_candidates; ++i) {
            if (pending[i] == 0u) {
                continue;
            }
            if (best < 0 ||
                S->rep->candidate[i].capture_order <
                    S->rep->candidate[(uint32_t)best].capture_order ||
                (S->rep->candidate[i].capture_order ==
                     S->rep->candidate[(uint32_t)best].capture_order &&
                 strcmp(S->rep->candidate[i].clip_id,
                        S->rep->candidate[(uint32_t)best].clip_id) < 0)) {
                best = (int)i;
            }
        }
        if (best < 0) {
            break;
        }
        pending[(uint32_t)best] = 0u;
        --todo;
        rc = sal_publish(S, (uint32_t)best);
        if (rc != VDOG_OK && rc != VDOG_ERR_SALVAGE_PUBLISH &&
            rc != VDOG_ERR_SALVAGE_JOURNAL) {
            return rc; /* card fault: primary error                           */
        }
    }
    return VDOG_OK;
}

/* ---------------------------------------------------------------------- */
/* The report artifact (device-local diagnostic, atomic tmp+rename).      */

int vdog_salvage_report_write(vdog_sd_t *sd, const vdog_catalog_t *cat,
                              const vdog_salvage_report_t *report)
{
    char dir[VDOG_SD_PATH_MAX + 1u];
    char tmp[VDOG_SD_PATH_MAX + 1u];
    char fin[VDOG_SD_PATH_MAX + 1u];
    sal_w_t w;
    const char *rel = VDOG_SALVAGE_DIR_REL;
    size_t dl;
    uint32_t i;
    int rc;

    if (sd == NULL || cat == NULL || report == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (vdog_catalog_rel_path(cat, rel, dir, sizeof(dir)) != 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    dl = strlen(dir);
    if (dl + 32u >= sizeof(tmp)) {
        return VDOG_ERR_INVALID_ARG;
    }
    (void)strcpy(tmp, dir);
    (void)strcpy(fin, dir);
    tmp[dl] = '/';
    fin[dl] = '/';
    (void)strcpy(tmp + dl + 1u, VDOG_SALVAGE_REPORT_TMP);
    (void)strcpy(fin + dl + 1u, VDOG_SALVAGE_REPORT_NAME);
    rc = sal_mkdir_ok(sd, dir);
    if (rc != VDOG_OK) {
        return rc;
    }
    {
        sal_t shim;

        memset(&shim, 0, sizeof(shim));
        shim.sd = sd;
        rc = sw_open(&w, &shim, tmp);
    }
    if (rc != VDOG_OK) {
        return rc;
    }
    sw_puts(&w, "{\"v\":1,\"verdict\":");
    sw_u64(&w, (uint64_t)report->verdict);
    sw_puts(&w, ",\"first_error\":");
    sw_i64(&w, (int64_t)report->first_error);
    sw_puts(&w, ",\"mount_allowed\":");
    sw_u64(&w, report->mount_allowed);
    sw_puts(&w, ",\"needs_format\":");
    sw_u64(&w, report->needs_format);
    sw_puts(&w, ",\"catalog_rebuilt\":");
    sw_u64(&w, report->catalog_rebuilt);
    sw_puts(&w, ",\"journal_exists\":");
    sw_u64(&w, report->journal_exists);
    sw_puts(&w, ",\"journal_damaged\":");
    sw_u64(&w, report->journal_damaged);
    sw_puts(&w, ",\"torn_tail_healed\":");
    sw_u64(&w, report->torn_tail_healed);
    sw_puts(&w, ",\"dirs_scanned\":");
    sw_u64(&w, report->dirs_scanned);
    sw_puts(&w, ",\"junk_dirs\":");
    sw_u64(&w, report->junk_dirs);
    sw_puts(&w, ",\"clips_published\":");
    sw_u64(&w, report->clips_published);
    sw_puts(&w, ",\"candidates_total\":");
    sw_u64(&w, report->candidates_total);
    sw_puts(&w, ",\"clips_recovered\":");
    sw_u64(&w, report->clips_recovered);
    sw_puts(&w, ",\"clips_quarantined\":");
    sw_u64(&w, report->clips_quarantined);
    sw_puts(&w, ",\"bytes_scanned\":");
    sw_u64(&w, report->bytes_scanned);
    sw_puts(&w, ",\"budget_bytes\":");
    sw_u64(&w, report->budget_bytes);
    sw_puts(&w, ",\"budget_hit\":");
    sw_u64(&w, report->budget_hit);
    sw_puts(&w, ",\"candidates\":[");
    for (i = 0u; i < report->n_candidates; ++i) {
        const vdog_salvage_candidate_t *c = &report->candidate[i];

        if (i != 0u) {
            sw_puts(&w, ",");
        }
        sw_puts(&w, "{\"clip_id\":\"");
        sw_puts(&w, c->clip_id);
        sw_puts(&w, "\",\"has_active\":");
        sw_u64(&w, c->has_active);
        sw_puts(&w, ",\"active_ok\":");
        sw_u64(&w, c->active_ok);
        sw_puts(&w, ",\"has_manifest\":");
        sw_u64(&w, c->has_manifest);
        sw_puts(&w, ",\"manifest_ok\":");
        sw_u64(&w, c->manifest_ok);
        sw_puts(&w, ",\"has_parts\":");
        sw_u64(&w, c->has_parts);
        sw_puts(&w, ",\"media_ok\":");
        sw_u64(&w, c->media_ok);
        sw_puts(&w, ",\"capture_order\":");
        sw_u64(&w, c->capture_order);
        sw_puts(&w, ",\"scanned_bytes\":");
        sw_u64(&w, c->scanned_bytes);
        sw_puts(&w, ",\"published\":");
        sw_u64(&w, c->published);
        sw_puts(&w, ",\"quarantined\":");
        sw_u64(&w, c->quarantined);
        sw_puts(&w, ",\"first_error\":");
        sw_i64(&w, (int64_t)c->first_error);
        sw_puts(&w, "}");
    }
    sw_puts(&w, "]}\n");
    rc = sw_finish(&w);
    if (rc != VDOG_OK) {
        (void)sal_remove_ok(sd, tmp);
        return rc;
    }
    rc = sal_remove_ok(sd, fin);
    if (rc != VDOG_OK) {
        return rc;
    }
    return vdog_sd_rename(sd, tmp, fin);
}

/* ---------------------------------------------------------------------- */
/* Orchestration (plan §5.5)                                               */

void vdog_salvage_cfg_default(vdog_salvage_cfg_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->verify_hash = 1u; /* mandatory [Q5]; 0 refuses                      */
}

static int sal_cfg_ok(const vdog_salvage_cfg_t *cfg)
{
    size_t pl;

    if (cfg == NULL || cfg->storage_prefix == NULL ||
        cfg->verify_hash != 1u ||
        cfg->max_candidates > VDOG_SALVAGE_CANDIDATE_MAX) {
        return 0;
    }
    pl = strlen(cfg->storage_prefix);
    if (pl == 0u || cfg->storage_prefix[pl - 1u] != '/' ||
        pl > (size_t)VDOG_SD_PATH_MAX - 32u) {
        return 0; /* every derived path must fit the frozen budget            */
    }
    return 1;
}

static int sal_run(vdog_sd_t *sd, vdog_catalog_t *cat,
                   const vdog_salvage_cfg_t *cfg,
                   vdog_salvage_report_t *report, uint8_t forced_dry)
{
    vdog_catalog_health_t health;
    sal_t S;
    uint32_t cap_lim;
    uint32_t i;
    uint32_t n_ents = 0u;
    uint32_t n_tot = 0u;
    uint8_t dry;
    uint8_t mutated;
    uint8_t need_rebuild;
    char clips[VDOG_SD_PATH_MAX + 1u];
    char tmp[VDOG_SD_PATH_MAX + 1u];
    int rc;

    if (sd == NULL || cat == NULL || cfg == NULL || report == NULL ||
        !sal_cfg_ok(cfg)) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (g_salv_busy != 0u) {
        return VDOG_ERR_SALVAGE_NOT_READY; /* a second pass must wait        */
    }
    dry = (forced_dry != 0u || cfg->dry_run != 0u) ? 1u : 0u;
    memset(report, 0, sizeof(*report));
    g_salv_busy = 1u;
    memset(&S, 0, sizeof(S));
    S.sd = sd;
    S.cat = cat;
    S.cfg = cfg;
    S.rep = report;
    S.dry_run = dry;
    S.budget_left = (cfg->budget_bytes != 0ull)
                        ? cfg->budget_bytes
                        : (VDOG_SEG_PAYLOAD_MAX + VDOG_SEG_INDEX_MAX);
    report->budget_bytes = S.budget_left;

    {
        const vdog_sd_state_t st = vdog_sd_state(sd);

        if (dry != 0u) {
            if (st != VDOG_SD_QUALIFIED) {
                rc = VDOG_ERR_SALVAGE_NOT_READY;
                report->verdict = VDOG_SALVAGE_VERDICT_STORAGE_FAULT;
                report->first_error = rc;
                g_salv_busy = 0u;
                return rc;
            }
        } else if (st == VDOG_SD_READY) {
            rc = vdog_sd_mount(sd); /* the mount CONTRACT: salvage owns it   */
            if (rc != VDOG_OK) {
                report->verdict = VDOG_SALVAGE_VERDICT_STORAGE_FAULT;
                report->first_error = rc;
                report->mount_allowed = 0u;
                report->needs_format = 1u; /* advisory only: operator decides */
                g_salv_busy = 0u;
                return rc;
            }
        } else if (st != VDOG_SD_QUALIFIED) {
            rc = VDOG_ERR_SALVAGE_NOT_READY;
            report->verdict = VDOG_SALVAGE_VERDICT_STORAGE_FAULT;
            report->first_error = rc;
            g_salv_busy = 0u;
            return rc;
        }
    }

    /* P0: journal health (streaming, zero media reads, never mutating).   */
    rc = vdog_catalog_journal_health(cat, &health);
    if (rc != VDOG_OK) {
        report->verdict = VDOG_SALVAGE_VERDICT_STORAGE_FAULT;
        report->first_error = rc;
        g_salv_busy = 0u;
        return rc;
    }
    report->journal_exists = health.exists;
    report->journal_damaged =
        (health.damaged_lines != 0ull || health.scan_incomplete != 0u) ? 1u
                                                                       : 0u;
    report->torn_tail_healed = health.torn_tail; /* heals on next append [Q6]*/

    /* P1: prefix scan over clips/ — names only, media NEVER opened here.   */
    if (vdog_catalog_rel_path(cat, VDOG_CATALOG_CLIPS_DIR, clips,
                              sizeof(clips)) != 0) {
        rc = VDOG_ERR_INVALID_ARG;
        report->first_error = rc;
        g_salv_busy = 0u;
        return rc;
    }
    cap_lim = (cfg->max_candidates != 0u) ? cfg->max_candidates
                                          : SAL_DEFAULT_CANDIDATES;
    if (cap_lim > VDOG_SALVAGE_CANDIDATE_MAX) {
        cap_lim = VDOG_SALVAGE_CANDIDATE_MAX;
    }
    rc = sal_list(sd, clips, g_ents, VDOG_SALVAGE_CANDIDATE_MAX, &n_ents,
                  &n_tot);
    if (rc != VDOG_OK) {
        report->verdict = VDOG_SALVAGE_VERDICT_STORAGE_FAULT;
        report->first_error = rc;
        g_salv_busy = 0u;
        return rc;
    }
    (void)n_tot;
    for (i = 0u; i < n_ents; ++i) {
        if (g_ents[i].is_dir == 0u) {
            continue; /* stray file under clips/: untouched                    */
        }
        ++report->dirs_scanned;
        if (vdog_catalog_id_ok(g_ents[i].name) == 0) {
            ++report->junk_dirs;
            continue;
        }
        if (report->n_candidates < cap_lim) {
            const uint32_t slot = report->n_candidates;
            uint8_t skip = 0u;
            uint8_t inert = 0u;

            g_known[slot] = 0u;
            g_inert[slot] = 0u;
            (void)memset(&g_side[slot], 0, sizeof(g_side[slot]));
            rc = sal_classify(&S, slot, g_ents[i].name, &skip, &inert);
            if (rc == VDOG_ERR_SALVAGE_BUDGET) {
                ++report->candidates_total;
                break; /* the rest waits for the next boot                    */
            }
            if (rc != VDOG_OK) {
                report->verdict = VDOG_SALVAGE_VERDICT_STORAGE_FAULT;
                report->first_error = rc;
                g_salv_busy = 0u;
                return rc;
            }
            if (skip != 0u) {
                continue; /* nothing inside: not even a row in the report     */
            }
            g_inert[slot] = inert;
            if (inert == 0u) {
                ++report->candidates_total; /* real writer debris to resolve  */
            }
            ++report->n_candidates;
        } else {
            ++report->candidates_total; /* untouched, next boot's problem     */
        }
    }

    /* P2: rebuild decision (BEFORE serving anything, plan B2).            */
    need_rebuild = 0u;
    if (health.exists != 0u &&
        (health.damaged_lines != 0ull || health.scan_incomplete != 0u)) {
        need_rebuild = 1u;
    }
    if (health.exists == 0u && report->candidates_total != 0u) {
        need_rebuild = 1u;
    }
    for (i = 0u; i < report->n_candidates; ++i) {
        if (report->candidate[i].manifest_ok != 0u && g_known[i] == 0u) {
            need_rebuild = 1u; /* an orphan manifest must get its line        */
        }
    }
    if (vdog_catalog_rel_path(cat, VDOG_CATALOG_JOURNAL_NAME ".rebuild.tmp",
                              tmp, sizeof(tmp)) == 0) {
        uint8_t exists = 0u;

        if (sal_stat(sd, tmp, &exists, NULL, NULL) == VDOG_OK &&
            exists != 0u) {
            need_rebuild = 1u; /* a crashed rebuild re-runs from ground truth */
        }
    }
    if (dry == 0u && need_rebuild != 0u) {
        rc = sal_rebuild(&S, &health);
        if (rc != VDOG_OK) {
            if (report->verdict != VDOG_SALVAGE_VERDICT_STORAGE_FAULT) {
                report->verdict = VDOG_SALVAGE_VERDICT_STORAGE_FAULT;
            }
            g_salv_busy = 0u;
            return rc; /* fail CLOSED: no publishing off an unknown journal   */
        }
    }

    /* P3/P4: quarantine unprovable debris, then publish proven survivors. */
    if (dry == 0u) {
        rc = sal_dispose(&S);
        if (rc != VDOG_OK) {
            report->verdict = VDOG_SALVAGE_VERDICT_STORAGE_FAULT;
            if (report->first_error == VDOG_OK) {
                report->first_error = rc;
            }
            g_salv_busy = 0u;
            return rc;
        }
    }

    /* Verdict. */
    /* Only a MUTATION counts. Seeing an already-published clip is the normal
     * healthy boot and must leave the verdict CLEAN, or the second boot of a
     * healthy card would report a "recovery" it never performed.            */
    mutated = (report->clips_recovered != 0u ||
               report->clips_quarantined != 0u ||
               report->catalog_rebuilt != 0u)
                  ? 1u
                  : 0u;
    if (dry != 0u) {
        uint8_t would = 0u;

        for (i = 0u; i < report->n_candidates; ++i) {
            if (sal_can_publish(&report->candidate[i], i) != 0) {
                would = 1u;
            }
        }
        report->verdict = (would != 0u)
                              ? VDOG_SALVAGE_VERDICT_RECOVERED
                              : ((report->candidates_total != 0u)
                                     ? VDOG_SALVAGE_VERDICT_UNRECOVERABLE
                                     : VDOG_SALVAGE_VERDICT_CLEAN);
        report->mount_allowed = 0u; /* a dry run never mounts                 */
    } else {
        report->mount_allowed = 1u; /* mounted (or already QUALIFIED)         */
        report->verdict = (mutated != 0u)
                              ? VDOG_SALVAGE_VERDICT_RECOVERED
                              : ((report->candidates_total != 0u)
                                     ? VDOG_SALVAGE_VERDICT_UNRECOVERABLE
                                     : VDOG_SALVAGE_VERDICT_CLEAN);
        if (mutated != 0u || report->verdict != VDOG_SALVAGE_VERDICT_CLEAN ||
            report->budget_hit != 0u || report->journal_damaged != 0u) {
            (void)vdog_salvage_report_write(sd, cat, report);
        }
    }
    g_salv_busy = 0u;
    return VDOG_OK;
}

int vdog_salvage_mount(vdog_sd_t *sd, vdog_catalog_t *cat,
                       const vdog_salvage_cfg_t *cfg,
                       vdog_salvage_report_t *report)
{
    return sal_run(sd, cat, cfg, report, 0u);
}

int vdog_salvage_dry_run(vdog_sd_t *sd, vdog_catalog_t *cat,
                         const vdog_salvage_cfg_t *cfg,
                         vdog_salvage_report_t *report)
{
    return sal_run(sd, cat, cfg, report, 1u);
}
