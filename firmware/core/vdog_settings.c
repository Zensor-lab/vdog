/*
 * vdog_settings - Stage 1.9 durable device settings (plan
 * docs/plans/1.9-assignment.md §5). COMPLETE module: the whole §5.5
 * surface ships - init/load/update/view/password/render/error - with
 * the nine-act staged write of §5.4 as the ONLY durable door. ZERO
 * file-scope mutable state (D-1); the instance owns its only scratch
 * (io_buf, B4) so no function ever stacks a char[1025].
 */
#include <string.h>

#include "vdog_settings.h"

#include "vdog_core.h"
#include "vdog_hash.h"
#include "vdog_segment.h"

/* §5.3 defaults for the EMPTY state: the built-in profile numbers so a
 * virgin card always passes vdog_segment_init (640x480@15, quality 80). */
static void set_empty_defaults(vdog_settings_t *s) {
    s->sv = VDOG_SETTINGS_SCHEMA_VERSION;
    s->revision = 0ull;
    s->provisioned = 0;
    s->profile.width = 640u;
    s->profile.height = 480u;
    s->profile.fps = 15u;
    s->profile.jpeg_quality = 80u;
    memcpy(s->profile_id, "640x480p15", 11u);
    s->mode = VDOG_SETTINGS_MODE_OFF;
    s->ssid[0] = '\0';
    s->has_password = 0;
    s->password[0] = '\0';
    s->preview_enabled = 0;
    s->identity_ref[0] = '\0';
    s->has_identity_ref = 0;
}

/* §5.1/H1 + V2-H5: a half vtable (NULL method) is INVALID_ARG, never a
 * settings code; zero writes. On success the instance is stamped and
 * starts UNLOADED; nothing is read from the card until load(). */
int vdog_settings_init(vdog_settings_t *s, const vdog_settings_backend_t *bk) {
    if (s == NULL || bk == NULL || bk->load == NULL || bk->store == NULL ||
        bk->erase == NULL || bk->commit == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(s, 0, sizeof(*s));
    s->magic = VDOG_SETTINGS_MAGIC;
    s->backend = *bk;
    s->loaded = 0;
    s->revision = 0ull;
    s->provisioned = 0;
    set_empty_defaults(s);
    return VDOG_OK;
}

/* The parse target: exactly the durable members, ~260 B on the stack
 * (the 1432 B instance never moves, so VDOG_SETTINGS_STACK_MAX holds). */
typedef struct set_doc_s {
    uint32_t sv;
    int has_sv;   /* 1 = "sv" present; 0 = v0 shape via "v":1           */
    uint64_t rev;
    vdog_settings_profile_t profile;
    char profile_id[VDOG_SETTINGS_PROFILE_ID_MAX + 1u];
    int has_profile_id;
    int mode;
    char ssid[VDOG_SETTINGS_SSID_MAX + 1u];
    int ssid_is_null;
    char password[VDOG_SETTINGS_PASSWORD_MAX + 1u];
    int has_password;
    uint32_t preview;
    int has_preview;
    char identity_ref[VDOG_SETTINGS_REF_MAX + 1u];
    int has_identity_ref;
    int ref_is_null;
} set_doc_t;

/* §5.4 ONE ordered decision tree. Every refusal leaves loaded = 0 and
 * performs ZERO backend mutations; err_code records the verdict. */
static void set_apply(vdog_settings_t *s, const set_doc_t *d);
static int set_migrate_persist(vdog_settings_t *s, set_doc_t *d);
static int set_render_doc(const set_doc_t *d, char *out, size_t cap);
static int bk_load(vdog_settings_t *s, const char *key, char *buf,
                   uint8_t *found);
static int bk_store(vdog_settings_t *s, const char *key, const char *text);
static int bk_erase(vdog_settings_t *s, const char *key);
static int bk_commit(vdog_settings_t *s);
static int set_ck_matches(const char *stg, const char *ck8);
static int set_parse(const char *text, set_doc_t *d);

static int set_verdict(vdog_settings_t *s, int code) {
    s->loaded = 0;
    s->err_code = code;
    return code;
}

static void set_apply(vdog_settings_t *s, const set_doc_t *d) {
    s->sv = VDOG_SETTINGS_SCHEMA_VERSION;
    s->revision = d->rev;
    s->provisioned = (d->rev > 0ull) ? 1 : 0;
    s->profile = d->profile;
    memcpy(s->profile_id, d->profile_id, sizeof(s->profile_id));
    s->mode = d->mode;
    memcpy(s->ssid, d->ssid, sizeof(s->ssid));
    s->has_password = d->has_password;
    memcpy(s->password, d->password, sizeof(s->password));
    s->preview_enabled = (int)d->preview;
    memcpy(s->identity_ref, d->identity_ref, sizeof(s->identity_ref));
    s->has_identity_ref = d->has_identity_ref && !d->ref_is_null;
}

/* NINE ACTS verbatim (§5.4/V2-B2): each of the three stores is
 * followed by its OWN commit; the erase pair gets ONE trailing
 * commit. Durability is per-op (the pinned IDF commit face is a
 * literal no-op), so a
 * refusal at acts 1..5 means the card ALREADY holds what it accepted -
 * hence the synchronous Step-5/6 rollback here, never a buffered
 * "group". Acts 6-9 are the caller's set_acts_tail().               */
static int set_acts_lead(vdog_settings_t *s, const char *text) {
    char ck[VDOG_CRC32_HEX_CHARS + 1u];
    int rc = bk_store(s, VDOG_SETTINGS_KEY_STG, text); /* act 1        */
    if (rc == VDOG_OK) { /* act 1 refused: NOTHING of ours landed, so
                          * no rollback is owed [T-S1]; any pre-existing
                          * residue stays the next boot's 2.4 business. */
        rc = bk_commit(s); /* act 2                                     */
        if (rc == VDOG_OK) {
            vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)text,
                                             strlen(text)), ck);
            rc = bk_store(s, VDOG_SETTINGS_KEY_CK, ck); /* act 3        */
        }
        if (rc == VDOG_OK) {
            rc = bk_commit(s); /* act 4                                 */
        }
        if (rc == VDOG_OK) {
            rc = bk_store(s, VDOG_SETTINGS_KEY_ACT, text); /* act 5     */
        }
        if (rc != VDOG_OK) {
            (void)bk_erase(s, VDOG_SETTINGS_KEY_CK);  /* Step-5/6 rollback: */
            (void)bk_erase(s, VDOG_SETTINGS_KEY_STG); /* erase(ck);         */
            (void)bk_commit(s);                       /* erase(stg);commit  */
        }
    }
    return rc;
}

/* Acts 6-9 (erase ck; erase stg; ONE trailing commit). The first
 * refusal is REPORTED (T-S4/S5/S6): act 5 already made the new record
 * durable truth, so the caller keeps its RAM view and answers the
 * code with applied = 0 - the residue converges through the next
 * boot's tree 2.4. Returns VDOG_OK or the ORIGINAL refusal.          */
