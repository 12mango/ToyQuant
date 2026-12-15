#!/usr/bin/env python3
"""The account's own side of a live measurement: what the venue says it holds.

The engine prints its side as `[RECON] at=start|at=end position venue_units=... ledger_units=...`, and every live run in
the documents quotes one of those lines. This is the other reader of the same account -- the probe a run is set up from
and checked against -- and it asks nothing the engine does not: `GET /api/v5/account/balance`,
`GET /api/v5/account/positions`, `GET /api/v5/trade/orders-pending`, and two placements for the runs that need a position
the ledger does not know about.

    set -a; . secrets/okx-demo.env; set +a
    python3 tools/live/okx_probe.py all            # equity, position, pending orders

    python3 tools/live/okx_probe.py market S 1     # one contract short, at the market
    python3 tools/live/okx_probe.py order B 1      # one contract long, IOC at the venue's own touch
    python3 tools/live/okx_probe.py rtt UP-USDT-SWAP 12   # place/cancel round trips and the post-only decline rate
    python3 tools/live/okx_probe.py warm BTC-USDT-SWAP 12 # the same two, on one kept-alive tunnel
    python3 tools/live/okx_probe.py amend BTC-USDT-SWAP 12 # amend against cancel+place, one tunnel, alternating order

On a host the file is `/etc/toyquant/live.env` and this tool reads it itself when the environment carries no credentials, so
`sudo python3 /opt/toyquant/tools/live/okx_probe.py pending` is the whole command; a checkout's `secrets/okx-demo.env` is
the second place it looks, in that order, and neither overrides a name the environment already set.

`amend` is the repricing question rather than the link's: a strategy that moves a resting quote either cancels and
places again, which is two round trips and leaves the level without our quote between them, or amends the order in
place, which is one. Its ruler is registered before the run, because a number without one is a number nobody can act
on: `rtt` and `warm` put a placement at 77.5 ms and a cancel at 78.0 ms p50 on this host's direct route, so
cancel+place is about 155 ms, and **an amend whose p50 lands in one round trip -- the band 75 to 85 ms -- removes
about half of a repricing decision**. A p50 above that band means the venue charges the amend a second round trip
somewhere, and the direction stays unbuilt. Both legs run in one process, on one kept-alive tunnel, alternating which
goes first, so a drift in the link over the run cannot favour either; every order rests `post_only` two percent under
the best bid and neither leg's target can cross, so a fill is not part of this measurement.

`rtt` is the link's own measurement rather than the account's: it places a `post_only` buy two percent under the best
bid, so the order has to rest and the venue's reply is the placement's, times that reply and the cancel that follows it,
and then prices the same order one tick through the ask, where `post_only` must refuse it -- the venue's non-zero `sCode`
is the decline this repository counts as `post_only_cancels`. `warm` does the same on a single CONNECT tunnel, because
`urllib` pays a connection and a TLS handshake per request: the cold number is what a client that reconnects sees, the
warm one is what a relay with a persistent connection sees, and a replay's `--latency-us` is a statement about one of
them rather than about "the network".

It is a tool rather than part of the engine because it needs the demo key and a network, so it is quoted like
`tools/live/resume_live.sh` rather than re-derived by `fast`. Two things it has to do that are easy to get wrong: the
public endpoints answer a default agent with `403 error code: 1010`, so every request carries a browser `User-Agent`;
and the demo venue is the only environment this tree has a key for, so `x-simulated-trading: 1` is always sent.
"""
import base64
import hashlib
import hmac
import http.client
import json
import os
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from datetime import datetime, timezone

BASE = os.environ.get("VENUE", "https://www.okx.com")
INST = os.environ.get("INST_ID", "BTC-USDT-SWAP")
# A browser's, not `urllib`'s: the venue's proxy refuses the default agent with `error code: 1010`, which reads like a
# refusal of the request and is a refusal of its name.
UA = ("Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
      "Chrome/120.0.0.0 Safari/537.36")
# A forensic fills pull is ~48 sequential GETs, and the venue's public API is a shared rate limit: a burst earns HTTP
# 429 and truncates an attribution. The pull spaces its slices and retries the 429 with exponential backoff; every
# other answer (a 401/50111 refusal) is a configuration error and is not retried (owner 2026-12-11).
RETRY_ATTEMPTS = 5
RETRY_BASE_S = 1.0
SLICE_GAP_S = 0.25

# The account is the demo one unless the switch the relay reads says otherwise. It is read **after** the operator's file is
# loaded (which happens in `main`), because `sudo` strips the environment: a module-level constant computed at import time
# was always the demo answer on a host where the file is the only place the switch lives.
def live_account():
    return os.environ.get("RELAY_ORDER_LIVE", "").lower() in ("1", "true", "yes")

# The three credentials the relay and this probe share. A host keeps them in `/etc/toyquant/live.env` (root-only, seeded
# by the deploy) and a checkout in `secrets/okx-demo.env`; both are read only when a name is missing from the environment,
# so `set -a; . file; set +a` keeps working and a run that set them itself is never overridden. A missing name is an error
# that names the variable and the file to put it in: measured 2026-11-27 on the first host, this was a bare
# `KeyError: 'TOYQUANT_API_KEY'` with a traceback, which reads like a defect in the tool rather than a step an operator
# skipped when the answer is "the file is there, you did not read it".
CREDENTIAL_NAMES = ("TOYQUANT_API_KEY", "TOYQUANT_API_SECRET", "TOYQUANT_PASSPHRASE")
# The files are read in the order a unit loads them (the shared file first, a seat's second) and the last line for a
# name wins, which is systemd's `EnvironmentFile=` rule. `TOYQUANT_ENV_FILE` names them with `,`; unset, the host's
# shared file and the checkout's demo file are tried with the host's line winning.
#
# The parser below is deliberately not a shell: `set -a; . file` expands `$` and splits on spaces, so a passphrase the
# relay logs in with can reach the probe as a different string. Measured 2026-12-01: the relay authenticated with the
# file's value at 13:57Z while the probe, which sourced the same file through bash, answered 50105.
def _env_paths():
    named = [path for path in (os.environ.get("TOYQUANT_ENV_FILE") or "").split(",") if path]
    return named or ["/etc/toyquant/live.env", "secrets/okx-demo.env"]


ENV_FILES = tuple(_env_paths())


