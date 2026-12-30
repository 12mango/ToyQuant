#!/usr/bin/env python3
"""Phase 3 (stateless Exchange-SSOT start): the adopted start measured on the real binary and a scripted venue.

The unit's own `ws --live-orders` invocation, a loopback market fixture (one snapshot and 16 prints, then silence, the
fixture `stop_smoke.py` uses) and a scripted order relay that answers the engine's lines in the engine's own protocol.
No key, no network, no host: the relay implements what an adopted start and a live session ask for -- `PENDING_INST`,
`POSITION_FULL`, `EQUITY`, `PENDING`, `POSITION`, `ORDER`, `CANCEL`, `CLOSE` -- with scripted failure modes.

Each scenario is a claim the plan names:
  adopt-flat / adopt-long / adopt-short   q=0 / long / short; pending 2 -> 0, cancels only this instrument's ids
  over-cap-refuse                         over-bound refuses, adopts nothing, places/closes nothing, writes the dirty lock
  over-cap-drain                          owner-only drain: adopted closing-side-only, clamped, never flips (offline only)
  pending-not-draining                    a cancel the venue ignores -> refuse after bounded rounds, names the id
  unstable-q                              q moves between reads -> bounded retries, then refuse
  unknown-position / unknown-mark / unknown-equity   unknown is never 0: refuse before adoption
  old-relay                               relay lacks PENDING_INST -> refuse before any cancel
  two-seat-isolation                      only this instrument's ids are listed/cancelled; never account-wide PENDING
  pending-reappears                       a pending order after the first q read -> retry cancels it, then adopts
  late-fill                               a fill between q reads -> the retry adopts the new q
  late-fill-after                         a fill after adoption (unknown id) -> at-end recon break, dirty lock kept
  retry                                   crash after a partial cancel -> next start cancels the rest and adopts
  relay-down                              no order relay -> the engine cannot open, exits non-zero
  flat-parity                             flat (omitted) vs flat (written) report the same start/recon lines and first
                                          orders; no adopted lines/frames; the replay gates pin full bit-identity
  flat-carried-refusal                    flat over a carried venue position still refuses at start
  halted-lock                             today's HALTED lock refuses the adopted start before any PENDING_INST/cancel
  dirty-lock                              a present dirty lock refuses before any PENDING_INST/cancel and is not overwritten
  start-flock                             a held <seat>.start flock refuses before any PENDING_INST/cancel

    python3 tools/live/adopt_smoke.py --binary out/build/linux-debug/toy_quant
    python3 tools/live/adopt_smoke.py --scenario adopt-long --scenario over-cap-refuse
    python3 tools/live/adopt_smoke.py --all

Exit 0 only when every requested scenario passes; the verdict line is the last thing printed.
"""

import argparse
import fcntl
import os
import re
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
sys.path.insert(0, str(Path(__file__).resolve().parent))
import stop_smoke  # noqa: E402  (the same loopback market fixture and line reader; no second copy)

SYMBOL = "BTC-USDT-SWAP"
# OKX BTC-USDT-SWAP: contract_size 0.01 BTC, quantity_scale 1e6 -> 10,000 engine units per contract.
UNITS_PER_CONTRACT = 10000
COIN = "BTC"
MARK = 6421.1

# The scenarios the code-tier gate runs by default: an adopted start (pending 2 -> 0), an over-bound refusal, the flat
# parity claim and the three application-gate refusals (HALTED lock, dirty lock, held start flock). The rest are the
# full matrix, run with --all.
DEFAULT_SCENARIOS = ("adopt-long", "over-cap-refuse", "flat-parity", "halted-lock", "dirty-lock", "start-flock")
ALL_SCENARIOS = (
    "adopt-flat", "adopt-long", "adopt-short", "over-cap-refuse", "over-cap-drain",
    "pending-not-draining", "unstable-q", "unknown-position", "unknown-mark", "unknown-equity",
    "old-relay", "two-seat-isolation", "pending-reappears", "late-fill", "late-fill-after", "retry",
    "relay-down", "flat-parity", "flat-carried-refusal",
    "halted-lock", "dirty-lock", "start-flock",
)


