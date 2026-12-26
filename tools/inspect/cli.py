"""CLI entry point: six subcommands, exit codes 0/1/2 (Sec. 2)."""

from __future__ import annotations

import argparse
import hashlib
import sys
import zlib
from pathlib import Path

from . import media
from .catalog import validate_catalog
from .clip import _check_frame, _normalize, validate_clip
from .jpeg import JpegValidator
from .metrics import compute_metrics, period_us
from .paths import UsageError, RollbackTracker, check_destination, check_out_dir, precheck_outputs, resolve_input
from .report import dumps, emit_stdout, finding, sha256_stream, write_bytes_exclusive, write_json_exclusive

TOOL = "vdog-inspect"
VERSION = "1.11.0"
HASH_ALLOWLIST = ("video.mjpg", "frames.jsonl", "manifest.json", "active.json",
                  "video.mjpg.part", "frames.jsonl.part")
BOUNDS = {"video.mjpg": 268_435_456, "video.mjpg.part": 268_435_456,
          "frames.jsonl": 1_843_200, "frames.jsonl.part": 1_843_200,
          "manifest.json": 16_384, "active.json": 16_384}


def _add_common(parser, *, allow_active=True, require_dir_match=True, out_dir=True, fmt=True):
    if out_dir:
        parser.add_argument("--out-dir", default=None)
    if allow_active:
        parser.add_argument("--allow-active", action="store_true")
    if require_dir_match:
        parser.add_argument("--require-dir-match", action="store_true")
    if fmt:
        parser.add_argument("--format", default="json", choices=["json"])


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="tools.inspect")
    sub = parser.add_subparsers(dest="command", required=True)
    p = sub.add_parser("validate"); p.add_argument("dirs", nargs="+")
    _add_common(p)
    p = sub.add_parser("export"); p.add_argument("clip")
    _add_common(p, out_dir=True)
    p = sub.add_parser("sample"); p.add_argument("clip")
    _add_common(p)
    p.add_argument("--every", type=int, default=None)
    p.add_argument("--indices", default=None)
    p.add_argument("--at", default=None)
    p = sub.add_parser("metrics"); p.add_argument("clip")
    _add_common(p)
    p.add_argument("--gap-threshold-us", type=int, default=None)
    p.add_argument("--cluster-size", type=int, default=32768)
    p = sub.add_parser("hash"); p.add_argument("target")
    _add_common(p, allow_active=False, require_dir_match=False)
    p.add_argument("--files", default=None)
    p = sub.add_parser("catalog"); p.add_argument("catalog")
    _add_common(p, allow_active=False, require_dir_match=False)
    return parser


def _single_report(result):
    counts = {"frames": len(result.records), "findings": len(result.findings)}
    return {
        "tool": TOOL, "version": VERSION, "clip_id": result.clip_id,
        "state": result.state, "valid": result.valid, "stale_active": result.stale_active,
        "jpeg_validation": "structural", "findings": result.findings,
        "counts": counts, "files": result.files,
    }

def _with_findings(result, extra):
    report = _single_report(result)
    report["findings"] = list(result.findings) + list(extra)
    report["valid"] = not report["findings"]
    report["counts"] = {"frames": len(result.records), "findings": len(report["findings"])}
    return report

def _copy_streaming(source, dest):
    from .paths import ensure_parent
    ensure_parent(dest)
    with open(source, "rb") as src, open(dest, "xb") as out:
        while True:
            block = src.read(65536)
            if not block: break
            out.write(block)


