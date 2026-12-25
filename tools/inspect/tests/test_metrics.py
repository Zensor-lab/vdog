from fixtures import build_active_clip, build_clip
from tools.inspect.clip import validate_clip
from tools.inspect.metrics import compute_metrics, percentile, period_us


def _metrics(tmp_path, frames=3, **kwargs):
    clip = tmp_path / "clip"
    build_clip(clip, frames)
    return compute_metrics(validate_clip(clip), **kwargs)


def test_metrics_gap_threshold_default(tmp_path):
    assert period_us(15) == 66667
    metrics = _metrics(tmp_path, 3)
    assert metrics["gap_threshold_us"] == 2 * 66667


def test_metrics_percentiles_nearest_rank():
    assert percentile([1, 2, 3, 4, 5], 50) == 3
    assert percentile([1, 2, 3, 4], 95) == 4
    assert percentile([10, 20], 99) == 20
    assert percentile([], 50) is None


def test_metrics_growth_uses_both_files(tmp_path):
    metrics = _metrics(tmp_path, 3)
    files = {"video.mjpg": 549, "frames.jsonl": 211, "manifest.json": 728}
    assert metrics["media_bytes"] == files["video.mjpg"] + files["frames.jsonl"]
    assert metrics["logical_clip_bytes"] == sum(files.values())
    assert metrics["catalog_overhead_included"] is False
    assert "growth_bytes_per_sec" not in metrics


def test_metrics_single_frame_nulls(tmp_path):
    metrics = _metrics(tmp_path, 1)
    assert metrics["interval_us"] == {"p50": None, "p95": None, "p99": None, "max": None}
    assert metrics["frame_bytes"]["p50"] == 183


def test_metrics_cluster_rounding_and_cluster_size(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 3)
    result = validate_clip(clip)
    metrics = compute_metrics(result, cluster_size=512)
    sizes = {e["file"]: e["bytes"] for e in result.files}
    def round_up(v, c=512): return ((v + c - 1) // c) * c
    expected = round_up(sizes["video.mjpg"]) + round_up(sizes["frames.jsonl"]) + round_up(sizes["manifest.json"]) + 512
    assert metrics["cluster_size_bytes"] == 512
    assert metrics["allocated_bytes"] == expected
    assert metrics["allocated_growth_bytes_per_sec"] == (
        metrics["allocated_bytes"] * 1_000_000 // metrics["duration_us"])
    assert metrics["growth_bytes_per_frame"] == metrics["allocated_bytes"] // 3


def test_metrics_gap_threshold_override_and_truncation(tmp_path):
    metrics = _metrics(tmp_path, 3, gap_threshold_us=1)
    assert metrics["gap_threshold_us"] == 1 and metrics["gap_count"] == 2
    assert not metrics["gaps_truncated"]
    assert metrics["gaps"] == [
        {"after_seq": 0, "interval_us": 66667},
        {"after_seq": 1, "interval_us": 66667},
    ]
    many = _metrics(tmp_path, 1002, gap_threshold_us=1)
    assert many["gap_count"] == 1001
    assert many["gaps_truncated"] is True
    assert len(many["gaps"]) == 1000
    assert many["gaps"][-1]["after_seq"] == 999


def test_metrics_actual_fps_milli_and_mean_interval(tmp_path):
    metrics = _metrics(tmp_path, 3)
    assert metrics["actual_fps_milli"] == 3 * 1_000_000_000 // metrics["duration_us"]
    assert metrics["mean_interval_us"] == 133334 // 2


def test_metrics_invalid_clip_exits_1_no_partial(tmp_path, capsys):
    import json as _json
    from tools.inspect.cli import main
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    manifest = (clip / "manifest.json")
    manifest.write_text(manifest.read_text().replace('"duration_us":133334', '"duration_us":0'))
    assert compute_metrics(validate_clip(clip)) is None
    assert main(["metrics", str(clip)]) == 1
    report = _json.loads(capsys.readouterr().out)
    assert report["valid"] is False and report["findings"]
    assert "allocated_bytes" not in report and "gaps" not in report


def test_metrics_active_clip_finalized_only(tmp_path):
    clip = tmp_path / "clip"
    build_active_clip(clip)
    assert compute_metrics(validate_clip(clip, allow_active=True)) is None


def test_metrics_stale_active_oversized_fstat_included(tmp_path):
    clip = tmp_path / "clip"
    build_clip(clip, 2)
    active_size = 17000  # over the 16,384 bound: size via fstat, never hashed
    (clip / "active.json").write_bytes(b"x" * active_size)
    result = validate_clip(clip)
    assert result.valid and result.stale_active
    assert any(e["file"] == "active.json" and e["bytes"] == active_size
               for e in result.files)
    metrics = compute_metrics(result, cluster_size=512)
    sizes = {e["file"]: e["bytes"] for e in result.files}
    def round_up(v, c=512): return ((v + c - 1) // c) * c
    assert metrics["logical_clip_bytes"] == (
        sizes["video.mjpg"] + sizes["frames.jsonl"] + sizes["manifest.json"] + active_size)
    assert metrics["allocated_bytes"] == (
        round_up(sizes["video.mjpg"]) + round_up(sizes["frames.jsonl"])
        + round_up(sizes["manifest.json"]) + round_up(active_size) + 512)
