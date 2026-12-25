#include <cstring>

#include "vdog_supervisor.h"

extern "C" int vdog_supervisor_cpp_smoke(void);

extern "C" int vdog_supervisor_cpp_smoke(void)
{
    vdog_supervisor_t inst;
    vdog_sup_snapshot_t snap;
    int code = 0;

    if (VDOG_ERR_SUP_STATE != -170 || VDOG_ERR_SUP_CONFIG != -171 ||
        VDOG_ERR_SUP_INIT != -172 || VDOG_ERR_SUP_POWER != -173 ||
        VDOG_ERR_SUP_INDICATION != -174 || VDOG_ERR_SUP_DIAG != -175 ||
        VDOG_ERR_SUP_BOOT_ID != -176 || VDOG_ERR_SUP_RADIO != -177) {
        return 1;
    }
    if (sizeof(vdog_supervisor_t) > 1024u ||
        sizeof(vdog_sup_metrics_t) != 80u) {
        return 2;
    }
    std::memset(&inst, 0, sizeof(inst));
    if (vdog_sup_error(&inst, &code) != VDOG_ERR_SUP_STATE) {
        return 3;
    }
    if (vdog_sup_snapshot(&inst, &snap) != VDOG_ERR_SUP_STATE) {
        return 4;
    }
    if (vdog_supervisor_init(nullptr, nullptr, nullptr) !=
        VDOG_ERR_INVALID_ARG) {
        return 5;
    }
    return 0;
}
