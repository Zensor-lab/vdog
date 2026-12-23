/*
 * vdog_settings - Stage 1.9 durable device settings (plan
 * docs/plans/1.9-assignment.md §5). ONE canonical one-line JSON record
 * over a durable key-value backend named only through the vtable below:
 * the module reads no card, owns no clock, persists nothing outside the
 * four vtable faces, and carries ZERO file-scope mutable state (D-1).
 * Durability is PER OP (V2-B2): every accepted store/erase is durable at
 * the call; commit() is the vtable's flush face and the pinned backend
 * treats it as a no-op witness (§5.4).
 */
#ifndef VDOG_SETTINGS_H
#define VDOG_SETTINGS_H

#include <stddef.h>
#include <stdint.h>

/* Build-time pin primitive (Q10). GCC's C++ front end has no
 * _Static_assert KEYWORD (Apple clang's does — the hosted g++ caught
 * what every local build hid), so C++ TUs get the keyword-shaped
 * static_assert and C11 keeps _Static_assert verbatim. */
#if defined(__cplusplus)
#define VDOG_SETTINGS_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define VDOG_SETTINGS_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Durable key triple (§5.1) and the schema stamp (D-10). */
#define VDOG_SETTINGS_NAMESPACE "vdog"
#define VDOG_SETTINGS_KEY_ACT "act"
#define VDOG_SETTINGS_KEY_STG "stg"
#define VDOG_SETTINGS_KEY_CK "ck"
#define VDOG_SETTINGS_SCHEMA_VERSION 1u

/* Sizes (§5.1): the canonical record is one line, no NUL counted. */
#define VDOG_SETTINGS_TEXT_MAX 1024u
#define VDOG_SETTINGS_SSID_MAX 32u
#define VDOG_SETTINGS_PASSWORD_MAX 63u /* WPA2-PSK 8..63; the clear form
                                        * ERASES the member (V2-B6)      */
#define VDOG_SETTINGS_PROFILE_ID_MAX 40u /* Q3/Lead disclosure ruling    */
#define VDOG_SETTINGS_REF_MAX 64u        /* identity_ref, Q6 ruling      */
#define VDOG_SETTINGS_STACK_MAX 1024u    /* per-function stack-usage bar */

/* The eight settings codes (§8.3). Caller-buffer refusals are the
 * shipped VDOG_ERR_BUFFER_TOO_SMALL (-2); NULLs are VDOG_ERR_INVALID_ARG
 * (-1); neither is re-declared here. -160 and -169 stay reserved-unused.
 */
#define VDOG_ERR_SETTINGS_DAMAGE (-161)      /* durable bytes failed
                                              * integrity              */
#define VDOG_ERR_SETTINGS_NOT_LOADED (-162) /* any query while !loaded */
#define VDOG_ERR_SETTINGS_BACKEND (-163)    /* transport refusal       */
#define VDOG_ERR_SETTINGS_UNSUPPORTED (-164)/* durable sv AHEAD: zero
                                              * erasure (T-L4)         */
#define VDOG_ERR_SETTINGS_MIGRATION (-165)  /* EXPLICIT sv below the
                                              * shipped schema (H5)    */
#define VDOG_ERR_SETTINGS_FULL (-166)       /* the DURABLE store
                                              * refused; never a caller
                                              * buffer (M1)            */
#define VDOG_ERR_SETTINGS_CONFLICT (-167)   /* CAS mismatch; result
                                              * carries current rev    */
#define VDOG_ERR_SETTINGS_RANGE (-168)      /* patch/domain refusal:
                                              * ZERO writes (D-14)     */

/* network.mode values (§5.3): exactly these three, text-mapped at the
 * codec as "sta" / "ap" / "off". */
#define VDOG_SETTINGS_MODE_STA 0
#define VDOG_SETTINGS_MODE_AP 1
#define VDOG_SETTINGS_MODE_OFF 2

/* result.changed_bits (§5.5): each member sets its own bit ONLY when
 * this update actually changed it (T-P5 bit independence). */
