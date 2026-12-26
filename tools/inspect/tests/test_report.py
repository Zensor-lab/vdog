import json

from tools.inspect import report


def test_report_key_order_and_single_newline():
    text = report.dumps({"tool": "vdog-inspect", "version": "1.11.0", "valid": True})
    assert text.endswith("\n") and not text.endswith("\n\n")
    assert list(json.loads(text)) == ["tool", "version", "valid"]


def test_report_contains_no_host_path_or_secret(tmp_path, capsys):
    from fixtures import build_clip
    from tools.inspect.cli import main
    clip = tmp_path / "SECRET-DIR"
    build_clip(clip, 1)
    import json as _json
    manifest = _json.loads((clip / "manifest.json").read_text())
    manifest["SECRETKEY"] = "SECRET-VALUE"
    (clip / "manifest.json").write_text(_json.dumps(manifest))
    assert main(["validate", str(clip)]) == 1
    out = capsys.readouterr().out
    assert "SECRET-VALUE" not in out and "SECRETKEY" not in out
    assert str(tmp_path) not in out and "SECRET-DIR" not in out
    assert "<unknown_key>" in out


def test_report_key_orders_all_six_subcommands(tmp_path, capsys):
    from fixtures import build_clip, clip_line, reserve_line
    from tools.inspect.cli import main
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    assert main(["validate", str(clip)]) == 0
    assert list(json.loads(capsys.readouterr().out)) == [
        "tool", "version", "clip_id", "state", "valid", "stale_active",
        "jpeg_validation", "findings", "counts", "files"]
    assert main(["metrics", str(clip)]) == 0
    metrics = json.loads(capsys.readouterr().out)
    assert list(metrics) == [
        "tool", "version", "clip_id", "capture_order", "frame_count",
        "duration_us", "span_us", "mean_interval_us", "actual_fps_milli",
        "nominal_fps", "period_us", "gap_threshold_us", "gap_count",
        "max_gap_us", "gaps", "gaps_truncated", "media_bytes",
        "logical_clip_bytes", "allocated_bytes", "cluster_size_bytes",
        "catalog_overhead_included", "allocated_growth_bytes_per_sec",
        "growth_bytes_per_frame", "mean_frame_bytes", "frame_bytes",
        "interval_us", "dropped_frames", "close_reason", "recovered"]
    catalog = tmp_path / "catalog.jsonl"
    catalog.write_text(reserve_line(1) + clip_line(1))
    assert main(["catalog", str(catalog)]) == 0
    assert list(json.loads(capsys.readouterr().out)) == [
        "tool", "version", "valid", "findings", "counts", "entries"]
    out = tmp_path / "out"
    assert main(["hash", str(clip), "--out-dir", str(out)]) == 0
    assert list(json.loads((out / "hashes.json").read_text())) == [
        "tool", "version", "valid", "findings", "files", "manifest_match"]
    assert main(["sample", str(clip), "--out-dir", str(tmp_path / "s"), "--every", "1"]) == 0
    assert list(json.loads((tmp_path / "s" / "samples.json").read_text())) == [
        "tool", "version", "clip_id", "samples"]
    assert main(["export", str(clip), "--out-dir", str(tmp_path / "e")]) == 0
    assert list(json.loads((tmp_path / "e" / "metadata.json").read_text()))[-1] == "source_clip_id"


def test_report_no_raw_exception_text(tmp_path, capsys):
    from fixtures import build_clip
    from tools.inspect.cli import main
    clip = tmp_path / "clip"
    build_clip(clip, 1)
    (clip / "manifest.json").write_bytes(b"\xff\xfe not utf-8 {")
    assert main(["validate", str(clip)]) == 1
    out = capsys.readouterr().out
    assert "Traceback" not in out and "Errno" not in out
    assert str(tmp_path) not in out
    assert "JSON" in out


def test_report_unknown_key_and_invalid_clip_id_not_leaked(tmp_path, capsys):
    import json as _json
    from fixtures import build_clip
    from tools.inspect.cli import main
    clip = tmp_path / "SECRET-DIR"
    build_clip(clip, 1)
    manifest = _json.loads((clip / "manifest.json").read_text())
    manifest["clip_id"] = "not-a-clip-id"
    manifest["SECRETKEY"] = "SECRET-VALUE"
    (clip / "manifest.json").write_text(_json.dumps(manifest))
    assert main(["validate", str(clip)]) == 1
    report = _json.loads(capsys.readouterr().out)
    assert report["clip_id"] is None
    text = capsys.readouterr().out if False else _json.dumps(report)
    assert "SECRET-VALUE" not in text and "SECRETKEY" not in text and "SECRET-DIR" not in text
    assert "not-a-clip-id" not in text
