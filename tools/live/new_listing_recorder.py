#!/usr/bin/env python3
"""Record the first days of every newly listed OKX swap, so the listing window is measurable instead of missed.

The record's own archived condition for the new-listing line is exact: it reopens only if a real-time recorder
captures the first weeks. This is that recorder -- a poller that asks the venue's public instrument table which
SWAPs are inside their first `--days` since `listTime`, and starts one relay recording per symbol per UTC day
into `$TQ_DATA_DIR/v2/crypto/newlist` (the replay CSV shapes, no key, no engine, no order leg).

  python3 tools/live/new_listing_recorder.py --once            # the list and the command it would run
  python3 tools/live/new_listing_recorder.py                   # the poller (run it detached)
  setsid nohup python3 tools/live/new_listing_recorder.py --out <dir> >> <dir>/recorder.log 2>&1 &

Why one process per symbol per day: the relay's `--record` writes `PREFIX_trades.csv` and `PREFIX_depth.csv`, so a
day is one file pair and a window is a time slice of it; a two-week run in one file per symbol would be a second,
unreadable scale. The poller restarts a dead recorder, retires a symbol whose listing window has closed, and
restarts the day's recorders when the UTC date changes. `--listen ""` keeps each recorder capture-only, so N
symbols do not fight over a localhost port.
"""
import argparse
import datetime as dt
import json
import os
import signal
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RELAY = ROOT / "tools" / "live" / "venue_relay.py"
OKX_INSTRUMENTS = "https://www.okx.com/api/v5/public/instruments?instType=SWAP"
# The venue lists tokenised stocks/ADRs as SWAPs; they are not the crypto listing window this recorder exists for and
# a stock's book is the external-price line the equity measurements already closed. A symbol whose base matches one of
# these (or --exclude) is skipped and named.
STOCK_TICKERS = {
    # AGPU is Axe Compute Inc. (NASDAQ: AGPU), listed by the venue as a "TradFi perpetual" beside DJT/KWEB/AMDL on
    # 2026-11-24 (OKX announcement; the venue's public contract metadata does not mark stock vs crypto, so the
    # announcement is the source of record).
    "AGPU", "AAPL", "AMZN", "AMD", "AMDL", "APLD", "AVGO", "BABA", "BILI", "BMNR", "BRK", "CAR", "COIN", "COST", "CRCL",
    "CRWV", "CVX", "DELL", "DIS", "DJT", "EBAY", "EWJ", "EWT", "EWY", "EWZ", "GME", "GLW", "GOOGL", "HOOD", "IBM",
    "ICE", "ILMN", "INTC", "IONQ", "JD", "JIO", "JP225", "KORU", "KR200", "KSTR", "KUAISHOU", "KWEB", "LI", "LLY",
    "LRCX", "MAGS", "MELI", "META", "MEITUAN", "MRVL", "MSFT", "MSTR", "MU", "NFLX", "NIFTY", "NOK", "NOW", "NVDA",
    "NVDL", "OAI", "ORCL", "PANW", "PLTR", "QCOM", "QNT", "RBLX", "RDDT", "RELIANCE", "RIVN", "RKLB", "RTX",
    "SHAZ", "SHEIN", "SMCI", "SMH", "SNOW", "SNXX", "SOFI", "SOFTBANK", "SOXL", "SOXS", "SP500", "SPCX", "SPY",
    "STRC", "TENCENT", "TLT", "TQQQ", "TSLA", "TSM", "UNITREE", "URNM", "USAR", "US500", "USBOND", "USENERGY",
    "USOIL", "USTECH", "WDC", "WULF", "XBI", "XIAOMI", "XLE", "XYZ100", "ZHIPU", "ZM", "XAU", "XAUT", "GOLD",
    "SILVER", "WTI", "BRENTOIL", "NATGAS", "COPPER", "PLATINUM", "PALLADIUM", "SOY", "WHEAT", "EUR", "GBP", "JPY",
    # The crypto ETFs and trusts the venue also lists as TradFi perps: their price is the ETF's net asset value, not a
    # token's book (measured 2026-12-04: IBIT-USDT-SWAP was listed and the recorder started it before this row).
    "IBIT", "FBTC", "BITB", "ARKB", "GBTC", "HODL", "BTCO", "EZBC", "BRRR", "BTCW", "ETHA", "FETH", "ETHV", "ETHE",
    "ETHW", "CETH", "ETHD", "ETHU", "BITX", "BITO", "BITU", "BITI",
    # The TradFi perps the venue kept adding through December 2026 and the first USD-turnover universe picked up
    # (measured 2026-12-04: QQQ/SNDK/ANTHROPIC/SAMSUNG/SKHYNIX/NBIS and the commodity tickers XAG/CL/BZ were all in
    # the 60). The ambiguous AI/stock names (ZHONGJI/MINIMAX/PONS/BTW/DRAM) are treated as TradFi until the venue's
    # announcement names them; a crypto token wrongly excluded here is restored with its announcement as the source.
    "QQQ", "SNDK", "ANTHROPIC", "SAMSUNG", "SKHYNIX", "NBIS", "SKHY", "XAG", "CL", "BZ", "DRAM", "ZHONGJI", "MINIMAX",
    "PONS", "BTW",
}