def load_credentials():
    """Put the three credentials in the environment from the named files, in order, or say which are missing."""
    if all(os.environ.get(name) for name in CREDENTIAL_NAMES):
        return
    explicit = bool((os.environ.get("TOYQUANT_ENV_FILE") or "").strip())
    unreadable = []
    for path in ENV_FILES:
        try:
            handle = open(path)
        except FileNotFoundError:
            continue
        except PermissionError:
            unreadable.append(path)
            continue
        with handle:
            for line in handle:
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                name, _, value = line.partition("=")
                name = name.strip()
                if name.startswith("export "):
                    name = name[len("export "):].strip()
                value = value.strip().strip('"').strip("'")
                if explicit:
                    # The unit's own order: a later file's line wins.
                    os.environ[name] = value
                else:
                    # The checkout fallback never overrides the host's file.
                    os.environ.setdefault(name, value)
        if not explicit and all(os.environ.get(name) for name in CREDENTIAL_NAMES):
            return
    if all(os.environ.get(name) for name in CREDENTIAL_NAMES):
        return
    missing = [name for name in CREDENTIAL_NAMES if not os.environ.get(name)]
    hint = ""
    if unreadable:
        hint = f"\n  {unreadable[0]} exists but is not readable by this user: run this with sudo."
    raise SystemExit("okx_probe: the venue credentials are not set: " + ", ".join(missing)
                     + "\n  put them in " + " or ".join(ENV_FILES) + " as KEY=value lines" + hint)


def request(method, path, body=""):
    key = os.environ["TOYQUANT_API_KEY"]
    secret = os.environ["TOYQUANT_API_SECRET"]
    passphrase = os.environ["TOYQUANT_PASSPHRASE"]
    now = datetime.now(timezone.utc)
    stamp = now.strftime("%Y-%m-%dT%H:%M:%S.") + f"{now.microsecond // 1000:03d}Z"
    sign = base64.b64encode(
        hmac.new(secret.encode(), (stamp + method.upper() + path + body).encode(), hashlib.sha256).digest()
    ).decode()
    req = urllib.request.Request(
        BASE + path,
        data=body.encode() if body else None,
        method=method.upper(),
        headers={
            "OK-ACCESS-KEY": key,
            "OK-ACCESS-SIGN": sign,
            "OK-ACCESS-TIMESTAMP": stamp,
            "OK-ACCESS-PASSPHRASE": passphrase,
            "Content-Type": "application/json",
            **(dict() if live_account() else {"x-simulated-trading": "1"}),
            "User-Agent": UA,
        },
    )
    simulated = not live_account()
    try:
        with urllib.request.urlopen(req, timeout=15) as answer:
            return json.loads(answer.read().decode())
    except urllib.error.HTTPError as error:
        # The venue's own `code`/`msg` is the judge: 50111 is the key, 50113 the signature, 50105 the passphrase, and a
        # bare `HTTP 401` names none of them. The base, the simulated header and the key's mask say which account and
        # which environment the two lines above were built for.
        body = error.read().decode(errors="replace").strip()[:300]
        print(f"okx_probe: {method.upper()} {BASE}{path} answered {error.code}: {body}", file=sys.stderr)
        print(f"okx_probe: live={live_account()} simulated_header={simulated} base={BASE} "
              f"key={key[:4]}..{key[-4:]} len={len(key)} path={path}", file=sys.stderr)
        raise


def request_with_backoff(method, path, body="", *, fetcher=None, sleep=time.sleep):
    """`request`, retried on the venue's 429 with exponential backoff (1, 2, 4, 8 s; five attempts).

    Only 429 is retried: a refused key, a bad signature or a bad passphrase would be masked by a retry, and the
    error's own body already names it. `fetcher` and `sleep` are injectable so the self-test pins the schedule
    without the network.
    """
    fetch = fetcher or request
    for attempt in range(RETRY_ATTEMPTS):
        try:
            return fetch(method, path, body)
        except urllib.error.HTTPError as error:
            if error.code != 429 or attempt == RETRY_ATTEMPTS - 1:
                raise
            delay = RETRY_BASE_S * (2 ** attempt)
            print(f"okx_probe: {method.upper()} {path} answered 429; retrying in {delay:.0f} s "
                  f"({attempt + 1}/{RETRY_ATTEMPTS - 1})", file=sys.stderr, flush=True)
            sleep(delay)


def emit(payload):
    print(json.dumps(payload, sort_keys=True), flush=True)


def balance():
    data = request("GET", "/api/v5/account/balance").get("data") or [{}]
    for entry in data[0].get("details") or []:
        if entry.get("ccy") == "USDT":
            # `eq` is the number `--starting-cash` is supposed to be; `cashBal` is the same number when nothing is
            # borrowed, which is how the demo account runs.
            return entry.get("eq") or entry.get("cashBal") or "0"
    return "0"


def balance_detail():
    """The USDT row's equity, available balance and frozen amount: the cushion a seat's exposure must fit inside."""
    data = request("GET", "/api/v5/account/balance").get("data") or [{}]
    for entry in data[0].get("details") or []:
        if entry.get("ccy") == "USDT":
            return {"eq": entry.get("eq"), "availBal": entry.get("availBal"), "frozenBal": entry.get("frozenBal")}
    return {"eq": "0", "availBal": "0", "frozenBal": "0"}


def account_config(instrument=None):
    """The account's own permission and margin settings, read-only.

    `perm` is the API key's permission list, `acctLv` the account level, `posMode` the position mode; with an instrument,
    the cross-margin leverage the seat would run at. This is what "can this key trade this contract" is answered with
    before a seat is switched on -- it places nothing.
    """
    cfg = (request("GET", "/api/v5/account/config").get("data") or [{}])[0]
    out = {"perm": cfg.get("perm"), "acctLv": cfg.get("acctLv"), "posMode": cfg.get("posMode"),
           "mgnIsoMode": cfg.get("mgnIsoMode"), "balance": balance_detail()}
    if instrument:
        rows = request("GET", "/api/v5/account/leverage-info?instId=" + instrument + "&mgnMode=cross").get("data") or []
        out["leverage"] = [{"instId": row.get("instId"), "mgnMode": row.get("mgnMode"), "lever": row.get("lever")}
                           for row in rows]
    return out


