/*
 * vdog_settings_idf - the durable key-value adapter for Stage 1.9
 * (plan docs/plans/1.9-assignment.md §7). Component code (folded per
 * D-15), so it names the pinned platform store API freely while the
 * core stays pure. The two file-scope words below are the ONLY
 * permitted statics (§7.1); the storage driver init belongs to the
 * boot stage - an uninitialized partition answers BACKEND, never a
 * silent retry (T-T10). The four thunks are counted in the core on any
 * negative return (audit fold-in 6), never from here; bind_ns alone
 * counts its own foreign-namespace refusal, exactly as §7.3 words it.
 */
#include <string.h>

#include "nvs.h"

#include "vdog_settings_idf.h"

#include "vdog_core.h"

static nvs_handle_t s_h;
static uint8_t s_bound;

_Static_assert(sizeof(VDOG_SETTINGS_NAMESPACE) <= NVS_NS_NAME_MAX_SIZE,
               "settings namespace too long for the durable store");
_Static_assert(sizeof(VDOG_SETTINGS_KEY_ACT) <= NVS_KEY_NAME_MAX_SIZE,
               "act key too long for the durable store");
_Static_assert(sizeof(VDOG_SETTINGS_KEY_STG) <= NVS_KEY_NAME_MAX_SIZE,
               "stg key too long for the durable store");
_Static_assert(sizeof(VDOG_SETTINGS_KEY_CK) <= NVS_KEY_NAME_MAX_SIZE,
               "ck key too long for the durable store");

/* §7.2 load row: two nvs_get_str passes (NULL-size probe then read);
 * need COUNTS the NUL (B3-2), so a legal 1024-char value needs 1025.
 * Absent is an ANSWER: OK + *out_found = 0 (V2-B7). INVALID_LENGTH
 * (nvs.h:40) or an over-capacity need are the caller's short buffer:
 * BUFFER_TOO_SMALL, never DAMAGE. */
static int idf_load(void *ctx, const char *ns, const char *key,
                    char *text_out, uint8_t *out_found) {
    size_t need = VDOG_SETTINGS_TEXT_MAX + 1u;
    esp_err_t e;
    (void)ctx;
    (void)ns;
    if (!s_bound || text_out == NULL || out_found == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    e = nvs_get_str(s_h, key, NULL, &need);
    if (e == ESP_ERR_NVS_NOT_FOUND) {
        *out_found = 0u;
        return VDOG_OK;
    }
    if (e == ESP_ERR_NVS_INVALID_LENGTH || need > VDOG_SETTINGS_TEXT_MAX + 1u) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    if (e != ESP_OK) {
        return VDOG_ERR_SETTINGS_BACKEND;
    }
    e = nvs_get_str(s_h, key, text_out, &need);
    if (e == ESP_ERR_NVS_INVALID_LENGTH) {
        /* R1-F7: the READ pass answers INVALID_LENGTH when the caller
         * buffer cannot hold the value (nvs.h:40) - the SAME short-
         * buffer verdict the probe face gives at :51, never BACKEND. */
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    if (e != ESP_OK) {
        return VDOG_ERR_SETTINGS_BACKEND;
    }
    *out_found = 1u;
    return VDOG_OK;
}

/* §7.2 store row: durable at the ACCEPT (V2-B2). The three real
 * full-space codes mean the DURABLE store is full: -166 (M1). */
static int idf_store(void *ctx, const char *ns, const char *key,
                     const char *text) {
    esp_err_t e;
    (void)ctx;
    (void)ns;
    if (!s_bound || text == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    e = nvs_set_str(s_h, key, text);
    if (e == ESP_ERR_NVS_NOT_ENOUGH_SPACE || e == ESP_ERR_NVS_NO_FREE_PAGES ||
        e == ESP_ERR_NVS_VALUE_TOO_LONG) {
        return VDOG_ERR_SETTINGS_FULL;
    }
    return (e == ESP_OK) ? VDOG_OK : VDOG_ERR_SETTINGS_BACKEND;
}

/* §7.2 erase row: NOT_FOUND is idempotent OK (the unlicensed tail). */
static int idf_erase(void *ctx, const char *ns, const char *key) {
    esp_err_t e;
    (void)ctx;
    (void)ns;
    if (!s_bound) {
        return VDOG_ERR_INVALID_ARG;
    }
    e = nvs_erase_key(s_h, key);
    if (e == ESP_OK || e == ESP_ERR_NVS_NOT_FOUND) {
        return VDOG_OK;
    }
    return VDOG_ERR_SETTINGS_BACKEND;
}

/* §7.2 commit row: the pinned store treats this as a no-op witness;
 * the module still calls it per act so the refusal path stays tested. */
static int idf_commit(void *ctx, const char *ns) {
    (void)ctx;
    (void)ns;
    if (!s_bound) {
        return VDOG_ERR_INVALID_ARG;
    }
    return (nvs_commit(s_h) == ESP_OK) ? VDOG_OK : VDOG_ERR_SETTINGS_BACKEND;
}

/* §7.3 L2 defence: the namespace is checked BEFORE any store call. */
int vdog_settings_idf_bind_ns(vdog_settings_t *s, const char *ns) {
    esp_err_t e;
    if (s == NULL || ns == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (strcmp(ns, VDOG_SETTINGS_NAMESPACE) != 0) {
        /* §7.3 verbatim: a programming error is refused BEFORE any
         * durable call and counted once on the instance (T-N7).      */
        s->metrics.backend_failures++;
        return VDOG_ERR_SETTINGS_BACKEND;
    }
    if (!s_bound) {
        e = nvs_open(ns, NVS_READWRITE, &s_h);
        if (e != ESP_OK) {
            return VDOG_ERR_SETTINGS_BACKEND;
        }
        s_bound = 1u;
    }
    s->backend.load = idf_load; /* documented idempotent re-bind */
    s->backend.store = idf_store;
    s->backend.erase = idf_erase;
    s->backend.commit = idf_commit;
    s->backend.ctx = NULL;
    return VDOG_OK;
}

int vdog_settings_idf_bind(vdog_settings_t *s) {
    return vdog_settings_idf_bind_ns(s, VDOG_SETTINGS_NAMESPACE);
}

#ifndef ESP_PLATFORM
void vdog_settings_idf_host_reset(void) {
    /* Host suites share one process (the shipped vdog_sd_idf_host_reset_
     * quarantine pattern): release the ONE bind so each case proves its
     * own nvs_open and the T-T1 zero-traffic census means THIS case's
     * traffic. Never compiled for the target.                           */
    s_h = 0;
    s_bound = 0u;
}
#endif