class Relay(threading.Thread):
    """The scripted order relay: the engine's own line protocol, with scripted answers and failure modes.

    Frames in:  ORDER <id> <symbol> <B|S> <price> <qty> <tif>, CANCEL <id>, CLOSE <id> <symbol> <B|S> <qty>,
                PENDING_INST, POSITION_FULL, EQUITY, PENDING, POSITION.
    Frames out: ACK <id> <remaining>, CANCELED <id> user, PENDING_INST <n> <ids>, POSITION_FULL <units> <upc> <coin>
                <mark> <avg>, EQUITY <usd>, PENDING <n> <ids>, POSITION <units> <upc> <coin>, and a FILL for the
                late-fill script.

    `state` is a dict shared with a retry run: `pending` (this instrument's ids), `contracts` (venue net contracts),
    `equity`, `next_id`. It is only mutated when the venue would mutate it (a cancel that lands, a fill, an order
    resting).
    """

    def __init__(self, state, *, old_relay=False, pending_unavailable=False, position_unavailable=False,
                 equity_unavailable=False, cancel_ignore=(), other_pending=(), position_reads=None,
                 pending_reappears_after=None, late_fill_after_first_order=False):
        super().__init__(daemon=True)
        self.state = state
        self.old_relay = old_relay
        self.pending_unavailable = pending_unavailable
        self.position_unavailable = position_unavailable
        self.equity_unavailable = equity_unavailable
        self.cancel_ignore = set(cancel_ignore)
        self.other_pending = list(other_pending)
        self.position_reads = list(position_reads or [])
        self.pending_reappears_after = pending_reappears_after
        self.late_fill_after_first_order = late_fill_after_first_order
        self.frames = []
        self.lock = threading.Lock()
        self.position_read_count = 0
        self.orders_seen = 0
        self._listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._listener.bind(("127.0.0.1", 0))
        self._listener.listen(1)
        self.port = self._listener.getsockname()[1]

    def recorded(self):
        with self.lock:
            return list(self.frames)

    def run(self):
        try:
            conn, _ = self._listener.accept()
        except OSError:
            return
        buffer = b""
        try:
            while True:
                chunk = conn.recv(4096)
                if not chunk:
                    break
                buffer += chunk
                while b"\n" in buffer:
                    line, _, buffer = buffer.partition(b"\n")
                    text = line.decode(errors="replace").strip()
                    if not text:
                        continue
                    with self.lock:
                        self.frames.append(text)
                    replies = self.answer(text)
                    for reply in replies:
                        try:
                            conn.sendall(reply.encode() + b"\n")
                        except OSError:
                            raise
        except OSError:
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass
            self._listener.close()

    def answer(self, text):
        if os.environ.get("ADOPT_SMOKE_DEBUG"):
            print(f"[relay] {text}", flush=True)
        tokens = text.split()
        if not tokens:
            return []
        verb = tokens[0]
        if verb == "PENDING_INST":
            if self.old_relay:
                return ["REJECT 0 relay"]
            if self.pending_unavailable:
                return ["PENDING_INST unavailable"]
            ids = self.state["pending"]
            return [" ".join(["PENDING_INST", str(len(ids))] + [str(i) for i in ids])]
        if verb == "PENDING":
            # Account-wide: this instrument's ids plus another seat's. The adopted start must never ask this.
            ids = self.state["pending"] + self.other_pending
            return [" ".join(["PENDING", str(len(ids))] + [str(i) for i in ids])]
        if verb == "POSITION_FULL":
            if self.position_unavailable:
                return ["POSITION_FULL unavailable"]
            index = self.position_read_count
            self.position_read_count += 1
            if self.position_reads and index < len(self.position_reads):
                contracts = self.position_reads[index]
            else:
                contracts = self.state["contracts"]
            units = int(round(contracts * UNITS_PER_CONTRACT))
            reply = f"POSITION_FULL {units} 1000000 {COIN} {MARK} {MARK}"
            if self.pending_reappears_after is not None and self.position_read_count == self.pending_reappears_after:
                self.state["pending"].append(self.state["next_id"])
                self.state["next_id"] += 1
            return [reply]
        if verb == "POSITION":
            units = int(round(self.state["contracts"] * UNITS_PER_CONTRACT))
            return [f"POSITION {units} 1000000 {COIN}"]
        if verb == "EQUITY":
            if self.equity_unavailable:
                return ["EQUITY unavailable"]
            return [f"EQUITY {self.state['equity']}"]
        if verb == "CANCEL" and len(tokens) >= 2:
            try:
                order_id = int(tokens[1])
            except ValueError:
                return ["REJECT 0 relay"]
            if order_id in self.cancel_ignore:
                # The venue keeps this id and never reports an ending: pending does not drain.
                return []
            if order_id in self.state["pending"]:
                self.state["pending"].remove(order_id)
            return [f"CANCELED {order_id} user"]
        if verb == "ORDER" and len(tokens) >= 6:
            try:
                order_id = int(tokens[1])
                remaining = int(tokens[5])
            except ValueError:
                return ["REJECT 0 relay"]
            self.orders_seen += 1
            if order_id not in self.state["pending"]:
                self.state["pending"].append(order_id)
            replies = [f"ACK {order_id} {remaining}"]
            if self.late_fill_after_first_order and self.orders_seen == 1:
                # A fill for an order the engine never sent (the previous process's order): the adapter drops an
                # unknown-id fill; the venue's position moves and only the at-end recon can see it.
                self.state["contracts"] += 1
                replies.append(f"FILL 999999 {MARK} {UNITS_PER_CONTRACT}")
            return replies
        if verb == "CLOSE":
            return [f"CANCELED {tokens[1] if len(tokens) > 1 else '0'} user"]
        return []


