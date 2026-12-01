#!/usr/bin/env python3
"""P2: a stateful stop, measured on the real binary -- one resting order, SIGTERM, and the four lines.

Why this exists. The measured failure of 2026-12-01 (04:32 and 07:58) was a stop that printed
`[SHUTDOWN] step=record` and no step after it, then died at `TimeoutStopSec=25` with its orders still at the
venue. The machine's own tests could not see it: `session_shutdown_test` drives the state machine, and the
state machine was never the defect -- the session drove it without arming it. So the fix is only proved by
driving the real binary the way the unit does, and this script is that driver:

    start the engine in `ws` mode with live orders   (the unit's own invocation)
    let the strategy rest an order at a venue        (`venue_relay.py --simulate-orders`, no key, no network)
    send SIGTERM                                     (what `systemctl stop` sends)
    read back the four claims of the bar             (exit 0, under 5 s, the steps, the venue holding nothing)

The market leg is a fixture on loopback that speaks the relay's own protocol: one book snapshot, then
silence. That is deliberate -- a stop that waits for the next market tick is the failure this measures, and
a quiet market is the case where it must still happen. The order leg is the relay's simulated venue, so the
whole check needs no credential, no host and no window.

Exit 0 only when every claim holds; the verdict line is the last thing printed.
"""

import argparse
import importlib.util
import os
import queue
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# 5 s is the bar the handoff names, and it is a fifth of the unit's 25 s, so a stop that passes here has
# every margin the host needs.
STOP_BUDGET_MS = 5000


