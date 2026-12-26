import hashlib
import json
from pathlib import Path

from fixtures import build_clip
from tools.inspect.cli import main


def test_hash_clip_dir_manifest_match(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    out = tmp_path / "out"
    assert main(["hash", str(clip), "--out-dir", str(out)]) == 0
    report = json.loads((out / "hashes.json").read_text())
    assert list(report) == ["tool", "version", "valid", "findings", "files", "manifest_match"]
    assert report["manifest_match"] == {"video.mjpg": True, "frames.jsonl": True}


def test_hash_single_file(tmp_path):
    source = tmp_path / "blob.bin"
    source.write_bytes(b"hello")
    out = tmp_path / "out"
    assert main(["hash", str(source), "--out-dir", str(out)]) == 0
    report = json.loads((out / "hashes.json").read_text())
    assert report["files"][0]["sha256"] == hashlib.sha256(b"hello").hexdigest()
    assert report["manifest_match"] is None


def test_hash_files_allowlist_rejects_dotdot(tmp_path, capsys):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    source = tmp_path / "blob.bin"
    source.write_bytes(b"hello")
    cases = [
        (clip, "../secret"),
        (clip, "secret.txt"),
        (source, "../secret"),
        (source, "secret.txt"),
    ]
    for index, (target, disallowed) in enumerate(cases):
        out = tmp_path / f"out-{index}"
        assert main(["hash", str(target), "--out-dir", str(out),
                     "--files", disallowed]) == 2
        captured = capsys.readouterr()
        assert str(tmp_path) not in captured.err
        assert str(tmp_path) not in captured.out
        assert disallowed not in captured.err
        assert not (out / "hashes.json").exists()
        assert not out.exists() or not any(out.rglob("*"))


def test_hash_over_bound_flagged_exit_1(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    # A manifest over 16,384 bytes is still hashed but flagged OVER_BOUND.
    manifest = clip / "manifest.json"
    manifest.write_bytes(manifest.read_bytes() + b" " * 17000)
    out = tmp_path / "out"
    assert main(["hash", str(clip), "--out-dir", str(out)]) == 1
    report = json.loads((out / "hashes.json").read_text())
    assert report["findings"][0]["code"] == "OVER_BOUND"


def test_hash_overwrite_refused_xb_exit_2(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    out = tmp_path / "out"
    assert main(["hash", str(clip), "--out-dir", str(out)]) == 0
    assert main(["hash", str(clip), "--out-dir", str(out)]) == 2


def test_hash_manifest_match_bounded_oversized(tmp_path):
    clip = tmp_path / "clip"; build_clip(clip, 1)
    manifest = clip / "manifest.json"
    manifest.write_bytes(manifest.read_bytes() + b" " * 17000)
    out = tmp_path / "out"
    assert main(["hash", str(clip), "--out-dir", str(out)]) == 1
    report = json.loads((out / "hashes.json").read_text())
    assert report["manifest_match"] is None


def test_hash_rollback_on_write_failure(tmp_path, monkeypatch):
    import tools.inspect.cli as cli
    clip = tmp_path / "clip"; build_clip(clip, 1)
    out = tmp_path / "out"; out.mkdir(); (out / "keep.txt").write_text("keep")
    written = []
    def partial_write(path, obj):
        with open(path, "xb") as handle:
            handle.write(b"partial")
        written.append(Path(path).name)
        raise OSError("simulated write failure after partial bytes")
    monkeypatch.setattr(cli, "write_json_exclusive", partial_write)
    assert main(["hash", str(clip), "--out-dir", str(out)]) == 2
    assert written == ["hashes.json"]
    assert not (out / "hashes.json").exists()
    assert (out / "keep.txt").read_text() == "keep"
