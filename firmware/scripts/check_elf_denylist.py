#!/usr/bin/env python3
"""ELF denylist + vdog_* allowlist gate and comment-stripped source denylist.

ELF: runs xtensa-esp32s3-elf-nm (discovered via --nm, else
$PLATFORMIO_CORE_DIR / ~/.platformio toolchain dir) on
firmware/.pio/build/vdog_xiao_sense_proto/firmware.elf. Forbidden
symbols are those matching FORBIDDEN_PREFIXES; the gate fails when
(matched - committed baseline) is non-empty. Every defined extern
vdog_* symbol must match an ALLOWLIST_PREFIXES family (Stage 1.12
section 12.4). Source scan: strips /*...*/ and //... comments (code
tokens and #include lines preserved) and fails on any forbidden
token in firmware/core, firmware/components, firmware/src (excluding
firmware/test/**, .pio/, build_gen/).

Stdlib only. Exit 0 = pass; 1 = gate failure. Prints only relative
file:line + symbol names.
"""
import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

FORBIDDEN_PREFIXES = (
    "f_mkfs", "esp_vfs_fat_format_drive",
    "adc_oneshot_", "adc_continuous_", "adc_cali_", "adc1_", "adc2_",
    "i2s_", "esp_wifi_", "esp_http_", "mbedtls_", "lwip_", "wifi_",
    "adc_ll_", "regi2c_saradc_",
)

ALLOWLIST_PREFIXES = (
    "vdog_recorder", "vdog_rec_", "vdog_sd", "vdog_segment", "vdog_hash",
    "vdog_crc32_", "vdog_sha256_", "vdog_finalizer", "vdog_publish_",
    "vdog_catalog", "vdog_salvage", "vdog_pruner", "vdog_prune_old",
    "vdog_clock", "vdog_settings", "vdog_supervisor", "vdog_sup_",
    "vdog_power", "vdog_indication", "vdog_diag", "vdog_capture",
    "vdog_camera", "vdog_sensor", "vdog_board", "vdog_core", "vdog_mem",
    "vdog_recovery", "vdog_straps",
    # Stage 1.0-1.2 shipped families not covered by the prefixes above:
    # identity (vdog_board_hw) and OTA-confirm (vdog_recovery consumer).
    "vdog_identity_", "vdog_format_version", "vdog_ota_",
)

TOKEN_RE = re.compile(
    r"\b(?:" + "|".join(re.escape(p) + r"\w*" for p in FORBIDDEN_PREFIXES) + r")\b"
)
# Exact-token forms for prefixes that are whole names.
EXACT_RE = re.compile(r"\b(f_mkfs|esp_vfs_fat_format_drive)\b")


def sanitize_line(line):
    """Redact absolute paths to basenames so nm/compiler diagnostics
    never leak runner layout into CI logs."""
    return re.sub(r"/[^\s:'\"]+", lambda m: Path(m.group(0)).name, str(line))


def splice_lines_with_offsets(text):
    """C translation phase 2: remove ``\\`` + ``\\r?\\n`` splices.

    Returns ``(spliced_text, line_map, offset_lines)`` where
    ``line_map[i]`` is the 1-based physical line on which logical
    line ``i`` (0-based, as produced by ``splitlines()`` on the
    spliced text) starts, and ``offset_lines[k]`` is the 1-based
    physical line on which the character at spliced offset ``k``
    originated. A spliced newline merges two physical lines into
    one logical line but does not consume a logical line, so a
    token starting after the splice reports the physical line it
    actually starts on, not the logical line's first physical
    line. Splicing runs before any lexical classification, so a
    token split across a splice (e.g. ``f_mk\\<newline>fs``)
    rejoins, a line comment continued with a splice keeps
    swallowing the next physical line, and a string or char
    literal spanning a splice becomes one literal.
    """
    out = []
    line_map = [1]
    offset_lines = []
    physical = 1
    i, n = 0, len(text)
    while i < n:
        ch = text[i]
        if ch == "\\" and i + 1 < n and text[i + 1] == "\n":
            physical += 1; i += 2; continue
        if ch == "\\" and i + 2 < n and text[i + 1] == "\r" and text[i + 2] == "\n":
            physical += 1; i += 3; continue
        if ch == "\r" and i + 1 < n and text[i + 1] == "\n":
            out.append("\r\n")
            offset_lines.extend((physical, physical))
            physical += 1; line_map.append(physical); i += 2; continue
        if ch == "\n" or ch == "\r":
            out.append("\n"); offset_lines.append(physical)
            physical += 1; line_map.append(physical); i += 1; continue
        out.append(ch); offset_lines.append(physical); i += 1
    return "".join(out), line_map, offset_lines


