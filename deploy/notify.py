#!/usr/bin/env python3
"""One mail when a unit fails or a live session starts, written for a phone lock screen rather than for a journal reader.

`deploy/toyquant-live@.service` carries `OnFailure=toyquant-notify@%n.service` and an `ExecStartPost=... --event started`,
so the instantiation names the unit and this file turns its journal into two short, plain-text mails:

* **started**: `[ToyQuant OK] UP 启动 | 12/35 | 冷却盾: OFF` -- the seat, the cell, the fee, the shield's state and the
  three self-checks, and nothing else. The journal's `toyquant-test bash[396012]:` prefixes, its `min_commission_per_order=0`
  style constant fields and the whole startup dump are not carried.
* **failure**: `[ToyQuant ALARM] DNA 异常退出 | 持仓: 0 | code=0` -- the position first (the only question a person asks
  at 03:00 is whether something is naked), the exit status, the last heartbeat and ten journal lines with the prefix
  stripped and the timestamp kept.

The configuration is one ignored file, `/etc/toyquant/notify.env`, because the SMTP password is a credential like the
venue's and lives where the others do:

    SMTP_HOST=smtp.example.com
    SMTP_PORT=587
    SMTP_USER=alerts@example.com
    SMTP_PASS=...
    SMTP_FROM=toyquant@example.com
    NOTIFY_TO=operator@example.com

Without that file the tool says so in the journal and exits 0: a notifier that fails because it is unconfigured is a second
failure on top of the one it was meant to report, and the unit it runs in is `oneshot`.

    python3 deploy/notify.py --unit toyquant-live@dna --event started --dry-run
    python3 deploy/notify.py --unit toyquant-live@dna.service --dry-run
    python3 deploy/notify.py --self-test
"""
import argparse
import os
import re
import socket
import subprocess
import sys
import time
from pathlib import Path

ENV_FILE = os.environ.get("TOYQUANT_NOTIFY_ENV") or "/etc/toyquant/notify.env"
# The host's live file is the second place, because the operator already keeps `SMTP_*` there: one file for the seat, the
# venue key and the mail, and `ALERT_EMAIL_TO` is accepted as the recipient beside `NOTIFY_TO`.
ENV_FILES = (ENV_FILE, "/etc/toyquant/live.env")
ETC_DIR = Path(os.environ.get("TOYQUANT_ETC_DIR", "/etc/toyquant"))
PROPERTIES = ("ActiveState", "SubState", "Result", "NRestarts", "ExecMainStatus")
# One mail per failure episode, not one per restart attempt (measured 2026-12-04: five mails for one crash loop).
COOLDOWN_SECONDS = float(os.environ.get("NOTIFY_COOLDOWN_SECONDS", "900"))
STATE_DIR = Path(os.environ.get("NOTIFY_STATE_DIR", "/var/lib/toyquant/notify"))
# The fields a journal line prints and no reader has ever needed: they are zero on every session.
ZERO_FIELDS = ("min_commission_per_order=0", "audit_fee_per_share=0", "clearing_fee_per_share=0",
               "maker_rebate_per_share=0", "regulatory_fee_rate=0", "fee_per_share=0")
# `Dec 06 15:55:27 toyquant-test bash[396012]: ` -> keep `15:55:27 ` and the message. The hostname and the unit's own
# process spelling are 70 % of a journal tail and 0 % of what the line says.
PREFIX = re.compile(r"^[A-Z][a-z]{2}\s+\d+\s+(\d{2}:\d{2}:\d{2})\s+\S+\s+[^:]+:\s*")
NUMBER = re.compile(r"-?\d+(?:\.\d+)?")


def load_settings():
    """The SMTP settings from the environment, then from the two operator files. A name already set is never overridden."""
    for path in ENV_FILES:
        try:
            with open(path) as handle:
                for line in handle:
                    line = line.strip()
                    if not line or line.startswith("#") or "=" not in line:
                        continue
                    name, _, value = line.partition("=")
                    os.environ.setdefault(name.strip(), value.strip().strip('"').strip("'"))
        except FileNotFoundError:
            continue
        except PermissionError:
            print(f"notify: {path} is not readable by this user", file=sys.stderr)
    settings = {name: os.environ.get(name, "") for name in
                ("SMTP_HOST", "SMTP_PORT", "SMTP_USER", "SMTP_PASS", "SMTP_FROM", "NOTIFY_TO", "ALERT_EMAIL_TO")}
    settings["NOTIFY_TO"] = settings["NOTIFY_TO"] or settings["ALERT_EMAIL_TO"]
    return settings


