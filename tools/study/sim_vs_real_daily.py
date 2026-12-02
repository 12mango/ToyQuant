#!/usr/bin/env python3
"""The daily Sim-to-Real: replay one live window with the record's own latency and diff it, one command.

`sim_vs_real.py` reads a replay's row beside the record and prints the gap; this is the driver that starts the replay the
right way -- with the record's measured round trip and the live profile's strategy keys -- and then hands the two CSVs to
that reader. The profile is the seat's own (`config/profiles/*.yaml`), so the replay runs the geometry that traded, not a
re-typed copy of it, and the latency is the record's p50 round trip, so the gap is the queue model's error, not a latency
guess.

    python3 tools/study/sim_vs_real_daily.py --profile config/profiles/up_w50b_v1.yaml \
        --record out/runtime/closeout-1-2026-12-01/record.csv \
        --ledger out/runtime/closeout-1-2026-12-01/window_ledger.csv \
        --day 2026-12-01 --symbol UP-USDT-SWAP --archives <data>/v2/crypto --cuts <out>/cuts
    python3 tools/study/sim_vs_real_daily.py --dry-run --profile ... --record ... --day ...
    python3 tools/study/sim_vs_real_daily.py --self-test
"""
import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "live"))
import record_stats  # noqa: E402
import yaml  # noqa: E402


def profile_args(profile):
    """The profile's strategy keys as the baseline's flags: the geometry that traded, not a re-typed copy."""
    data = yaml.safe_load(Path(profile).read_text(encoding="utf-8", errors="replace")) or {}
    engine = data.get("engine", {}) or {}
    args = []
    if engine.get("strategy"):
        args.append(f"--strategy={engine['strategy']}")
    if engine.get("base_spread_ticks") is not None:
        args.append(f"--base-spread-grid={engine['base_spread_ticks']:g}")
    if engine.get("refresh_price_ticks") is not None:
        args.append(f"--refresh-grid={engine['refresh_price_ticks']:g}")
    if engine.get("order_size") is not None:
        args.append(f"--order-size={engine['order_size']}")
    if engine.get("inventory_limit") is not None:
        args.append(f"--inv-limit={engine['inventory_limit']}")
    if engine.get("settle_residual"):
        args.append("--settle-residual")
    return args


def rtt_us(record):
    """The record's own p50 round trip in microseconds, or `None` when it is not measurable."""
    return record_stats.stats(record_stats.load(record))["rtt_p50"]


def self_test():
    """The profile maps its strategy keys; the flag string carries the units; a profile hole is skipped, not defaulted."""
    import tempfile
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        profile = root / "p.yaml"
        profile.write_text(
            "engine:\n  strategy: active_l2\n  base_spread_ticks: 3\n  refresh_price_ticks: 1\n"
            "  order_size: 100000000\n  inventory_limit: 500000000\n  settle_residual: true\n"
            "link:\n  order_latency_us: 100000\n", encoding="utf-8")
        args = profile_args(profile)
        assert "--strategy=active_l2" in args and "--base-spread-grid=3" in args and "--refresh-grid=1" in args, args
        assert "--order-size=100000000" in args and "--inv-limit=500000000" in args and "--settle-residual" in args, args
        # A hole is not a default: a profile without a strategy key drops the flag rather than guessing one.
        profile.write_text("engine:\n  order_size: 100000000\n", encoding="utf-8")
        assert "--strategy=" not in " ".join(profile_args(profile)), profile_args(profile)
    print("sim_vs_real_daily self-test OK (the profile's strategy keys map to the baseline's flags, and a hole is dropped)")
    return 0


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--profile", default="", help="the seat's profile (config/profiles/*.yaml)")
    parser.add_argument("--record", default="", help="the window's order record (record*.csv)")
    parser.add_argument("--ledger", default="", help="the window series CSV (window_ledger*.csv)")
    parser.add_argument("--day", default="", help="the window's start date, YYYY-MM-DD (UTC)")
    parser.add_argument("--symbol", default="UP-USDT-SWAP", help="the instrument")
    parser.add_argument("--archives", default="data/v2/crypto", help="where the day archives live")
    parser.add_argument("--cuts", default="out/cuts", help="where the window cuts go")
    parser.add_argument("--out", default="out/runtime", help="where the replay CSV and the daily line land")
    parser.add_argument("--start", default="12:30", help="the window's UTC start")
    parser.add_argument("--end", default="15:30", help="the window's UTC end")
    parser.add_argument("--model", default="prorata", help="the queue model whose row is the sim")
    parser.add_argument("--dry-run", action="store_true", help="print the replay command and stop")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    if not args.profile or not args.record or not args.day:
        parser.error("--profile, --record and --day are required (or --self-test)")

    rtt = rtt_us(args.record)
    if rtt is None:
        raise SystemExit("sim_vs_real_daily: the record's round trip is not measurable -- the replay needs the record's "
                         "own latency, so refuse rather than guess one")

    shape = profile_args(args.profile)
    baseline = ROOT / "tools" / "sweep" / "okx_maker_baseline.py"
    out_csv = Path(args.out) / f"baseline-{args.day}.csv"
    cmd = [sys.executable, str(baseline), "--symbol", args.symbol, "--days", args.day,
           "--archives", args.archives, "--cuts", args.cuts, "--latency-us", str(rtt),
           "--start", args.start, "--end", args.end, "--models", args.model, "--out", str(out_csv)] + shape
    if args.dry_run:
        print(" ".join(cmd))
        return 0
    print(f"# latency_us={rtt} (the record's p50, {args.symbol} {args.day})", flush=True)
    subprocess.run(cmd, check=True)
    reader = [sys.executable, str(ROOT / "tools" / "study" / "sim_vs_real.py"),
              "--record", args.record, "--ledger", args.ledger, "--baseline", str(out_csv),
              "--day", args.day, "--symbol", args.symbol, "--model", args.model]
    result = subprocess.run(reader, check=True, capture_output=True, text=True)
    line = result.stdout.strip().splitlines()[-1]
    print(line)
    # The daily line lands beside the runtime the EOD sync pushes to the ops layer, one line per day.
    ledger = Path(args.out) / "sim_vs_real.txt"
    with open(ledger, "a", encoding="utf-8") as handle:
        handle.write(line + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
