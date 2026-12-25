"""Clip directory validation: manifest/active precedence, index walk (Sec. 4)."""

from __future__ import annotations

import decimal
import hashlib
import os
import zlib
from dataclasses import dataclass, field
from pathlib import Path

from . import media
from .jpeg import validate_jpeg
from .report import finding, sha256_stream

MAX_RECORD = 16384
MAX_INDEX = 1_843_200
MAX_PAYLOAD = 268_435_456
MAX_FRAME = 2_097_152
MAX_FRAMES = 3600
FINAL_NAMES = ("video.mjpg", "frames.jsonl")


@dataclass
class ClipResult:
    findings: list = field(default_factory=list)
    state: str = "complete"
    clip_id: str | None = None
    stale_active: bool = False
    records: list = field(default_factory=list)
    record: dict | None = None
    is_manifest: bool = True
    payload_name: str = "video.mjpg"
    index_name: str = "frames.jsonl"
    files: list = field(default_factory=list)

    @property
    def valid(self) -> bool:
        return not self.findings

    @property
    def counts(self) -> dict:
        return {"frames": len(self.records), "findings": len(self.findings)}


def _normalize(obj):
    """Convert integral Decimals to int (fractional values stay Decimal)."""
    if isinstance(obj, decimal.Decimal):
        return int(obj) if media.decimal_is_integral(obj) else obj
    if isinstance(obj, dict):
        return {k: _normalize(v) for k, v in obj.items()}
    if isinstance(obj, list):
        return [_normalize(v) for v in obj]
    return obj


def _read_bounded(path: Path, limit: int, location: str):
    try:
        with open(path, "rb") as handle:
            data = handle.read(limit + 1)
    except OSError:
        return None, [finding("SIZE", location, "file is unreadable")]
    if len(data) > limit:
        return None, [finding("SIZE", location, "file exceeds its size bound")]
    return data, []


def _check_frame(payload_path: Path, record: dict, location: str, dims):
    """Stream one slice in 64 KiB chunks through CRC-32 + JPEG walk."""
    data = bytearray()
    crc = 0
    try:
        with open(payload_path, "rb") as handle:
            handle.seek(record["offset"])
            remaining = record["size"]
            while remaining > 0:
                block = handle.read(min(65536, remaining))
                if not block:
                    break
                crc = zlib.crc32(block, crc)
                data.extend(block)
                remaining -= len(block)
    except OSError:
        return [finding("SIZE", location, "payload is unreadable")]
    if len(data) != record["size"]:
        return [finding("OFFSET", location, "payload slice is truncated")]
    found = []
    if format(crc & 0xFFFFFFFF, "08x") != record["crc32"]:
        found.append(finding("CRC", location, "crc32 does not match payload slice"))
    if dims:
        found.extend(validate_jpeg(bytes(data), location, width=dims[0], height=dims[1]))
    else:
        found.extend(validate_jpeg(bytes(data), location))
    return found