def unit_state(unit, lines=30):
    """The properties that name how a unit ended, and the tail of its journal. Missing systemd is not an error here."""
    state = {}
    for prop in PROPERTIES:
        try:
            state[prop] = subprocess.run(["systemctl", "show", "-p", prop, "--value", unit],
                                         capture_output=True, text=True, timeout=10).stdout.strip()
        except (OSError, subprocess.SubprocessError):
            state[prop] = "unavailable"
    try:
        tail = subprocess.run(["journalctl", "-u", unit, "-n", str(lines), "--no-pager", "-q"],
                              capture_output=True, text=True, timeout=20).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        tail = "journalctl is unavailable"
    return state, tail


def seat_of(unit):
    """`toyquant-live@dna.service` -> `dna`; the plain unit is seat 1 (`1`)."""
    name = unit.strip()
    instance = name.split("@", 1)[1] if "@" in name else "1"
    return instance.rsplit(".", 1)[0] if instance.endswith(".service") else instance


def unit_label(unit):
    """The mail's subject name for a failed unit: its seat for `toyquant-live@<seat>`, else the unit's own name.

    `seat_of` answers `1` for every unit without an instance (`toyquant-guard.service` and the rest), and a mail that
    says `1 异常退出` for a control-plane unit reads like a seat crash: measured 2026-12-12, the guard's schedule race
    mailed `1 异常退出 | 持仓: 未知 | code=1` and the owner asked which seat had died. A non-seat unit gets its own name
    and no position, because it has none.
    """
    if "@" in unit:
        return seat_of(unit).upper()
    return unit.split(".service", 1)[0].replace("toyquant-", "").replace("-", "_").upper()


def strip_prefix(line):
    """`Dec 06 15:55:27 host bash[1]: msg` -> `15:55:27 msg`; a line with no prefix is returned unchanged."""
    match = PREFIX.match(line)
    return f"{match.group(1)} {line[match.end():].strip()}" if match else line.strip()


def useful(lines):
    """The lines worth showing: no prefix, no constant-zero fields, no empty ones."""
    out = []
    for line in lines:
        line = strip_prefix(line)
        if not line:
            continue
        if any(field in line for field in ZERO_FIELDS):
            continue
        out.append(line)
    return out


def first_number(pattern, text):
    match = re.search(pattern, text)
    if not match:
        return None
    return float(match.group(1)) if match.lastindex else match.group(0)


def journal_facts(tail):
    """The values the summary is built from, read from the unit's own last words."""
    facts = {"symbol": "", "fee_bps": None, "equity": None, "position": None, "heartbeat": "",
             "started": [], "recon": ""}
    for line in tail.splitlines():
        clean = strip_prefix(line)
        if "[Mode: WebSocket]" in clean:
            match = re.search(r"symbol=(\S+)", clean)
            if match:
                facts["symbol"] = match.group(1)
            fee = first_number(r"maker_fee_rate=([0-9.]+)", clean)
            if fee is not None:
                facts["fee_bps"] = round(fee * 1e4, 2)
        equity = first_number(r"(?:venue_equity_usd|equity_usd|equity)=([0-9.]+)", clean)
        if equity is not None:
            facts["equity"] = equity
        if "[RECON] at=start" in clean:
            facts["recon"] = clean
        position = None
        for pattern in (r"position=(-?\d+)", r"pos=(-?\d+)", r"position_units=(-?\d+)"):
            position = first_number(pattern, clean)
            if position is not None:
                break
        if position is not None:
            facts["position"] = position
        if "[HEARTBEAT]" in clean:
            facts["heartbeat"] = clean
        if "[START] step=" in clean:
            facts["started"].append(clean)
    return facts


def env_value(name, seat):
    """One key from the seat's env file, then the shared file (the relay's own order: the seat's file wins)."""
    for path in (ETC_DIR / f"live-{seat}.env", ETC_DIR / "live.env"):
        try:
            for line in path.read_text(encoding="utf-8").splitlines():
                line = line.strip()
                line = re.sub(r"^export\s+", "", line)
                if line.startswith(f"{name}="):
                    return line.split("=", 1)[1].strip().strip('"').strip("'")
        except OSError:
            continue
    return ""


