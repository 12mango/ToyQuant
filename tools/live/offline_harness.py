#!/usr/bin/env python3
"""Offline fake venue + market fixture for the Phase 2 reload and D7 stop drills (no key, no network, no host).

Two threads with the engine's own wire shapes:
  * `MarketFixture` -- the market leg on loopback: the relay's frame protocol, 16 warm-up trades, a snapshot, then
    a periodic incremental update so the engine keeps producing views (a reload's requote needs a view to land on);
  * `FakeOrderVenue` -- the order leg: the engine's line protocol (`ORDER/CLOSE/CANCEL` and the three queries), with
    explicit fill control (a fill on the first order for the position-carrying drill, or no fills at all for the
    reload drill), a position the venue *holds* rather than a silence, and PENDING/position answers the end recon
    can compare against.

The market leg reuses `venue_relay`'s own handshake and frame encoding so the fixture cannot drift from the protocol
the engine reads. The order leg is deliberately a pure-Python venue: the drill controls exactly when a fill happens
and can answer the end-of-run query with a chosen position, which is what makes the D7 carried-position stop and the
POSITION-mismatch dirty-lock cases deterministic.
"""
from __future__ import annotations

import importlib.util
import socket
import threading
import time
from pathlib import Path


def load_relay():
    path = Path(__file__).with_name("venue_relay.py")
    spec = importlib.util.spec_from_file_location("venue_relay", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Lines:
    """A child's stdout, echoed and kept (the relay's port print and the engine's log)."""

    def __init__(self, stream, echo=False):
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


class MarketFixture(threading.Thread):
    """The market leg: one warm-up tape, a two-sided snapshot, then periodic incremental updates until released.

    The engine's ws feed flushes a batch when the next one starts, so the snapshot is only delivered when the first
    incremental batch arrives and a *view* is produced once the next batch follows. `interval` therefore paces the
    views: 0.12 s keeps the engine quoting and gives a reload a view to land on. The price stays at `mid`; the best-bid
    size alternates so each batch is a real book change without moving the fair value.
    """

    def __init__(self, symbol="UP-USDT-SWAP", mid=0.02468, tick=0.00001, depth=5, interval=0.12,
                 echo=False):
        super().__init__(daemon=True)
        self.relay = load_relay()
        self.symbol = symbol
        self.mid = mid
        self.tick = tick
        self.depth = depth
        self.interval = interval
        self.echo = echo
        self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(1)
        self.port = self.listener.getsockname()[1]
        self.served = threading.Event()
        self.release = threading.Event()
        self.connected = threading.Event()
        self._lock = threading.Lock()
        self.mid_seen = self.mid
        self._base_ts = int(time.time() * 1000)

    def _price(self, offset_ticks):
        value = round(self.mid + offset_ticks * self.tick, 8)
        return f"{value:.5f}" if self.tick >= 0.00001 else f"{value:.8f}"

    def rows(self):
        ts = self._base_ts
        items = []
        for index in range(16):
            side = "buy" if index % 2 else "sell"
            items.append(f"okx,{self.symbol},{ts - 16 + index},{index + 1},{side},{self.mid:.5f},10000")
        snapshot = []
        for level in range(self.depth):
            snapshot.append(
                f"okx,{self.symbol},{ts},{ts},1,bid,{self._price(-(level + 1))},100000000")
            snapshot.append(
                f"okx,{self.symbol},{ts},{ts},1,ask,{self._price(level + 1)},100000000")
        return items, snapshot

    def run(self):
        conn = None
        try:
            conn, _ = self.listener.accept()
            self.connected.set()
            if not self.relay.server_handshake(conn):
                return
            conn.sendall(self.relay.encode_frame(self.relay.TRADE_HEADER.encode()))
            conn.sendall(self.relay.encode_frame(self.relay.DEPTH_HEADER.encode()))
            trades, snapshot = self.rows()
            for row in trades:
                conn.sendall(self.relay.encode_frame(row.encode()))
            time.sleep(0.05)
            for row in snapshot:
                conn.sendall(self.relay.encode_frame(row.encode()))
            time.sleep(0.05)
            ts = self._base_ts + 1
            best_bid = self._price(-1)
            # The snapshot flushes when this batch starts; the next batch delivers its view.
            conn.sendall(self.relay.encode_frame(
                f"okx,{self.symbol},{ts},{ts},0,bid,{best_bid},90000000".encode()))
            self.served.set()
            index = 0
            while not self.release.is_set() and self.interval > 0:
                time.sleep(self.interval)
                ts += 1
                size = 80000000 if index % 2 == 0 else 90000000
                row = f"okx,{self.symbol},{ts},{ts},0,bid,{best_bid},{size}"
                conn.sendall(self.relay.encode_frame(row.encode()))
                index += 1
        except OSError:
            pass
        finally:
            try:
                if conn is not None:
                    conn.close()
            except OSError:
                pass
            self.listener.close()

    def stop(self):
        self.release.set()


class FakeOrderVenue(threading.Thread):
    """The order leg: a venue that holds orders, answers the engine's lines, and fills only when the drill says so.

    Supported fills:
      * `fill_first_order`: the first ORDER is acknowledged and filled (at `fill_price`, or at its limit price when
        None). That is how the D7 and kill-switch scenarios open a position without the simulated venue's
        fill-half-of-everything behaviour.
      * `fill_closes`: every CLOSE (reduce-only market exit) is acknowledged and filled at `close_price` (or the last
        market mark), which is what lets the `close_out_on_stop=true` control actually flatten.
    `position_answer` selects what the POSITION query reports: `"venue"` (the venue's own holding, engine units, with
    the stated unit convention), `"unavailable"` (the unknown path that keeps the dirty lock), or an explicit integer
    to simulate a venue/ledger break.
    """

    def __init__(self, instrument="UP-USDT-SWAP", coin="UP", contract_size=10.0, quantity_scale=1_000_000,
                 tick_size=0.00001, starting_cash=1000.0, echo=False):
        super().__init__(daemon=True)
        self.instrument = instrument
        self.coin = coin
        self.contract_size = contract_size
        self.quantity_scale = quantity_scale
        self.per_contract = int(round(contract_size * quantity_scale))
        self.tick_size = tick_size
        self.starting_cash = starting_cash
        self.echo = echo
        self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(1)
        self.port = self.listener.getsockname()[1]
        self.lock = threading.Lock()
        self.connected = threading.Event()
        self.closed = threading.Event()
        self.orders = {}
        self.next_order = 1
        self.position_units = 0
        self.avg_entry = 0.0
        self.mark = 0.0
        self.fill_first_order = False
        self.fill_price = None
        self.fill_closes = True
        self.close_price = None
        self.position_answer = "venue"
        self.equity_answer = "venue"
        self.orders_seen = []
        self.closes_seen = []
        self.cancels_seen = []
        self.fills = []
        self._sent = []

    # -- state helpers (safe to call from the drill thread)
    def snapshot(self):
        with self.lock:
            return {
                "orders_seen": list(self.orders_seen),
                "closes_seen": list(self.closes_seen),
                "cancels_seen": list(self.cancels_seen),
                "fills": list(self.fills),
                "position_units": self.position_units,
                "working": [oid for oid, order in self.orders.items() if order["remaining"] > 0],
                "orders": {oid: dict(order) for oid, order in self.orders.items()},
                "sent": list(self._sent),
            }

    def set_mark(self, mark):
        with self.lock:
            self.mark = mark
            self.close_price = mark if self.close_price is None else self.close_price

    def wait_for(self, predicate, timeout=10.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if predicate(self.snapshot()):
                return True
            time.sleep(0.02)
        return predicate(self.snapshot())

    def _equity(self):
        if self.equity_answer != "venue":
            return float(self.equity_answer)
        if self.position_units == 0 or self.mark <= 0:
            return self.starting_cash
        contracts = self.position_units / self.per_contract
        return self.starting_cash + contracts * (self.mark - self.avg_entry) * self.contract_size

    def _apply_fill(self, order_id, price, units):
        order = self.orders[order_id]
        signed = units if order["side"] == "B" else -units
        previous = self.position_units
        new_position = previous + signed
        if previous == 0 or (previous > 0) != (new_position > 0):
            self.avg_entry = price
        else:
            total = abs(previous) + abs(signed)
            self.avg_entry = (abs(previous) * self.avg_entry + abs(signed) * price) / total
        self.position_units = new_position
        order["filled"] += units
        order["remaining"] = max(0, order["remaining"] - units)
        self.fills.append({"order_id": order_id, "price": price, "units": units, "position": new_position})

    def _reply(self, conn, line):
        self._sent.append(line)
        try:
            conn.sendall(line.encode() + b"\n")
        except OSError:
            pass

    def run(self):
        conn = None
        try:
            conn, _ = self.listener.accept()
            self.connected.set()
            pending = b""
            while True:
                chunk = conn.recv(4096)
                if not chunk:
                    break
                pending += chunk
                while b"\n" in pending:
                    raw, _, pending = pending.partition(b"\n")
                    text = raw.decode(errors="replace").strip()
                    if not text:
                        continue
                    self._handle(conn, text)
        except OSError:
            pass
        finally:
            self.closed.set()
            try:
                if conn is not None:
                    conn.close()
            except OSError:
                pass
            self.listener.close()

    def _handle(self, conn, text):
        fields = text.split()
        head = fields[0]
        if head == "ORDER":
            # ORDER <clOrdId> <symbol> <side> <price> <quantity_units> <tif>
            if len(fields) < 7:
                return
            order_id, symbol, side, price_text, units_text, tif = fields[1:7]
            price = float(price_text)
            units = int(units_text)
            contracts = max(1, units // self.per_contract)
            with self.lock:
                self.orders[order_id] = {"symbol": symbol, "side": side, "price": price, "units": units,
                                         "contracts": contracts, "remaining": units, "filled": 0,
                                         "tif": tif}
                self.orders_seen.append({"order_id": order_id, "symbol": symbol, "side": side, "price": price,
                                         "units": units, "contracts": contracts, "tif": tif})
                self.mark = self.mark or price
                should_fill = False
                if self.fill_first_order and not self.fills:
                    should_fill = True
                fill_price = self.fill_price if self.fill_price is not None else price
            self._reply(conn, f"ACK {order_id} {units}")
            if should_fill:
                with self.lock:
                    self._apply_fill(order_id, fill_price, units)
                self._reply(conn, f"FILL {order_id} {fill_price} {units}")
            return
        if head == "CLOSE":
            # CLOSE <clOrdId> <symbol> <side> <quantity_units>
            if len(fields) < 5:
                return
            order_id, symbol, side, units_text = fields[1:5]
            units = int(units_text)
            contracts = max(1, int((units + self.per_contract - 1) // self.per_contract))
            close_units = contracts * self.per_contract
            with self.lock:
                self.closes_seen.append({"order_id": order_id, "side": side, "units": units,
                                         "contracts": contracts})
                position = self.position_units
                fillable = min(close_units, abs(position)) if position != 0 else 0
                fill_price = self.close_price if self.close_price is not None else (self.mark or 0.0)
                if self.fill_closes and fillable > 0 and fill_price > 0:
                    self.orders[order_id] = {"symbol": symbol, "side": side, "price": fill_price,
                                             "units": units, "contracts": contracts, "remaining": 0,
                                             "filled": fillable, "tif": "Ioc"}
                    self._apply_fill(order_id, fill_price, fillable)
                    filled = fillable
                else:
                    self.orders[order_id] = {"symbol": symbol, "side": side, "price": fill_price,
                                             "units": units, "contracts": contracts, "remaining": 0,
                                             "filled": 0, "tif": "Ioc"}
                    filled = 0
            self._reply(conn, f"ACK {order_id} {units}")
            if filled > 0:
                self._reply(conn, f"FILL {order_id} {fill_price} {filled}")
            return
        if head == "CANCEL":
            if len(fields) < 2:
                return
            order_id = fields[1]
            with self.lock:
                self.cancels_seen.append(order_id)
                order = self.orders.get(order_id)
                if order is not None:
                    order["remaining"] = 0
            self._reply(conn, f"CANCELED {order_id} user")
            return
        if head == "PENDING":
            with self.lock:
                working = [oid for oid, order in self.orders.items() if order["remaining"] > 0]
            self._reply(conn, " ".join(["PENDING", str(len(working))] + working))
            return
        if head == "EQUITY":
            with self.lock:
                equity = self._equity()
            self._reply(conn, f"EQUITY {equity:.10f}".rstrip("0").rstrip("."))
            return
        if head == "POSITION":
            with self.lock:
                if self.position_answer == "unavailable":
                    answer = "POSITION unavailable"
                else:
                    if self.position_answer == "venue":
                        units = self.position_units
                    else:
                        units = int(self.position_answer)
                    answer = f"POSITION {units} {self.quantity_scale} {self.coin}"
            self._reply(conn, answer)
            return

    def stop(self):
        self.release = True
        try:
            self.listener.close()
        except OSError:
            pass


def wait_file(path, timeout=10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if Path(path).exists():
            return True
        time.sleep(0.02)
    return Path(path).exists()


def read_json(path):
    import json

    try:
        return json.loads(Path(path).read_text())
    except (OSError, ValueError):
        return None
