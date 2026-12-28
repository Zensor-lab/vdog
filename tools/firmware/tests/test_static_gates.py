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


def test_stack_parse_su_ignores_malformed_lines():
    assert stack.parse_su("not a su line\n") == {}


def test_elf_strip_comments_preserves_code_and_newlines():
    src = "int x; /* f_mkfs\n still comment */ int y;\n// i2s_start\nint z;"
    out = elf_gate.strip_comments(src)
    assert "f_mkfs" not in out and "i2s_start" not in out
    assert out.count("\n") == src.count("\n")
    assert "int x;" in out and "int z;" in out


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
