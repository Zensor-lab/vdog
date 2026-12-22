/*
 * vdog_settings_idf - the durable key-value ADAPTER for the Stage 1.9
 * settings module (plan docs/plans/1.9-assignment.md §7). It lives in
 * components/vdog_sd (folded per D-15), NOT in the portable core, so
 * it may name the pinned platform key-value API freely while core stays
 * pure (§9.6). It exposes exactly the bind faces: they fill
 * s->backend with four static thunks over the pinned store API plus two
 * file-scope words (handle + bound flag) - the ONLY permitted statics
 * (§7.1). The storage driver init belongs to the boot stage: an
 * uninitialized partition answers BACKEND, never a silent retry.
 */
#ifndef VDOG_SETTINGS_IDF_H
#define VDOG_SETTINGS_IDF_H

#include "vdog_settings.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bind s to the settings namespace: opens the durable store ONCE for
 * the namespace VDOG_SETTINGS_NAMESPACE and installs the four thunks
 * (load/store/erase/commit + ctx) over s->backend. Re-binding the same
 * namespace onto the same instance is the documented idempotent NO-OP.
 * A store that was never initialised answers VDOG_ERR_SETTINGS_BACKEND
 * (T-T10); nothing is ever answered OK on a failed open (§7.2).        */
int vdog_settings_idf_bind(vdog_settings_t *s);

/* The test-visible variant (§7.3, L2 defence): BEFORE any durable call
 * it requires strcmp(ns, VDOG_SETTINGS_NAMESPACE) == 0 and refuses a
 * foreign namespace with VDOG_ERR_SETTINGS_BACKEND + one counted
 * backend_failures on the instance - a programming error is never
 * silently accepted (T-N7/T-T10). NULL s/ns -> VDOG_ERR_INVALID_ARG.  */
int vdog_settings_idf_bind_ns(vdog_settings_t *s, const char *ns);

#ifndef ESP_PLATFORM
/* Host-suite only (the shipped vdog_sd_idf_host_reset_quarantine
 * precedent): releases the process-wide bind so each adapter case owns
 * its nvs_open census. Never compiled for the target.                 */
void vdog_settings_idf_host_reset(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* VDOG_SETTINGS_IDF_H */
