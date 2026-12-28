"""Unit tests for firmware/scripts/check_stack_usage.py and
check_elf_denylist.py (Stage 1.13 WP-3 / G-08, H1/Q9, CF-5).

The gates are stdlib-only and unit-testable without a toolchain:
stack parsing/normalization on synthetic .su text, and the ELF
source scan on temp trees (comment-only forbidden tokens pass,
code tokens fail).
"""

from __future__ import annotations

import importlib.util
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
SCRIPTS = REPO_ROOT / "firmware" / "scripts"


def _load(name):
    spec = importlib.util.spec_from_file_location(name, SCRIPTS / (name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


stack = _load("check_stack_usage")
elf_gate = _load("check_elf_denylist")


def test_stack_normalize_constprop_and_part_forms():
    assert stack.normalize_func("foo.constprop") == "foo"
    assert stack.normalize_func("foo.constprop.1") == "foo"
    assert stack.normalize_func("foo.isra.0") == "foo"
    assert stack.normalize_func("foo.isra") == "foo"
    assert stack.normalize_func("foo$part$0") == "foo"
    assert stack.normalize_func("foo.part.2") == "foo"
    assert stack.normalize_func("foo") == "foo"
    assert stack.normalize_func("vdog_rec_pump") == "vdog_rec_pump"


def test_stack_parse_su_takes_max_per_normalized_function():
    text = (
        "firmware/core/vdog_finalizer.c:10:1:mo_quoted_file$part$0\t592\tstatic\n"
        "firmware/core/vdog_finalizer.c:20:1:mo_quoted_file.constprop\t600\tstatic\n"
        "firmware/core/vdog_finalizer.c:30:1:plain_fn\t32\tstatic\n"
    )
    assert stack.parse_su(text) == {"mo_quoted_file": 600, "plain_fn": 32}


def test_stack_parse_su_ignores_blank_lines():
    assert stack.parse_su("\n\n") == {}


def test_stack_parse_su_rejects_malformed_and_unbounded(tmp_path):
    import pytest

    with pytest.raises(ValueError):
        stack.parse_su("firmware/core/x.c:1:1:fn 32\n")  # no classification
    with pytest.raises(ValueError):
        stack.parse_su("firmware/core/x.c:1:1:fn 32 dynamic\n")  # unbounded
    with pytest.raises(ValueError):
        stack.parse_su("firmware/core/x.c:1:1:fn 32 unknown\n")
    with pytest.raises(ValueError):
        stack.parse_su("not a su line\n")
    # dynamic,bounded and static are accepted.
    assert stack.parse_su(
        "firmware/core/x.c:1:1:a 32 static\n"
        "firmware/core/x.c:2:1:b 33 dynamic,bounded\n") == {"a": 32, "b": 33}


def test_stack_sanitize_line_redacts_absolute_paths():
    out = stack.sanitize_line("/home/runner/work/vdog/x.c:1: error /tmp/abc.o")
    assert "/home/runner" not in out and "/tmp/" not in out
    assert "x.c:1: error" in out and "abc.o" in out


def test_elf_strip_comments_preserves_code_and_newlines():
    src = "int x; /* f_mkfs\n still comment */ int y;\n// i2s_start\nint z;"
    out = elf_gate.strip_comments(src)
    assert "f_mkfs" not in out and "i2s_start" not in out
    assert out.count("\n") == src.count("\n")
    assert "int x;" in out and "int z;" in out


def test_elf_strip_comments_adjacent_tokens_not_concatenated():
    out = elf_gate.strip_comments("int/*c*/f_mkfs();")
    # Comments are replaced by spaces, so the tokens stay separated.
    assert out.split() == ["int", "f_mkfs();"]
    assert "intf_mkfs" not in out
    # The adjacent-token case must be caught by the source scan.
    assert any(h[2] == "f_mkfs" for h in _scan("int/*c*/f_mkfs();\n"))


def test_elf_strip_comments_multiline_block_comment():
    src = "int a; /* line1\nline2 f_mkfs\nline3 */ int b;\nint c;"
    out = elf_gate.strip_comments(src)
    assert "f_mkfs" not in out and out.count("\n") == src.count("\n")
    assert "int a;" in out and "int b;" in out and "int c;" in out


def test_elf_strip_comments_backslash_continued_line_comment():
    # Phase 2 splicing merges the comment and the next physical line
    # into one logical line, so the line comment still swallows it.
    src = "// trailing comment \\\nf_mkfs();\nint ok;\n"
    out = elf_gate.strip_comments(src)
    assert "f_mkfs" not in out
    assert out.count("\n") == src.count("\n") - 1  # one splice removed
    # A block comment inside a string literal is not a comment.
    out2 = elf_gate.strip_comments('const char *s = "/* f_mkfs */"; int x;\n')
    assert "f_mkfs" in out2  # inside a literal: preserved as code text
    # A string literal spanning a splice joins into one literal, and a
    # comment after the closing quote is still stripped.
    out3 = elf_gate.strip_comments('const char *s = "ab\\\ncd"; /* f_mkfs */\n')
    assert '"abcd"' in out3 and "f_mkfs" not in out3


def _scan(body):
    import tempfile

    with tempfile.TemporaryDirectory() as td:
        fw = Path(td) / "firmware"
        (fw / "core").mkdir(parents=True)
        (fw / "core" / "vdog_x.c").write_text(body)
        return elf_gate.source_hits(fw)


def test_elf_splice_denylisted_identifier_split_lf():
    hits = _scan("int f_mk\\\nfs();\nint ok;\n")
    assert len(hits) == 1 and hits[0][1] == 1 and hits[0][2] == "f_mkfs"


def test_elf_splice_denylisted_identifier_split_crlf_physical_line():
    hits = _scan("int a;\r\nint f_mk\\\r\nfs();\r\nint ok;\r\n")
    assert len(hits) == 1 and hits[0][1] == 2 and hits[0][2] == "f_mkfs"


def test_elf_splice_preserves_physical_line_mapping_after_splice():
    # The spliced token starts on physical 1; the next hit is on
    # physical 3, not logical line 2.
    hits = _scan("int f_mk\\\nfs();\nint f_mkfs();\n")
    assert [h[1] for h in hits] == [1, 3]
    assert all(h[2] == "f_mkfs" for h in hits)


def test_elf_splice_harmless_code_passes():
    assert _scan("int f\\\n(void) { return 0; }\n") == []


def test_elf_splice_lines_mapping():
    spliced, line_map = elf_gate.splice_lines("a\\\nb\nc\\\r\nd\ne")
    assert spliced == "ab\ncd\ne"
    assert line_map == [1, 3, 5]


def test_elf_splice_offsets_map_to_physical_line():
    spliced, line_map, offsets = elf_gate.splice_lines_with_offsets(
        "int x; \\\nf_mkfs();\nint ok;\n")
    assert spliced == "int x; f_mkfs();\nint ok;\n"
    assert line_map == [1, 3, 4]
    # f_mkfs starts after the splice, on physical line 2.
    assert offsets[spliced.index("f_mkfs")] == 2
    assert offsets[spliced.index("int ok")] == 3


def test_elf_splice_identifier_starts_physical_line2_lf():
    hits = _scan("int x; \\\nf_mkfs();\nint ok;\n")
    assert len(hits) == 1 and hits[0][1] == 2 and hits[0][2] == "f_mkfs"


def test_elf_splice_identifier_starts_physical_line2_crlf():
    hits = _scan("int x; \\\r\nf_mkfs();\r\nint ok;\r\n")
    assert len(hits) == 1 and hits[0][1] == 2 and hits[0][2] == "f_mkfs"


def test_elf_splice_identifier_starts_physical_line3_lf():
    hits = _scan("int \\\nx; \\\nf_mkfs();\nint ok;\n")
    assert len(hits) == 1 and hits[0][1] == 3 and hits[0][2] == "f_mkfs"


def test_elf_splice_identifier_starts_physical_line3_crlf():
    hits = _scan("int \\\r\nx; \\\r\nf_mkfs();\r\nint ok;\r\n")
    assert len(hits) == 1 and hits[0][1] == 3 and hits[0][2] == "f_mkfs"


def test_elf_splice_identifier_after_block_comment_on_line2():
    # The comment replacement is position-preserving, so a token
    # after a spliced block comment still reports its physical line.
    hits = _scan("int x; /* c */ \\\nf_mkfs();\n")
    assert len(hits) == 1 and hits[0][1] == 2 and hits[0][2] == "f_mkfs"


def test_elf_entry_spliced_denylisted_identifier_fails(tmp_path):
    proc = _run_elf(tmp_path, body="int f_mk\\\nfs();\n")
    assert proc.returncode != 0
    assert "core/vdog_x.c:1: f_mkfs" in proc.stdout
    proc = _run_elf(tmp_path, body="int a;\r\nint f_mk\\\r\nfs();\r\n")
    assert proc.returncode != 0
    assert "core/vdog_x.c:2: f_mkfs" in proc.stdout


def test_elf_entry_harmless_splice_passes(tmp_path):
    proc = _run_elf(tmp_path, body="int f\\\n(void) { return 0; }\n")
    assert proc.returncode == 0, proc.stdout + proc.stderr


def test_elf_entry_continued_identifier_reports_physical_line2_lf(tmp_path):
    proc = _run_elf(tmp_path, body="int x; \\\nf_mkfs();\nint ok;\n")
    assert proc.returncode != 0
    assert "core/vdog_x.c:2: f_mkfs" in proc.stdout
    assert "core/vdog_x.c:1: f_mkfs" not in proc.stdout


def test_elf_entry_continued_identifier_reports_physical_line2_crlf(tmp_path):
    proc = _run_elf(tmp_path, body="int x; \\\r\nf_mkfs();\r\nint ok;\r\n")
    assert proc.returncode != 0
    assert "core/vdog_x.c:2: f_mkfs" in proc.stdout
    assert "core/vdog_x.c:1: f_mkfs" not in proc.stdout


def test_elf_entry_continued_identifier_reports_physical_line3(tmp_path):
    proc = _run_elf(tmp_path, body="int \\\nx; \\\nf_mkfs();\n")
    assert proc.returncode != 0
    assert "core/vdog_x.c:3: f_mkfs" in proc.stdout
    assert "core/vdog_x.c:1: f_mkfs" not in proc.stdout
    assert "core/vdog_x.c:2: f_mkfs" not in proc.stdout


def test_elf_sanitize_line_redacts_absolute_paths():
    out = elf_gate.sanitize_line("/home/runner/work/x.elf: nm: bad /tmp/f.o")
    assert "/home/runner" not in out and "/tmp/" not in out


def test_elf_source_scan_comment_only_f_mkfs_passes(tmp_path):
    fw = tmp_path / "firmware"
    (fw / "components" / "vdog_sd").mkdir(parents=True)
    (fw / "components" / "vdog_sd" / "vdog_sd_idf.c").write_text(
        "/* neither f_mkfs nor esp_vfs_fat_format_drive here */\nint ok;\n"
        "// i2s_start in a line comment\nint ok2;\n")
    assert elf_gate.source_hits(fw) == []


def test_elf_source_scan_code_token_fails(tmp_path):
    fw = tmp_path / "firmware"
    (fw / "core").mkdir(parents=True)
    (fw / "core" / "vdog_x.c").write_text("int f(void) { return f_mkfs(); }\n")
    hits = elf_gate.source_hits(fw)
    assert len(hits) == 1 and hits[0][2] == "f_mkfs" and hits[0][1] == 1


def test_elf_source_scan_include_line_is_code(tmp_path):
    fw = tmp_path / "firmware"
    (fw / "src").mkdir(parents=True)
    (fw / "src" / "main.c").write_text('#include "i2s_driver.h"\nint main(void){return 0;}\n')
    hits = elf_gate.source_hits(fw)
    # Q9: an #include line is code, not a comment - a forbidden
    # i2s_ reference on it must fail the scan.
    assert any(h[2] == "i2s_driver" for h in hits)


def test_elf_forbidden_and_allowlist_predicates():
    assert elf_gate.is_forbidden("mbedtls_sha256")
    assert elf_gate.is_forbidden("wifi_init")
    assert elf_gate.is_forbidden("f_mkfs")
    assert not elf_gate.is_forbidden("vdog_sd_mount")
    assert elf_gate.is_allowlisted("vdog_rec_pump")
    assert elf_gate.is_allowlisted("vdog_pruner_run")
    assert not elf_gate.is_allowlisted("vdog_unknown_thing")


def test_elf_parse_nm_lines():
    out = "0000000040001000 T vdog_sd_mount\n0000000040002000 t helper\nU esp_fill_random\n"
    assert elf_gate.parse_nm(out) == ["vdog_sd_mount", "helper", "esp_fill_random"]


def test_stack_run_gate_missing_baseline(tmp_path):
    assert stack.run_gate(tmp_path, tmp_path / "nope.json", "gcc") == 1


# ---------------------------------------------------------------------------
# Entry-point / subprocess exit-status tests (Stage 1.13 Round 1 #5/#7/#9).
# Fake compilers/nm are small Python scripts driven by environment variables,
# so no toolchain is needed and failure output is fully controllable.
# ---------------------------------------------------------------------------

import json
import os
import subprocess

FAKE_CC = """#!/usr/bin/env python3
import os, sys
from pathlib import Path
args = sys.argv[1:]
if os.environ.get("FAKE_CC_FAIL"):
    print("/home/runner/work/vdog/" + os.path.basename(args[-3]) + ": boom", file=sys.stderr)
    sys.exit(1)
obj = args[args.index("-o") + 1]
src = args[args.index("-c") + 1]
su = os.environ.get("FAKE_SU", "")
Path(obj[:-2] + ".su" if obj.endswith(".o") else obj + ".su").write_text(su.replace("__SRC__", os.path.basename(src)))
Path(obj).write_bytes(b"")
"""

FAKE_NM = """#!/usr/bin/env python3
import os, sys
if os.environ.get("FAKE_NM_FAIL"):
    print("/home/runner/work/vdog/firmware.elf: no such file", file=sys.stderr)
    sys.exit(3)
if "--extern-only" in sys.argv:
    print(os.environ.get("FAKE_NM_EXTERN", ""))
else:
    print(os.environ.get("FAKE_NM_DEFINED", ""))
"""


def _write_exe(path, body):
    path.write_text(body)
    path.chmod(0o755)
    return str(path)


def _run_stack(tmp_path, su, baseline, env_extra=None):
    core = tmp_path / "core"
    core.mkdir(exist_ok=True)
    (core / "vdog_x.c").write_text("int f(void){return 0;}\n")
    cc = _write_exe(tmp_path / "fakecc.py", FAKE_CC)
    env = dict(os.environ, FAKE_SU=su)
    if env_extra:
        env.update(env_extra)
    proc = subprocess.run(
        [sys.executable, str(SCRIPTS / "check_stack_usage.py"),
         "--compiler", cc, "--core-dir", str(core), "--baseline", str(baseline)],
        capture_output=True, text=True, env=env)
    return proc


def _baseline(tmp_path, files):
    path = tmp_path / "baseline.json"
    path.write_text(json.dumps({"files": files}))
    return path


def test_stack_entry_tier1_pass_512_and_fail_513(tmp_path):
    ok = _run_stack(tmp_path, "firmware/core/vdog_x.c:1:1:fn\t512\tstatic\n",
                    _baseline(tmp_path, {}))
    assert ok.returncode == 0, ok.stdout + ok.stderr
    bad = _run_stack(tmp_path, "firmware/core/vdog_x.c:1:1:fn\t513\tstatic\n",
                     _baseline(tmp_path, {}))
    assert bad.returncode != 0
    assert "513" in bad.stderr
    assert "513" not in bad.stdout


def test_stack_entry_tier2_growth_and_new_over_512_fail(tmp_path):
    base = _baseline(tmp_path, {"firmware/core/vdog_x.c": {"fn": 512}})
    grown = _run_stack(tmp_path, "firmware/core/vdog_x.c:1:1:fn\t513\tstatic\n", base)
    assert grown.returncode != 0
    newbig = _run_stack(
        tmp_path,
        "firmware/core/vdog_x.c:1:1:fn\t512\tstatic\n"
        "firmware/core/vdog_x.c:2:1:other\t513\tstatic\n", base)
    assert newbig.returncode != 0
    same = _run_stack(tmp_path, "firmware/core/vdog_x.c:1:1:fn\t512\tstatic\n", base)
    assert same.returncode == 0, same.stdout + same.stderr


def test_stack_entry_unbounded_and_malformed_fail(tmp_path):
    base = _baseline(tmp_path, {})
    for su in ("firmware/core/vdog_x.c:1:1:fn\t32\tdynamic\n",
               "firmware/core/vdog_x.c:1:1:fn\t32\n",
               "firmware/core/vdog_x.c:1:1:fn\t32\tweird\n"):
        proc = _run_stack(tmp_path, su, base)
        assert proc.returncode != 0, su
    ok = _run_stack(tmp_path, "firmware/core/vdog_x.c:1:1:fn\t32\tdynamic,bounded\n", base)
    assert ok.returncode == 0, ok.stdout + ok.stderr


def test_stack_entry_compile_failure_output_is_sanitized(tmp_path):
    proc = _run_stack(tmp_path, "", _baseline(tmp_path, {}),
                      env_extra={"FAKE_CC_FAIL": "1"})
    assert proc.returncode != 0
    assert "/home/runner" not in proc.stdout
    assert "/home/runner" not in proc.stderr
    assert "vdog_x.c" in proc.stderr
    assert "vdog_x.c" not in proc.stdout


_ELF_SEQ = [0]


def _run_elf(tmp_path, body="int ok;\n", defined="", extern="", nm_fail=False, nm_missing=False):
    _ELF_SEQ[0] += 1
    tmp_path = tmp_path / f"elf{_ELF_SEQ[0]}"
    tmp_path.mkdir()
    fw = tmp_path / "firmware"
    (fw / "core").mkdir(parents=True)
    (fw / "core" / "vdog_x.c").write_text(body)
    elf = tmp_path / "firmware.elf"
    elf.write_bytes(b"\x7fELF")
    baseline = tmp_path / "baseline.txt"
    baseline.write_text("# baseline\n")
    env = dict(os.environ, FAKE_NM_DEFINED=defined, FAKE_NM_EXTERN=extern)
    if nm_fail:
        env["FAKE_NM_FAIL"] = "1"
    nm = str(tmp_path / "missing-nm") if nm_missing else _write_exe(tmp_path / "fakenm.py", FAKE_NM)
    proc = subprocess.run(
        [sys.executable, str(SCRIPTS / "check_elf_denylist.py"),
         "--elf", str(elf), "--baseline", str(baseline), "--nm", nm,
         "--firmware-dir", str(fw)],
        capture_output=True, text=True, env=env)
    return proc


def test_elf_entry_clean_pass(tmp_path):
    proc = _run_elf(tmp_path, defined="0000 T vdog_sd_mount\n",
                    extern="0000 T vdog_sd_mount\n")
    assert proc.returncode == 0, proc.stdout + proc.stderr


def test_elf_entry_forbidden_source_call_and_adjacent_comment_fail(tmp_path):
    assert _run_elf(tmp_path, body="int f(void){ return f_mkfs(); }\n").returncode != 0
    assert _run_elf(tmp_path, body="int/*c*/f_mkfs();\n").returncode != 0


def test_elf_entry_forbidden_symbol_delta_and_unmatched_vdog_fail(tmp_path):
    assert _run_elf(tmp_path, defined="0000 T f_mkfs\n").returncode != 0
    assert _run_elf(tmp_path, defined="0000 T vdog_sd_mount\n",
                    extern="0000 T vdog_unknown_thing\n").returncode != 0


def test_elf_entry_nm_failure_and_missing_fail(tmp_path):
    assert _run_elf(tmp_path, nm_fail=True).returncode != 0
    assert _run_elf(tmp_path, nm_missing=True).returncode != 0


def test_elf_entry_missing_nm_leaks_no_absolute_path(tmp_path):
    proc = _run_elf(tmp_path, nm_missing=True)
    assert proc.returncode != 0
    assert str(tmp_path) not in proc.stdout
    assert str(tmp_path) not in proc.stderr
    assert "Traceback" not in proc.stdout + proc.stderr


def _run_stack_cli(tmp_path, core_dir, compiler):
    baseline = _baseline(tmp_path, {})
    return subprocess.run(
        [sys.executable, str(SCRIPTS / "check_stack_usage.py"),
         "--compiler", str(compiler), "--core-dir", str(core_dir),
         "--baseline", str(baseline)],
        capture_output=True, text=True)


def test_stack_entry_empty_core_dir_redacts_absolute_path(tmp_path):
    empty = tmp_path / "absent-core"
    empty.mkdir()
    proc = _run_stack_cli(tmp_path, empty, "gcc")
    assert proc.returncode != 0
    assert str(tmp_path) not in proc.stdout
    assert str(tmp_path) not in proc.stderr
    assert "absent-core" in proc.stderr  # basename only, on stderr
    assert "absent-core" not in proc.stdout
    assert "Traceback" not in proc.stdout + proc.stderr


def test_stack_entry_missing_compiler_is_redacted_nonzero_no_traceback(tmp_path):
    core = tmp_path / "core"
    core.mkdir()
    (core / "vdog_x.c").write_text("int f(void){return 0;}\n")
    missing = tmp_path / "no-such-toolchain" / "xtensa-esp32s3-elf-gcc"
    proc = _run_stack_cli(tmp_path, core, missing)
    assert proc.returncode == 1
    assert str(tmp_path) not in proc.stdout
    assert str(tmp_path) not in proc.stderr
    assert "Traceback" not in proc.stdout + proc.stderr
    # Compiler-launch OSError diagnostic: stderr only, exit 1, bounded
    # and redacted (no absolute-path substrings on either stream).
    assert "compiler unavailable" in proc.stderr
    assert "vdog_x.c" in proc.stderr
    assert "vdog_x.c" not in proc.stdout
    assert proc.stdout == ""
    # The helper form is covered too: run_gate catches OSError directly.
    assert stack.run_gate(core, _baseline(tmp_path, {}), str(missing)) == 1
