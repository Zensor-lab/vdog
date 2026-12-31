# System architecture

Status: baseline revised 2026-11-16 for XIAO ESP32S3 Sense, 32GB FAT32 first
and nominal 3.7V 1000mAh. See [decision review](hardware-decision-review.md)
and [PlatformIO support](platformio-support.md).
Wire/file contracts live in
[interfaces](specs/interfaces.md) and [media format](specs/media-format.md).

```mermaid
flowchart LR
  Camera[Identified Sense camera] --> Recorder[XIAO ESP32S3 Sense recorder]
  Recorder -->|Sense SPI socket| SD[32GB FAT32 originals]
  Phone[Flutter Android / iOS] <-->|Local HTTPS over Wi-Fi| Recorder
  SD -->|Manual import during development| Tools[Desktop validation tools]
  Phone -->|Optional authenticated upload| API[Rust self-hosted API]
  Recorder -.->|Optional later sync with resource gate| API
  API --> DB[SQLite metadata]
  API --> Store[Private filesystem originals]
  Store --> Worker[Isolated FFmpeg worker]
  Worker --> Exports[MP4 / stabilized derivatives]
```

## 1. Delivery boundaries

Stage 1 is a standalone recorder. Bench validation tools may inspect SD files;
there is no dependency on a finished phone app or backend. Stage 2 adds local
ownership, control, preview, resumable download, raw playback, and signed OTA.
Stage 3 adds optional self-hosted storage, exports, stabilization and events.
Host-side stabilization feasibility starts early using Stage 1 samples.

The application does not become a mandatory proxy for recording. The backend
does not become the source of truth for device ownership or local availability.
Offline operation remains a first-class state throughout all stages.

## 2. Source layout (shipped state, Stage 1.13 merged)

| Location | State | Responsibility |
| --- | --- | --- |
| `firmware/` | Implemented through Stage 1.13 (BUILD/HOST; auto-starting recorder compiled, `hardware_verified=false`, Part B paused) | PlatformIO/ESP-IDF C components, partitions, board definitions, host tests |
| `hardware/` | Preparation only | Revisioned schematic, BOM, pin table, layout, enclosure and assembly artifacts |
| `app/` | Planned | Flutter/Dart mobile app, platform integrations, parser/player and tests |
| `backend/` | Planned | Rust API/worker, migrations, storage, deployment examples |
| `contracts/` | Implemented (0.6 merged) | JSON schemas, OpenAPI, valid/invalid fixtures and API examples |
| `tools/` | Implemented | Firmware release packaging/installer, contracts validation, media inspection |
| `docs/` | Implemented | Requirements, plans, measured evidence and operating documentation |

`app/` and `backend/` are still planned; do not add empty application skeletons
merely to make a diagram look implemented.

## 3. Device ownership and resource boundaries

Camera acquisition owns camera frame buffers until the SD writer consumes or
drops a frame. The writer alone mutates clip files. Network readers get immutable
finalized files; preview copies at most one reduced-rate JPEG with a bounded
lifetime. Control changes go through a serialized supervisor. SD operations,
downloads and pruning are scheduled through one storage coordinator.

Low priority work is shed in this order: preview, downloads/sync, optional IMU,
then explicit recording fault if the recording path itself cannot progress.
Never accumulate an unbounded frame queue. Never report a dropped frame as
recorded. Record actual timestamps, counts, gaps and faults.

## 4. Cross-component invariants

1. An original clip is immutable after finalization and has a stable ID and
   content hashes. Renaming directories is not sufficient evidence of durability.
2. Device monotonic time orders frames; UTC may be unknown. A phone time update
   cannot reorder or duplicate frames. Clock corrections start a new segment.
3. A download lease prevents pruning the relevant clip for at most 5 minutes.
   Lease renewal is bounded by storage pressure. A client must handle expiry.
4. Backend possession is confirmed only after manifest, media, index and hashes
   validate and a durable commit succeeds. Transport success alone is insufficient.
5. Event pinning, playback and OTA do not modify original bytes.
6. Acknowledgements describe completed persistence, not merely queued work.
7. All media processing takes bounded inputs; uploaded files, filenames and
   parameters are untrusted even on a home network.

## 5. Toolchain baseline (shipped in 0.2, extended through 1.13)

PlatformIO with ESP-IDF C for FreeRTOS, camera, SD and OTA control; Flutter/Dart
for both mobile OSes (planned); Rust with Axum/Tokio/SQLite for self-hosting
(planned); FFmpeg with the required vid.stab filters for host post-processing
(planned). Package 0.2 selected and qualified the pinned combination:
`platformio/espressif32@8.0.0` / ESP-IDF v6.1.0 with 8MB flash, octal PSRAM,
Sense camera, SPI storage and USB configured separately. Do not equate current
upstream ESP-IDF with the version packaged by PlatformIO. See the support
document. The firmware build/release pipeline (Stage 0.9) is implemented and
live on `main`; Part B / hardware soak qualification remains paused.


The existing firmware role explicitly expects an existing PlatformIO project.
Package 0.2 first creates a bounded bootstrap assignment and records board,
environment, pinned platform/framework, memory and build evidence. Adapt the role's
project facts before delegating application firmware; do not ask it to guess these
values. Native ESP-IDF or a third-party platform fork is a scope decision if the
official PlatformIO path cannot support the required module/features.

## 6. Deployment and operational model

The wearable power assembly is a removable protected 1S pack, reviewed keyed
connector/switch and the acquired XIAO BAT input/onboard regulation. The old
classic-board 5V boost is not a default. Remove camera/unplug pack for external
charging. Stock onboard charging exists: unplug pack before USB-C service unless
an isolation configuration is reviewed; no additional charge/load-sharing
function is requested. Native USB/BOOT recovery and its power path are qualified
for the actual base/Sense revision. The onboard microphone remains unused.

A 32GB SDHC FAT32 card is the first supported target. The 85% recording pool is
nominally 27.2GB, with proposed local pins ≤2GB inside it and full-bundle headroom.
Report measured useful retention. 72h is an unverified goal; preserving image
usefulness may prevent meeting its ~0.84Mbit/s total capacity ceiling. Backend
quotas are independent; no audio pipeline or automatic quality reduction is added.

First fit is a small dog's chest harness and dry weather. Basic protective
housing/pack restraint precede wear; weather sealing is a future revision with
new validation. Small-first design does not automatically qualify larger-dog fit.

Local Wi-Fi is 2.4GHz, using a configured router/hotspot or a temporary device
SoftAP, enabled only within a physical local-access session. The radio starts
off; there is no remote wake/discovery while it is off. Proposed timers are
300s of authenticated inactivity and a 15min absolute session cap; checkpoint
transfers on expiry and physically reopen for resume. The separate 120s pairing
window governs new ownership, not an existing owner's token access. A hotspot
is useful only while nearby and enabled. The app must explain
local-network permission, internetless Wi-Fi and manual OS join steps. Local
TLS authenticates the device through a QR-pinned certificate; owner bearer tokens
authenticate the phone. The backend uses a separate credential and HTTPS endpoint.

The backend starts as one self-hosted instance with SQLite on local persistent
storage and a single worker. Horizontal scaling and public multi-tenant hosting
are outside v1. Keep original media private, document backup/restore of both DB
and blobs, and keep working files on a quota-limited scratch volume.
