/*
 * In-RAM double for the pinned nvs face (plan §10 family T). Faithful
 * to the semantics §7.2 pins: two nvs_get_str passes (NULL-size probe
 * then read, *length COUNTS the NUL, B3-2), absent is NOT_FOUND,
 * erase of an absent key answers NOT_FOUND (the adapter maps it
 * idempotent), and nvs_commit is the pinned NO-OP (nvs_api.cpp:488-
 * 498 -> nvs_handle_simple.cpp:109-114): durability already happened
 * at each accepted set/erase, so nothing here is gated on commit.
 * Whole body compiles out under ESP_PLATFORM (V2-B1).
 */
#include "nvs_stub.h"

#ifndef ESP_PLATFORM /* host-only double; empty TU on target */

#include <string.h>

#include "nvs.h"

typedef struct {
    int used;
    char key[NVS_STUB_KLEN];
    char value[NVS_STUB_VLEN];
    size_t reported; /* scripted probe answer, 0 = strlen+1            */
    esp_err_t get_fail; /* 0 = unset                                   */
    int get_fail_armed;
    int get_fail_read_only; /* 1 = fire on the READ pass only (R1-F7)   */
} nvs_stub_slot_t;

static nvs_stub_slot_t s_slots[NVS_STUB_KEYS];
static esp_err_t s_open_fail;
static int s_open_fail_armed;
static esp_err_t s_set_fail;
static int s_set_fail_armed;
static esp_err_t s_erase_fail;
static int s_erase_fail_armed;
static esp_err_t s_commit_fail;
static int s_commit_fail_armed;

nvs_stub_t NVS_STUB;

static void seq_add(const char *tag, const char *key) {
    if (NVS_STUB.seq_n < NVS_STUB_SEQ) {
        if (key == NULL) {
            strncpy(NVS_STUB.seq[NVS_STUB.seq_n], tag,
                    sizeof(NVS_STUB.seq[0]) - 1u);
            NVS_STUB.seq[NVS_STUB.seq_n]
                        [sizeof(NVS_STUB.seq[0]) - 1u] = '\0';
        } else {
            strncpy(NVS_STUB.seq[NVS_STUB.seq_n], tag,
                    sizeof(NVS_STUB.seq[0]) - 1u);
            strncat(NVS_STUB.seq[NVS_STUB.seq_n], ":",
                    sizeof(NVS_STUB.seq[0]) - strlen(tag) - 1u);
            strncat(NVS_STUB.seq[NVS_STUB.seq_n], key,
                    sizeof(NVS_STUB.seq[0]) - strlen(tag) - 2u);
            NVS_STUB.seq[NVS_STUB.seq_n]
                        [sizeof(NVS_STUB.seq[0]) - 1u] = '\0';
        }
        NVS_STUB.seq_n++;
    }
}

static nvs_stub_slot_t *find(const char *key) {
    int i;
    for (i = 0; i < NVS_STUB_KEYS; i++) {
        if (s_slots[i].used != 0 && strcmp(s_slots[i].key, key) == 0) {
            return &s_slots[i];
        }
    }
    return NULL;
}

static nvs_stub_slot_t *fresh(const char *key) {
    int i;
    nvs_stub_slot_t *free_slot = NULL;
    for (i = 0; i < NVS_STUB_KEYS; i++) {
        if (s_slots[i].used == 0) {
            free_slot = &s_slots[i];
            break;
        }
    }
    if (free_slot == NULL) {
        return NULL;
    }
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->used = 1;
    strncpy(free_slot->key, key, NVS_STUB_KLEN - 1u);
    free_slot->key[NVS_STUB_KLEN - 1u] = '\0';
    return free_slot;
}

void nvs_stub_reset(void) {
    memset(s_slots, 0, sizeof(s_slots));
    memset(&NVS_STUB, 0, sizeof(NVS_STUB));
    s_open_fail = 0;
    s_open_fail_armed = 0;
    s_set_fail = 0;
    s_set_fail_armed = 0;
    s_erase_fail = 0;
    s_erase_fail_armed = 0;
    s_commit_fail = 0;
    s_commit_fail_armed = 0;
}

void nvs_stub_open_fail(esp_err_t e) {
    s_open_fail = e;
    s_open_fail_armed = 1;
}

void nvs_stub_get_fail(const char *key, esp_err_t e) {
    nvs_stub_slot_t *sl = find(key);
    if (sl != NULL) {
        sl->get_fail = e;
        sl->get_fail_armed = 1;
        sl->get_fail_read_only = 0;
    }
}

/* R1-F7 companion of nvs_stub_get_fail: fires ONLY on the READ pass
 * (nvs_get_str with a caller buffer), so a test can pose "the probe
 * answered, the read refused" - the exact second-call face the
 * adapter maps to BUFFER_TOO_SMALL.                                   */
void nvs_stub_get_fail_read(const char *key, esp_err_t e) {
    nvs_stub_slot_t *sl = find(key);
    if (sl != NULL) {
        sl->get_fail = e;
        sl->get_fail_armed = 1;
        sl->get_fail_read_only = 1;
    }
}

void nvs_stub_get_size(const char *key, size_t reported) {
    nvs_stub_slot_t *sl = find(key);
    if (sl != NULL) {
        sl->reported = reported;
    }
}

void nvs_stub_set_fail(esp_err_t e) {
    s_set_fail = e;
    s_set_fail_armed = 1;
}

void nvs_stub_erase_fail(esp_err_t e) {
    s_erase_fail = e;
    s_erase_fail_armed = 1;
}

void nvs_stub_commit_fail(esp_err_t e) {
    s_commit_fail = e;
    s_commit_fail_armed = 1;
}

