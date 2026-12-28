#!/usr/bin/env python3
"""Two-tier Xtensa -Os -fstack-usage gate over firmware/core/*.c.

Tier 1: every core file NOT listed in the committed baseline must have
every function <= 512 bytes. Tier 2: files in
stack_baseline_473f8f29.json enforce per-function ceilings (zero
growth, zero new >512 B functions). Clone suffixes (.constprop,
.isra, $part$N, .part.N) are normalized deterministically and the max
is taken per (file, base function) when a function is split.

Stdlib only. Compiler discovery: --compiler, else
$PLATFORMIO_CORE_DIR/packages/toolchain-xtensa-esp-elf/bin/
xtensa-esp32s3-elf-gcc, else ~/.platformio/.../bin/...
Exit 0 = pass; 1 = gate failure / missing baseline / no compiler.
Prints only relative file:line + function names.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

THRESHOLD = 512
FLAGS = ["-Os", "-fstack-usage", "-std=c11"]
SU_RE = re.compile(r"^(\S+):(\d+):(\d+):(\S+)\s+(\d+)(?:\s+(\S+))?\s*$")
_ALLOWED_CLASSIFICATIONS = ("static", "dynamic,bounded")
SUFFIX_RE = re.compile(r"(\.constprop(\.\d+)?|\.isra(\.\d+)?|\$part\$\d+|\.part\.\d+)$")


def normalize_func(name):
    while True:
        new = SUFFIX_RE.sub("", name)
        if new == name:
            return new
        name = new


def discover_compiler(explicit):
    if explicit:
        return explicit
    candidates = []
    core = os.environ.get("PLATFORMIO_CORE_DIR")
    if core:
        candidates.append(Path(core) / "packages" / "toolchain-xtensa-esp-elf" / "bin" / "xtensa-esp32s3-elf-gcc")
    candidates.append(Path.home() / ".platformio" / "packages" / "toolchain-xtensa-esp-elf" / "bin" / "xtensa-esp32s3-elf-gcc")
    for c in candidates:
        if c.is_file():
            return str(c)
    return candidates[0] if candidates else "xtensa-esp32s3-elf-gcc"


def sanitize_line(line):
    """Redact absolute paths (home / workspace / temp) to basenames so
    compiler diagnostics never leak runner layout into CI logs."""
    line = re.sub(r"/[^\s:'\"]+", lambda m: Path(m.group(0)).name, str(line))
    return line


def parse_su(text):
    """Return {(func): max_bytes} parsed from .su text (file part dropped).

    The GCC classification column is enforced strictly: only ``static``
    and ``dynamic,bounded`` are accepted. An unbounded ``dynamic`` (no
    ``,bounded``), a missing classification, or an unknown/malformed
    record raises ValueError; blank lines are ignored.
    """
    out = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue
        m = SU_RE.match(line)
        if m is None:
            raise ValueError(f"malformed .su record: {sanitize_line(line[:120])}")
        classification = m.group(6)
        if classification not in _ALLOWED_CLASSIFICATIONS:
            raise ValueError(
                f"unacceptable .su classification for {m.group(4)}: "
                f"{classification!r} (expected static or dynamic,bounded)")
        name = normalize_func(m.group(4))
        size = int(m.group(5))
        if size > out.get(name, -1):
            out[name] = size
    return out


def run_gate(core_dir, baseline_path, compiler):
    core_dir = Path(core_dir)
    if not baseline_path.is_file():
        print(f"stack gate: baseline missing: {Path(baseline_path).name}",
              file=sys.stderr)
        return 1
    baseline = json.loads(baseline_path.read_text())
    ceilings = baseline.get("files", {})
    failures = []
    sources = sorted(core_dir.glob("*.c"))
    if not sources:
        print(f"stack gate: no core sources in {Path(core_dir).name}",
              file=sys.stderr)
        return 1
    with tempfile.TemporaryDirectory(prefix="vdog-stack-") as td:
        for src in sources:
            obj = Path(td) / (src.stem + ".o")
            cmd = [compiler, *FLAGS, "-I", str(core_dir), "-c", str(src), "-o", str(obj)]
            try:
                proc = subprocess.run(cmd, capture_output=True, text=True)
            except OSError as exc:
                # Missing / non-executable compiler: bounded, path-redacted,
                # non-zero, no traceback; error diagnostics go to stderr.
                print(f"stack gate: compiler unavailable for {src.name}: "
                      f"{sanitize_line(str(exc)[:200])}", file=sys.stderr)
                return 1
            if proc.returncode != 0:
                print(f"stack gate: compile failed for {src.name}",
                      file=sys.stderr)
                for line in proc.stderr.splitlines()[:5]:
                    print(f"  {sanitize_line(line)}", file=sys.stderr)
                return 1
            su_file = Path(td) / (src.stem + ".su")
            if not su_file.is_file():
                print(f"stack gate: no .su produced for {src.name}",
                      file=sys.stderr)
                return 1
            rel = f"firmware/core/{src.name}"
            try:
                measured = parse_su(su_file.read_text(errors="replace"))
            except ValueError as exc:
                print(f"stack gate: FAIL - {sanitize_line(str(exc))} in {rel}",
                      file=sys.stderr)
                return 1
            if rel in ceilings:
                for func, size in sorted(measured.items()):
                    if size > THRESHOLD and func not in ceilings[rel]:
                        failures.append(f"{rel}: new >512B function {func} ({size}B)")
                    elif func in ceilings[rel] and size > ceilings[rel][func]:
                        failures.append(
                            f"{rel}: {func} grew {ceilings[rel][func]}B -> {size}B")
                for func, size in sorted(ceilings[rel].items()):
                    if func not in measured:
                        failures.append(f"{rel}: baseline function {func} ({size}B) no longer measured")
            else:
                for func, size in sorted(measured.items()):
                    if size > THRESHOLD:
                        failures.append(f"{rel}: {func} exceeds Tier 1 {THRESHOLD}B ({size}B)")
    if failures:
        print("stack gate: FAIL", file=sys.stderr)
        for f in failures:
            print(f"  {f}", file=sys.stderr)
        return 1
    print(f"stack gate: PASS ({len(sources)} core files, Tier 1 <= {THRESHOLD}B, "
          f"Tier 2 ceilings for {len(ceilings)} files)")
    return 0


def main(argv=None):
    script_dir = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default=None)
    parser.add_argument("--baseline", default=str(script_dir / "stack_baseline_473f8f29.json"))
    parser.add_argument("--core-dir", default=str(script_dir.parent / "core"))
    args = parser.parse_args(argv)
    return run_gate(args.core_dir, Path(args.baseline), discover_compiler(args.compiler))


if __name__ == "__main__":
    sys.exit(main())