def _cmd_validate(args) -> int:
    dirs = [resolve_input(d, kind="dir") for d in args.dirs]
    out_dir = check_out_dir(args.out_dir, dirs) if args.out_dir else None
    results = [validate_clip(d, allow_active=args.allow_active,
                             require_dir_match=args.require_dir_match) for d in dirs]
    if len(results) == 1 and out_dir is None:
        emit_stdout(_single_report(results[0]))
        return 0 if results[0].valid else 1
    clips = [_single_report(r) for r in results]
    report = {"tool": TOOL, "version": VERSION,
              "clips": clips,
              "valid": all(c["valid"] for c in clips),
              "counts": {"clips": len(clips),
                         "frames": sum(c["counts"]["frames"] for c in clips),
                         "findings": sum(len(c["findings"]) for c in clips)}}
    if out_dir:
        target = out_dir / "validations.json"
        check_destination(out_dir, target, dirs); precheck_outputs([target])
        tracker = RollbackTracker(); tracker.snapshot(out_dir, [target])
        try: write_json_exclusive(target, report)
        except Exception: tracker.rollback(); raise
    else:
        emit_stdout(report)
    return 0 if report["valid"] else 1


def _cmd_export(args) -> int:
    clip_dir = resolve_input(args.clip, kind="dir")
    if not args.out_dir:
        raise UsageError("--out-dir is required for export")
    out_dir = check_out_dir(args.out_dir, [clip_dir])
    result = validate_clip(clip_dir, allow_active=False,
                           require_dir_match=args.require_dir_match)
    if not result.valid:
        emit_stdout(_single_report(result))
        return 1
    targets = [out_dir / "frames.jsonl", out_dir / "metadata.json"]
    for t in targets: check_destination(out_dir, t, [clip_dir])
    precheck_outputs(targets)
    metadata = {}
    for key in media.MANIFEST_KEYS:
        if key in result.record:
            metadata[key] = _normalize(result.record[key])
    metadata["source_clip_id"] = result.clip_id
    tracker = RollbackTracker(); tracker.snapshot(out_dir, targets)
    try:
        _copy_streaming(clip_dir / "frames.jsonl", targets[0])
        write_json_exclusive(targets[1], metadata)
    except Exception: tracker.rollback(); raise
    return 0


def _parse_int_list(text, flag: str) -> list[int]:
    try:
        return [int(part) for part in text.split(",") if part.strip() != ""]
    except ValueError:
        raise UsageError(f"{flag} must be a comma-separated list of integers") from None


def _copy_verified_frame(payload, record, dest, location):
    """Stream one slice to dest in 64 KiB chunks, verifying length/CRC/JPEG of
    the exact bytes written. Returns (size, sha256) or raises ValueError."""
    validator = JpegValidator(location); digest = hashlib.sha256(); crc, total = 0, 0
    from .paths import ensure_parent
    ensure_parent(dest)
    with open(payload, "rb") as src, open(dest, "xb") as out:
        src.seek(record["offset"]); remaining = record["size"]
        while remaining > 0:
            block = src.read(min(65536, remaining))
            if not block: break
            out.write(block); digest.update(block); validator.feed(block)
            crc = zlib.crc32(block, crc); total += len(block); remaining -= len(block)
    if total != record["size"]: raise ValueError("length")
    if format(crc & 0xFFFFFFFF, "08x") != record["crc32"]: raise ValueError("crc")
    if validator.finish(): raise ValueError("jpeg")
    return total, digest.hexdigest()

