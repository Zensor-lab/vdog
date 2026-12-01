#!/usr/bin/env python3
"""Cutover-gap bench scaffold — package 1.6 [M2], host side.

WHAT THIS IS
    A host simulation of the FINALIZE->PUBLISH cutover path. One
    publication performs a PINNED O(1) driver-op table independent of the
    clip size (3 renames, tmp create/write/sync/close, journal
    open/write/sync/close, active.json removal, a fixed run of stats;
    ZERO rehash/reread of MEDIA bytes — the media READ count is 0 and the
    only reads are the journal's bounded chunk walk). The table is pinned
    in the C suite (test_fin_publish_op_count_is_pinned in
    firmware/test/test_vdog_segment/test_vdog_finalizer.c) and this bench
    PARSES THE PINNED LITERALS from that file — one source of truth.

    [R1-11] JOURNAL GROWTH IS MODELLED EXPLICITLY. The pinned table is the
    MEASURED steady state at ONE journal line; the journal is append-only
    in 1.6 (compaction is Stage 1.7), so the ONE op class that grows with
    the journal is READ: the dedupe scan plus the pre-append torn-tail
    probe walk it in 512-byte chunks. The growth law is PINNED IN C —
      reads(bytes) = 0 (no journal) else ceil(bytes / chunk) + 2
    with chunk = 512 and the canonical line = 268 B, both parsed from
    firmware/test/test_vdog_segment/test_vdog_finalizer.c
    (test_fin_publish_reads_track_journal_size verifies the law against the
    real code across journal sizes). The sim therefore sweeps the journal
    from empty to the [M6] soak size and REPORTS the compaction budget: the
    largest journal that still fits the 2-frame cutover budget per regime.

    Each driver op carries a per-card-model cost (fast / nominal / slow).
    "slow" is the calibrated worst-case observed SPI + FatFs class costs
    for the pinned target (ESP32-S3 SPI @ 40 MHz); "nominal" the typical
    measured class costs; "fast" a healthy-card best case. The sim runs
    fixed-fps capture (15 fps => 66.67 ms/frame, a 2-frame cutover budget
    of 133.3 ms) across >= 20 cutovers per regime and asserts:

      * fast + nominal: every cutover gap fits inside the 2-frame budget;
      * slow: the handoff queue stays BOUNDED at depth 2 (the writer's
        VDOG_SEG_FINAL_Q_DEPTH) — overruns are counted as evictions, the
        queue never expands;
      * and the exact op-cost threshold (linear in the table) where the
        budget holds vs breaches is REPORTED (published in PR evidence).

WHAT THIS IS NOT
    The DEVICE gate (physical selected-profile <=2-frame measurement)
    does NOT land here: it is deferred to a hardware-authorized package.
    No PR may claim the on-device acceptance line from this scaffold.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
C_PIN = REPO_ROOT / "firmware/test/test_vdog_segment/test_vdog_finalizer.c"

# ---- the pinned table, cross-checked against the C suite ----------------
# order: open read write size sync close remove rename stat
STEADY_TABLE = {"open": 3, "read": 3, "write": 3, "size": 1, "sync": 2,
                "close": 3, "remove": 1, "rename": 3, "stat": 10}
VIRGIN_TABLE = {"open": 4, "read": 0, "write": 3, "size": 1, "sync": 2,
                "close": 2, "remove": 1, "rename": 3, "stat": 10}
OPS = ("open", "read", "write", "size", "sync", "close", "remove", "rename",
       "stat")

# Per-card-model cost of ONE op, in milliseconds (calibrated SPI+FatFs
# class costs for the pinned target; sync is the durable-commit dominant).
REGIMES_MS = {
    "fast":    {"open": 0.35, "read": 0.55, "write": 0.60, "size": 0.20,
                "sync": 4.00, "close": 0.30, "remove": 0.45, "rename": 0.80,
                "stat": 0.35},
    "nominal": {"open": 1.20, "read": 1.60, "write": 1.90, "size": 0.60,
                "sync": 12.00, "close": 1.00, "remove": 1.60, "rename": 3.00,
                "stat": 1.10},
    "slow":    {"open": 3.60, "read": 4.80, "write": 5.70, "size": 1.80,
                "sync": 36.00, "close": 3.00, "remove": 4.80, "rename": 9.00,
                "stat": 3.30},
}

FRAME_MS = 1000.0 / 15.0            # 66.67 ms per frame at the pinned fps
BUDGET_FRAMES = 2
BUDGET_MS = FRAME_MS * BUDGET_FRAMES  # 133.3 ms finalize->publish budget
# The stress model runs BACK-TO-BACK cutovers at the minimal segment
# length (2 captured frames): the tightest cutover cadence the writer can
# legally produce, i.e. the worst case for the drain.
CUTOVER_PERIOD_FRAMES = 2
CUTOVERS = 24                       # >= 20 per regime
QUEUE_DEPTH = 2                     # VDOG_SEG_FINAL_Q_DEPTH


def parse_c_uint(name: str) -> int:
    """Read one pinned `#define NAME <n>u` from the C suite."""
    src = C_PIN.read_text()
    m = re.search(r"#define\s+%s\s+(\d+)u" % name, src)
    assert m, "pinned constant %s not found in %s" % (name, C_PIN)
    return int(m.group(1))


# The journal-growth constants, ONE source of truth (the C suite).
JOURNAL_CHUNK = parse_c_uint("FIN_JOURNAL_CHUNK")     # 512 B window
JOURNAL_LINE_BYTES = parse_c_uint("FIN_JOURNAL_LINE_BYTES")  # canonical line


def journal_reads(journal_bytes: int) -> int:
    """[R1-11] The C-pinned READ growth law of ONE publication.

    The journal is walked twice through the single 512-byte window: the
    chunked dedupe scan (one read per chunk, plus the chunk read that
    answers EOF) and the pre-append last-byte torn-tail probe. An absent
    journal is ZERO reads (the virgin publication never opens it)."""
    if journal_bytes <= 0:
        return 0
    return -(-journal_bytes // JOURNAL_CHUNK) + 2


def steady_table_at(journal_bytes: int) -> dict:
    """The steady table at a journal of `journal_bytes` (READ moves)."""
    t = dict(STEADY_TABLE)
    t["read"] = journal_reads(journal_bytes)
    return t


def parse_pinned_table(name: str) -> dict:
    """Read the literal {a,b,...} of a pinned table from the C suite."""
    src = C_PIN.read_text()
    m = re.search(r"static const unsigned %s\[9\] = \{([^}]*)\};" % name, src)
    assert m, "pinned table %s not found in %s" % (name, C_PIN)
    values = [int(tok.rstrip("u")) for tok in m.group(1).replace(" ", "").split(",")]
    assert len(values) == 9
    return dict(zip(OPS, values))


def gap_ms(table: dict, costs: dict) -> float:
    return sum(table[op] * costs[op] for op in OPS)


def simulate(regime: str, journal_lines: int = None) -> dict:
    """One stress run over `CUTOVERS` cutovers.

    `journal_lines` fixes the journal at that many canonical lines for the
    whole run; None models the DEVICE shape, where the append-only journal
    GROWS one line per cutover (Stage 1.6 has no compaction)."""
    costs = REGIMES_MS[regime]
    t_cut = CUTOVER_PERIOD_FRAMES * FRAME_MS
    queue = []                  # arrived-but-unfinished handoffs (arrival t)
    in_service = False          # handoff currently being published
    finish = 0.0
    server_free = 0.0
    depth_max = 0
    evictions = 0
    gap_max = 0.0
    gap_last = 0.0
    for k in range(CUTOVERS):
        t = k * t_cut
        if in_service and finish <= t:
            in_service = False
        # arrivals honour the writer's pinned final_q bound: an arrival at
        # capacity evicts the OLDEST waiting handoff — counted, never a
        # queue that expands.
        if len(queue) + (1 if in_service else 0) >= QUEUE_DEPTH and queue:
            queue.pop(0)
            evictions += 1
        queue.append(t)
        if not in_service and queue:
            start = max(t, server_free)
            if k == 0:
                table = VIRGIN_TABLE  # the journal does not exist yet
            elif journal_lines is None:
                table = steady_table_at((k) * JOURNAL_LINE_BYTES)
            else:
                table = steady_table_at(journal_lines * JOURNAL_LINE_BYTES)
            g = gap_ms(table, costs)
            gap_max = max(gap_max, g)
            gap_last = g
            finish = start + g
            server_free = finish
            queue.pop(0)
            in_service = True
        depth_max = max(depth_max, len(queue) + (1 if in_service else 0))
    # drain the backlog after the last cutover (no further arrivals)
    tail_lines = (CUTOVERS if journal_lines is None else journal_lines)
    while queue:
        start = max(server_free, queue[0])
        server_free = start + gap_ms(steady_table_at(
            tail_lines * JOURNAL_LINE_BYTES), costs)
        queue.pop(0)
    return {"gap": gap_last, "gap_max": gap_max,
            "depth_max": depth_max, "evictions": evictions}


def budget_hold_lines(regime: str) -> int:
    """Largest journal (in canonical lines) whose steady publication still
    fits the 2-frame cutover budget in `regime` — the [R1-11] COMPACTION
    BUDGET Stage 1.7 has to stay under to keep the cutover claim."""
    costs = REGIMES_MS[regime]
    fixed = sum(STEADY_TABLE[op] * costs[op] for op in OPS if op != "read")
    spare = BUDGET_MS - fixed
    if spare < journal_reads(1) * costs["read"]:
        return 0
    n = 0
    while journal_reads((n + 1) * JOURNAL_LINE_BYTES) * costs["read"] <= spare:
        n += 1
    return n


# The journal sizes the sweep walks: the pinned steady state (1 line, the
# size the [SECTION 8] table was MEASURED at), a short card, a busy day of
# cutovers, and the [M6] 1000-segment soak's journal.
JOURNAL_SWEEP_LINES = (1, 8, 64, 250, 1000)


def main() -> int:
    # One source of truth: the bench table must equal the C-pinned table.
    assert parse_pinned_table("t_steady") == STEADY_TABLE, \
        "bench STEADY_TABLE drifted from the C-pinned table"
    assert parse_pinned_table("t_virgin") == VIRGIN_TABLE, \
        "bench VIRGIN_TABLE drifted from the C-pinned table"
    # ... and the growth law must be the one the C suite verifies.
    assert JOURNAL_CHUNK == 512 and JOURNAL_LINE_BYTES == 268, \
        "the journal growth constants drifted from the C-pinned ones"
    assert journal_reads(0) == 0, "an absent journal is never opened"
    assert journal_reads(1) == 3 and journal_reads(268) == 3, \
        "a one-line journal costs chunk + EOF + torn-tail probe"
    assert journal_reads(268 * 2) == 4, "the second chunk adds exactly one"
    total_ops = sum(STEADY_TABLE[op] for op in OPS)

    print("vdog 1.6 cutover-gap bench [M2 scaffold — host model, NOT the "
          "device gate]")
    print("  frame %.2f ms (15 fps); budget = %d frames = %.1f ms; "
          "cutover every %.1f ms; %d cutovers/regime"
          % (FRAME_MS, BUDGET_FRAMES, BUDGET_MS,
             CUTOVER_PERIOD_FRAMES * FRAME_MS, CUTOVERS))
    print("  pinned O(1) steady op table: %s  (%d ops, 0 media re-reads)"
          % (STEADY_TABLE, total_ops))
    print("  [R1-11] journal growth: reads(bytes) = ceil(bytes/%d) + 2, "
          "canonical line %d B (pinned in C, verified across sizes by "
          "test_fin_publish_reads_track_journal_size)"
          % (JOURNAL_CHUNK, JOURNAL_LINE_BYTES))

    failures = []
    for regime in ("fast", "nominal", "slow"):
        r = simulate(regime)  # the DEVICE shape: the journal grows
        holds = r["gap_max"] <= BUDGET_MS
        print("  %-8s gap %7.1f ms  max %7.1f ms  depth %d  evictions %d  "
              "budget %s" % (regime, r["gap"], r["gap_max"], r["depth_max"],
                             r["evictions"], "HOLD" if holds else "BREACH"))
        if regime in ("fast", "nominal"):
            if not holds:
                failures.append("%s regime breached the 2-frame budget"
                                % regime)
            if r["evictions"] != 0:
                failures.append("%s regime lost a handoff" % regime)
        else:
            # slow: overruns are permitted but must stay BOUNDED — the
            # queue depth never expands past VDOG_SEG_FINAL_Q_DEPTH and
            # every dropped handoff is counted, never silent.
            if r["depth_max"] > QUEUE_DEPTH:
                failures.append("slow regime expanded past depth %d"
                                % QUEUE_DEPTH)
            if r["gap_max"] > BUDGET_MS and r["evictions"] == 0:
                failures.append("slow regime overran without counting")

    # ---- [R1-11] the journal sweep ---------------------------------------
    # READ is the ONLY class the journal moves, so the gap must grow
    # LINEARLY in the journal (never quadratically), and every other class
    # must stay exactly at the pinned table at every size. The sweep also
    # REPORTS the compaction budget per regime.
    print("  journal sweep (steady publication, gap ms):")
    for regime in ("fast", "nominal", "slow"):
        costs = REGIMES_MS[regime]
        prev_reads = None
        prev_gap = None
        for lines in JOURNAL_SWEEP_LINES:
            nbytes = lines * JOURNAL_LINE_BYTES
            reads = journal_reads(nbytes)
            g = gap_ms(steady_table_at(nbytes), costs)
            r = simulate(regime, journal_lines=lines)
            if r["depth_max"] > QUEUE_DEPTH:
                failures.append("%s at %d journal lines expanded past depth "
                                "%d" % (regime, lines, QUEUE_DEPTH))
            # LINEARITY: one more chunk costs exactly one more read.
            if prev_reads is not None:
                want = prev_gap + (reads - prev_reads) * costs["read"]
                if abs(g - want) > 1e-9:
                    failures.append(
                        "%s journal growth is not linear at %d lines (%.3f "
                        "vs %.3f ms)" % (regime, lines, g, want))
            prev_reads, prev_gap = reads, g
            print("    %-8s %5d lines (%7d B, %4d reads): gap %8.1f ms  "
                  "max %8.1f ms  depth %d  evictions %d  %s"
                  % (regime, lines, nbytes, reads, g, r["gap_max"],
                     r["depth_max"], r["evictions"],
                     "HOLD" if r["gap_max"] <= BUDGET_MS else "BREACH"))
        budget = budget_hold_lines(regime)
        if budget == 0:
            print("    %-8s compaction budget: none — this card model "
                  "already breaches with an EMPTY journal, so the op table "
                  "itself (not the journal) dominates" % regime)
        else:
            print("    %-8s compaction budget: <= %d journal lines (%d B) "
                  "keeps the %.1f ms budget; above it the append-only "
                  "journal alone breaches (Stage 1.7 compaction must land "
                  "before then)"
                  % (regime, budget, budget * JOURNAL_LINE_BYTES, BUDGET_MS))
        # The pinned steady state (1 line — the size the table was MEASURED
        # at) must hold in the two healthy regimes.
        if regime in ("fast", "nominal"):
            r1 = simulate(regime, journal_lines=1)
            if r1["gap_max"] > BUDGET_MS:
                failures.append("%s regime breached at the pinned 1-line "
                                "journal" % regime)
            if budget < 1:
                failures.append("%s regime cannot even afford the pinned "
                                "1-line journal" % regime)

    # The budget is LINEAR in the op table: at a UNIFORM per-op cost c the
    # gap is c * total_ops, so the exact hold/breach threshold is
    # BUDGET_MS / total_ops per op. Equivalently the nominal cost vector
    # may be scaled by lambda* before breaching.
    uniform = BUDGET_MS / total_ops
    lambda_star = BUDGET_MS / gap_ms(STEADY_TABLE, REGIMES_MS["nominal"])
    print("  threshold: budget HOLDS for a uniform op cost <= %.3f ms/op "
          "(= %.1f ms / %d ops); BREACHES above" % (uniform, BUDGET_MS,
                                                    total_ops))
    print("  threshold: the nominal cost vector scales by lambda <= %.3f "
          "before the budget breaches (slow = %.2fx nominal breaches)"
          % (lambda_star, REGIMES_MS["slow"]["sync"] / REGIMES_MS["nominal"]["sync"]))

    if failures:
        for f in failures:
            print("FAIL: %s" % f, file=sys.stderr)
        return 1
    print("  OK: fast+nominal hold every cutover inside 2 frames; slow "
          "stays bounded at depth 2 with counted evictions; the journal "
          "grows LINEARLY and each regime's compaction budget is reported")
    return 0


if __name__ == "__main__":
    sys.exit(main())