def positions():
    query = urllib.parse.urlencode({"instId": INST})
    data = request("GET", "/api/v5/account/positions?" + query).get("data") or []
    return [{"instId": row.get("instId"), "pos": row.get("pos"), "avgPx": row.get("avgPx"),
             "upl": row.get("upl"), "mgnMode": row.get("mgnMode")} for row in data]


def pending():
    query = urllib.parse.urlencode({"instType": "SWAP", "instId": INST})
    data = request("GET", "/api/v5/trade/orders-pending?" + query).get("data") or []
    return [{"ordId": row.get("ordId"), "side": row.get("side"), "sz": row.get("sz"),
             "state": row.get("state"), "px": row.get("px")} for row in data]


def funding_bills(begin_ms, end_ms, inst=None):
    """The venue's own funding-fee bill rows for one instrument and window, summed in USD.

    OKX bill type 8 is the funding fee; `balChg` is the signed change to the account balance (negative paid, positive
    received), which is the cash the venue actually booked -- not the engine's ex-funding ledger.  It is the exact
    amount the ledger reconciliation should attribute to funding, and it works for any settlement cadence (NES moved to
    hourly on 2026-12-16 00:00 UTC+8).  A read-only GET of `/api/v5/account/bills`.
    """
    inst = inst or INST
    query = urllib.parse.urlencode({"instType": "SWAP", "instId": inst, "type": "8",
                                    "begin": str(int(begin_ms)), "end": str(int(end_ms)), "limit": "100"})
    rows = request("GET", "/api/v5/account/bills?" + query).get("data") or []
    amount = 0.0
    kept = []
    for row in rows:
        if row.get("instId") not in (None, inst):
            continue
        try:
            value = float(row.get("balChg") or 0.0)
        except (TypeError, ValueError):
            continue
        amount += value
        kept.append({"ts": row.get("ts"), "balChg": row.get("balChg"), "billId": row.get("billId")})
    return {"instId": inst, "usd": round(amount, 8), "count": len(kept), "rows": kept}


def cancel_orders():
    """Cancel every order the venue still lists as pending for INST, one answer per order.

    The ending `stop` and `flatten` do not give: `stop` prints what it could not cancel before its own shutdown
    deadline, and `flatten` closes a position without touching a resting order. A seat restarted on top of a resting
    order carries a quote no process owns -- it fills into a position nothing reconciles. The venue's `orders-pending`
    list is the input rather than a local table, so an order placed by a process that has since exited is still
    cancelled. `answers=0` is a success: the account rested nothing.
    """
    answers = []
    for row in pending():
        body = json.dumps({"instId": INST, "ordId": row["ordId"]})
        payload = request("POST", "/api/v5/trade/cancel-order", body)
        data = (payload.get("data") or [{}])[0]
        answers.append({"ordId": row["ordId"], "code": payload.get("code"), "sCode": data.get("sCode"),
                        "sMsg": data.get("sMsg") or payload.get("msg", "")})
    return answers


def iso_ms(text):
    """An ISO-8601 instant (the `Z` suffix accepted) as epoch milliseconds."""
    from datetime import datetime, timezone
    moment = datetime.fromisoformat(text.replace("Z", "+00:00"))
    if moment.tzinfo is None:
        moment = moment.replace(tzinfo=timezone.utc)
    return int(moment.timestamp() * 1000)


def fills_history(inst, begin_ms, end_ms, step_ms=3_600_000):
    """The venue's own fill records for one instrument over [begin_ms, end_ms], one hourly slice a query.

    Read-only, and the forensics half of a reconciliation break: the engine's order record is truncated at every session
    start, so the venue is the only party that still holds a past window's fills. The endpoint's page is 100 rows and a
    busy seat's day can exceed that, so the range is sliced by the hour (a normal seat stays far inside one page) and
    rows are deduped by tradeId; a slice that still returns a full page prints a warning rather than silently truncating.
    """
    rows, seen = [], set()
    cursor = begin_ms
    while cursor < end_ms:
        stop = min(cursor + step_ms, end_ms)
        query = urllib.parse.urlencode({"instType": "SWAP", "instId": inst, "begin": str(cursor),
                                        "end": str(stop), "limit": "100"})
        payload = request_with_backoff("GET", "/api/v5/trade/fills-history?" + query)
        data = payload.get("data") or []
        if len(data) >= 100:
            print(f"okx_probe: fills {inst} {cursor}-{stop} returned a full page (100); the slice may be truncated",
                  file=sys.stderr)
        for row in data:
            key = row.get("tradeId") or row.get("ordId")
            if key in seen:
                continue
            seen.add(key)
            rows.append({name: row.get(name) for name in
                         ("ts", "ordId", "tradeId", "side", "posSide", "fillSz", "fillPx", "fee", "feeCcy",
                          "execType")})
        cursor = stop
        if cursor < end_ms:
            time.sleep(SLICE_GAP_S)  # the venue's shared rate limit: one slice every 250 ms
    rows.sort(key=lambda row: int(row.get("ts") or 0))
    return rows


def place(side, contracts="1"):
    """One IOC contract at the venue's own touch, which is how a position nobody's ledger knows about gets made.

    An IOC priced at a bid that has moved fills a fraction or nothing, so the answer is read back from the venue rather
    than assumed: `pos` is the contract count (`-1` for one short), and it is the row -- not the size that was asked for
    -- that says how big a break would be.
    """
    ticker_path = "/api/v5/market/ticker?instId=" + INST
    ticker_request = urllib.request.Request(BASE + ticker_path, headers={"User-Agent": UA})
    with urllib.request.urlopen(ticker_request, timeout=15) as answer:
        ticker = json.loads(answer.read().decode())["data"][0]
    price = ticker["bidPx"] if side.upper() == "S" else ticker["askPx"]
    # The venue's own words, not the relay's single letters: `S` is a `sell` here.
    body = json.dumps({"instId": INST, "tdMode": "cross", "side": "sell" if side.upper() == "S" else "buy",
                       "ordType": "ioc", "px": price, "sz": contracts})
    return request("POST", "/api/v5/trade/order", body)


def market(side, contracts="1"):
    """A market order in the venue's own words: it fills or it does not, with no price to go stale on the way."""
    body = json.dumps({"instId": INST, "tdMode": "cross", "side": "sell" if side.upper() == "S" else "buy",
                       "ordType": "market", "sz": contracts})
    return request("POST", "/api/v5/trade/order", body)


