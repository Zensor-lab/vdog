#include <cstring>

#include "vdog_power.h"

extern "C" int vdog_power_cpp_smoke(void);

extern "C" int vdog_power_cpp_smoke(void)
{
    vdog_power_t p;
    vdog_power_sample_t s;

    if (VDOG_ERR_SUP_POWER != -173) {
        return 1;
    }
    if (sizeof(vdog_power_t) > 128u) {
        return 2;
    }
    std::memset(&s, 0, sizeof(s));
    if (vdog_power_init(nullptr) != VDOG_ERR_INVALID_ARG) {
        return 3;
    }
    if (vdog_power_init(&p) != VDOG_OK) {
        return 4;
    }
    s.has_mv = 1;
    s.mv = 3700u;
    s.calibrated = 1;
    if (vdog_power_is_low_power(&s, 3600u) != 0) {
        return 5;
    }
    if (vdog_power_is_low_power(&s, 3700u) != 1) {
        return 6;
    }
    return 0;
}
