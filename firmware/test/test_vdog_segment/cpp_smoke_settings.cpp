/*
 * C++ consumption smoke test for the Stage 1.9 settings header
 * (docs/plans/1.9-assignment.md §3.2): a C++ integration TU - the shape
 * the later Settings API face will be - must see the caller-owned
 * instance, the frozen -161..-168 codes, the CHANGED and ROLLOVER
 * vocabularies, the ten-counter ledger at exactly 80 bytes (Q10), the
 * backend vtable and every query face with NO platform type crossing the
 * seam (no nvs token, no IDF header), and must be able to drive init,
 * load, update, view, render and password against a trivially answering
 * backend without a card at all.
 *
 * Zero static DATA and no file-scope object: the .bss delta is exactly
 * zero. It returns the first nonzero verdict and never aborts, so a
 * green suite can never hide it (precedent: cpp_smoke_clock.cpp).
 */
#include <cstring>

#include "vdog_core.h"
#include "vdog_settings.h"

extern "C" int vdog_settings_cpp_smoke(void);

namespace {

int ok_load(void *, const char *, const char *, char *out,
            uint8_t *found)
{
    out[0] = '\0';
    *found = 0u; /* virgin card: absent is an ANSWER (V2-B7) */
    return 0;
}
int ok_store(void *, const char *, const char *, const char *)
{
    return 0;
}
int ok_erase(void *, const char *, const char *)
{
    return 0;
}
int ok_commit(void *, const char *)
{
    return 0;
}

} // namespace

extern "C" int vdog_settings_cpp_smoke(void)
{
    vdog_settings_t s;
    vdog_settings_backend_t bk;
    vdog_settings_patch_t p;
    vdog_settings_update_result_t r;
    vdog_settings_view_t v;
    char txt[VDOG_SETTINGS_TEXT_MAX + 1u];
    char pw[VDOG_SETTINGS_PASSWORD_MAX + 1u];
    uint8_t present;

    /* the frozen ledger is exactly ten uint64 (Q10), in C++ too.     */
    if (sizeof(vdog_settings_metrics_t) != 80u) {
        return 1;
    }
    /* the frozen codes are the plan's, literal (§8.4)                */
    if (VDOG_ERR_SETTINGS_DAMAGE != -161 ||
        VDOG_ERR_SETTINGS_NOT_LOADED != -162 ||
        VDOG_ERR_SETTINGS_BACKEND != -163 ||
        VDOG_ERR_SETTINGS_UNSUPPORTED != -164 ||
        VDOG_ERR_SETTINGS_MIGRATION != -165 ||
        VDOG_ERR_SETTINGS_FULL != -166 ||
        VDOG_ERR_SETTINGS_CONFLICT != -167 ||
        VDOG_ERR_SETTINGS_RANGE != -168) {
        return 2;
    }
    if (VDOG_SETTINGS_CHANGED_PROFILE != 1u ||
        VDOG_SETTINGS_CHANGED_PROFILE_ID != 2u ||
        VDOG_SETTINGS_CHANGED_SSID != 4u ||
        VDOG_SETTINGS_CHANGED_PASSWORD != 8u ||
        VDOG_SETTINGS_CHANGED_PREVIEW != 16u ||
        VDOG_SETTINGS_CHANGED_REF != 32u) {
        return 3;
    }
    if (VDOG_SETTINGS_ROLLOVER_NONE != 0 ||
        VDOG_SETTINGS_ROLLOVER_CLOCK != 1 ||
        VDOG_SETTINGS_ROLLOVER_PROFILE != 2) {
        return 4;
    }

    /* plumbing refusals answer INVALID_ARG from C++ as in C (V2-H5:
     * a half vtable is INVALID_ARG, never -164).                     */
    if (vdog_settings_init(nullptr, nullptr) != VDOG_ERR_INVALID_ARG) {
        return 5;
    }
    bk.load = ok_load;
    bk.store = nullptr;
    bk.erase = ok_erase;
    bk.commit = ok_commit;
    bk.ctx = nullptr;
    if (vdog_settings_init(&s, &bk) != VDOG_ERR_INVALID_ARG) {
        return 6;
    }

    /* the full surface drives with no card: virgin load, first commit
     * (provisioning), render carries the seal, view stays clean, and
     * the password face answers its documented pair.                 */
    bk.store = ok_store;
    if (vdog_settings_init(&s, &bk) != VDOG_OK) {
        return 7;
    }
    if (vdog_settings_view(&s, &v) != VDOG_ERR_SETTINGS_NOT_LOADED) {
        return 8;
    }
    if (vdog_settings_load(&s) != VDOG_OK || s.loaded != 1) {
        return 9;
    }
    std::memset(&p, 0, sizeof(p));
    p.expected_revision = s.revision;
    p.has_network = 1;
    p.network.mode = VDOG_SETTINGS_MODE_STA;
    std::strcpy(p.network.ssid, "cppnet");
    p.has_password = 1;
    std::strcpy(p.password, "cpp-pass");
    if (vdog_settings_update(&s, &p, &r) != VDOG_OK || r.applied != 1 ||
        r.revision != 1ull) {
        return 10;
    }
    if (vdog_settings_render(&s, txt, sizeof(txt)) != VDOG_OK) {
        return 11;
    }
    if (std::strstr(txt, "\"crc32\":\"") == nullptr ||
        std::strstr(txt, "cpp-pass") == nullptr) {
        return 12; /* V2-B5: render CARRIES the credential            */
    }
    if (vdog_settings_view(&s, &v) != VDOG_OK || v.has_password != 1 ||
        v.revision != 1ull) {
        return 13;
    }
    present = 7u;
    if (vdog_settings_password(&s, pw, sizeof(pw), &present) != VDOG_OK ||
        present != 1u || std::strcmp(pw, "cpp-pass") != 0) {
        return 14;
    }
    if (vdog_settings_error(&s, nullptr) != VDOG_ERR_INVALID_ARG) {
        return 15;
    }
    return 0;
}
