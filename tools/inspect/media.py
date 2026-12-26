"""Media-v1 parsing contracts: strict JSON, IDs, clock, profile (Sec. 4.1-4.2)."""

from __future__ import annotations

import decimal
import json
import re
from datetime import datetime
from typing import Any

from .report import finding

MAX_INT53 = 9007199254740991
UTC_RE = re.compile(r"\A[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3}Z\Z")
HEX32_RE = re.compile(r"\A[0-9a-f]{32}\Z")
HEX64_RE = re.compile(r"\A[0-9a-f]{64}\Z")
HEX8_RE = re.compile(r"\A[0-9a-f]{8}\Z")
CLIP_ID_RE = re.compile(r"\A[0-9a-f]{32}-[0-9a-f]{8}\Z")
CLOSE_REASONS = {
    "duration", "size", "settings", "clock_change",
    "shutdown", "storage_fault", "recovery", "ota",
}
MANIFEST_KEYS = [
    "v", "device_id", "boot_id", "clip_id", "capture_order",
    "firmware_version", "hardware_revision", "profile", "clock",
    "start_boot_us", "duration_us", "frame_count", "dropped_frames",
    "close_reason", "recovered", "files",
]
ACTIVE_KEYS = [
    "v", "device_id", "boot_id", "clip_id", "capture_order",
    "firmware_version", "hardware_revision", "profile", "clock",
    "start_boot_us",
]
PROFILE_KEYS = ["width", "height", "nominal_fps", "jpeg_quality"]
CLOCK_KEYS = ["source", "start_utc", "uncertainty_ms"]


class _DuplicateKey(Exception):
    pass


def _object_pairs(pairs):
    obj = {}
    for key, value in pairs:
        if key in obj:
            raise _DuplicateKey(key)
        obj[key] = value
    return obj


def _reject_constant(value):
    raise ValueError(value)


def parse_strict(data: bytes, location: str):
    """Parse UTF-8 JSON strictly; return (object|None, findings)."""
    if data.startswith(b"\xef\xbb\xbf"):
        return None, [finding("JSON", location, "JSON document starts with a BOM")]
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        return None, [finding("JSON", location, "JSON document is not valid UTF-8")]
    try:
        value = json.loads(
            text, parse_float=decimal.Decimal,
            object_pairs_hook=_object_pairs, parse_constant=_reject_constant,
        )
    except _DuplicateKey:
        return None, [finding("JSON", location, "JSON document contains a duplicate key")]
    except RecursionError:
        return None, [finding("JSON", location, "JSON nesting is too deep")]
    except Exception:
        return None, [finding("JSON", location, "JSON document is not parseable")]
    return value, []


def decimal_is_integral(value) -> bool:
    if not isinstance(value, decimal.Decimal) or not value.is_finite():
        return False
    if value == 0:
        return True
    if abs(value.adjusted()) > 20:
        return False
    return value == value.to_integral_value()


def json_int(value: Any, minimum=None, maximum=None) -> int | None:
    """Return int for integral JSON numbers (not bool/NaN/Infinity), else None.

    Decimal values are range-checked in Decimal form before any int()
    materialization, and only after finiteness/adjusted-exponent bounds.
    """
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        if minimum is not None and value < minimum: return None
        if maximum is not None and value > maximum: return None
        return value
    if isinstance(value, decimal.Decimal):
        if not value.is_finite(): return None
        if value != 0 and abs(value.adjusted()) > 20: return None
        if minimum is not None and value < decimal.Decimal(minimum): return None
        if maximum is not None and value > decimal.Decimal(maximum): return None
        if not decimal_is_integral(value): return None
        return int(value)
    if isinstance(value, float):
        if minimum is not None and value < minimum: return None
        if maximum is not None and value > maximum: return None
        return int(value) if value.is_integer() else None
    return None


def is_integral_value(value: Any) -> bool:
    return json_int(value) is not None


def valid_utc(value: Any) -> bool:
    if not isinstance(value, str) or UTC_RE.match(value) is None:
        return False
    try:
        datetime.strptime(value, "%Y-%m-%dT%H:%M:%S.%fZ")
    except ValueError:
        return False
    return True


def check_key_set(record: Any, expected: list[str], loc: str, findings: list) -> None:
    if not isinstance(record, dict):
        findings.append(finding("SCHEMA", loc, "record is not a JSON object"))
        return
    for key in expected:
        if key not in record:
            findings.append(finding("SCHEMA", f"{loc}.{key}", "required field is missing"))
    for key in record:
        if key not in expected:
            findings.append(finding("UNKNOWN_FIELD", f"{loc}:<unknown_key>", "unknown field"))


def check_int_field(record: dict, name: str, loc: str, findings: list,
                    *, minimum: int, maximum: int, code: str = "SCHEMA") -> int | None:
    if name not in record:
        return None
    value = json_int(record[name], minimum=minimum, maximum=maximum)
    if value is None:
        findings.append(finding(code, f"{loc}.{name}", "field must be an integer"))
        return None
    if not minimum <= value <= maximum:
        findings.append(finding(code, f"{loc}.{name}", "integer field is out of range"))
        return None
    return value


def check_version(record: dict, loc: str, findings: list) -> None:
    if "v" not in record:
        return
    value = record["v"]
    if isinstance(value, bool) or not isinstance(value, int):
        findings.append(finding("SCHEMA", f"{loc}.v", "v must be the integer 1"))
    elif value != 1:
        findings.append(finding("UNSUPPORTED_VERSION", f"{loc}.v", "unsupported version"))


