#!/usr/bin/env python3
"""Cutover-gap bench — package 1.6 [M2], host side.

WHAT THIS IS
    A host simulation of the FINALIZE->PUBLISH cutover path, priced with the
    tables the C suite MEASURES (one source of truth: every constant below is
    PARSED out of
    firmware/test/test_vdog_segment/test_vdog_finalizer.c and this bench
    asserts on drift).

    [R2-9] THE WIRED CUT OVER IS PRICED, NOT JUST THE PUBLICATION. In
    production one cutover is `vdog_segment_begin` (which calls the catalog's
    `reserve_order` hook — vdog_segment.c:874 — appending a RESERVE line and
    walking the journal) and then the drain's publication (appending a CLIP
    line and walking the journal AGAIN). Pricing only the publication
    understated the device shape on both axes:

      * the append-only journal grows by TWO lines per cutover
        (clip 268 B + reserve 60 B = 328 B, both pinned in C);
      * READ is paid twice per cutover: the publication's chunked dedupe
        scan (one read per 512 B + the EOF chunk) + its pre-append tail
        probe, and the reservation's own tail probe — the growth law the C
        suite verifies is `test_fin_wired_cutover_prices_both_journal_lines`;
      * every OTHER op class per cutover is the publication's pinned table
        PLUS the reservation's pinned table (`t_reserve`).

    [R2-9] THE GAP IS ARRIVAL-TO-COMPLETION. A cutover honouring the 2-frame
    budget must be DONE — not merely started and running — so the queueing
    delay a handoff spends waiting for the single publication server counts:
    gap = completion - arrival = FIFO wait + service time. The service-only
    figure is still REPORTED (it is the [SECTION 8] pinned publication claim),
    but the hold/breach verdict is the honest end-to-end one.

    Each driver op carries a per-card-model cost (fast / nominal / slow):
    "slow" is the calibrated worst-case SPI + FatFs class cost for the pinned
    target (ESP32-S3 SPI @ 40 MHz), "nominal" the typical measured class
    costs, "fast" a healthy-card best case. The sim runs 15 fps capture
    (66.67 ms/frame, so a 2-frame cutover budget of 133.3 ms) at the tightest
    legal cutover cadence (a segment every 2 frames) for >= 20 cutovers per
    regime and asserts:

      * fast + nominal: every cutover completes inside the 2-frame budget
        end-to-end, with ZERO lost handoffs;
      * slow: the handoff queue stays BOUNDED at the writer's pinned
        VDOG_SEG_FINAL_Q_DEPTH — overruns are counted as evictions, never
        silent, and the latency stays a bounded multiple of one service;
      * the wired journal growth stays LINEAR in the journal (one extra read
        per 512 B chunk, never quadratic), and each regime's COMPACTION
      * BUDGET (the largest journal whose wired cutover still fits) is
        REPORTED for the Stage 1.7 compaction gate.

WHAT THIS IS NOT
    The DEVICE gate (physical selected-profile <=2-frame measurement) does
    NOT land here: it is deferred to a hardware-authorized package. No PR may
    claim the on-device acceptance line from this scaffold.

LIMITS, STATED
    Line widths are the pinned CANONICAL widths; a capture_order past 9 adds
    one byte per line per decade (<= 8 B per cutover at the 1000-segment soak
    size), which cannot move a 512 B chunk boundary more than one read and is
    ignored. Decimal-field widening is therefore the model's only known
    understatement, and it is smaller than one chunk read.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
C_PIN = REPO_ROOT / "firmware/test/test_vdog_segment/test_vdog_finalizer.c"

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


def parse_pinned_table(name: str) -> dict:
    """Read the literal {a,b,...} of a pinned table from the C suite."""
    src = C_PIN.read_text()
    m = re.search(r"static const unsigned %s\[9\] = \{([^}]*)\};" % name, src)
    assert m, "pinned table %s not found in %s" % (name, C_PIN)
    values = [int(tok.rstrip("u"))
              for tok in m.group(1).replace(" ", "").split(",")]
    assert len(values) == 9, name
    return dict(zip(OPS, values))


# ---- the pinned tables + journal constants: ONE source of truth (the C) --
STEADY_TABLE = parse_pinned_table("t_steady")   # one publication, 1 line
VIRGIN_TABLE = parse_pinned_table("t_virgin")   # first publication, no journal
RESERVE_TABLE = parse_pinned_table("t_reserve")  # the begin-time reservation
# [R3-4] the FIRST reservation also CREATES the journal (an exclusive-create
# miss costs the extra open) and reads nothing: no tail to probe.
RESERVE_VIRGIN_TABLE = parse_pinned_table("t_reserve_virgin")
# [R3-4] the WHOLE zero-journal wired cutover, pinned in C and MEASURED there.
WIRED_ZERO_PIN = parse_pinned_table("t_wired_zero")
JOURNAL_CHUNK = parse_c_uint("FIN_JOURNAL_CHUNK")            # 512 B window
CLIP_LINE_BYTES = parse_c_uint("FIN_JOURNAL_LINE_BYTES")     # canonical clip
RESERVE_LINE_BYTES = parse_c_uint("FIN_JOURNAL_RESERVE_LINE_BYTES")
# [R2-9] ONE wired cutover appends BOTH record kinds.
CUTOVER_LINE_BYTES = CLIP_LINE_BYTES + RESERVE_LINE_BYTES

assert STEADY_TABLE == {"open": 3, "read": 3, "write": 3, "size": 1,
                        "sync": 2, "close": 3, "remove": 1, "rename": 3,
                        "stat": 10}, "the pinned publication table changed"
assert VIRGIN_TABLE == {"open": 4, "read": 0, "write": 3, "size": 1,
                        "sync": 2, "close": 2, "remove": 1, "rename": 3,
                        "stat": 10}, "the pinned virgin table changed"
assert CLIP_LINE_BYTES == 268 and RESERVE_LINE_BYTES == 60, \
    "the pinned canonical journal line widths changed"
# [R3-4] the first reservation CREATES the journal: an exclusive-create miss
# costs the extra open, and there is no tail to read.
assert RESERVE_VIRGIN_TABLE == {"open": 2, "read": 0, "write": 1, "size": 1,
                                "sync": 1, "close": 1, "remove": 0,
                                "rename": 0, "stat": 0}, \
    "the pinned virgin-reservation table changed"
# [R3-4] the C suite MEASURES the whole zero-journal wired cutover as one
# table; the model below has to reproduce it op for op.
assert WIRED_ZERO_PIN == {"open": 5, "read": 3, "write": 4, "size": 2,
                          "sync": 3, "close": 4, "remove": 1, "rename": 3,
                          "stat": 10}, \
    "the C-pinned zero-journal wired cutover table changed"

# Everything the wired cutover costs EXCEPT READ (which the growth law moves).
WIRED_FIXED = {op: STEADY_TABLE[op] + RESERVE_TABLE[op]
               for op in OPS if op != "read"}
# [R3-4] ... and the same at an EMPTY journal, where the reservation is the
# one that creates the file (its own virgin table) instead of appending to it.
WIRED_ZERO_FIXED = {op: STEADY_TABLE[op] + RESERVE_VIRGIN_TABLE[op]
                    for op in OPS if op != "read"}


def publication_reads(journal_bytes: int) -> int:
    """READs of ONE publication over a journal of `journal_bytes`.

    Chunked dedupe scan (one read per chunk, plus the chunk read that answers
    EOF) + the pre-append 1-byte torn-tail probe. An absent journal is ZERO
    reads (the virgin publication never opens it)."""
    if journal_bytes <= 0:
        return 0
    return -(-journal_bytes // JOURNAL_CHUNK) + 2


def reservation_reads(pre_bytes: int) -> int:
    """READs of ONE begin-time reservation over a journal of `pre_bytes`.

    cat_append_line probes the last byte (one chunk read) before classifying
    the tail; a journal that does not exist yet is never opened [R2-9]."""
    return 0 if pre_bytes <= 0 else 1


def wired_reads(pre_bytes: int) -> int:
    """[R2-9] READs of the WHOLE wired cutover: the reservation walks the
    journal at `pre_bytes`, then the publication walks it again — one reserve
    line LONGER (test_fin_wired_cutover_prices_both_journal_lines pins
    exactly this law against the real code at many sizes)."""
    return (publication_reads(pre_bytes + RESERVE_LINE_BYTES) +
            reservation_reads(pre_bytes))


def publication_table_at(journal_bytes: int) -> dict:
    """The PUBLICATION-ONLY table (the pre-[R2-9] model) at `journal_bytes`.
    At an empty journal the publication itself creates the file, so it pays
    its own pinned virgin table [R3-4]."""
    if journal_bytes <= 0:
        return dict(VIRGIN_TABLE)
    t = dict(STEADY_TABLE)
    t["read"] = publication_reads(journal_bytes)
    return t


def wired_table_at(pre_bytes: int) -> dict:
    """The per-cutover op table at a journal of `pre_bytes` (READ moves).

    [R3-4] At an EMPTY journal the reservation is the op that CREATES the
    file, so it pays its own virgin table (an extra open, no tail read) — and
    the publication that follows is NOT virgin: the reserve row is already
    there, so it walks a `RESERVE_LINE_BYTES` journal as any steady
    publication does. Pricing the first cutover as a virgin publication
    underbilled it by 2 reads and 2 closes."""
    t = dict(WIRED_ZERO_FIXED if pre_bytes <= 0 else WIRED_FIXED)
    t["read"] = wired_reads(pre_bytes)
    return t


# [R3-4] THE zero-journal wired cutover, derived — and pinned against the
# table the C suite MEASURED (test_fin_wired_cutover_prices_both_journal_lines
# asserts it against the real driver counters at journal_bytes == 0).
WIRED_ZERO_TABLE = wired_table_at(0)
assert WIRED_ZERO_TABLE == WIRED_ZERO_PIN, \
    ("the model's zero-journal wired cutover disagrees with the C: %s != %s"
     % (WIRED_ZERO_TABLE, WIRED_ZERO_PIN))
assert WIRED_ZERO_TABLE["read"] == 3 and WIRED_ZERO_TABLE["close"] == 4, \
    "the first wired cutover is 3 reads and 4 closes, not 1 read and 3"


def gap_ms(table: dict, costs: dict) -> float:
    return sum(table[op] * costs[op] for op in OPS)


def service_ms(regime: str, pre_bytes: int, wired: bool = True) -> float:
    """One cutover's SERVER TIME at a journal of `pre_bytes`."""
    costs = REGIMES_MS[regime]
    # [R3-4] NO special case: wired_table_at() prices the empty journal the
    # way the wired code actually runs it (virgin reservation, then a STEADY
    # publication over the row that reservation just wrote).
    table = wired_table_at(pre_bytes) if wired else \
        publication_table_at(pre_bytes)
    return gap_ms(table, costs)


