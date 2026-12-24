/*
 * vdog_diag implementation. Zero-scratch two-pass
 * formatter: Pass 1 measures with a 24-byte
 * uint64-to-decimal helper and zero snprintf; Pass 2
 * writes directly to the caller buffer. No
 * file-scope mutable state.
 */
#include "vdog_diag.h"

#include <string.h>

#include "vdog_salvage.h"
#include "vdog_settings.h"

static const char *const k_state_names[] = {
    "booting", "recovering", "recording", "storage_fault",
    "cam_fault", "storage_full", "shutting_down", "fault"
};

static const char *const k_fault_names[] = {
    "none", "no_card", "unsupported_fs", "sd_io", "cam_init",
    "no_evictable", "low_power", "recovery_required", "BOOT_INIT"
};

static int diag_valid(const vdog_diag_t *d)
{
    return d != NULL && d->magic == VDOG_DIAG_MAGIC;
}

static uint32_t diag_uint_len(uint64_t v)
{
    uint32_t n = 1;
    while (v >= 10u) {
        v /= 10u;
        n += 1u;
    }
    return n;
}

static size_t diag_write_uint(char *buf, size_t pos, uint64_t v)
{
    char digits[24];
    uint32_t n = 0;
    uint32_t i;

    if (v == 0u) {
        buf[pos++] = '0';
        return pos;
    }
    while (v > 0u) {
        digits[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    for (i = n; i > 0u; --i) {
        buf[pos++] = digits[i - 1u];
    }
    return pos;
}

static size_t diag_write_str(char *buf, size_t pos, const char *s)
{
    size_t len = strlen(s);
    memcpy(buf + pos, s, len);
    return pos + len;
}

static int diag_record_ok(const vdog_diag_record_t *rec)
{
    if (rec == NULL || rec->state > SUP_FAULT ||
        rec->fault_code < 0 ||
        rec->fault_code > (int)VDOG_SUP_FAULT_BOOT_INIT ||
        rec->uptime_ms > VDOG_SEG_UINT53_MAX ||
        rec->frames_persisted > VDOG_SEG_UINT53_MAX ||
        rec->dropped_frames > VDOG_SEG_UINT53_MAX ||
        rec->boot_attempts > VDOG_SEG_UINT53_MAX) {
        return 0;
    }
    if (rec->has_boot_id &&
        !vdog_segment_valid_hex_id(rec->boot_id,
                                   VDOG_SEG_ID_HEX_CHARS)) {
        return 0;
    }
    if (rec->has_clip_id) {
        /* clip_id is <32 hex>-<8 hex>: validate both hex runs
         * and the separator; a bare 41-char hex check would
         * reject the hyphen. */
        char head[33];
        char tail[9];
        if (rec->clip_id[VDOG_SEG_ID_HEX_CHARS] != '-' ||
            rec->clip_id[VDOG_SEG_ID_CHARS] != '\0') {
            return 0;
        }
        memcpy(head, rec->clip_id, VDOG_SEG_ID_HEX_CHARS);
        head[VDOG_SEG_ID_HEX_CHARS] = '\0';
        memcpy(tail, rec->clip_id + VDOG_SEG_ID_HEX_CHARS + 1u, 8u);
        tail[8] = '\0';
        if (!vdog_segment_valid_hex_id(head, VDOG_SEG_ID_HEX_CHARS) ||
            !vdog_segment_valid_hex_id(tail, 8u)) {
            return 0;
        }
    }
    return 1;
}

int vdog_diag_init(vdog_diag_t *d)
{
    if (d == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    memset(d, 0, sizeof(*d));
    d->magic = VDOG_DIAG_MAGIC;
    return VDOG_OK;
}

int vdog_diag_record_event(vdog_diag_t *d, vdog_diag_event_t event)
{
    if (!diag_valid(d) || event > VDOG_DIAG_INIT_RETRIES) {
        return VDOG_ERR_INVALID_ARG;
    }
    switch (event) {
    case VDOG_DIAG_BOOT:
        d->metrics.boot_attempts += 1u;
        break;
    case VDOG_DIAG_FAULT:
        d->metrics.faults_latched += 1u;
        break;
    case VDOG_DIAG_PERSISTED:
        d->metrics.frames_persisted += 1u;
        break;
    case VDOG_DIAG_DROPPED:
        d->metrics.dropped_frames += 1u;
        break;
    case VDOG_DIAG_RADIO:
        d->metrics.radio_transitions += 1u;
        break;
    case VDOG_DIAG_SUPPRESSED:
        d->metrics.indication_suppressed += 1u;
        break;
    case VDOG_DIAG_LOW_POWER:
        d->metrics.low_power_events += 1u;
        break;
    case VDOG_DIAG_SHUTDOWN:
        d->metrics.shutdown_requests += 1u;
        break;
    case VDOG_DIAG_REFUSAL:
        d->metrics.diag_refusals += 1u;
        break;
    case VDOG_DIAG_INIT_RETRIES:
        d->metrics.init_retries += 1u;
        break;
    default:
        return VDOG_ERR_INVALID_ARG;
    }
    return VDOG_OK;
}

int vdog_diag_metrics(const vdog_diag_t *d, vdog_diag_metrics_t *out)
{
    if (!diag_valid(d) || out == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    *out = d->metrics;
    return VDOG_OK;
}

int vdog_diag_format_status(vdog_diag_t *d, const vdog_diag_record_t *rec,
                            char *buf, size_t cap)
{
    size_t needed;
    size_t pos;

    if (!diag_valid(d) || rec == NULL || buf == NULL) {
        return VDOG_ERR_INVALID_ARG;
    }
    if (!diag_record_ok(rec)) {
        d->metrics.diag_refusals += 1u;
        return VDOG_ERR_SUP_DIAG;
    }
    /* Pass 1: exact byte length, no writes. */
    needed = strlen("sup state=") + strlen(k_state_names[rec->state]) +
             strlen(" fault=") + strlen(k_fault_names[rec->fault_code]) +
             strlen(" uptime_ms=") + diag_uint_len(rec->uptime_ms) +
             strlen(" boot=") + (rec->has_boot_id ? VDOG_SEG_ID_HEX_CHARS
                                                  : 1u) +
             strlen(" clip=") + (rec->has_clip_id ? VDOG_SEG_ID_CHARS
                                                  : 1u) +
             strlen(" frames=") + diag_uint_len(rec->frames_persisted) +
             strlen(" dropped=") + diag_uint_len(rec->dropped_frames) +
             strlen(" boots=") + diag_uint_len(rec->boot_attempts) + 1u;
    if (needed + 1u > cap) {
        return VDOG_ERR_BUFFER_TOO_SMALL;
    }
    /* Pass 2: write directly to buf. */
    pos = diag_write_str(buf, 0, "sup state=");
    pos = diag_write_str(buf, pos, k_state_names[rec->state]);
    pos = diag_write_str(buf, pos, " fault=");
    pos = diag_write_str(buf, pos, k_fault_names[rec->fault_code]);
    pos = diag_write_str(buf, pos, " uptime_ms=");
    pos = diag_write_uint(buf, pos, rec->uptime_ms);
    pos = diag_write_str(buf, pos, " boot=");
    pos = diag_write_str(buf, pos, rec->has_boot_id ? rec->boot_id : "-");
    pos = diag_write_str(buf, pos, " clip=");
    pos = diag_write_str(buf, pos, rec->has_clip_id ? rec->clip_id : "-");
    pos = diag_write_str(buf, pos, " frames=");
    pos = diag_write_uint(buf, pos, rec->frames_persisted);
    pos = diag_write_str(buf, pos, " dropped=");
    pos = diag_write_uint(buf, pos, rec->dropped_frames);
    pos = diag_write_str(buf, pos, " boots=");
    pos = diag_write_uint(buf, pos, rec->boot_attempts);
    buf[pos++] = '\n';
    buf[pos] = '\0';
    return VDOG_OK;
}

const char *vdog_diag_error_name(int code)
{
    switch (code) {
    case VDOG_ERR_SUP_STATE:
        return "supervisor state";
    case VDOG_ERR_SUP_CONFIG:
        return "supervisor config";
    case VDOG_ERR_SUP_INIT:
        return "supervisor init";
    case VDOG_ERR_SUP_POWER:
        return "power";
    case VDOG_ERR_SUP_INDICATION:
        return "indication";
    case VDOG_ERR_SUP_DIAG:
        return "diagnostics";
    case VDOG_ERR_SUP_BOOT_ID:
        return "boot id";
    case VDOG_ERR_SUP_RADIO:
        return "radio";
    case VDOG_ERR_INVALID_ARG:
        return "invalid argument";
    case VDOG_ERR_BUFFER_TOO_SMALL:
        return "buffer too small";
    case VDOG_ERR_SETTINGS_DAMAGE:
        return "settings damage";
    case VDOG_ERR_SETTINGS_NOT_LOADED:
        return "settings not loaded";
    case VDOG_ERR_SETTINGS_BACKEND:
        return "settings backend";
    case VDOG_ERR_SETTINGS_UNSUPPORTED:
        return "settings unsupported";
    case VDOG_ERR_SETTINGS_MIGRATION:
        return "settings migration";
    case VDOG_ERR_SETTINGS_FULL:
        return "settings full";
    case VDOG_ERR_SETTINGS_CONFLICT:
        return "settings conflict";
    case VDOG_ERR_SETTINGS_RANGE:
        return "settings range";
    case VDOG_ERR_SD_STATE:
        return "sd state";
    case VDOG_ERR_SD_NOT_QUALIFIED:
        return "sd not qualified";
    case VDOG_ERR_SD_HANDLE:
        return "sd handle";
    case VDOG_ERR_SD_PINMAP:
        return "sd pinmap";
    case VDOG_ERR_SD_RANGE:
        return "sd range";
    case VDOG_ERR_SD_CAPACITY:
        return "sd capacity";
    case VDOG_ERR_SD_NO_CARD:
        return "sd no card";
    case VDOG_ERR_SD_UNSUPPORTED:
        return "sd unsupported";
    case VDOG_ERR_SD_CORRUPT:
        return "sd corrupt";
    case VDOG_ERR_SD_READ_ONLY:
        return "sd read only";
    case VDOG_ERR_SD_IO:
        return "sd io";
    case VDOG_ERR_SD_STALL:
        return "sd stall";
    case VDOG_ERR_SD_OUT_OF_SPACE:
        return "sd out of space";
    case VDOG_ERR_SD_NOT_FOUND:
        return "sd not found";
    case VDOG_ERR_SD_EXISTS:
        return "sd exists";
    case VDOG_ERR_SD_DENIED:
        return "sd denied";
    case VDOG_ERR_SD_LOCK:
        return "sd lock";
    case VDOG_ERR_SD_NO_ENTRY:
        return "sd no entry";
    case VDOG_ERR_SEG_STATE:
        return "segment state";
    case VDOG_ERR_SEG_NO_HEADROOM:
        return "segment no headroom";
    case VDOG_ERR_SEG_ORDER:
        return "segment order";
    case VDOG_ERR_SEG_SEQ_EXHAUSTED:
        return "segment sequence exhausted";
    case VDOG_ERR_SEG_ACTIVE_PUBLISH:
        return "segment active publish";
    case VDOG_ERR_SEG_WRITE:
        return "segment write";
    case VDOG_ERR_SEG_SYNC:
        return "segment sync";
    case VDOG_ERR_SEG_FAULTED:
        return "segment faulted";
    case VDOG_ERR_SEG_CONFIG:
        return "segment config";
    case VDOG_ERR_SEG_CLOCK:
        return "segment clock";
    case VDOG_ERR_SEG_ID_EXISTS:
        return "segment id exists";
    case VDOG_ERR_SALVAGE_BUDGET:
        return "salvage budget";
    case VDOG_ERR_SALVAGE_NO_PREFIX:
        return "salvage no prefix";
    case VDOG_ERR_SALVAGE_BAD_HEADER:
        return "salvage bad header";
    case VDOG_ERR_SALVAGE_FRAME:
        return "salvage frame";
    case VDOG_ERR_SALVAGE_INDEX:
        return "salvage index";
    case VDOG_ERR_SALVAGE_QUARANTINE_FULL:
        return "salvage quarantine full";
    case VDOG_ERR_SALVAGE_NO_SPACE:
        return "salvage no space";
    case VDOG_ERR_SALVAGE_PUBLISH:
        return "salvage publish";
    case VDOG_ERR_SALVAGE_JOURNAL:
        return "salvage journal";
    case VDOG_ERR_SALVAGE_NOT_READY:
        return "salvage not ready";
    case VDOG_ERR_SALVAGE_DEFER_FULL:
        return "salvage defer full";
    default:
        return "unknown error";
    }
}