def check_profile(profile: Any, loc: str) -> list:
    findings: list = []
    check_key_set(profile, PROFILE_KEYS, loc, findings)
    if not isinstance(profile, dict):
        return findings
    check_int_field(profile, "width", loc, findings, minimum=1, maximum=1600)
    check_int_field(profile, "height", loc, findings, minimum=1, maximum=1600)
    check_int_field(profile, "nominal_fps", loc, findings, minimum=1, maximum=30)
    check_int_field(profile, "jpeg_quality", loc, findings, minimum=0, maximum=MAX_INT53)
    return findings


def check_clock(clock: Any, loc: str) -> list:
    findings: list = []
    check_key_set(clock, CLOCK_KEYS, loc, findings)
    if not isinstance(clock, dict):
        return findings
    source = clock.get("source")
    if "source" in clock and source not in ("unknown", "phone", "sntp"):
        findings.append(finding("SCHEMA", f"{loc}.source", "unknown clock source"))
        return findings
    if source == "unknown":
        if clock.get("start_utc") is not None or clock.get("uncertainty_ms") is not None:
            findings.append(finding("CLOCK_NULLITY", loc, "unknown clock requires null start_utc and uncertainty_ms"))
    elif source in ("phone", "sntp"):
        if clock.get("start_utc") is None or clock.get("uncertainty_ms") is None:
            findings.append(finding("CLOCK_NULLITY", loc, "known clock requires start_utc and uncertainty_ms"))
        else:
            if not isinstance(clock.get("start_utc"), str) or not valid_utc(clock.get("start_utc")):
                findings.append(finding("CLOCK_NULLITY", f"{loc}.start_utc", "start_utc must be a valid RFC3339-ms-Z string"))
            value = json_int(clock["uncertainty_ms"], minimum=0, maximum=MAX_INT53)
            if value is None:
                findings.append(finding("CLOCK_NULLITY", f"{loc}.uncertainty_ms", "uncertainty_ms must be an integer >= 0"))
    return findings


def check_common(record: Any, keys: list[str], loc: str) -> list:
    """Shared manifest/active checks (Sec. 4.1); returns findings."""
    findings: list = []
    check_key_set(record, keys, loc, findings)
    if not isinstance(record, dict):
        return findings
    check_version(record, loc, findings)
    for name in ("device_id", "boot_id"):
        if name in record and (not isinstance(record[name], str) or not HEX32_RE.match(record[name])):
            findings.append(finding("ID", f"{loc}.{name}", "id must be 32 lowercase hex"))
    if "clip_id" in record:
        clip_id = record["clip_id"]
        if not isinstance(clip_id, str) or not CLIP_ID_RE.match(clip_id):
            findings.append(finding("ID", f"{loc}.clip_id", "clip_id must be <32 hex>-<8 hex>"))
        elif isinstance(record.get("boot_id"), str) and clip_id.split("-", 1)[0] != record["boot_id"]:
            findings.append(finding("ID", f"{loc}.clip_id", "clip_id boot prefix must equal boot_id"))
    check_int_field(record, "capture_order", loc, findings, minimum=0, maximum=MAX_INT53)
    for name in ("firmware_version", "hardware_revision"):
        if name in record and (not isinstance(record[name], str) or not 1 <= len(record[name]) <= 4096):
            findings.append(finding("SCHEMA", f"{loc}.{name}", "label length must be 1..4096"))
    if "profile" in record:
        findings.extend(check_profile(record["profile"], f"{loc}.profile"))
    if "clock" in record:
        findings.extend(check_clock(record["clock"], f"{loc}.clock"))
    check_int_field(record, "start_boot_us", loc, findings, minimum=0, maximum=MAX_INT53)
    return findings


def check_manifest_extra(record: Any, loc: str) -> list:
    findings: list = []
    if not isinstance(record, dict):
        return findings
    check_int_field(record, "duration_us", loc, findings, minimum=1, maximum=120_000_000, code="DURATION")
    check_int_field(record, "frame_count", loc, findings, minimum=1, maximum=3600, code="COUNT")
    check_int_field(record, "dropped_frames", loc, findings, minimum=0, maximum=MAX_INT53)
    if "close_reason" in record and (not isinstance(record["close_reason"], str) or record["close_reason"] not in CLOSE_REASONS):
        findings.append(finding("SCHEMA", f"{loc}.close_reason", "unknown close_reason"))
    if "recovered" in record:
        if not isinstance(record["recovered"], bool):
            findings.append(finding("SCHEMA", f"{loc}.recovered", "recovered must be a boolean"))
        elif "close_reason" in record and record["recovered"] != (record["close_reason"] == "recovery"):
            findings.append(finding("SCHEMA", f"{loc}.recovered", "recovered must match close_reason == recovery"))
    files = record.get("files")
    if "files" in record:
        check_key_set(files, ["video.mjpg", "frames.jsonl"], f"{loc}.files", findings)
        if isinstance(files, dict):
            for name, maximum in (("video.mjpg", 268_435_456), ("frames.jsonl", 1_843_200)):
                entry = files.get(name)
                if isinstance(entry, dict):
                    check_key_set(entry, ["bytes", "sha256"], f"{loc}.files.{name}", findings)
                    check_int_field(entry, "bytes", f"{loc}.files.{name}", findings, minimum=1, maximum=maximum, code="SIZE")
                    if "sha256" in entry and (not isinstance(entry["sha256"], str) or not HEX64_RE.match(entry["sha256"])):
                        findings.append(finding("HASH", f"{loc}.files.{name}.sha256", "sha256 must be 64 lowercase hex"))
                elif name in files:
                    findings.append(finding("SCHEMA", f"{loc}.files.{name}", "file entry must be an object"))
    return findings