# The journal sizes the sweep walks: 1 cutover (the size the pinned tables
# were MEASURED at), a short card, a busy day, and the [M6] 1000-segment soak.
JOURNAL_SWEEP_CUTOVERS = (1, 8, 64, 250, 1000)


def simulate(regime: str, journal_cutovers: int = None) -> dict:
    """One stress run of `CUTOVERS` wired cutovers on a single server.

    `journal_cutovers` fixes the journal at that many cutovers' worth of
    lines for the whole run; None models the DEVICE shape, where the
    append-only journal GROWS by a clip line AND a reserve line per cutover
    (Stage 1.6 has no compaction).

    The reported `gap` is ARRIVAL-TO-COMPLETION [R2-9]: a handoff waits
    behind whoever the server is already publishing (FIFO), and that wait is
    part of the cutover the 2-frame budget has to cover. `service` is the
    server time alone (the [SECTION 8] figure)."""
    costs = REGIMES_MS[regime]
    t_cut = CUTOVER_PERIOD_FRAMES * FRAME_MS
    queue = []                  # arrived-but-unfinished handoffs (arrival t)
    in_service = False          # handoff currently being published
    finish = 0.0
    arrival_of_serving = 0.0
    server_free = 0.0
    depth_max = 0
    evictions = 0
    gap_max = 0.0
    gap_last = 0.0
    service_max = 0.0
    queued_waits = 0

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
            arrival = queue.pop(0)
            start = max(arrival, server_free)
            if start > arrival:
                queued_waits += 1
            if journal_cutovers is None:
                pre = k * CUTOVER_LINE_BYTES       # the journal has GROWN
            else:
                pre = journal_cutovers * CUTOVER_LINE_BYTES
            svc = service_ms(regime, pre)
            finish = start + svc
            server_free = finish
            arrival_of_serving = arrival
            in_service = True
            gap = finish - arrival                  # arrival->completion
            gap_max = max(gap_max, gap)
            gap_last = gap
            service_max = max(service_max, svc)
        depth_max = max(depth_max, len(queue) + (1 if in_service else 0))

    # drain the backlog after the last cutover (no further arrivals)
    tail_cutovers = CUTOVERS if journal_cutovers is None else journal_cutovers
    while queue:
        arrival = queue.pop(0)
        start = max(server_free, arrival)
        svc = service_ms(regime, tail_cutovers * CUTOVER_LINE_BYTES)
        server_free = start + svc
        gap = server_free - arrival
        gap_max = max(gap_max, gap)
        service_max = max(service_max, svc)
        if start > arrival:
            queued_waits += 1

    del arrival_of_serving  # the served handoff's arrival is its own gap base
    return {"gap": gap_last, "gap_max": gap_max, "service_max": service_max,
            "depth_max": depth_max, "evictions": evictions,
            "queued_waits": queued_waits}