def flatten():
    """Close the account's net position at the market, `reduceOnly`, one order per open side.

    The ops workflow's emergency action. `reduceOnly` caps the size at the position, so a stale or rounded reading cannot
    open the opposite one -- which is the failure a hand-typed `market S 3` has. An empty answer means the account was
    already flat, and that is a success with nothing to send.
    """
    answers = []
    for row in positions() or []:
        try:
            contracts = float(row.get("pos", "0") or 0)
        except (TypeError, ValueError):
            continue
        if contracts == 0:
            continue
        body = json.dumps({"instId": INST, "tdMode": "cross",
                           "side": "sell" if contracts > 0 else "buy",
                           "ordType": "market", "sz": f"{abs(contracts):g}", "reduceOnly": True})
        answers.append(request("POST", "/api/v5/trade/order", body))
    return answers


def public_json(path):
    """An unsigned public read, with no demo header: the market data and the instrument table are the same for every
    environment, and `x-simulated-trading` on the instrument list returns only the demo's own subset -- which is how
    `UP-USDT-SWAP` came back as "does not list" while the archive is full of it."""
    req = urllib.request.Request(BASE + path, headers={"User-Agent": UA})
    with urllib.request.urlopen(req, timeout=15) as answer:
        return json.loads(answer.read().decode())


def inst_spec(inst):
    """The tick, the lot and the minimum the venue states for this instrument, which a price has to be on.

    `instIdCode` is here because the venue's newer order operation refuses a placement without it (`50014`), and it is a
    number the venue assigns rather than one anybody remembers: the operator reads it from this call and puts it in
    `RELAY_ORDER_INST_CODE`, which is why `spec` prints it rather than only using it internally.
    """
    query = urllib.parse.urlencode({"instType": "SWAP", "instId": inst})
    data = public_json("/api/v5/public/instruments?" + query).get("data") or []
    if not data:
        raise SystemExit(f"the venue does not list {inst}")
    row = data[0]
    # The text as the venue writes it, not only the number: a 0.5 tick is a one-decimal grid and a 0.0001 tick is a
    # four-decimal one, and `log10` cannot tell the two apart.
    return {"instId": row.get("instId"), "tickSz": float(row["tickSz"]), "tickText": row["tickSz"],
            "lotSz": float(row.get("lotSz") or 1), "minSz": float(row.get("minSz") or 0),
            "ctVal": row.get("ctVal"), "ctValCcy": row.get("ctValCcy"),
            "instIdCode": row.get("instIdCode")}


def best_quote(inst):
    """The venue's live top of book, not its 24-hour ticker: a ticker read 700 ms before placement is a price the
    market has left, which is how a `post_only` order priced at the stale ask came back accepted instead of refused."""
    rows = public_json("/api/v5/market/books?instId=" + inst + "&sz=1")["data"][0]
    return float(rows["bids"][0][0]), float(rows["asks"][0][0])


def tunnel(host):
    """One CONNECT tunnel to the venue through the proxy, kept for the whole measurement.

    `urllib` opens a fresh TLS connection per request, so its round trip is a *cold* one: DNS through the proxy, TCP,
    TLS, then the request. A relay that places two orders a second does not pay that per order, so the number a replay's
    `--latency-us` should stand for is the warm one, and this is what makes it measurable rather than argued.
    """
    proxy = urllib.parse.urlsplit(os.environ.get("HTTPS_PROXY") or os.environ.get("https_proxy") or "")
    if proxy.hostname is None:
        connection = http.client.HTTPSConnection(host, 443, timeout=15)
    else:
        connection = http.client.HTTPSConnection(proxy.hostname, proxy.port or 7890, timeout=15)
        connection.set_tunnel(host, 443)
    connection.connect()
    return connection


def signed_headers(method, path, body):
    key = os.environ["TOYQUANT_API_KEY"]
    secret = os.environ["TOYQUANT_API_SECRET"]
    passphrase = os.environ["TOYQUANT_PASSPHRASE"]
    now = datetime.now(timezone.utc)
    stamp = now.strftime("%Y-%m-%dT%H:%M:%S.") + f"{now.microsecond // 1000:03d}Z"
    sign = base64.b64encode(
        hmac.new(secret.encode(), (stamp + method.upper() + path + body).encode(), hashlib.sha256).digest()
    ).decode()
    return {"OK-ACCESS-KEY": key, "OK-ACCESS-SIGN": sign, "OK-ACCESS-TIMESTAMP": stamp,
            "OK-ACCESS-PASSPHRASE": passphrase, "Content-Type": "application/json",
            **(dict() if live_account() else {"x-simulated-trading": "1"}), "User-Agent": UA}


def warm_rtt(connection, inst, rounds, gap_s):
    """The same placement and cancel as `rtt`, on the tunnel that is already open.

    This is the number a relay with a persistent connection actually sees, and it is what a replay's `--latency-us` has
    to stand for; the cold number `rtt` measures answers the different question of what one request costs a client that
    reconnects every time.
    """
    spec = inst_spec(inst)
    lot = one_lot(spec)
    bid, _ask = best_quote(inst)
    resting = on_tick(bid * 0.98, spec)
    place_ms, cancel_ms, codes, leftovers = [], [], {}, []
    for _ in range(rounds):
        body = json.dumps({"instId": inst, "tdMode": "cross", "side": "buy", "ordType": "post_only",
                           "px": resting, "sz": lot})
        headers = signed_headers("POST", "/api/v5/trade/order", body)
        start = time.perf_counter()
        connection.request("POST", "/api/v5/trade/order", body=body, headers=headers)
        payload = json.loads(connection.getresponse().read().decode())
        elapsed = (time.perf_counter() - start) * 1000.0
        row = (payload.get("data") or [{}])[0]
        if payload.get("code") == "0" and row.get("sCode") == "0" and row.get("ordId"):
            place_ms.append(elapsed)
            order_id = row["ordId"]
            cancel_body = json.dumps({"instId": inst, "ordId": order_id})
            headers = signed_headers("POST", "/api/v5/trade/cancel-order", cancel_body)
            start = time.perf_counter()
            connection.request("POST", "/api/v5/trade/cancel-order", body=cancel_body, headers=headers)
            cancel_payload = json.loads(connection.getresponse().read().decode())
            cancel_elapsed = (time.perf_counter() - start) * 1000.0
            cancel_row = (cancel_payload.get("data") or [{}])[0]
            if cancel_payload.get("code") == "0" and cancel_row.get("sCode") == "0":
                cancel_ms.append(cancel_elapsed)
            else:
                leftovers.append(order_id)
        else:
            key = f"{payload.get('code')}/{row.get('sCode')}"
            codes[key] = codes.get(key, 0) + 1
        time.sleep(gap_s)
    swept = 0
    for order_id in leftovers:
        body = json.dumps({"instId": inst, "ordId": order_id})
        headers = signed_headers("POST", "/api/v5/trade/cancel-order", body)
        connection.request("POST", "/api/v5/trade/cancel-order", body=body, headers=headers)
        if json.loads(connection.getresponse().read().decode()).get("code") == "0":
            swept += 1
    emit({"cmd": "warm_rtt", "instId": inst, "rounds": rounds, "lot": lot, "resting_px": resting,
          "place_ms": summary(place_ms), "cancel_ms": summary(cancel_ms), "errors": codes, "swept": swept})
    return 0 if place_ms else 1