class Run:
    """One engine run against the fixture market and a scripted relay (or no relay for `relay-down`)."""

    def __init__(self, binary, work, state, *, adopted, drain=False, relay_kwargs=None, relay_port=None,
                 extra_flags=()):
        self.binary = Path(binary)
        self.work = Path(work)
        self.work.mkdir(parents=True, exist_ok=True)
        self.state = state
        self.adopted = adopted
        self.drain = drain
        self.relay_kwargs = dict(relay_kwargs or {})
        self.relay_port = relay_port
        self.extra_flags = list(extra_flags)
        self.market = None
        self.relay = None
        self.engine = None
        self.log_path = self.work / "engine.log"
        self.prefix = self.work / "session"
        self.state_dir = self.work / "state"
        self.state_dir.mkdir(parents=True, exist_ok=True)
        self.lines = []
        self.exit_code = None
        self.timed_out = False
        self._log_file = None

    def start(self, relay=True):
        relay_module = stop_smoke.load_relay()
        self.market = stop_smoke.MarketFixture(relay_module, SYMBOL, MARK)
        self.market.start()
        if relay:
            self.relay = Relay(self.state, **self.relay_kwargs)
            self.relay.start()
            self.relay_port = self.relay.port
        command = [
            str(self.binary), "ws", f"127.0.0.1:{self.market.port}", SYMBOL, "active_l2", "1000000", "prorata",
            "--fast-validation", "--starting-cash=venue", "--base-spread-ticks=40",
            "--order-size=20000", "--inventory-limit=100000", "--max-exposure-usd=100000",
            "--live-orders", f"--venue-endpoint=127.0.0.1:{self.relay_port}", "--venue-max-orders=200",
            "--venue-orders-per-second=20", f"--record={self.prefix}", f"--record-orders={self.prefix}",
            f"--runtime-json={self.state_dir / 'runtime-testseat.json'}",
        ]
        if self.adopted:
            command += ["--starting-position=venue-adopted"]
            if self.drain:
                command += ["--adopt-over-cap=drain"]
        command += self.extra_flags
        env = dict(os.environ, TOYQUANT_SEAT="testseat", TOYQUANT_STATE_DIR=str(self.state_dir))
        self._log_file = open(self.log_path, "w", encoding="utf-8")
        self.engine = subprocess.Popen(command, stdout=self._log_file, stderr=subprocess.STDOUT, text=True, env=env)

    def wait_for(self, needle, timeout):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                text = self.log_path.read_text(encoding="utf-8", errors="replace")
            except OSError:
                text = ""
            for line in text.splitlines():
                if needle in line:
                    return line
            if self.engine.poll() is not None:
                break
            time.sleep(0.02)
        return None

    def wait_order(self, timeout):
        path = self.order_path()
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rows = stop_smoke.read_orders(path)
            if any(row[1] == "order" for row in rows):
                return True
            if self.engine.poll() is not None:
                break
            time.sleep(0.02)
        return False

    def finish(self, signal_on_order=False, order_wait=8.0, exit_wait=25.0, grace=0.3):
        """Wait for the adopted start (or refusal), optionally SIGTERM once quoting, and collect the result."""
        if signal_on_order:
            if self.wait_order(order_wait) and grace > 0:
                time.sleep(grace)
            if self.engine.poll() is None:
                self.engine.send_signal(signal.SIGTERM)
        try:
            self.exit_code = self.engine.wait(timeout=exit_wait)
        except subprocess.TimeoutExpired:
            self.timed_out = True
            if self.engine.poll() is None:
                self.engine.kill()
                self.engine.wait()
            self.exit_code = self.engine.returncode
        finally:
            try:
                if self._log_file is not None:
                    self._log_file.close()
            except OSError:
                pass
            if self.market is not None:
                self.market.release.set()
        text = self.log_path.read_text(encoding="utf-8", errors="replace") if self.log_path.exists() else ""
        return text

    def frames(self):
        return self.relay.recorded() if self.relay is not None else []

    def order_path(self):
        return self.prefix.with_name(self.prefix.name + "_orders.csv")

    def dirty_lock(self):
        return self.state_dir / "locks" / "testseat.dirty"


def _adopt_line(text):
    for line in text.splitlines():
        if line.startswith("[START] step=position-adopt") and "q_units=" in line:
            return line
    return None


def _fields(line):
    return dict(token.split("=", 1) for token in line.split() if "=" in token)


def _start_frames(frames):
    """The frames up to the first ORDER/CLOSE: the adopted start's own exchanges, before quoting begins. The shutdown's
    cancels of the session's resting quotes come later and are not start-phase evidence."""
    out = []
    for frame in frames:
        if frame.startswith(("ORDER ", "CLOSE ")):
            break
        out.append(frame)
    return out


def _start_cancels(frames):
    return [f for f in _start_frames(frames) if f.startswith("CANCEL ")]


def _log_lines(text, prefixes):
    return [line for line in text.splitlines() if line.startswith(prefixes)]


def _norm_lines(lines, work):
    out = []
    for line in lines:
        line = line.replace(str(work), "<WORK>")
        line = re.sub(r"\b\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?Z\b", "<TS>", line)
        # The fixture picks a fresh loopback port per run; the endpoint is the same shape, not the same number.
        line = re.sub(r"127\.0\.0\.1:\d+", "127.0.0.1:<PORT>", line)
        out.append(line)
    return out


def _problem(problems, message):
    problems.append(message)