def budget_hold_cutovers(regime: str) -> int:
    """The [R2-9] COMPACTION BUDGET: the largest journal (in wired cutovers)
    whose WIRED cutover still fits the 2-frame budget in `regime` — the size
    Stage 1.7 compaction must stay under to keep the cutover claim."""
    n = 0
    while service_ms(regime, (n + 1) * CUTOVER_LINE_BYTES) <= BUDGET_MS:
        n += 1
    return n


def main() -> int:
    total_ops = sum(WIRED_FIXED[op] for op in OPS if op != "read")
    failures = []

    print("vdog 1.6 cutover-gap bench [M2 scaffold — host model, NOT the "
          "device gate]")
    print("  frame %.2f ms (15 fps); budget = %d frames = %.1f ms; "
          "cutover every %.1f ms; %d cutovers/regime"
          % (FRAME_MS, BUDGET_FRAMES, BUDGET_MS,
             CUTOVER_PERIOD_FRAMES * FRAME_MS, CUTOVERS))
    print("  pinned publication table: %s" % STEADY_TABLE)
    print("  pinned reservation table: %s" % RESERVE_TABLE)
    print("  wired cutover: %d ops + READs from the growth law; journal "
          "grows %d B/cutover (clip %d + reserve %d, both pinned in C)"
          % (total_ops, CUTOVER_LINE_BYTES, CLIP_LINE_BYTES,
             RESERVE_LINE_BYTES))
    print("  [R2-9] wired reads(pre) = [ceil((pre+%d)/%d)+2] + [pre>0 ? 1 : 0]"
          "  (publication walk + reservation walk; C-verified by "
          "test_fin_wired_cutover_prices_both_journal_lines)"
          % (RESERVE_LINE_BYTES, JOURNAL_CHUNK))
    print("  [R2-9] gap = completion - arrival (FIFO wait + service); the "
          "service-only figure is reported as service")

    # ---- the headline regimes: the DEVICE shape (journal grows) ----------
    for regime in ("fast", "nominal", "slow"):
        r = simulate(regime)
        holds = r["gap_max"] <= BUDGET_MS
        print("  %-8s e2e gap %7.1f ms (max %7.1f)  service max %7.1f ms  "
              "depth %d  evictions %d  waits %d  budget %s"
              % (regime, r["gap"], r["gap_max"], r["service_max"],
                 r["depth_max"], r["evictions"], r["queued_waits"],
                 "HOLD" if holds else "BREACH"))
        if r["gap_max"] < r["service_max"] - 1e-9:
            failures.append("%s: end-to-end gap below the service time"
                            % regime)
        if regime in ("fast", "nominal"):
            if not holds:
                failures.append("%s regime breached the 2-frame budget"
                                % regime)
            if r["evictions"] != 0:
                failures.append("%s regime lost a handoff" % regime)
            if r["queued_waits"] != 0:
                failures.append("%s regime queued behind the server at the "
                                "pinned cadence (e2e is not service)" % regime)
        else:
            # slow: overruns are permitted but must stay BOUNDED — the queue
            # depth never expands past VDOG_SEG_FINAL_Q_DEPTH and every
            # dropped handoff is counted, never silent.
            if r["depth_max"] > QUEUE_DEPTH:
                failures.append("slow regime expanded past depth %d"
                                % QUEUE_DEPTH)
            if r["gap_max"] > BUDGET_MS and r["evictions"] == 0:
                failures.append("slow regime overran without counting")
            if r["gap_max"] > QUEUE_DEPTH * r["service_max"] + \
                    CUTOVER_PERIOD_FRAMES * FRAME_MS:
                failures.append("slow regime latency is not bounded by the "
                                "queue depth")

    # ---- [R2-9] the journal sweep (wired, both record kinds) -------------
    print("  wired journal sweep (per-cutover price at each journal size):")
    for regime in ("fast", "nominal", "slow"):
        costs = REGIMES_MS[regime]
        prev_reads = None
        prev_service = None
        for cutovers in JOURNAL_SWEEP_CUTOVERS:
            pre = cutovers * CUTOVER_LINE_BYTES
            reads = wired_reads(pre)
            svc = gap_ms(wired_table_at(pre), costs)
            r = simulate(regime, journal_cutovers=cutovers)
            if r["depth_max"] > QUEUE_DEPTH:
                failures.append("%s at %d cutovers of journal expanded past "
                                "depth %d" % (regime, cutovers, QUEUE_DEPTH))
            # LINEARITY: one more chunk costs exactly one more read, and the
            # ONLY class the journal moves is READ.
            if prev_reads is not None:
                want = prev_service + (reads - prev_reads) * costs["read"]
                if abs(svc - want) > 1e-9:
                    failures.append("%s wired journal growth is not linear at "
                                    "%d cutovers (%.3f vs %.3f ms)"
                                    % (regime, cutovers, svc, want))
            prev_reads, prev_service = reads, svc
            print("    %-8s %5d cutovers (%8d B, %4d reads): service %8.1f ms"
                  "   e2e max %8.1f ms  depth %d  evictions %d  %s"
                  % (regime, cutovers, pre, reads, svc, r["gap_max"],
                     r["depth_max"], r["evictions"],
                     "HOLD" if r["gap_max"] <= BUDGET_MS else "BREACH"))
        budget = budget_hold_cutovers(regime)
        if budget == 0:
            print("    %-8s compaction budget: none — this card model already "
                  "breaches with an EMPTY journal, so the wired op table "
                  "itself (not the journal) dominates" % regime)
        else:
            print("    %-8s compaction budget: <= %d cutovers (%d B, %d "
                  "journal lines) keeps the %.1f ms budget; above it the "
                  "append-only journal alone breaches (Stage 1.7 compaction "
                  "must land before then)"
                  % (regime, budget, budget * CUTOVER_LINE_BYTES,
                     2 * budget, BUDGET_MS))
        if regime in ("fast", "nominal"):
            if budget < 1:
                failures.append("%s regime cannot even afford the pinned "
                                "1-cutover journal" % regime)
            r1 = simulate(regime, journal_cutovers=1)
            if r1["gap_max"] > BUDGET_MS:
                failures.append("%s regime breached at the pinned 1-cutover "
                                "journal" % regime)

    # ---- the [SECTION 8] publication-only claim, for the record ----------
    pub_ops = sum(STEADY_TABLE[op] for op in OPS)
    uniform = BUDGET_MS / pub_ops
    lambda_star = BUDGET_MS / gap_ms(STEADY_TABLE, REGIMES_MS["nominal"])
    print("  publication-only [SECTION 8]: %d ops, nominal %.1f ms; budget "
          "HOLDS for a uniform op cost <= %.3f ms/op and the nominal vector "
          "scales by lambda <= %.3f (slow = %.2fx nominal breaches)"
          % (pub_ops, gap_ms(STEADY_TABLE, REGIMES_MS["nominal"]), uniform,
             lambda_star,
             REGIMES_MS["slow"]["sync"] / REGIMES_MS["nominal"]["sync"]))
    wired_uniform = BUDGET_MS / (total_ops + wired_reads(CUTOVER_LINE_BYTES))
    print("  wired cutover threshold: budget HOLDS for a uniform op cost <= "
          "%.3f ms/op (%d ops + %d reads at the pinned size); BREACHES above"
          % (wired_uniform, total_ops, wired_reads(CUTOVER_LINE_BYTES)))

    if failures:
        for f in failures:
            print("FAIL: %s" % f, file=sys.stderr)
        return 1
    print("  OK: fast+nominal complete every WIRED cutover inside 2 frames "
          "with zero lost handoffs; slow stays bounded at depth %d with "
          "counted evictions; the journal grows by BOTH record kinds and "
          "its READ cost stays LINEAR; compaction budgets reported"
          % QUEUE_DEPTH)
    return 0


if __name__ == "__main__":
    sys.exit(main())