def post_on(connection, path, body):
    """One signed request on the kept-alive tunnel, and the wall time of its own round trip."""
    headers = signed_headers("POST", path, body)
    start = time.perf_counter()
    connection.request("POST", path, body=body, headers=headers)
    payload = json.loads(connection.getresponse().read().decode())
    return (time.perf_counter() - start) * 1000.0, payload


def place_post_only(connection, inst, price, lot, resting, codes):
    """A `post_only` buy that has to rest, appended to `resting` when the venue answers with an id."""
    body = json.dumps({"instId": inst, "tdMode": "cross", "side": "buy", "ordType": "post_only",
                       "px": price, "sz": lot})
    _, payload = post_on(connection, "/api/v5/trade/order", body)
    row = (payload.get("data") or [{}])[0]
    if payload.get("code") == "0" and row.get("sCode") == "0" and row.get("ordId"):
        resting.append(row["ordId"])
        return row["ordId"]
    key = f"place {payload.get('code')}/{row.get('sCode')}"
    codes[key] = codes.get(key, 0) + 1
    return None


def cancel_quietly(connection, inst, order_id, resting, codes):
    """A cancel between samples: its own time is not a reading, but a failure is counted."""
    _, payload = post_on(connection, "/api/v5/trade/cancel-order",
                         json.dumps({"instId": inst, "ordId": order_id}))
    row = (payload.get("data") or [{}])[0]
    if payload.get("code") == "0" and row.get("sCode") == "0":
        if order_id in resting:
            resting.remove(order_id)
        return True
    key = f"cancel {payload.get('code')}/{row.get('sCode')}"
    codes[key] = codes.get(key, 0) + 1
    return False


def order_snapshot(inst, order_id):
    """The venue's own answer for one order: its state and its price.

    The price is how an amend is *checked* rather than trusted: an amend the venue acknowledges and does not apply
    would otherwise be read as a fast one.
    """
    query = urllib.parse.urlencode({"instId": inst, "ordId": order_id})
    payload = request("GET", "/api/v5/trade/order?" + query)
    row = (payload.get("data") or [{}])[0]
    return row.get("state") or "?", row.get("px") or ""


def amend_round_trip(connection, inst, rounds, gap_s):
    """Amend against cancel+place, in one process on one kept-alive tunnel.

    The ruler is in this module's docstring and it was written before the run: an amend that lands inside the
    single-round-trip band -- 75 to 85 ms here, where a placement is 77.5 ms and a cancel 78.0 -- halves a repricing
    decision and removes the moment the level has no quote in it. Above the band the venue is charging the amend a
    second round trip somewhere, and the direction stays unbuilt. The two legs alternate which goes first, so drift in
    the link over the run cannot favour either, and every price is two percent under the best bid, where a
    `post_only` order has to rest: a fill is not part of this measurement.
    """
    spec = inst_spec(inst)
    lot = one_lot(spec)
    bid, _ask = best_quote(inst)
    # Both prices from one integer tick count: a half-tick lands on a rounding boundary, where `round` answers to
    # even, and the target then comes out equal to the start -- which times an amend that asks for the price the
    # order already has. Measured once that way: it reads 82.6 ms and means nothing.
    start_tick = round(bid * 0.98 / spec["tickSz"])
    from_px = on_tick(start_tick * spec["tickSz"], spec)
    to_px = on_tick((start_tick + 1) * spec["tickSz"], spec)
    if to_px == from_px:
        raise SystemExit(f"{inst}: the amend target equals the start ({from_px}); a probe that asks for the same "
                         f"price times nothing")
    amend_ms, cancel_ms, place_ms, cancel_place_ms = [], [], [], []
    codes = {}
    states = {}
    moved, not_moved, declined = 0, 0, 0
    resting = []
    try:
        for round_index in range(rounds):
            legs = ("amend", "cancel_place") if round_index % 2 == 0 else ("cancel_place", "amend")
            for leg in legs:
                order_id = place_post_only(connection, inst, from_px, lot, resting, codes)
                if order_id is None:
                    continue
                if leg == "amend":
                    elapsed, payload = post_on(
                        connection, "/api/v5/trade/amend-order",
                        json.dumps({"instId": inst, "ordId": order_id, "newPx": to_px}))
                    row = (payload.get("data") or [{}])[0]
                    if payload.get("code") == "0" and row.get("sCode") == "0":
                        amend_ms.append(elapsed)
                        state, price = order_snapshot(inst, order_id)
                        if price == to_px:
                            moved += 1
                        else:
                            not_moved += 1
                        if state != "live":
                            states[state] = states.get(state, 0) + 1
                    else:
                        declined += 1
                        key = f"amend {payload.get('code')}/{row.get('sCode')}"
                        codes[key] = codes.get(key, 0) + 1
                    cancel_quietly(connection, inst, order_id, resting, codes)
                else:
                    cancel_elapsed, cancel_payload = post_on(
                        connection, "/api/v5/trade/cancel-order",
                        json.dumps({"instId": inst, "ordId": order_id}))
                    cancel_row = (cancel_payload.get("data") or [{}])[0]
                    cancel_ok = cancel_payload.get("code") == "0" and cancel_row.get("sCode") == "0"
                    if cancel_ok:
                        resting.remove(order_id)
                    else:
                        key = f"cancel {cancel_payload.get('code')}/{cancel_row.get('sCode')}"
                        codes[key] = codes.get(key, 0) + 1
                    place_elapsed, place_payload = post_on(
                        connection, "/api/v5/trade/order",
                        json.dumps({"instId": inst, "tdMode": "cross", "side": "buy", "ordType": "post_only",
                                    "px": to_px, "sz": lot}))
                    place_row = (place_payload.get("data") or [{}])[0]
                    place_ok = (place_payload.get("code") == "0" and place_row.get("sCode") == "0" and
                                bool(place_row.get("ordId")))
                    if place_ok:
                        resting.append(place_row["ordId"])
                    else:
                        key = f"place {place_payload.get('code')}/{place_row.get('sCode')}"
                        codes[key] = codes.get(key, 0) + 1
                    if cancel_ok and place_ok:
                        cancel_ms.append(cancel_elapsed)
                        place_ms.append(place_elapsed)
                        cancel_place_ms.append(cancel_elapsed + place_elapsed)
                        cancel_quietly(connection, inst, place_row["ordId"], resting, codes)
            time.sleep(gap_s)
    finally:
        # Nothing the probe placed may outlive it: a stray quote is a position waiting to happen.
        swept = 0
        for order_id in list(resting):
            if cancel_quietly(connection, inst, order_id, resting, codes):
                swept += 1
        swept_failed = len(resting)
    emit({"cmd": "amend", "instId": inst, "rounds": rounds, "lot": lot,
          "from_px": from_px, "to_px": to_px,
          "amend_ms": summary(amend_ms), "cancel_place_ms": summary(cancel_place_ms),
          "cancel_ms": summary(cancel_ms), "place_ms": summary(place_ms),
          "amended_and_moved": moved, "amend_not_moved": not_moved, "amend_declined": declined,
          "amend_states": states, "errors": codes, "swept": swept, "swept_failed": swept_failed})
    return 0 if amend_ms else 1


