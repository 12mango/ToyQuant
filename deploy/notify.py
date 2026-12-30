#!/usr/bin/env python3
"""One mail when a unit fails or a live session starts, written for a phone lock screen rather than for a journal reader.

`deploy/toyquant-live@.service` carries `OnFailure=toyquant-notify@%n.service` and an `ExecStartPost=... --event started`,
so the instantiation names the unit and this file turns its journal into two short, plain-text mails:

* **started**: `[ToyQuant ✅] UP 启动 | N0 34.40 / stop 88.50 | 冷却盾: ON` (USD-cap risk block; legacy profiles without
  `usd_cap_k` keep `clip/cap` in the subject) -- the seat, the fee, the shield's state and the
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

Every attempted alert -- a mail that was sent, a send that failed, an attempt with no SMTP settings and one suppressed by
the cooldown -- is appended to `STATE_DIR/alerts.jsonl` (default `/var/lib/toyquant/notify`): one JSON object per line with
the UTC timestamp, unit, subject, body, send result and `sent` flag. The archive rotates to `alerts.jsonl.1` once it passes
`ALERT_MAX_BYTES` (4 MiB), and a write failure is one sentence on stderr, never a lost mail. `--dry-run` records nothing.
The next session reads it through `--ops triage` (`deploy/alert_triage.py`), so what was mailed survives without the
operator's mailbox.

    python3 deploy/notify.py --unit toyquant-live@dna --event started --dry-run
    python3 deploy/notify.py --unit toyquant-live@dna.service --dry-run
    python3 deploy/notify.py --self-test
"""
import argparse
import json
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
ETC_DIR = Path(os.environ.get("TOYQUANT_ETC_DIR", "/etc/toyquant"))
# The names load_settings reads from the environment and from the two operator files. Kept here so the self-test can
# clear and restore exactly these names around its isolation block.
SETTING_NAMES = ("SMTP_HOST", "SMTP_PORT", "SMTP_USER", "SMTP_PASS", "SMTP_FROM", "NOTIFY_TO", "ALERT_EMAIL_TO")


def env_files():
    """The two operator files load_settings reads, resolved at call time.

    The first follows ENV_FILE (``TOYQUANT_NOTIFY_ENV`` at import, ``/etc/toyquant/notify.env`` by default); the
    second follows ETC_DIR (``TOYQUANT_ETC_DIR``, ``/etc/toyquant`` by default). Resolving both at call time lets the
    self-test point them at a nonexistent temp directory instead of reading the host's real notify.env/live.env and
    asserting defaults against whatever credentials the operator installed there. A real run sees the same two paths
    as before: ``ENV_FILE`` and ``/etc/toyquant/live.env``.
    """
    return (ENV_FILE, str(ETC_DIR / "live.env"))


PROPERTIES = ("ActiveState", "SubState", "Result", "NRestarts", "ExecMainStatus")
# One mail per failure episode, not one per restart attempt (measured 2026-12-04: five mails for one crash loop).
COOLDOWN_SECONDS = float(os.environ.get("NOTIFY_COOLDOWN_SECONDS", "900"))
STATE_DIR = Path(os.environ.get("NOTIFY_STATE_DIR", "/var/lib/toyquant/notify"))
# The durable alert archive: one JSON line per attempted alert, one generation of rotation at 4 MiB. `--ops triage`
# (`deploy/alert_triage.py`) reads it when the operator's mailbox is not the place to look.
ALERT_ARCHIVE = "alerts.jsonl"
ALERT_MAX_BYTES = int(os.environ.get("NOTIFY_ALERT_MAX_BYTES", str(4 * 1024 * 1024)))
# The fields a journal line prints and no reader has ever needed: they are zero on every session.
ZERO_FIELDS = ("min_commission_per_order=0", "audit_fee_per_share=0", "clearing_fee_per_share=0",
               "maker_rebate_per_share=0", "regulatory_fee_rate=0", "fee_per_share=0")