def check_adopted_start(binary, work, *, contracts, pending=(), relay_kwargs=None, drain=False,
                        expect_cancels=None, expect_orders=False, cancel_ids=None, late_fill_after=False,
                        expect_position_reads=None):
    """A successful adopted start: adoption line, baseline recon, frames, dirty lock, and (optionally) quoting."""
    problems = []
    state = {"pending": list(pending), "contracts": contracts, "equity": 1000.0, "next_id": 90}
    run = Run(binary, work, state, adopted=True, drain=drain, relay_kwargs=relay_kwargs)
    run.start()
    if not run.market.served.wait(15):
        _problem(problems, "the engine never connected to the market fixture")
    text = run.finish(signal_on_order=True)
    if run.timed_out:
        _problem(problems, "the engine did not exit after SIGTERM")
    if run.exit_code != 0:
        _problem(problems, f"the engine exited {run.exit_code}, not 0")
    line = _adopt_line(text)
    if line is None:
        _problem(problems, "no `[START] step=position-adopt ... q_units=` line")
    else:
        fields = _fields(line)
        expected_units = int(round(contracts * UNITS_PER_CONTRACT))
        if fields.get("q_units") != str(expected_units):
            _problem(problems, f"adopted q_units={fields.get('q_units')}, expected {expected_units}")
        if fields.get("pending") != "0":
            _problem(problems, f"adopted pending={fields.get('pending')}, expected 0")
        if drain and fields.get("mode") != "adopt-drain":
            _problem(problems, f"drain start logged mode={fields.get('mode')}, expected adopt-drain")
        if not drain and fields.get("mode") != "adopt":
            _problem(problems, f"start logged mode={fields.get('mode')}, expected adopt")
    baseline = _log_lines(text, "[RECON] baseline")
    if not any("source=venue-adopted" in ln for ln in baseline):
        _problem(problems, "no `[RECON] baseline ... source=venue-adopted` line")
    if not any("at=start" in ln for ln in baseline):
        _problem(problems, "the baseline line does not state at=start")
    if drain and "[DRAIN] source=position-adopt mode=drain" not in text:
        _problem(problems, "no `[DRAIN] source=position-adopt mode=drain` line")
    if not drain and "[DRAIN]" in text:
        _problem(problems, "a non-drain adopted start logged [DRAIN]")
    frames = run.frames()
    start_frames = _start_frames(frames)
    cancels = _start_cancels(frames)
    # Only the start phase is checked for the account-wide query: the shutdown's own cancel confirmation still asks
    # `PENDING` (the existing close-out path, unchanged), and that is after the first quote.
    if any(f == "PENDING" or f.startswith("PENDING ") for f in start_frames):
        _problem(problems, "the adopted start asked the account-wide PENDING; it must use PENDING_INST only")
    if expect_cancels is not None and len(cancels) != expect_cancels:
        _problem(problems, f"{len(cancels)} start-phase CANCEL frames, expected {expect_cancels}")
    if cancel_ids is not None:
        want = {f"CANCEL {i}" for i in cancel_ids}
        if set(cancels) != want:
            _problem(problems, f"start-phase CANCEL frames {sorted(set(cancels))} != {sorted(want)}")
    if "PENDING_INST" not in start_frames:
        _problem(problems, "the relay saw no PENDING_INST probe before quoting")
    if cancels and start_frames.index("PENDING_INST") > start_frames.index(cancels[0]):
        _problem(problems, "the first CANCEL was issued before the PENDING_INST capability probe")
    if expect_position_reads is not None:
        reads = sum(1 for f in start_frames if f == "POSITION_FULL")
        if reads != expect_position_reads:
            _problem(problems, f"{reads} POSITION_FULL reads, expected {expect_position_reads}")
    orders = [f for f in frames if f.startswith("ORDER ")]
    closes = [f for f in frames if f.startswith("CLOSE ")]
    if closes:
        _problem(problems, f"the adopted start placed {len(closes)} CLOSE frame(s): adoption never flattens")
    if expect_orders and not orders:
        _problem(problems, "the engine placed no order after adopting: the start never reached quoting")
    if not expect_orders and orders:
        _problem(problems, f"the adopted start placed {len(orders)} order(s) but this scenario expected none")
    end_lines = _log_lines(text, "[RECON] at=end position")
    if not end_lines:
        _problem(problems, "no `[RECON] at=end position` line")
    elif not late_fill_after and "status=ok" not in end_lines[-1] and "position_break=0" not in end_lines[-1]:
        _problem(problems, f"at=end position is not clean: {end_lines[-1]}")
    if drain:
        # Offline-only drain: every quote is the closing side (sell for a long, buy for a short) and never more than
        # the carried quantity; no flip, no CLOSE, and the venue position stays the adopted q (no fills scripted).
        long_position = contracts > 0
        limit = int(round(abs(contracts) * UNITS_PER_CONTRACT))
        if not orders:
            _problem(problems, "the adopted drain placed no closing quote at all")
        for order in orders:
            tokens = order.split()
            if len(tokens) < 6:
                continue
            side = tokens[3]
            qty = int(tokens[5])
            if long_position and side != "S":
                _problem(problems, f"adopted drain placed a non-closing order: {order}")
            if not long_position and side != "B":
                _problem(problems, f"adopted drain placed a non-closing order: {order}")
            if qty > limit:
                _problem(problems, f"adopted drain order {qty} exceeds the carried position {limit}: {order}")
    if late_fill_after:
        # A fill after adoption for an unknown id: the adapter drops it, the venue position moves, and only the
        # at-end recon sees the break; the dirty lock is then kept. No CLOSE, no flip.
        if "dropped=" not in text:
            _problem(problems, "the late-fill-after run did not report a dropped frame")
        if not any("status=break" in ln for ln in end_lines):
            _problem(problems, f"at=end position did not break after the late fill: {end_lines}")
        if "[GATE] dirty lock kept" not in text:
            _problem(problems, "the dirty lock was not kept after the broken end recon")
    else:
        # The dirty lock's rule (2026-12-11 P1; 2026-12-31 flat-only clarification): only a clean end recon with a
        # **flat** position removes it. A carried adopted position -- a matching venue==ledger recon is not a flat end
        # -- keeps the lock for the operator to verify and `--ops unlock` before the next start. A flat adoption
        # (q=0) and a flat end clear it.
        last_end = end_lines[-1] if end_lines else ""
        match = re.search(r"ledger_units=(-?\d+)", last_end)
        carried_end = bool(match) and int(match.group(1)) != 0
        if carried_end:
            if "[GATE] dirty lock kept" not in text:
                _problem(problems, "a carried adopted end did not log the dirty lock kept")
            if not run.dirty_lock().exists():
                _problem(problems, "the dirty lock is absent after a carried adopted end")
        else:
            if "[GATE] dirty lock cleared" not in text:
                _problem(problems, "a flat adopted end did not log the dirty lock cleared")
            if run.dirty_lock().exists():
                _problem(problems, "the dirty lock survived a flat clean end recon")
    return problems