def timed(method, path, body=""):
    """One signed request and the wall-clock time it took, in milliseconds.

    `perf_counter` rather than the wall clock, because the answer's own timestamp is the venue's clock and this is the
    round trip: the interval from the last byte leaving this process to the first byte of the reply arriving.
    """
    start = time.perf_counter()
    payload = request(method, path, body)
    return (time.perf_counter() - start) * 1000.0, payload


def on_tick(price, spec):
    """The nearest price on the instrument's grid, formatted the way the venue states its tick."""
    decimals = len(spec["tickText"].split(".")[1]) if "." in spec["tickText"] else 0
    return f"{round(price / spec['tickSz']) * spec['tickSz']:.{decimals}f}"


def percentile(values, share):
    ordered = sorted(values)
    index = min(len(ordered) - 1, max(0, int(round(share / 100.0 * (len(ordered) - 1)))))
    return round(ordered[index], 1)


def summary(values):
    if not values:
        return {"n": 0}
    return {"n": len(values), "p50": percentile(values, 50), "p95": percentile(values, 95),
            "min": round(min(values), 1), "max": round(max(values), 1)}


def one_lot(spec):
    return f"{max(spec['minSz'], spec['lotSz']):g}"


def order_state(inst, order_id):
    """The venue's word on one order: `live`, `filled`, `canceled`, or the code of a question it would not answer.

    This is where a `post_only` decline actually appears. The venue accepts a crossing post-only order with an `ordId`
    and *then* cancels it, so the placement reply says `code=0` and the decline is a state on the orders channel -- the
    same shape the engine's `post_only_cancels` counts. Counting the placement reply as an acceptance is how a probe
    reports 0 refusals on orders the venue refused.
    """
    query = urllib.parse.urlencode({"instId": inst, "ordId": order_id})
    payload = request("GET", "/api/v5/trade/order?" + query)
    row = (payload.get("data") or [{}])[0]
    return row.get("state") or f"code={payload.get('code')}/sCode={row.get('sCode')}"


