#!/usr/bin/env python3
"""What a wind-down really cost: the fills it produced against the book it was sent into.

The replay prices a residual with a constant (`--settle-taker-bps`, `--settle-slippage-ticks`) and the live session's
own statement is the only measurement of that assumption. Measured 2026-11-29: the close sold 7 contracts at 0.2177 for
-0.0889 USD, -58.3 bps of a 15.24 USD notional, against a replay assumption of 2.30 bps -- a factor of 25 -- so the
number a calibration needs is this one: the mid at the moment the wind-down began, the price the book actually offered
for that quantity, and the price the record shows it got.

    python3 tools/live/close_cost.py --depth data/v2/crypto/UP-USDT-SWAP/UP-USDT-SWAP-L2orderbook-400lv-2026-11-29.tar.gz \
        --day 2026-11-29 --at 15:30:00 --side sell --quantity 7 \
        --record /var/lib/toyquant/live_orders.csv --close-window 15:29:00-15:31:00 --symbol UP-USDT-SWAP
    python3 tools/live/close_cost.py --self-test

The book is rebuilt from the archive's own shape -- one JSON object a line, `action=snapshot` then `action=update` with
the changed levels -- because a reader that assumed the websocket frame found nothing (measured 2026-11-27). `--quantity`
is in venue contracts, the unit the record's quantity is divided by 1e7 into.
"""
import argparse
import csv
import json
import sys
import tarfile
from datetime import datetime, timedelta, timezone
from pathlib import Path

HEADER = ("seq", "kind", "order_id", "symbol", "side", "price", "qty", "ts", "exec_type", "cancel_reason",
          "reject_reason", "liquidity_role", "fee", "owner", "tif")


def archive_lines(path):
    """The book records, one JSON object a line, whether the file is a tar.gz member or plain text."""
    if str(path).endswith((".tar.gz", ".tgz")):
        with tarfile.open(path, "r:gz") as archive:
            member = next((m for m in archive.getmembers() if m.isfile()), None)
            if member is None:
                raise SystemExit(f"close_cost: {path} carries no file")
            for line in archive.extractfile(member):
                yield line
    else:
        with open(path, "rb") as handle:
            yield from handle


def book_at(path, target_ms):
    """The two sides as price -> size, after the snapshot and every update up to `target_ms`."""
    asks, bids = {}, {}
    seen = False
    for raw in archive_lines(path):
        try:
            record = json.loads(raw)
        except json.JSONDecodeError:
            continue
        ts = int(record.get("ts", 0))
        if ts > target_ms:
            break
        if record.get("action") == "snapshot":
            asks.clear()
            bids.clear()
        seen = True
        for side, levels in ((asks, record.get("asks") or []), (bids, record.get("bids") or [])):
            for level in levels:
                price, size = float(level[0]), float(level[1])
                if size <= 0.0:
                    side.pop(price, None)
                else:
                    side[price] = size
    if not seen:
        raise SystemExit(f"close_cost: {path} has no book record at or before {target_ms}")
    return bids, asks


def walk(bids, asks, side, quantity):
    """The volume-weighted price for `quantity` contracts taken from the book, or None when it is too thin."""
    levels = sorted(bids.items(), key=lambda pair: -pair[0]) if side == "sell" \
        else sorted(asks.items(), key=lambda pair: pair[0])
    filled, cost = 0.0, 0.0
    for price, size in levels:
        take = min(size, quantity - filled)
        filled += take
        cost += take * price
        if filled >= quantity:
            return cost / quantity
    return None


def close_fills(path, since_ms, until_ms, symbol):
    """The wind-down's fills from the record: count, contracts, VWAP and fee."""
    with open(path, newline="", encoding="utf-8", errors="replace") as handle:
        reader = csv.DictReader(handle)
        if tuple(reader.fieldnames or ()) != HEADER:
            raise SystemExit(f"close_cost: {path} has columns {list(reader.fieldnames or [])}, not the recorder's fifteen")
        chosen = []
        for row in reader:
            if not (row["exec_type"] == "trade" or row["liquidity_role"]):
                continue
            if symbol and row["symbol"] != symbol:
                continue
            ts = int(row["ts"] or 0)
            if since_ms <= ts < until_ms:
                chosen.append(row)
    units = sum(int(row["qty"] or 0) for row in chosen)
    notional = sum(int(row["qty"] or 0) * float(row["price"] or 0) for row in chosen)
    fee = 0.0
    for row in chosen:
        try:
            fee += float(row["fee"] or 0)
        except ValueError:
            pass
    return {"n": len(chosen), "contracts": units / 1e7, "vwap": (notional / units) if units else None, "fee": fee}