def seat_facts(seat):
    """The cell and the shield, from the files the engine was started with, not from a journal line."""
    facts = {"clip": None, "cap": None, "jump": "", "symbol": env_value("RELAY_INSTRUMENT", seat),
             "units_per_contract": 1e7}
    contract = first_number(r"([0-9.]+)", env_value("RELAY_CONTRACT_SIZE", seat) or "10") or 10.0
    facts["units_per_contract"] = contract * 1e6
    try:
        text = (ETC_DIR / f"live-{seat}.yaml").read_text(encoding="utf-8")
    except OSError:
        return facts
    def engine_number(key):
        match = re.search(rf"^[ \t]+{key}:[ \t]*([0-9.]+)", text, re.MULTILINE)
        return float(match.group(1)) if match else None
    units_per_contract = contract * 1e6
    order_size = engine_number("order_size")
    inventory = engine_number("inventory_limit")
    if order_size:
        facts["clip"] = round(order_size / units_per_contract, 1)
    if inventory:
        facts["cap"] = round(inventory / units_per_contract, 1)
    jump_bps = engine_number("jump_bps")
    if jump_bps:
        window = engine_number("jump_window_ms") or 0
        cooldown = engine_number("jump_cooldown_ms") or 0
        direction = "单侧" if re.search(r"^[ \t]+jump_directional:[ \t]*true", text, re.MULTILINE) else "双向"
        facts["jump"] = f"ON ({window:.0f}ms / {jump_bps:g}bps / {cooldown:.0f}ms, {direction})"
    else:
        facts["jump"] = "OFF"
    return facts


def position_text(position, units_per_contract=1e7):
    """`0 手 (安全，无裸露敞口)` or the signed size in contracts.

    The engine reports its position in units, one contract = ctVal x 1e6 units; the conversion comes from the seat's own
    contract size so a seat whose ctVal is not 10 does not print its size divided by the wrong number.
    """
    if position is None:
        return "未知", False
    contracts = position / units_per_contract if abs(position) > 1000 else position
    if contracts == 0:
        return "0 手 (安全，无裸露敞口)", False
    return f"{contracts:+.0f} 手", True


def compose_started(unit, state, tail, lines=5):
    """The start mail: seat, cell, fee, shield, and the three self-checks -- nothing else."""
    seat = seat_of(unit)
    facts = journal_facts(tail)
    cell = seat_facts(seat)
    symbol = cell["symbol"] or facts["symbol"] or "?"
    clip = f"{cell['clip']:g}" if cell["clip"] is not None else "?"
    cap = f"{cell['cap']:g}" if cell["cap"] is not None else "?"
    fee = f"{facts['fee_bps']:g} bps" if facts["fee_bps"] is not None else "?"
    equity = f"{facts['equity']:.2f} USDT" if facts["equity"] is not None else "?"
    shield = cell["jump"] or "OFF"
    market_port = env_value("RELAY_MARKET_LISTEN", seat) or "?"
    order_port = env_value("RELAY_ORDER_LISTEN", seat) or "?"
    subject = f"[ToyQuant ✅] {seat.upper()} 启动 | {clip}/{cap} | 冷却盾: {shield.split(' ')[0]}"
    body = [
        "=== 席位启动摘要 ===",
        f"状态:   OK 运行中 (quoting)",
        f"标的:   {symbol} (seat: {seat})",
        f"时间:   {time.strftime('%Y-%m-%d %H:%M:%S', time.gmtime())} UTC",
        f"主机:   {socket.gethostname()}",
        "",
        "=== 核心参数与账户 ===",
        f"初始权益:  {equity}",
        f"规格上限:  clip {clip} / cap {cap}",
        f"冷却盾牌:  {shield}",
        f"费率模型:  Maker {fee} (prorata)",
        "",
        "=== 启动自检 ===",
        f"[OK] 行情通道 ({market_port})" if any("market-feed" in line for line in facts["started"])
        else f"[--] 行情通道 ({market_port}) 尚未在日志出现",
        f"[OK] 交易通道 ({order_port})" if any("venue-transport" in line for line in facts["started"])
        else f"[--] 交易通道 ({order_port}) 尚未在日志出现",
        f"[OK] 账户权益查询完成" if facts["recon"] or facts["equity"] is not None else "[--] 账户权益查询未在日志中找到",
    ]
    # A start needs no log tail: the three self-checks are the evidence, and a dump here is what made the old mail
    # unreadable. The failure mail carries the lines instead.
    return subject, "\n".join(body) + "\n"


