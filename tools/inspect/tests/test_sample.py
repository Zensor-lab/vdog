import hashlib
import json
from pathlib import Path

from fixtures import build_active_clip, build_clip
from tools.inspect.cli import main


def _sample_dir(tmp_path, clip, *args):
    out = tmp_path / "out"
    assert main(["sample", str(clip), "--out-dir", str(out), *args]) == 0
    return out


def test_sample_at_last_t_us_to_duration_us(tmp_path):
    clip = tmp_path / "clip"
    info = build_clip(clip, 3)  # t_us 0, 66667, 133334; duration 200001
    out = _sample_dir(tmp_path, clip, "--at", "133334,200000")
    assert (out / "samples" / info["manifest"]["clip_id"] / "000002.jpg").is_file()
    # Both times map to the final frame (greatest t_us <= T), deduped.
    report = json.loads((out / "samples.json").read_text())
    assert [s["seq"] for s in report["samples"]] == [2]


def test_sample_at_out_of_range(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    out = tmp_path / "out"
    assert main(["sample", str(clip), "--out-dir", str(out), "--at", "-1"]) == 1
    assert main(["sample", str(clip), "--out-dir", str(out), "--at", "133334"]) == 1
    assert not out.exists()


def test_sample_failing_frame_not_copied(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    index = clip / "frames.jsonl"
    index.write_text(index.read_text().replace('"crc32":"', '"crc32":"00000000"', 1))
    out = tmp_path / "out"
    assert main(["sample", str(clip), "--out-dir", str(out), "--every", "1"]) == 1
    assert not out.exists()


def test_sample_samples_json_sha256(tmp_path):
    clip = tmp_path / "clip"
    info = build_clip(clip, 2)
    out = _sample_dir(tmp_path, clip, "--every", "1")
    report = json.loads((out / "samples.json").read_text())
    assert list(report) == ["tool", "version", "clip_id", "samples"]
    assert list(report["samples"][0]) == ["seq", "file", "bytes", "sha256", "jpeg_validation"]
    assert report["samples"][0]["file"].endswith("/000000.jpg")
    assert report["samples"][0]["sha256"] == hashlib.sha256(info["frames"][0]).hexdigest()
    assert report["samples"][0]["jpeg_validation"] == "structural"


def test_sample_invalid_clip_zero_writes(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    (clip / "manifest.json").write_text("not json")
    out = tmp_path / "out"
    assert main(["sample", str(clip), "--out-dir", str(out), "--every", "1"]) == 1
    assert not out.exists()


def test_sample_active_at_upper_bound(tmp_path):
    clip = tmp_path / "clip"
    build_active_clip(clip, 2)  # last t_us 66667, period 66667 -> upper 133334
    out = tmp_path / "out"
    assert main(["sample", str(clip), "--out-dir", str(out), "--at", "133333",
                 "--allow-active"]) == 0
    assert (out / "samples.json").is_file()
    out2 = tmp_path / "out2"
    assert main(["sample", str(clip), "--out-dir", str(out2), "--at", "133334",
                 "--allow-active"]) == 1
    assert not out2.exists()


def test_sample_selector_boundaries(tmp_path, capsys):
    clip = tmp_path / "clip"; build_clip(clip, 2)  # duration 133334
    for args in (["--at", "133334"], ["--at", "-1"], ["--indices", "0,9"], ["--every", "0"]):
        out = tmp_path / ("out-" + args[0].strip("-"))
        assert main(["sample", str(clip), "--out-dir", str(out), *args]) == 1
        report = json.loads(capsys.readouterr().out)
        assert report["valid"] is False and report["findings"]
        assert report["counts"]["findings"] == len(report["findings"])
        assert not out.exists()


def test_sample_symlink_samples_rejected(tmp_path):
    clip = tmp_path / "clip"; build_clip(clip, 1)
    outside = tmp_path / "outside"; outside.mkdir()
    out = tmp_path / "out"; out.mkdir(); (out / "samples").symlink_to(outside, target_is_directory=True)
    assert main(["sample", str(clip), "--out-dir", str(out), "--every", "1"]) == 2
    assert not list(outside.iterdir())


def test_sample_symlink_clip_subdir_rejected(tmp_path):
    from fixtures import CLIP_ID
    clip = tmp_path / "clip"; build_clip(clip, 1)
    outside = tmp_path / "outside"; outside.mkdir()
    out = tmp_path / "out"; (out / "samples").mkdir(parents=True)
    (out / "samples" / CLIP_ID).symlink_to(outside, target_is_directory=True)
    assert main(["sample", str(clip), "--out-dir", str(out), "--every", "1"]) == 2
    assert not list(outside.iterdir())


def test_sample_rollback_on_samples_json_failure(tmp_path, monkeypatch):
    import tools.inspect.cli as cli
    clip = tmp_path / "clip"; build_clip(clip, 2)
    out = tmp_path / "out"; out.mkdir(); (out / "keep.txt").write_text("keep")
    def boom(*a, **k): raise OSError("simulated write failure")
    monkeypatch.setattr(cli, "write_json_exclusive", boom)
    assert main(["sample", str(clip), "--out-dir", str(out), "--every", "1"]) == 2
    assert not list((out / "samples").rglob("*.jpg")) if (out / "samples").exists() else True
    assert not (out / "samples.json").exists()
    assert (out / "keep.txt").read_text() == "keep"


def test_sample_destination_oserror_exit_2_rollback(tmp_path, monkeypatch):
    import tools.inspect.cli as cli
    clip = tmp_path / "clip"; build_clip(clip, 2)
    out = tmp_path / "out"; out.mkdir(); (out / "keep.txt").write_text("keep")
    written = []
    def partial_copy(payload, record, dest, location):
        dest.parent.mkdir(parents=True, exist_ok=True)
        with open(dest, "xb") as handle:
            handle.write(b"partial-jpeg")
        written.append(dest.name)
        raise OSError("simulated destination write failure after partial JPEG")
    monkeypatch.setattr(cli, "_copy_verified_frame", partial_copy)
    assert main(["sample", str(clip), "--out-dir", str(out), "--every", "1"]) == 2
    assert written == ["000000.jpg"]
    assert not list((out / "samples").rglob("*.jpg")) if (out / "samples").exists() else True
    assert not (out / "samples.json").exists()
    assert (out / "keep.txt").read_text() == "keep"


def test_sample_recheck_findings_propagated(tmp_path, monkeypatch, capsys):
    import tools.inspect.cli as cli
    clip = tmp_path / "clip"; build_clip(clip, 1)
    real_validate = cli.validate_clip
    def corrupting_validate(*a, **k):
        result = real_validate(*a, **k)
        payload = Path(clip) / result.payload_name
        data = bytearray(payload.read_bytes()); data[10] ^= 0xFF
        payload.write_bytes(bytes(data))
        return result
    monkeypatch.setattr(cli, "validate_clip", corrupting_validate)
    out = tmp_path / "out"
    assert main(["sample", str(clip), "--out-dir", str(out), "--every", "1"]) == 1
    report = json.loads(capsys.readouterr().out)
    assert report["valid"] is False and report["findings"]
    assert report["counts"]["findings"] == len(report["findings"])
    assert not out.exists()


def test_sample_copy_verifies_mutated_source(tmp_path, monkeypatch):
    import tools.inspect.cli as cli
    clip = tmp_path / "clip"; build_clip(clip, 1)
    real_validate = cli.validate_clip
    def corrupting_validate(*a, **k):
        result = real_validate(*a, **k)
        payload = Path(clip) / result.payload_name
        data = bytearray(payload.read_bytes()); data[10] ^= 0xFF
        payload.write_bytes(bytes(data))
        return result
    monkeypatch.setattr(cli, "validate_clip", corrupting_validate)
    monkeypatch.setattr(cli, "_check_frame", lambda *a, **k: [])
    out = tmp_path / "out"
    assert main(["sample", str(clip), "--out-dir", str(out), "--every", "1"]) == 1
    assert not out.exists()