static int set_acts_tail(vdog_settings_t *s) {
    int rc = bk_commit(s); /* act 6                                     */
    if (rc == VDOG_OK) {
        rc = bk_erase(s, VDOG_SETTINGS_KEY_CK); /* act 7                */
    }
    if (rc == VDOG_OK) {
        rc = bk_erase(s, VDOG_SETTINGS_KEY_STG); /* act 8               */
    }
    if (rc == VDOG_OK) {
        rc = bk_commit(s); /* act 9                                     */
    }
    return rc;
}

/* Complete d to the v1 shape (v0 migration in RAM, §5.3) and persist
 * ONCE through the SAME nine-act protocol (T-O1 / audit fold-in 3):
 * repairs++ and migrations++ move together on success. On refusal
 * loaded stays 0 and the ORIGINAL code travels. */
static int set_migrate_persist(vdog_settings_t *s, set_doc_t *d) {
    int rc;
    if (!d->has_profile_id) {
        memcpy(d->profile_id, "640x480p15", 11u);
    }
    d->preview = 0u; /* Q7 default */
    if (!d->has_identity_ref) {
        d->ref_is_null = 1;
    }
    d->has_sv = 1;
    d->sv = VDOG_SETTINGS_SCHEMA_VERSION;
    rc = set_render_doc(d, s->io_buf, sizeof(s->io_buf));
    if (rc != VDOG_OK) {
        return set_verdict(s, VDOG_ERR_SETTINGS_BACKEND);
    }
    rc = set_acts_lead(s, s->io_buf);
    if (rc == VDOG_OK) {
        rc = set_acts_tail(s);
    }
    if (rc != VDOG_OK) {
        /* [R2-F5] Persistence of the repair (the double refusing on
         * any card-full/refusal answer) is a BACKEND verdict with
         * loaded = 0: the completed record lives only in RAM, so the
         * card was NOT repaired. The adoption door's FULL mapping
         * (§308) stays FULL - that is a different refusal face.     */
        return set_verdict(s, VDOG_ERR_SETTINGS_BACKEND);
    }
    s->metrics.repairs++;
    s->metrics.migrations++;
    set_apply(s, d);
    s->loaded = 1;
    s->err_code = VDOG_OK;
    return VDOG_OK;
}

/* ck == crc32(stg): the ADOPTION LICENCE (B2-1), over ALL strlen(stg)
 * bytes including stg's own ,"crc32":"..." suffix. */
static int set_ck_matches(const char *stg, const char *ck8) {
    char want[VDOG_CRC32_HEX_CHARS + 1u];
    vdog_crc32_to_hex(
        vdog_crc32_buf((const uint8_t *)stg, strlen(stg)), want);
    return memcmp(want, ck8, VDOG_CRC32_HEX_CHARS + 1u) == 0;
}

/* [R2-F2a] The pre-act CAS read REFUSED (any error, BUFFER_TOO_SMALL
 * included): the update is refused with ZERO backend ops - no act is
 * built on a base the card could not state. RAM keeps its loaded view
 * (loaded untouched); the ORIGINAL code travels. The failed read is
 * already counted as a backend failure by bk_load, and a read is not
 * an act, so the nine-act ledger stays at zero. */
static int set_reread_refuse(vdog_settings_t *s,
                             vdog_settings_update_result_t *res,
                             int code) {
    res->revision = s->revision;
    res->applied = 0;
    res->changed_bits = 0u;
    s->err_code = code;
    return code;
}

/* Erase the residue pair + ONE commit; fail-closed (M2): any refusal ->
 * BACKEND with loaded = 0, the RAM record NOT published. */
static int set_clean_residue(vdog_settings_t *s, int count) {
    int rc = bk_erase(s, VDOG_SETTINGS_KEY_CK);
    if (rc == VDOG_OK) {
        rc = bk_erase(s, VDOG_SETTINGS_KEY_STG);
    }
    if (rc == VDOG_OK) {
        rc = bk_commit(s);
    }
    if (rc != VDOG_OK) {
        return set_verdict(s, VDOG_ERR_SETTINGS_BACKEND);
    }
    if (count) {
        s->metrics.residue_cleaned++;
    }
    return VDOG_OK;
}