def bps(price, mid):
    return 0.0 if mid <= 0 else (price - mid) / mid * 10000.0


def tokens(result):
    """The same measurement as one `key=value` line, because a document's marked block can only assert tokens.

    Measured 2026-11-30: the prose above is what a reader wants and the block cannot read it -- `check_docs` compares
    `key=value` fields -- so the calibration number had no way into a page except by being hand-copied. The line is
    written last and carries only numbers that are already printed above it.
    """
    fields = [f"mid={result['mid']:.6f}", f"bid={result['best_bid']:.6f}", f"ask={result['best_ask']:.6f}",
              f"quantity={result['quantity']:.0f}"]
    tick = result.get("tick")
    if tick:
        fields.append(f"spread_ticks={(result['best_ask'] - result['best_bid']) / tick:.2f}")
    walk = result["walk"]
    if walk is None:
        fields.append("walk=n/a")
    else:
        fields.append(f"walk={walk:.6f}")
        fields.append(f"walk_bps={bps(walk, result['mid']):+.2f}")
        if tick:
            fields.append(f"walk_ticks={(result['mid'] - walk) / tick:.2f}")
    fills = result.get("record")
    if fills is not None:
        fields.append(f"record_n={fills['n']}")
        if fills["vwap"] is not None:
            fields.append(f"record_vwap={fills['vwap']:.6f}")
            fields.append(f"record_bps={bps(fills['vwap'], result['mid']):+.2f}")
        fields.append(f"record_fee={fills['fee']:.6f}")
    return "close_cost: " + " ".join(fields)


def stamp(day, hhmmss):
    base = datetime.strptime(day, "%Y-%m-%d").replace(tzinfo=timezone.utc)
    hour, minute, second = (int(part) for part in hhmmss.split(":"))
    return base + timedelta(hours=hour, minutes=minute, seconds=second)


def measure(depth, day, at, side, quantity, record=None, close_window=None, symbol="", tick=None):
    """The mid, the book's price for the quantity and the record's own fill, in one dict."""
    target = stamp(day, at)
    target_ms = int(target.timestamp() * 1000)
    bids, asks = book_at(depth, target_ms)
    if not bids or not asks:
        raise SystemExit(f"close_cost: {depth} has one side empty at {day} {at}")
    best_bid, best_ask = max(bids), min(asks)
    mid = 0.5 * (best_bid + best_ask)
    result = {"mid": mid, "best_bid": best_bid, "best_ask": best_ask,
              "walk": walk(bids, asks, side, quantity), "quantity": quantity,
              "tick": tick if tick and tick > 0 else None}
    if record and close_window:
        start_text, end_text = close_window.split("-", 1)
        since = int(stamp(day, start_text).timestamp() * 1000)
        until = int(stamp(day, end_text).timestamp() * 1000)
        result["record"] = close_fills(record, since, until, symbol)
    return result


def report(result):
    lines = [f"mid at the wind-down: {result['mid']:.6f} (bid {result['best_bid']:.6f} / ask {result['best_ask']:.6f})",
             f"the book offers {result['quantity']:.0f} contract(s) at: "
             + ("-" if result["walk"] is None else f"{result['walk']:.6f}")]
    if result.get("record") is not None:
        fills = result["record"]
        vwap = "-" if fills["vwap"] is None else f"{fills['vwap']:.6f}"
        lines.append(f"the record: n={fills['n']} contracts={fills['contracts']:.0f} vwap={vwap} fee={fills['fee']:.6f}")
        if fills["vwap"] is not None:
            lines.append(f"the fill against the mid: {bps(fills['vwap'], result['mid']):+.1f} bps "
                         f"(the book's own price: "
                         + ("-" if result["walk"] is None else f"{bps(result['walk'], result['mid']):+.1f} bps") + ")")
    elif result["walk"] is not None:
        lines.append(f"the book against the mid: {bps(result['walk'], result['mid']):+.1f} bps")
    lines.append(tokens(result))
    return lines


