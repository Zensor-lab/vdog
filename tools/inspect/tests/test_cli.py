import json
from pathlib import Path

from fixtures import build_clip, build_active_clip, clip_line, reserve_line
from tools.inspect.cli import main


def _snapshot(path):
    return {str(p.relative_to(path)): (p.read_bytes(), p.stat().st_mtime_ns)
            for p in sorted(path.rglob("*")) if p.is_file()}


def test_cli_exit_codes_0_1_2(tmp_path, capsys):
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    assert main(["validate", str(clip)]) == 0
    (clip / "frames.jsonl").write_bytes(b"")
    assert main(["validate", str(clip)]) == 1
    assert main(["validate", str(tmp_path / "missing")]) == 2


def test_cli_sample_every_and_at(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 3)
    out = tmp_path / "every"
    assert main(["sample", str(clip), "--out-dir", str(out), "--every", "2"]) == 0
    names = sorted(p.name for p in (out / "samples").rglob("*.jpg"))
    assert names == ["000000.jpg", "000002.jpg"]
    out2 = tmp_path / "at"
    assert main(["sample", str(clip), "--out-dir", str(out2), "--at", "70000"]) == 0
    assert list((out2 / "samples").rglob("*.jpg"))[0].name == "000001.jpg"


def test_cli_sample_bad_index_is_finding(tmp_path, capsys):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    out = tmp_path / "out"
    assert main(["sample", str(clip), "--out-dir", str(out), "--indices", "0,9"]) == 1
    report = json.loads(capsys.readouterr().out)
    assert report["counts"]["findings"] == len(report["findings"]) > 0
    assert not out.exists()


def test_cli_counts_findings_matches_findings(tmp_path, monkeypatch, capsys):
    import tools.inspect.cli as cli
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    assert main(["validate", str(clip)]) == 0
    report = json.loads(capsys.readouterr().out)
    assert report["counts"]["findings"] == len(report["findings"]) == 0
    (clip / "frames.jsonl").write_bytes(b"")
    assert main(["validate", str(clip)]) == 1
    report = json.loads(capsys.readouterr().out)
    assert report["counts"]["findings"] == len(report["findings"]) > 0
    build_clip(clip, 2)
    out = tmp_path / "bad-selector"
    assert main(["sample", str(clip), "--out-dir", str(out), "--at", "999999"]) == 1
    report = json.loads(capsys.readouterr().out)
    assert report["counts"]["findings"] == len(report["findings"]) > 0
    real_validate = cli.validate_clip
    def corrupting_validate(*a, **k):
        result = real_validate(*a, **k)
        payload = Path(clip) / result.payload_name
        data = bytearray(payload.read_bytes()); data[10] ^= 0xFF
        payload.write_bytes(bytes(data))
        return result
    monkeypatch.setattr(cli, "validate_clip", corrupting_validate)
    out2 = tmp_path / "recheck"
    assert main(["sample", str(clip), "--out-dir", str(out2), "--every", "1"]) == 1
    report = json.loads(capsys.readouterr().out)
    assert report["counts"]["findings"] == len(report["findings"]) > 0


def _deny_open(monkeypatch, suffix, *, exc_type=PermissionError):
    real_open = open

    def fake_open(file, *args, **kwargs):
        if str(file).endswith(suffix):
            raise exc_type("SECRET-MOCK-DENIED " + str(file))
        return real_open(file, *args, **kwargs)

    monkeypatch.setattr("builtins.open", fake_open)


def _assert_sanitized_exit_2(capsys, tmp_path):
    captured = capsys.readouterr()
    assert captured.out == ""
    assert "Traceback" not in captured.err
    assert "SECRET-MOCK-DENIED" not in captured.err
    assert str(tmp_path) not in captured.out + captured.err
    assert "PermissionError" not in captured.err
    assert "OSError" not in captured.err


def test_cli_unreadable_manifest_exits_2(tmp_path, monkeypatch, capsys):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    _deny_open(monkeypatch, "manifest.json")
    assert main(["validate", str(clip)]) == 2
    _assert_sanitized_exit_2(capsys, tmp_path)


def test_cli_unreadable_video_exits_2(tmp_path, monkeypatch, capsys):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    _deny_open(monkeypatch, "video.mjpg")
    assert main(["validate", str(clip)]) == 2
    _assert_sanitized_exit_2(capsys, tmp_path)


def test_cli_unreadable_frames_exits_2(tmp_path, monkeypatch, capsys):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    _deny_open(monkeypatch, "frames.jsonl")
    assert main(["validate", str(clip)]) == 2
    _assert_sanitized_exit_2(capsys, tmp_path)


