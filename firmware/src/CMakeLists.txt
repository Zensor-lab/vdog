# vdog main application component (PlatformIO maps firmware/src to the IDF
# "main" component). The camera driver is a real REQUIRES/link dependency;
# nothing here initializes camera, SD, network or radio (package 0.2 scope).
# Stage 1.1 adds the vdog_board component: board-profile adapter + portable
# identity gate (console reporting only, still no peripheral initialization).
# Stage 1.3 adds the vdog_camera component to REQUIRES so the adapter and
# the portable capture core actually compile and link (plan v2 finding 4);
# Stage 1.4 adds the vdog_sd component to REQUIRES the same way (plan A3).
# Stage 1.5 folds the portable segment writer + hash sources into the
# vdog_sd component's SRCS (see components/vdog_sd/CMakeLists.txt rationale:
# a separate component's archive perturbed IDF link order enough to break the
# byte-identical release-image gate; the writer members are never extracted
# because main.c has ZERO writer call sites).
# main.c itself still contains ZERO camera and ZERO SD call sites:
# link-only, exactly the 0.2 esp32-camera precedent — Part A initializes
# no pin, runs no capture and no storage I/O (plan §6/§8).
#
# esp_driver_usb_serial_jtag is a build-time requirement for the boot-summary
# console path only: main.c reads usb_serial_jtag_is_connected() from
# driver/usb_serial_jtag.h to bound its startup wait and to notice a host that
# attaches after boot. The component is already in the graph (esp_stdio pulls
# in the console driver and force-links its connection monitor whenever
# CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED); naming it here is what puts its
# public header on this component's include path.
idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES vdog_core vdog_board vdog_camera vdog_sd esp32-camera
    PRIV_REQUIRES app_update esp_system esp_timer log unity
                  esp_driver_usb_serial_jtag
)

# Stage 0.9 packet A: generated build-identity header directory
# (firmware/build_gen/, gitignored; written by scripts/gen_build_meta.py
# before compilation). Registered here so the CMake codemodel compile flags
# for this component always carry it, independently of the post-build SCons
# CPPPATH update in the extra script.
target_include_directories(${COMPONENT_LIB} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/../build_gen")
