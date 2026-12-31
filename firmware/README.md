# vdog firmware

PlatformIO project for the Seeed Studio XIAO ESP32S3 Sense prototype
(ESP-IDF framework). Environments, exact package pins and the full
command/exit-code matrix live in
[docs/toolchain.md](../docs/toolchain.md); requirements are in
[docs/specs/firmware.md](../docs/specs/firmware.md). This README covers the
project layout, how to build/test it and what the build gates enforce.

Status: Stages 1.1–1.13 merged (BUILD/HOST evidence, including the
auto-starting recorder; `hardware_verified` stays `false`). Everything here
is **BUILD** (cross-compile) or **HOST** (native test) evidence. No device
was connected, flashed, monitored or erased — Part B / hardware soak
qualification stays owner-gated and paused; it needs the identified unit
and explicit authorization.

## Environments

| Environment | Framework | Purpose | Evidence level |
| --- | --- | --- | --- |
| `vdog_xiao_sense_proto` | `espidf` (platform `platformio/espressif32@8.0.0`, board `seeed_xiao_esp32s3`) | cross-build of the prototype image, build gates | **BUILD** |
| `native` | `platformio/native@1.2.1` + Unity `2.6.1` | host unit tests of the portable core in `core/` | **HOST** |

`platform_packages`, the platform/board pins and the Unity/native pins are the
package 0.2 lock matrix — frozen; changing them needs the lead (escalation, not
an edit).

## Commands (run from the repository root)

```sh
pio run -d firmware -e vdog_xiao_sense_proto                                # BUILD
pio run -d firmware -e vdog_xiao_sense_proto -t size                         # BUILD size report
pio test -d firmware -e native                                               # HOST
pio test -d firmware -e vdog_xiao_sense_proto \
    --without-uploading --without-testing                                    # BUILD-only test image
```

Report BUILD and HOST **separately**, and never describe the last command as
executed tests: it compiles and links the embedded test image and reports
`[SKIPPED]` because nothing runs on hardware. Device operations
(`upload`/`monitor`/`erase`/`run` on target, OTA on hardware, eFuse) are not
authorized in this package; see the plan's non-goals.

## Layout

