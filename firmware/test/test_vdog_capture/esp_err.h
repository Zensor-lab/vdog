/*
 * Host-build stub of esp_err.h (package 1.3 Part A, reviewer round 4).
 *
 * Lets the TARGET adapter source (components/vdog_camera/vdog_camera_idf.c)
 * compile and link into the native test binary so the real adapter code —
 * init rollback, first-use state, deferred teardown, sealed status — is
 * exercised on the host, not just modeled. Never used by any boot path;
 * the ESP-IDF build always sees the real header.
 */
#ifndef VDOG_HOST_STUB_ESP_ERR_H
#define VDOG_HOST_STUB_ESP_ERR_H

#ifndef ESP_PLATFORM   /* target always uses the real IDF header */

typedef int esp_err_t;

#define ESP_OK    0
#define ESP_FAIL  (-1)

#endif /* !ESP_PLATFORM */

#endif /* VDOG_HOST_STUB_ESP_ERR_H */