#define VDOG_SETTINGS_CHANGED_PROFILE 1u
#define VDOG_SETTINGS_CHANGED_PROFILE_ID 2u
#define VDOG_SETTINGS_CHANGED_SSID 4u
#define VDOG_SETTINGS_CHANGED_PASSWORD 8u
#define VDOG_SETTINGS_CHANGED_PREVIEW 16u
#define VDOG_SETTINGS_CHANGED_REF 32u

/* result.rollover_reason (§5.5, Q8): clock_change wins over profile. */
#define VDOG_SETTINGS_ROLLOVER_NONE 0
#define VDOG_SETTINGS_ROLLOVER_CLOCK 1
#define VDOG_SETTINGS_ROLLOVER_PROFILE 2

#define VDOG_SETTINGS_MAGIC 0x56535447u /* "VSTG", stamped by init      */

/* The profile the recorder consumes: EXACTLY the four numerics
 * vdog_segment_config_t carries (vdog_segment.h:196-198), uint32_t
 * end-to-end (B6-2), plus the opaque profile_id at the patch/view face. */
typedef struct {
    uint32_t width;        /* 1..1600 (device-v1.yaml:1191-1194)        */
    uint32_t height;       /* 1..1600 (:1195-1198)                      */
    uint32_t fps;          /* 1..30   (:1199-1202)                      */
    uint32_t jpeg_quality; /* 0..UINT32_MAX, NOT UINT53 (:1180-1203)    */
} vdog_settings_profile_t;

/* The network face a patch carries: mode + ssid. The password field of
 * vdog_settings_patch_t is consulted ONLY under has_password (H2). */
typedef struct {
    int mode;                            /* VDOG_SETTINGS_MODE_*        */
    char ssid[VDOG_SETTINGS_SSID_MAX + 1u]; /* printable 0x20..0x7E     */
} vdog_settings_net_t;

/* The durable key-value face (§5.1): four REQUIRED members + ctx. An
 * ABSENT key is an ANSWER: load returns VDOG_OK with *out_found = 0
 * (V2-B7: there is NO NOT_FOUND face anywhere in this module). text_out
 * is a caller buffer of >= VDOG_SETTINGS_TEXT_MAX + 1 bytes; the
 * backend's cap counts the NUL, both at the fake and at the real store
 * (B3-2). Every face returns VDOG_OK or a negative vdog code.          */
typedef struct { /* one durable key-value face, all REQUIRED            */
    int (*load)(void *ctx, const char *ns, const char *key,
                char *text_out, uint8_t *out_found);
    int (*store)(void *ctx, const char *ns, const char *key,
                 const char *text);
    int (*erase)(void *ctx, const char *ns, const char *key);
    int (*commit)(void *ctx, const char *ns); /* flush this ns          */
    void *ctx;
} vdog_settings_backend_t;

/* RAM-only metrics ledger (Q10 amendment, §9.3): EXACTLY these ten
 * counters, each a uint64_t, total 80 bytes. Each moves only under its
 * named pose (T-M1); secret_reads counts password() AND render() only
 * (T-M2/T-Q3). */
typedef struct {
    uint64_t load_attempts;      /* vdog_settings_load() entries        */
    uint64_t adopt_after_crash;  /* tree 3.1 licence adoptions          */
    uint64_t residue_cleaned;    /* tree 2.4 / 3.3 cleanups (M2 10th)   */
    uint64_t repairs;            /* v0 -> v1 repair writes (T-O1)       */
    uint64_t migrations;         /* migrations run (absent sv, T-O1)    */
    uint64_t provisionings;      /* rev 0 -> 1 first commits (T-J2)     */
    uint64_t cas_conflicts;      /* revision mismatch specifically     */
    uint64_t cas_refusals;       /* structural refuse-before-write     */
    uint64_t backend_failures;   /* ANY negative backend answer (§7.2)  */
    uint64_t secret_reads;       /* password() + render() successes     */
} vdog_settings_metrics_t;