def load_relay():
    """The relay's own primitives, so the fixture cannot drift from the protocol the engine reads."""
    path = Path(__file__).with_name("venue_relay.py")
    spec = importlib.util.spec_from_file_location("venue_relay", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class MarketFixture(threading.Thread):
    """The market leg, held open: one book snapshot, then silence until the script lets go.

    A snapshot is eight columns per row (`exchange,symbol,exchange_ts,local_ts,is_snapshot,side,price,amount`),
    and every row of one snapshot shares `local_ts`, which is what makes it one batch in the engine
    (`src/market/ws_feed.cpp`). The order leg is the simulated venue, so a price here is only a decision input.
    """

    def __init__(self, relay, symbol, mid):
        super().__init__(daemon=True)
        self.relay = relay
        self.symbol = symbol
        self.mid = mid
        self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(1)
        self.port = self.listener.getsockname()[1]
        self.served = threading.Event()
        self.release = threading.Event()

    def rows(self):
        # Trades first: `active_l2` holds its quotes until it has seen 16 prints and two views
        # (`make_active_l2_config`), and a book with no tape never reaches the warmup. A trade row is seven fields,
        # a depth row eight.
        ts = int(time.time() * 1000)
        trades = [
            f"okx,{self.symbol},{ts - 16 + index},{index + 1},{'buy' if index % 2 else 'sell'},{self.mid},10000\n"
            for index in range(16)
        ]
        # Then three batches, because the engine flushes a batch when the *next* one starts: a snapshot alone stays
        # pending in the producer and the strategy never sees a market to quote on. The two updates after it are
        # what deliver the snapshot and then a view of their own; after the third batch the socket goes quiet.
        # The engine's price grid: BTC-USDT-SWAP ticks at 0.1, five levels a side.
        snapshot = []
        for level in range(5):
            bid = round(self.mid - 0.1 * (level + 1), 4)
            ask = round(self.mid + 0.1 * (level + 1), 4)
            snapshot.append(f"okx,{self.symbol},{ts},{ts},1,bid,{bid},{100_000_000}\n")
            snapshot.append(f"okx,{self.symbol},{ts},{ts},1,ask,{ask},{100_000_000}\n")
        first_bid = round(self.mid - 0.1, 4)
        return [
            (trades, 0.05),
            (snapshot, 0.05),
            ([f"okx,{self.symbol},{ts + 1},{ts + 1},0,bid,{first_bid},{90_000_000}\n"], 0.05),
            ([f"okx,{self.symbol},{ts + 2},{ts + 2},0,bid,{first_bid},{80_000_000}\n"], 0.0),
        ]

    def run(self):
        try:
            conn, _ = self.listener.accept()
        except OSError:
            return
        try:
            if not self.relay.server_handshake(conn):
                return
            conn.sendall(self.relay.encode_frame(self.relay.TRADE_HEADER.encode()))
            conn.sendall(self.relay.encode_frame(self.relay.DEPTH_HEADER.encode()))
            for group, pause in self.rows():
                for row in group:
                    conn.sendall(self.relay.encode_frame(row.encode()))
                if pause:
                    time.sleep(pause)
            self.served.set()
            # Silence, not a close: the engine must keep running with a book it saw once, which is the
            # quiet market a stop has to survive. The socket closes only when the script is done.
            self.release.wait()
        except OSError:
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass
            self.listener.close()


class Lines:
    """A child's stdout, echoed and kept: the relay prints the port and its own shutdown line there."""

    def __init__(self, stream, echo=True):
        self.lines = []
        self.lock = threading.Lock()
        self.echo = echo
        self.thread = threading.Thread(target=self._read, args=(stream,), daemon=True)
        self.thread.start()

    def _read(self, stream):
        for line in stream:
            line = line.rstrip("\n")
            with self.lock:
                self.lines.append(line)
            if self.echo:
                print(f"  {line}", flush=True)

    def wait_for(self, needle, timeout):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            with self.lock:
                found = [line for line in self.lines if needle in line]
                if found:
                    return found[-1]
            if not self.thread.is_alive():
                return None
            time.sleep(0.02)
        with self.lock:
            found = [line for line in self.lines if needle in line]
        return found[-1] if found else None

    def snapshot(self):
        with self.lock:
            return list(self.lines)


def read_orders(path):
    """The order record's rows, or [] while the file is absent or half-written."""
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return []
    rows = []
    for line in text.splitlines()[1:]:
        fields = line.split(",")
        if len(fields) >= 2:
            rows.append(fields)
    return rows


def wait_for_order(path, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        for fields in read_orders(path):
            if fields[1] == "order":
                return fields
        time.sleep(0.02)
    return None


def main():
    parser = argparse.ArgumentParser(description="P2: one resting order, SIGTERM, and the four lines.")
    parser.add_argument("--binary", default=str(ROOT / "out/build/linux-debug/toy_quant"))
    parser.add_argument("--symbol", default="BTC-USDT-SWAP")
    parser.add_argument("--strategy", default="active_l2")
    parser.add_argument("--mid", type=float, default=6421.1, help="the fixture book's midpoint")
    parser.add_argument("--order-wait", type=float, default=20.0, help="seconds to wait for the first resting order")
    parser.add_argument("--keep", action="store_true", help="keep the temporary directory even on success")
    args = parser.parse_args()

    binary = Path(args.binary)
    if not binary.is_file():
        print(f"[STOP-SMOKE] verdict=fail reason=binary-missing path={binary}", flush=True)
        return 2
    relay_path = Path(__file__).with_name("venue_relay.py")
    work = Path(tempfile.mkdtemp(prefix="tq-stop-smoke-"))
    prefix = work / "session"
    engine_log = work / "engine.log"
    market = None
    order_relay = None
    engine = None
    order_lines = None
    problems = []
    stop_ms = None
    exit_code = None
    placed = None
    cancels = 0
    venue_working = "absent"

    try:
        relay = load_relay()
        market = MarketFixture(relay, args.symbol, args.mid)
        market.start()

        # The order leg: the relay's simulated venue, no key and no network. Port 0, then the port it printed,
        # so the script never guesses a free one.
        order_relay = subprocess.Popen(
            [sys.executable, str(relay_path), "--simulate-orders", "--order-listen", "127.0.0.1:0",
             "--instrument", args.symbol],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
        order_lines = Lines(order_relay.stdout)
        listening = order_lines.wait_for("order channel listening on", 10.0)
        if listening is None:
            problems.append("the simulated venue never listened")
            raise SystemExit(1)
        order_port = listening.rsplit(":", 1)[1].strip()

        # The unit's own invocation: `ws`, live orders, the simulated venue as the order leg, and a record so
        # the evidence is a file rather than a recalled screen.
        command = [
            str(binary), "ws", f"127.0.0.1:{market.port}", args.symbol, args.strategy, "1000000", "prorata",
            "--fast-validation", "--starting-cash=1000", "--base-spread-ticks=40",
            "--order-size=20000", "--inventory-limit=100000", "--max-exposure-usd=1000",
            "--live-orders", f"--venue-endpoint=127.0.0.1:{order_port}", "--venue-max-orders=100",
            f"--record={prefix}", f"--record-orders={prefix}",
        ]
        print(f"[STOP-SMOKE] engine={args.symbol} market_port={market.port} order_port={order_port} "
              f"work={work}", flush=True)
        with open(engine_log, "w", encoding="utf-8") as log:
            engine = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, text=True)

        if not market.served.wait(args.order_wait):
            problems.append("the engine never connected to the market leg")
            raise SystemExit(1)

        placed = wait_for_order(prefix.with_name(prefix.name + "_orders.csv"), args.order_wait)
        if placed is None:
            problems.append("no order was placed inside the wait: the strategy never quoted")
            raise SystemExit(1)
        # The id is the record's third column; it is what the cancel has to name.
        order_id = placed[2]
        print(f"[STOP-SMOKE] resting order_id={order_id} side={placed[4]} price={placed[5]}", flush=True)

        # The signal the unit sends, and the clock that judges it.
        started = time.monotonic()
        engine.send_signal(signal.SIGTERM)
        try:
            exit_code = engine.wait(timeout=30)
        except subprocess.TimeoutExpired:
            problems.append("the engine did not exit within 30 s of SIGTERM")
            engine.kill()
            engine.wait()
            exit_code = engine.returncode
        stop_ms = int((time.monotonic() - started) * 1000)

        log = engine_log.read_text(encoding="utf-8", errors="replace")
        for needle in ("[SHUTDOWN] step=record", "[SHUTDOWN] step=done", "[RECON] at=end"):
            if needle not in log:
                problems.append(f"the engine log has no {needle}")
        # The engine's own count of what it sent, from the line that closes the sequence.
        for line in log.splitlines():
            if line.startswith("[SHUTDOWN] step=done"):
                for token in line.split():
                    if token.startswith("cancels="):
                        cancels = int(token.split("=", 1)[1])
        if cancels < 1:
            problems.append("the shutdown closed without sending a cancel")
        if exit_code != 0:
            problems.append(f"the engine exited {exit_code}, not 0")
        if stop_ms is not None and stop_ms > STOP_BUDGET_MS:
            problems.append(f"the stop took {stop_ms} ms, over the {STOP_BUDGET_MS} ms bar")

        # The venue's own half: the relay's controller runs on the engine's disconnect and says what it still
        # held. `working=0` is the order being gone at the venue, not only in the engine's table.
        try:
            order_relay.wait(timeout=10)
        except subprocess.TimeoutExpired:
            problems.append("the simulated venue did not exit after the engine")
        closing = order_lines.wait_for("[SHUTDOWN] step=", 2.0)
        if closing is None:
            problems.append("the venue printed no shutdown line")
        else:
            for token in closing.split():
                if token.startswith("working="):
                    venue_working = token.split("=", 1)[1]
            if venue_working != "0":
                problems.append(f"the venue still held {venue_working} order(s)")
        if not any(fields[1] == "cancel" and fields[2] == order_id for fields in read_orders(
                prefix.with_name(prefix.name + "_orders.csv"))):
            problems.append(f"the record has no cancel for order {order_id}")
    except SystemExit:
        pass
    except BaseException as error:  # noqa: BLE001 -- a harness must report, not traceback over the verdict
        problems.append(f"{type(error).__name__}: {error}")
    finally:
        if market is not None:
            market.release.set()
        for child in (engine, order_relay):
            if child is not None and child.poll() is None:
                child.terminate()
                try:
                    child.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    child.kill()

    if problems:
        print("[STOP-SMOKE] problems:", flush=True)
        for problem in problems:
            print(f"  - {problem}", flush=True)
        try:
            tail = engine_log.read_text(encoding="utf-8", errors="replace").splitlines()[-25:]
            print("[STOP-SMOKE] engine log (tail):", flush=True)
            for line in tail:
                print(f"  {line}", flush=True)
        except OSError:
            pass
        print(f"[STOP-SMOKE] verdict=fail stop_ms={stop_ms} exit={exit_code} cancels={cancels} "
              f"venue_working={venue_working} work={work}", flush=True)
        return 1

    if not args.keep:
        shutil.rmtree(work, ignore_errors=True)
    print(f"[STOP-SMOKE] verdict=pass stop_ms={stop_ms} exit={exit_code} cancels={cancels} "
          f"venue_working={venue_working} shutdown=record,done recon=at=end", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
