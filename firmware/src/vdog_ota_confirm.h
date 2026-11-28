/*
 * vdog_ota_confirm.h — the SDK-facing adapter around the OTA check-in
 * (Item #17 P1-4, PR #10 round-2).
 *
 * The DECISION stays the pure host-tested rule vdog_ota_should_confirm() in
 * core/vdog_recovery.c. This header carries only the plumbing around it:
 * read the running and selected records, ask for the RUNNING partition's own
 * image state, and cancel rollback only when the pure rule says so. It is a
 * header of one static-inline function for exactly one reason: the boot path
 * in src/main.c and the host suite in test/test_vdog_ota_confirm/ must
 * execute the SAME lines — the host observes which partition pointer reaches
 * the state lookup and how many times mark-valid is called, instead of
 * re-implementing (and thereby not testing) the boot path.
 *
 * The includer must have esp_ota_ops.h — or a fake declaring the same
 * shapes — visible first. This header deliberately includes no SDK header so
 * the host suite can bind it to its recording fake; the pure rule's header
 * has no SDK dependency at all.
 *
 * Why the state lookup is given the RUNNING partition explicitly (round-2
 * P1): the pinned ESP-IDF 6.1 esp_ota_get_state_partition() answers
 * ESP_ERR_INVALID_ARG for a NULL partition (components/app_update/
 * esp_ota_ops.c, "if (partition == NULL || ota_state == NULL)"), so a NULL
 * here would make pending-verify permanently false and the check-in
 * unreachable. Reading the record of the image that actually booted — rather
 * than the globally active select record the check-in call itself marks — is
 * what stops a healthy fallback boot from certifying the slot that failed to
 * load.
 */
#ifndef VDOG_OTA_CONFIRM_H
#define VDOG_OTA_CONFIRM_H

#include <stdbool.h>

#include "vdog_recovery.h"

/* The four SDK operations the boot path uses, injected so the host suite can
 * observe them. Signatures match esp_ota_ops.h exactly. */
typedef struct {
    const esp_partition_t *(*get_running_partition)(void);
    const esp_partition_t *(*get_boot_partition)(void);
    esp_err_t (*get_state_partition)(const esp_partition_t *partition,
                                     esp_ota_img_states_t *state);
    esp_err_t (*mark_app_valid_cancel_rollback)(void);
} vdog_ota_sdk_t;

/* Everything the boot path needs to report: the four verdicts the pure rule
 * saw, and what the confirmation attempt did. */
typedef struct {
    vdog_ota_confirm_gate_t gate;
    bool confirm_attempted; /* the pure rule said yes → mark-valid was called */
    bool confirmed;         /* ... and the SDK accepted it */
    esp_err_t mark_err;     /* only meaningful when confirm_attempted */
    esp_err_t state_err;    /* what the state lookup answered */
} vdog_ota_boot_verdict_t;

static inline vdog_ota_boot_verdict_t vdog_ota_confirm_boot(
    const vdog_ota_sdk_t *sdk, bool board_ok, bool memory_ok) {
    vdog_ota_boot_verdict_t verdict;
    const esp_partition_t *running = NULL;
    const esp_partition_t *selected = NULL;
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;

    verdict.gate.board_ok = board_ok;
    verdict.gate.memory_ok = memory_ok;
    verdict.gate.running_is_selected = false;
    verdict.gate.running_pending_verify = false;
    verdict.confirm_attempted = false;
    verdict.confirmed = false;
    verdict.mark_err = ESP_OK;
    verdict.state_err = ESP_OK;

    if (sdk == NULL || sdk->get_running_partition == NULL ||
        sdk->get_boot_partition == NULL || sdk->get_state_partition == NULL ||
        sdk->mark_app_valid_cancel_rollback == NULL) {
        /* No operations, no knowledge: every verdict stays false and the
         * pure rule refuses. Fail closed, never assume healthy. */
        verdict.state_err = ESP_FAIL;
        return verdict;
    }

    running = sdk->get_running_partition();
    selected = sdk->get_boot_partition();
    verdict.gate.running_is_selected =
        (running != NULL) && (selected != NULL) &&
        (running->address == selected->address) &&
        (running->size == selected->size);

    /* Explicitly the RUNNING partition, never NULL (see the header note);
     * a NULL running pointer reaches the SDK's own argument check and
     * fails closed as ESP_ERR_INVALID_ARG rather than guessing. */
    verdict.state_err = sdk->get_state_partition(running, &state);
    verdict.gate.running_pending_verify =
        (verdict.state_err == ESP_OK) && (state == ESP_OTA_IMG_PENDING_VERIFY);

    if (vdog_ota_should_confirm(&verdict.gate)) {
        verdict.confirm_attempted = true;
        verdict.mark_err = sdk->mark_app_valid_cancel_rollback();
        verdict.confirmed = (verdict.mark_err == ESP_OK);
    }
    return verdict;
}

#endif /* VDOG_OTA_CONFIRM_H */