int vdog_settings_load(vdog_settings_t *s) {
    set_doc_t d;
    uint8_t f_act = 0u, f_ck = 0u, f_stg = 0u;
    char ckbuf[VDOG_CRC32_HEX_CHARS + 1u];
    int rc;
    int corrupt_act;
    if (s == NULL || s->magic != VDOG_SETTINGS_MAGIC) {
        return VDOG_ERR_INVALID_ARG;
    }
    s->metrics.load_attempts++;
    s->loaded = 0;
    /* S-1: read act. Any negative answer is transport: BACKEND, ZERO
     * mutations. An ABSENT key answers OK + found = 0 (V2-B7). */
    rc = bk_load(s, VDOG_SETTINGS_KEY_ACT, s->io_buf, &f_act);
    if (rc != VDOG_OK) {
        return set_verdict(s, VDOG_ERR_SETTINGS_BACKEND);
    }
    corrupt_act = 0;
    if (f_act) {
        if (!set_parse(s->io_buf, &d)) {
            corrupt_act = 1;
        } else if (d.has_sv && d.sv > VDOG_SETTINGS_SCHEMA_VERSION) {
            return set_verdict(s, VDOG_ERR_SETTINGS_UNSUPPORTED); /* 2.1 */
        } else if (d.has_sv && d.sv < VDOG_SETTINGS_SCHEMA_VERSION) {
            return set_verdict(s, VDOG_ERR_SETTINGS_MIGRATION); /* 2.2 H5 */
        } else {
            uint8_t f2, f3;
            rc = bk_load(s, VDOG_SETTINGS_KEY_CK, s->io_buf, &f2);
            if (rc != VDOG_OK) {
                return set_verdict(s, VDOG_ERR_SETTINGS_BACKEND);
            }
            rc = bk_load(s, VDOG_SETTINGS_KEY_STG, s->io_buf, &f3);
            if (rc != VDOG_OK) {
                return set_verdict(s, VDOG_ERR_SETTINGS_BACKEND);
            }
            if (!d.has_sv) { /* 2.5 valid v0: clean, migrate, persist */
                if ((f2 || f3)) {
                    rc = set_clean_residue(s, 0);
                    if (rc != VDOG_OK) {
                        return rc;
                    }
                }
                return set_migrate_persist(s, &d);
            }
            /* 2.4 valid v1: residue (if any) goes, then publish. */
            if (f2 || f3) {
                rc = set_clean_residue(s, 1);
                if (rc != VDOG_OK) {
                    return rc;
                }
            }
            set_apply(s, &d);
            s->loaded = 1;
            s->err_code = VDOG_OK;
            return VDOG_OK;
        }
    }
    /* S-3: act absent or corrupt. Read the licence pair. */
    rc = bk_load(s, VDOG_SETTINGS_KEY_CK, s->io_buf, &f_ck);
    if (rc != VDOG_OK) {
        return set_verdict(s, VDOG_ERR_SETTINGS_BACKEND);
    }
    ckbuf[0] = '\0';
    if (f_ck) {
        memcpy(ckbuf, s->io_buf, VDOG_CRC32_HEX_CHARS + 1u);
    }
    rc = bk_load(s, VDOG_SETTINGS_KEY_STG, s->io_buf, &f_stg);
    if (rc != VDOG_OK) {
        return set_verdict(s, VDOG_ERR_SETTINGS_BACKEND);
    }
    if (f_ck && f_stg && set_ck_matches(s->io_buf, ckbuf)) {
        if (set_parse(s->io_buf, &d)) {
            if (d.has_sv && d.sv > VDOG_SETTINGS_SCHEMA_VERSION) {
                return set_verdict(s, VDOG_ERR_SETTINGS_UNSUPPORTED);
            }
            if (d.has_sv && d.sv < VDOG_SETTINGS_SCHEMA_VERSION) {
                return set_verdict(s, VDOG_ERR_SETTINGS_MIGRATION); /* H5 */
            }
            /* 3.1 ADOPT: the licence outranks a corrupt act (v1 L-3).
             * The copy is THESE io_buf bytes, licensed at this
             * instant; store(act) is durable the moment ACCEPTED. */
            rc = bk_store(s, VDOG_SETTINGS_KEY_ACT, s->io_buf);
            if (rc != VDOG_OK) {
                return set_verdict(s, (rc == VDOG_ERR_SETTINGS_FULL)
                                          ? VDOG_ERR_SETTINGS_FULL
                                          : VDOG_ERR_SETTINGS_BACKEND);
            }
            (void)bk_commit(s);
            (void)bk_erase(s, VDOG_SETTINGS_KEY_CK);
            (void)bk_erase(s, VDOG_SETTINGS_KEY_STG);
            (void)bk_commit(s); /* tail refusal = residue that the next
                                 * boot's 2.4 converges (T-N2 double)  */
            s->metrics.adopt_after_crash++;
            if (!d.has_sv) {
                return set_migrate_persist(s, &d); /* "run L-6 on v0" */
            }
            set_apply(s, &d);
            s->loaded = 1;
            s->err_code = VDOG_OK;
            return VDOG_OK;
        }
        /* licensed seal, illegible body: falls through - DAMAGE if an
         * act stood, EMPTY-with-no-erase below if none did. */
        if (corrupt_act) {
            return set_verdict(s, VDOG_ERR_SETTINGS_DAMAGE); /* 3.2 */
        }
        set_empty_defaults(s);
        s->revision = 0ull;
        s->provisioned = 0;
        s->loaded = 1;
        s->err_code = VDOG_OK;
        return VDOG_OK;
    }
    if (corrupt_act) {
        return set_verdict(s, VDOG_ERR_SETTINGS_DAMAGE); /* 3.2: no
            * licence, nothing copies, ZERO erases (v1 L-4)            */
    }
    /* 3.3 EMPTY defaults + UNLICENSED orphan cleanup (T-J2/T-J9/T-N4):
     * orphan = anything but a both-present-and-matching pair; a
     * virgin card (all three absent) performs ZERO writes and moves
     * no counter except load_attempts (fold-in 4: provisionings 0). */
    set_empty_defaults(s);
    s->revision = 0ull;
    s->provisioned = 0;
    if (f_ck || f_stg) {
        rc = set_clean_residue(s, 1);
        if (rc != VDOG_OK) {
            return rc;
        }
    }
    s->loaded = 1;
    s->err_code = VDOG_OK;
    return VDOG_OK;
}

/* ---- update() support: the §5.3 domain gates run BEFORE any backend
   act (D-14). Every structural refusal: cas_refusals++, err_code -168,
   applied = 0, loaded view untouched, ZERO ops (T-L2/T-L5, T-M1). ---- */
static int set_cstr_ok(const char *s, size_t cap) {
    size_t i;
    for (i = 0; i < cap; i++) {
        if (s[i] == '\0') {
            return 1;
        }
    }
    return 0; /* unterminated within the declared array: hostile patch */
}

static int set_printable(const char *s) {
    for (; *s != '\0'; s++) {
        if (*s < 0x20 || *s > 0x7E) {
            return 0;
        }
    }
    return 1;
}

static int set_id_ok(const char *s) { /* profile_id 1..40 [0-9A-Za-z._-] */
    size_t n = 0;
    for (; s[n] != '\0'; n++) {
        char c = s[n];
        if (!(c >= '0' && c <= '9') && !(c >= 'A' && c <= 'Z') &&
            !(c >= 'a' && c <= 'z') && c != '.' && c != '_' && c != '-') {
            return 0;
        }
        if (n + 1u > VDOG_SETTINGS_PROFILE_ID_MAX) {
            return 0;
        }
    }
    return n >= 1u;
}

static int charset_simple(const char *s, int allow_colon); /* fwd:878 */

/* THE identity_ref validator, ONE face for patch validation AND load
 * (plan :703, Q6 as amended: nullable, else 1..64 of [0-9A-Za-z._:-]).
 * R1-F1: patch validation previously admitted any printable byte the
 * loader at :1108 then refused, so an accepted update made the NEXT
 * boot report DAMAGE; both doors now consult this one function.      */
static int set_ref_ok(const char *s) {
    size_t n = (size_t)charset_simple(s, 1);
    return n >= 1u && n <= VDOG_SETTINGS_REF_MAX;
}

static int set_update_refuse(vdog_settings_t *s,
                             vdog_settings_update_result_t *res) {
    s->metrics.cas_refusals++; /* structural refuse-BEFORE-write       */
    s->err_code = VDOG_ERR_SETTINGS_RANGE;
    res->applied = 0;
    res->revision = s->revision;
    return VDOG_ERR_SETTINGS_RANGE;
}

/* The loaded RAM record seen as a doc (for render() and the update
 * candidate base). */
static void set_doc_of(const vdog_settings_t *s, set_doc_t *d) {
    memset(d, 0, sizeof(*d));
    d->sv = VDOG_SETTINGS_SCHEMA_VERSION;
    d->has_sv = 1;
    d->rev = s->revision;
    d->profile = s->profile;
    memcpy(d->profile_id, s->profile_id, sizeof(d->profile_id));
    d->has_profile_id = (s->profile_id[0] != '\0');
    d->mode = s->mode;
    memcpy(d->ssid, s->ssid, sizeof(d->ssid));
    d->ssid_is_null = (s->ssid[0] == '\0');
    memcpy(d->password, s->password, sizeof(d->password));
    d->has_password = s->has_password;
    d->preview = (uint32_t)s->preview_enabled;
    d->has_preview = 1;
    memcpy(d->identity_ref, s->identity_ref, sizeof(d->identity_ref));
    d->ref_is_null = (!s->has_identity_ref || s->identity_ref[0] == '\0');
    d->has_identity_ref = !d->ref_is_null;
    if (d->ref_is_null) {
        d->identity_ref[0] = '\0';
    }
}

/* §5.5 + §5.4 NINE ACTS. Door order: shape/domain validation BEFORE
 * any backend act (D-14: refused patch = ZERO ops, T-L2/T-L5/T-P6),
 * then the CAS gate (Q9), then v1's nine acts VERBATIM with per-op
 * durability and the synchronous Step-5/6 rollback (T-N3).          */
