# Thin IDF-component wrapper (package 1.3, plan A3) so the portable
# capture modules get a namespaced component name ("vdog_camera") while the
# canonical pure-C sources stay in firmware/core/ (shared verbatim with the
# PlatformIO `native` test env via lib_deps) — mirrors the
# components/vdog_board pattern.
#
# vdog_camera_idf.c is the TARGET-SIDE adapter: it assembles the reviewed
# (PROVISIONAL) pin configuration into the pinned driver's own
# configuration structure, implements the portable capture core's driver
# vtable against the runtime frame source, and exposes the sensor identity
# probe. It contains NO policy of its own: frame validation, queueing,
# timestamp tie handling and all counters live in core/vdog_capture.c; the
# sensor acceptance model lives in core/vdog_sensor.c; the pin claim gate
# (core/vdog_straps.c, via the vdog_board component) is consulted BEFORE
# any pin could be used.
#
# REQUIRES (plan v2 finding 4): vdog_core/vdog_board (portable modules +
# strap gate), esp32-camera (the pinned ==2.1.9 driver, already a direct
# managed dependency since 0.2 — this component adds no new managed
# dependency), esp_hw_support/esp_psram (baseline memory configuration
# components), esp_timer (receive-time fallback timestamp source) and
# heap (esp_heap_caps.h for MEASURED PSRAM/heap facts; the component that
# ships that header in the pinned framework).
idf_component_register(SRCS "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_sensor.c"
                            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_capture.c"
                            "vdog_camera_idf.c"
                       INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../core" "."
                       REQUIRES vdog_core vdog_board esp32-camera
                                esp_hw_support esp_psram esp_timer heap)