def _cmd_sample(args) -> int:
    clip_dir = resolve_input(args.clip, kind="dir")
    if not args.out_dir:
        raise UsageError("--out-dir is required for sample")
    selectors = [args.every is not None, args.indices is not None, args.at is not None]
    if sum(selectors) != 1:
        raise UsageError("exactly one of --every, --indices, --at is required")
    out_dir = check_out_dir(args.out_dir, [clip_dir])
    result = validate_clip(clip_dir, allow_active=args.allow_active,
                           require_dir_match=args.require_dir_match)
    if not result.valid:
        emit_stdout(_single_report(result)); return 1
    selected, bad = [], False
    if args.every is not None:
        if args.every < 1: bad = True
        else: selected = [r for r in result.records if r["seq"] % args.every == 0]
    elif args.indices is not None:
        indices = sorted(set(_parse_int_list(args.indices, "--indices")))
        if not indices or any(i < 0 or i >= len(result.records) for i in indices): bad = True
        else: selected = [result.records[i] for i in indices]
    else:
        times = _parse_int_list(args.at, "--at")
        if result.is_manifest: upper = result.record["duration_us"]
        else:
            last = result.records[-1]["t_us"] if result.records else 0
            upper = min(last + period_us(result.record["profile"]["nominal_fps"]), 120_000_000)
        if not times or any(t < 0 or t >= upper for t in times): bad = True
        else:
            for t in times:
                chosen = max((r for r in result.records if r["t_us"] <= t), key=lambda r: r["t_us"], default=None)
                if chosen and chosen not in selected: selected.append(chosen)
    if bad or not selected:
        flag = "--every" if args.every is not None else ("--indices" if args.indices is not None else "--at")
        emit_stdout(_with_findings(result, [finding("SCHEMA", f"sample:{flag}", "sample selector is out of range")]))
        return 1
    payload = clip_dir / result.payload_name
    recheck = []
    for record in selected:
        recheck.extend(_check_frame(payload, record, f"{result.index_name}:{record['seq'] + 1}", None))
    if recheck:
        emit_stdout(_with_findings(result, recheck)); return 1
    if not result.clip_id:
        emit_stdout(_with_findings(result, [finding("ID", "clip_id", "clip_id is not valid")])); return 1
    clip_out = out_dir / "samples" / result.clip_id
    targets = [clip_out / f"{r['seq']:06d}.jpg" for r in selected]
    all_targets = targets + [out_dir / "samples.json"]
    for t in all_targets: check_destination(out_dir, t, [clip_dir])
    precheck_outputs(all_targets)
    tracker = RollbackTracker(); tracker.snapshot(out_dir, all_targets)
    samples = []
    try:
        for record, target in zip(selected, targets):
            try:
                size, sha = _copy_verified_frame(payload, record, target, f"{result.index_name}:{record['seq'] + 1}")
            except OSError:
                tracker.rollback()
                raise
            except ValueError:
                tracker.rollback()
                emit_stdout(_with_findings(result, [finding("CRC", f"{result.index_name}:{record['seq'] + 1}", "selected frame failed verification during copy")]))
                return 1
            samples.append({"seq": record["seq"], "file": f"samples/{result.clip_id}/{record['seq']:06d}.jpg", "bytes": size, "sha256": sha, "jpeg_validation": "structural"})
        write_json_exclusive(out_dir / "samples.json", {"tool": TOOL, "version": VERSION, "clip_id": result.clip_id, "samples": samples})
    except Exception: tracker.rollback(); raise
    return 0


def _cmd_metrics(args) -> int:
    clip_dir = resolve_input(args.clip, kind="dir")
    out_dir = check_out_dir(args.out_dir, [clip_dir]) if args.out_dir else None
    cluster = args.cluster_size
    if cluster < 512 or cluster > 65536 or (cluster & (cluster - 1)) != 0:
        raise UsageError("--cluster-size must be a power of 2 in 512..65536")
    if args.gap_threshold_us is not None and args.gap_threshold_us < 1:
        raise UsageError("--gap-threshold-us must be >= 1")
    result = validate_clip(clip_dir, allow_active=False,
                           require_dir_match=args.require_dir_match)
    metrics = compute_metrics(result, gap_threshold_us=args.gap_threshold_us,
                              cluster_size=cluster) if result.valid else None
    if metrics is None:
        report = {"tool": TOOL, "version": VERSION, "clip_id": result.clip_id,
                  "valid": False, "findings": result.findings}
        if out_dir:
            target = out_dir / "metrics.json"; check_destination(out_dir, target, [clip_dir]); precheck_outputs([target])
            tracker = RollbackTracker(); tracker.snapshot(out_dir, [target])
            try: write_json_exclusive(target, report)
            except Exception: tracker.rollback(); raise
        else:
            emit_stdout(report)
        return 1
    if out_dir:
        target = out_dir / "metrics.json"; check_destination(out_dir, target, [clip_dir]); precheck_outputs([target])
        tracker = RollbackTracker(); tracker.snapshot(out_dir, [target])
        try: write_json_exclusive(target, metrics)
        except Exception: tracker.rollback(); raise
    else:
        emit_stdout(metrics)
    return 0