def check_refusal(binary, work, *, relay_kwargs=None, reason, pending=(), contracts=0, expect_cancels=0,
                  expect_pending_inst=True, expect_dirty_lock=True):
    """A fail-closed adopted start: non-zero exit, named reason, no adoption, nothing flattened, dirty lock written."""
    problems = []
    state = {"pending": list(pending), "contracts": contracts, "equity": 1000.0, "next_id": 90}
    run = Run(binary, work, state, adopted=True, relay_kwargs=relay_kwargs)
    run.start()
    text = run.finish(signal_on_order=False, exit_wait=30.0)
    if run.timed_out:
        _problem(problems, "the engine did not exit after the refusal")
    if run.exit_code == 0:
        _problem(problems, "a refused start exited 0")
    if reason not in text:
        _problem(problems, f"the refusal reason `{reason}` is not in the log")
    frames = run.frames()
    orders = [f for f in frames if f.startswith("ORDER ")]
    closes = [f for f in frames if f.startswith("CLOSE ")]
    cancels = _start_cancels(frames)
    if closes:
        _problem(problems, f"a refused start placed {len(closes)} CLOSE frame(s)")
    if orders:
        _problem(problems, f"a refused start placed {len(orders)} order(s)")
    if expect_cancels is not None and len(cancels) != expect_cancels:
        _problem(problems, f"{len(cancels)} CANCEL frames, expected {expect_cancels}")
    if expect_pending_inst and "PENDING_INST" not in frames:
        _problem(problems, "the relay saw no PENDING_INST probe")
    if expect_dirty_lock:
        lock = run.dirty_lock()
        if not lock.exists():
            _problem(problems, "no dirty lock was written on the refusal")
        else:
            body = lock.read_text(encoding="utf-8", errors="replace")
            if "adopted start refused" not in body:
                _problem(problems, f"the dirty lock does not carry the refusal reason: {body.strip()!r}")
    if "[GATE] refusing to quote" not in text:
        _problem(problems, "no `[GATE] refusing to quote` line")
    return problems


def scenario_two_seat_isolation(binary, work):
    problems = []
    state = {"pending": [11, 12], "contracts": 2, "equity": 1000.0, "next_id": 90}
    run = Run(binary, work, state, adopted=True,
              relay_kwargs={"other_pending": [31, 32], "position_reads": [2, 2]})
    run.start()
    if not run.market.served.wait(15):
        _problem(problems, "the engine never connected to the market fixture")
    text = run.finish(signal_on_order=True)
    frames = run.frames()
    start_frames = _start_frames(frames)
    cancels = _start_cancels(frames)
    if set(cancels) != {"CANCEL 11", "CANCEL 12"}:
        _problem(problems, f"two-seat start-phase cancels {sorted(set(cancels))} != CANCEL 11/12")
    if any(f == "PENDING" or f.startswith("PENDING ") for f in start_frames):
        _problem(problems, "the adopted start asked the account-wide PENDING with a second seat active")
    if any(f in ("CANCEL 31", "CANCEL 32") for f in frames):
        _problem(problems, "the adopted start cancelled another seat's orders")
    if run.exit_code != 0:
        _problem(problems, f"the two-seat adopted start exited {run.exit_code}")
    if _adopt_line(text) is None:
        _problem(problems, "the two-seat adopted start did not log its adoption")
    # The adopted position (2 contracts) is still carried at the end: a matching carried recon is not a flat end, so
    # the dirty lock is kept for the operator to verify and unlock before the next start.
    if "[GATE] dirty lock kept" not in text:
        _problem(problems, "the carried two-seat adopted end did not log the dirty lock kept")
    if not run.dirty_lock().exists():
        _problem(problems, "the dirty lock is absent after the carried two-seat adopted end")
    return problems


def scenario_retry(binary, work):
    """Crash after a partial cancel: the first process is killed once the relay saw a cancel; the next start cancels
    the rest, confirms pending 0 and adopts the venue's q. There is no handover file -- the venue is the state."""
    problems = []
    state = {"pending": [11, 12], "contracts": 2, "equity": 1000.0, "next_id": 90}
    first = Run(binary, work / "first", state, adopted=True, relay_kwargs={"position_reads": [2, 2]})
    first.start()
    deadline = time.monotonic() + 10
    saw_cancel = False
    while time.monotonic() < deadline:
        if any(f.startswith("CANCEL ") for f in first.frames()):
            saw_cancel = True
            break
        if first.engine.poll() is not None:
            break
        time.sleep(0.01)
    if first.engine.poll() is None:
        first.engine.kill()
    first.engine.wait()
    first.market.release.set()
    if not saw_cancel:
        _problem(problems, "the first run never reached a cancel before the crash")
    remaining = list(state["pending"])
    second = Run(binary, work / "second", state, adopted=True, relay_kwargs={"position_reads": [2, 2]})
    second.start()
    if not second.market.served.wait(15):
        _problem(problems, "the retry never connected to the market fixture")
    text = second.finish(signal_on_order=True)
    if second.exit_code != 0:
        _problem(problems, f"the retry exited {second.exit_code}")
    line = _adopt_line(text)
    if line is None:
        _problem(problems, "the retry did not adopt")
    else:
        fields = _fields(line)
        if fields.get("q_units") != str(2 * UNITS_PER_CONTRACT):
            _problem(problems, f"the retry adopted q_units={fields.get('q_units')}, expected {2 * UNITS_PER_CONTRACT}")
        if state["pending"] and len(_start_cancels(second.frames())) != len(remaining):
            _problem(problems, f"the retry sent {len(_start_cancels(second.frames()))} start cancels for "
                               f"{len(remaining)} remaining id(s)")
        if any(i in state["pending"] for i in (11, 12)):
            pass  # the retry's own shutdown may re-add quote ids; the adopted start's own pending was confirmed 0
        if fields.get("pending") != "0":
            _problem(problems, "the retry did not confirm pending 0")
    # The first run's cancelled ids are gone from the venue state: the retry only sees what survived.
    if not set(remaining) <= {11, 12}:
        _problem(problems, f"unexpected remaining ids {remaining}")
    return problems