int vdog_settings_update(vdog_settings_t *s,
                         const vdog_settings_patch_t *patch,
                         vdog_settings_update_result_t *res) {
    set_doc_t d;
    const char *es;
    int eff_mode;
    int eff_sta;
    int prov_first;
    int durable_ok;
    uint32_t bits = 0u;
    uint64_t new_rev;
    uint64_t base;
    uint8_t found = 0u;
    size_t n;
    int rc;

    if (s == NULL || patch == NULL || res == NULL ||
        s->magic != VDOG_SETTINGS_MAGIC) {
        return VDOG_ERR_INVALID_ARG; /* T-P6: zero acts                */
    }
    memset(res, 0, sizeof(*res));
    if (s->loaded == 0) {
        s->err_code = VDOG_ERR_SETTINGS_NOT_LOADED; /* T-P4             */
        return VDOG_ERR_SETTINGS_NOT_LOADED;
    }
    /* R1-F5: only the arrays a has_* flag SELECTS are read below, so
     * only those must be terminated; an unselected buffer's bytes
     * travel nowhere and never reject an otherwise valid patch.      */
    if ((patch->has_profile_id &&
         !set_cstr_ok(patch->profile_id, sizeof(patch->profile_id))) ||
        (patch->has_network &&
         !set_cstr_ok(patch->network.ssid, sizeof(patch->network.ssid))) ||
        (patch->has_password &&
         !set_cstr_ok(patch->password, sizeof(patch->password))) ||
        (patch->has_identity_ref &&
         !set_cstr_ok(patch->identity_ref,
                      sizeof(patch->identity_ref)))) {
        return set_update_refuse(s, res); /* hostile patch bytes        */
    }
    if (patch->has_password && patch->clear_password) {
        return set_update_refuse(s, res); /* unknown combination        */
    }
    /* Patch-only SHAPE gates: these read nothing but the patch (plus
     * the s->ssid bound the RAM fallback needs), so they answer before
     * the card is asked. The DURABLE-dependent effective gates run
     * after the CAS read, over the base document. [R2-F2b]           */
    if (patch->has_profile &&
        (patch->profile.width == 0u || patch->profile.width > 1600u ||
         patch->profile.height == 0u || patch->profile.height > 1600u ||
         patch->profile.fps == 0u || patch->profile.fps > 30u)) {
        return set_update_refuse(s, res); /* §5.3 contract table        */
    }
    if (patch->has_profile_id && !set_id_ok(patch->profile_id)) {
        return set_update_refuse(s, res);
    }
    if (patch->has_preview && patch->preview_enabled > 1u) {
        return set_update_refuse(s, res);
    }
    if (patch->has_identity_ref && patch->identity_ref[0] != '\0' &&
        !set_ref_ok(patch->identity_ref)) {
        return set_update_refuse(s, res);
    }
    /* CAS gate (D-13/Q9), R1-F2 closed by [R2-F2]: the DURABLE act
     * record is the ONLY authority - a read the card REFUSES (any
     * error, BUFFER_TOO_SMALL included) refuses the update with ZERO
     * ops instead of quietly falling back to RAM, and RAM answers the
     * base ONLY for a verified-absent act on a never-provisioned
     * instance (an absent act beside RAM that says otherwise is
     * DAMAGE). A legible record is also the base the effective values
     * are validated over and the document the patch is applied to.    */
    durable_ok = 0;
    rc = bk_load(s, VDOG_SETTINGS_KEY_ACT, s->io_buf, &found);
    if (rc != VDOG_OK) {
        return set_reread_refuse(s, res, rc); /* [R2-F2a] ZERO ops     */
    }
    if (found != 0u) {
        if (set_parse(s->io_buf, &d) == 0) {
            /* A card that claims an act this grammar refuses is
             * DAMAGE, judged BEFORE any act (zero ops).                */
            return set_verdict(s, VDOG_ERR_SETTINGS_DAMAGE);
        }
        if (d.has_sv && d.sv > VDOG_SETTINGS_SCHEMA_VERSION) {
            return set_verdict(s, VDOG_ERR_SETTINGS_UNSUPPORTED); /* [R2-F2b] */
        }
        if (d.has_sv && d.sv < VDOG_SETTINGS_SCHEMA_VERSION) {
            return set_verdict(s, VDOG_ERR_SETTINGS_MIGRATION);   /* [R2-F2b] */
        }
        if (!d.has_sv) {
            /* v0 mid-session: update NEVER migrates (T-O1 keeps that
             * for the load door), so a schema-less record here is
             * DAMAGE - zero ops. [R2-F2b]                              */
            return set_verdict(s, VDOG_ERR_SETTINGS_DAMAGE);
        }
        durable_ok = 1;
    } else if (s->revision != 0ull || s->provisioned != 0) {
        /* [R2-F2a] "absent" is an ABSENCE, not an error: it may found
         * the base ONLY where RAM agrees nothing was ever provisioned. */
        return set_verdict(s, VDOG_ERR_SETTINGS_DAMAGE);
    } else {
        /* Verified virgin: RAM's empty defaults ARE the base
         * document; the candidate below is built from them.           */
        set_doc_of(s, &d);
    }
    base = (durable_ok != 0) ? d.rev : s->revision;
    if (patch->expected_revision != base) {
        s->metrics.cas_conflicts++;
        res->revision = base; /* the CURRENT revision, T-P1/D-13        */
        s->err_code = VDOG_ERR_SETTINGS_CONFLICT;
        return VDOG_ERR_SETTINGS_CONFLICT;
    }
    if (base >= VDOG_SEG_UINT53_MAX) {
        return set_update_refuse(s, res); /* R1-F3: exhaustion is RANGE   */
    }                                    /* refused BEFORE any act        */
    /* [R2-F2b] The effective values a patch produces are judged over
     * the BASE DOCUMENT - the durable record when the card answered,
     * the RAM copy (verified virgin) otherwise: eff_mode / eff_sta,
     * the effective ssid (an EMPTY patch ssid means UNCHANGED, B5-2,
     * never an erase), sta demanding ssid 1..32, a credential only in
     * sta mode at 8..64 printable bytes, and clearing only outside
     * sta. An unprovisioned card's stored password still forbids a
     * non-sta effective mode.                                          */
    eff_mode = patch->has_network ? patch->network.mode : (int)d.mode;
    if (eff_mode != VDOG_SETTINGS_MODE_STA &&
        eff_mode != VDOG_SETTINGS_MODE_AP &&
        eff_mode != VDOG_SETTINGS_MODE_OFF) {
        return set_update_refuse(s, res);
    }
    eff_sta = (eff_mode == VDOG_SETTINGS_MODE_STA);
    es = (patch->has_network && patch->network.ssid[0] != '\0')
             ? patch->network.ssid
             : (d.ssid_is_null ? "" : d.ssid); /* effective ssid         */
    n = strlen(es);
    if (n > VDOG_SETTINGS_SSID_MAX || !set_printable(es) ||
        (eff_sta && n == 0u)) {
        return set_update_refuse(s, res); /* sta demands ssid 1..32     */
    }
    if (patch->has_password) {
        if (!eff_sta) {
            return set_update_refuse(s, res); /* B5-2/T-L5              */
        }
        n = strlen(patch->password);
        if (n < 8u || n > VDOG_SETTINGS_PASSWORD_MAX ||
            !set_printable(patch->password)) {
            return set_update_refuse(s, res);
        }
    }
    if (patch->clear_password && eff_sta) {
        return set_update_refuse(s, res); /* clear only when ! sta      */
    }
    /* Candidate over the base record; unselected members travel
     * byte-for-byte (T-P5). changed_bits sets each bit ONLY on a real
     * delta (T-P5 independence).                                     */
    new_rev = base + 1ull;
    d.rev = new_rev;
    if (patch->has_profile) {
        if (memcmp(&d.profile, &patch->profile, sizeof(d.profile)) != 0) {
            bits |= VDOG_SETTINGS_CHANGED_PROFILE;
        }
        d.profile = patch->profile;
    }
    if (patch->has_profile_id) {
        if (strcmp(d.profile_id, patch->profile_id) != 0) {
            bits |= VDOG_SETTINGS_CHANGED_PROFILE_ID;
        }
        memcpy(d.profile_id, patch->profile_id, sizeof(d.profile_id));
        d.has_profile_id = 1;
    }
    d.mode = eff_mode;
    if (patch->has_network && patch->network.ssid[0] != '\0') {
        /* Only a patch that NAMES an ssid replaces one (T-L6); the
         * SSID bit rises on a real replacement only (T-P5).          */
        const char *os = d.ssid_is_null ? "" : d.ssid;
        if (d.ssid_is_null || strcmp(os, patch->network.ssid) != 0) {
            bits |= VDOG_SETTINGS_CHANGED_SSID;
        }
        memcpy(d.ssid, patch->network.ssid, sizeof(d.ssid));
        d.ssid_is_null = 0;
    }
    if (patch->has_password) {
        if (d.has_password == 0 || strcmp(d.password, patch->password) != 0) {
            bits |= VDOG_SETTINGS_CHANGED_PASSWORD;
        }
        memcpy(d.password, patch->password, sizeof(d.password));
        d.has_password = 1;
    } else if (patch->clear_password) {
        if (d.has_password != 0) {
            bits |= VDOG_SETTINGS_CHANGED_PASSWORD;
        }
        d.has_password = 0;
        d.password[0] = '\0';
    }
    if (patch->has_preview) {
        uint32_t p = (uint32_t)patch->preview_enabled;
        if (p != d.preview) {
            bits |= VDOG_SETTINGS_CHANGED_PREVIEW;
        }
        d.preview = p;
    }
    if (patch->has_identity_ref) {
        const char *nr = patch->identity_ref;
        const char *os = d.ref_is_null ? "" : d.identity_ref;
        if (strcmp(os, nr) != 0) {
            bits |= VDOG_SETTINGS_CHANGED_REF;
        }
        if (nr[0] == '\0') {
            d.ref_is_null = 1;
            d.has_identity_ref = 0;
            d.identity_ref[0] = '\0';
        } else {
            memcpy(d.identity_ref, nr, sizeof(d.identity_ref));
            d.ref_is_null = 0;
            d.has_identity_ref = 1;
        }
    }
    res->changed_bits = bits;
    res->revision = s->revision;
    if ((bits & (VDOG_SETTINGS_CHANGED_PROFILE |
                 VDOG_SETTINGS_CHANGED_PROFILE_ID)) != 0u) {
        res->rollover_needed = 1; /* Q8: the profile delta rolls the    */
        res->rollover_reason = VDOG_SETTINGS_ROLLOVER_PROFILE; /* next  */
    }
    prov_first = (base == 0ull && s->provisioned == 0);
    rc = set_render_doc(&d, s->io_buf, sizeof(s->io_buf));
    if (rc != VDOG_OK) {
        s->err_code = rc; /* validated doc cannot overflow 1025;        */
        return rc;        /* defensive only, ZERO acts paid             */
    }
    /* NINE ACTS: lead (acts 1-5) then, once the new act is durable,
     * set_apply + tail (acts 6-9) whose refusal is REPORTED with
     * applied = 0 (T-S4/S5/S6) - the residue converges next boot.  */
    rc = set_acts_lead(s, s->io_buf);
    if (rc != VDOG_OK) {
        s->err_code = rc; /* ORIGINAL failure; loaded unchanged (T-N1/  */
        return rc;       /* T-N3: rollback already ran inside the call)*/
    }
    set_apply(s, &d);
    if (prov_first) {
        /* T-J2 per the Lead-ratified audit section-3 item 4 override
         * of the plan body: this counter moves EXACTLY HERE, at the
         * first rev 0 -> 1 commit, never at a virgin load.           */
        s->metrics.provisionings++;
    }
    res->revision = new_rev;
    rc = set_acts_tail(s);
    if (rc != VDOG_OK) {
        /* The new act IS durable truth (per-op durability), so the
         * RAM record stands; the tail refusal travels, reported.    */
        s->err_code = rc;
        res->applied = 0;
        return rc;
    }
    res->applied = 1;
    s->err_code = VDOG_OK;
    return VDOG_OK;
}

