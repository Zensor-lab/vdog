"""Drift guard for the 1.6 cutover-gap bench [M2][R1-11][R2-9].

``tools/firmware/bench_cutover_gap.py`` is the host model behind the
finalize->publish cutover claim, and the ONLY place the journal's growth is
priced. Its inputs are pinned in the C suite, not here:

  * the O(1) op tables ``t_steady`` / ``t_virgin`` (one publication) and
    ``t_reserve`` (the writer's begin-time reservation) in
    ``firmware/test/test_vdog_segment/test_vdog_finalizer.c``;
  * the canonical widths of BOTH journal record kinds
    (``FIN_JOURNAL_LINE_BYTES`` clip, ``FIN_JOURNAL_RESERVE_LINE_BYTES``
    reserve) and the 512 B read window (``FIN_JOURNAL_CHUNK``);
  * the READ growth law that same file's
    ``test_fin_wired_cutover_prices_both_journal_lines`` verifies against the
    real catalog and catalog reservation, and the two size-tracking tests
    ``test_fin_publish_reads_track_journal_size`` /
    ``test_fin_wired_cutover_prices_both_journal_lines``.

[R2-9] is why this file changed shape: production cutover is the WRITER'S
begin (which reserves a capture_order through the catalog — a second walk of
the same append-only journal) plus the drain's publication. Pricing only the
publication understated both the journal growth (TWO lines per cutover, not
one) and the READ bill (two walks, not one), and the reported latency was
SERVER TIME while the 2-frame budget is about arrival-to-COMPLETION. The
pins below hold all three.

Nothing else in CI notices when a constant moves underneath the bench, so
this driver re-derives every one from the C source and fails on drift, then
checks the model's own invariants: linearity in the journal, the monotone
per-regime compaction budget, and that the healthy regimes still hold the
2-frame budget end-to-end at the size the tables were measured at.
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


def test_bench_tables_equal_the_c_pinned_tables() -> None:
    """One source of truth: the C suite's literals, not the bench's copy."""
    bench = _bench()
    assert bench.parse_pinned_table("t_steady") == bench.STEADY_TABLE
    assert bench.parse_pinned_table("t_virgin") == bench.VIRGIN_TABLE
    assert bench.parse_pinned_table("t_reserve") == bench.RESERVE_TABLE
    # The publication's READ count is the measured cost at the size the table
    # was taken, which is exactly what the growth law predicts there.
    assert bench.STEADY_TABLE["read"] == bench.publication_reads(
        bench.CLIP_LINE_BYTES + bench.RESERVE_LINE_BYTES)
    # No media re-read: READ is the journal's, and the tables are O(1) in the
    # clip (the C suite pins that against real media sizes too).
    assert bench.VIRGIN_TABLE["read"] == 0
    # A reservation is ONE walk of its own, and it never removes or renames:
    # the append is all it does (the never-mkdir rule [M3] is pinned in C).
    assert bench.RESERVE_TABLE["remove"] == 0
    assert bench.RESERVE_TABLE["rename"] == 0
    assert bench.RESERVE_TABLE["sync"] == 1  # durable, or [Q5] is a lie


def test_growth_constants_are_pinned_in_c() -> None:
    """[R2-9] BOTH record kinds the wired cutover appends are pinned."""
    bench = _bench()
    src = C_PIN.read_text()
    assert "#define FIN_JOURNAL_CHUNK      512u" in src
    assert "#define FIN_JOURNAL_LINE_BYTES 268u" in src
    assert "#define FIN_JOURNAL_RESERVE_LINE_BYTES 60u" in src
    assert bench.JOURNAL_CHUNK == 512
    assert bench.CLIP_LINE_BYTES == 268
    assert bench.RESERVE_LINE_BYTES == 60
    # The cutover grows the journal by a CLIP line AND a RESERVE line.
    assert bench.CUTOVER_LINE_BYTES == 268 + 60
    # The C test that verifies the growth law must still exist: if it is
    # renamed or deleted, the model has no oracle any more.
    assert "test_fin_wired_cutover_prices_both_journal_lines" in src
    assert "test_fin_publish_reads_track_journal_size" in src


def test_read_growth_law_matches_the_c_verification() -> None:
    """The publication walks the journal as of the reservation (one read per
    512 B chunk + the EOF chunk + its own pre-append tail probe); the
    reservation walks the journal as it stood before it (its own tail probe),
    and an absent journal costs nothing at all."""
    bench = _bench()
    assert bench.publication_reads(0) == 0
    assert bench.reservation_reads(0) == 0
    assert bench.wired_reads(0) == bench.publication_reads(
        bench.RESERVE_LINE_BYTES) + 0
    assert bench.publication_reads(1) == 3
    assert bench.publication_reads(512) == 3
    assert bench.publication_reads(513) == 4
    assert bench.reservation_reads(1) == 1
    for cutovers in (1, 2, 3, 8, 64, 250, 1000):
        pre = cutovers * bench.CUTOVER_LINE_BYTES
        want_pub = -(-(pre + bench.RESERVE_LINE_BYTES) // bench.JOURNAL_CHUNK) + 2
        assert bench.publication_reads(pre + bench.RESERVE_LINE_BYTES) == want_pub
        assert bench.reservation_reads(pre) == 1
        assert bench.wired_reads(pre) == want_pub + 1, cutovers


def test_wired_cutover_prices_both_walks() -> None:
    """[R2-9] The per-cutover table is the publication PLUS the reservation
    for every class the journal does not move, and its READs are the two
    walks summed."""
    bench = _bench()
    table = bench.wired_table_at(3 * bench.CUTOVER_LINE_BYTES)
    for op in bench.OPS:
        if op == "read":
            assert table[op] == bench.wired_reads(
                3 * bench.CUTOVER_LINE_BYTES)
        else:
            assert table[op] == (bench.STEADY_TABLE[op]
                                 + bench.RESERVE_TABLE[op]), op
    # the wired cutover is never cheaper than the publication alone
    assert bench.wired_reads(1000) >= bench.publication_reads(1000)


def test_zero_journal_wired_cutover_is_priced_wired() -> None:
    """[R3-4] At journal_bytes == 0 the WIRED sequence is a VIRGIN
    RESERVATION (it CREATES the journal and reads nothing) followed by a
    STEADY publication over the reserve row that reservation just wrote:
    3 READs and 4 CLOSEs for the cutover, not the 1 read and 3 closes a
    virgin-PUBLICATION model would claim. The C suite measures this table
    against real driver counters (t_wired_zero), and the bench has to
    reproduce it op for op."""
    bench = _bench()
    zero = bench.wired_table_at(0)
    assert zero == bench.WIRED_ZERO_TABLE == bench.WIRED_ZERO_PIN
    for op in bench.OPS:
        if op == "read":
            assert zero[op] == (
                bench.publication_reads(bench.RESERVE_LINE_BYTES)
                + bench.reservation_reads(0)) == 3, op
        else:
            assert zero[op] == (bench.STEADY_TABLE[op]
                                + bench.RESERVE_VIRGIN_TABLE[op]), op
    assert zero["read"] == 3 and zero["close"] == 4 and zero["open"] == 5
    # ... and it is strictly more than the publication-only model priced it
    assert (zero["read"], zero["close"]) > (
        bench.VIRGIN_TABLE["read"] + bench.RESERVE_TABLE["read"],
        bench.VIRGIN_TABLE["close"] + bench.RESERVE_TABLE["close"])
    # the C's own measured table, spelled out so a silent edit trips here
    assert bench.WIRED_ZERO_PIN == {"open": 5, "read": 3, "write": 4,
                                    "size": 2, "sync": 3, "close": 4,
                                    "remove": 1, "rename": 3, "stat": 10}
    for regime, costs in bench.REGIMES_MS.items():
        assert bench.service_ms(regime, 0) == bench.gap_ms(zero, costs), regime
        assert bench.service_ms(regime, 0) > 0.0, regime


def test_journal_growth_is_linear_and_monotone() -> None:
    """The journal may only ever add READs, at one read per chunk, and both
    record kinds grow it."""
    bench = _bench()
    for regime, costs in bench.REGIMES_MS.items():
        prev = None
        for cutovers in range(1, 257):
            pre = cutovers * bench.CUTOVER_LINE_BYTES
            table = bench.wired_table_at(pre)
            svc = bench.gap_ms(table, costs)
            # every non-READ class is untouched by the journal
            for op in bench.OPS:
                if op == "read":
                    assert table[op] == bench.wired_reads(pre)
                else:
                    assert table[op] == bench.WIRED_FIXED[op], (regime, op)
            if prev is not None:
                slope = (svc - prev) / bench.CUTOVER_LINE_BYTES
                assert slope >= 0.0, (regime, cutovers)
            prev = svc


def test_gap_is_arrival_to_completion_not_service_only() -> None:
    """[R2-9] The number the 2-frame budget has to cover is completion minus
    ARRIVAL: the queueing delay behind the single publication server counts.
    The service figure stays reported, and the end-to-end gap may never be
    cheaper than the service it contains."""
    bench = _bench()
    for regime in ("fast", "nominal", "slow"):
        r = bench.simulate(regime)
        assert r["gap_max"] >= r["service_max"] - 1e-9, regime
        assert r["gap"] >= 0.0, regime
    # A card that cannot serve fast enough queues (that is the gap), and the
    # wait is counted rather than hidden.
    slow = bench.simulate("slow")
    assert slow["queued_waits"] > 0
    assert slow["gap_max"] > slow["service_max"]


def test_compaction_budget_is_monotone_in_card_speed() -> None:
    """A faster card tolerates a bigger journal; the ordering may invert if
    someone prices the READ cost wrongly."""
    bench = _bench()
    fast = bench.budget_hold_cutovers("fast")
    nominal = bench.budget_hold_cutovers("nominal")
    slow = bench.budget_hold_cutovers("slow")
    assert fast >= nominal >= slow
    # The measured steady state (ONE wired cutover of journal) must be inside
    # the healthy regimes' budgets, or the pinned tables describe an
    # unreachable world.
    assert fast >= 1 and nominal >= 1


def test_healthy_regimes_hold_the_budget_at_every_swept_size() -> None:
    bench = _bench()
    for regime in ("fast", "nominal"):
        for cutovers in bench.JOURNAL_SWEEP_CUTOVERS:
            r = bench.simulate(regime, journal_cutovers=cutovers)
            assert r["depth_max"] <= bench.QUEUE_DEPTH
            pre = cutovers * bench.CUTOVER_LINE_BYTES
            if bench.service_ms(regime, pre) <= bench.BUDGET_MS:
                assert r["gap_max"] <= bench.BUDGET_MS, (regime, cutovers)
                assert r["evictions"] == 0, (regime, cutovers)
    # The slow card may overrun, but never expand the queue and never lose
    # a handoff silently.
    for cutovers in bench.JOURNAL_SWEEP_CUTOVERS:
        r = bench.simulate("slow", journal_cutovers=cutovers)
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
    # [R2-9] the two laws the C suite verifies must be REPORTED, and the gap
    # must be named as arrival-to-completion.
    assert "wired reads(pre) =" in out
    assert "gap = completion - arrival" in out
    assert "grows 328 B/cutover" in out
    assert "OK:" in out
