#!/usr/bin/env python3
"""Sim vs real: one live window's replay against its record, the deviation in one line.

The L2 queue model is calibrated by the gap between what it replayed and what actually traded: the same day, the same
profile, and the record's own measured latency -- then the difference in fill rate and net is the model's error, not the
venue's. `okx_maker_baseline.py` writes the replay's row; this reads it beside the order record and the window ledger and
prints one line:

    UP-USDT-SWAP 2026-12-01 fill_rate sim=0.31 live=0.28 d=+0.03  net_usd sim=-1.20 live=-0.90 d=-0.30  latency=104.0ms

`latency` is the record's own p50 round trip on the `local_us` clock, which is what the replay must be started with
(`--latency-us=<rtt_p50>`) -- the rule that a replay reproduces one live window, latencies from the record's own rows. A
record whose round trip is not measurable (the first reports predate their submissions) prints `latency=unmeasured`, and
the sim/live fill rates are then not comparable by latency.

    python3 tools/study/sim_vs_real.py --record out/runtime/record-1-20261201.csv \
        --ledger out/runtime/window_ledger-1.csv --baseline out/d3-up-28d.csv \
        --day 2026-12-01 --symbol UP-USDT-SWAP
    python3 tools/study/sim_vs_real.py --self-test
"""
import argparse
import csv
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "live"))
sys.path.insert(0, str(ROOT / "tools" / "ops"))
import record_stats  # noqa: E402  (the record's own reader and classifier, one implementation)
import closeout_check as cc  # noqa: E402  (the ledger's reader, one definition of a window's numbers)


def live_facts(record, ledger, day):
    """The live window's own numbers: the record's fills/submits/rate and round trip, and the ledger's net."""
    st = record_stats.stats(record_stats.load(record))
    row, _matched = cc.ledger_row(ledger, day)
    return {"fills": st["fills"], "submits": st["submits"], "fill_rate": st["fill_rate"],
            "rtt_p50": st["rtt_p50"], "rtt_clock": st["rtt_clock"], "rtt_note": st["rtt_note"],
            "net_pnl": cc.number(row.get("net_pnl_usd"))}


def sim_facts(baseline, day, model="prorata"):
    """The replay's row for one day and queue model, by the columns the baseline's own COLUMNS names.

    The fill rate is `fills / submitted` (order count), the same metric the live side reads from the record
    (`record_stats.py`'s `len(fills) / len(submits)`). The baseline's own `fill_rate` column is a *quantity* ratio
    (`trade_report_quantity / submitted_quantity`), so reading it here compared orders against quantity and over-stated
    the sim-vs-real gap ~2x (measured 2026-12-03: 0.022 quantity vs 0.060 orders read as a 2.7x under-fill that was
    really ~1.35x)."""
    with open(baseline, newline="", encoding="utf-8") as handle:
        rows = [r for r in csv.DictReader(handle) if r.get("day") == day and r.get("model") == model]
    if not rows:
        raise SystemExit(f"sim_vs_real: no {day}/{model} row in {baseline}")
    row = rows[-1]
    submitted = int(row["submitted"])
    return {"fills": int(row["fills"]), "submitted": submitted,
            "fill_rate": (int(row["fills"]) / submitted if submitted else 0.0),
            "net_usd": cc.number(row.get("net_usd"))}


def gaps(sim, live):
    """The two gaps that are the model's error: fill rate and net. `None` when a side is unmeasurable.

    Rounded to the display's own precision, so a gap of 0.019999999999999962 is 0.02 -- the ratios they subtract carry
    four significant figures, and the tail is float noise.
    """
    fr = round(sim["fill_rate"] - live["fill_rate"], 4) if (sim["fill_rate"] is not None
                                                            and live["fill_rate"] is not None) else None
    net = round(sim["net_usd"] - live["net_pnl"], 2) if (sim["net_usd"] is not None
                                                         and live["net_pnl"] is not None) else None
    return {"fill_rate": fr, "net": net}


def one_line(symbol, day, sim, live):
    """One `symbol day fill_rate ... net_usd ... latency=...` line, the deviations signed."""
    g = gaps(sim, live)
    fr = f"fill_rate sim={sim['fill_rate']:.3f} live={live['fill_rate']:.3f} d={g['fill_rate']:+.3f}" \
        if g["fill_rate"] is not None else "fill_rate unmeasured"
    net = f"net_usd sim={sim['net_usd']:.2f} live={live['net_pnl']:.2f} d={g['net']:+.2f}" \
        if g["net"] is not None else "net_usd unmeasured"
    latency = (f"latency={live['rtt_p50'] / 1000.0:.1f}ms ({live['rtt_clock']})"
               if live["rtt_p50"] is not None else f"latency=unmeasured ({live['rtt_note']})")
    return f"{symbol} {day} {fr}  {net}  {latency}"


def self_test():
    """The gap is the sim minus the live, signed; an unmeasurable side is not a zero; the line carries the latency."""
    sim = {"fills": 30, "submitted": 100, "fill_rate": 0.30, "net_usd": -1.20}
    live = {"fills": 28, "submits": 100, "fill_rate": 0.28, "net_pnl": -0.90, "rtt_p50": 104000, "rtt_clock": "local_us"}
    assert gaps(sim, live) == {"fill_rate": 0.02, "net": -0.30}, gaps(sim, live)
    line = one_line("UP-USDT-SWAP", "2026-12-01", sim, live)
    assert "fill_rate sim=0.300 live=0.280 d=+0.020" in line, line
    assert "net_usd sim=-1.20 live=-0.90 d=-0.30" in line, line
    assert "latency=104.0ms (local_us)" in line, line
    # A hole on either side is unmeasured, never a zero gap.
    assert gaps({**sim, "fill_rate": None}, live)["fill_rate"] is None
    assert gaps(sim, {**live, "net_pnl": None})["net"] is None
    # sim_facts reads the order-count fill rate (fills/submitted), not the baseline's quantity column.
    with tempfile.TemporaryDirectory() as room:
        p = Path(room) / "b.csv"
        p.write_text("day,model,fills,submitted,fill_rate,net_usd\n2026-12-01,prorata,30,100,0.0225,0.70\n")
        facts = sim_facts(str(p), "2026-12-01")
        assert facts["fill_rate"] == 0.30 and facts["fills"] == 30, facts
    print("sim_vs_real self-test OK (the gap is signed sim-minus-live, a hole is unmeasured, and the line names the latency)")
    return 0


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--record", default="", help="the window's order record (record*.csv)")
    parser.add_argument("--ledger", default="", help="the window series CSV (window_ledger*.csv)")
    parser.add_argument("--baseline", default="", help="the replay's CSV (okx_maker_baseline.py --out)")
    parser.add_argument("--day", default="", help="the window's start date, YYYY-MM-DD (UTC)")
    parser.add_argument("--symbol", default="UP-USDT-SWAP", help="the instrument, for the line's prefix")
    parser.add_argument("--model", default="prorata", help="the queue model whose row is the sim (prorata|conservative)")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    if not args.record or not args.ledger or not args.baseline or not args.day:
        parser.error("--record, --ledger, --baseline and --day are required (or --self-test)")
    live = live_facts(args.record, args.ledger, args.day)
    sim = sim_facts(args.baseline, args.day, args.model)
    print(one_line(args.symbol, args.day, sim, live))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