/* §5.5/H2: password-free projection; refuses while not loaded. */
int vdog_settings_view(const vdog_settings_t *s, vdog_settings_view_t *out) {
    if (s == NULL || out == NULL || s->magic != VDOG_SETTINGS_MAGIC) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (s->loaded == 0) {
        return VDOG_ERR_SETTINGS_NOT_LOADED;
    }
    out->sv = s->sv;
    out->revision = s->revision;
    out->provisioned = s->provisioned;
    out->loaded = s->loaded;
    out->profile = s->profile;
    memcpy(out->profile_id, s->profile_id, sizeof(out->profile_id));
    out->mode = s->mode;
    memcpy(out->ssid, s->ssid, sizeof(out->ssid));
    /* R1-F4 (Lead-approved Plan v3 fold-in 5): the projection reports
     * the RAW stored presence bit - what the record CONTAINS - not a
     * mode-filtered "in force" claim. render()/password() carry the
     * same raw bit, so view(), render() and password() can never
     * disagree about whether a credential exists.                     */
    out->has_password = (s->has_password != 0) ? 1 : 0;
    out->preview_enabled = s->preview_enabled;
    memcpy(out->identity_ref, s->identity_ref, sizeof(out->identity_ref));
    out->has_identity_ref = s->has_identity_ref;
    return VDOG_OK;
}

