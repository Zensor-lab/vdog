/*
 * C++ consumption smoke test (package 1.4, plan A4): the portable headers
 * must be includable and usable from C++ (the app is C but the Arduino/
 * PlatformIO layer that eventually mounts storage is C++), including the
 * vtable and handle types.
 */
#include <cstring>

#include "vdog_sd.h"
#include "vdog_sd_led.h"

extern "C" int vdog_sd_cpp_smoke(void);

static int cpp_probe(void *, vdog_sd_card_info_t *out)
{
    std::memset(out, 0, sizeof(*out));
    out->present = 1u;
    return VDOG_SD_DRV_NO_CARD; /* the smoke test never mounts            */
}

extern "C" int vdog_sd_cpp_smoke(void)
{
    vdog_sd_led_t led;
    vdog_sd_led_token_t token = 0u;
    vdog_sd_driver_t drv;
    vdog_sd_config_t cfg;
    vdog_sd_pin_map_t map;
    const char *reason = nullptr;

    std::memset(&led, 0, sizeof(led));
    std::memset(&drv, 0, sizeof(drv));
    std::memset(&cfg, 0, sizeof(cfg));
    vdog_sd_led_init(&led);
    if (vdog_sd_led_acquire_sd(&led, &token) != VDOG_OK) {
        return 1;
    }
    if (vdog_sd_led_allow_effect(&led, VDOG_SD_LED_EFFECT_BLINK) !=
        VDOG_ERR_SD_LED_REFUSE) {
        return 2;
    }
    if (vdog_sd_led_release(&led, VDOG_SD_LED_SD, token) != VDOG_OK) {
        return 3;
    }
    if (vdog_sd_led_allow_effect(&led, VDOG_SD_LED_EFFECT_PWM) != VDOG_OK) {
        return 4;
    }
    drv.probe = &cpp_probe;
    cfg.pins = vdog_sd_reviewed_map;
    cfg.chunk_max = 1024u;
    cfg.drv = &drv;
    map = vdog_sd_reviewed_map;
    if (vdog_sd_check_pin_map(&map, &reason) != VDOG_OK) {
        return 5;
    }
    if (vdog_sd_usable_pool_bytes(20ull) != 17ull) {
        return 6;
    }
    return 0;
}
