"""Drift guard: the C salvage battery must track the recovered-prefix fixture.

``firmware/test/test_vdog_segment/test_vdog_salvage.c`` pins the golden
bytes of ``contracts/fixtures/media/valid/recovered-prefix/`` — the payload,
index and manifest a Stage 1.7 recovery publication has to reproduce
BYTE-EXACTLY (``test_sal_golden_recovered_manifest_bytes``). Those pins were
written by hand from the fixture, so nothing else in CI notices when the
contract fixture (or the frozen manifest/index grammar) moves underneath
them: the C test would keep comparing its own stale copies and pass.

This test regenerates every pinned value straight from the contract fixture
— sizes re-read, digests re-hashed, the index chain re-verified against the
payload, the duration re-derived from the frozen rule — and fails if the C
battery disagrees with the contract source of truth in any byte.
"""

from __future__ import annotations

import hashlib
import json
import math
import re
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
FIXTURE = REPO_ROOT / "contracts/fixtures/media/valid/recovered-prefix"
CHECKSUMS = FIXTURE / "checksums.json"
BATTERY = REPO_ROOT / "firmware/test/test_vdog_segment/test_vdog_salvage.c"

DURATION_HARD_MAX = 120_000_000
FRAMES_MAX = 3600
CLIP_ID_RE = r"[0-9a-f]{32}-[0-9a-f]{8}"


def _sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _index_lines(blob: bytes) -> list[dict]:
    text = blob.decode("utf-8")
    assert text.endswith("\n"), "index must end with a newline"
    return [json.loads(line) for line in text.splitlines()]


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


def _golden_case() -> str:
    """The body of the C golden-bytes case: the only place the pins live."""
    source = BATTERY.read_text()
    start = source.index("void test_sal_golden_recovered_manifest_bytes(void)")
    end = source.index("\n}\n", start)
    return source[start:end]


def _pin(pattern: str) -> str:
    m = re.search(pattern, _golden_case(), re.S)
    assert m, "the C golden salvage case no longer contains %r" % pattern
    return m.group(1)


def test_checksums_match_the_fixture_files() -> None:
    """The fixture's own digest manifest is still true of its bytes."""
    sums = json.loads(CHECKSUMS.read_text())
    assert sums["v"] == 1
    assert set(sums["files"]) == {
        "video.mjpg",
        "frames.jsonl",
        "manifest.json",
    }
    for name, entry in sums["files"].items():
        path = FIXTURE / name
        assert path.is_file(), "fixture file %s disappeared" % name
        assert entry["bytes"] == path.stat().st_size, "%s byte count drifted" % name
        assert entry["sha256"] == _sha(path), "%s digest drifted" % name


def test_manifest_is_canonical_and_carries_the_recovery_pair() -> None:
    """[B1-4] close_reason "recovery" and recovered:true are all-or-nothing,
    and the file stays the canonical compact rendering the firmware emits
    byte-for-byte."""
    raw = (FIXTURE / "manifest.json").read_bytes()
    manifest = json.loads(raw.decode("utf-8"))

    # canonical compact: no spaces, member order preserved, exactly one
    # trailing LF (the firmware's manifest writer terminates its last line)
    assert raw.endswith(b"\n") and not raw.endswith(b"\n\n"), \
        "manifest.json must end in exactly one newline"
    assert raw[:-1] == json.dumps(
        manifest, separators=(",", ":"), ensure_ascii=False
    ).encode("utf-8"), "manifest.json is not canonical compact"

    assert manifest["v"] == 1
    assert manifest["close_reason"] == "recovery"
    assert manifest["recovered"] is True, "the pair is all-or-nothing [B1-4]"

    files = manifest["files"]
    assert set(files) == {"video.mjpg", "frames.jsonl"}
    for name, entry in files.items():
        path = FIXTURE / name
        assert entry["bytes"] == path.stat().st_size, "%s size drifted" % name
        assert entry["sha256"] == _sha(path), "%s digest drifted" % name

    profile = manifest["profile"]
    assert profile["width"] >= 1 and profile["height"] >= 1
    assert profile["nominal_fps"] >= 1
    assert 1 <= manifest["frame_count"] <= FRAMES_MAX
    assert re.fullmatch(CLIP_ID_RE, manifest["clip_id"]), "frozen clip-id shape"

    # the duration rule: min(last_t_us + ceil(1e6/fps), 120 s)
    last_t_us = _index_lines((FIXTURE / "frames.jsonl").read_bytes())[-1]["t_us"]
    expected = min(
        last_t_us + math.ceil(1_000_000 / profile["nominal_fps"]),
        DURATION_HARD_MAX,
    )
    assert manifest["duration_us"] == expected, "duration rule drifted"

    # the clock pair: "unknown" answers null for BOTH clock fields
    clock = manifest["clock"]
    if clock["source"] == "unknown":
        assert clock["start_utc"] is None and clock["uncertainty_ms"] is None