def compose_failure(unit, state, tail, lines=30):
    """The failure mail: the position first, then how it ended, then ten lines with the prefixes stripped."""
    seat = seat_of(unit)
    facts = journal_facts(tail)
    is_seat = "@" in unit
    cell = seat_facts(seat) if is_seat else {"symbol": "", "units_per_contract": 1e7}
    symbol = (cell["symbol"] or facts["symbol"] or "?") if is_seat else "n/a (not a seat)"
    if is_seat:
        position, naked = position_text(facts["position"], cell["units_per_contract"])
    else:
        position, naked = "n/a", False
    code = state.get("ExecMainStatus", "") or "?"
    result = state.get("Result", "") or "?"
    restarts = state.get("NRestarts", "") or "?"
    flag = " 🚨" if naked else ""
    subject = f"[ToyQuant 🚨] {unit_label(unit)} 异常退出 | 持仓: {position.split(' ')[0]}{flag} | code={code}"
    body = [
        "=== 异常摘要 ===",
        "状态:     ALARM 服务异常",
        f"标的:     {symbol} (seat: {seat})",
        f"时间:     {time.strftime('%Y-%m-%d %H:%M:%S', time.gmtime())} UTC",
        f"当前持仓: {position}",
        f"退出状态: Result={result} / ExecMainStatus={code} (Restarts: {restarts})",
        "",
        "=== 异常前最后心跳 ===",
        f"  {facts['heartbeat']}" if facts["heartbeat"] else "  (no [HEARTBEAT] line in the tail)",
        "",
        f"=== 精简日志 (最近 {min(10, max(lines, 1))} 条) ===",
    ]
    shown = useful(tail.splitlines())[-min(10, max(lines, 1)):]
    body += [f"  {line}" for line in shown] or ["  (the unit's journal is empty)"]
    # A single sentence about the ending, in place of systemd's four properties: the states are `activating` or
    # `condition` only when nothing is wrong, and printing them made every alarm look alike.
    if result == "success" and code == "0":
        body += ["", "说明: 退出码 0 但触发了告警钩子 (启动条件未满足或正常停止被计为失败)."]
    elif state.get("ActiveState") == "activating" or state.get("SubState") == "condition":
        body += ["", "说明: 单元尚未开始运行 (条件未满足); 输出是 systemd 的中间状态, 不是崩溃."]
    return subject, "\n".join(body) + "\n"


def send(subject, body, settings):
    """One SMTP message. Returns a sentence describing what happened, never raises."""
    import smtplib
    from email.message import EmailMessage
    message = EmailMessage()
    message["Subject"] = subject
    message["From"] = settings["SMTP_FROM"] or settings["SMTP_USER"]
    message["To"] = settings["NOTIFY_TO"]
    message.set_content(body)
    port = int(settings["SMTP_PORT"] or 587)
    try:
        if port == 465:
            server = smtplib.SMTP_SSL(settings["SMTP_HOST"], port, timeout=20)
        else:
            server = smtplib.SMTP(settings["SMTP_HOST"], port, timeout=20)
        with server:
            if port != 465:
                server.starttls()
            if settings["SMTP_USER"]:
                server.login(settings["SMTP_USER"], settings["SMTP_PASS"])
            server.send_message(message)
    except (OSError, smtplib.SMTPException) as error:
        return f"the mail could not be sent ({error})"
    return f"mailed {settings['NOTIFY_TO']} via {settings['SMTP_HOST']}:{port}"


def last_sent(unit):
    try:
        return float((STATE_DIR / f"{unit}.last").read_text(encoding="utf-8").strip())
    except (OSError, ValueError):
        return None


def should_send(unit, now=None, cooldown=None):
    now = time.time() if now is None else now
    cooldown = COOLDOWN_SECONDS if cooldown is None else cooldown
    last = last_sent(unit)
    return last is None or now - last >= cooldown


