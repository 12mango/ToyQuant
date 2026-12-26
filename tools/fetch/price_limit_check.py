#!/usr/bin/env python3
"""The pre-launch price-band check: would a seat's planned quotes sit inside the venue's buyLmt/sellLmt today?

The NES's last session was 4,028 orders and 1,337 `venue:51006` rejections (the price limit band) with zero fills. A
reopen first asks the venue where the band is and how far the planned quote distance sits from it, instead of learning
it from a dead window. The read is public and keyless: the band from `/public/price-limit`, the last price from
`/market/ticker`.

Usage:
  python3 tools/fetch/price_limit_check.py --symbol NES-USDT-SWAP --ticks 4 --tick-size 0.00001
"""
from __future__ import annotations

import argparse
import json
import sys
import urllib.request

URL = "https://www.okx.com/api/v5/public/price-limit?instId={symbol}"
TICKER = "https://www.okx.com/api/v5/market/ticker?instId={symbol}"
HEADERS = {"User-Agent": "Mozilla/5.0 (X11; Linux x86_64) toyquant-price-limit/1.0"}


def get(url: str) -> dict:
    with urllib.request.urlopen(urllib.request.Request(url, headers=HEADERS), timeout=30) as response:
        payload = json.load(response)
    if payload.get("code") != "0":
        raise SystemExit(f"price_limit_check: the venue said {payload.get('code')} {payload.get('msg')!r} for {url}")
    return payload["data"][0]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--symbol", required=True)
    ap.add_argument("--ticks", type=float, default=4.0, help="the planned quote distance from the mid, in ticks")
    ap.add_argument("--tick-size", type=float, required=True)
    a = ap.parse_args()
    band = get(URL.format(symbol=a.symbol))
    ticker = get(TICKER.format(symbol=a.symbol))
    mid = float(ticker["last"])
    buy_lmt = float(band["buyLmt"])
    sell_lmt = float(band["sellLmt"])
    quote = a.ticks * a.tick_size
    # OKX's semantics: buyLmt is the HIGHEST allowed buy price and sellLmt the LOWEST allowed sell price, so the
    # allowed price band is [sellLmt, buyLmt]; a bid at mid-quote is legal when it is <= buyLmt and an ask at mid+quote
    # when it is >= sellLmt.
    ok = (mid - quote) <= buy_lmt and (mid + quote) >= sell_lmt
    print(f"price_limit_check: {a.symbol} last {mid:.6f}; band [sellLmt {sell_lmt:.6f}, buyLmt {buy_lmt:.6f}]; "
          f"planned quotes +/- {quote:.6f} ({a.ticks:g} ticks)")
    print(f"price_limit_check: relative to the last, buyLmt is {(buy_lmt - mid) / mid:+.2%} and sellLmt "
          f"{(sell_lmt - mid) / mid:+.2%}; the planned quotes are {'INSIDE' if ok else 'OUTSIDE'} the band")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
