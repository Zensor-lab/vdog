# Bench assignment — package 1.2 Part B (device half)

Status: **GATED — not started.** Every row below is the bounded authorization
for ONE future session on the owner's hardware. This package's Part A made
**zero** device claims; no DEVICE evidence exists anywhere in the 1.2 tree.
This session may begin only when ALL wake conditions in §1 are recorded here
(plus the lead's release of the reviewed Part A commit).

## 1. Wake conditions (record all, with date + who)

| Condition | Source | Status |
| --- | --- | --- |
| Board marking photos delivered (0.3 check 1: base board, Sense side, camera/ribbon, flash + PSRAM markings) | owner | PENDING |
| **Part A merged to main** (PR #6 merge commit exists — §2 commit pair is not formable before it; the plan gates Part B on the merge, so the wake table requires it too) | Team Leading developer | PENDING |
| Port re-identified at operation time (see §5 procedure — a previously recorded path is never trusted) | operator (this bot) | PENDING |
| Lead released the reviewed Part A commit for device work | Team Leading developer | PENDING |
| Electrical equipment staged (multimeter + inline USB-C power meter) for the owner-performed §3 step 4 | owner (availability confirmed by the lead 2026-11-28) | CONFIRMED available; staging at session PENDING |
| `docs/hardware-identity.md` §1 rows transcribed from the photos | operator | PENDING |

## 2. Unit and host

| Field | Value |
| --- | --- |
| Unit | owner's Seeed XIAO ESP32S3 Sense (unit identity PENDING photos; acceptance baseline 8 MB flash / 8 MB octal PSRAM — NOT Plus / N16R8 / classic) |
| Firmware commit | the **Part A main-merge commit** (PR merge SHA) **plus the Part B tip** used for the session (lead finding 6 — not "957b415+1.2 tip") |
| Host | this Mac: macOS 26.6.2 (25G83), arm64; PlatformIO Core 6.2.0; bundled Python 3.12; host python3 3.14.6 |
| Power | **USB from the Mac only; battery physically disconnected** before the first attach |

## 3. Authorized operations (exactly these, nothing else)

1. Upload of the **verified PlatformIO image set** from
   `firmware/.pio/build/vdog_xiao_sense_proto/` at session time:
   `bootloader.bin` @0x0, `partitions.bin` @0x8000, `ota_data_initial.bin`
   @0xf000, `firmware.bin` @0x20000 — these four files exist there after a
   clean build. Do NOT trust the `flash_args` file in that directory: under
   this PlatformIO builder it names IDF-tree paths (`bootloader/bootloader.bin`,
   `partition_table/partition-table.bin`, `vdog_firmware.bin`) that are not
   produced (PR-review round 1 Medium finding; verified against the actual
   build directory 2026-11-28). Re-verify the four names, offsets and sizes
   at session time before any upload (true upload set, plan §6 B2; NOT
   "app-image only"). Before flashing, perform the **partition overlap
   check** from the partition table in that same set.
2. Serial monitor at **115200** for the recorded session only (boot lines,
   `mem:` / `identity:` / board lines, boot-mode drill transcript including
   each raw `boot:0x..` word and reset reason).
3. Port re-identification (procedure §5) as required by 1 and 2.
4. **Owner-performed electrical checks** (plan §6 step 6; equipment confirmed
   by the lead 2026-11-28): USB supply current during normal boot and at
   idle via the **inline USB-C power meter**, and 3V3 rail voltage via the
   **multimeter**. The OWNER does every measurement and supplies the
   readings for `docs/hardware-identity.md` §3; the agent never probes,
   wires or handles leads. Out-of-range reading = stop, record verbatim,
   escalate.

## 4. Forbidden

- `erase` / `erase-flash` / any flash erase of any region.
- eFuse writes of any kind (no read of raw eFuse values into logs either).
- Format of any filesystem; NVS overwrite; filesystem upload.
- Any battery wiring or charging operation (battery stays disconnected).
- Any electrical probing by the agent — multimeter leads and the inline
  USB-C power meter are handled by the owner only (§3 item 4).
- Monitor sessions beyond the recorded one; any operation on a port path
  that was not re-identified for that transition.

## 5. Port procedure (finding 6 — re-identify after EVERY transition)

The qualified console is now the ESP32-S3 **USB-Serial/JTAG** device
(`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG`, one persistent `303A:1001`), so the
mid-boot PHY switch/re-enumeration the USB-OTG/CDC console caused is expected to
be gone, and the ROM `boot:0x..` line is expected on the same path as the app
summary — both are Part B transcript rows to record verbatim, not claims.
Expecting a stable path is reasonable; **reusing** a recorded path is not —
download-mode entry, a replug or a host re-scan can still rename it. Procedure
per attach **and** per BOOT/reset transition (unchanged):

1. `ls /dev/cu.*` before attaching (or before the transition),
2. `ls /dev/cu.*` after,
3. record the exact `/dev/cu.usbmodem*` path delta in the session record,
4. flashing/monitoring targets ONLY that recorded path; anything else
   (including a previously recorded path) is out of scope.

## 6. Session record (filled by the Part B session, never before)

| Field | Value |
| --- | --- |
| Date / operator | PENDING |
| Firmware commit pair (merge + tip) | PENDING |
| Port path per transition (each BOOT/reset step) | PENDING |
| Upload image set (§3 item 1: four PlatformIO files + offsets, re-verified) + overlap-check result | PENDING |
| Boot transcript summary (`vdog_recovery_classify` per line, `boot:0x..`, reset reason) | PENDING |
| `mem:` / `identity:` lines (verbatim) → transcribed to hardware-identity.md §2 | PENDING |
| Recovery drill outcome (USB/BOOT → download mode reproducible?) | PENDING |
| Rails/current | **PENDING — owner-performed** (§3 item 4; multimeter + inline USB-C power meter confirmed by the lead 2026-11-28); readings recorded by the owner in hardware-identity.md §3; agent never claims an unrecorded value |
| GPIO21 / SD-CS vs user-LED | **not claimed** (0.3/E07 pending, Jada's sign-off) |
| Microphone | **never initialized** (product baseline) |