def scenario_over_cap_refuse(binary, work):
    # 20 contracts > the 10-contract inventory cap: over-bound refuses by default. The relay still holds 2 pending
    # orders; the start's cancel loop drains them first (a cancel is not a flatten), then refuses on the bound.
    problems = []
    state = {"pending": [11, 12], "contracts": 20, "equity": 1000.0, "next_id": 90}
    run = Run(binary, work, state, adopted=True, relay_kwargs={"position_reads": [20, 20]})
    run.start()
    text = run.finish(signal_on_order=False, exit_wait=30.0)
    if run.timed_out:
        _problem(problems, "the over-bound start did not exit")
    if run.exit_code == 0:
        _problem(problems, "an over-bound adopted start exited 0")
    if "position-over-bound" not in text:
        _problem(problems, "the refusal does not name position-over-bound")
    if "l_max_ct=10" not in text:
        _problem(problems, "the refusal does not name the contract bound l_max_ct=10")
    frames = run.frames()
    if any(f.startswith("ORDER ") for f in frames):
        _problem(problems, "over-cap refuse placed an order")
    if any(f.startswith("CLOSE ") for f in frames):
        _problem(problems, "over-cap refuse flattened")
    if set(_start_cancels(frames)) != {"CANCEL 11", "CANCEL 12"}:
        _problem(problems, f"over-cap refuse start cancels {_start_cancels(frames)}")
    lock = run.dirty_lock()
    if not lock.exists() or "adopted start refused" not in lock.read_text(encoding="utf-8", errors="replace"):
        _problem(problems, "over-cap refuse did not write the dirty lock with its reason")
    if "[GATE] refusing to quote" not in text:
        _problem(problems, "over-cap refuse did not log [GATE] refusing to quote")
    return problems


def scenario_halted_lock(binary, work):
    """Today's HALTED lock refuses an adopted start before any venue query/cancel; the lock is untouched."""
    problems = []
    state = {"pending": [11, 12], "contracts": 2, "equity": 1000.0, "next_id": 90}
    run = Run(binary, work, state, adopted=True, relay_kwargs={"position_reads": [2, 2]})
    halted = run.state_dir / f"halted-testseat-{time.strftime('%Y%m%d', time.gmtime())}.lock"
    halted.write_text("kill switch: test\n", encoding="utf-8")
    run.start()
    text = run.finish(signal_on_order=False, exit_wait=20.0)
    if run.exit_code == 0:
        _problem(problems, "an adopted start over a HALTED lock exited 0")
    if "HALTED lock" not in text or "no cancel was issued" not in text:
        _problem(problems, "the HALTED refusal was not named before any cancel")
    frames = run.frames()
    if any(f.startswith(("PENDING_INST", "CANCEL ", "ORDER ", "CLOSE ")) for f in frames):
        _problem(problems, f"a HALTED-locked start touched the venue: {frames}")
    if halted.read_text(encoding="utf-8") != "kill switch: test\n":
        _problem(problems, "the HALTED lock was overwritten")
    if run.dirty_lock().exists():
        _problem(problems, "a HALTED refusal wrote a dirty lock")
    return problems


def scenario_dirty_lock(binary, work):
    """A present dirty lock refuses before any venue query/cancel and is never overwritten."""
    problems = []
    state = {"pending": [11, 12], "contracts": 2, "equity": 1000.0, "next_id": 90}
    run = Run(binary, work, state, adopted=True, relay_kwargs={"position_reads": [2, 2]})
    lock = run.dirty_lock()
    lock.parent.mkdir(parents=True, exist_ok=True)
    lock.write_text("previous run: end recon not clean\n", encoding="utf-8")
    run.start()
    text = run.finish(signal_on_order=False, exit_wait=20.0)
    if run.exit_code == 0:
        _problem(problems, "an adopted start over a dirty lock exited 0")
    if "dirty lock" not in text or "no cancel was issued" not in text:
        _problem(problems, "the dirty-lock refusal was not named before any cancel")
    frames = run.frames()
    if any(f.startswith(("PENDING_INST", "CANCEL ", "ORDER ", "CLOSE ")) for f in frames):
        _problem(problems, f"a dirty-locked start touched the venue: {frames}")
    if lock.read_text(encoding="utf-8") != "previous run: end recon not clean\n":
        _problem(problems, "the existing dirty lock was overwritten")
    return problems


def scenario_start_flock(binary, work):
    """A held <seat>.start flock refuses a concurrent adopted start before any venue query/cancel."""
    problems = []
    state = {"pending": [11, 12], "contracts": 2, "equity": 1000.0, "next_id": 90}
    run = Run(binary, work, state, adopted=True, relay_kwargs={"position_reads": [2, 2]})
    start_lock = run.state_dir / "locks" / "testseat.start"
    start_lock.parent.mkdir(parents=True, exist_ok=True)
    handle = open(start_lock, "w", encoding="utf-8")
    fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    try:
        run.start()
        text = run.finish(signal_on_order=False, exit_wait=20.0)
    finally:
        fcntl.flock(handle.fileno(), fcntl.LOCK_UN)
        handle.close()
    if run.exit_code == 0:
        _problem(problems, "an adopted start under a held start flock exited 0")
    if "another start holds" not in text:
        _problem(problems, "the start-flock refusal was not named")
    frames = run.frames()
    if any(f.startswith(("PENDING_INST", "CANCEL ", "ORDER ", "CLOSE ")) for f in frames):
        _problem(problems, f"a flock-refused start touched the venue: {frames}")
    if run.dirty_lock().exists():
        _problem(problems, "a flock refusal wrote a dirty lock")
    return problems


