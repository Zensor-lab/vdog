/*
 * Host-build stub of esp_err.h (package 1.4 Part A). Lets the TARGET SD
 * adapter (components/vdog_sd/vdog_sd_idf.c) compile and link into the
 * native test binary so the real adapter code — raw-init rollback, the
 * split mount, the FatFs file ops — is exercised on the host, not just
 * modeled. Never used by any boot path; the ESP-IDF build always sees the
 * real header (every stub here compiles out under ESP_PLATFORM).
 */
#ifndef VDOG_HOST_STUB_ESP_ERR_H
#define VDOG_HOST_STUB_ESP_ERR_H

#ifndef ESP_PLATFORM   /* target always uses the real IDF header */

typedef int esp_err_t;

#define ESP_OK                 0
#define ESP_FAIL              (-1)
#define ESP_ERR_NO_MEM         0x101
#define ESP_ERR_INVALID_ARG    0x102
#define ESP_ERR_INVALID_STATE  0x103
#define ESP_ERR_NOT_FOUND      0x105
#define ESP_ERR_TIMEOUT        0x107
#define ESP_ERR_INVALID_RESPONSE 0x108
#define ESP_ERR_INVALID_CRC      0x109

#endif /* !ESP_PLATFORM */
#endif /* VDOG_HOST_STUB_ESP_ERR_H */