VDOG_SETTINGS_STATIC_ASSERT(sizeof(vdog_settings_metrics_t) == 80u,
                            "settings metrics are ten uint64_t = 80 B (Q10)");

/* The caller-owned instance (§5.1/B4): it owns its ONLY scratch, the
 * 1025-byte io_buf. No function ever puts a char[1025] on the stack. */
typedef struct {
    uint32_t magic;                 /* VDOG_SETTINGS_MAGIC after init   */
    uint32_t sv;                    /* schema version of the loaded doc */
    uint64_t revision;              /* durable rev; CAS ruler base      */
    int loaded;                     /* 1 = RAM record published         */
    int provisioned;                /* 0 until the first rev 0 -> 1     */
    int err_code;                   /* last load/update verdict (§5.4)  */
    vdog_settings_backend_t backend; /* copy of the caller's vtable     */
    vdog_settings_profile_t profile; /* §5.3 domains at rest            */
    char profile_id[VDOG_SETTINGS_PROFILE_ID_MAX + 1u];
    int mode;                       /* VDOG_SETTINGS_MODE_*             */
    char ssid[VDOG_SETTINGS_SSID_MAX + 1u];
    int has_password;               /* presence ONLY; never bytes out  */
    char password[VDOG_SETTINGS_PASSWORD_MAX + 1u];
    int preview_enabled;            /* Q7 default 0                     */
    char identity_ref[VDOG_SETTINGS_REF_MAX + 1u]; /* "" = null         */
    int has_identity_ref;
    vdog_settings_metrics_t metrics; /* the only counters that exist    */
    char io_buf[VDOG_SETTINGS_TEXT_MAX + 1u]; /* B4: the one scratch    */
} vdog_settings_t;

/* The update request (§5.5). Each has_* selects its member; members
 * not selected are preserved byte-for-byte (T-P5). The password field
 * is read ONLY under has_password; clear_password ERASES the member
 * (§5.6). Unknown combinations -> RANGE with ZERO writes (D-14).      */
typedef struct {
    int has_profile;
    int has_profile_id;
    int has_network;   /* mode + ssid together (one network document)   */
    int has_password;  /* legal only when the EFFECTIVE mode is "sta"  */
    int clear_password;/* legal only when the EFFECTIVE mode is ! sta  */
    int has_preview;
    int has_identity_ref; /* "" selects null (identity_ref absent)     */
    uint64_t expected_revision; /* CAS ruler, uint64 (V2-B7, Q9)       */
    vdog_settings_profile_t profile; /* used iff has_profile           */
    char profile_id[VDOG_SETTINGS_PROFILE_ID_MAX + 1u];
    vdog_settings_net_t network;     /* used iff has_network           */
    char password[VDOG_SETTINGS_PASSWORD_MAX + 1u]; /* iff has_password */
    uint8_t preview_enabled;         /* 0 or 1, iff has_preview        */
    char identity_ref[VDOG_SETTINGS_REF_MAX + 1u]; /* "" = null        */
} vdog_settings_patch_t;

/* The update verdict (§5.5/H2). On a CAS conflict applied = 0 and
 * revision carries the CURRENT DURABLE revision (re-read through the
 * backend with ZERO writes, D-13/T-P1). rollover_needed pairs with
 * rollover_reason: clock changes win over settings changes (Q8).      */
typedef struct {
    int applied;                     /* 0 = refused with ZERO writes    */
    uint64_t revision;               /* new rev on OK; CURRENT on CAS   */
    int rollover_needed;             /* 1 => caller rolls the segment   */
    int rollover_reason;             /* ROLLOVER_NONE/_CLOCK/_PROFILE   */
    uint32_t changed_bits;           /* VDOG_SETTINGS_CHANGED_* mask    */
} vdog_settings_update_result_t;

/* The password-free view (§5.5/H2): EVERY field below is filled on
 * success; has_password exposes PRESENCE only, never bytes. A null
 * identity_ref renders empty with has_identity_ref = 0.               */