/* The credential door (H1, T-Q2): counted once on success only. */
int vdog_settings_password(vdog_settings_t *s, char *out, size_t cap,
                           uint8_t *out_present) {
    size_t need;
    if (s == NULL || out == NULL || out_present == NULL ||
        s->magic != VDOG_SETTINGS_MAGIC) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out_present = 0u;
    if (s->loaded == 0 || s->has_password == 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    need = strlen(s->password) + 1u;
    if (cap < need) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    memcpy(out, s->password, need);
    s->metrics.secret_reads++;
    *out_present = 1u;
    return VDOG_OK;
}

/* The secrets door (V2-B5/H1): emits the FULL canonical record
 * INCLUDING the password, so every success counts secret_reads (T-M2/
 * T-Q3); refusals move NOTHING and touch no backend (T-R7 - render
 * reads only the loaded RAM record). */
int vdog_settings_render(vdog_settings_t *s, char *out, size_t cap) {
    set_doc_t d;
    size_t need;
    int rc;
    if (s == NULL || out == NULL || s->magic != VDOG_SETTINGS_MAGIC) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (cap == 0u) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    if (s->loaded == 0) {
        return VDOG_ERR_SETTINGS_NOT_LOADED;
    }
    set_doc_of(s, &d);
    /* [T-Q3]/[T-R7]: render into the instance buffer and copy ONLY on
     * success, so a refused render leaves the caller's out EXACTLY as
     * it found it (no partial prefix), and secret_reads moves on an
     * accepted render alone.                                        */
    rc = set_render_doc(&d, s->io_buf, sizeof(s->io_buf));
    if (rc != VDOG_OK) {
        return rc;
    }
    need = strlen(s->io_buf) + 1u;
    if (cap < need) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    memcpy(out, s->io_buf, need);
    s->metrics.secret_reads++;
    return VDOG_OK;
}

/* Last recorded verdict (§5.4). */
int vdog_settings_error(const vdog_settings_t *s, int *code_out) {
    if (s == NULL || code_out == NULL || s->magic != VDOG_SETTINGS_MAGIC) {
        return VDOG_ERR_INVALID_ARG;
    }
    *code_out = s->err_code;
    return VDOG_OK;
}

/* ---------------------------------------------------------------------
 * WP-2a-2: the strict canonical reader (§5.2). Fixed-shape, no
 * recursion, whitespace-free (the canonical render has none: any space
 * is corruption -> DAMAGE). Escapes are the CLOSED pair set: \" and \\
 * ONLY; \u, raw \n, any other backslash, and bytes 0x00..0x1F/0x7F are
 * refused outright - the reader decodes NO \u00XX at all (T-K2).
 * ------------------------------------------------------------------- */
typedef struct {
    const char *p;   /* cursor                       */
    const char *end; /* one past the final byte      */
    int bad;         /* 1 once any face refuses      */
} sj_t;

static void sj_init(sj_t *j, const char *text, size_t len) {
    j->p = text;
    j->end = text + len;
    j->bad = 0;
}

static int sj_lit(sj_t *j, char c) {
    if (j->bad || j->p >= j->end || *j->p != c) {
        j->bad = 1;
        return 0;
    }
    j->p++;
    return 1;
}

/* Optional probe: consumes c when present WITHOUT latching bad (the
 * end-of-object ',' absence is legal, not corruption). */
static int sj_try_lit(sj_t *j, char c) {
    if (!j->bad && j->p < j->end && *j->p == c) {
        j->p++;
        return 1;
    }
    return 0;
}

/* Canonical decimal: '0' or [1-9][0-9]*, no sign, no leading zero, no
 * overflow; the value must end at a delimiter the caller expects. */
static int sj_u64(sj_t *j, uint64_t limit, uint64_t *out) {
    uint64_t v = 0ull;
    int digits = 0;
    if (j->bad || j->p >= j->end) {
        j->bad = 1;
        return 0;
    }
    if (*j->p == '0') {
        j->p++;
        digits = 1;
    } else {
        while (j->p < j->end && *j->p >= '1' && *j->p <= '9') {
            v = v * 10ull + (uint64_t)(*j->p - '0');
            if (v > limit) {
                j->bad = 1;
                return 0;
            }
            j->p++;
            digits = 1;
        }
        /* a '0' among the leading position of a multi-digit number is
         * only illegal as a FIRST char; '10', '100' reach here fine. */
        if (!digits) {
            j->bad = 1;
            return 0;
        }
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
            if (v > (limit - (uint64_t)(*j->p - '0')) / 10ull) {
                j->bad = 1;
                return 0;
            }
            v = v * 10ull + (uint64_t)(*j->p - '0');
            j->p++;
        }
    }
    *out = v;
    return 1;
}

/* Decodes into out (cap bytes incl. NUL); closed escapes only; every
 * decoded byte must be printable 0x20..0x7E. Over-long -> bad. */
static int sj_str(sj_t *j, char *out, size_t cap) {
    size_t n = 0;
    if (!sj_lit(j, '"')) {
        return 0;
    }
    while (j->p < j->end && *j->p != '"') {
        unsigned char c = (unsigned char)*j->p;
        /* [R2-F6] The loader admits EXACTLY the writer's vocabulary:
         * set_printable (patch side) and set_render_doc's escape rule
         * both stop at 0x7E, so DEL (0x7F) and every byte above it are
         * DAMAGE here too - one grammar, one bar. */
        if (c < 0x20u || c > 0x7Eu) {
            /* R1-F6: the EXACT domain set_printable/update enforce —
             * bytes above 0x7E are outside the approved printable
             * ASCII range and make the record DAMAGE, never load.    */
            j->bad = 1;
            return 0;
        }
        if (c == '\\') {
            j->p++;
            if (j->p >= j->end || (*j->p != '"' && *j->p != '\\')) {
                j->bad = 1; /* \u, \n, bare \, / : corruption (T-K2)  */
                return 0;
            }
            c = (unsigned char)*j->p;
        }
        j->p++;
        if (n + 1u >= cap) {
            j->bad = 1;
            return 0;
        }
        if (out != NULL) {
            out[n] = (char)c;
        }
        n++;
    }
    if (!sj_lit(j, '"')) {
        return 0;
    }
    if (out != NULL) {
        out[n] = '\0';
    }
    return 1;
}

static int sj_is_null(sj_t *j) {
    if (!j->bad && (j->end - j->p) >= 4 && memcmp(j->p, "null", 4) == 0) {
        j->p += 4;
        return 1;
    }
    return 0;
}

static int set_doc_reset(set_doc_t *d) {
    memset(d, 0, sizeof(*d));
    d->mode = VDOG_SETTINGS_MODE_OFF;
    return 1;
}

static int str_eq(const char *a, const char *b) { return strcmp(a, b) == 0; }

static int charset_simple(const char *s, int allow_colon) {
    size_t n = 0;
    for (; *s != '\0'; s++, n++) {
        unsigned char c = (unsigned char)*s;
        int ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                 (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '-';
        if (allow_colon) {
            ok = ok || c == ':';
        }
        if (!ok) {
            return 0;
        }
    }
    return n;
}

/* ck/crc32 convention (D-10, B2-1): the text ends with the EXACT
 * suffix ,"crc32":"hhhhhhhh"} and the 8 lowercase hex equal
 * CRC-32/ISO-HDLC over every byte BEFORE the suffix. Returns 1 and the
 * prefix length (bytes before ,"crc32":) on a valid seal. */
static int set_seal_ok(const char *text, size_t *prefix_out) {
    size_t len = strlen(text);
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    size_t i;
    if (len < 20u) {
        return 0;
    }
    if (memcmp(text + len - 20u, ",\"crc32\":\"", 10u) != 0 ||
        memcmp(text + len - 2u, "\"}", 2u) != 0) {
        return 0;
    }
    *prefix_out = len - 20u;
    memcpy(hex, text + len - 10u, 8u);
    hex[8] = '\0';
    for (i = 0; i < 8u; i++) {
        if (!((hex[i] >= '0' && hex[i] <= '9') ||
              (hex[i] >= 'a' && hex[i] <= 'f'))) {
            return 0;
        }
    }
    {
        char want[VDOG_CRC32_HEX_CHARS + 1u];
        vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)text, *prefix_out),
                          want);
        return memcmp(want, hex, 9u) == 0;
    }
}

