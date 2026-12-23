#include <cstring>

#include "vdog_indication.h"

extern "C" int vdog_indication_cpp_smoke(void);

extern "C" int vdog_indication_cpp_smoke(void)
{
    vdog_sup_snapshot_t snap;

    if (VDOG_ERR_SUP_INDICATION != -174) {
        return 1;
    }
    if (VDOG_IND_DEBOUNCE_DEFAULT_US != 20000ull ||
        VDOG_IND_LONG_PRESS_DEFAULT_US != 1000000ull) {
        return 2;
    }
    std::memset(&snap, 0, sizeof(snap));
    snap.state = SUP_RECORDING;
    snap.persisted = 0;
    if (vdog_indication_pattern_for(&snap) != VDOG_IND_OFF) {
        return 3;
    }
    snap.persisted = 1;
    if (vdog_indication_pattern_for(&snap) != VDOG_IND_RECORD_HEARTBEAT) {
        return 4;
    }
    snap.state = SUP_FAULT;
    if (vdog_indication_pattern_for(&snap) != VDOG_IND_FAULT_FIVE) {
        return 5;
    }
    return 0;
}