def self_test():
    """A synthetic day and a synthetic record: the mid, the walk and the fill, re-derived."""
    import io
    import tempfile
    day = "2026-11-29"
    records = [
        {"instId": "UP-USDT-SWAP", "action": "snapshot", "ts": str(int(stamp(day, "15:00:00").timestamp() * 1000)),
         "bids": [["0.2176", "3"], ["0.2175", "10"], ["0.2170", "50"]],
         "asks": [["0.2178", "3"], ["0.2179", "20"]]},
        {"instId": "UP-USDT-SWAP", "action": "update", "ts": str(int(stamp(day, "15:30:00").timestamp() * 1000) - 1),
         "bids": [["0.2176", "3"]], "asks": [["0.2178", "3"]]},
    ]
    with tempfile.TemporaryDirectory() as root:
        depth = Path(root) / "UP-USDT-SWAP-L2orderbook-400lv-2026-11-29.tar.gz"
        with tarfile.open(depth, "w:gz") as archive:
            payload = ("\n".join(json.dumps(record) for record in records) + "\n").encode()
            info = tarfile.TarInfo("UP-USDT-SWAP-L2orderbook-400lv-2026-11-29.data")
            info.size = len(payload)
            archive.addfile(info, io.BytesIO(payload))
        record = Path(root) / "live_orders.csv"
        with open(record, "w", newline="") as handle:
            writer = csv.writer(handle)
            writer.writerow(HEADER)
            close_ts = int(stamp(day, "15:30:01").timestamp() * 1000)
            writer.writerow([1, "report", "e", "UP-USDT-SWAP", "S", "0.2177", "70000000", close_ts, "trade", "",
                             "", "taker", "0.007619", "1", "IOC"])
        result = measure(depth, day, "15:30:00", "sell", 7, record, "15:29:00-15:31:00", "UP-USDT-SWAP", 0.0001)
        assert abs(result["mid"] - 0.2177) < 1e-12, result
        expected = (3 * 0.2176 + 4 * 0.2175) / 7
        assert abs(result["walk"] - expected) < 1e-12, result
        # Three at the touch (-4.59 bps from the mid) and four one tick lower (-9.19): the walk's own price is -7.22.
        assert abs(bps(result["walk"], result["mid"]) - (-7.22)) < 0.05, bps(result["walk"], result["mid"])
        fills = result["record"]
        assert fills["n"] == 1 and abs(fills["contracts"] - 7.0) < 1e-12, fills
        assert abs(fills["vwap"] - 0.2177) < 1e-12 and abs(fills["fee"] - 0.007619) < 1e-12, fills
        # The block-readable line: every token a marked block can assert, and each one the number printed above it.
        parsed = dict(part.split("=", 1) for part in report(result)[-1].split()[1:])
        assert parsed["mid"] == "0.217700" and parsed["quantity"] == "7", parsed
        assert parsed["walk_bps"] == "-7.22", parsed
        assert parsed["walk_ticks"] == "1.57", parsed
        assert parsed["spread_ticks"] == "2.00", parsed
        assert parsed["record_n"] == "1" and parsed["record_vwap"] == "0.217700", parsed
    print("close_cost self-test OK (mid 0.2177, the book's own price for 7 below it, the record's fill at the touch)")


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--depth", help="the day's book archive (.tar.gz) or a plain JSONL line file")
    parser.add_argument("--day", help="the UTC day")
    parser.add_argument("--at", help="HH:MM:SS, the moment the wind-down began")
    parser.add_argument("--side", choices=("sell", "buy"), help="the side the wind-down used")
    parser.add_argument("--quantity", type=float, help="contracts the wind-down had to take out")
    parser.add_argument("--record", help="the recorder's CSV, to compare its fill with the book")
    parser.add_argument("--close-window", help="HH:MM:SS-HH:MM:SS, which fills are the wind-down's")
    parser.add_argument("--symbol", help="the record's symbol")
    parser.add_argument("--tick", type=float, help="the instrument's tick, so the concession is also printed in ticks")
    # The docs tier runs a `tool:` block as `<interpreter> <tool> <args> --binary <the binary it is checking>`, so a
    # tool a page pins has to accept the flag even when it has no use for it.
    parser.add_argument("--binary", help="ignored: the docs tier passes the binary it is checking")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        self_test()
        return 0
    missing = [name for name in ("depth", "day", "at", "side", "quantity") if getattr(args, name) in (None, "")]
    if missing:
        raise SystemExit(f"close_cost: missing --{' --'.join(missing)}")
    result = measure(args.depth, args.day, args.at, args.side, args.quantity,
                     args.record, args.close_window, args.symbol or "", args.tick)
    print("\n".join(report(result)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