typedef struct {
    uint32_t sv;
    uint64_t revision;               /* uint64 (fold-in 1): UInt53-wide */
    int provisioned;
    int loaded;
    vdog_settings_profile_t profile;
    char profile_id[VDOG_SETTINGS_PROFILE_ID_MAX + 1u];
    int mode;
    char ssid[VDOG_SETTINGS_SSID_MAX + 1u];
    int has_password;                /* presence ONLY, never bytes     */
    int preview_enabled;             /* Q7 ruling                       */
    char identity_ref[VDOG_SETTINGS_REF_MAX + 1u];
    int has_identity_ref;
} vdog_settings_view_t;

/* Stamp the instance: zeroes it, stamps magic, copies the backend and
 * starts loaded = 0 / rev = 0 / provisioned = 0. NULL s/bk or a NULL
 * backend method -> VDOG_ERR_INVALID_ARG, zero writes (T-B1 shape;
 * V2-H5: a half vtable is INVALID_ARG, never -164). No deinit: the
 * instance is plain caller memory; init twice on one instance is legal
 * and leaves the SECOND init's state (D-1: no singleton).             */
int vdog_settings_init(vdog_settings_t *s,
                       const vdog_settings_backend_t *bk);

/* The ONE ordered load tree (§5.4, S-1..S-12) over the durable triple.
 * VDOG_OK on every success path (valid v1, adoption, EMPTY defaults);
 * refusals leave loaded = 0 with ZERO backend mutations and record the
 * verdict in the instance for vdog_settings_error().                  */
int vdog_settings_load(vdog_settings_t *s);

/* Validate-before-write patch through the NINE ACTS (§5.4):
 * store(stg); commit(); store(ck); commit(); store(act); commit();
 * erase(ck); erase(stg); commit(). A refusal of acts 1-5 rolls back
 * in-call (erase(ck); erase(stg); commit()) and keeps the previous
 * loaded view (T-N1/T-N3). NULL s/patch/res -> INVALID_ARG.           */
int vdog_settings_update(vdog_settings_t *s,
                         const vdog_settings_patch_t *patch,
                         vdog_settings_update_result_t *res);

/* Password-free projection (§5.5/H2). NULL s/out -> INVALID_ARG;
 * loaded == 0 -> VDOG_ERR_SETTINGS_NOT_LOADED with out untouched.     */
int vdog_settings_view(const vdog_settings_t *s,
                       vdog_settings_view_t *out);

/* The credential door (V2-B7 shape, H1: non-const s — a success
 * bumps metrics.secret_reads exactly once). With a stored password:
 * copies exact bytes + NUL, returns VDOG_OK and *out_present = 1; an
 * undersized cap -> VDOG_ERR_BUFFER_TOO_SMALL, out untouched. With NO
 * stored password: VDOG_ERR_INVALID_ARG, *out_present = 0, out
 * untouched, counter unmoved (T-Q2). NULL args -> INVALID_ARG.        */
int vdog_settings_password(vdog_settings_t *s, char *out, size_t cap,
                           uint8_t *out_present);

/* The FULL canonical record door (V2-B5 flip, §5.5): CARRIES the
 * password bytes and is therefore counted in secret_reads like
 * password(); the internal codec update() uses is separate and never
 * counts (T-Q3). cap < needed + 1 -> VDOG_ERR_BUFFER_TOO_SMALL with
 * out untouched and NO backend traffic (T-R7). NULL -> INVALID_ARG.   */
int vdog_settings_render(vdog_settings_t *s, char *out, size_t cap);

/* The last recorded verdict (§5.4): NULL s/code_out -> INVALID_ARG;
 * otherwise *code_out receives the instance's last load/update code.  */
int vdog_settings_error(const vdog_settings_t *s, int *code_out);

#ifdef __cplusplus
}
#endif

#endif /* VDOG_SETTINGS_H */