def data_root():
    """The input root, from `tools/lib/roots.py` -- the one reader definition, which also reads `.roots` when the
    environment names nothing (the service unit runs with no environment). Measured 2026-12-04: a local copy of that
    parser took the file's shell default expression literally and recorded under a directory named by it."""
    sys.path.insert(0, str(ROOT / "tools" / "lib"))
    import roots
    return roots.data_dir()


def fetch_json(url):
    request = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})
    return json.load(urllib.request.urlopen(request, timeout=30))


def discover(days, now=None):
    """The swaps inside their listing window, newest first, with the venue's own instrument facts."""
    now = now or dt.datetime.now(dt.timezone.utc)
    cutoff_ms = (now - dt.timedelta(days=days)).timestamp() * 1000
    out = []
    for row in fetch_json(OKX_INSTRUMENTS)["data"]:
        try:
            listed_ms = int(row["listTime"])
            tick = float(row["tickSz"])
            ct_val = float(row["ctVal"])
        except (KeyError, TypeError, ValueError):
            continue
        if listed_ms < cutoff_ms:
            continue
        base = row["instId"].split("-")[0].upper()
        if base in STOCK_TICKERS:
            continue
        out.append({
            "symbol": row["instId"],
            "listed_ms": listed_ms,
            "listed_utc": dt.datetime.fromtimestamp(listed_ms / 1000, dt.timezone.utc).strftime("%Y-%m-%dT%H:%MZ"),
            "age_days": (now.timestamp() * 1000 - listed_ms) / 86400e3,
            "tick": tick,
            "ct_val": ct_val,
            # The relay's --lot-size is an integer contract step; the market-data side does not use it, so a
            # fractional venue step is clamped rather than left as 0 (a zero would be a division by zero in the
            # order mapping the recorder never touches).
            "lot": max(1, int(round(float(row.get("lotSz") or 1)))),
        })
    out.sort(key=lambda r: -r["listed_ms"])
    return out


def recorder_command(entry, out_dir, date, max_seconds):
    prefix = out_dir / f"{entry['symbol']}_{date}"
    log = out_dir / "logs" / f"{entry['symbol']}_{date}.log"
    log.parent.mkdir(parents=True, exist_ok=True)
    return [sys.executable, str(RELAY),
            "--instrument", entry["symbol"], "--record", str(prefix), "--listen", "",
            "--contract-size", f"{entry['ct_val']:g}", "--tick-size", f"{entry['tick']:g}",
            "--lot-size", str(entry["lot"]), "--max-seconds", str(int(max_seconds))], log


def alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def state_path(out_dir):
    return out_dir / ".recorder_state.json"


def load_state(out_dir):
    try:
        return json.loads(state_path(out_dir).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {"recorders": {}}


def save_state(out_dir, state):
    path = state_path(out_dir)
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(state, indent=1, sort_keys=True), encoding="utf-8")
    tmp.replace(path)


def free_gb(path):
    import shutil
    usage = shutil.disk_usage(path)
    return usage.free / 2**30


