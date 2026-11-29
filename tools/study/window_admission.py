#!/usr/bin/env python3
"""Adjudicate a candidate window against the registered red lines, with the baseline beside it.

The 2026-11-29 batch registered six clauses before a row existed (`docs/ROADMAP.md`, "The 24-hour atom scan and the
variable-length windows"), and a conclusion read off a table by eye is a conclusion that depends on who read it. This
tool is those clauses as code: it reads two sweep CSVs -- the baseline and one candidate -- and prints every clause's
number beside its limit, then `PASS` or `FAIL(reasons)`.

The clauses, exactly as registered:

    fills      the median fill count: 25 or more for a 2 h+ window, 12 or more for a 1 h atom
    thin days  days below the same floor, at most 15 percent of the measured days
    tail       the leave-one-out median (the best day removed) still positive
    spread     the best day's share of the closed total below 0.35
    ce         `CE(0.02)` above the baseline's -- the owner's risk ruler, not the mean
    positive   the share of positive days above the baseline's

The last two are the replacement rule: a window replaces or joins the live schedule only if it beats the baseline on
**both**. The first four are the admission floor: a window that fails one is not read further.

    python3 tools/study/window_admission.py \\
        --baseline out/windows/b2-1330-1530/f1_control.csv \\
        --candidate out/windows/b2-1130-1430/f1_control.csv --kind 2h

`--kind 1h` moves the fill floor for the atom scan. The arithmetic is `sweep_summary.py`'s (one median, one CE, one
leave-one-out), imported rather than re-implemented: two definitions of the same median is how two documents come to
quote different numbers for one row.
"""
import argparse
import csv
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sweep_summary  # noqa: E402  (the one definition of the median, the CE and the leave-one-out)

FLOOR = {"2h": 25, "1h": 12}
THIN_SHARE = 0.15
BEST_SHARE = 0.35


def load(path):
    """The CSV's rows, one (strategy, model) group, or a refusal naming the file."""
    with open(path, newline="", encoding="utf-8") as handle:
        rows = list(csv.DictReader(handle))
    if not rows:
        raise SystemExit(f"window_admission: {path} has a header and no rows")
    groups = {(row.get("strategy"), row.get("model")) for row in rows}
    if len(groups) != 1:
        raise SystemExit(f"window_admission: {path} holds {len(groups)} (strategy, model) groups; one file is one arm")
    return rows


def summary(path, gamma):
    """The registered numbers for one CSV: median, positive, leave-one-out, best share, CE, fills."""
    rows = load(path)
    found = sweep_summary.summarise(rows, worst_multiple=3.0, gamma=gamma)[0]
    closed = [value for value in (sweep_summary.number(row, "closed_bps") for row in rows) if value is not None]
    fills = [value for value in (sweep_summary.number(row, "fills") for row in rows) if value is not None]
    return {"path": path, "summary": found, "closed": closed, "fills": fills}


def fmt(value, digits=2, plus=False):
    if value is None:
        return "-"
    return format(value, f"{'+' if plus else ''}.{digits}f")


def adjudicate(baseline, candidate, kind, gamma=0.02):
    """The six clauses, each as (name, passed, shown), plus one line saying what was compared with what."""
    floor = FLOOR[kind]
    base, cand = summary(baseline, gamma), summary(candidate, gamma)
    bs, cs = base["summary"], cand["summary"]
    measured = cs["measured"] or 0
    base_measured = bs["measured"] or 0
    # The thin-day share's denominator is the days that reported a fill count, not the days that reported a closed P&L:
    # an atom whose window closed with no trade has a `0` in `fills` and an empty `closed_bps`, and dividing by the
    # closed count produced `126 percent` (measured 2026-11-29, the first atom adjudication).
    fill_days = len(cand["fills"])
    thin = sum(1 for value in cand["fills"] if value < floor)
    thin_share = (thin / fill_days) if fill_days else 1.0
    closed_total = sum(cand["closed"])
    positive_share = (cs["closed_positive"] / measured) if measured else 0.0
    base_positive_share = (bs["closed_positive"] / base_measured) if base_measured else 0.0
    clauses = [
        ("fills", cs["fills_median"] is not None and cs["fills_median"] >= floor,
         f"median {fmt(cs['fills_median'], 1)} >= {floor}"),
        ("thin", fill_days > 0 and thin_share <= THIN_SHARE,
         f"{thin}/{fill_days} days under the floor = {thin_share:.1%} <= {THIN_SHARE:.0%}"),
        ("tail", cs["leave_one_out_median"] is not None and cs["leave_one_out_median"] > 0,
         f"leave-one-out {fmt(cs['leave_one_out_median'], 2, True)} > 0"),
        # A share of a total that is not positive has no meaning: PROS's baseline summed to about zero and its share
        # read `-5.697`, which the literal comparison would have passed.
        ("spread", closed_total > 0 and cs["best_share"] is not None and cs["best_share"] < BEST_SHARE,
         f"best day's share {fmt(cs['best_share'], 3)} < {BEST_SHARE}" if closed_total > 0
         else f"best day's share not defined (the closed total is {closed_total:+.2f})"),
        ("ce", cs["ce"] is not None and bs["ce"] is not None and cs["ce"] > bs["ce"],
         f"CE {fmt(cs['ce'], 2, True)} > baseline {fmt(bs['ce'], 2, True)}"),
        ("positive", positive_share > base_positive_share,
         f"{cs['closed_positive']}/{measured} = {positive_share:.1%} > baseline {base_positive_share:.1%}"),
    ]
    failed = [name for name, passed, _ in clauses if not passed]
    head = "PASS" if not failed else f"FAIL({', '.join(failed)})"
    return (not failed,
            [f"{candidate}: {head} -- " + "; ".join(f"{name}: {shown}" for name, _, shown in clauses),
             f"  baseline: median {fmt(bs['closed_median'], 2, True)} CE {fmt(bs['ce'], 2, True)} "
             f"positive {bs['closed_positive']}/{base_measured} fills {fmt(bs['fills_median'], 0)}"])


