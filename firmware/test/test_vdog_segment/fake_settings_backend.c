/*
 * fake_settings_backend implementation (§5.8). PER-OP durability: an
 * accepted store/erase lands on the durable keyring at the call;
 * commit() answers a scripted code (VDOG_OK by default), counts one
 * op, and persists nothing. crash_after(n) refuses every act AFTER the
 * n-th accepted one, freezing the keyring at that exact state.
 */
#ifndef ESP_PLATFORM

#include <string.h>

#include "fake_settings_backend.h"

#include "vdog_core.h"

static char s_buf[FAKE_SB_KEYS][VDOG_SETTINGS_TEXT_MAX + 1u];
static uint8_t s_present[FAKE_SB_KEYS];
static int s_fail_store[FAKE_SB_KEYS];
static int s_fail_erase[FAKE_SB_KEYS];
static int s_fail_load[FAKE_SB_KEYS];
static int s_commit_rc;
static long s_commit_at;      /* Nth commit refuses once; 0 = off      */
static long s_commit_seen;    /* commits since the knob was armed      */
static int s_full_on;
static long s_acts;           /* accepted store+erase acts so far     */
static long s_crash_n = -1;   /* freeze AFTER this many acts, -1 = off */
static long s_acts9;          /* accepted NINE-ACT acts (incl commits) */
static long s_crash9_n = -1;  /* freeze AFTER this many, -1 = off [R2] */
static long s_ops[4][4];      /* op x key census; key 3 = all keys     */

static int key_idx(const char *key) {
    if (strcmp(key, VDOG_SETTINGS_KEY_ACT) == 0) {
        return 0;
    }
    if (strcmp(key, VDOG_SETTINGS_KEY_STG) == 0) {
        return 1;
    }
    if (strcmp(key, VDOG_SETTINGS_KEY_CK) == 0) {
        return 2;
    }
    return -1;
}

static void bill(int op, int idx) {
    if (idx != 3) {
        s_ops[op][3]++; /* the all-keys bucket counts each op ONCE     */
    }
    if (idx >= 0) {
        s_ops[op][idx]++;
    }
}