def splice_lines(text):
    """Backward-compatible wrapper: ``(spliced_text, line_map)``."""
    spliced, line_map, _offset_lines = splice_lines_with_offsets(text)
    return spliced, line_map


def _strip_comments_spliced(text):
    """Lexical comment stripping on already phase-2-spliced text.

    Comments are replaced by spaces (newlines preserved) so adjacent
    tokens are never concatenated (``int/*c*/f_mkfs()`` stays two
    tokens). String/char literals are passed through verbatim,
    including escapes, so comment markers inside literals are not
    treated as comments. The replacement is strictly 1:1 in length
    and position: every output character occupies the same offset
    as its input character, so an offset -> physical-line map built
    for the spliced text remains valid for the stripped text.
    """
    out = []
    i, n = 0, len(text)
    state = "code"
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if ch == "/" and nxt == "*":
                out.append("  "); state = "block"; i += 2; continue
            if ch == "/" and nxt == "/":
                out.append("  "); state = "line"; i += 2; continue
            if ch == '"':
                state = "string"
            elif ch == "'":
                state = "char"
            out.append(ch); i += 1
        elif state == "block":
            if ch == "*" and nxt == "/":
                out.append("  "); state = "code"; i += 2; continue
            out.append("\n" if ch == "\n" else " "); i += 1
        elif state == "line":
            if ch == "\n":
                out.append("\n"); state = "code"
            else:
                out.append(" ")
            i += 1
        elif state in ("string", "char"):
            out.append(ch)
            if ch == "\\" and nxt:
                out.append(nxt); i += 2; continue
            if (state == "string" and ch == '"') or (state == "char" and ch == "'"):
                state = "code"
            i += 1
    return "".join(out)


def strip_comments(text):
    """Phase 2 splice first, then strip /*...*/ and //... comments.

    The returned text is in logical (spliced) lines: a spliced
    ``\\<newline>`` no longer appears. Use :func:`source_hits` for
    physical line numbers; :func:`splice_lines` exposes the mapping.
    """
    spliced, _line_map = splice_lines(text)
    return _strip_comments_spliced(spliced)


def source_hits(firmware_dir):
    roots = [firmware_dir / "core", firmware_dir / "components", firmware_dir / "src"]
    hits = []
    for root in roots:
        if not root.is_dir():
            continue
        for path in sorted(root.rglob("*")):
            if not path.is_file() or path.suffix not in (".c", ".h", ".cpp", ".hpp", ".cc"):
                continue
            if ".pio" in path.parts or "build_gen" in path.parts or "test" in path.parts:
                continue
            try:
                text = path.read_text(errors="replace")
            except OSError:
                continue
            spliced, _line_map, offset_lines = splice_lines_with_offsets(text)
            stripped = _strip_comments_spliced(spliced)
            # Stripping is 1:1 in length/position, so offset_lines
            # (built for the spliced text) maps every stripped offset
            # to its exact physical line. Map match.start() of the
            # whole stripped stream back per match, so a forbidden
            # identifier starting on physical line 2 or 3 of a
            # backslash-continued logical line reports that line,
            # not the logical line's first physical line.
            assert len(stripped) == len(spliced) == len(offset_lines)
            found = []
            for m in TOKEN_RE.finditer(stripped):
                found.append((m.start(), offset_lines[m.start()], m.group(0)))
            for m in EXACT_RE.finditer(stripped):
                found.append((m.start(), offset_lines[m.start()], m.group(1)))
            for _start, lineno, token in sorted(found):
                hits.append((path, lineno, token))
    # Dedupe exact-token double counting (TOKEN_RE also covers them).
    seen = set()
    uniq = []
    for h in hits:
        if h not in seen:
            seen.add(h); uniq.append(h)
    return uniq