def scenario_flat_parity(binary, work):
    """Flat (key omitted) and flat (`--starting-position=flat` written) are the same run: the same start/recon lines,
    the same first orders, no adopted-start lines and no PENDING_INST/POSITION_FULL frames. Both runs share the same
    deterministic fixture and stop at the first order, so ids and timestamps are the only unstable columns and the
    order shape (side, price, qty) is compared. Full replay bit-identity is the gate's `smoke`/`code` tier."""
    problems = []
    runs = []
    for label, flags in (("omitted", []), ("written", ["--starting-position=flat"])):
        sub = work / f"flat-{label}"
        state = {"pending": [], "contracts": 0, "equity": 1000.0, "next_id": 90}
        run = Run(binary, sub, state, adopted=False, relay_kwargs={"position_reads": [0, 0]}, extra_flags=flags)
        run.start()
        if not run.market.served.wait(15):
            _problem(problems, f"flat ({label}) never reached the market fixture")
        text = run.finish(signal_on_order=True, grace=0.0)
        if run.exit_code != 0:
            _problem(problems, f"flat ({label}) exited {run.exit_code}")
        if _adopt_line(text) is not None or "[START] step=position-adopt" in text:
            _problem(problems, f"flat ({label}) printed an adopted-start line")
        if "[RECON] baseline position_units=" in text:
            _problem(problems, f"flat ({label}) printed an adopted position baseline")
        frames = run.frames()
        if any(f in ("PENDING_INST", "POSITION_FULL") or f.startswith(("PENDING_INST ", "POSITION_FULL "))
               for f in frames):
            _problem(problems, f"flat ({label}) asked the adopted-start queries: {frames}")
        runs.append((label, sub, text, frames, run))
    (_, sub_a, text_a, frames_a, run_a), (_, sub_b, text_b, frames_b, run_b) = runs
    prefixes = ("[START]", "[RECON]", "[GATE]")
    lines_a = _norm_lines(_log_lines(text_a, prefixes), sub_a)
    lines_b = _norm_lines(_log_lines(text_b, prefixes), sub_b)
    # The flat path's start/recon lines must be identical: same steps, same at=start/at=end verdicts, no new line.
    if lines_a != lines_b:
        diff = [f"{a} != {b}" for a, b in zip(lines_a, lines_b) if a != b]
        _problem(problems, f"flat omitted vs written start/recon lines differ ({len(diff)}): {diff[:3]}")
    if not any(ln.startswith("[START] step=venue-transport") for ln in lines_a):
        _problem(problems, "the flat baseline printed no [START] step=venue-transport line")
    # The first submitted order must be the same instrument/side/price/qty; the live order-id seed and timestamps are
    # the only columns that legitimately move between two processes.
    def first_order(run):
        path = run.order_path()
        for fields in stop_smoke.read_orders(path):
            if fields[1] == "order":
                return (fields[3], fields[4], fields[5], fields[6])
        return None

    order_a, order_b = first_order(run_a), first_order(run_b)
    if order_a is None:
        _problem(problems, "the flat baseline placed no order: the parity check compared nothing")
    if order_a != order_b:
        _problem(problems, f"flat omitted vs written first order differs: {order_a} != {order_b}")
    verbs_a = [f.split()[0] for f in frames_a if f.split()]
    verbs_b = [f.split()[0] for f in frames_b if f.split()]
    if verbs_a != verbs_b:
        _problem(problems, f"flat omitted vs written frame verbs differ: {verbs_a} vs {verbs_b}")
    return problems


def scenario_flat_carried_refusal(binary, work):
    """The flat start over a carried venue position still refuses at start: the existing gate is unchanged."""
    problems = []
    state = {"pending": [], "contracts": 2, "equity": 1000.0, "next_id": 90}
    run = Run(binary, work, state, adopted=False, relay_kwargs={"position_reads": [2, 2]})
    run.start()
    text = run.finish(signal_on_order=False, exit_wait=30.0)
    if run.exit_code == 0:
        _problem(problems, "a flat start over a carried position exited 0")
    if "at=start position break" not in text:
        _problem(problems, "no `at=start position break` refusal")
    if "[GATE] refusing to quote: the at=start position check failed" not in text:
        _problem(problems, "no `[GATE] refusing to quote` line")
    frames = run.frames()
    if any(f.startswith(("ORDER ", "CLOSE ")) for f in frames):
        _problem(problems, "a refused flat start placed an order or close")
    lock = run.dirty_lock()
    if lock.exists() and "at=start position break" not in lock.read_text(encoding="utf-8", errors="replace"):
        _problem(problems, "the flat carried-position refusal did not write its dirty-lock reason")
    return problems


def scenario_relay_down(binary, work):
    """No order relay: the engine cannot open its order leg and exits non-zero (fail-closed before any adoption)."""
    problems = []
    probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    probe.bind(("127.0.0.1", 0))
    dead_port = probe.getsockname()[1]
    probe.close()
    state = {"pending": [], "contracts": 0, "equity": 1000.0, "next_id": 90}
    run = Run(binary, work, state, adopted=True, relay_port=dead_port)
    run.start(relay=False)
    text = run.finish(signal_on_order=False, exit_wait=20.0)
    if run.exit_code == 0:
        _problem(problems, "an adopted start with no relay exited 0")
    if "refused the connection" not in text:
        _problem(problems, "the relay-down failure was not named in the log")
    if "position-adopt" in text and _adopt_line(text) is not None:
        _problem(problems, "the relay-down start still reported an adoption")
    return problems