def self_test():
    """A pass, a fail on the fill floor, and a fail on the replacement rule's positive-share half."""
    header = ("day,strategy,model,fills,closed_bps,net_bps\n")

    def write(path, fills, closed):
        path.write_text(header + "".join(
            f"2026-11-{index + 1:02d},active_l2,prorata,{fill},{value},0\n"
            for index, (fill, value) in enumerate(zip(fills, closed))), encoding="utf-8")

    with tempfile.TemporaryDirectory() as scratch:
        scratch = Path(scratch)
        baseline, passing, thin, mixed, low_positive = (
            scratch / "base.csv", scratch / "pass.csv", scratch / "thin.csv", scratch / "mixed.csv",
            scratch / "lowpos.csv")
        write(baseline, [30] * 5, [10, 10, 10, 10, -5])
        write(passing, [30] * 5, [12, 13, 14, 15, 16])
        write(thin, [10] * 5, [12, 13, 14, 15, 16])
        # A median above the 1 h floor with one dead day: `fills` clears and `thin` does not.
        write(mixed, [20, 20, 20, 20, 5], [12, 13, 14, 15, 16])
        # Higher CE, one fewer positive day: the replacement rule needs both, so this must fail on `positive`.
        write(low_positive, [30] * 5, [20, 20, 20, -1, -1])
        ok, lines = adjudicate(str(baseline), str(passing), "2h")
        assert ok and "PASS" in lines[0], lines
        ok, lines = adjudicate(str(baseline), str(thin), "2h")
        assert not ok and "FAIL(fills" in lines[0] and "thin" in lines[0], lines
        ok, lines = adjudicate(str(baseline), str(low_positive), "2h")
        assert not ok and "FAIL(positive)" in lines[0], lines
        # The same mixed row clears the 1 h fill floor and still fails the thin-day clause.
        ok, lines = adjudicate(str(baseline), str(mixed), "1h")
        assert not ok and "FAIL(thin)" in lines[0], lines
        # A candidate whose closed total is not positive has no best-day share, and the clause says so instead of
        # comparing a meaningless fraction with 0.35 (PROS's baseline summed to about zero and read `-5.697`).
        losing = scratch / "losing.csv"
        write(losing, [30] * 5, [-5, -4, 2, 1, -2])
        ok, lines = adjudicate(str(baseline), str(losing), "2h")
        assert not ok and "not defined" in lines[0], lines
        # An empty file is a refusal that names it, not a row of zeros.
        (scratch / "empty.csv").write_text(header, encoding="utf-8")
        try:
            load(str(scratch / "empty.csv"))
        except SystemExit as refused:
            assert "header and no rows" in str(refused), refused
        else:
            raise AssertionError("an empty CSV was accepted")
    print("window_admission self-test OK")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--baseline", required=False, help="the CSV every candidate is compared against")
    parser.add_argument("--candidate", action="append", default=[], metavar="CSV",
                        help="a candidate CSV; repeat for a table")
    parser.add_argument("--kind", choices=sorted(FLOOR), default="2h", help="the fill floor: 2h (25) or 1h (12)")
    parser.add_argument("--gamma", type=float, default=0.02, help="the risk ruler's gamma (default 0.02)")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.baseline or not args.candidate:
        parser.error("--baseline and at least one --candidate are needed (or --self-test)")
    failed = 0
    for path in args.candidate:
        ok, lines = adjudicate(args.baseline, path, args.kind, args.gamma)
        failed += 0 if ok else 1
        for line in lines:
            print(line)
    print(f"window_admission: {len(args.candidate) - failed} pass, {failed} fail "
          f"(baseline {args.baseline}, floor {FLOOR[args.kind]} fills, gamma {args.gamma}) "
          f"[the record's clauses; a candidate measured from 2026-11-29 on is decided by significance.py]")
    return 0


if __name__ == "__main__":
    sys.exit(main())