def _manifest_match(clip_dir: Path, files: dict):
    manifest_path = clip_dir / "manifest.json"
    if not manifest_path.is_file():
        return None
    try:
        handle = open(manifest_path, "rb")
    except OSError:
        return None
    with handle:
        try:
            import os as _os
            if _os.fstat(handle.fileno()).st_size > 16_384:
                return None
        except OSError:
            return None
        data = handle.read(16_385)
    if len(data) > 16_384:
        return None
    record, parse_findings = media.parse_strict(data, "manifest.json")
    if parse_findings or not isinstance(record, dict):
        return None
    declared_files = record.get("files")
    if not isinstance(declared_files, dict):
        return None
    match = {}
    for name in ("video.mjpg", "frames.jsonl"):
        entry = declared_files.get(name)
        actual = files.get(name)
        match[name] = bool(
            isinstance(entry, dict) and actual is not None
            and media.json_int(entry.get("bytes")) == actual["bytes"]
            and entry.get("sha256") == actual["sha256"])
    return match


def _cmd_hash(args) -> int:
    names = None
    if args.files is not None:
        raw_names = args.files.split(",")
        if any(name not in HASH_ALLOWLIST for name in raw_names):
            raise UsageError("--files names must be media-v1 filenames")
        names = raw_names
    target = resolve_input(args.target, kind="any")
    if not args.out_dir:
        raise UsageError("--out-dir is required for hash")
    out_dir = check_out_dir(args.out_dir, [target])
    findings, entries = [], []
    if target.is_dir():
        if args.files is not None:
            selected = names
        else:
            selected = [n for n in ("video.mjpg", "frames.jsonl", "manifest.json")
                        if (target / n).is_file()]
        if not selected:
            raise UsageError("no files to hash")
        for name in selected:
            path = target / name
            if not path.is_file():
                raise UsageError(f"requested file is missing: {name}")
            size, digest = sha256_stream(path)
            entries.append({"file": name, "bytes": size, "sha256": digest})
            if size > BOUNDS[name]:
                findings.append(finding("OVER_BOUND", name, "file exceeds its size bound"))
        by_name = {e["file"]: e for e in entries}
        match = _manifest_match(target, by_name)
    else:
        size, digest = sha256_stream(target)
        entries.append({"file": target.name, "bytes": size, "sha256": digest})
        bound = BOUNDS.get(target.name)
        if bound is not None and size > bound:
            findings.append(finding("OVER_BOUND", target.name, "file exceeds its size bound"))
        match = None
    report = {"tool": TOOL, "version": VERSION, "valid": not findings,
              "findings": findings, "files": entries, "manifest_match": match}
    out_target = out_dir / "hashes.json"
    check_destination(out_dir, out_target, [target]); precheck_outputs([out_target])
    tracker = RollbackTracker(); tracker.snapshot(out_dir, [out_target])
    try: write_json_exclusive(out_target, report)
    except Exception: tracker.rollback(); raise
    return 0 if not findings else 1


def _cmd_catalog(args) -> int:
    path = resolve_input(args.catalog, kind="file")
    out_dir = check_out_dir(args.out_dir, [path], protect_file_parents=True) if args.out_dir else None
    report = validate_catalog(path)
    if out_dir:
        target = out_dir / "catalog.json"; check_destination(out_dir, target, [path]); precheck_outputs([target])
        tracker = RollbackTracker(); tracker.snapshot(out_dir, [target])
        try: write_json_exclusive(target, report)
        except Exception: tracker.rollback(); raise
    else:
        emit_stdout(report)
    return 0 if report["valid"] else 1


def main(argv=None) -> int:
    args = build_parser().parse_args(argv)
    handlers = {"validate": _cmd_validate, "export": _cmd_export, "sample": _cmd_sample,
                "metrics": _cmd_metrics, "hash": _cmd_hash, "catalog": _cmd_catalog}
    try:
        return handlers[args.command](args)
    except UsageError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    except OSError:
        print("error: input or output path is unreadable", file=sys.stderr)
        return 2
