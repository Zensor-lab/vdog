"""catalog.jsonl reserve/clip journal validation (Sec. 4.6)."""

from __future__ import annotations

import re
import zlib
from pathlib import Path

from . import media
from .report import finding

MAX_LINE = 512
CLOSE_REASONS = media.CLOSE_REASONS
RESERVE_RE = re.compile(
    r'\A\{"v":1,"op":"reserve","capture_order":([0-9]+),"crc32":"([0-9a-f]{8})"\}\n\Z')
CLIP_RE = re.compile(
    r'\A\{"v":1,"op":"clip","clip_id":"([0-9a-f]{32}-[0-9a-f]{8})",'
    r'"capture_order":([0-9]+),"start_boot_us":([0-9]+),"start_utc":(null|"[^"]*"),'
    r'"duration_us":([0-9]+),"frame_count":([0-9]+),"bytes":([0-9]+),'
    r'"close_reason":"([^"]*)","recovered":(true|false),"crc32":"([0-9a-f]{8})"\}\n\Z')


def _canonical_int(text: str) -> int | None:
    if not text or (len(text) > 1 and text.startswith("0")):
        return None
    try:
        value = int(text)
    except ValueError:
        return None
    return value if 0 <= value <= media.MAX_INT53 else None


def _seal_ok(body: str, crc: str) -> bool:
    return format(zlib.crc32(body.encode("utf-8")) & 0xFFFFFFFF, "08x") == crc


def _check_clip_fields(m: re.Match, loc: str) -> list:
    findings: list = []
    (_clip_id, order, start, utc, duration, frames, byte_count, reason, rec, _crc) = m.groups()
    for name, text in (("capture_order", order), ("start_boot_us", start),
                       ("duration_us", duration), ("frame_count", frames), ("bytes", byte_count)):
        if _canonical_int(text) is None:
            findings.append(finding("SCHEMA", f"{loc}.{name}", "canonical integer is required"))
    if _canonical_int(duration) is not None and not 1 <= int(duration) <= 120_000_000:
        findings.append(finding("SCHEMA", f"{loc}.duration_us", "duration_us must be 1..120000000"))
    if _canonical_int(frames) is not None and not 1 <= int(frames) <= 3600:
        findings.append(finding("SCHEMA", f"{loc}.frame_count", "frame_count must be 1..3600"))
    if _canonical_int(byte_count) is not None and int(byte_count) < 1:
        findings.append(finding("SCHEMA", f"{loc}.bytes", "bytes must be >= 1"))
    if reason not in CLOSE_REASONS:
        findings.append(finding("SCHEMA", f"{loc}.close_reason", "unknown close_reason"))
    if (rec == "true") != (reason == "recovery"):
        findings.append(finding("SCHEMA", f"{loc}.recovered", "recovered must match close_reason == recovery"))
    if utc != "null":
        inner = utc[1:-1] if len(utc) >= 2 and utc.startswith('"') and utc.endswith('"') else ""
        if len(inner) != 24 or not inner.isascii() or "\\" in inner or not media.valid_utc(inner):
            findings.append(finding("SCHEMA", f"{loc}.start_utc", "start_utc must be a real RFC3339-ms-Z instant"))
    return findings