def test_index_chain_is_true_of_the_payload() -> None:
    """The chain the salvage verifier re-derives (seq, offset, size, t_us,
    crc32 over the declared slice) still holds for the fixture bytes."""
    payload = (FIXTURE / "video.mjpg").read_bytes()
    lines = _index_lines((FIXTURE / "frames.jsonl").read_bytes())
    frames = _split_jpeg_frames(payload)

    assert len(lines) == len(frames), "index and payload disagree on frames"
    offset = 0
    previous_t = None
    for position, line in enumerate(lines):
        assert line["v"] == 1
        assert set(line) == {"v", "seq", "offset", "size", "t_us", "crc32"}
        assert line["seq"] == position, "seq must equal the frame position"
        assert line["offset"] == offset, "offset must be the running sum"
        assert line["size"] == len(frames[position]), "slice length drifted"
        blob = payload[offset : offset + line["size"]]
        assert len(blob) == line["size"], "index runs past the payload"
        assert blob == frames[position], "index slice is not the JPEG frame"
        assert re.fullmatch(r"[0-9a-f]{8}", line["crc32"]), "crc must be lower hex"
        assert "%08x" % (zlib.crc32(blob) & 0xFFFFFFFF) == line["crc32"], (
            "crc32 drifted for frame %d" % position
        )
        if position == 0:
            assert line["t_us"] == 0, "the first frame is the clip's zero"
        else:
            assert line["t_us"] > previous_t, "t_us must strictly increase"
        previous_t = line["t_us"]
        offset += line["size"]
    assert offset == len(payload), "the payload must end where the index stops"


def test_c_battery_pins_the_fixture_bytes() -> None:
    """The staged buffers and pinned sizes in the C golden case are the
    fixture's real sizes: the moment the fixture moves, this fails."""
    payload = (FIXTURE / "video.mjpg").read_bytes()
    index = (FIXTURE / "frames.jsonl").read_bytes()
    manifest = (FIXTURE / "manifest.json").read_bytes()
    manifest_doc = json.loads(manifest.decode("utf-8"))

    assert _pin(r"static uint8_t pay\[(\d+)\];") == str(len(payload))
    assert _pin(r"static uint8_t idx\[(\d+)\];") == str(len(index))
    assert _pin(r"static uint8_t want\[(\d+)\];") == str(len(manifest))
    for size, needle in (
        (len(payload), "payload bytes"),
        (len(index), "index bytes"),
        (len(manifest), "manifest bytes"),
    ):
        assert re.search(
            r"TEST_ASSERT_EQUAL_UINT_MESSAGE\(%du,\s*\(unsigned\)rd,\s*\"%s\"\)"
            % (size, re.escape(needle)),
            _golden_case(),
        ), "the C golden case pins a stale %s" % needle

    # the digests the C path is measured against are the fixture's own
    assert manifest_doc["files"]["video.mjpg"]["sha256"] == _sha(
        FIXTURE / "video.mjpg"
    )
    assert manifest_doc["files"]["frames.jsonl"]["sha256"] == _sha(
        FIXTURE / "frames.jsonl"
    )

    # the clip the C case seeds is the clip the manifest speaks for
    clip_id = _pin(r'const char \*cid = "([^"]+)"')
    assert clip_id == manifest_doc["clip_id"], (
        "the C golden case pins %s, the fixture says %s"
        % (clip_id, manifest_doc["clip_id"])
    )

    # and the fixture lives under the path the C runner resolves from firmware/
    assert "../contracts/fixtures/media/valid/recovered-prefix/" in _golden_case()