def mark_sent(unit, now=None):
    try:
        STATE_DIR.mkdir(parents=True, exist_ok=True)
        (STATE_DIR / f"{unit}.last").write_text(f"{(time.time() if now is None else now):.0f}\n", encoding="utf-8")
    except OSError:
        pass


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--unit", default=os.environ.get("NOTIFY_UNIT", ""),
                        help="the unit that failed; the systemd instance name when the template fires (%%i)")
    parser.add_argument("--event", choices=("failure", "started"), default="failure",
                        help="what happened: a unit failure (the default, `OnFailure=`'s job) or a session that started")
    parser.add_argument("--lines", type=int, default=30, help="journal lines to read (default 30)")
    parser.add_argument("--dry-run", action="store_true", help="print the mail instead of sending it")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.unit:
        print("notify: no --unit: nothing names what failed", file=sys.stderr)
        return 2
    settings = load_settings()
    state, tail = unit_state(args.unit, 40 if args.event == "started" else args.lines)
    if args.event == "started":
        # Sized for the start summary and taken before the engine has printed it: `ExecStartPost=` runs the moment the
        # process is spawned, so the [Mode] line, the [RECON] equity line and the two [START] checks are a second or
        # two away. Wait for them (bounded), then compose; a session that never prints them still gets a mail.
        for _ in range(15):
            facts = journal_facts(tail)
            if facts["recon"] and len(facts["started"]) >= 2:
                break
            time.sleep(1)
            state, tail = unit_state(args.unit, 40)
        subject, body = compose_started(args.unit, state, tail, args.lines)
    else:
        subject, body = compose_failure(args.unit, state, tail, args.lines)
    if args.dry_run:
        print(f"To: {settings['NOTIFY_TO'] or '<NOTIFY_TO is not set>'}\nSubject: {subject}\n\n{body}")
        return 0
    if not settings["SMTP_HOST"] or not settings["NOTIFY_TO"]:
        print(f"notify: {ENV_FILE} does not set SMTP_HOST and NOTIFY_TO; no mail sent for {args.unit}",
              file=sys.stderr)
        return 0
    # The cooldown covers the started event too: a crash loop restarts the unit up to StartLimitBurst times, and each
    # attempt's ExecStartPost mailed a "session started" for a session that never started (the 2026-12-04 five-mail
    # class, measured again 2026-12-11 in the unit review).
    if not should_send(args.unit):
        print(f"notify: {args.unit} mailed within the {COOLDOWN_SECONDS:.0f}s cooldown; suppressed this attempt "
              f"(the episode's count stays in the next mail's NRestarts)", file=sys.stderr)
        return 0
    result = send(subject, body, settings)
    if result.startswith("mailed"):
        mark_sent(args.unit)
    print(f"notify: {result}", file=sys.stderr)
    return 0


TAIL_STARTED = """Dec 06 12:30:01 toyquant-test python3[384889]: [Mode: WebSocket] endpoint=127.0.0.1:8765 target=/ symbol=UP-USDT-SWAP strategy=active_l2 queue_model=prorata maker_fee_rate=0.0002 min_commission_per_order=0 regulatory_fee_rate=0 clearing_fee_per_share=0 audit_fee_per_share=0 maker_rebate_per_share=0 fee_per_share=0
Dec 06 12:30:02 toyquant-test python3[384889]: [RECON] at=start venue_equity_usd=486.84 ledger_equity_usd=486.84 equity_break_usd=0 tolerance_usd=0.05 status=ok
Dec 06 12:30:02 toyquant-test bash[384889]: [START] step=venue-transport endpoint=127.0.0.1:8766
Dec 06 12:30:02 toyquant-test bash[384889]: [START] step=market-feed endpoint=127.0.0.1:8765 target=/
Dec 06 12:30:03 toyquant-test systemd[1]: Started toyquant-live@up.service - ToyQuant live session, seat up (relay and engine)."""

TAIL_FAILURE = """Dec 06 15:55:20 toyquant-test python3[384889]: [HEARTBEAT] state=quoting quote_age_ms=14247 risk_pause=2 position=0 fills=0
Dec 06 15:55:27 toyquant-test systemd[1]: toyquant-live@dna.service: Failed with result 'exit-code'.
Dec 06 15:55:27 toyquant-test systemd[1]: Failed to start toyquant-live@dna.service - ToyQuant live session, seat dna (relay and engine)."""