static int sj_key(sj_t *j, char *kbuf, size_t cap) {
    if (!sj_str(j, kbuf, cap)) {
        return 0;
    }
    return sj_lit(j, ':');
}

/* network: {"mode":"sta|ap|off","ssid":str|null,"password":str?} */
static int set_parse_network(sj_t *j, set_doc_t *d) {
    char k[48];
    unsigned seen = 0u;
    if (!sj_lit(j, '{')) {
        return 0;
    }
    do {
        if (!sj_key(j, k, sizeof(k))) {
            return 0;
        }
        if (str_eq(k, "mode") && (seen & 1u) == 0u) {
            char m[8];
            seen |= 1u;
            if (!sj_str(j, m, sizeof(m))) {
                return 0;
            }
            if (str_eq(m, "sta")) {
                d->mode = VDOG_SETTINGS_MODE_STA;
            } else if (str_eq(m, "ap")) {
                d->mode = VDOG_SETTINGS_MODE_AP;
            } else if (str_eq(m, "off")) {
                d->mode = VDOG_SETTINGS_MODE_OFF;
            } else {
                j->bad = 1;
                return 0;
            }
        } else if (str_eq(k, "ssid") && (seen & 2u) == 0u) {
            seen |= 2u;
            if (sj_is_null(j)) {
                d->ssid_is_null = 1;
            } else if (!sj_str(j, d->ssid, sizeof(d->ssid))) {
                return 0;
            }
        } else if (str_eq(k, "password") && (seen & 4u) == 0u) {
            seen |= 4u;
            if (!sj_str(j, d->password, sizeof(d->password))) {
                return 0;
            }
            d->has_password = 1;
        } else {
            j->bad = 1; /* unknown or duplicate member */
            return 0;
        }
    } while (sj_try_lit(j, ','));
    return sj_lit(j, '}') && (seen & 3u) == 3u;
}

/* profile: v1 {"profile_id":...,"width":..,"height":..,"fps":..,
 * "jpeg_quality":..}; v0 omits profile_id. */
static int set_parse_profile(sj_t *j, set_doc_t *d, int want_pid) {
    char k[48];
    unsigned seen = 0u;
    uint64_t v;
    if (!sj_lit(j, '{')) {
        return 0;
    }
    do {
        if (!sj_key(j, k, sizeof(k))) {
            return 0;
        }
        if (str_eq(k, "profile_id") && want_pid && (seen & 1u) == 0u) {
            seen |= 1u;
            if (!sj_str(j, d->profile_id, sizeof(d->profile_id))) {
                return 0;
            }
            if (!charset_simple(d->profile_id, 0)) {
                j->bad = 1;
                return 0;
            }
            d->has_profile_id = 1;
        } else if (str_eq(k, "width") && (seen & 2u) == 0u) {
            seen |= 2u;
            if (!sj_u64(j, 1600ull, &v)) {
                return 0;
            }
            d->profile.width = (uint32_t)v;
        } else if (str_eq(k, "height") && (seen & 4u) == 0u) {
            seen |= 4u;
            if (!sj_u64(j, 1600ull, &v)) {
                return 0;
            }
            d->profile.height = (uint32_t)v;
        } else if (str_eq(k, "fps") && (seen & 8u) == 0u) {
            seen |= 8u;
            if (!sj_u64(j, 30ull, &v)) {
                return 0;
            }
            d->profile.fps = (uint32_t)v;
        } else if (str_eq(k, "jpeg_quality") && (seen & 16u) == 0u) {
            seen |= 16u;
            if (!sj_u64(j, 0xFFFFFFFFull, &v)) {
                return 0;
            }
            d->profile.jpeg_quality = (uint32_t)v;
        } else {
            j->bad = 1;
            return 0;
        }
    } while (sj_try_lit(j, ','));
    return sj_lit(j, '}') && (seen & (want_pid ? 0x1Fu : 0x1Eu)) ==
           (want_pid ? 0x1Fu : 0x1Eu);
}

/* The whole canonical record: seal FIRST (B2-1), then the prefix. Key
 * ORDER is fixed (§5.2): the walk demands the canonical sequence, so a
 * reorder is corruption like any other parse failure. Returns 1 plus
 * has_sv/sv so the tree can answer 2.1/2.2/2.5 in its own order. */
static int set_member(sj_t *j, char *k, size_t kcap, const char *want) {
    return sj_key(j, k, kcap) && str_eq(k, want);
}

static int set_parse(const char *text, set_doc_t *d) {
    size_t prefix;
    sj_t j;
    char k[48];
    uint64_t v;
    int v1;
    if (!set_doc_reset(d) || !set_seal_ok(text, &prefix)) {
        return 0;
    }
    sj_init(&j, text, prefix);
    if (!sj_lit(&j, '{')) {
        return 0;
    }
    if (!sj_key(&j, k, sizeof(k))) {
        return 0;
    }
    v1 = str_eq(k, "sv");
    if (!v1 && !str_eq(k, "v")) {
        return 0;
    }
    if (v1) {
        if (!sj_u64(&j, 0xFFFFFFFFull, &v)) {
            return 0;
        }
        d->sv = (uint32_t)v;
        d->has_sv = 1;
        if (!sj_lit(&j, ',') || !set_member(&j, k, sizeof(k), "rev") ||
            !sj_u64(&j, VDOG_SEG_UINT53_MAX, &v)) {
            return 0;
        }
        d->rev = v;
    } else {
        if (!sj_u64(&j, 1ull, &v) || v != 1ull) {
            return 0; /* v0 stamp is EXACTLY "v":1 (H5) */
        }
        if (!sj_lit(&j, ',') || !set_member(&j, k, sizeof(k), "rev") ||
            !sj_u64(&j, VDOG_SEG_UINT53_MAX, &v)) {
            return 0;
        }
        d->rev = v;
    }
    if (!sj_lit(&j, ',') || !set_member(&j, k, sizeof(k), "profile") ||
        !set_parse_profile(&j, d, v1)) {
        return 0;
    }
    if (!sj_lit(&j, ',') || !set_member(&j, k, sizeof(k), "network") ||
        !set_parse_network(&j, d)) {
        return 0;
    }
    if (v1) {
        if (!sj_lit(&j, ',') ||
            !set_member(&j, k, sizeof(k), "preview_enabled") ||
            !sj_u64(&j, 1ull, &v)) {
            return 0;
        }
        d->preview = (uint32_t)v;
        d->has_preview = 1;
        if (!sj_lit(&j, ',') || !set_member(&j, k, sizeof(k), "identity_ref")) {
            return 0;
        }
        if (sj_is_null(&j)) {
            d->ref_is_null = 1;
        } else if (!sj_str(&j, d->identity_ref, sizeof(d->identity_ref)) ||
                   !set_ref_ok(d->identity_ref)) {
            return 0; /* the SAME validator the patch gate applies     */
        }
        d->has_identity_ref = 1;
    }
    /* The prefix excludes the record's own closing brace: it lives at
     * the tail of the ,"crc32":"hhhhhhhh"} suffix (D-10, plan :687 and
     * vdog_catalog.c CAT_NEEDLE_CRC), so the walk must STOP exactly
     * at the prefix end - no '}' byte is expected here. */
    if (j.p != j.end) {
        return 0;
    }
    /* §5.3 domains the shape walk cannot refuse by limit alone. */
    if (d->profile.width == 0u || d->profile.height == 0u ||
        d->profile.fps == 0u) {
        return 0;
    }
    if (d->mode == VDOG_SETTINGS_MODE_STA &&
        (d->ssid_is_null || d->ssid[0] == '\0')) {
        return 0; /* ssid REQUIRED 1..32 when mode == sta (:1210-1218) */
    }
    if (d->has_password) {
        size_t n = strlen(d->password);
        if (n < 8u || n > VDOG_SETTINGS_PASSWORD_MAX) {
            return 0;
        }
    }
    return 1;
}