def run_scenario(name, binary, root):
    work = Path(root) / name
    problems = []
    if name == "adopt-flat":
        problems += check_adopted_start(binary, work, contracts=0, pending=[],
                                        relay_kwargs={"position_reads": [0, 0]}, expect_cancels=0,
                                        expect_orders=True, expect_position_reads=2)
    elif name == "adopt-long":
        problems += check_adopted_start(binary, work, contracts=2, pending=[11, 12],
                                        relay_kwargs={"position_reads": [2, 2]}, expect_cancels=2,
                                        expect_orders=True, cancel_ids=[11, 12], expect_position_reads=2)
    elif name == "adopt-short":
        problems += check_adopted_start(binary, work, contracts=-2, pending=[11, 12],
                                        relay_kwargs={"position_reads": [-2, -2]}, expect_cancels=2,
                                        expect_orders=True, cancel_ids=[11, 12], expect_position_reads=2)
    elif name == "over-cap-drain":
        # 20 contracts > the 10-contract inventory cap (100,000 units): over-bound; drain adopts closing-side only.
        problems += check_adopted_start(binary, work, contracts=20, drain=True, pending=[],
                                        relay_kwargs={"position_reads": [20, 20]}, expect_cancels=0,
                                        expect_orders=True, expect_position_reads=2)
    elif name == "pending-reappears":
        problems += check_adopted_start(binary, work, contracts=2, pending=[11],
                                        relay_kwargs={"position_reads": [2, 2, 2], "pending_reappears_after": 1},
                                        expect_cancels=2, expect_orders=True, cancel_ids=[11, 90],
                                        expect_position_reads=3)
    elif name == "late-fill":
        # q reads: 2, 3 (unstable), then 3, 3 -> the retry adopts the current 3 contracts.
        problems += check_adopted_start(binary, work, contracts=3, pending=[],
                                        relay_kwargs={"position_reads": [2, 3, 3, 3]}, expect_cancels=0,
                                        expect_orders=True, expect_position_reads=4)
    elif name == "late-fill-after":
        problems += check_adopted_start(binary, work, contracts=2, pending=[],
                                        relay_kwargs={"position_reads": [2, 2], "late_fill_after_first_order": True},
                                        expect_cancels=0, expect_orders=True, late_fill_after=True,
                                        expect_position_reads=2)
    elif name == "two-seat-isolation":
        problems += scenario_two_seat_isolation(binary, work)
    elif name == "retry":
        problems += scenario_retry(binary, work)
    elif name == "over-cap-refuse":
        problems += scenario_over_cap_refuse(binary, work)
    elif name == "halted-lock":
        problems += scenario_halted_lock(binary, work)
    elif name == "dirty-lock":
        problems += scenario_dirty_lock(binary, work)
    elif name == "start-flock":
        problems += scenario_start_flock(binary, work)
    elif name == "flat-parity":
        problems += scenario_flat_parity(binary, work)
    elif name == "flat-carried-refusal":
        problems += scenario_flat_carried_refusal(binary, work)
    elif name == "relay-down":
        problems += scenario_relay_down(binary, work)
    elif name == "pending-not-draining":
        problems += check_refusal(binary, work, reason="pending-not-draining",
                                  relay_kwargs={"position_reads": [2, 2], "cancel_ignore": [12]},
                                  pending=[11, 12], contracts=2, expect_cancels=4)
    elif name == "unstable-q":
        problems += check_refusal(binary, work, reason="position-unstable",
                                  relay_kwargs={"position_reads": [2, 3, 2, 3, 2, 3]}, pending=[],
                                  contracts=2, expect_cancels=0)
    elif name in ("unknown-position", "unknown-mark"):
        # No POSITION_FULL answer: the engine has no position/mark and refuses rather than guessing a zero.
        problems += check_refusal(binary, work, reason="position-unknown",
                                  relay_kwargs={"position_reads": [2, 2], "position_unavailable": True},
                                  pending=[], contracts=2, expect_cancels=0)
    elif name == "unknown-equity":
        problems += check_refusal(binary, work, reason="equity-unknown",
                                  relay_kwargs={"position_reads": [2, 2], "equity_unavailable": True},
                                  pending=[], contracts=2, expect_cancels=0)
    elif name == "old-relay":
        problems += check_refusal(binary, work, reason="relay-lacks-pending-inst",
                                  relay_kwargs={"old_relay": True}, pending=[11, 12], contracts=2,
                                  expect_cancels=0)
    else:
        raise SystemExit(f"adopt_smoke: unknown scenario {name}")
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--binary", default=str(ROOT / "out/build/linux-debug/toy_quant"))
    parser.add_argument("--scenario", action="append", default=[], help="a scenario name (repeatable)")
    parser.add_argument("--all", action="store_true", help="run the full matrix")
    parser.add_argument("--keep", action="store_true", help="keep the temporary directory even on success")
    args = parser.parse_args()
    binary = Path(args.binary)
    if not binary.is_file():
        print(f"[ADOPT-SMOKE] verdict=fail reason=binary-missing path={binary}", flush=True)
        return 2
    names = list(ALL_SCENARIOS) if args.all else (args.scenario or list(DEFAULT_SCENARIOS))
    unknown = [name for name in names if name not in ALL_SCENARIOS]
    if unknown:
        print(f"[ADOPT-SMOKE] verdict=fail reason=unknown-scenario {unknown}", flush=True)
        return 2
    root = Path(tempfile.mkdtemp(prefix="tq-adopt-smoke-"))
    failures = []
    passed = 0
    for name in names:
        started = time.monotonic()
        try:
            problems = run_scenario(name, binary, root)
        except BaseException as error:  # noqa: BLE001 -- a harness reports, never tracebacks over the verdict
            problems = [f"{type(error).__name__}: {error}"]
        elapsed = time.monotonic() - started
        if problems:
            failures.append((name, problems))
            print(f"[ADOPT-SMOKE] FAIL {name} ({elapsed:.1f}s)", flush=True)
            for problem in problems:
                print(f"  - {problem}", flush=True)
        else:
            passed += 1
            print(f"[ADOPT-SMOKE] PASS {name} ({elapsed:.1f}s)", flush=True)
    if failures:
        print(f"[ADOPT-SMOKE] verdict=fail passed={passed}/{len(names)} work={root}", flush=True)
        return 1
    if not args.keep:
        shutil.rmtree(root, ignore_errors=True)
    print(f"[ADOPT-SMOKE] verdict=pass scenarios={passed}/{len(names)}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