def validate_catalog(path: Path) -> dict:
    """Return the Sec. 7.2 catalog report dict for one catalog.jsonl file."""
    findings, entries = [], []
    reserve_orders: list[int] = []
    seen_clip_ids: dict[str, int] = {}   # clip_id -> first line
    order_owner: dict[int, str] = {}     # capture_order -> clip_id
    try:
        handle = open(path, "rb")
    except OSError as exc:
        if not isinstance(exc, FileNotFoundError):
            # Genuine I/O error: propagate so the CLI exits 2 with a
            # sanitized message instead of a SIZE finding (exit 1).
            raise
        return {"tool": "vdog-inspect", "version": "1.11.0", "valid": False,
                "findings": [finding("SIZE", "catalog.jsonl", "catalog file is unreadable")],
                "counts": {"entries": 0, "findings": 1}, "entries": []}
    with handle:
        line_no = 0
        while True:
            raw = handle.readline(513)
            if raw == b"":
                break
            line_no += 1
            loc = f"catalog.jsonl:{line_no}"
            if len(raw) >= 513:
                # readline(513) hit the cap: an over-512 line, not a torn tail.
                findings.append(finding("SIZE", loc, "catalog line exceeds 512 bytes"))
                while not raw.endswith(b"\n") and raw:
                    raw = handle.readline(513)
                continue
            if not raw.endswith(b"\n"):
                findings.append(finding("TORN_TAIL", loc, "final line has no LF"))
                break
            if len(raw) > MAX_LINE:
                findings.append(finding("SIZE", loc, "catalog line exceeds 512 bytes"))
                continue
            if raw == b"\n":
                findings.append(finding("SCHEMA", loc, "blank catalog line"))
                continue
            try:
                text = raw.decode("utf-8")
            except UnicodeDecodeError:
                findings.append(finding("JSON", loc, "catalog line is not valid UTF-8"))
                continue
            if "\r" in text:
                findings.append(finding("SCHEMA", loc, "catalog line contains CR"))
                continue
            try:
                _parse_line(text, loc, line_no, findings, entries,
                            reserve_orders, seen_clip_ids, order_owner)
            except RecursionError:
                findings.append(finding("JSON", loc, "JSON nesting is too deep"))
                continue
    return {"tool": "vdog-inspect", "version": "1.11.0", "valid": not findings,
            "findings": findings,
            "counts": {"entries": len(entries), "findings": len(findings)},
            "entries": entries}


def _parse_line(text, loc, line_no, findings, entries, reserve_orders,
                seen_clip_ids, order_owner) -> None:
    if ",\"crc32\":\"" not in text:
        findings.append(finding("SEAL", loc, "catalog line has no crc32 seal"))
        return
    body, _sep, tail = text.rpartition(',"crc32":"')
    crc = tail[:-3] if tail.endswith('"}\n') else None
    if crc is None or not re.fullmatch(r"[0-9a-f]{8}", crc or ""):
        findings.append(finding("SEAL", loc, "crc32 seal is malformed"))
        return
    if not _seal_ok(body, crc):
        findings.append(finding("SEAL", loc, "crc32 seal does not match line body"))
        return
    m = RESERVE_RE.match(text)
    if m:
        order = _canonical_int(m.group(1))
        if order is None:
            findings.append(finding("SCHEMA", f"{loc}.capture_order", "canonical integer is required"))
            return
        if reserve_orders and order < reserve_orders[-1]:
            findings.append(finding("ORDER", loc, "reserve capture_order decreases"))
        reserve_orders.append(order)
        entries.append({"line": line_no, "op": "reserve", "capture_order": order, "clip_id": None})
        return
    m = CLIP_RE.match(text)
    if m:
        entries.append({"line": line_no, "op": "clip", "capture_order": _canonical_int(m.group(2)),
                        "clip_id": m.group(1)})
        findings.extend(_check_clip_fields(m, loc))
        clip_id, order_text = m.group(1), m.group(2)
        facts = m.groups()  # all clip facts incl. capture_order
        if _canonical_int(order_text) is not None:
            owner = order_owner.get(int(order_text))
            if owner is not None and owner != clip_id:
                findings.append(finding("ORDER", loc, "distinct clip_ids share a capture_order"))
            order_owner.setdefault(int(order_text), clip_id)
        if clip_id in seen_clip_ids:
            if seen_clip_ids[clip_id] != facts:
                findings.append(finding("SCHEMA", f"{loc}.clip_id", "duplicate clip_id has conflicting facts"))
        else:
            seen_clip_ids[clip_id] = facts
        return
    # Shape mismatch: distinguish bad op from other canonical violations.
    if '"op":"' in text and '"op":"reserve"' not in text and '"op":"clip"' not in text:
        findings.append(finding("SCHEMA", loc, "unknown catalog op"))
    else:
        findings.append(finding("SCHEMA", loc, "catalog line is not in canonical form"))
