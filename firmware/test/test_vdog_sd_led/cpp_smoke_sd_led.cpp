/* C++ consumption smoke test for the pad-arbitration header (package 1.4). */
#include <cstring>

#include "vdog_sd_led.h"

extern "C" int vdog_sd_led_cpp_smoke(void);

extern "C" int vdog_sd_led_cpp_smoke(void)
{
    vdog_sd_led_t st;
    vdog_sd_led_token_t tok = 0u;
    std::memset(&st, 0, sizeof(st));
    vdog_sd_led_init(&st);
    if (vdog_sd_led_acquire_sd(&st, &tok) != VDOG_OK) {
        return 1;
    }
    if (vdog_sd_led_allow_effect(&st, VDOG_SD_LED_EFFECT_DIRECT) !=
        VDOG_ERR_SD_LED_REFUSE) {
        return 2;
    }
    if (vdog_sd_led_release(&st, VDOG_SD_LED_SD, tok) != VDOG_OK) {
        return 3;
    }
    return (vdog_sd_led_owner(&st) == VDOG_SD_LED_FREE) ? 0 : 4;
}