static int sb_load(void *ctx, const char *ns, const char *key, char *out,
                   uint8_t *out_found) {
    int idx;
    (void)ctx;
    (void)ns;
    if (key == NULL || out == NULL || out_found == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    idx = key_idx(key);
    if (idx < 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    bill(0, idx);
    if (s_fail_load[idx] != 0) {
        int rc = s_fail_load[idx];
        s_fail_load[idx] = 0;
        return rc; /* transport refusal (NOT an absent answer) */
    }
    if (s_present[idx] == 0u) {
        out[0] = '\0'; /* absent is an ANSWER, not a fault (V2-B7) */
        *out_found = 0u;
        return VDOG_OK;
    }
    strcpy(out, s_buf[idx]);
    *out_found = 1u;
    return VDOG_OK;
}

static int sb_store(void *ctx, const char *ns, const char *key,
                    const char *text) {
    int idx;
    (void)ctx;
    (void)ns;
    if (key == NULL || text == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    idx = key_idx(key);
    if (idx < 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    bill(1, idx);
    if (s_crash9_n >= 0 && s_acts9 >= s_crash9_n) {
        return VDOG_ERR_SETTINGS_BACKEND; /* [R2-F11a] nine-act freeze  */
    }
    if (s_crash_n >= 0 && s_acts >= s_crash_n) {
        return VDOG_ERR_SETTINGS_BACKEND;
    }
    if (s_full_on) {
        return VDOG_ERR_SETTINGS_FULL;
    }
    if (s_fail_store[idx] != 0) {
        int rc = s_fail_store[idx];
        s_fail_store[idx] = 0;
        return rc;
    }
    if (strlen(text) > VDOG_SETTINGS_TEXT_MAX) {
        return VDOG_ERR_SETTINGS_FULL;
    }
    strcpy(s_buf[idx], text); /* durable AT THE CALL (V2-B2) */
    s_present[idx] = 1u;
    s_acts++;
    s_acts9++;
    return VDOG_OK;
}

static int sb_erase(void *ctx, const char *ns, const char *key) {
    int idx;
    (void)ctx;
    (void)ns;
    if (key == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    idx = key_idx(key);
    if (idx < 0) {
        return VDOG_ERR_INVALID_ARG;
    }
    bill(2, idx);
    if (s_crash9_n >= 0 && s_acts9 >= s_crash9_n) {
        return VDOG_ERR_SETTINGS_BACKEND; /* [R2-F11a] nine-act freeze  */
    }
    if (s_crash_n >= 0 && s_acts >= s_crash_n) {
        return VDOG_ERR_SETTINGS_BACKEND;
    }
    if (s_fail_erase[idx] != 0) {
        int rc = s_fail_erase[idx];
        s_fail_erase[idx] = 0;
        return rc;
    }
    s_buf[idx][0] = '\0'; /* idempotent: absent erases OK */
    s_present[idx] = 0u;
    s_acts++;
    s_acts9++;
    return VDOG_OK;
}

static int sb_commit(void *ctx, const char *ns) {
    (void)ctx;
    (void)ns;
    bill(3, 3);
    if (s_crash9_n >= 0 && s_acts9 >= s_crash9_n) {
        return VDOG_ERR_SETTINGS_BACKEND; /* [R2-F11a] nine-act freeze  */
    }
    s_commit_seen++;
    if (s_commit_at > 0 && s_commit_seen == s_commit_at) {
        s_commit_at = 0; /* the Nth commit refuses ONCE (S-family)     */
        return VDOG_ERR_SETTINGS_BACKEND;
    }
    if (s_commit_rc != 0) {
        int rc = s_commit_rc;
        s_commit_rc = 0;
        return rc;
    }
    s_acts9++; /* a commit is an ACT of the nine-act protocol [R2-F11a] */
    return VDOG_OK; /* the pinned no-op witness */
}

void fake_sb_init(vdog_settings_backend_t *bk) {
    memset(s_buf, 0, sizeof(s_buf));
    memset(s_present, 0, sizeof(s_present));
    memset(s_fail_store, 0, sizeof(s_fail_store));
    memset(s_fail_erase, 0, sizeof(s_fail_erase));
    memset(s_fail_load, 0, sizeof(s_fail_load));
    memset(s_ops, 0, sizeof(s_ops));
    s_commit_rc = 0;
    s_commit_at = 0;
    s_commit_seen = 0;
    s_full_on = 0;
    s_acts = 0;
    s_crash_n = -1;
    s_acts9 = 0;
    s_crash9_n = -1;
    if (bk != NULL) {
        bk->load = sb_load;
        bk->store = sb_store;
        bk->erase = sb_erase;
        bk->commit = sb_commit;
        bk->ctx = NULL;
    }
}

void fake_sb_fail_store(int idx, int code) {
    if (idx >= 0 && idx < (int)FAKE_SB_KEYS) {
        s_fail_store[idx] = code;
    }
}

void fake_sb_fail_erase(int idx, int code) {
    if (idx >= 0 && idx < (int)FAKE_SB_KEYS) {
        s_fail_erase[idx] = code;
    }
}

void fake_sb_fail_load(int idx, int code) {
    if (idx >= 0 && idx < (int)FAKE_SB_KEYS) {
        s_fail_load[idx] = code;
    }
}

void fake_sb_commit_rc(int code) { s_commit_rc = code; }

void fake_sb_commit_fail_at(long n) {
    s_commit_seen = 0;
    s_commit_at = (n > 0) ? n : 0;
}
void fake_sb_full(int on) { s_full_on = on; }
void fake_sb_crash_after(long n) { s_crash_n = n; }

/* [R2-F11a] Freeze the keyring exactly as it stood after N accepted
 * NINE-ACT acts - store, erase AND commit, counted in protocol order
 * 1..9 (later acts refuse VDOG_ERR_SETTINGS_BACKEND and mutate
 * nothing): "crash immediately after THIS act" for EVERY one of the
 * nine points, refused acts uncounted. n < 0 clears; n = 0 refuses
 * from the very first act. */
void fake_sb_crash_after9(long n) {
    s_crash9_n = n;
    s_acts9 = 0;
}

int fake_sb_poison(int idx, const char *text) {
    if (idx < 0 || idx >= (int)FAKE_SB_KEYS || text == NULL ||
        strlen(text) > VDOG_SETTINGS_TEXT_MAX) {
        return VDOG_ERR_INVALID_ARG;
    }
    strcpy(s_buf[idx], text);
    s_present[idx] = 1u;
    return VDOG_OK;
}

long fake_sb_ops(int op, int key_idx_v) {
    if (op < 0 || op > 3 || key_idx_v < 0 || key_idx_v > 3) {
        return -1;
    }
    return s_ops[op][key_idx_v];
}

void fake_sb_ops_reset(void) { memset(s_ops, 0, sizeof(s_ops)); }

static void snap(int idx, char *out, uint8_t *found) {
    if (out == NULL || found == NULL) {
        return;
    }
    if (s_present[idx] == 0u) {
        out[0] = '\0';
        *found = 0u;
        return;
    }
    strcpy(out, s_buf[idx]);
    *found = 1u;
}

void fake_sb_state_snapshot(char *act_out, uint8_t *act_found, char *stg_out,
                            uint8_t *stg_found, char *ck_out,
                            uint8_t *ck_found) {
    snap(0, act_out, act_found);
    snap(1, stg_out, stg_found);
    snap(2, ck_out, ck_found);
}

#endif /* ESP_PLATFORM */