def tick(state, out_dir, entries, run_seconds, dry, min_free_gb):
    """One poll: start what is missing, restart what died, retire what closed, print the plan when dry."""
    today = dt.datetime.now(dt.timezone.utc).strftime("%Y%m%d")
    live = state.setdefault("recorders", {})
    if free_gb(out_dir) < min_free_gb:
        # A full disk is exit 120 with an empty log (the record's own measured failure); a recorder that fills it is
        # worse than a missed window, so the guard names the number and starts nothing.
        print(f"new_listing: disk free {free_gb(out_dir):.1f} GiB below the {min_free_gb:g} GiB floor; no recorder "
              f"started this poll", flush=True)
        return
    wanted = set()
    for entry in entries:
        symbol = entry["symbol"]
        wanted.add(symbol)
        rec = live.get(symbol)
        if rec and rec.get("date") == today and alive(rec.get("pid", -1)):
            continue
        if rec and not alive(rec.get("pid", -1)) and rec.get("date") == today:
            print(f"new_listing: {symbol} recorder died (pid {rec.get('pid')}); restarting", flush=True)
        command, log = recorder_command(entry, out_dir, today, run_seconds)
        if dry:
            print(f"new_listing: would run {' '.join(command)} >> {log}  ({entry['age_days']:.1f} days old)")
            continue
        with open(log, "ab") as handle:
            proc = subprocess.Popen(command, stdout=handle, stderr=handle, start_new_session=True)
        live[symbol] = {"date": today, "pid": proc.pid, "listed_utc": entry["listed_utc"],
                        "tick": entry["tick"], "ct_val": entry["ct_val"], "lot": entry["lot"], "log": str(log)}
        print(f"new_listing: started {symbol} pid={proc.pid} age={entry['age_days']:.1f}d log={log}", flush=True)
    for symbol in list(live):
        if symbol in wanted:
            continue
        rec = live[symbol]
        if alive(rec.get("pid", -1)):
            os.kill(rec["pid"], signal.SIGTERM)
            print(f"new_listing: {symbol} left its listing window; stopped pid={rec.get('pid')}", flush=True)
        live.pop(symbol, None)
    if not dry:
        save_state(out_dir, state)


def self_test():
    now = dt.datetime(2026, 12, 4, 10, 0, tzinfo=dt.timezone.utc)
    rows = [
        {"instId": "NEW-USDT-SWAP", "listTime": str(int((now - dt.timedelta(days=2)).timestamp() * 1000)),
         "tickSz": "0.0001", "ctVal": "1", "lotSz": "1"},
        {"instId": "OLD-USDT-SWAP", "listTime": str(int((now - dt.timedelta(days=40)).timestamp() * 1000)),
         "tickSz": "0.1", "ctVal": "1", "lotSz": "1"},
        {"instId": "NEW-USD-SWAP", "listTime": str(int((now - dt.timedelta(days=1)).timestamp() * 1000)),
         "tickSz": "0.01", "ctVal": "10", "lotSz": "1"},
        {"instId": "NVDA-USDT-SWAP", "listTime": str(int((now - dt.timedelta(days=2)).timestamp() * 1000)),
         "tickSz": "0.01", "ctVal": "1", "lotSz": "1"},
    ]
    original = fetch_json
    globals()["fetch_json"] = lambda url: {"data": rows}
    try:
        found = discover(14, now=now)
    finally:
        globals()["fetch_json"] = original
    assert [r["symbol"] for r in found] == ["NEW-USD-SWAP", "NEW-USDT-SWAP"], found  # NVDA dropped as a stock row
    assert found[0]["tick"] == 0.01 and found[0]["ct_val"] == 10.0, found[0]
    print("new_listing_recorder self-test OK (the 14-day window keeps the two new swaps and drops the 40-day one)")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--days", type=float, default=14.0, help="how long after listTime a symbol is recorded")
    parser.add_argument("--poll-seconds", type=float, default=600.0)
    parser.add_argument("--run-seconds", type=float, default=86400.0,
                        help="one recorder's life; a UTC day by default, so a window is a time slice of one file pair")
    parser.add_argument("--out", default=None, help="the recording directory (default: $TQ_DATA_DIR/v2/crypto/newlist)")
    parser.add_argument("--min-free-gb", type=float, default=50.0,
                        help="refuse to start a recorder when the recording filesystem has less free space")
    parser.add_argument("--once", action="store_true", help="discover and print the plan, start nothing")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    out_dir = Path(args.out) if args.out else data_root() / "v2" / "crypto" / "newlist"
    out_dir.mkdir(parents=True, exist_ok=True)
    state = load_state(out_dir)
    while True:
        try:
            entries = discover(args.days)
        except OSError as exc:  # a venue that cannot be read is a retried poll, not a dead recorder
            print(f"new_listing: discovery failed: {exc}", flush=True)
            entries = None
        if entries is not None:
            print(f"new_listing: {len(entries)} swap(s) inside the {args.days:g}-day window", flush=True)
            tick(state, out_dir, entries, args.run_seconds, args.once, args.min_free_gb)
        if args.once:
            return 0
        time.sleep(args.poll_seconds)


if __name__ == "__main__":
    sys.exit(main())
