"""Drift guard for the firmware-produced recorder-e2e golden clip (1.13 WP-2).

The fixture under firmware/test/test_vdog_segment/fixtures/recorder-e2e/
is produced by the C cores on host (segment writer + catalog drain) and
is NOT a contract fixture: contracts/** and tools/contracts/** stay
frozen. This test regenerates every pin from the fixture bytes and
asserts the C X-13 pins in test_vdog_e2e.c agree - any hand edit to
the fixture without regenerating the pins fails here.
"""

from __future__ import annotations

import hashlib
import json
import re
import zlib
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[3]
FIXTURE = REPO_ROOT / "firmware/test/test_vdog_segment/fixtures/recorder-e2e"
E2E_C = REPO_ROOT / "firmware/test/test_vdog_segment/test_vdog_e2e.c"


def _sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def test_fixture_has_exactly_three_files_and_no_checksums():
    assert sorted(p.name for p in FIXTURE.iterdir()) == [
        "frames.jsonl",
        "manifest.json",
        "video.mjpg",
    ]
    assert not (FIXTURE / "checksums.json").exists()


def test_fixture_manifest_matches_recomputed_digests():
    manifest = json.loads((FIXTURE / "manifest.json").read_text())
    video = (FIXTURE / "video.mjpg").read_bytes()
    index = (FIXTURE / "frames.jsonl").read_bytes()
    assert manifest["files"]["video.mjpg"] == {
        "bytes": len(video),
        "sha256": _sha256(video),
    }
    assert manifest["files"]["frames.jsonl"] == {
        "bytes": len(index),
        "sha256": _sha256(index),
    }
    assert manifest["frame_count"] == 3
    assert manifest["profile"] == {
        "width": 16,
        "height": 16,
        "nominal_fps": 15,
        "jpeg_quality": 40,
    }
    assert manifest["clock"] == {
        "source": "unknown",
        "start_utc": None,
        "uncertainty_ms": None,
    }
    assert manifest["close_reason"] == "duration"
    assert manifest["recovered"] is False
    assert manifest["clip_id"].startswith(manifest["boot_id"] + "-")


def test_fixture_index_rows_match_payload_slices():
    video = (FIXTURE / "video.mjpg").read_bytes()
    rows = [json.loads(line) for line in (FIXTURE / "frames.jsonl").read_text().splitlines()]
    assert [r["seq"] for r in rows] == [0, 1, 2]
    offset = 0
    for r in rows:
        assert r["offset"] == offset
        frame = video[offset : offset + r["size"]]
        assert len(frame) == r["size"]
        assert frame[:2] == b"\xff\xd8" and frame[-2:] == b"\xff\xd9"
        assert r["crc32"] == "%08x" % (zlib.crc32(frame) & 0xFFFFFFFF)
        offset += r["size"]
    assert offset == len(video)


def test_c_x13_pins_match_fixture():
    source = E2E_C.read_text()
    manifest = json.loads((FIXTURE / "manifest.json").read_text())
    manifest_bytes = (FIXTURE / "manifest.json").read_bytes()
    for digest in (
        manifest["files"]["video.mjpg"]["sha256"],
        manifest["files"]["frames.jsonl"]["sha256"],
        _sha256(manifest_bytes),
    ):
        assert digest in source, f"X-13 pin {digest} missing from test_vdog_e2e.c"
    assert f'"{manifest["clip_id"]}"' in source
    assert f"{manifest['files']['video.mjpg']['bytes']}ull" in source
    assert f"{manifest['files']['frames.jsonl']['bytes']}ull" in source
    assert f"{manifest['duration_us']}ull" in source


def test_fixture_validates_against_media_schemas():
    jsonschema = pytest.importorskip("jsonschema")
    manifest_schema = json.loads(
        (REPO_ROOT / "contracts/media-v1/manifest.schema.json").read_text()
    )
    frame_schema = json.loads(
        (REPO_ROOT / "contracts/media-v1/frame-record.schema.json").read_text()
    )
    manifest = json.loads((FIXTURE / "manifest.json").read_text())
    jsonschema.validate(manifest, manifest_schema)
    for line in (FIXTURE / "frames.jsonl").read_text().splitlines():
        jsonschema.validate(json.loads(line), frame_schema)
