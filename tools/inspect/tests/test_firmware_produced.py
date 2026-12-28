"""Stage 1.13 WP-2: tools.inspect CLI over the firmware-produced
recorder-e2e golden fixture (P-03..P-06), plus input immutability
(P-05, snapshot pattern from test_cli.py).
"""

from __future__ import annotations

import hashlib
import json
import shutil
from pathlib import Path

from tools.inspect.cli import main

REPO_ROOT = Path(__file__).resolve().parents[3]
FIXTURE = REPO_ROOT / "firmware/test/test_vdog_segment/fixtures/recorder-e2e"


def _snapshot(path):
    return {
        str(p.relative_to(path)): (p.read_bytes(), p.stat().st_mtime_ns)
        for p in sorted(path.rglob("*"))
        if p.is_file()
    }


def _copy(tmp_path, name="clip"):
    dest = tmp_path / name
    shutil.copytree(FIXTURE, dest)
    return dest


def test_validate_golden_fixture_exits_0_and_has_no_host_path(tmp_path, capsys):
    clip = _copy(tmp_path)
    before = _snapshot(clip)
    assert main(["validate", str(clip)]) == 0
    report = json.loads(capsys.readouterr().out)
    assert report["valid"] is True
    assert report["counts"] == {"frames": 3, "findings": 0}
    assert str(tmp_path) not in capsys.readouterr().out
    assert _snapshot(clip) == before


def test_metrics_golden_fixture_matches_manifest(tmp_path, capsys):
    clip = _copy(tmp_path)
    manifest = json.loads((clip / "manifest.json").read_text())
    assert main(["metrics", str(clip)]) == 0
    metrics = json.loads(capsys.readouterr().out)
    assert metrics["frame_count"] == manifest["frame_count"] == 3
    assert metrics["duration_us"] == manifest["duration_us"]


def test_hash_golden_fixture_matches_manifest_and_x13(tmp_path):
    clip = _copy(tmp_path)
    out = tmp_path / "hash-out"
    assert main(["hash", str(clip), "--out-dir", str(out)]) == 0
    report = json.loads((out / "hashes.json").read_text())
    manifest = json.loads((clip / "manifest.json").read_text())
    by_name = {entry["file"]: entry for entry in report["files"]}
    for name in ("video.mjpg", "frames.jsonl"):
        assert by_name[name]["sha256"] == manifest["files"][name]["sha256"]
        assert by_name[name]["bytes"] == manifest["files"][name]["bytes"]
    assert report["manifest_match"] == {"video.mjpg": True, "frames.jsonl": True}
    assert by_name["manifest.json"]["sha256"] == hashlib.sha256(
        (clip / "manifest.json").read_bytes()
    ).hexdigest() == "d29b748720f23e03edf9c99bd42f6d5fc9dd53a55069b8c8f9440212fe9da333"


def test_mutated_frames_jsonl_fails_validate_without_mutating_inputs(tmp_path, capsys):
    clip = _copy(tmp_path)
    data = bytearray((clip / "frames.jsonl").read_bytes())
    data[10] ^= 0x01
    (clip / "frames.jsonl").write_bytes(bytes(data))
    before = _snapshot(clip)
    assert main(["validate", str(clip)]) == 1
    report = json.loads(capsys.readouterr().out)
    assert report["valid"] is False
    assert report["counts"]["findings"] >= 1
    assert _snapshot(clip) == before