def rtt(inst, rounds, gap_s, touch=False):
    """Round-trip time for a post-only placement and its cancel, and the venue's refusal rate for a crossing one.

    The price used for the measured leg is two percent below the best bid, so the order cannot be marketable and the
    venue has to answer with an `ordId` rather than a decline; that makes the interval the placement's, not a refusal's.
    The crossing leg is the same order priced at the ask, which `post_only` forbids: the venue's non-zero `sCode` is the
    decline this repository counts as `post_only_cancels`, so the second number is measured rather than assumed.
    """
    spec = inst_spec(inst)
    lot = one_lot(spec)
    bid, ask = best_quote(inst)
    resting = on_tick(bid * 0.98, spec)
    place_ms, cancel_ms, codes = [], [], {}
    leftovers = []
    for _ in range(rounds):
        body = json.dumps({"instId": inst, "tdMode": "cross", "side": "buy", "ordType": "post_only",
                           "px": resting, "sz": lot})
        elapsed, payload = timed("POST", "/api/v5/trade/order", body)
        row = (payload.get("data") or [{}])[0]
        key = f"{payload.get('code')}/{row.get('sCode')}"
        if payload.get("code") == "0" and row.get("sCode") == "0" and row.get("ordId"):
            place_ms.append(elapsed)
            order_id = row["ordId"]
            cancel_elapsed, cancel_payload = timed(
                "POST", "/api/v5/trade/cancel-order", json.dumps({"instId": inst, "ordId": order_id}))
            cancel_row = (cancel_payload.get("data") or [{}])[0]
            if cancel_payload.get("code") == "0" and cancel_row.get("sCode") == "0":
                cancel_ms.append(cancel_elapsed)
            else:
                codes["cancel " + f"{cancel_payload.get('code')}/{cancel_row.get('sCode')}"] = \
                    codes.get("cancel " + f"{cancel_payload.get('code')}/{cancel_row.get('sCode')}", 0) + 1
                leftovers.append(order_id)
        else:
            codes[key] = codes.get(key, 0) + 1
        time.sleep(gap_s)

    # The crossing leg: the same shape priced one tick *through* the ask, which `post_only` has to refuse.
    #
    # The refusal arrives as an accepted order that the venue then cancels, so the classification is the order's state
    # a second later -- `canceled` is a decline, `filled` is a venue that filled a taker anyway (which is what a demo
    # matching engine does when it ignores the flag), and `live` is a quote that rested because the book had moved.
    crossing = {"declined": 0, "filled": 0, "rested": 0, "unanswered": 0}
    crossing_codes = {}
    refused_codes = {}
    for _ in range(rounds):
        # Two probes, and they answer different questions. `--touch` quotes where the strategy quotes, so the order is
        # marketable only when the book moved inside the round trip: its decline rate is the stale-on-arrival rate under
        # this link, which is the number a `post_only` quote pays for a slow route. The default prices it one tick
        # through the ask, which asks the venue the same question with nothing left to chance -- and at 580 ms it
        # mostly answers "the price is stale", because five of six such orders rested instead of crossing.
        price = on_tick(bid, spec) if touch else on_tick(ask + spec["tickSz"], spec)
        body = json.dumps({"instId": inst, "tdMode": "cross", "side": "buy", "ordType": "post_only",
                           "px": price, "sz": lot})
        _, payload = timed("POST", "/api/v5/trade/order", body)
        row = (payload.get("data") or [{}])[0]
        if payload.get("code") == "0" and row.get("sCode") == "0" and row.get("ordId"):
            time.sleep(1.0)
            state = order_state(inst, row["ordId"])
            if state in ("canceled", "partially_filled_then_canceled"):
                crossing["declined"] += 1
            elif state.startswith("filled"):
                crossing["filled"] += 1
            elif state == "live":
                crossing["rested"] += 1
                leftovers.append(row["ordId"])
            else:
                crossing["unanswered"] += 1
                crossing_codes[state] = crossing_codes.get(state, 0) + 1
            if state not in ("live", "canceled", "filled", "partially_filled"):
                refused_codes[state] = refused_codes.get(state, 0) + 1
        else:
            key = f"{payload.get('code')}/{row.get('sCode')}"
            crossing_codes[key] = crossing_codes.get(key, 0) + 1
            refused_codes[key] = refused_codes.get(key, 0) + 1

    swept = 0
    for order_id in leftovers:
        if not order_id:
            continue
        payload = request("POST", "/api/v5/trade/cancel-order", json.dumps({"instId": inst, "ordId": order_id}))
        if payload.get("code") == "0":
            swept += 1

    emit({"cmd": "rtt", "probe": "touch" if touch else "through_ask", "instId": inst, "rounds": rounds,
          "lot": lot, "resting_px": resting,
          "place_ms": summary(place_ms), "cancel_ms": summary(cancel_ms),
          "crossing": dict(crossing, codes=crossing_codes), "placement_errors": refused_codes,
          "errors": codes, "swept": swept, "swept_failed": len(leftovers) - swept})
    return 0 if place_ms else 1


