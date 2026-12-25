"""CLI entry point: six subcommands, exit codes 0/1/2 (Sec. 2)."""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

from . import media
from .catalog import validate_catalog
from .clip import _check_frame, _normalize, validate_clip
from .metrics import compute_metrics, period_us
from .paths import UsageError, check_out_dir, precheck_outputs, resolve_input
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
    return {
        "tool": TOOL, "version": VERSION, "clip_id": result.clip_id or "unknown",
        "state": result.state, "valid": result.valid, "stale_active": result.stale_active,
        "jpeg_validation": "structural", "findings": result.findings,
        "counts": result.counts, "files": result.files,
    }


def _cmd_validate(args) -> int:
    dirs = [resolve_input(d, kind="dir") for d in args.dirs]
    out_dir = check_out_dir(args.out_dir, dirs) if args.out_dir else None
    results = [validate_clip(d, allow_active=args.allow_active,
                             require_dir_match=args.require_dir_match) for d in dirs]
    if len(results) == 1 and out_dir is None:
        emit_stdout(_single_report(results[0]))
        return 0 if results[0].valid else 1
    report = {"tool": TOOL, "version": VERSION,
              "clips": [_single_report(r) for r in results],
              "valid": all(r.valid for r in results),
              "counts": {"clips": len(results),
                         "frames": sum(len(r.records) for r in results),
                         "findings": sum(len(r.findings) for r in results)}}
    if out_dir:
        target = out_dir / "validations.json"
        precheck_outputs([target])
        write_json_exclusive(target, report)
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
    precheck_outputs(targets)
    index_bytes = (clip_dir / "frames.jsonl").read_bytes()
    write_bytes_exclusive(targets[0], index_bytes)
    metadata = {}
    for key in media.MANIFEST_KEYS:
        if key in result.record:
            metadata[key] = _normalize(result.record[key])
    metadata["source_clip_id"] = result.clip_id
    write_json_exclusive(targets[1], metadata)
    return 0


def _parse_int_list(text, flag: str) -> list[int]:
    try:
        return [int(part) for part in text.split(",") if part.strip() != ""]
    except ValueError:
        raise UsageError(f"{flag} must be a comma-separated list of integers") from None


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
        emit_stdout(_single_report(result))
        return 1
    selected, bad = [], False
    if args.every is not None:
        if args.every < 1:
            raise UsageError("--every must be >= 1")
        selected = [r for r in result.records if r["seq"] % args.every == 0]
    elif args.indices is not None:
        indices = sorted(set(_parse_int_list(args.indices, "--indices")))
        if any(i < 0 or i >= len(result.records) for i in indices):
            bad = True
        else:
            selected = [result.records[i] for i in indices]
    else:
        times = _parse_int_list(args.at, "--at")
        if result.is_manifest:
            upper = result.record["duration_us"]
        else:
            last = result.records[-1]["t_us"] if result.records else 0
            upper = min(last + period_us(result.record["profile"]["nominal_fps"]), 120_000_000)
        if any(t < 0 or t >= upper for t in times):
            bad = True
        else:
            for t in times:
                chosen = max((r for r in result.records if r["t_us"] <= t),
                             key=lambda r: r["t_us"], default=None)
                if chosen and chosen not in selected:
                    selected.append(chosen)
    if bad or not selected:
        emit_stdout(_single_report(result))
        return 1
    payload = clip_dir / result.payload_name
    for record in selected:
        if _check_frame(payload, record, f"{result.index_name}:{record['seq'] + 1}", None):
            emit_stdout(_single_report(result))
            return 1
    clip_out = out_dir / "samples" / (result.clip_id or "unknown")
    targets = [clip_out / f"{r['seq']:06d}.jpg" for r in selected]
    precheck_outputs(targets + [out_dir / "samples.json"])
    samples = []
    for record, target in zip(selected, targets):
        with open(payload, "rb") as handle:
            handle.seek(record["offset"])
            data = handle.read(record["size"])
        write_bytes_exclusive(target, data)
        size, digest = sha256_stream(target)
        samples.append({"seq": record["seq"], "file": f"samples/{result.clip_id}/{record['seq']:06d}.jpg",
                        "bytes": size, "sha256": digest, "jpeg_validation": "structural"})
    write_json_exclusive(out_dir / "samples.json", {
        "tool": TOOL, "version": VERSION, "clip_id": result.clip_id, "samples": samples})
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
        report = {"tool": TOOL, "version": VERSION, "clip_id": result.clip_id or "unknown",
                  "valid": False, "findings": result.findings}
        if out_dir:
            precheck_outputs([out_dir / "metrics.json"])
            write_json_exclusive(out_dir / "metrics.json", report)
        else:
            emit_stdout(report)
        return 1
    if out_dir:
        precheck_outputs([out_dir / "metrics.json"])
        write_json_exclusive(out_dir / "metrics.json", metrics)
    else:
        emit_stdout(metrics)
    return 0


def _manifest_match(clip_dir: Path, files: dict):
    manifest_path = clip_dir / "manifest.json"
    if not manifest_path.is_file():
        return None
    try:
        data = manifest_path.read_bytes()
    except OSError:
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
    target = resolve_input(args.target, kind="any")
    if not args.out_dir:
        raise UsageError("--out-dir is required for hash")
    out_dir = check_out_dir(args.out_dir, [target])
    findings, entries = [], []
    if target.is_dir():
        if args.files:
            names = args.files.split(",")
            if any(name not in HASH_ALLOWLIST for name in names):
                raise UsageError("--files names must be media-v1 filenames")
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
    precheck_outputs([out_dir / "hashes.json"])
    write_json_exclusive(out_dir / "hashes.json", report)
    return 0 if not findings else 1


def _cmd_catalog(args) -> int:
    path = resolve_input(args.catalog, kind="file")
    out_dir = check_out_dir(args.out_dir, [path]) if args.out_dir else None
    report = validate_catalog(path)
    if out_dir:
        precheck_outputs([out_dir / "catalog.json"])
        write_json_exclusive(out_dir / "catalog.json", report)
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
