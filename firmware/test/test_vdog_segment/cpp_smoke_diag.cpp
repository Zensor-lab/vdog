#include <cstring>

#include "vdog_diag.h"

extern "C" int vdog_diag_cpp_smoke(void);

extern "C" int vdog_diag_cpp_smoke(void)
{
    vdog_diag_t d;

    if (VDOG_ERR_SUP_DIAG != -175) {
        return 1;
    }
    if (sizeof(vdog_diag_t) > 256u ||
        sizeof(vdog_diag_metrics_t) != 80u) {
        return 2;
    }
    if (vdog_diag_init(nullptr) != VDOG_ERR_INVALID_ARG) {
        return 3;
    }
    if (vdog_diag_init(&d) != VDOG_OK) {
        return 4;
    }
    if (std::strcmp(vdog_diag_error_name(4242), "unknown error") != 0) {
        return 5;
    }
    return 0;
}