def self_test():
    """The two mails a reader gets, and the extraction rules they rest on."""
    import tempfile

    state = {"ActiveState": "failed", "SubState": "failed", "Result": "exit-code", "NRestarts": "5",
             "ExecMainStatus": "1"}
    # A temporary seat: yaml with the cell and the shield, env with the instrument and ports.
    etc = Path(tempfile.mkdtemp())
    (etc / "live-up.env").write_text("RELAY_INSTRUMENT=UP-USDT-SWAP\nRELAY_CONTRACT_SIZE=10\n"
                                     "RELAY_MARKET_LISTEN=127.0.0.1:8765\nRELAY_ORDER_LISTEN=127.0.0.1:8766\n")
    (etc / "live-up.yaml").write_text("engine:\n  symbol: UP-USDT-SWAP\n  order_size: 120000000\n"
                                      "  inventory_limit: 350000000\n")
    globals()["ETC_DIR"] = etc

    # Rule 1: the journal prefix is stripped and the constant-zero fields dropped.
    assert strip_prefix("Dec 06 15:55:27 toyquant-test bash[396012]: [START] step=x") == "15:55:27 [START] step=x"
    kept = useful(["Dec 06 12:30:01 h b[1]: [Mode: WebSocket] symbol=UP-USDT-SWAP maker_fee_rate=0.0002 "
                   "min_commission_per_order=0"])
    assert not any("min_commission_per_order" in line for line in kept), kept

    # Rule 2: the start mail carries the seat, the cell, the fee and the shield, in the subject and the body.
    subject, body = compose_started("toyquant-live@up", state, TAIL_STARTED, lines=5)
    assert subject.startswith("[ToyQuant ✅] UP 启动 | 12/35 | 冷却盾: OFF"), subject
    for needle in ("UP-USDT-SWAP", "486.84", "2 bps", "127.0.0.1:8765", "127.0.0.1:8766", "clip 12 / cap 35"):
        assert needle in body, (needle, body)

    # Rule 3: the failure mail puts the position in the subject and on its own line, and flags a naked one.
    subject, body = compose_failure("toyquant-live@dna.service", state, TAIL_FAILURE, lines=30)
    assert subject.startswith("[ToyQuant 🚨] DNA 异常退出 | 持仓: 0 | code=1"), subject
    assert "当前持仓: 0 手 (安全，无裸露敞口)" in body
    naked_tail = TAIL_FAILURE.replace("position=0", "position=120000000")
    subject, body = compose_failure("toyquant-live@dna.service", state, naked_tail, lines=30)
    assert "持仓: +12" in subject and "🚨" in subject, subject
    assert "当前持仓: +12 手" in body, body

    # A failure of a control-plane unit is not a seat crash: it gets its own name and no position. Measured 2026-12-12,
    # the guard's schedule race mailed `1 异常退出 | 持仓: 未知 | code=1` and the owner asked which seat had died.
    subject, body = compose_failure("toyquant-guard.service", state, TAIL_FAILURE, lines=30)
    assert subject.startswith("[ToyQuant 🚨] GUARD 异常退出 | 持仓: n/a | code=1"), subject
    assert "n/a (not a seat)" in body and "当前持仓: n/a" in body, body

    # Rule 4: no meaningless systemd state words; a condition skip says what it is in one sentence.
    state_skip = {"ActiveState": "activating", "SubState": "condition", "Result": "success", "NRestarts": "0",
                  "ExecMainStatus": "0"}
    _, body = compose_failure("toyquant-live@dna.service", state_skip, "line")
    assert "ActivatingState" not in body and "ActiveState" not in body.replace("activating", ""), body
    assert "条件未满足" in body, body

    # The properties come from systemd when it exists and are named `unavailable` when it does not.
    quiet_state, quiet_tail = unit_state("toyquant-no-such-unit.service")
    assert set(PROPERTIES) <= set(quiet_state), quiet_state
    assert compose_failure("toyquant-no-such-unit.service", quiet_state, quiet_tail)[1]
    # A mail with no recipient is a message nobody reads, and a failed SMTP connection is reported rather than raised.
    assert "could not be sent" in send("s", "b", {"SMTP_HOST": "127.0.0.1", "SMTP_PORT": "1",
                                                  "SMTP_USER": "", "SMTP_PASS": "",
                                                  "SMTP_FROM": "a@b", "NOTIFY_TO": "c@d"})
    # The cooldown: a fresh episode mails, the same unit inside the window is suppressed, and it mails again after it.
    globals()["STATE_DIR"] = Path(tempfile.mkdtemp())
    globals()["COOLDOWN_SECONDS"] = 900.0
    assert should_send("toyquant-relay.service", now=1000.0)
    mark_sent("toyquant-relay.service", now=1000.0)
    assert not should_send("toyquant-relay.service", now=1001.0)
    assert should_send("toyquant-relay.service", now=2000.0)
    assert should_send("toyquant-live.service", now=1001.0)
    # Both operator files are consulted, and the recipient answers to two names.
    assert ENV_FILES == (ENV_FILE, "/etc/toyquant/live.env"), ENV_FILES
    os.environ.pop("NOTIFY_TO", None)
    os.environ["ALERT_EMAIL_TO"] = "operator@example.com"
    assert load_settings()["NOTIFY_TO"] == "operator@example.com", load_settings()
    print("notify self-test OK (prefix stripped, zero fields dropped, started subject/body, failure position + naked "
          "flag, systemd words hidden, cooldown)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