def _check_frame_record(rec, loc: str, line_no: int, prev_end: int, prev_t):
    """Per-line shape + continuity checks; returns findings (empty = ok).

    On success, `rec` is normalized in place to plain ints."""
    if not isinstance(rec, dict):
        return [finding("SCHEMA", loc, "frame record is not a JSON object")]
    findings: list = []
    media.check_key_set(rec, ["v", "seq", "offset", "size", "t_us", "crc32"], loc, findings)
    if "v" in rec:
        if isinstance(rec["v"], bool) or not isinstance(rec["v"], int):
            findings.append(finding("SCHEMA", f"{loc}.v", "v must be the integer 1"))
        elif rec["v"] != 1:
            findings.append(finding("UNSUPPORTED_VERSION", f"{loc}.v", "unsupported version"))
    if line_no > MAX_FRAMES:
        findings.append(finding("COUNT", loc, "frame count exceeds 3600"))
    if "crc32" in rec and (not isinstance(rec["crc32"], str) or not media.HEX8_RE.match(rec["crc32"])):
        findings.append(finding("CRC", f"{loc}.crc32", "crc32 must be 8 lowercase hex"))
    values = {}
    for name, lo, hi, code in (("seq", 0, 3599, "SEQ"), ("offset", 0, media.MAX_INT53, "OFFSET"),
                               ("size", 1, MAX_FRAME, "SIZE"), ("t_us", 0, 120_000_000, "T_US")):
        if name in rec:
            value = media.json_int(rec[name])
            if value is None:
                findings.append(finding(code, f"{loc}.{name}", "field must be an integer"))
            elif not lo <= value <= hi:
                findings.append(finding(code, f"{loc}.{name}", "integer field is out of range"))
            else:
                values[name] = value
    if findings:
        return findings
    if values["seq"] != line_no - 1:
        return [finding("SEQ", loc, "seq is not consecutive from 0")]
    if prev_t is None:
        if values["t_us"] != 0:
            return [finding("T_US", loc, "first t_us must be 0")]
    elif values["t_us"] <= prev_t:
        return [finding("T_US", loc, "t_us must strictly increase")]
    if values["offset"] + values["size"] > media.MAX_INT53:
        return [finding("OFFSET", loc, "offset + size overflows 2^53-1")]
    if values["offset"] != prev_end:
        return [finding("OFFSET", loc, "offset is not contiguous with previous frame")]
    for name in values:
        rec[name] = values[name]
    return []


def _walk_index(index_path: Path, payload_path: Path, *, dims):
    """Streaming index walk; stops at the first unusable line.

    Returns (findings, normalized_records, stopped)."""
    findings, records = [], []
    try:
        payload_size = payload_path.stat().st_size
    except OSError:
        return [finding("SIZE", payload_path.name, "payload is unreadable")], records, True
    if payload_size > MAX_PAYLOAD:
        return [finding("SIZE", payload_path.name, "payload exceeds its size bound")], records, True
    try:
        index_size = index_path.stat().st_size
    except OSError:
        return [finding("SIZE", index_path.name, "index is unreadable")], records, True
    if index_size > MAX_INDEX:
        return [finding("SIZE", index_path.name, "index exceeds its size bound")], records, True
    prev_end, prev_t = 0, None
    line_no, total, stopped = 0, 0, False
    try:
        handle = open(index_path, "rb")
    except OSError:
        return [finding("SIZE", index_path.name, "index is unreadable")], records, True
    with handle:
        while True:
            raw = handle.readline(513)
            if raw == b"":
                break
            line_no += 1
            total += len(raw)
            loc = f"{index_path.name}:{line_no}"
            if total > MAX_INDEX:
                findings.append(finding("SIZE", loc, "index exceeds its size bound"))
                stopped = True
                break
            if len(raw) > 512:
                findings.append(finding("INDEX_LINE", loc, "index line exceeds 512 bytes"))
                stopped = True
                break
            if not raw.endswith(b"\n"):
                findings.append(finding("INDEX_LINE", loc, "final index line has no LF"))
                stopped = True
                break
            if b"\r" in raw or raw.startswith(b"\xef\xbb\xbf"):
                findings.append(finding("INDEX_LINE", loc, "index line contains CR or BOM"))
                stopped = True
                break
            if raw == b"\n":
                findings.append(finding("INDEX_LINE", loc, "blank index line"))
                stopped = True
                break
            rec, parse_findings = media.parse_strict(raw, loc)
            if parse_findings:
                findings.extend(parse_findings)
                stopped = True
                break
            bad = _check_frame_record(rec, loc, line_no, prev_end, prev_t)
            if bad:
                findings.extend(bad)
                stopped = True
                break
            if rec["offset"] + rec["size"] > payload_size:
                findings.append(finding("OFFSET", loc, "offset + size exceeds payload size"))
                stopped = True
                break
            found = _check_frame(payload_path, rec, loc, dims)
            if found:
                findings.extend(found)
                stopped = True
                break
            records.append(rec)
            prev_end = rec["offset"] + rec["size"]
            prev_t = rec["t_us"]
    if line_no == 0:
        findings.append(finding("INDEX_LINE", index_path.name, "index is empty"))
        stopped = True
    if not stopped and records and records[-1]["offset"] + records[-1]["size"] != payload_size:
        findings.append(finding("OFFSET", payload_path.name, "index does not end at payload size"))
        stopped = True
    return findings, records, stopped


