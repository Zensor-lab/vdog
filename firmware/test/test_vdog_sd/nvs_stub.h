/*
 * Control surface of the in-RAM NVS double (plan
 * docs/plans/1.9-assignment.md §10 family T): scripted refusals, a call
 * census and a call-sequence log, so the REAL vdog_settings_idf.c
 * thunks are driven against faithful nvs semantics on the host.
 * Whole content compiles out under ESP_PLATFORM (V2-B1).
 */
#ifndef VDOG_HOST_STUB_NVS_STUB_H
#define VDOG_HOST_STUB_NVS_STUB_H

#ifndef ESP_PLATFORM /* host-only double; empty TU on target */

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Census slots for nvs_stub_calls(). */
#define NVS_STUB_OPEN       0
#define NVS_STUB_CLOSE      1
#define NVS_STUB_GET_PROBE  2 /* nvs_get_str with out_value == NULL   */
#define NVS_STUB_GET_READ   3 /* nvs_get_str with a caller buffer     */
#define NVS_STUB_SET        4
#define NVS_STUB_ERASE      5
#define NVS_STUB_COMMIT     6
#define NVS_STUB_OPS        7

/* The one settings namespace and its three keys fit these bounds
 * (NVS_NS_NAME_MAX_SIZE / NVS_KEY_NAME_MAX_SIZE are both 16).          */
#define NVS_STUB_KEYS   4
#define NVS_STUB_KLEN   16
#define NVS_STUB_VLEN  2048
#define NVS_STUB_SEQ    64

typedef struct {
    uint32_t calls[NVS_STUB_OPS];
    char last_open_ns[32];      /* namespace the last nvs_open saw      */
    int last_open_mode;         /* the nvs_open_mode_t it saw           */
    size_t last_probe_need_in;  /* *length the adapter PASSED to probe  */
    size_t last_probe_need_out; /* *length the stub REPORTED            */
    size_t last_read_need_in;   /* *length the adapter PASSED to read   */
    int seq_n;
    char seq[NVS_STUB_SEQ][16]; /* e.g. "set:stg" "getp:act" "commit"   */
} nvs_stub_t;

extern nvs_stub_t NVS_STUB;

/* One reset per case: empties the store, the census and every script. */
void nvs_stub_reset(void);

/* Scripted refusals, sticky until reset (each pose asks one story).  */
void nvs_stub_open_fail(esp_err_t e);            /* T-T2               */
void nvs_stub_get_fail(const char *key, esp_err_t e); /* T-T5          */
/* R1-F7: same scripted answer but fired ONLY on the READ pass (the
 * nvs_get_str call that carries a caller buffer), so a pose can say
 * "the probe answered, the read refused" - the face the adapter must
 * map to BUFFER_TOO_SMALL, not BACKEND.                               */
void nvs_stub_get_fail_read(const char *key, esp_err_t e);
void nvs_stub_get_size(const char *key, size_t reported); /* T-T4      */
void nvs_stub_set_fail(esp_err_t e);             /* T-T6               */
void nvs_stub_erase_fail(esp_err_t e);           /* transport sibling  */
void nvs_stub_commit_fail(esp_err_t e);          /* T-T8               */

/* Census + sequence (T-T1 "ZERO other calls", T-T9 the nine acts).   */
uint32_t nvs_stub_calls(int which);
const char *nvs_stub_seq(int i); /* NULL past the end                  */

/* Direct store state for seeding and byte-exact inspection (the T-T9
 * ruler: what the durable bytes ACTUALLY are). NULL/0 when absent.    */
void nvs_stub_put(const char *key, const char *value);
const char *nvs_stub_get(const char *key);

#endif /* !ESP_PLATFORM */
#endif /* VDOG_HOST_STUB_NVS_STUB_H */
