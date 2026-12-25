import json

from fixtures import build_clip
from tools.inspect.cli import main


def test_export_frames_jsonl_byte_exact(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    out = tmp_path / "out"
    assert main(["export", str(clip), "--out-dir", str(out)]) == 0
    assert (out / "frames.jsonl").read_bytes() == (clip / "frames.jsonl").read_bytes()


def test_export_metadata_shape_and_key_order(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    out = tmp_path / "out"
    assert main(["export", str(clip), "--out-dir", str(out)]) == 0
    metadata = json.loads((out / "metadata.json").read_text())
    assert list(metadata) == [
        "v", "device_id", "boot_id", "clip_id", "capture_order",
        "firmware_version", "hardware_revision", "profile", "clock",
        "start_boot_us", "duration_us", "frame_count", "dropped_frames",
        "close_reason", "recovered", "files", "source_clip_id"]
    assert metadata["source_clip_id"] == metadata["clip_id"]


def test_export_invalid_clip_zero_writes(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    (clip / "frames.jsonl").write_bytes(b"")
    out = tmp_path / "out"
    assert main(["export", str(clip), "--out-dir", str(out)]) == 1
    assert not list(out.rglob("*"))


def test_export_existing_output_refused(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    out = tmp_path / "out"
    assert main(["export", str(clip), "--out-dir", str(out)]) == 0
    assert main(["export", str(clip), "--out-dir", str(out)]) == 2


def test_export_rollback_on_metadata_failure(tmp_path, monkeypatch):
    import tools.inspect.cli as cli
    clip = tmp_path / "clip"; build_clip(clip, 1)
    out = tmp_path / "out"; out.mkdir(); (out / "keep.txt").write_text("keep")
    def boom(*a, **k): raise OSError("simulated write failure")
    monkeypatch.setattr(cli, "write_json_exclusive", boom)
    assert main(["export", str(clip), "--out-dir", str(out)]) == 2
    assert not (out / "frames.jsonl").exists()
    assert (out / "keep.txt").read_text() == "keep"
