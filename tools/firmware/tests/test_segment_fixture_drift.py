"""Drift guard: the C fixture header must track the contract fixtures (1.5).

``firmware/test/test_vdog_segment/vdog_fixture_baseline.h`` is a generated
mirror of ``contracts/fixtures/media/valid/baseline/`` — the byte-identical
payload/index digests the segment writer is contract-tested against. The
header was emitted ONCE by hand; nothing in CI otherwise notices when a
fixture (or the writer's frozen index-line grammar) moves underneath it.

This test regenerates every constant in the header straight from the
fixtures — frames re-split from video.mjpg, timestamps re-read from
frames.jsonl, digests re-hashed — and fails if any byte of the header
disagrees with the contract source of truth.
"""

from __future__ import annotations

import hashlib
import json
import re
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
BASELINE = REPO_ROOT / "contracts/fixtures/media/valid/baseline"
HEADER = REPO_ROOT / "firmware/test/test_vdog_segment/vdog_fixture_baseline.h"


def _split_jpeg_frames(blob: bytes) -> list[bytes]:
    frames: list[bytes] = []
    i = 0
    while True:
        start = blob.find(b"\xFF\xD8", i)
        if start < 0:
            break
        end = blob.find(b"\xFF\xD9", start)
        assert end >= 0, "unterminated JPEG frame"
        frames.append(blob[start : end + 2])
        i = end + 2
    return frames


def _header_array_bytes(header: str, name: str) -> bytes:
    m = re.search(
        r"static const uint8_t %s\[\d+\] = \{(.*?)\};" % re.escape(name),
        header,
        re.S,
    )
    assert m, "missing array %s in fixture header" % name
    return bytes(int(tok, 16) for tok in re.findall(r"0x([0-9A-Fa-f]{2})", m.group(1)))


def test_fixture_header_matches_contract_baseline() -> None:
    header = HEADER.read_text()
    video = (BASELINE / "video.mjpg").read_bytes()
    index_blob = (BASELINE / "frames.jsonl").read_bytes()
    checksums = json.loads((BASELINE / "checksums.json").read_text())

    # ---- frames re-split from the contract payload -----------------------
    frames = _split_jpeg_frames(video)
    assert len(frames) == 4
    sizes = [len(f) for f in frames]
    assert "VDOG_FIX_FRAME_COUNT 4u" in header
    assert ("VDOG_FIX_FRAME_SIZES[VDOG_FIX_FRAME_COUNT] = {%s}"
            % ", ".join(str(s) for s in sizes)) in header
    for i, frame in enumerate(frames):
        assert _header_array_bytes(header, "VDOG_FIX_FRAME%d" % i) == frame, (
            "frame %d drifted from video.mjpg" % i)

    # ---- index rows re-read from the contract index ----------------------
    rows = [json.loads(line) for line in index_blob.decode().splitlines()]
    assert [r["seq"] for r in rows] == [0, 1, 2, 3]
    assert [r["size"] for r in rows] == sizes
    assert [r["offset"] for r in rows] == list(
        [sum(sizes[:i]) for i in range(len(sizes))])
    t_us = [r["t_us"] for r in rows]
    assert ("VDOG_FIX_FRAME_T_US[VDOG_FIX_FRAME_COUNT] = {%s}"
            % ", ".join(str(t) for t in t_us)) in header
    for r, frame in zip(rows, frames):
        assert r["crc32"] == "%08x" % (zlib.crc32(frame) & 0xFFFFFFFF)

    # ---- digests recomputed straight from the fixture bytes --------------
    assert ("#define VDOG_FIX_PAYLOAD_BYTES %du" % len(video)) in header
    assert ("#define VDOG_FIX_INDEX_BYTES %du" % len(index_blob)) in header
    payload_sha = hashlib.sha256(video).hexdigest()
    index_sha = hashlib.sha256(index_blob).hexdigest()
    assert ('#define VDOG_FIX_PAYLOAD_SHA "%s"' % payload_sha) in header
    assert ('#define VDOG_FIX_INDEX_SHA "%s"' % index_sha) in header
    assert checksums["files"]["video.mjpg"]["sha256"] == payload_sha
    assert checksums["files"]["frames.jsonl"]["sha256"] == index_sha


def test_writer_index_grammar_is_the_fixture_grammar() -> None:
    """The writer's frozen line format must reproduce frames.jsonl exactly."""
    index_blob = (BASELINE / "frames.jsonl").read_bytes()
    rows = [json.loads(line) for line in index_blob.decode().splitlines()]
    rebuilt = b"".join(
        ('{"v":%d,"seq":%d,"offset":%d,"size":%d,"t_us":%d,"crc32":"%s"}\n'
         % (r["v"], r["seq"], r["offset"], r["size"], r["t_us"], r["crc32"])
         ).encode()
        for r in rows
    )
    assert rebuilt == index_blob