def self_test():
    """The backoff schedule and its two refusals, without the network: 429 retried 1/2/4/8 s, everything else raised."""
    calls, delays = [], []
    answers = [urllib.error.HTTPError(BASE + "/x", 429, "Too Many Requests", None, None),
               urllib.error.HTTPError(BASE + "/x", 429, "Too Many Requests", None, None), {"code": "0", "data": []}]

    def fake_fetch(method, path, body=""):
        calls.append((method, path))
        answer = answers[len(calls) - 1] if len(calls) <= len(answers) else answers[-1]
        if isinstance(answer, Exception):
            raise answer
        return answer

    assert request_with_backoff("GET", "/x", fetcher=fake_fetch, sleep=delays.append) == {"code": "0", "data": []}
    assert delays == [1.0, 2.0], delays
    assert len(calls) == 3, calls
    # A non-429 is a configuration error: one call and the error out.
    refused = []
    try:
        request_with_backoff("GET", "/x", fetcher=lambda m, p, b="": (refused.append(1), (_ for _ in ()).throw(
            urllib.error.HTTPError(BASE + "/x", 401, "Unauthorized", None, None)))[1], sleep=lambda s: None)
    except urllib.error.HTTPError as error:
        assert error.code == 401 and len(refused) == 1, error
    else:
        raise AssertionError("a 401 was swallowed")
    # The last attempt re-raises rather than returning nothing.
    attempts = []
    try:
        request_with_backoff("GET", "/x", fetcher=lambda m, p, b="": (attempts.append(1), (_ for _ in ()).throw(
            urllib.error.HTTPError(BASE + "/x", 429, "Too Many Requests", None, None)))[1], sleep=lambda s: None)
    except urllib.error.HTTPError as error:
        assert error.code == 429 and len(attempts) == RETRY_ATTEMPTS, (error, len(attempts))
    else:
        raise AssertionError("the final 429 was swallowed")
    # Funding bills: type 8 rows for the instrument sum the venue's signed balance change (negative paid, positive
    # received); a row for another instrument is excluded rather than summed into ours.
    saved_request, saved_inst = globals()["request"], INST
    try:
        globals()["request"] = lambda method, path, body="": {"code": "0", "data": [
            {"instId": saved_inst, "balChg": "-0.25", "ts": "1"},
            {"instId": saved_inst, "balChg": "0.10", "ts": "2"},
            {"instId": "OTHER-USDT-SWAP", "balChg": "99", "ts": "3"}]}
        bills = funding_bills(1, 2, saved_inst)
        assert abs(bills["usd"] + 0.15) < 1e-12 and bills["count"] == 2, bills
    finally:
        globals()["request"] = saved_request
    print(f"okx_probe self-test OK (429 backoff 1/2/4/8 s over {RETRY_ATTEMPTS} attempts, a 401 raises at once, the "
          f"last 429 raises; funding bills sum signed balChg and skip other instruments; fills slices are "
          f"{SLICE_GAP_S:.2f} s apart)")
    return 0


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "self-test":
        return self_test()
    load_credentials()
    command = sys.argv[1] if len(sys.argv) > 1 else "all"
    if command in ("equity", "all"):
        emit({"cmd": "equity", "ccy": "USDT", "eq": balance()})
    if command in ("position", "all"):
        emit({"cmd": "position", "instId": INST, "rows": positions()})
    if command in ("pending", "all"):
        emit({"cmd": "pending", "instId": INST, "rows": pending()})
    if command == "funding":
        begin = int(sys.argv[2]) if len(sys.argv) > 2 else 0
        end = int(sys.argv[3]) if len(sys.argv) > 3 else int(time.time() * 1000)
        emit({"cmd": "funding", **funding_bills(begin, end)})
        return 0
    if command in ("order", "market"):
        side = sys.argv[2] if len(sys.argv) > 2 else "S"
        contracts = sys.argv[3] if len(sys.argv) > 3 else "1"
        answer_json = place(side, contracts) if command == "order" else market(side, contracts)
        data = (answer_json.get("data") or [{}])[0]
        emit({"cmd": command, "side": side.upper(), "sz": contracts, "code": answer_json.get("code"),
              "sCode": data.get("sCode"), "sMsg": data.get("sMsg"), "ordId": data.get("ordId")})
        return 0 if answer_json.get("code") == "0" and data.get("sCode") == "0" else 1
    if command == "flatten":
        # The ops workflow's emergency exit: what the venue holds, closed at the market with `reduceOnly`, one answer
        # per order. `orders=0` means the account was already flat and nothing was sent.
        answers = flatten()
        emit({"cmd": "flatten", "instId": INST, "orders": len(answers),
              "codes": [answer.get("code") for answer in answers],
              "sCodes": [((answer.get("data") or [{}])[0].get("sCode")) for answer in answers],
              "messages": [((answer.get("data") or [{}])[0].get("sMsg") or answer.get("msg", "")) for answer in answers]})
        # The top-level code is the request's; the venue's own per-order verdict is sCode, and a reduceOnly order it
        # refuses leaves the position open behind a green action (2026-12-11 audit). Mirrors `place` and `cancel`.
        return 0 if all(answer.get("code") == "0" and ((answer.get("data") or [{}])[0].get("sCode") in (None, "0"))
                        for answer in answers) else 1
    if command == "cancel":
        # The action after a stop that left a resting order: cancel what the venue lists, then read `pending` again.
        # `answers=0` means the account rested nothing, which is the same success `flatten`'s `orders=0` is.
        answers = cancel_orders()
        emit({"cmd": "cancel", "instId": INST, "answers": len(answers),
              "ordIds": [answer.get("ordId") for answer in answers],
              "codes": [answer.get("code") for answer in answers],
              "sCodes": [answer.get("sCode") for answer in answers],
              "messages": [answer.get("sMsg") for answer in answers]})
        return 0 if all(answer.get("code") == "0" and answer.get("sCode") in (None, "0")
                        for answer in answers) else 1
    if command == "fills":
        # The venue's own fills over an explicit range: one CSV row a fill, then a summary line. `net_contracts` is the
        # signed sum of the fills (buy positive, sell negative) -- the number a break is compared with, beside the
        # engine's own ledger position in the same contract unit.
        if len(sys.argv) < 4:
            raise SystemExit("okx_probe: fills needs BEGIN and END, ISO-8601 UTC instants (e.g. 2026-12-09T06:00:00Z)")
        begin_ms, end_ms = iso_ms(sys.argv[2]), iso_ms(sys.argv[3])
        if end_ms <= begin_ms:
            raise SystemExit("okx_probe: fills' END must be after BEGIN")
        rows = fills_history(INST, begin_ms, end_ms)
        print("ts,ordId,tradeId,side,posSide,fillSz,fillPx,fee,feeCcy,execType")
        net = fee_total = 0.0
        for row in rows:
            try:
                size = float(row.get("fillSz") or 0)
            except ValueError:
                size = 0.0
            if row.get("side") == "buy":
                net += size
            elif row.get("side") == "sell":
                net -= size
            try:
                fee_total += float(row.get("fee") or 0)
            except ValueError:
                pass
            print(",".join(str(row.get(name, "")) for name in
                           ("ts", "ordId", "tradeId", "side", "posSide", "fillSz", "fillPx", "fee", "feeCcy",
                            "execType")))
        emit({"cmd": "fills", "instId": INST, "begin": sys.argv[2], "end": sys.argv[3], "n": len(rows),
              "net_contracts": net, "fee": fee_total})
        return 0
    if command == "config":
        instrument = sys.argv[2] if len(sys.argv) > 2 else ""
        emit({"cmd": "config", "instId": instrument or None, **account_config(instrument or None)})
        return 0
    if command == "spec":
        instrument = sys.argv[2] if len(sys.argv) > 2 else INST
        spec = inst_spec(instrument)
        emit({"cmd": "spec", **spec})
        # The one derived number an operator needs: what one contract is in engine units, which is what `order_size`
        # and `inventory_limit` in `/etc/toyquant/live.yaml` are counted in. The scale is the engine's own (1e6), and it
        # has to match `RELAY_QUANTITY_SCALE` in `/etc/toyquant/live.env`.
        scale = 1000000
        print(f"{spec['instId']}: tick {spec['tickText']} lot {spec['lotSz']:g} min {spec['minSz']:g} "
              f"ctVal {spec['ctVal']} {spec['ctValCcy'] or ''} instIdCode {spec['instIdCode']}", flush=True)
        print(f"one contract = {float(spec['ctVal']) * scale:,.0f} engine units "
              f"(ctVal x quantity_scale {scale:,})", flush=True)
        return 0
    if command == "rtt":
        instrument = sys.argv[2] if len(sys.argv) > 2 else INST
        rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 12
        gap = float(sys.argv[4]) if len(sys.argv) > 4 else 0.25
        return rtt(instrument, rounds, gap)
    if command in ("touch",):
        instrument = sys.argv[2] if len(sys.argv) > 2 else INST
        rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 12
        gap = float(sys.argv[4]) if len(sys.argv) > 4 else 0.25
        return rtt(instrument, rounds, gap, touch=True)
    if command == "warm":
        instrument = sys.argv[2] if len(sys.argv) > 2 else INST
        rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 12
        gap = float(sys.argv[4]) if len(sys.argv) > 4 else 0.25
        connection = tunnel(urllib.parse.urlsplit(BASE).hostname)
        try:
            return warm_rtt(connection, instrument, rounds, gap)
        finally:
            connection.close()
    if command == "amend":
        instrument = sys.argv[2] if len(sys.argv) > 2 else INST
        rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 12
        gap = float(sys.argv[4]) if len(sys.argv) > 4 else 0.25
        connection = tunnel(urllib.parse.urlsplit(BASE).hostname)
        try:
            return amend_round_trip(connection, instrument, rounds, gap)
        finally:
            connection.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