def _profile_dims(record) -> tuple | None:
    if not isinstance(record, dict):
        return None
    profile = record.get("profile")
    if not isinstance(profile, dict):
        return None
    width, height = media.json_int(profile.get("width")), media.json_int(profile.get("height"))
    if width is not None and height is not None and 1 <= width <= 1600 and 1 <= height <= 1600:
        return width, height
    return None


def _manifest_cross_checks(record, records, stopped, findings) -> None:
    """Duration / recovered-duration / frame_count against walked records."""
    duration = media.json_int(record.get("duration_us")) if isinstance(record, dict) else None
    count = media.json_int(record.get("frame_count")) if isinstance(record, dict) else None
    if not stopped and records:
        if duration is not None and duration <= records[-1]["t_us"]:
            findings.append(finding("DURATION", "manifest.json.duration_us",
                                    "duration_us must exceed the last t_us"))
        if count is not None and count != len(records):
            findings.append(finding("COUNT", "manifest.json.frame_count",
                                    "frame_count does not match the index record count"))
        if record.get("recovered") is True and count == len(records):
            profile = record.get("profile") if isinstance(record.get("profile"), dict) else {}
            fps = media.json_int(profile.get("nominal_fps"))
            if fps and 1 <= fps <= 30 and duration is not None:
                period = (1_000_000 + fps - 1) // fps
                if duration != min(records[-1]["t_us"] + period, 120_000_000):
                    findings.append(finding("DURATION", "manifest.json.duration_us",
                                            "recovered duration_us must equal last t_us + period_us"))


def _hash_checks(directory: Path, record, findings) -> None:
    files = record.get("files") if isinstance(record, dict) else None
    if not isinstance(files, dict):
        return
    for name in FINAL_NAMES:
        entry, path = files.get(name), directory / name
        if not isinstance(entry, dict) or not path.is_file():
            continue
        size, digest = sha256_stream(path)
        declared_bytes, declared_sha = media.json_int(entry.get("bytes")), entry.get("sha256")
        if declared_bytes is not None and declared_bytes != size:
            findings.append(finding("HASH", f"manifest.json.files.{name}.bytes",
                                    "declared bytes do not match the actual file"))
        if isinstance(declared_sha, str) and media.HEX64_RE.match(declared_sha) and declared_sha != digest:
            findings.append(finding("HASH", f"manifest.json.files.{name}.sha256",
                                    "declared sha256 does not match the actual file"))


def _collect_files(directory: Path) -> list:
    entries = []
    for name in ("video.mjpg", "video.mjpg.part", "frames.jsonl", "frames.jsonl.part",
                 "manifest.json", "active.json"):
        path = directory / name
        if path.is_file():
            size, digest = sha256_stream(path)
            entries.append({"file": name, "bytes": size, "sha256": digest})
    return entries


def _validate_manifest(directory: Path) -> ClipResult:
    result = ClipResult(state="complete", is_manifest=True)
    payload_path, index_path = directory / "video.mjpg", directory / "frames.jsonl"
    if not payload_path.is_file() or not index_path.is_file():
        missing = [p.name for p in (payload_path, index_path) if not p.is_file()]
        result.findings = [finding("SIZE", name, "required clip file is missing") for name in missing]
        return result
    data, read_findings = _read_bounded(directory / "manifest.json", MAX_RECORD, "manifest.json")
    if read_findings:
        result.findings = read_findings
        return result
    record, parse_findings = media.parse_strict(data, "manifest.json")
    if parse_findings or not isinstance(record, dict):
        result.findings = parse_findings or [finding("SCHEMA", "manifest.json", "manifest is not an object")]
        return result
    result.record, result.clip_id = _normalize(record), record.get("clip_id") if isinstance(record.get("clip_id"), str) else None
    findings = media.check_common(result.record, media.MANIFEST_KEYS, "manifest.json")
    record = result.record
    findings.extend(media.check_manifest_extra(record, "manifest.json"))
    walk_findings, records, stopped = _walk_index(index_path, payload_path, dims=_profile_dims(record))
    findings.extend(walk_findings)
    result.records = records
    _manifest_cross_checks(record, records, stopped, findings)
    _hash_checks(directory, record, findings)
    result.findings = findings
    return result


