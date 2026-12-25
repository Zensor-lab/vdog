"""Deterministic test-fixture synthesis only; never imported by production code.

The embedded JPEGs are real decodable 16x16 baseline/progressive JPEGs
(DQT + DHT + SOF + SOS + Huffman-coded MCUs + EOI), generated once with a
pinned Pillow and frozen here as hex so tests need no encoder at runtime.
"""

from __future__ import annotations

import hashlib
import json
import zlib
from pathlib import Path

DEVICE_ID = "0123456789abcdef0123456789abcdef"
BOOT_ID = "39dba04fcee20cb62d55bb235c3392ec"
CLIP_ID = f"{BOOT_ID}-00000000"

_BASELINE_HEX = (
    "ffd8ffe000104a46494600010100000100010000"
    "ffdb004300050304040403050404040505050607"
    "0c08070707070f0b0b090c110f1212110f111113"
    "161c1713141a1511111821181a1d1d1f1f1f1317"
    "2224221e241c1e1f1effc0000b08001000100101"
    "1100ffc400150001010000000000000000000000"
    "0000000700ffc400181000020300000000000000"
    "00000000000000062332a1ffda0008010100003f"
    "00114b58a47836a5ac523c24b58a47836a5ac523"
    "c3ffd9"
)
_PROGRESSIVE_HEX = (
    "ffd8ffe000104a46494600010100000100010000"
    "ffdb004300050304040403050404040505050607"
    "0c08070707070f0b0b090c110f1212110f111113"
    "161c1713141a1511111821181a1d1d1f1f1f1317"
    "2224221e241c1e1f1effc2000b08001000100101"
    "1100ffc400150001010000000000000000000000"
    "0000000600ffda000801010000000110da6fffc4"
    "0015100101000000000000000000000000000004"
    "00ffda000801010001050211a11a11a11affc400"
    "1510010100000000000000000000000000000031"
    "ffda0008010100063f028888ffc4001510010100"
    "0000000000000000000000000031ffda000801"
    "0100013f218912244fffda00080101000000106f"
    "ffc4001510010100000000000000000000000000"
    "0000f1ffda0008010100013f108c8c8c8cffd9"
)


def make_jpeg(width: int = 16, height: int = 16, seed: str = "vdog-1.11") -> bytes:
    """Return the real decodable minimal baseline JPEG (16x16)."""
    return bytes.fromhex(_BASELINE_HEX)


def make_progressive_jpeg(width: int = 16, height: int = 16, seed: str = "vdog-1.11") -> bytes:
    """Return a real decodable progressive JPEG with multiple SOS scans."""
    return bytes.fromhex(_PROGRESSIVE_HEX)


def crc32_hex(data: bytes) -> str:
    return format(zlib.crc32(data) & 0xFFFFFFFF, "08x")


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def write_compact(path: Path, obj) -> None:
    path.write_text(json.dumps(obj, separators=(",", ":")), encoding="utf-8")


def make_profile() -> dict:
    return {"width": 16, "height": 16, "nominal_fps": 15, "jpeg_quality": 40}


def make_clock() -> dict:
    return {"source": "unknown", "start_utc": None, "uncertainty_ms": None}


def frame_records(frames, step_us: int = 66667) -> list:
    records, offset = [], 0
    for seq, data in enumerate(frames):
        records.append({"v": 1, "seq": seq, "offset": offset, "size": len(data),
                        "t_us": seq * step_us, "crc32": crc32_hex(data)})
        offset += len(data)
    return records


def build_clip(directory: Path, frame_count: int = 3, *, duration_us=None,
               recovered: bool = False, close_reason: str = "duration") -> dict:
    """Write a valid finalized clip; return {'records', 'manifest', 'frames'}."""
    directory.mkdir(parents=True, exist_ok=True)
    frames = [make_jpeg(seed=f"frame-{i}") for i in range(frame_count)]
    payload = b"".join(frames)
    records = frame_records(frames)
    index_text = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in records)
    if duration_us is None:
        duration_us = (records[-1]["t_us"] + 66667) if not recovered else min(
            records[-1]["t_us"] + 66667, 120_000_000)
    if recovered:
        close_reason = "recovery"
    manifest = {
        "v": 1, "device_id": DEVICE_ID, "boot_id": BOOT_ID, "clip_id": CLIP_ID,
        "capture_order": 42, "firmware_version": "0.1.0",
        "hardware_revision": "xiao-esp32s3-sense-proto-a", "profile": make_profile(),
        "clock": make_clock(), "start_boot_us": 1000000, "duration_us": duration_us,
        "frame_count": frame_count, "dropped_frames": 0, "close_reason": close_reason,
        "recovered": recovered,
        "files": {
            "video.mjpg": {"bytes": len(payload), "sha256": sha256_hex(payload)},
            "frames.jsonl": {"bytes": len(index_text.encode()), "sha256": sha256_hex(index_text.encode())},
        },
    }
    (directory / "video.mjpg").write_bytes(payload)
    (directory / "frames.jsonl").write_text(index_text, encoding="utf-8")
    write_compact(directory / "manifest.json", manifest)
    return {"records": records, "manifest": manifest, "frames": frames}


def build_active_clip(directory: Path, frame_count: int = 2, *,
                      payload_name: str = "video.mjpg.part",
                      index_name: str = "frames.jsonl.part") -> dict:
    """Write a valid active clip (no manifest); return info dict."""
    directory.mkdir(parents=True, exist_ok=True)
    frames = [make_jpeg(seed=f"active-{i}") for i in range(frame_count)]
    payload = b"".join(frames)
    records = frame_records(frames)
    index_text = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in records)
    active = {
        "v": 1, "device_id": DEVICE_ID, "boot_id": BOOT_ID, "clip_id": CLIP_ID,
        "capture_order": 42, "firmware_version": "0.1.0",
        "hardware_revision": "xiao-esp32s3-sense-proto-a", "profile": make_profile(),
        "clock": make_clock(), "start_boot_us": 1000000,
    }
    (directory / payload_name).write_bytes(payload)
    (directory / index_name).write_text(index_text, encoding="utf-8")
    write_compact(directory / "active.json", active)
    return {"records": records, "active": active, "frames": frames}


def seal(body: str) -> str:
    return f'{body},"crc32":"{crc32_hex(body.encode())}"' + "}\n"


def reserve_line(order: int) -> str:
    return seal(f'{{"v":1,"op":"reserve","capture_order":{order}')


def clip_line(order: int = 42, clip_id: str = CLIP_ID, *, duration_us: int = 266667,
              frame_count: int = 3, byte_count: int = 1000, close_reason: str = "duration",
              recovered: bool = False, start_utc=None) -> str:
    utc = "null" if start_utc is None else json.dumps(start_utc)
    body = (f'{{"v":1,"op":"clip","clip_id":"{clip_id}","capture_order":{order},'
            f'"start_boot_us":1000000,"start_utc":{utc},"duration_us":{duration_us},'
            f'"frame_count":{frame_count},"bytes":{byte_count},'
            f'"close_reason":"{close_reason}","recovered":{str(recovered).lower()}')
    return seal(body)

