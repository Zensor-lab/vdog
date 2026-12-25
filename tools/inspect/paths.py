"""Explicit-path resolution and output-separation guards (Sec. 3)."""

from __future__ import annotations

from pathlib import Path


class UsageError(Exception):
    """Exit-2 usage/IO error: bad flag, missing path, refused output."""


def resolve_input(path_text: str, *, kind: str) -> Path:
    """Resolve one explicit input path once; require existence and kind."""
    path = Path(path_text).resolve()
    if not path.exists():
        raise UsageError(f"input path does not exist: {path_text}")
    if kind == "dir" and not path.is_dir():
        raise UsageError(f"input path is not a directory: {path_text}")
    if kind == "file" and not path.is_file():
        raise UsageError(f"input path is not a file: {path_text}")
    return path


def _is_within(child: Path, parent: Path) -> bool:
    try:
        child.relative_to(parent)
        return True
    except ValueError:
        return False


def check_out_dir(out_dir_text: str, inputs: list[Path]) -> Path:
    """Resolve --out-dir and refuse it inside (or equal to) any input.

    Inputs are clip directories or a catalog file; the catalog check uses
    the catalog file's parent directory tree as the input root.
    """
    out_dir = Path(out_dir_text).resolve()
    for inp in inputs:
        root = inp if inp.is_dir() else inp.parent
        if out_dir == root or _is_within(out_dir, root):
            raise UsageError("--out-dir must not be inside an input path")
        if out_dir == inp:
            raise UsageError("--out-dir must not be an input path")
    return out_dir


def precheck_outputs(paths: list[Path]) -> None:
    """Refuse any existing output before any write (zero partial outputs)."""
    for path in paths:
        if path.exists() or path.is_symlink():
            raise UsageError(f"output already exists: {path.name}")


def ensure_parent(path: Path) -> None:
    if path.parent and str(path.parent) not in ("", "."):
        path.parent.mkdir(parents=True, exist_ok=True)
