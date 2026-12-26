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
#
# Package 1.5: the portable segment writer + incremental integrity sources
# (core/vdog_segment.c, core/vdog_hash.c) are registered HERE rather than in
# a separate components/vdog_segment component. Two reasons, both verified
# against the fb9ab99 baseline build:
#   1. main.c has ZERO writer call sites, so the writer must contribute
#      ZERO bytes to the release image. The writer reaches the card only
#      through this component's own vdog_sd core members, and nothing in
#      the app references the writer, so the linker extracts none of these
#      members from libvdog_sd.a (nm on the release ELF shows zero
#      vdog_segment_*/vdog_hash_* symbols).
#   2. Registering them in a NEW component inserted a fresh archive into
#      IDF's alphabetical component/link order between vdog_ota_confirm and
#      vdog_sd; even with no sources registered, that perturbed the
#      gc-sections placement enough to re-lay-out the whole image (175k
#      bytes vs the byte-identical baseline gate, plan v2 verification).
#      Folding into vdog_sd keeps the link order exactly baseline-identical.
# Package 1.6 (this plan, ruling B5): the finalize/publish/enumerate layer
# (core/vdog_finalizer.c + core/vdog_catalog.c) registers HERE for the same
# two reasons the 1.5 writer does — main.c references neither, so the
# release image extracts none of these members, and a NEW component would
# perturb IDF's link order away from the byte-identical baseline gate.
# Package 1.7: the boot salvage (core/vdog_salvage.c) registers HERE for
# exactly the same reasons — no boot hook references it yet (integration
# is a later stage), so the release image extracts zero of its bytes, and
# a NEW component would perturb the baseline link order.
# Package 1.8: the storage-policy authority (core/vdog_pruner.c) registers
# HERE for exactly the same reasons — no boot hook or route references it
# yet, so the release image extracts zero of its bytes, and a NEW component
# would perturb the baseline link order.
# Package 1.9 (plan §3.2): the wall-clock authority (core/vdog_clock.c)
# registers HERE for exactly the same reasons — no route or boot hook
# references it yet, so the release image extracts zero of its bytes, and
# a NEW component would perturb the baseline link order.
# Package 1.9 (plan §3.2/§7.4): the durable settings core
# (core/vdog_settings.c) and its key-value adapter (vdog_settings_idf.c)
# register HERE for the same reasons; nothing references the bind face
# yet, so the release image extracts zero of their bytes and gc-sections
# drops the adapter (and the store with it) — the §9.5 nm gate proves it.
idf_component_register(SRCS "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_sd.c"
                            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_sd_led.c"
                            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_segment.c"
                            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_hash.c"
                            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_finalizer.c"
                            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_catalog.c"
                            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_salvage.c"
                            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_pruner.c"
            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_prune_old.c"
                            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_clock.c"
            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_settings.c"
            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_supervisor.c"
            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_power.c"
            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_indication.c"
            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_diag.c"
                            "${CMAKE_CURRENT_LIST_DIR}/../../core/vdog_recorder.c"
                            "vdog_sd_idf.c"
                            "vdog_settings_idf.c"
                            "vdog_supervisor_idf.c"
                            "vdog_recorder_idf.c"
                       INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../core" "."
                       PRIV_REQUIRES nvs_flash bootloader_support esp_system
                       REQUIRES vdog_core vdog_board vdog_camera fatfs sdmmc
                                esp_driver_sdspi esp_driver_spi esp_timer
                                esp_hw_support esp_driver_gpio)
