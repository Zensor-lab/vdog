"""Drift guard: the C manifest goldens must track the contract fixtures (1.6).

``firmware/test/test_vdog_segment/vdog_fixture_manifests.h`` is a generated
mirror of the two media-valid contract fixtures' ``manifest.json`` files —
the byte-exact publication goldens the finalizer suite streams against. It
was emitted ONCE; nothing in CI otherwise notices when a fixture (or the
finalizer's frozen manifest grammar pinned through it) moves underneath it.

This test regenerates every constant straight from the fixtures and fails
if any byte of the header disagrees with the contract source of truth. It
also re-checks the [B4] agreement (backend page fixture ``bytes`` ==
payload + index lengths) that the catalog page tests lean on.
"""

from __future__ import annotations

import json
import re
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
BASELINE = REPO_ROOT / "contracts/fixtures/media/valid/baseline"
CLOCK_UNKNOWN = REPO_ROOT / "contracts/fixtures/media/valid/clock-unknown"
PAGE_FIXTURE = REPO_ROOT / "contracts/fixtures/backend/valid/clips-page-response-200.json"
HEADER = REPO_ROOT / "firmware/test/test_vdog_segment/vdog_fixture_manifests.h"


def _header_array_bytes(header: str, name: str) -> bytes:
    m = re.search(
        r"static const uint8_t %s\[\d+\] = \{(.*?)\};" % re.escape(name),
        header,
        re.S,
    )
    assert m, "missing array %s in fixture header" % name
    return bytes(int(tok, 16) for tok in re.findall(r"0x([0-9A-Fa-f]{2})", m.group(1)))


def test_baseline_manifest_golden_matches_the_fixture() -> None:
    header = HEADER.read_text()
    blob = (BASELINE / "manifest.json").read_bytes()
    assert "VDOG_FIX_MANIFEST_BASELINE_LEN %uu" % len(blob) in header
    embedded = _header_array_bytes(header, "VDOG_FIX_MANIFEST_BASELINE")
    assert embedded == blob + b"\x00", "baseline manifest golden drifted from " \
        "contracts/fixtures/media/valid/baseline/manifest.json"
    # the golden really is the canonical frozen rendering
    doc = json.loads(blob)
    assert doc["v"] == 1
    assert doc["capture_order"] == 42
    assert doc["frame_count"] == 4
    files = doc["files"]
    assert files["video.mjpg"]["bytes"] == len(
        (BASELINE / "video.mjpg").read_bytes()) == 1712
    assert files["frames.jsonl"]["bytes"] == len(
        (BASELINE / "frames.jsonl").read_bytes()) == 285
    assert (files["video.mjpg"]["bytes"]
            + files["frames.jsonl"]["bytes"]) == 1997  # [B4]


def test_clock_unknown_manifest_golden_matches_the_fixture() -> None:
    header = HEADER.read_text()
    blob = (CLOCK_UNKNOWN / "manifest.json").read_bytes()
    assert "VDOG_FIX_MANIFEST_CLOCK_UNKNOWN_LEN %uu" % len(blob) in header
    embedded = _header_array_bytes(header, "VDOG_FIX_MANIFEST_CLOCK_UNKNOWN")
    assert embedded == blob + b"\x00", "clock-unknown manifest golden drifted"
    doc = json.loads(blob)
    # [B1] the ruling: clock-unknown carries the null clock, 730 B exactly
    assert len(blob) == 730
    assert doc["clock"] == {"source": "unknown", "start_utc": None,
                            "uncertainty_ms": None}
    assert doc["capture_order"] == 44


def test_backend_page_fixture_agrees_with_the_baseline_media() -> None:
    """[B4]: the backend-facing page fixture speaks the SAME byte budget."""
    page = json.loads(PAGE_FIXTURE.read_text())
    clip = page["items"][0] if "items" in page else page["clips"][0]
    assert clip["bytes"] == 1997
    assert clip["frame_count"] == 4
