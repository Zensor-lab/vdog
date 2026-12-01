"""Drift guard for the 1.6 cutover-gap bench [M2][R1-11].

``tools/firmware/bench_cutover_gap.py`` is the host model behind the
finalize->publish cutover claim, and the ONLY place the journal's growth is
priced. Its three inputs are pinned in the C suite, not here:

  * the O(1) op tables ``t_virgin`` / ``t_steady`` in
    ``firmware/test/test_vdog_segment/test_vdog_finalizer.c``;
  * the READ growth law that same file's
    ``test_fin_publish_reads_track_journal_size`` verifies against the real
    catalog (one chunk read per 512 B plus the EOF chunk and the pre-append
    torn-tail probe, zero for an absent journal);
  * the canonical journal line length, which the same C test pins.

Nothing else in CI notices when one of those moves underneath the bench, so
this driver re-derives every constant from the C source and fails on drift,
then checks the model's own invariants: linearity in the journal, the
monotone per-regime compaction budget, and that the healthy regimes still
hold the 2-frame budget at the size the table was measured at.
"""

from __future__ import annotations

import importlib.util
import io
from contextlib import redirect_stdout
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
BENCH = REPO_ROOT / "tools/firmware/bench_cutover_gap.py"
C_PIN = REPO_ROOT / "firmware/test/test_vdog_segment/test_vdog_finalizer.c"


def _bench():
    spec = importlib.util.spec_from_file_location("bench_cutover_gap", BENCH)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_bench_table_equals_the_c_pinned_table() -> None:
    """One source of truth: the C suite's literals, not the bench's copy."""
    bench = _bench()
    assert bench.parse_pinned_table("t_steady") == bench.STEADY_TABLE
    assert bench.parse_pinned_table("t_virgin") == bench.VIRGIN_TABLE
    # The steady READ count is the ONE-LINE journal's measured cost, which is
    # exactly what the growth law predicts at that size.
    assert bench.STEADY_TABLE["read"] == bench.journal_reads(
        bench.JOURNAL_LINE_BYTES)
    # No media re-read: READ is the journal's, and the table is O(1) in the
    # clip (the C suite pins that against real media sizes too).
    assert bench.VIRGIN_TABLE["read"] == 0


def test_growth_constants_are_pinned_in_c() -> None:
    bench = _bench()
    src = C_PIN.read_text()
    assert "#define FIN_JOURNAL_CHUNK      512u" in src
    assert "#define FIN_JOURNAL_LINE_BYTES 268u" in src
    assert bench.JOURNAL_CHUNK == 512
    assert bench.JOURNAL_LINE_BYTES == 268


def test_read_growth_law_matches_the_c_verification() -> None:
    """``reads(b) = 0 (absent) else ceil(b/512) + 2`` — the law the C test
    asserts for every op class across journal sizes."""
    bench = _bench()
    assert bench.journal_reads(0) == 0
    assert bench.journal_reads(1) == 3
    assert bench.journal_reads(512) == 3
    assert bench.journal_reads(513) == 4
    for lines in (1, 2, 3, 8, 64, 250, 1000):
        nbytes = lines * bench.JOURNAL_LINE_BYTES
        want = -(-nbytes // bench.JOURNAL_CHUNK) + 2
        assert bench.journal_reads(nbytes) == want, lines


def test_journal_growth_is_linear_and_monotone() -> None:
    """The journal may only ever add READs, at one read per chunk."""
    bench = _bench()
    for regime, costs in bench.REGIMES_MS.items():
        prev = None
        for lines in range(1, 257):
            table = bench.steady_table_at(lines * bench.JOURNAL_LINE_BYTES)
            gap = bench.gap_ms(table, costs)
            # every non-READ class is untouched by the journal
            for op in bench.OPS:
                if op == "read":
                    assert table[op] == bench.journal_reads(
                        lines * bench.JOURNAL_LINE_BYTES)
                else:
                    assert table[op] == bench.STEADY_TABLE[op], (regime, op)
            if prev is not None:
                slope = (gap - prev) / bench.JOURNAL_LINE_BYTES
                assert slope >= 0.0
            prev = gap


def test_compaction_budget_is_monotone_in_card_speed() -> None:
    """A faster card tolerates a bigger journal; the ordering may invert if
    someone prices the READ cost wrongly."""
    bench = _bench()
    fast = bench.budget_hold_lines("fast")
    nominal = bench.budget_hold_lines("nominal")
    slow = bench.budget_hold_lines("slow")
    assert fast >= nominal >= slow
    # The measured steady state (ONE line) must be inside the healthy
    # regimes' budgets, or the pinned table describes an unreachable world.
    assert fast >= 1 and nominal >= 1


def test_healthy_regimes_hold_the_budget_at_every_swept_size() -> None:
    bench = _bench()
    for regime in ("fast", "nominal"):
        for lines in bench.JOURNAL_SWEEP_LINES:
            r = bench.simulate(regime, journal_lines=lines)
            assert r["depth_max"] <= bench.QUEUE_DEPTH
            if bench.gap_ms(bench.steady_table_at(
                    lines * bench.JOURNAL_LINE_BYTES),
                    bench.REGIMES_MS[regime]) <= bench.BUDGET_MS:
                assert r["gap_max"] <= bench.BUDGET_MS, (regime, lines)
                assert r["evictions"] == 0, (regime, lines)
    # The slow card may overrun, but never expand the queue and never lose
    # a handoff silently.
    for lines in bench.JOURNAL_SWEEP_LINES:
        r = bench.simulate("slow", journal_lines=lines)
        assert r["depth_max"] <= bench.QUEUE_DEPTH
        if r["gap_max"] > bench.BUDGET_MS:
            assert r["evictions"] > 0


def test_bench_main_passes_and_reports_the_compaction_budget() -> None:
    bench = _bench()
    buf = io.StringIO()
    with redirect_stdout(buf):
        rc = bench.main()
    out = buf.getvalue()
    assert rc == 0, out
    assert "compaction budget" in out
    assert "journal growth: reads(bytes) = ceil(bytes/512) + 2" in out
    assert "OK:" in out
