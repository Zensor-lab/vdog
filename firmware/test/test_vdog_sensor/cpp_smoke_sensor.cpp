/*
 * C++ consumer smoke check for the vdog portable sensor identity &
 * configuration model (package 1.3, mirrors cpp_smoke_straps.cpp).
 * extern "C" linkage proof for vdog_sensor.{h,c}.
 */
#include "vdog_sensor.h"

extern "C" int vdog_sensor_cpp_smoke(void)
{
    vdog_sensor_id_t measured;
    vdog_sensor_id_t configured;
    vdog_sensor_config_t cfg;
    uint16_t w = 0;
    uint16_t h = 0;

    vdog_sensor_id_from_probe(VDOG_SENSOR_PID_OV5640, &measured);
    if (measured.probed != 1u) {
        return 10;
    }
    if (vdog_sensor_accept_probe(&measured) != VDOG_OK) {
        return 11;
    }
    vdog_sensor_id_from_probe(VDOG_SENSOR_PID_OV2640, &measured);
    if (vdog_sensor_accept_probe(&measured) != VDOG_ERR_SENSOR_UNQUALIFIED) {
        return 12; /* legacy stays rejected from C++ too                    */
    }
    vdog_sensor_id_from_config(VDOG_SENSOR_KIND_OV5640, &configured);
    vdog_sensor_id_from_probe(VDOG_SENSOR_PID_OV5640, &measured);
    if (vdog_sensor_compare(&measured, &configured) != VDOG_OK) {
        return 13;
    }
    cfg.profile = VDOG_SENSOR_PROFILE_SVGA;
    cfg.expected_kind = VDOG_SENSOR_KIND_OV5640;
    cfg.nominal_fps = 31u;
    if (vdog_sensor_check_config(&cfg) != VDOG_ERR_INVALID_ARG) {
        return 14; /* media-v1 nominal bound holds through C++             */
    }
    cfg.nominal_fps = 30u;
    if (vdog_sensor_check_config(&cfg) != VDOG_OK) {
        return 15;
    }
    if (vdog_sensor_profile_dims(cfg.profile, &w, &h) != VDOG_OK) {
        return 16;
    }
    if (w != 800u || h != 600u) {
        return 17;
    }
    if (vdog_sensor_kind_name(VDOG_SENSOR_KIND_OV3660) == 0) {
        return 18;
    }
    return 0;
}