# `Dec 06 15:55:27 toyquant-test bash[396012]: ` -> keep `15:55:27 ` and the message. The hostname and the unit's own
# process spelling are 70 % of a journal tail and 0 % of what the line says.
PREFIX = re.compile(r"^[A-Z][a-z]{2}\s+\d+\s+(\d{2}:\d{2}:\d{2})\s+\S+\s+[^:]+:\s*")
NUMBER = re.compile(r"-?\d+(?:\.\d+)?")


def load_settings():
    """The SMTP settings from the environment, then from the two operator files. A name already set is never overridden."""
    for path in env_files():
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
    settings = {name: os.environ.get(name, "") for name in SETTING_NAMES}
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
        # A flat start prints `[RECON] at=start ...`; a Phase 3 adopted start prints `[RECON] baseline ... at=start ...`
        # (its at-start comparison is a tautology by construction). Either is the start's equity line; without this the
        # started mail for an adopted start would always wait the full 15 s.
        if "[RECON] at=start" in clean or ("[RECON] baseline" in clean and "at=start" in clean):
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


def guard_alarm_of(tail):
    """The guard's alarm class and seat from its journal tail, or '' for any other failure.

    The guard writes `reject_guard: ADAPTER_CAP seat=nes ...` or `reject_guard: REFUSAL_STORM seat=...`; a control-plane
    failure's subject that names the class and seat is intelligible without borrowing a seat's `持仓` slot (the
    2026-12-18 cap loop is a guard alarm, not a seat crash). Anything else keeps the existing unit subject.
    """
    for line in reversed(tail.splitlines()):
        clean = strip_prefix(line)
        if "reject_guard: ADAPTER_CAP" in clean or "reject_guard: REFUSAL_STORM" in clean:
            cls = "adapter_cap" if "ADAPTER_CAP" in clean else "refusal storm"
            seat = re.search(r"\bseat=([a-z0-9]+)", clean)
            return f"{seat.group(1).upper()} {cls}" if seat else cls
    return ""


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
             "units_per_contract": 1e7, "risk": "", "risk_short": ""}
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
    # The USD-cap profiles (live since 2026-12-23; UP 8x N3440 and AEON $400 on 2026-12-30) declare their risk in
    # dollars, not in the old schedule clip/cap: N0 target_notional_usd, L_max = K*N0 (usd_cap_k), the Policy-B stop
    # kill_switch_loss_usd and the 1.5x exposure max_exposure_usd. The start mail read only order_size/inventory_limit
    # and mailed `启动 | 10/50` after the UP 8x switch (owner 2026-12-30: "模板还是旧参数"); prefer the risk block
    # when all four keys exist, and keep clip/cap as the legacy fallback for non-USD-cap profiles.
    n0 = engine_number("target_notional_usd")
    k = engine_number("usd_cap_k")
    stop = engine_number("kill_switch_loss_usd")
    exposure = engine_number("max_exposure_usd")
    if n0 is not None and k and stop is not None and exposure is not None:
        facts["risk"] = (f"N0 ${n0:.2f} · L_max ${n0 * k:.2f} · stop ${stop:.2f} · "
                         f"exposure ${exposure:.2f}")
        facts["risk_short"] = f"N0 {n0:.2f} / stop {stop:.2f}"
    jump_bps = engine_number("jump_bps")
    jump_bps_per_tick = engine_number("jump_bps_per_tick")
    if jump_bps or jump_bps_per_tick:
        window = engine_number("jump_window_ms") or 0
        cooldown = engine_number("jump_cooldown_ms") or 0
        direction = "单侧" if re.search(r"^[ \t]+jump_directional:[ \t]*true", text, re.MULTILINE) else "双向"
        # The tick-scaled ruler is a multiplier with a 20 bps floor: report the formula, not an OFF shield, so the
        # start mail of a seat that armed `--jump-bps-per-tick` (UP from 2026-12-22) does not read as disarmed.
        ruler = f"{jump_bps:g}bps" if jump_bps else f"{jump_bps_per_tick:g}x tick_bps, floor 20bps"
        facts["jump"] = f"ON ({window:.0f}ms / {ruler} / {cooldown:.0f}ms, {direction})"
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
    if cell.get("risk_short"):
        subject = f"[ToyQuant ✅] {seat.upper()} 启动 | {cell['risk_short']} | 冷却盾: {shield.split(' ')[0]}"
    else:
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
        *([f"风控参数:  {cell['risk']}"] if cell.get("risk") else [f"规格上限:  clip {clip} / cap {cap}"]),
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
    guard_label = "" if is_seat else guard_alarm_of(tail)
    if is_seat:
        subject = f"[ToyQuant 🚨] {unit_label(unit)} 异常退出 | 持仓: {position.split(' ')[0]}{flag} | code={code}"
    elif guard_label:
        # A guard alarm names the class and seat in the subject, with no seat-shaped `持仓` slot: the 2026-12-18 cap
        # loop's guard mail must read as a guard alarm, not as a seat crash.
        subject = f"[ToyQuant 🚨] {unit_label(unit)} 告警 | {guard_label} | code={code}"
    else:
        # A control-plane unit has no position; do not print "持仓: n/a" in a seat-shaped alarm. A systemd timeout
        # names itself (the guard's 2026-12-18 60 s timeout read as a crash otherwise).
        what = "超时终止" if result == "timeout" else "异常退出"
        subject = f"[ToyQuant 🚨] {unit_label(unit)} {what} | code={code}"
    body = [
        "=== 异常摘要 ===",
        "状态:     ALARM 服务异常",
        f"标的:     {symbol} (seat: {seat})",
        f"时间:     {time.strftime('%Y-%m-%d %H:%M:%S', time.gmtime())} UTC",
        f"当前持仓: {position if is_seat else 'n/a (非交易单元，无持仓)'}",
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
    if result == "timeout":
        body += ["", "说明: systemd 在 TimeoutStartSec 内未完成, 超时后被 SIGTERM 终止 (Result=timeout, code=15).",
                 "      该单元是只读/一次性任务; 先看它是否扫描了过大的记录或等待了过久的依赖."]
    elif result == "success" and code == "0":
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


def state_dir():
    """The state directory, resolved at call time: the self-test swaps the module global for a temporary directory."""
    return STATE_DIR


def last_sent(unit):
    try:
        return float((state_dir() / f"{unit}.last").read_text(encoding="utf-8").strip())
    except (OSError, ValueError):
        return None


def should_send(unit, now=None, cooldown=None):
    now = time.time() if now is None else now
    cooldown = COOLDOWN_SECONDS if cooldown is None else cooldown
    last = last_sent(unit)
    return last is None or now - last >= cooldown


def mark_sent(unit, now=None):
    try:
        state_dir().mkdir(parents=True, exist_ok=True)
        (state_dir() / f"{unit}.last").write_text(f"{(time.time() if now is None else now):.0f}\n", encoding="utf-8")
    except OSError:
        pass


def alert_record(event, unit, subject, body, result, sent, now=None):
    """One archive row: the UTC timestamp, what the mail said and how the send ended."""
    epoch = int(time.time() if now is None else now)
    return {
        "schema": 1,
        "ts": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(epoch)),
        "epoch": epoch,
        "event": event,
        "unit": unit,
        "subject": subject,
        "body": body,
        "result": result,
        "sent": bool(sent),
        "host": socket.gethostname(),
    }


