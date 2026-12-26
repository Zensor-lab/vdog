"""Duration, gaps, allocated growth and percentiles (Sec. 6, pure)."""

from __future__ import annotations

from .clip import ClipResult


def period_us(nominal_fps: int) -> int:
    return (1_000_000 + nominal_fps - 1) // nominal_fps


def percentile(values: list[int], p: int):
    """Nearest-rank percentile; None for an empty input."""
    if not values:
        return None
    ordered = sorted(values)
    rank = max(1, (p * len(ordered) + 99) // 100)
    return ordered[rank - 1]


def _round_up(value: int, cluster: int) -> int:
    return ((value + cluster - 1) // cluster) * cluster


def _percentile_block(values: list[int]) -> dict:
    if not values:
        return {"p50": None, "p95": None, "p99": None, "max": None}
    return {"p50": percentile(values, 50), "p95": percentile(values, 95),
            "p99": percentile(values, 99), "max": max(values)}


def compute_metrics(result: ClipResult, *, gap_threshold_us=None,
                    cluster_size: int = 32768) -> dict | None:
    """Build the Sec. 6.5 metrics dict, or None when the clip is not finalized."""
    if result.is_manifest is False or not result.record:
        return None
    record = result.record
    if not result.valid:
        return None
    records = sorted(result.records, key=lambda r: r["seq"])
    nominal_fps = record["profile"]["nominal_fps"]
    duration_us = record["duration_us"]
    frame_count = record["frame_count"]
    period = period_us(nominal_fps)
    threshold = gap_threshold_us if gap_threshold_us is not None else 2 * period
    intervals = [records[i + 1]["t_us"] - records[i]["t_us"] for i in range(len(records) - 1)]
    gaps = [{"after_seq": records[i]["seq"], "interval_us": gap}
            for i, gap in enumerate(intervals) if gap > threshold]
    gaps_truncated = len(gaps) > 1000
    file_bytes = {entry["file"]: entry["bytes"] for entry in result.files}
    video_bytes = file_bytes.get("video.mjpg", 0)
    index_bytes = file_bytes.get("frames.jsonl", 0)
    manifest_bytes = file_bytes.get("manifest.json", 0)
    active_bytes = file_bytes.get("active.json", 0)
    media_bytes = video_bytes + index_bytes
    logical = media_bytes + manifest_bytes + (active_bytes if result.stale_active else 0)
    allocated = (_round_up(video_bytes, cluster_size) + _round_up(index_bytes, cluster_size)
                 + _round_up(manifest_bytes, cluster_size)
                 + (_round_up(active_bytes, cluster_size) if result.stale_active else 0)
                 + cluster_size)
    return {
        "tool": "vdog-inspect", "version": "1.11.0",
        "clip_id": result.clip_id, "capture_order": record["capture_order"],
        "frame_count": frame_count, "duration_us": duration_us,
        "span_us": records[-1]["t_us"] - records[0]["t_us"] if records else 0,
        "mean_interval_us": ((records[-1]["t_us"] - records[0]["t_us"]) // (frame_count - 1)) if frame_count > 1 else None,
        "actual_fps_milli": frame_count * 1_000_000_000 // duration_us,
        "nominal_fps": nominal_fps, "period_us": period,
        "gap_threshold_us": threshold, "gap_count": len(gaps),
        "max_gap_us": max((g["interval_us"] for g in gaps), default=0),
        "gaps": gaps[:1000], "gaps_truncated": gaps_truncated,
        "media_bytes": media_bytes, "logical_clip_bytes": logical,
        "allocated_bytes": allocated, "cluster_size_bytes": cluster_size,
        "catalog_overhead_included": False,
        "allocated_growth_bytes_per_sec": allocated * 1_000_000 // duration_us,
        "growth_bytes_per_frame": allocated // frame_count,
        "mean_frame_bytes": video_bytes // frame_count,
        "frame_bytes": _percentile_block([r["size"] for r in records]),
        "interval_us": _percentile_block(intervals),
        "dropped_frames": record["dropped_frames"],
        "close_reason": record["close_reason"], "recovered": record["recovered"],
    }