def discover_nm(explicit):
    if explicit:
        return explicit
    candidates = []
    core = os.environ.get("PLATFORMIO_CORE_DIR")
    if core:
        candidates.append(Path(core) / "packages" / "toolchain-xtensa-esp-elf" / "bin" / "xtensa-esp32s3-elf-nm")
    candidates.append(Path.home() / ".platformio" / "packages" / "toolchain-xtensa-esp-elf" / "bin" / "xtensa-esp32s3-elf-nm")
    for c in candidates:
        if c.is_file():
            return str(c)
    return candidates[0] if candidates else "xtensa-esp32s3-elf-nm"


def parse_nm(output):
    """Yield symbol names from `nm` lines (addr type name)."""
    names = []
    for line in output.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            names.append(parts[2])
        elif len(parts) == 2:
            names.append(parts[1])
    return names


def is_forbidden(name):
    return name.startswith(FORBIDDEN_PREFIXES)


def is_allowlisted(name):
    return name.startswith(ALLOWLIST_PREFIXES)


def run_elf_gate(elf_path, baseline_path, nm):
    if not elf_path.is_file():
        print(f"elf gate: firmware.elf missing: {elf_path.name}")
        return 1
    if not baseline_path.is_file():
        print(f"elf gate: baseline missing: {baseline_path.name}")
        return 1
    baseline = set()
    for line in baseline_path.read_text().splitlines():
        line = line.strip()
        if line and not line.startswith("#"):
            baseline.add(line.split()[0])
    try:
        proc = subprocess.run([nm, "--defined-only", str(elf_path)],
                              capture_output=True, text=True)
    except OSError as exc:
        print(f"elf gate: nm unavailable: {sanitize_line(str(exc))}")
        return 1
    if proc.returncode != 0:
        print(f"elf gate: nm failed for {elf_path.name}")
        for line in proc.stderr.splitlines()[:5]:
            print(f"  {sanitize_line(line)}")
        return 1
    matched = {n for n in parse_nm(proc.stdout) if is_forbidden(n)}
    extra = sorted(matched - baseline)
    if extra:
        print("elf gate: FAIL - forbidden symbols not in baseline:")
        for s in extra:
            print(f"  {s}")
        return 1
    try:
        proc2 = subprocess.run([nm, "--defined-only", "--extern-only", str(elf_path)],
                               capture_output=True, text=True)
    except OSError as exc:
        print(f"elf gate: nm unavailable: {sanitize_line(str(exc))}")
        return 1
    if proc2.returncode != 0:
        print("elf gate: nm --extern-only failed")
        for line in proc2.stderr.splitlines()[:5]:
            print(f"  {sanitize_line(line)}")
        return 1
    unmatched = sorted(n for n in parse_nm(proc2.stdout)
                       if n.startswith("vdog_") and not is_allowlisted(n))
    if unmatched:
        print("elf gate: FAIL - vdog_* globals outside section 12.4 families:")
        for s in unmatched:
            print(f"  {s}")
        return 1
    print(f"elf gate: PASS ({len(matched)} forbidden symbols, all in baseline; "
          f"all vdog_* globals allowlisted)")
    return 0


def main(argv=None):
    script_dir = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", default=str(script_dir.parent / ".pio" / "build" / "vdog_xiao_sense_proto" / "firmware.elf"))
    parser.add_argument("--baseline", default=str(script_dir / "elf_denylist_baseline_473f8f29.txt"))
    parser.add_argument("--nm", default=None)
    parser.add_argument("--firmware-dir", default=str(script_dir.parent))
    args = parser.parse_args(argv)
    rc = 0
    hits = source_hits(Path(args.firmware_dir))
    if hits:
        print("elf gate: FAIL - forbidden tokens in source (comments stripped):")
        for path, lineno, token in hits[:20]:
            try:
                rel = path.relative_to(Path(args.firmware_dir).resolve())
            except ValueError:
                try:
                    rel = path.relative_to(Path(args.firmware_dir))
                except ValueError:
                    # Never leak an absolute host path: basename only.
                    rel = Path(path.name)
            print(f"  {rel}:{lineno}: {token}")
        rc = 1
    else:
        print("elf gate: source denylist PASS (0 hits, comments stripped)")
    if run_elf_gate(Path(args.elf), Path(args.baseline), discover_nm(args.nm)) != 0:
        rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main())