def record_alert(event, unit, subject, body, result, sent, now=None):
    """Append one alert to `alerts.jsonl`, rotating the old file to `alerts.jsonl.1` past ALERT_MAX_BYTES.

    The archive is for the next session, never a reason for this one to miss a mail: an OSError is one sentence on
    stderr and the notification carries on.
    """
    path = state_dir() / ALERT_ARCHIVE
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.exists() and path.stat().st_size > ALERT_MAX_BYTES:
            os.replace(path, path.with_name(path.name + ".1"))
        line = json.dumps(alert_record(event, unit, subject, body, result, sent, now), ensure_ascii=False)
        with open(path, "a", encoding="utf-8") as handle:
            handle.write(line + "\n")
    except OSError as error:
        print(f"notify: the alert archive could not be written ({error})", file=sys.stderr)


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
        record_alert(args.event, args.unit, subject, body,
                     "no mail sent: SMTP_HOST/NOTIFY_TO are not configured", False)
        return 0
    # The cooldown covers the started event too: a crash loop restarts the unit up to StartLimitBurst times, and each
    # attempt's ExecStartPost mailed a "session started" for a session that never started (the 2026-12-04 five-mail
    # class, measured again 2026-12-11 in the unit review).
    if not should_send(args.unit):
        print(f"notify: {args.unit} mailed within the {COOLDOWN_SECONDS:.0f}s cooldown; suppressed this attempt "
              f"(the episode's count stays in the next mail's NRestarts)", file=sys.stderr)
        record_alert(args.event, args.unit, subject, body,
                     f"no mail sent: suppressed by the {COOLDOWN_SECONDS:.0f}s cooldown", False)
        return 0
    result = send(subject, body, settings)
    sent = result.startswith("mailed")
    if sent:
        mark_sent(args.unit)
    print(f"notify: {result}", file=sys.stderr)
    record_alert(args.event, args.unit, subject, body, result, sent)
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
    """The two mails a reader gets, the extraction rules they rest on and the durable alert archive."""
    import contextlib
    import io
    import tempfile

    original_env_file = ENV_FILE
    original_settings = {name: os.environ.get(name) for name in SETTING_NAMES}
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
    # A Phase 3 adopted start's baseline line is the start's equity line too (no 15 s wait in the started mail).
    TAIL_ADOPTED = (
        "Dec 31 00:00:02 toyquant-test bash[1]: [START] step=position-adopt q_units=-6960000000 q_contracts=-696 "
        "mark=0.0128 avg_px=0.01271 equity=1964.07 l_max_ct=700 exposure_usd=89.08 cap_usd=600 pending=0 mode=adopt cancels=2\n"
        "Dec 31 00:00:02 toyquant-test bash[1]: [RECON] baseline position_units=-6960000000 source=venue-adopted at=start "
        "mark=0.0128 avg_px=0.01271 opening_equity_usd=1964.07 entry_fees_attributed=0 pre_adoption_pnl=in_opening_equity\n"
        "Dec 31 00:00:02 toyquant-test bash[1]: [START] step=market-feed endpoint=127.0.0.1:8765 target=/\n")
    adopted_facts = journal_facts(TAIL_ADOPTED)
    assert "[RECON] baseline" in adopted_facts["recon"] and "at=start" in adopted_facts["recon"], adopted_facts
    assert len(adopted_facts["started"]) == 2 and adopted_facts["position"] == -6960000000, adopted_facts
    subject, body = compose_started("toyquant-live@up", state, TAIL_STARTED, lines=5)
    assert subject.startswith("[ToyQuant ✅] UP 启动 | 12/35 | 冷却盾: OFF"), subject
    for needle in ("UP-USDT-SWAP", "486.84", "2 bps", "127.0.0.1:8765", "127.0.0.1:8766", "clip 12 / cap 35"):
        assert needle in body, (needle, body)
    # The tick-scaled jump ruler (owner decision 2026-12-21) reads as the formula, not OFF: the UP seat's live ruler
    # from 2026-12-22 is `jump_bps_per_tick: 1.5` with no `jump_bps` line.
    (etc / "live-formula.env").write_text("RELAY_INSTRUMENT=UP-USDT-SWAP\nRELAY_CONTRACT_SIZE=10\n")
    (etc / "live-formula.yaml").write_text("engine:\n  symbol: UP-USDT-SWAP\n  order_size: 120000000\n"
                                           "  inventory_limit: 350000000\n  jump_window_ms: 1000\n"
                                           "  jump_bps_per_tick: 1.5\n  jump_cooldown_ms: 5000\n")
    formula_subject, formula_body = compose_started("toyquant-live@formula", state, TAIL_STARTED, lines=5)
    assert formula_subject.startswith("[ToyQuant ✅] FORMULA 启动 | 12/35 | 冷却盾: ON"), formula_subject
    assert "冷却盾牌:  ON (1000ms / 1.5x tick_bps, floor 20bps / 5000ms, 双向)" in formula_body, formula_body
    # The USD-cap risk block (owner 2026-12-30, UP 8x N3440): the old clip/cap subject read `10/50` for the 8x seat.
    (etc / "live-risk.env").write_text("RELAY_INSTRUMENT=UP-USDT-SWAP\nRELAY_CONTRACT_SIZE=10\n"
                                       "RELAY_MARKET_LISTEN=127.0.0.1:8765\nRELAY_ORDER_LISTEN=127.0.0.1:8766\n")
    (etc / "live-risk.yaml").write_text("engine:\n  symbol: UP-USDT-SWAP\n  order_size: 100000000\n"
                                       "  inventory_limit: 500000000\n  target_notional_usd: 34.4\n"
                                       "  usd_cap_k: 12\n  kill_switch_loss_usd: 88.50\n"
                                       "  max_exposure_usd: 619.2\n  jump_window_ms: 1000\n  jump_bps: 20\n"
                                       "  jump_cooldown_ms: 5000\n")
    risk_subject, risk_body = compose_started("toyquant-live@risk", state, TAIL_STARTED, lines=5)
    assert risk_subject.startswith("[ToyQuant ✅] RISK 启动 | N0 34.40 / stop 88.50 | 冷却盾: ON"), risk_subject
    assert "风控参数:  N0 $34.40 · L_max $412.80 · stop $88.50 · exposure $619.20" in risk_body, risk_body
    assert "10/50" not in risk_subject and "规格上限" not in risk_body, (risk_subject, risk_body)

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
    assert subject.startswith("[ToyQuant 🚨] GUARD 异常退出 | code=1"), subject
    assert "持仓" not in subject.split("] ", 1)[1], subject
    assert "n/a (not a seat)" in body and "当前持仓: n/a (非交易单元" in body, body
    # A systemd timeout of a control-plane unit names itself; 2026-12-18 the guard was killed at 60 s (code=15) and
    # the old subject said "GUARD 异常退出 | 持仓: n/a | code=15".
    state_to = {"ActiveState": "failed", "SubState": "failed", "Result": "timeout", "NRestarts": "0",
                "ExecMainStatus": "15"}
    subject, body = compose_failure("toyquant-guard.service", state_to, TAIL_FAILURE, lines=30)
    assert subject.startswith("[ToyQuant 🚨] GUARD 超时终止 | code=15"), subject
    assert "Result=timeout" in body and "TimeoutStartSec" in body and "SIGTERM" in body, body
    assert "当前持仓: n/a (非交易单元" in body, body
    # The adapter-cap guard alarm names its class and seat in the subject, with no seat-shaped `持仓` slot: the
    # 2026-12-18 NES/UP cap loop must read as a guard alarm rather than a seat crash. The guard line is the evidence.
    tail_guard_cap = ("Dec 18 09:10:00 toyquant-test bash[1]: guard: nes ALARM\n"
                      "Dec 18 09:10:00 toyquant-test bash[1]: reject_guard: ADAPTER_CAP seat=nes orders_sent=4000 "
                      "max_orders=4000 refused_by_adapter=0 position=0 state=adapter_cap")
    subject, body = compose_failure("toyquant-guard.service", state, tail_guard_cap, lines=30)
    assert subject == "[ToyQuant 🚨] GUARD 告警 | NES adapter_cap | code=1", subject
    assert "持仓" not in subject.split("] ", 1)[1], subject
    assert "ADAPTER_CAP seat=nes" in body, body
    tail_guard_storm = "Dec 18 09:10:00 toyquant-test bash[1]: reject_guard: REFUSAL_STORM seat=up refused_delta=12"
    subject, _ = compose_failure("toyquant-guard.service", state, tail_guard_storm, lines=30)
    assert subject == "[ToyQuant 🚨] GUARD 告警 | UP refusal storm | code=1", subject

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
    # Both operator files are consulted, and the recipient answers to two names. The paths resolve at call time from
    # ENV_FILE and ETC_DIR: the self-test moves both to a nonexistent temp directory, so a real /etc/toyquant/notify.env
    # or live.env installed on the host cannot turn this check into a false failure (nor can this check read it).
    assert env_files() == (ENV_FILE, str(etc / "live.env")), env_files()
    missing_dir = Path(tempfile.mkdtemp())
    missing_notify = missing_dir / "notify.env"
    missing_live = missing_dir / "live.env"
    for name in SETTING_NAMES:
        os.environ.pop(name, None)
    os.environ["ALERT_EMAIL_TO"] = "operator@example.com"
    try:
        globals()["ENV_FILE"] = str(missing_notify)
        globals()["ETC_DIR"] = missing_dir
        assert env_files() == (str(missing_notify), str(missing_live)), env_files()
        assert not missing_notify.exists() and not missing_live.exists()
        assert load_settings()["NOTIFY_TO"] == "operator@example.com", load_settings()
        assert load_settings()["SMTP_HOST"] == "", load_settings()
        # Positive checks that env_files() is what load_settings reads, in order: the second path alone supplies the
        # recipient and SMTP host, and the first path's NOTIFY_TO wins beside the second's SMTP_HOST (setdefault).
        missing_live.write_text("ALERT_EMAIL_TO=live@example.com\nSMTP_HOST=smtp.live.example\n")
        for name in SETTING_NAMES:
            os.environ.pop(name, None)
        live = load_settings()
        assert live["NOTIFY_TO"] == "live@example.com" and live["SMTP_HOST"] == "smtp.live.example", live
        missing_notify.write_text("NOTIFY_TO=notify@example.com\n")
        for name in SETTING_NAMES:
            os.environ.pop(name, None)
        both = load_settings()
        assert both["NOTIFY_TO"] == "notify@example.com", both
        assert both["SMTP_HOST"] == "smtp.live.example", both
    finally:
        # Restore the operator's notify path and environment; ETC_DIR stays the self-test's own seat directory, which
        # the compose and main-path checks below read (it was a temp dir before this change too).
        globals()["ENV_FILE"] = original_env_file
        globals()["ETC_DIR"] = etc
        for name, value in original_settings.items():
            if value is None:
                os.environ.pop(name, None)
            else:
                os.environ[name] = value

    # The archive: one JSON object per line, UTF-8 with the emoji and Chinese kept readable, oldest first.
    archive_dir = Path(tempfile.mkdtemp())
    globals()["STATE_DIR"] = archive_dir
    globals()["ALERT_MAX_BYTES"] = 4 * 1024 * 1024
    started_subject = "[ToyQuant ✅] UP 启动 | 12/35 | 冷却盾: OFF"
    started_body = "=== 席位启动摘要 ===\n状态:   OK 运行中 (quoting)\n"
    failure_subject = "[ToyQuant 🚨] DNA 异常退出 | 持仓: 0 | code=1"
    failure_body = "=== 异常摘要 ===\n当前持仓: 0 手 (安全，无裸露敞口)\n"
    record_alert("started", "toyquant-live@up", started_subject, started_body,
                 "mailed operator@example.com via smtp.example.com:587", True)
    record_alert("failure", "toyquant-live@dna.service", failure_subject, failure_body,
                 "the mail could not be sent (connection refused)", False)
    raw = (archive_dir / "alerts.jsonl").read_text(encoding="utf-8")
    lines = raw.splitlines()
    assert len(lines) == 2 and raw.endswith("\n") and raw.count("\n") == 2, raw
    # ensure_ascii=False: the emoji and the Chinese are in the file itself, not \uXXXX escapes.
    assert "🚨" in raw and "异常退出" in raw and "\\u" not in raw, raw
    first, second = [json.loads(line) for line in lines]
    assert first["event"] == "started" and second["event"] == "failure", (first, second)
    assert first["unit"] == "toyquant-live@up" and second["unit"] == "toyquant-live@dna.service"
    assert first["subject"] == started_subject and first["body"] == started_body, first
    assert second["subject"] == failure_subject and second["body"] == failure_body, second
    assert first["sent"] is True and second["sent"] is False, (first["sent"], second["sent"])
    assert first["result"].startswith("mailed") and "could not be sent" in second["result"]
    assert list(first) == ["schema", "ts", "epoch", "event", "unit", "subject", "body", "result", "sent",
                           "host"], list(first)
    assert first["schema"] == 1 and isinstance(first["epoch"], int) and not isinstance(first["epoch"], bool)
    assert abs(first["epoch"] - time.time()) < 60, first["epoch"]
    assert re.fullmatch(r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z", first["ts"]), first["ts"]
    assert first["host"] == socket.gethostname() and second["host"] == socket.gethostname()

    # A broken archive (STATE_DIR is a regular file, so mkdir fails) is one stderr sentence and no exception: the
    # archive is a second priority behind getting the mail out.
    blocked = Path(tempfile.mkdtemp()) / "not-a-directory"
    blocked.write_text("x", encoding="utf-8")
    globals()["STATE_DIR"] = blocked
    stderr = io.StringIO()
    with contextlib.redirect_stderr(stderr):
        record_alert("failure", "toyquant-live@up", "s", "b", "mailed a@b", True)
    report = stderr.getvalue()
    assert "notify: the alert archive could not be written (" in report, report
    assert len(report.strip().splitlines()) == 1, report

    # Rotation: past ALERT_MAX_BYTES the whole archive moves to alerts.jsonl.1 and the newest alert opens a new file.
    rotated = Path(tempfile.mkdtemp())
    globals()["STATE_DIR"] = rotated
    globals()["ALERT_MAX_BYTES"] = 1024 * 1024
    record_alert("started", "toyquant-live@up", "rotation old", "old body", "mailed old@example.com", True)
    one_size = (rotated / "alerts.jsonl").stat().st_size
    globals()["ALERT_MAX_BYTES"] = one_size + 16
    record_alert("started", "toyquant-live@up", "rotation older", "older body", "mailed older@example.com", True)
    two_size = (rotated / "alerts.jsonl").stat().st_size
    assert two_size > globals()["ALERT_MAX_BYTES"], (two_size, globals()["ALERT_MAX_BYTES"])
    assert not (rotated / "alerts.jsonl.1").exists()
    globals()["ALERT_MAX_BYTES"] = two_size - 1
    record_alert("failure", "toyquant-live@dna.service", "rotation newest", "newest body",
                 "the mail could not be sent (x)", False)
    kept = [json.loads(line) for line in (rotated / "alerts.jsonl").read_text(encoding="utf-8").splitlines()]
    rolled = [json.loads(line) for line in (rotated / "alerts.jsonl.1").read_text(encoding="utf-8").splitlines()]
    assert [row["subject"] for row in kept] == ["rotation newest"], kept
    assert [row["subject"] for row in rolled] == ["rotation old", "rotation older"], rolled
    globals()["ALERT_MAX_BYTES"] = 4 * 1024 * 1024

    # main()'s branches with the journal and SMTP layer stubbed: nothing leaves the test, and each branch's archive
    # decision is checked end to end.
    def run_main(argv, settings, send_result=None, tail=TAIL_FAILURE):
        saved = (sys.argv, globals()["unit_state"], globals()["load_settings"], globals()["send"])
        sent_subjects = []

        def stub_send(subject, body, smtp_settings):
            sent_subjects.append(subject)
            if send_result is None:
                raise AssertionError("send() must not be called on this path")
            return send_result

        sys.argv = ["notify.py"] + argv
        globals()["unit_state"] = lambda unit, lines=30: (state, tail)
        globals()["load_settings"] = lambda: dict(settings)
        globals()["send"] = stub_send
        out, err = io.StringIO(), io.StringIO()
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = main()
        finally:
            sys.argv, globals()["unit_state"], globals()["load_settings"], globals()["send"] = saved
        return code, out.getvalue(), err.getvalue(), sent_subjects

    configured = {"SMTP_HOST": "smtp.example.com", "SMTP_PORT": "587", "SMTP_USER": "", "SMTP_PASS": "",
                  "SMTP_FROM": "a@b", "NOTIFY_TO": "operator@example.com", "ALERT_EMAIL_TO": ""}
    unconfigured = dict(configured, SMTP_HOST="")

    # --dry-run prints the composed mail and records nothing: no send and no state directory is even created.
    dry_dir = Path(tempfile.mkdtemp()) / "state"
    globals()["STATE_DIR"] = dry_dir
    code, out, err, sent_subjects = run_main(["--unit", "toyquant-live@up", "--event", "started", "--dry-run"],
                                             configured, tail=TAIL_STARTED)
    assert code == 0 and err == "" and sent_subjects == [], (code, err, sent_subjects)
    assert "Subject: [ToyQuant ✅] UP 启动 | 12/35 | 冷却盾: OFF" in out, out
    assert "To: operator@example.com" in out, out
    assert not dry_dir.exists(), dry_dir

    # No SMTP settings: the existing stderr line and exit 0 stay, and the attempt is archived with sent=false.
    noconfig_dir = Path(tempfile.mkdtemp())
    globals()["STATE_DIR"] = noconfig_dir
    code, out, err, sent_subjects = run_main(["--unit", "toyquant-live@dna.service"], unconfigured)
    assert code == 0 and sent_subjects == [], (code, sent_subjects)
    assert "does not set SMTP_HOST and NOTIFY_TO; no mail sent for toyquant-live@dna.service" in err, err
    rows = [json.loads(line) for line in (noconfig_dir / "alerts.jsonl").read_text(encoding="utf-8").splitlines()]
    assert len(rows) == 1 and rows[0]["sent"] is False and "no mail sent" in rows[0]["result"], rows
    assert rows[0]["event"] == "failure" and rows[0]["unit"] == "toyquant-live@dna.service", rows
    expected_subject, expected_body = compose_failure("toyquant-live@dna.service", state, TAIL_FAILURE, lines=30)
    assert rows[0]["subject"] == expected_subject and rows[0]["body"] == expected_body, rows

    # Inside the cooldown: the existing suppression line and exit 0 stay, and the suppressed attempt is archived.
    cooldown_dir = Path(tempfile.mkdtemp())
    globals()["STATE_DIR"] = cooldown_dir
    mark_sent("toyquant-live@dna.service", now=time.time())
    code, out, err, sent_subjects = run_main(["--unit", "toyquant-live@dna.service"], configured)
    assert code == 0 and sent_subjects == [], (code, sent_subjects)
    assert "mailed within the 900s cooldown; suppressed this attempt" in err, err
    rows = [json.loads(line) for line in (cooldown_dir / "alerts.jsonl").read_text(encoding="utf-8").splitlines()]
    assert len(rows) == 1 and rows[0]["sent"] is False and "cooldown" in rows[0]["result"], rows

    # A mailed alert: one record with sent=true, the cooldown stamp written, and stderr as before.
    send_dir = Path(tempfile.mkdtemp())
    globals()["STATE_DIR"] = send_dir
    mailed = "mailed operator@example.com via smtp.example.com:587"
    code, out, err, sent_subjects = run_main(["--unit", "toyquant-live@dna.service"], configured, send_result=mailed)
    assert code == 0 and sent_subjects == ["[ToyQuant 🚨] DNA 异常退出 | 持仓: 0 | code=1"], sent_subjects
    assert err == f"notify: {mailed}\n", err
    rows = [json.loads(line) for line in (send_dir / "alerts.jsonl").read_text(encoding="utf-8").splitlines()]
    assert len(rows) == 1 and rows[0]["sent"] is True and rows[0]["result"] == mailed, rows
    assert (send_dir / "toyquant-live@dna.service.last").exists()

    # A failed send is archived too with sent=false, and the cooldown stamp is not written (existing behaviour).
    fail_dir = Path(tempfile.mkdtemp())
    globals()["STATE_DIR"] = fail_dir
    failed = "the mail could not be sent (connection refused)"
    code, out, err, sent_subjects = run_main(["--unit", "toyquant-live@dna.service"], configured, send_result=failed)
    assert code == 0 and len(sent_subjects) == 1, (code, sent_subjects)
    assert err == f"notify: {failed}\n", err
    rows = [json.loads(line) for line in (fail_dir / "alerts.jsonl").read_text(encoding="utf-8").splitlines()]
    assert len(rows) == 1 and rows[0]["sent"] is False and rows[0]["result"] == failed, rows
    assert not (fail_dir / "toyquant-live@dna.service.last").exists()

    print("notify self-test OK (prefix stripped, zero fields dropped, started subject/body, failure position + naked "
          "flag, systemd words hidden, cooldown, alert archive append/order/utf-8/fallback/rotation, dry-run and "
          "main branch records)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
