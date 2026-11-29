# Thin IDF-component wrapper (package 1.4, plan A3) so the portable SD
# qualification modules get a namespaced component name ("vdog_sd") while
# the canonical pure-C sources stay in firmware/core/ (shared verbatim
# with the PlatformIO `native` test env via lib_deps) — mirrors the
# components/vdog_camera pattern.
#
# vdog_sd_idf.c is the TARGET-SIDE adapter: it implements the portable
# core's driver vtable on the pinned IDF stack with the reviewed
# (PROVISIONAL) pin configuration. It contains NO policy of its own:
# classification, capacity
# sanity, the recording gate, chunking, handle ownership, latency
# telemetry and the GPIO21 CS/user-LED arbitration all live in
# core/vdog_sd.c + core/vdog_sd_led.c; the pin claim gate
# (core/vdog_straps.c, via the vdog_board component) is consulted BEFORE
# any pin could be used.
#
# REQUIRES: vdog_board (portable modules + strap gate, which already
# compiles core/vdog_straps.c), fatfs (VFS mount/unmount + FatFs file
# API + the pinned split-mount pair), sdmmc + esp_driver_sdspi +
# esp_driver_spi (raw card init/reads over SPI, all in-tree since 0.x —
# NO new managed dependency, NO lockfile churn), esp_timer (the
# monotonic microsecond clock), esp_hw_support (pad/host types) and
# esp_driver_gpio (the explicit CS21 pull-up the reviewed map requires).
idf_component_register(SRCS "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_sd.c"
                            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_sd_led.c"
                            "vdog_sd_idf.c"
                       INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../core" "."
                       REQUIRES vdog_core vdog_board fatfs sdmmc
                                esp_driver_sdspi esp_driver_spi esp_timer
                                esp_hw_support esp_driver_gpio)
