"""Deterministic sanitized JSON emission (Sec. 7.2 / 7.3)."""

from __future__ import annotations

import hashlib
import json
import sys
from pathlib import Path
from typing import Any

from .paths import UsageError, ensure_parent


def finding(code: str, location: str, message: str) -> dict[str, str]:
    return {"code": code, "location": location, "message": message}


def dumps(obj: Any) -> str:
    return json.dumps(obj, indent=2, sort_keys=False, ensure_ascii=True) + "\n"


def emit_stdout(obj: Any) -> None:
    sys.stdout.write(dumps(obj))


def write_json_exclusive(path: Path, obj: Any) -> None:
    """Write JSON with exclusive-create; caller pre-checked existence."""
    ensure_parent(path)
    try:
        with open(path, "xb") as handle:
            handle.write(dumps(obj).encode("utf-8"))
    except FileExistsError:
        raise UsageError(f"output already exists: {path.name}") from None


def write_bytes_exclusive(path: Path, data: bytes) -> None:
    ensure_parent(path)
    try:
        with open(path, "xb") as handle:
            handle.write(data)
    except FileExistsError:
        raise UsageError(f"output already exists: {path.name}") from None


def sha256_stream(path: Path, chunk: int = 65536) -> tuple[int, str]:
    digest = hashlib.sha256()
    total = 0
    with open(path, "rb") as handle:
        while True:
            block = handle.read(chunk)
            if not block:
                break
            digest.update(block)
            total += len(block)
    return total, digest.hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def file_entry(path: Path, name: str) -> dict[str, Any]:
    size, digest = sha256_stream(path)
    return {"file": name, "bytes": size, "sha256": digest}