| Path | Owns |
| --- | --- |
| `core/` | portable pure-C11 modules, no SDK/OS headers, C++-consumer-safe: `vdog_core.{h,c}` (semantic version), `vdog_board.{h,c}` (board profile + identity gate), and since 1.2 `vdog_mem.{h,c}` (memory baseline with per-field MEASURED/CONFIGURED evidence tags), `vdog_recovery.{h,c}` (boot-mode classifier + structurally sanitized identity line — MAC tail only + the pure OTA-confirm health gate), `vdog_straps.{h,c}` (strap/reserved/candidate claim gate; GPIO21 stays unclaimed, microphone disabled), since 1.3 `vdog_sensor.{h,c}` (sensor-identity model: PID classification with strict MEASURED/CONFIGURED evidence discipline, qualified profiles, configured bounds) and `vdog_capture.{h,c}` (driver-vtable capture core: media-v1-bounded JPEG structure validation over the exact T.81 SOF set, bounded queue with consumer-token ownership, MEASURED fps/memory/drop counters, camera pin-map claim gate), and since 1.4 `vdog_sd.{h,c}` (driver-vtable SD storage qualification core: reviewed pin/claim gate, MBR/BPB FAT32 classification by geometry only, no-format and no-pre-qualification-write invariants that are mechanical — the vtable has no raw-write and no format entry — 64-bit capacity sanity, chunked explicit-offset read/write/sync/truncate, generation-checked handles, per-op latency measured from the injected clock only) and `vdog_sd_led.{h,c}` (GPIO21 SD-CS / user-LED single-owner arbitration with unforgeable generation tokens and the pad-write gate every blink/heartbeat/PWM path must pass). Built by `native` via `lib_deps` **and** by the target through the component wrappers |
| `components/vdog_core/`, `components/vdog_board/` | thin IDF-component wrappers (`idf_component_register`) that expose `core/` under a namespaced component name; `components/vdog_board/vdog_board_idf.c` is the target-side adapter that turns `CONFIG_*` macros into a profile; `vdog_board_hw.{h,c}` (1.2) is the read-only memory/identity adapter (chip queries only, no pin driving, no strap claims, no microphone init); `components/vdog_camera/` (1.3) is the camera adapter component — `vdog_camera_idf.c` is the only translation unit allowed to include the pinned `esp_camera.h`/`sensor.h`, and is reached at runtime through the recorder's camera-initialisation hook (OV5640 expected) ; `components/vdog_sd/` (1.4) is the SD adapter component — `vdog_sd_idf.c` is the only translation unit allowed to include the pinned SD-over-SPI/sdmmc/FatFs headers, it keeps the raw card path separate from the filesystem path and pins `format_if_mount_failed = false`, and is set up by `vdog_recorder_idf_start()` on boot |
| `src/` | IDF `main` component (`main.c`, `idf_component.yml` with the pinned camera dependency) |
| `test/test_vdog_core/`, `test/test_vdog_board/`, `test/test_vdog_mem/`, `test/test_vdog_recovery/`, `test/test_vdog_straps/`, `test/test_vdog_ota_confirm/`, `test/test_vdog_sensor/`, `test/test_vdog_capture/`, `test/test_vdog_sd/`, `test/test_vdog_sd_led/` | Unity host tests + C++ consumer smoke TUs (1304 host cases: 1291 baseline plus the 13 Stage 1.13 cross-module `test_e2e_x01_*`..`test_e2e_x13_*` cases in `test/test_vdog_segment/`; the `test_vdog_ota_confirm` half drives the target's OTA check-in adapter against a recording SDK fake; the `test_vdog_sensor` half pins the portable sensor-identity model; the `test_vdog_capture` half drives the capture core through a fake driver vtable — fixed two-buffer pool, tracked allocator, crafted media-v1/ITU-T T.81 JPEGs; the `test_vdog_sd` half drives the storage core against a scripted card model (MBR/superfloppy/exFAT/FAT16/FAT12/unformatted/GPT images, capacity lies, write lies, mid-op removal) and compiles the REAL `components/vdog_sd` adapter against an SDK emulation, counting every mount/open/write so refusal paths are proven to touch nothing; the `test_vdog_sd_led` half pins the GPIO21 pad-arbitration token model); `pio test -e native` is the only host harness — the embedded `--without-uploading --without-testing` run is compile/link qualification only (`[SKIPPED]`, never execution) |
| `scripts/` | build-time generators and gates (below) |
| `partitions/vdog_8mb_two_ota.csv` | custom 8MB two-slot OTA table (matches `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME`) |
| `sdkconfig.defaults` | explicit ESP-IDF configuration; keys may be added, never relaxed |
| `build_gen/`, `.pio/`, `.vdog-build-metadata.json`, `sdkconfig.<env>` | generated, gitignored |

Module boundary per [docs/specs/firmware.md §1](../docs/specs/firmware.md):
the `board` module owns validated pins, revision identity, peripherals and the
power/indicator abstraction — never recording/business policy. Semantic version
stays separate from source/build identity: `core/vdog_core.h` owns the
`MAJOR.MINOR.PATCH-SUFFIX`, `scripts/gen_build_meta.py` owns the source SHA and
build id.

## Build gates (proto environment only)

`[env:vdog_xiao_sense_proto]` wires four extra scripts; none of them may ever
be wired into `native`. Three of them (`gen_build_meta.py`,
`check_core_purity.py`, `check_board_config.py`) hard-fail the build if they
are ever loaded in another environment; `test_build_isolation.py` instead
returns silently (a no-op) when its `$PIOENV` is not the proto environment —
its own defensive guard from package 0.9, not a gate:

| Script | When | Fails the build when |
| --- | --- | --- |
| `scripts/test_build_isolation.py` | pre | — (redirects `pio test`/`__test` builds to `.pio/build/vdog_xiao_sense_proto_test` so a test runner can never relink the release images) |
| `scripts/gen_build_meta.py` | post (parse time + build post actions) | `VDOG_SOURCE_SHA`/`VDOG_BUILD_ID` are malformed, or the resolved platform/packages drift from the pinned matrix; emits the gitignored metadata JSON + `build_gen/vdog_build_id.h` |
| `scripts/check_core_purity.py` | post (parse time, every target) | any file in `core/` contains an SDK/RTOS/camera/SD/SPI-SD/NVS token or an SDK-style `#include` — mechanical proof the portable core stays host-buildable |
| `scripts/check_board_config.py` | post (build post actions, after a successful build) | any of the **four agreement layers** disagrees: (1) a required key is not character-for-character declared in `sdkconfig.defaults`, (2) the generated `config/sdkconfig.json` lacks it or holds a different value (type-strict), (3) `components/vdog_board/CMakeLists.txt` definitions drift from the expected board id / PSRAM size, or (4) the effective partition table (PlatformIO `board_build.partitions` + resolved `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME` + the expected CSV) is not the same file; or `$BOARD` is not `seeed_xiao_esp32s3` |

The board gate is the loud half of "no silently inherited PSRAM/flash
defaults". A resolved value alone can be an inherited SDK default or a stale
compiled-in definition, so FOUR independent layers must all agree (source
declaration, resolved config, component definitions, effective partition
table — see the script header). It checks these keys present-and-equal: `IDF_TARGET`,
`ESPTOOLPY_FLASHSIZE_8MB`, `ESPTOOLPY_FLASHMODE_QIO`, `ESPTOOLPY_FLASHFREQ_80M`,
`SPIRAM`, `SPIRAM_MODE_OCT`, `SPIRAM_SPEED_80M`, `PARTITION_TABLE_CUSTOM`,
`PARTITION_TABLE_CUSTOM_FILENAME`, `ESP_CONSOLE_USB_SERIAL_JTAG`,
`ESP_CONSOLE_SECONDARY_NONE`, plus `board == seeed_xiao_esp32s3` (observed from
`$BOARD` — `board` is a PlatformIO board id, not an ESP-IDF Kconfig key).
A failure prints every offending key with expected and actual values and exits
non-zero.

Both gates also run standalone (documented override for
evidence/reproduction):

```sh
python3 firmware/scripts/check_core_purity.py
python3 firmware/scripts/check_board_config.py \
    --sdkconfig firmware/.pio/build/vdog_xiao_sense_proto/config/sdkconfig.json \
    --board seeed_xiao_esp32s3
```

Stage 1.13 adds two more standalone static gates, run as named steps
inside `firmware-build` (PR and main) right after `pio run`:

```sh
uv run --python 3.12 python firmware/scripts/check_stack_usage.py
uv run --python 3.12 python firmware/scripts/check_elf_denylist.py \
    --elf firmware/.pio/build/vdog_xiao_sense_proto/firmware.elf \
    --baseline firmware/scripts/elf_denylist_baseline_473f8f29.txt
```

`check_stack_usage.py` is a two-tier Xtensa `-Os -fstack-usage` gate
over `firmware/core/*.c`: every non-baseline file must stay <= 512 B
per function, and the 41 functions in 7 files listed in
`stack_baseline_473f8f29.json` may not grow. `check_elf_denylist.py`
fails on any forbidden symbol in `firmware.elf` beyond
`elf_denylist_baseline_473f8f29.txt`, on any `vdog_*` global outside
the Stage 1.12 section 12.4 families, and on forbidden tokens in
`firmware/core`, `firmware/components` or `firmware/src` source after
comment stripping. CI also runs the embedded compile-only check as
`firmware-embedded-build-only` and the inspect tests as
`inspect-tests`; the embedded job is BUILD-only — compiled embedded
tests were NOT executed on hardware (all 13 suites report
`[SKIPPED]`).

Tampering a **copy** of the generated `sdkconfig.json` (for example flipping
`SPIRAM_MODE_OCT` to `false`) and pointing the script at it must exit non-zero
naming the key — that negative demo is recorded with exit codes in
[docs/toolchain.md](../docs/toolchain.md) ("Package 1.1 addendum").

The gate follows `gen_build_meta.py`'s policy for redirected test builds: it
registers nothing for `__test`/`nobuild`/`clean` command-line targets and never
fails on a missing or partial `sdkconfig.json` inside a `*_test` build
directory, so `pio test` embedded builds stay unaffected.

## Board identity gate (host-tested logic)

`core/vdog_board.{h,c}` is the single source of truth for what "supported
board" means; the Python gate only reads and compares. Every profile field is
paired with a `field_set` bit, so:

- a key that was never configured → `VDOG_ERR_BOARD_MISSING_FIELD` (checked
  before any value comparison, so missing always outranks wrong);
- a wrong chip/board → `VDOG_ERR_BOARD_UNSUPPORTED_TARGET`;
- wrong flash size/mode/frequency → `VDOG_ERR_BOARD_FLASH`;
- wrong PSRAM presence/size/mode/speed (including "declared absent") →
  `VDOG_ERR_BOARD_PSRAM`;
- wrong partition table → `VDOG_ERR_BOARD_PARTITIONS`;
- `vdog_board_error_field()` names the offending field for the log line.

`vdog_board_report()` composes the boot line only from a **validated** profile:

```text
vdog 0.2.0-proto board=seeed_xiao_esp32s3 target=esp32s3 flash=8MB-qio-80m psram=8MB-opi-80m
```

`src/main.c` logs that line (or `board config rejected: <reason> (field
<name>)`) in addition to the package 0.2 version/build-identity lines. The
flash/PSRAM numbers are **build configuration** from `sdkconfig.defaults` and
the component definition, not detected hardware — actual capacity and octal
PSRAM detection are DEVICE evidence for packages 1.2–1.4.

## OTA self-test check-in (health + slot gated, Item #17 P1-4)

With rollback enabled (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`) every boot
ends with exactly ONE OTA line — a confirmation, a refusal naming every
verdict, or (if the SDK call itself errors) the failure line:

```text
ota=confirmed (board+memory health gate passed)
ota=not-confirmed (board_ok=<yes|no> memory_ok=<yes|no> running_is_selected=<yes|no> pending_verify=<yes|no>) — rollback NOT cancelled, pending record left as-is
OTA confirmation failed: <esp_err name>
```

The SDK "mark app valid, cancel rollback" call runs ONLY when the portable
rule `vdog_ota_should_confirm()` (`core/vdog_recovery.c`) says so: ALL FOUR
verdicts must hold — the board-identity verdict (`vdog_board_validate`), the
memory-baseline verdict (`vdog_mem_check_baseline`), running partition equal
to the selected boot partition, and the RUNNING image's own record in
pending-verify. No partial credit; NULL fails closed. The two slot verdicts
are not redundancy: the pinned ESP-IDF 6.1 check-in marks the GLOBALLY
ACTIVE select record, so after a fallback boot (selected slot failed to
LOAD, previous slot running) health alone would certify the slot whose
image never booted. A refusal leaves any pending record untouched. The state
lookup is asked for the RUNNING partition explicitly — the pinned SDK
answers `ESP_ERR_INVALID_ARG` for a NULL partition, so a NULL would make the
check-in unreachable. The rule is host-pinned by four `test_vdog_recovery`
cases, and the boot path itself by eight `test_vdog_ota_confirm` cases that
drive `src/vdog_ota_confirm.h` (the header-only adapter `main.c` calls)
against a recording SDK fake: which partition pointer reaches the state
lookup, and that a healthy, selected, pending image calls mark-valid exactly
once while every failing verdict calls it zero times. Expect
`pending_verify=no` on a first boot of freshly flashed firmware —
the bootloader writes the valid sequence record before the app starts, so
that refusal is normal (full bench interpretation in
[docs/hardware-identity.md §2.1](../docs/hardware-identity.md)).

## Recorder auto-start, OV5640-only capture, hardware still unverified

`src/main.c` calls `vdog_recorder_idf_start()` on every boot, after the OTA
check-in: the recorder initialises NVS, sets up the SD path, binds the
supervisor and starts its writer and producer tasks. Recording proceeds
only through the supervisor's SD qualification, salvage/recovery and
camera-initialisation steps. Camera initialisation sets the expected
sensor kind to OV5640, so capture is refused on an OV3660 even though the
pinned driver family supports OV3660; driver-family support is distinct
from this recorder requirement and from device qualification. The
microphone is not initialised. This is compiled/boot behaviour only:
`hardware_verified` remains `false` and physical hardware / Part B
qualification is paused — no boot, capture or SD result on a board is
claimed here. The only pin text in the portable core is the
`PROVISIONAL` comment block in `core/vdog_board.h`, which records that
[hardware/prototype-a/pin-map.csv](../hardware/prototype-a/pin-map.csv) is
candidate-only (`CANDIDATE_NOT_APPROVED`, wiring not approved) and that its
GPIO21 SD-CS/user-LED sharing is **unresolved**. `check_core_purity.py` keeps
`core/` free of camera/SD code mechanically.
