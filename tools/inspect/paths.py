"""Explicit-path resolution and output-separation guards (Sec. 3)."""
from __future__ import annotations
import os
from pathlib import Path

class UsageError(Exception):
    """Exit-2 usage/IO error: bad flag, missing path, refused output."""

def resolve_input(path_text: str, *, kind: str) -> Path:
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
        child.relative_to(parent); return True
    except ValueError:
        return False

def _reject_symlink_components(path_text: str) -> None:
    # Only the out-dir itself (as given); ancestor system links like /var are
    # resolved away by check_out_dir, and descendants are checked on write.
    if Path(path_text).is_symlink():
        raise UsageError("output path component is a symlink")

def check_out_dir(out_dir_text: str, inputs: list[Path], *, protect_file_parents: bool = False) -> Path:
    _reject_symlink_components(out_dir_text)
    out_dir = Path(out_dir_text).resolve()
    for inp in inputs:
        root = inp
        if protect_file_parents and inp.is_file():
            root = inp.parent
            if out_dir == root or _is_within(out_dir, root):
                raise UsageError("--out-dir must not be inside a catalog file's parent directory")
            continue
        if out_dir == root or _is_within(out_dir, root) or _is_within(root, out_dir):
            raise UsageError("--out-dir must not be inside an input path")
    return out_dir

def _check_parent_symlinks(path: Path) -> None:
    parent = path.parent
    if str(parent) in ("", "."): return
    current = Path(parent.anchor) if parent.anchor else Path(".")
    for part in parent.parts[1:] if parent.anchor else parent.parts:
        current = current / part
        if current.is_symlink():
            raise UsageError("output path component is a symlink")

def precheck_outputs(paths: list[Path]) -> None:
    for path in paths:
        _check_parent_symlinks(path)
        if path.exists() or path.is_symlink():
            raise UsageError(f"output already exists: {path.name}")

def check_destination(out_dir: Path, dest: Path, inputs: list[Path]) -> None:
    _check_parent_symlinks(dest)
    if dest.exists() or dest.is_symlink():
        raise UsageError(f"output already exists: {dest.name}")
    resolved_out, resolved_dest = out_dir.resolve(), dest.resolve(strict=False)
    if resolved_dest == resolved_out or not _is_within(resolved_dest, resolved_out):
        raise UsageError("output destination is outside --out-dir")
    for inp in inputs:
        resolved_inp = inp.resolve()
        if resolved_dest == resolved_inp or _is_within(resolved_dest, resolved_inp) or _is_within(resolved_inp, resolved_dest):
            raise UsageError("output destination overlaps an input path")

def ensure_parent(path: Path) -> None:
    _check_parent_symlinks(path)
    if path.parent and str(path.parent) not in ("", "."):
        path.parent.mkdir(parents=True, exist_ok=True)

class RollbackTracker:
    """Record pre-operation existence; rollback removes only operation-created paths."""
    def __init__(self):
        self._preexisting = set(); self._files = []; self._dirs = []
    def snapshot(self, out_dir: Path, targets: list[Path]) -> None:
        candidates = []
        for target in targets:
            candidates.append(target)
            chain = []
            parent = target.parent
            while parent == parent.parent or parent == out_dir or _is_within(parent, out_dir):
                chain.append(parent)
                if parent == out_dir: break
                parent = parent.parent
            candidates.extend(reversed(chain))
        if out_dir not in candidates: candidates.append(out_dir)
        for path in candidates:
            if os.path.lexists(path): self._preexisting.add(str(path.resolve(strict=False)))
        self._files = [str(p) for p in targets]
        self._dirs = sorted({str(p) for t in targets for p in t.parents if _is_within(p, out_dir) or p == out_dir}, key=len, reverse=True)
    def rollback(self) -> None:
        for name in reversed(self._files):
            if name not in self._preexisting and os.path.lexists(name) and not os.path.isdir(name):
                try: os.unlink(name)
                except OSError: pass
        for name in self._dirs:
            if name not in self._preexisting and os.path.isdir(name) and not os.path.islink(name):
                try: os.rmdir(name)
                except OSError: pass