/* ---------------------------------------------------------------------
 * Canonical render (§5.2): fixed member order, closed escaping (only
 * " and \ are escaped), CRC-32 sealed before the ,"crc32":" suffix.
 * Every byte the reader accepts, the writer reproduces byte-exactly.
 * ------------------------------------------------------------------- */
typedef struct {
    char *p;
    size_t n;
    size_t cap; /* bytes available incl. NUL */
    int over;
} sb_t;

static void sb_init(sb_t *b, char *out, size_t cap) {
    b->p = out;
    b->n = 0;
    b->cap = cap;
    b->over = 0;
}

static void sb_raw(sb_t *b, const char *s, size_t n) {
    if (b->n + n >= b->cap) {
        b->over = 1;
        return;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
}

static void sb_lit(sb_t *b, const char *s) { sb_raw(b, s, strlen(s)); }

static void sb_ch(sb_t *b, char c) { sb_raw(b, &c, 1u); }

static void sb_u64(sb_t *b, uint64_t v) {
    char tmp[21];
    int i = 0;
    do {
        tmp[i++] = (char)('0' + (int)(v % 10ull));
        v /= 10ull;
    } while (v != 0ull);
    while (i > 0) {
        char c = tmp[--i];
        sb_raw(b, &c, 1u);
    }
}

/* Escaped JSON string: " and \ get their canonical pairs; bytes are
 * already restricted to 0x20..0x7E by every producing face. */
static void sb_json_str(sb_t *b, const char *s) {
    sb_ch(b, '"');
    for (; *s != '\0'; s++) {
        if (*s == '"' || *s == '\\') {
            sb_ch(b, '\\');
        }
        sb_ch(b, *s);
    }
    sb_ch(b, '"');
}

/* Render d as the v1 canonical record, seal included (the render always
 * states sv = VDOG_SETTINGS_SCHEMA_VERSION: the v0 shape is only ever
 * READ, never written back unchanged - migration completes to v1).
 * Returns VDOG_OK or BUFFER_TOO_SMALL; never exceeds cap bytes incl NUL. */
static int set_render_doc(const set_doc_t *d, char *out, size_t cap) {
    sb_t b;
    size_t seal_at;
    char hex[VDOG_CRC32_HEX_CHARS + 1u];
    sb_init(&b, out, cap);
    sb_lit(&b, "{\"sv\":");
    sb_u64(&b, (uint64_t)VDOG_SETTINGS_SCHEMA_VERSION);
    sb_lit(&b, ",\"rev\":");
    sb_u64(&b, d->rev);
    sb_lit(&b, ",\"profile\":{\"profile_id\":");
    sb_json_str(&b, d->profile_id);
    sb_lit(&b, ",\"width\":");
    sb_u64(&b, d->profile.width);
    sb_lit(&b, ",\"height\":");
    sb_u64(&b, d->profile.height);
    sb_lit(&b, ",\"fps\":");
    sb_u64(&b, d->profile.fps);
    sb_lit(&b, ",\"jpeg_quality\":");
    sb_u64(&b, d->profile.jpeg_quality);
    sb_lit(&b, "},\"network\":{\"mode\":");
    sb_json_str(&b, (d->mode == VDOG_SETTINGS_MODE_STA)
                       ? "sta"
                       : ((d->mode == VDOG_SETTINGS_MODE_AP) ? "ap" : "off"));
    sb_ch(&b, ',');
    sb_lit(&b, "\"ssid\":");
    if (d->ssid_is_null) {
        sb_lit(&b, "null");
    } else {
        sb_json_str(&b, d->ssid);
    }
    if (d->has_password) {
        sb_lit(&b, ",\"password\":");
        sb_json_str(&b, d->password);
    }
    sb_lit(&b, "},\"preview_enabled\":");
    sb_u64(&b, d->preview);
    sb_lit(&b, ",\"identity_ref\":");
    if (d->ref_is_null) {
        sb_lit(&b, "null");
    } else {
        sb_json_str(&b, d->identity_ref);
    }
    if (b.over) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    b.p[b.n] = '\0';
    seal_at = b.n; /* prefix BEFORE ,"crc32":" (D-10) */
    sb_lit(&b, ",\"crc32\":\"");
    vdog_crc32_to_hex(vdog_crc32_buf((const uint8_t *)b.p, seal_at), hex);
    sb_lit(&b, hex);
    sb_lit(&b, "\"}");
    if (b.over) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    b.p[b.n] = '\0';
    return VDOG_OK;
}

/* Backend faces, all counted HERE (audit fold-in 6): ANY negative
 * answer from any of the four faces bumps backend_failures exactly
 * once, adapter refusals included. */
static int bk_load(vdog_settings_t *s, const char *key, char *buf,
                   uint8_t *found) {
    int rc = s->backend.load(s->backend.ctx, VDOG_SETTINGS_NAMESPACE, key,
                             buf, found);
    if (rc != VDOG_OK) {
        s->metrics.backend_failures++;
    }
    return rc;
}

static int bk_store(vdog_settings_t *s, const char *key, const char *text) {
    int rc = s->backend.store(s->backend.ctx, VDOG_SETTINGS_NAMESPACE, key,
                              text);
    if (rc != VDOG_OK) {
        s->metrics.backend_failures++;
    }
    return rc;
}

static int bk_erase(vdog_settings_t *s, const char *key) {
    int rc = s->backend.erase(s->backend.ctx, VDOG_SETTINGS_NAMESPACE, key);
    if (rc != VDOG_OK) {
        s->metrics.backend_failures++;
    }
    return rc;
}

static int bk_commit(vdog_settings_t *s) {
    int rc = s->backend.commit(s->backend.ctx, VDOG_SETTINGS_NAMESPACE);
    if (rc != VDOG_OK) {
        s->metrics.backend_failures++;
    }
    return rc;
}