def test_cli_unreadable_active_exits_2(tmp_path, monkeypatch, capsys):
    clip = tmp_path / "clip"
    build_active_clip(clip)
    _deny_open(monkeypatch, "active.json")
    assert main(["validate", str(clip), "--allow-active"]) == 2
    _assert_sanitized_exit_2(capsys, tmp_path)


def test_cli_unreadable_catalog_exits_2(tmp_path, monkeypatch, capsys):
    catalog = tmp_path / "catalog.jsonl"
    catalog.write_text(reserve_line(1) + clip_line(1))
    _deny_open(monkeypatch, "catalog.jsonl", exc_type=OSError)
    assert main(["catalog", str(catalog)]) == 2
    _assert_sanitized_exit_2(capsys, tmp_path)


def test_cli_finalized_manifest_ignores_unreadable_stale_part(tmp_path, monkeypatch, capsys):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    source = tmp_path / "active-source"
    build_active_clip(source)
    (clip / "active.json").write_bytes(b"x" * 17000)  # oversized stale active
    (clip / "video.mjpg.part").write_bytes((clip / "video.mjpg").read_bytes())
    (clip / "frames.jsonl.part").write_bytes((clip / "frames.jsonl").read_bytes())
    real_open = open

    def fake_open(file, *args, **kwargs):
        if str(file).endswith((".part", "active.json")):
            raise PermissionError("SECRET-MOCK-DENIED " + str(file))
        return real_open(file, *args, **kwargs)

    monkeypatch.setattr("builtins.open", fake_open)
    assert main(["validate", str(clip)]) == 0
    report = json.loads(capsys.readouterr().out)
    assert report["valid"] and report["state"] == "complete"
    assert report["stale_active"] is True
    assert not any(entry["file"].endswith(".part") for entry in report["files"])


def _check_read_only(tmp_path, invoke):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    before = _snapshot(clip)
    assert invoke(clip) == 0
    assert _snapshot(clip) == before


def test_validate_leaves_inputs_unchanged(tmp_path, capsys):
    _check_read_only(tmp_path, lambda c: main(["validate", str(c)]))


def test_sample_leaves_inputs_unchanged(tmp_path):
    out = tmp_path / "out"
    _check_read_only(tmp_path, lambda c: main(["sample", str(c), "--out-dir", str(out), "--every", "1"]))


def test_export_leaves_inputs_unchanged(tmp_path):
    out = tmp_path / "out"
    _check_read_only(tmp_path, lambda c: main(["export", str(c), "--out-dir", str(out)]))


def test_metrics_leaves_inputs_unchanged(tmp_path, capsys):
    _check_read_only(tmp_path, lambda c: main(["metrics", str(c)]))


def test_hash_leaves_inputs_unchanged(tmp_path):
    out = tmp_path / "out"
    _check_read_only(tmp_path, lambda c: main(["hash", str(c), "--out-dir", str(out)]))


def test_catalog_leaves_inputs_unchanged(tmp_path):
    catalog = tmp_path / "catalog.jsonl"
    catalog.write_text(reserve_line(1) + clip_line(1))
    before = (catalog.read_bytes(), catalog.stat().st_mtime_ns)
    assert main(["catalog", str(catalog)]) == 0
    assert (catalog.read_bytes(), catalog.stat().st_mtime_ns) == before


def test_every_subcommand_byte_identical_twice(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    catalog_dir = tmp_path / "catalog-input"; catalog_dir.mkdir()
    catalog = catalog_dir / "catalog.jsonl"
    catalog.write_text(reserve_line(1) + clip_line(1))
    trees = []
    for run in (1, 2):
        base = tmp_path / f"run{run}"
        assert main(["export", str(clip), "--out-dir", str(base / "export")]) == 0
        assert main(["sample", str(clip), "--out-dir", str(base / "sample"), "--every", "1"]) == 0
        assert main(["hash", str(clip), "--out-dir", str(base / "hash")]) == 0
        assert main(["catalog", str(catalog), "--out-dir", str(base / "cat")]) == 0
        assert main(["validate", str(clip), "--out-dir", str(base / "validate")]) == 0
        assert main(["metrics", str(clip), "--out-dir", str(base / "metrics")]) == 0
        trees.append({str(p.relative_to(base)): p.read_bytes()
                      for p in sorted(base.rglob("*")) if p.is_file()})
    assert trees[0] == trees[1]
