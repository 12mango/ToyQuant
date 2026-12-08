#!/usr/bin/env python3
"""The data contract's accessor: the one place a data day, a tape, a spec and a coverage are converted.

The rule the 2026-12-08/09 failures bought: a day is converted with an explicit UTC tz (a naive `.timestamp()` reads
the machine's zone, and the dev machine is Asia/Hong_Kong); a tape is checked for its coverage before it is replayed; a
cache is keyed by its source's mtime. The heavy builders (the 100 ms grid, the window cut) stay in the research
modules; this module owns the conversions, the checks and the spec, so a driver does not re-implement them.

    python3 tools/study/dataset.py --self-test
"""
from __future__ import annotations

import argparse
import re
import sys
from datetime import datetime, timezone
from pathlib import Path

import pandas as pd

ROOT = Path(__file__).resolve().parents[2]
DATA = ROOT / "data" / "v2" / "crypto"
TRADES = DATA / "trades_utc"
SCAN = ROOT / "out" / "runtime" / "market-scan" / "scan.csv"
REGISTRY = ROOT / "src" / "common" / "instrument_spec.h"
DAY_MS = 86_400_000


def utc_ms(day: str) -> int:
    """The day's 00:00Z in epoch ms -- tz-aware, never the machine's local zone."""
    return int(datetime.fromisoformat(day).replace(tzinfo=timezone.utc).timestamp() * 1000)


def tape_path(sym: str, day: str) -> Path:
    return TRADES / f"okx_trades_{day}_{sym}.csv"


def tape_stamps(sym: str, day: str) -> dict:
    """The tape's first/last stamp, its rows and whether it spans its UTC day.

    Empty cells when the file is missing -- the caller names the file; nothing here invents a zero.
    """
    path = tape_path(sym, day)
    if not path.exists() or path.stat().st_size == 0:
        return {"path": path, "rows": 0, "first": None, "last": None, "spans": False}
    with path.open() as fh:
        fh.readline()
        first = fh.readline().split(",")
    last = pd.read_csv(path, usecols=["created_time"])["created_time"].max()
    try:
        first_ts = int(first[5])
    except (IndexError, ValueError):
        first_ts = None
    d0 = utc_ms(day)
    spans = first_ts is not None and d0 <= first_ts < d0 + DAY_MS and d0 <= int(last) < d0 + DAY_MS
    return {"path": path, "rows": int(pd.read_csv(path, usecols=["created_time"]).shape[0]),
            "first": first_ts, "last": int(last), "spans": spans}


def tape_window(sym: str, day: str, h0: float, h1: float, cache_dir: Path | None = None,
                min_coverage: float = 0.8) -> tuple[Path | None, float]:
    """The UTC tape cut to [h0, h1), with the coverage it actually carries.

    The cache is a derivative: it is reused only when it is newer than its source (the 2026-12-09 stale-slice
    lesson). A slice that stops before the window's end by more than `1 - min_coverage` is refused (None, the
    coverage) -- a window replay on a truncated tape is a measurement of the truncation.
    """
    src = tape_path(sym, day)
    if not src.exists() or src.stat().st_size == 0:
        return None, 0.0
    d0 = utc_ms(day)
    lo, hi = d0 + int(round(h0 * 3_600_000)), d0 + int(round(h1 * 3_600_000))
    cache = (cache_dir or (Path.home() / "tq-roots/out/data-cache/windows")) / f"trades-{sym}-{day}-{h0:g}_{h1:g}.csv"
    if cache.exists() and cache.stat().st_size > 0 and cache.stat().st_mtime >= src.stat().st_mtime:
        df = pd.read_csv(cache)
    else:
        df = pd.read_csv(src)
        df = df[(df["created_time"] >= lo) & (df["created_time"] < hi)]
        if df.empty:
            return None, 0.0
        cache.parent.mkdir(parents=True, exist_ok=True)
        df.to_csv(cache, index=False)
    coverage = (int(df["created_time"].max()) - lo) / max(hi - lo, 1)
    if coverage < min_coverage:
        return None, coverage
    return cache, coverage


def spec(sym: str) -> dict:
    """The instrument's venue tick/ctVal and the snapshot price that makes its tick bps (one snapshot, one unit)."""
    tick = ct = None
    text = REGISTRY.read_text() if REGISTRY.exists() else ""
    m = re.search(r'okx_swap_spec\("' + re.escape(sym) + r'",\s*([0-9.eE+-]+),\s*([0-9.eE+-]+)', text)
    if m:
        tick, ct = float(m.group(1)), float(m.group(2))
    price = None
    if SCAN.exists():
        d = pd.read_csv(SCAN)
        row = d[d["instId"] == sym]
        if len(row):
            tick = float(row.iloc[0]["tickSz"])  # the venue's current tick wins over the registry's
            ct = float(row.iloc[0]["ctVal"])
            price = float(row.iloc[0]["last"])
    return {"symbol": sym, "tick": tick, "ct_val": ct, "price": price,
            "tick_bps": (tick / price * 1e4) if tick and price else None,
            "units_per_contract": (ct * 1e6) if ct else None}


def cut_first_snapshot_two_sided(cut: Path) -> bool:
    """The engine refuses a first snapshot with only one side (the SAPIEN 00:00 lesson)."""
    try:
        with cut.open() as fh:
            line = fh.readline()
    except OSError:
        return False
    return '"action":"snapshot"' in line and '"asks":[]' not in line and '"bids":[]' not in line


def self_test() -> int:
    # the tz-aware day: the UTC midnight, independent of the machine's zone
    assert utc_ms("2026-12-01") == 1796083200000, utc_ms("2026-12-01")
    assert utc_ms("2026-12-01") % DAY_MS == 0
    # the tape: a missing file is a named empty, not a zero
    missing = tape_stamps("NO-SUCH-SYMBOL", "2026-12-01")
    assert missing["rows"] == 0 and missing["first"] is None and not missing["spans"]
    print("dataset self-test OK")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--tape", nargs=2, metavar=("SYM", "DAY"))
    ap.add_argument("--window", nargs=4, metavar=("SYM", "DAY", "H0", "H1"))
    ap.add_argument("--spec", metavar="SYM")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    if args.tape:
        print(tape_stamps(args.tape[0], args.tape[1]))
    if args.window:
        print(tape_window(args.window[0], args.window[1], float(args.window[2]), float(args.window[3])))
    if args.spec:
        print(spec(args.spec))
    return 0


if __name__ == "__main__":
    sys.exit(main())