def _validate_active(directory: Path, *, allow_active: bool) -> ClipResult:
    result = ClipResult(state="active", is_manifest=False)
    resolved, ambiguous = {}, []
    for base in FINAL_NAMES:
        final, part = directory / base, directory / (base + ".part")
        if final.is_file() and part.is_file():
            ambiguous.append(finding("AMBIGUOUS", base + ".part",
                                     "file is present under both final and .part names"))
        elif part.is_file():
            resolved[base] = part
        elif final.is_file():
            resolved[base] = final
        else:
            ambiguous.append(finding("SIZE", base, "neither final nor .part file is present"))
    if ambiguous:
        result.findings = ambiguous
        return result
    data, read_findings = _read_bounded(directory / "active.json", MAX_RECORD, "active.json")
    if read_findings:
        result.findings = read_findings
        return result
    record, parse_findings = media.parse_strict(data, "active.json")
    if parse_findings or not isinstance(record, dict):
        result.findings = parse_findings or [finding("SCHEMA", "active.json", "active record is not an object")]
        return result
    result.record = _normalize(record)
    result.clip_id = record.get("clip_id") if isinstance(record.get("clip_id"), str) else None
    result.payload_name, result.index_name = resolved["video.mjpg"].name, resolved["frames.jsonl"].name
    record = result.record
    findings = media.check_common(record, media.ACTIVE_KEYS, "active.json")
    walk_findings, records, _stopped = _walk_index(
        resolved["frames.jsonl"], resolved["video.mjpg"], dims=_profile_dims(record))
    findings.extend(walk_findings)
    result.records = records
    if not allow_active:
        findings.insert(0, finding("ACTIVE_CLIP", "active.json", "active clip requires --allow-active"))
    result.findings = findings
    return result


def validate_clip(directory: Path, *, allow_active: bool = False,
                  require_dir_match: bool = False) -> ClipResult:
    """Validate one clip directory; a valid manifest outranks stale active.json."""
    directory = Path(directory)
    has_manifest = (directory / "manifest.json").is_file()
    has_active = (directory / "active.json").is_file()
    if has_manifest:
        result = _validate_manifest(directory)
        if not result.findings:
            result.stale_active = has_active
            result.files = _collect_files(directory)
            _apply_dir_match(directory, result, require_dir_match)
            return result
        if has_active:
            active_result = _validate_active(directory, allow_active=allow_active)
            active_result.files = _collect_files(directory)
            _apply_dir_match(directory, active_result, require_dir_match)
            return active_result
        result.files = _collect_files(directory)
        _apply_dir_match(directory, result, require_dir_match)
        return result
    if has_active:
        result = _validate_active(directory, allow_active=allow_active)
        result.files = _collect_files(directory)
        _apply_dir_match(directory, result, require_dir_match)
        return result
    result = ClipResult(findings=[finding("JSON", "manifest.json", "manifest.json is missing")])
    result.files = _collect_files(directory)
    return result


def _apply_dir_match(directory: Path, result: ClipResult, require_dir_match: bool) -> None:
    if result.clip_id and (require_dir_match or media.CLIP_ID_RE.match(directory.name)):
        if directory.name != result.clip_id:
            result.findings.append(finding("ID", directory.name, "directory name must equal clip_id"))