uint32_t nvs_stub_calls(int which) {
    if (which < 0 || which >= NVS_STUB_OPS) {
        return 0xFFFFFFFFu;
    }
    return NVS_STUB.calls[which];
}

const char *nvs_stub_seq(int i) {
    if (i < 0 || i >= NVS_STUB.seq_n) {
        return NULL;
    }
    return NVS_STUB.seq[i];
}

void nvs_stub_put(const char *key, const char *value) {
    nvs_stub_slot_t *sl = find(key);
    if (sl == NULL) {
        sl = fresh(key);
    }
    if (sl != NULL) {
        strncpy(sl->value, value, NVS_STUB_VLEN - 1u);
        sl->value[NVS_STUB_VLEN - 1u] = '\0';
        sl->reported = 0u;
        sl->get_fail_armed = 0;
        sl->get_fail_read_only = 0;
    }
}

const char *nvs_stub_get(const char *key) {
    nvs_stub_slot_t *sl = find(key);
    if (sl == NULL) {
        return NULL;
    }
    return sl->value;
}

esp_err_t nvs_open(const char *namespace_name, nvs_open_mode_t open_mode,
                   nvs_handle_t *out_handle) {
    NVS_STUB.calls[NVS_STUB_OPEN]++;
    seq_add("open", NULL);
    strncpy(NVS_STUB.last_open_ns, namespace_name,
            sizeof(NVS_STUB.last_open_ns) - 1u);
    NVS_STUB.last_open_ns[sizeof(NVS_STUB.last_open_ns) - 1u] = '\0';
    NVS_STUB.last_open_mode = (int)open_mode;
    if (s_open_fail_armed != 0) {
        return s_open_fail;
    }
    if (out_handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = 0xA5A5A5A5u;
    return ESP_OK;
}

static size_t need_of(const nvs_stub_slot_t *sl) {
    if (sl->reported != 0u) {
        return sl->reported; /* scripted: the T-T4 over-cap pose        */
    }
    return strlen(sl->value) + 1u; /* B3-2: the NUL COUNTS              */
}

esp_err_t nvs_get_str(nvs_handle_t handle, const char *key, char *out_value,
                      size_t *length) {
    nvs_stub_slot_t *sl;
    size_t need;
    (void)handle;
    if (out_value == NULL) {
        NVS_STUB.calls[NVS_STUB_GET_PROBE]++;
        seq_add("getp", key);
    } else {
        NVS_STUB.calls[NVS_STUB_GET_READ]++;
        seq_add("getr", key);
    }
    sl = find(key);
    if (sl == NULL) {
        return ESP_ERR_NVS_NOT_FOUND; /* absent is an ANSWER            */
    }
    if (sl->get_fail_armed != 0 &&
        (sl->get_fail_read_only == 0 || out_value != NULL)) {
        return sl->get_fail; /* scripted: T-T5's INVALID_LENGTH; the    */
    }                      /* read_only form waits for the second call */
    need = need_of(sl);
    if (out_value == NULL) {
        NVS_STUB.last_probe_need_in = (length != NULL) ? *length : 0u;
        if (length != NULL) {
            *length = need;
        }
        NVS_STUB.last_probe_need_out = need;
        return ESP_OK;
    }
    NVS_STUB.last_read_need_in = (length != NULL) ? *length : 0u;
    if (length == NULL || *length < need) {
        return ESP_ERR_NVS_INVALID_LENGTH; /* pinned short-buffer face  */
    }
    strcpy(out_value, sl->value);
    *length = need;
    return ESP_OK;
}

esp_err_t nvs_set_str(nvs_handle_t handle, const char *key,
                      const char *value) {
    nvs_stub_slot_t *sl;
    (void)handle;
    NVS_STUB.calls[NVS_STUB_SET]++;
    seq_add("set", key);
    if (s_set_fail_armed != 0) {
        return s_set_fail; /* the real store refuses: NOTHING lands    */
    }
    sl = find(key);
    if (sl == NULL) {
        sl = fresh(key);
    }
    if (sl == NULL) {
        return ESP_ERR_NVS_NO_FREE_PAGES;
    }
    if (strlen(value) >= NVS_STUB_VLEN) {
        return ESP_ERR_NVS_VALUE_TOO_LONG;
    }
    strcpy(sl->value, value);
    sl->reported = 0u;
    sl->get_fail_armed = 0;
    return ESP_OK; /* durable at the ACCEPT (V2-B2)                    */
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key) {
    nvs_stub_slot_t *sl;
    (void)handle;
    NVS_STUB.calls[NVS_STUB_ERASE]++;
    seq_add("er", key);
    sl = find(key);
    if (sl == NULL) {
        return ESP_ERR_NVS_NOT_FOUND; /* the adapter maps it idempotent */
    }
    if (s_erase_fail_armed != 0) {
        return s_erase_fail;
    }
    memset(sl, 0, sizeof(*sl));
    return ESP_OK; /* durable at the ACCEPT (V2-B2)                    */
}

esp_err_t nvs_commit(nvs_handle_t handle) {
    (void)handle;
    NVS_STUB.calls[NVS_STUB_COMMIT]++;
    seq_add("commit", NULL);
    if (s_commit_fail_armed != 0) {
        return s_commit_fail;
    }
    return ESP_OK; /* the pinned NO-OP witness (§5.4/§7.2)             */
}

void nvs_close(nvs_handle_t handle) {
    (void)handle;
    NVS_STUB.calls[NVS_STUB_CLOSE]++;
    seq_add("close", NULL);
}

#endif /* !ESP_PLATFORM */
