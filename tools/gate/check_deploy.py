#!/usr/bin/env python3
"""The deploy's own invariants, checked without a host.

Every failure this file's rules describe cost a deploy round trip, and none of them needed one: they are mismatches
between two files in this repository, and a reader with both files in front of them can see them. This is the audit of
2026-11-27 written down, so the next edit to `deploy/` or `.github/workflows/deploy.yml` is held to it:

  1. `env_names`      every name the relay reads is in the template, and every template name is read -- a typo in either
                      direction is a variable that is silently absent on the host
  2. `template_keys`  every key in `config/live.example.yaml` is one `live_config.py` can translate, because the reader
                      refuses the rest by name and on a host that is a unit that exits 1
  3. `endpoints`      the engine's two endpoints in the template are the relay's two listeners in the template
  4. `ordering`       the relay is `Before=` the engine, and the engine `After=` and `Requires=` the relay
  5. `stop_window`    the unit's `TimeoutStopSec` outlasts the engine's own shutdown deadline
  6. `bundled`        every program and file a unit names is in the deploy's package step
  7. `coupling`       `RELAY_ORDER_LIVE` and the order venue name the same environment, in both directions
  8. `notify_refs`    `OnFailure=` names the notifier template, and the bundle ships it
  9. `deploy_order`   the relay is restarted (and waited for) before the preflight, and the engine after it, because the
                      preflight's socket check has nothing to read on a host the operator has stopped
 10. `unit_reload`    the bootstrap asks the manager whether it loaded the units it just installed, and names the one it
                      could not, because a file written immediately before `daemon-reload` can be missed by its scan
 11. `ssh_quoting`    a remote script passed to `ssh` in single quotes contains no single quote of its own, because one
                      ends the argument and the step then exits with a bare code and no output
 12. `preflight_isolation`  the preflight's own engine run points both endpoints at a dead port, because the relay's order
                      channel serves exactly one client and a check that took it leaves the session without a venue
 13. `schedule_sidecar`  the live unit names the seat the engine reads (`TOYQUANT_SEAT`) and writes the SIGHUP sidecar
                      inside its own `StateDirectory`, because a sidecar outside it is a write the `ExecReload` cannot
                      make and a reload that silently never happens

    python3 tools/gate/check_deploy.py             # this repository
    python3 tools/gate/check_deploy.py --self-test  # every rule on a defect and on a clean copy
"""
import argparse
import re
import sys
from pathlib import Path

TOOLS_LIVE = Path(__file__).resolve().parents[1] / "live"
sys.path.insert(0, str(TOOLS_LIVE))
import calendar_gate  # noqa: E402  (the reader is the authority on what a calendar is)
import live_config  # noqa: E402  (the reader is the authority on which keys exist)

# The relay's environment surface: a quoted name of this shape, in the module *without* its own `self_test()` -- the tests
# deliberately name a variable that must be absent (`TOYQUANT_SURELY_ABSENT`), and counting that as a read would make this
# rule fire on a correct file. The function body is removed up to the next top-level `def`; the parser in `main()` keeps
# its `env_default("RELAY_...")` calls, and a name followed by `[` is a regex rather than a name and does not match.
RELAY_NAME = re.compile(r'"((?:RELAY|TOYQUANT)_[A-Z0-9_]+)"')
SELF_TEST_BODY = re.compile(r"^def self_test\(.*?(?=^def )", re.S | re.M)
UNIT_PATH = re.compile(r"/opt/toyquant/([A-Za-z0-9_./@-]+)")
# Directories the bootstrap creates and no bundle carries: `ReadWritePaths` names them, and a package step that shipped
# a directory would be shipping an empty one over the operator's files.
NOT_PACKAGED = {"data/runtime", "logs"}
LIVE_PRIVATE = "ws.okx.com:8443"
DEMO_PRIVATE = "wspap.okx.com"


def assignments_of(text):
    """The `NAME=value` pairs of an env file, comments and quotes stripped. `export` is allowed, silently ignored."""
    found = {}
    for line in text.splitlines():
        match = re.match(r"^\s*(?:export\s+)?([A-Z][A-Z0-9_]*)=(.*)$", line)
        if match:
            found[match.group(1)] = match.group(2).split("#", 1)[0].strip().strip('"').strip("'")
    return found


def yaml_pairs(text):
    """The two-level `section: key: value` pairs of a live config, as `live_config.py` reads them."""
    values, section = {}, ""
    for line in text.splitlines():
        line = line.split("#", 1)[0].rstrip()
        if not line.strip():
            continue
        if not line.startswith(" "):
            section = line.split(":", 1)[0].strip()
            continue
        match = re.match(r"^\s+([a-z_]+):\s*(\S+)", line)
        if match:
            values[(section, match.group(1))] = match.group(2).strip('"').strip("'")
    return values


def rule_env_names(texts):
    """The relay's names and the template's are the same set, in both directions."""
    program = SELF_TEST_BODY.sub("", texts["relay_py"])
    relay = {name for name in RELAY_NAME.findall(program)}
    template = {name for name in assignments_of(texts["env"]) if name.startswith(("RELAY_", "TOYQUANT_"))}
    problems = [f".env.example does not define {name}, which venue_relay.py reads" for name in sorted(relay - template)]
    problems += [f".env.example defines {name}, which venue_relay.py never reads" for name in sorted(template - relay)]
    return problems


def rule_template_keys(texts):
    """Every key in the template is one the reader can translate."""
    try:
        live_config.validate(yaml_pairs(texts["live_yaml"]), "config/live.example.yaml")
    except ValueError as error:
        return [str(error)]
    values = yaml_pairs(texts["live_yaml"])
    problems = [f"config/live.example.yaml: {section}.{key} is not in live_config.py's map"
                for section, key in sorted(values)
                if (section, key) not in live_config.FLAGS and (section, key) not in live_config.POSITIONAL
                and (section, key) not in live_config.POSITIONAL_OPTIONAL]
    if not values:
        problems.append("config/live.example.yaml parsed to no settings at all")
    return problems


def rule_endpoints(texts):
    """The engine's endpoints are the relay's listeners: anything else waits on a port nobody serves."""
    engine = yaml_pairs(texts["live_yaml"])
    relay = assignments_of(texts["env"])
    problems = []
    for key, relay_key in (("market_endpoint", "RELAY_MARKET_LISTEN"), ("venue_endpoint", "RELAY_ORDER_LISTEN")):
        address = engine.get(("link", key))
        listener = relay.get(relay_key)
        if not address or not listener:
            problems.append(f"both config/live.example.yaml link.{key} and .env.example {relay_key} must be named")
        elif address != listener:
            problems.append(f"the engine's link.{key} is {address} and the relay's {relay_key} is {listener}")
    return problems


def rule_ordering(texts):
    """The relay before the engine, and the engine requiring it: a session with no relay dials two closed ports."""
    problems = []
    if "Before=toyquant-live@%i.service" not in texts["relay_unit_at"]:
        problems.append("deploy/toyquant-relay@.service: no `Before=toyquant-live@%i.service`")
    if "After=toyquant-relay@%i.service" not in texts["live_unit_at"]:
        problems.append("deploy/toyquant-live@.service: no `After=toyquant-relay@%i.service`")
    if "Requires=toyquant-relay@%i.service" not in texts["live_unit_at"]:
        problems.append("deploy/toyquant-live@.service: no `Requires=toyquant-relay@%i.service`")
    # The config refusal is a unit line, not the engine's: an `ExecStartPre` edited away takes the refusal with it, so
    # the coupling is checked here (measured 2026-12-01: both engine units carry it and nothing said so).
    for key, name in (("live_unit_at", "deploy/toyquant-live@.service"),):
        if "live_config.py --check" not in texts.get(key, ""):
            problems.append(f"{name}: no ExecStartPre running `live_config.py --check`, so an unknown key starts the "
                            f"engine instead of being refused by name")
    return problems


def rule_stop_window(texts):
    """`TimeoutStopSec` has to outlast the engine's cancel sweep, and the close-out when a seat still arms one.

    On SIGTERM the session cancels its working orders (bounded by `deadline_ms`). Since the Phase 1 split
    (`close_out_on_stop` defaults **false**, 9b6e378) a clean stop is cancel-only and does not market-close, so the
    allowance below covers the close only for a profile that still sets `close_out_on_stop=true`: `send_close_order`
    cancels what is left, drains the cancels and waits up to a second for the exit's own fill report. A unit that stops
    waiting at the engine's own deadline therefore SIGKILLs a session between the cancels and a close configured to run
    after them -- measured class, and the reason the shipped value moved from 12 to 25. The rule no longer assumes
    SIGTERM necessarily closes; `rule_stop_close_out` pins the split defaults and call sites.
    """
    stop = re.search(r"^TimeoutStopSec=(\d+)", texts["live_unit_at"], re.MULTILINE)
    deadline = re.search(r"deadline_ms\{(\d+)", texts["shutdown_h"].replace("'", ""))
    if not stop or not deadline:
        return ["neither TimeoutStopSec nor deadline_ms was found to compare"]
    seconds, engine = int(stop.group(1)), int(deadline.group(1)) // 1000
    allowance = 10  # the optional close-out: its cancel drain and its fill wait are each bounded by a second, plus the venue's
    if seconds < engine + allowance:
        return [f"TimeoutStopSec={seconds}s does not outlast the engine's {engine}s cancel sweep plus a {allowance}s "
                f"close-out when close_out_on_stop is armed (the default stop is cancel-only)"]
    return []


def rule_stop_close_out(texts):
    """D8 (owner 2026-12-30, Phase 1 split 9b6e378): a clean SIGTERM stop is cancel-only by default, and a reload never
    flattens.

    Phase 1 split the legacy `close_out` master into `close_out_on_stop` (default false: cancels and leaves the position;
    the operator flattens explicitly) and `close_out_on_boundary` (default true: the scheduled STANDBY boundary keeps the
    close). The live end-of-session path reads the stop helper, the scheduled boundary reads the boundary helper and the
    reload/patrol `apply=now` call suppresses it through `from_reload`. This rule pins the defaults and call sites, and
    that `--ops stop` reports the position and pending it left instead of assuming the stop closed them. The report's
    `seat_close_out` reader (deploy/daily_report.py) is deliberately updated after the 00:05Z report-timing row; this
    rule does not pin its old shape, so the deferred change lands without a gate edit.
    """
    problems = []
    cfg = texts["app_config"]
    if not re.search(r"\bbool close_out_on_stop = false;", cfg):
        problems.append("src/app/app_config.h no longer defaults close_out_on_stop to false: a clean stop would flatten "
                        "again instead of being cancel-only")
    if not re.search(r"\bbool close_out_on_boundary = true;", cfg):
        problems.append("src/app/app_config.h no longer defaults close_out_on_boundary to true: the scheduled boundary "
                        "close-out would be off")
    if "close_out_on_stop_requested" not in texts["application"]:
        problems.append("src/app/application.cpp's end-of-session close does not use close_out_on_stop_requested: "
                        "SIGTERM would follow the legacy close_out master")
    if "close_out_on_boundary_requested(cfg_, from_reload)" not in texts["l2_session"]:
        problems.append("src/app/l2_session.cpp's boundary close is not gated by close_out_on_boundary_requested(cfg_, "
                        "from_reload): a config reload or patrol apply=now could flatten")
    ctrl = texts["close_out_ctrl"]
    for helper in ("close_out_on_stop_requested", "close_out_on_boundary_requested"):
        if helper not in ctrl:
            problems.append(f"src/app/close_out_controller.cpp does not define {helper}: the split switches are unread")
    ops = texts["ops_remote"]
    stop_start = ops.find("\n  stop)")
    stop_end = ops.find("\n  flatten)", stop_start) if stop_start >= 0 else -1
    if stop_start < 0 or stop_end < 0:
        problems.append("deploy/ops_remote.sh has no stop) branch before flatten)")
    else:
        body = ops[stop_start:stop_end]
        if "probe position" not in body or "probe pending" not in body:
            problems.append("deploy/ops_remote.sh's stop branch does not print the position and pending after the stop: "
                            "a stop is cancel-only by default, so it must report what remains")
        # The word "flatten" in a comment explains why the operator's decision is theirs; a flatten *command* in the
        # stop branch is the stop doing it, which the split forbids.
        calls = "\n".join(line.split("#", 1)[0] for line in body.splitlines())
        if "flatten" in calls:
            problems.append("deploy/ops_remote.sh's stop branch flattens: a stop is cancel-only (the legacy close_out "
                            "master no longer runs on SIGTERM); flatten is its own action")
    return problems


def rule_restart_and_hold(texts):
    """A seat restart must not race its own relay, and a held seat must not fail the health check's sockets.

    Two observed defects from the 2026-12-18 NES/UP cap fix. (1) `start_seat.sh` restarted the relay then immediately
    restarted the live unit; `Requires=toyquant-relay@%i` made the relay restart stop the live unit, and the immediate
    live restart's first start was TERMed, so systemd reported a unit failure and `OnFailure=` mailed a false alarm
    (09:00:16Z on UP). The deterministic order is stop engine -> stop/start relay -> wait relay active and listening ->
    start engine, never `systemctl restart`. (2) `--ops stop --seat nes` stops both units while `check_health.sh` checked
    every seat's sockets, so a deploy or `--ops health` while a seat was deliberately held failed on that seat's closed
    ports. The persisted hold now excuses an inactive pair's socket checks only; an unheld dark seat still fails.
    """
    problems = []
    start = texts["start_seat"]
    required = ['"$SYSTEMCTL" stop "$UNIT_PREFIX@$seat"', '"$SYSTEMCTL" stop "$RELAY_PREFIX@$seat"',
                '"$SYSTEMCTL" start "$RELAY_PREFIX@$seat"', 'wait_relay_ready "$seat" "$envfile"',
                '"$SYSTEMCTL" start "$UNIT_PREFIX@$seat"']
    positions = []
    for needle in required:
        found = start.find(needle)
        if found < 0:
            problems.append(f"deploy/start_seat.sh is missing `{needle}`: the active-seat restart order must stop the "
                            "engine, stop/start the relay, wait for it, then start the engine")
        else:
            positions.append(found)
    if len(positions) == len(required) and positions != sorted(positions):
        problems.append("deploy/start_seat.sh does not run stop-engine -> stop-relay -> start-relay -> wait-relay -> "
                        "start-engine in that order: a relay restart can pull the engine down mid-start")
    if '"$SYSTEMCTL" restart' in start or 'systemctl restart "$' in start or "systemctl restart toyquant" in start:
        problems.append("deploy/start_seat.sh still uses `systemctl restart`: the relay restart stops the live unit "
                        "through Requires= and the immediate live restart's first start is TERMed (the 2026-12-18 "
                        "09:00:16Z false OnFailure mail)")
    if "/opt/toyquant/deploy/wait_for_ports.sh" not in start and "WAIT_PORTS_BIN" not in start:
        problems.append("deploy/start_seat.sh does not resolve the deployed wait_for_ports.sh: `--ops seat-start` runs "
                        "it from /tmp, where a `dirname $0` waiter does not exist and the engine is never started")
    health = texts["check_health"]
    if "seat_held_inactive" not in health or "stopped-$seat" not in health:
        problems.append("deploy/check_health.sh does not read the persisted operator hold "
                        "(`/etc/toyquant/stopped-<seat>`): a deliberately held seat fails the health check's sockets")
    elif health.find('seat_held_inactive "$seat"') < 0 or \
            health.find('seat_held_inactive "$seat"') > health.find('wait_listening "$endpoint"'):
        problems.append("deploy/check_health.sh's socket loop does not skip a held inactive seat before waiting on its "
                        "ports; an unheld seat must still fail")
    return problems


def rule_bundled(texts):
    """Every program a unit names is in the package step, or the host gets a unit for a file it never received."""
    workflow = texts["workflow"]
    problems = []
    for unit in ("live_unit_at", "relay_unit_at", "notify_unit", "guard_unit"):
        for path in sorted(set(UNIT_PATH.findall(texts[unit]))):
            if path in NOT_PACKAGED:
                continue
            name = path.rsplit("/", 1)[-1]
            if name not in workflow:
                problems.append(f"{name} is named by {unit} and never packaged by deploy.yml")
    for script in ("preflight.sh", "check_health.sh", "bootstrap_server.sh", "rollback.sh", "notify.py",
                   "alert_triage.py",
                   "wait_for_ports.sh", "daily_report.py", "toyquant-report.service", "toyquant-report.timer",
                   "toyquant-notify@.service", "journald/toyquant.conf", "logrotate/toyquant",
                   "needrestart/toyquant.conf",
                   "toyquant-guard.service", "toyquant-guard.timer", "reject_guard_seats.sh", "window_timers.sh",
                   "toyquant-relay@.service", "toyquant-live@.service", "toyquant-window-start@.timer",
                   "toyquant-window-stop@.service", "toyquant-window-stop@.timer", "wait_for_seat_ports.sh",
                   "live-seat.env.example", "seat_files.py", "report_seats.sh", "calendar.yaml",
                   "seat_inventory.sh", "seat_ready.py", "start_seat.sh", "calendar_gate.py", "venue_context.py",
                   "health_schedule.py", "reload_config.sh",
                   "sync_venue_calendar.py", "toyquant-calendar.service", "toyquant-calendar.timer",
                   "config/liquidity_floors.json", "config/params_schema.yaml", "config/account_policy.yaml"):
        name = script.rsplit("/", 1)[-1]
        if script not in workflow and name not in workflow:
            problems.append(f"{script} is not in the deploy's package step")
    return problems


def rule_timer_schedule_exclusion(texts):
    """A seat with a `schedule:` block is clocked by the engine's FSM, so it must not also carry window timers (S8-7).

    The enforcement lives in `window_timers.sh`: it reads the live yaml's `schedule:` and removes the timers instead of
    syncing them (the 2026-12-07 Phase 5a rule). The static part proves the script makes that decision and that both
    callers -- the bootstrap and the `--ops seat` action -- go through it, because a caller that arms timers by hand is
    the failure the exclusion exists to prevent.
    """
    problems = []
    script = texts["window_timers"]
    if not re.search(r"grep -qE '\^schedule:'", script):
        problems.append("deploy/window_timers.sh does not consult the live yaml's `^schedule:` block")
    if "apply_seat" not in script:
        problems.append("deploy/window_timers.sh has no single sync/remove decision (`apply_seat`)")
    if "window_timers.sh" not in texts["bootstrap"]:
        problems.append("deploy/bootstrap_server.sh does not arm a seat's timers through deploy/window_timers.sh")
    if "window-timers.sh" not in texts["ops_remote"]:
        problems.append("the `--ops seat` action does not sync/remove through window_timers.sh")
    return problems


def rule_seat_template(texts):
    """A second seat is a template unit, and a template that drifts from the unit a deploy proved is a second behaviour."""
    problems = []
    unit = texts["live_unit_at"]
    # Every path that names the seat must interpolate `%i`; a hard-coded one makes two instances share a config, which is
    # two seats quoting one instrument's book behind each other's orders.
    for path in ("/etc/toyquant/live-%i.yaml", "/etc/toyquant/live-%i.env"):
        if path not in unit:
            problems.append(f"the templated live unit does not name {path}")
    if "wait_for_seat_ports.sh" not in unit:
        problems.append("the templated live unit does not wait for its own sockets (wait_for_seat_ports.sh)")
    for leaked in ("/etc/toyquant/live.yaml", "127.0.0.1:8765", "127.0.0.1:8766"):
        if leaked in unit:
            problems.append(f"the templated live unit names seat 1's {leaked}; a second seat must not dial it")
    # The relay loads the shared credentials first and the seat's facts second: that order is what keeps one copy of the key.
    relay = texts["relay_unit_at"]
    order = [line.split("=", 1)[1].strip() for line in relay.splitlines() if line.startswith("EnvironmentFile=")]
    if order != ["/etc/toyquant/live.env", "/etc/toyquant/live-%i.env"]:
        problems.append(f"the templated relay unit loads {order} instead of the shared credentials then the seat's own facts")
    # The seat's env template: the instrument facts and the two ports, and no credential.
    seat = texts["seat_env_example"]
    for name in ("RELAY_INSTRUMENT", "RELAY_CONTRACT_SIZE", "RELAY_TICK_SIZE", "RELAY_MARKET_LISTEN", "RELAY_ORDER_LISTEN"):
        if not re.search(rf"^{name}=", seat, re.MULTILINE):
            problems.append(f"deploy/live-seat.env.example does not set {name}")
    if re.search(r"^(TOYQUANT_API_KEY|TOYQUANT_API_SECRET|TOYQUANT_PASSPHRASE)=", seat, re.MULTILINE):
        problems.append("deploy/live-seat.env.example carries a credential; the key belongs to /etc/toyquant/live.env alone")
    return problems


def rule_calendar(texts):
    """Every live unit is stopped by the calendar, and the calendar is one the reader accepts.

    A door bolted on one seat and not the other is the defect this rule is shaped against: seat 1 runs the plain unit
    and every other seat an instance, so the two files are separate and only the template is easy to remember. The
    calendar itself is parsed here by `calendar_gate` -- the same reader the unit runs -- because a shipped file with a
    typo'd key is a gate that refuses the file on the host at 13:30 rather than in this repository.
    """
    problems = []
    for unit in ("live_unit_at",):
        if "calendar_gate.py" not in texts[unit]:
            problems.append(f"{unit} never runs the calendar gate: a seat starts its window unchecked")
        elif "/etc/toyquant/calendar.yaml" not in texts[unit]:
            problems.append(f"{unit} runs the calendar gate against another file: the host's copy is "
                            f"/etc/toyquant/calendar.yaml")
    gate_line = [line for line in texts["live_unit_at"].splitlines() if "calendar_gate.py" in line]
    if gate_line and "/etc/toyquant/live-%i.yaml" not in gate_line[0]:
        problems.append("the seat template's calendar gate does not read /etc/toyquant/live-%i.yaml: every seat would "
                        "be checked against seat 1's instrument")
    if "calendar.yaml" not in texts["bootstrap"]:
        problems.append("the bootstrap never seeds /etc/toyquant/calendar.yaml: the units' gate exits 1 and every "
                        "window is refused")
    try:
        events = calendar_gate.parse_calendar(texts["calendar"], "deploy/calendar.yaml")
    except calendar_gate.Refused as error:
        problems.append(f"deploy/calendar.yaml is not a calendar the reader accepts: {error}")
    else:
        if not events["tokens"] or not events["macro"]:
            problems.append("deploy/calendar.yaml has no token row or no macro row: the file exists and says nothing")
    return problems


def rule_ops_actions(texts):
    """An action the dispatcher can name exists in the workflow that serves it, and runs the script it claims to.

    The dispatcher passes any action string through to `ops.yml`'s `workflow_dispatch` choices, so a new action that is
    offered in one place and not the other is a dispatch GitHub refuses (or worse, a case that prints nothing and exits
    0). The branches live in `deploy/ops_remote.sh` because a step's script is an expression to GitHub and the inline
    body passed its 21,000-character limit on 2026-12-01; two files, one fact, checked here because the failure costs a
    round trip and reads like a host problem.
    """
    problems = []
    ops = texts["ops_workflow"]
    remote = texts["ops_remote"]
    if "deploy/ops_remote.sh" not in ops or "toyquant-ops-remote.sh" not in ops:
        problems.append("ops.yml never sends deploy/ops_remote.sh: the action's body is a tracked script, and a dispatch "
                        "without it runs `bash` on a file the host does not have")
    # The host-side name is the same file with the runner's prefix and hyphens (`/tmp/toyquant-start-seat.sh`), so the
    # rule accepts either spelling: the point is that the branch runs the script the tree carries, not where it lands.
    for action, script in (("seats", "seat_inventory.sh"), ("seat-start", "start_seat.sh"),
                           ("profile", "install_profile.sh"), ("retire-seat", "retire_seat.sh"),
                           ("unlock", "unlock_seat.sh"),
                           ("orders", "order_summary.py"), ("record", "record_window.sh"),
                           ("cancel", "okx_probe.py"), ("fills", "okx_probe.py"),
                           ("verify", "verify_seat.sh"),
                           ("reload-config", "reload_config.sh"),
                           ("triage", "alert_triage.py")):
        names = (script, "toyquant-" + script.replace("_", "-"))
        if f"- {action}" not in ops:
            problems.append(f"ops.yml does not offer the '{action}' action in its choices")
        if f"{action})" not in remote or not any(name in remote for name in names):
            problems.append(f"ops_remote.sh's '{action}' action does not run {script}: the dispatcher can name an "
                            f"action that does nothing")
    return problems


def rule_ops_step_ceiling(texts):
    """A `run:` script is an expression to GitHub, and 21,000 characters is the limit.

    Measured 2026-12-01: after a branch was added between windows, `ops.yml`'s inline remote script reached 24,901
    characters and every dispatch answered `422 ... Exceeded max expression length 21000` with nothing run -- the
    checkpoint that needed the seats and the ledger could not read them. The body is now `deploy/ops_remote.sh`, so
    this rule refuses the shape returning: any step's `run:` block over 18,000 characters (a 3,000-character margin
    under the limit) fails here instead of at a dispatch.
    """
    lines = texts["ops_workflow"].splitlines()
    problems = []
    for index, line in enumerate(lines):
        match = re.match(r"^(\s*)run:\s*\|\s*$", line)
        if not match:
            continue
        indent = len(match.group(1))
        end = index + 1
        while end < len(lines):
            following = lines[end]
            if following.strip() and (len(following) - len(following.lstrip())) <= indent:
                break
            end += 1
        body = "\n".join(lines[index + 1:end])
        if len(body) <= 18000:
            continue
        name = next((found.group(1).strip() for found in
                     (re.match(r"^\s*- name:\s*(.+)$", earlier)
                      for earlier in reversed(lines[max(0, index - 12):index]))
                     if found), f"line {index + 1}")
        problems.append(f"ops.yml's step '{name}' has a {len(body)}-character `run:` script, over the 18,000-character "
                        f"ceiling that keeps a step under GitHub's 21,000-character expression limit: the dispatch "
                        f"answers 422 and nothing runs -- keep the body in a tracked script")
    return problems


def rule_coupling(texts):
    """`RELAY_ORDER_LIVE=1` with the demo host is a 401, and `=0` with the live host is a real order."""
    assignments = assignments_of(texts["env"])
    live = str(assignments.get("RELAY_ORDER_LIVE", "0")).lower() in ("1", "true", "yes")
    venue = assignments.get("RELAY_ORDER_VENUE", "")
    problems = []
    if live and DEMO_PRIVATE in venue:
        problems.append(f"RELAY_ORDER_LIVE=1 places real orders but RELAY_ORDER_VENUE is the demo host ({venue})")
    if not live and LIVE_PRIVATE in venue:
        problems.append(f"RELAY_ORDER_LIVE=0 is a simulated order but RELAY_ORDER_VENUE is the live host ({venue})")
    return problems


def rule_notify_refs(texts):
    """An `OnFailure=` naming a unit that is not shipped is a failure nobody hears about."""
    problems = []
    for unit in ("live_unit_at", "relay_unit_at", "guard_unit"):
        for target in re.findall(r"^OnFailure=(\S+)", texts[unit], re.MULTILINE):
            if target != "toyquant-notify@%n.service":
                problems.append(f"{unit}: OnFailure={target} is not the notifier template")
            elif "toyquant-notify@.service" not in texts["workflow"]:
                problems.append(f"{unit}: OnFailure names the notifier and deploy.yml does not ship it")
    if "notify.py" not in texts["workflow"]:
        problems.append("deploy/notify.py is not in the deploy's package step")
    # The section matters as much as the name: systemd reads `OnFailure=` only in [Unit], and in [Service] it is an
    # "Unknown key name" warning the mail never sees (measured 2026-12-12 on the guard unit, whose alarm had never
    # fired). The check is the placement, because a rule that greps the name alone passed that unit for a year.
    for unit in ("live_unit_at", "relay_unit_at", "guard_unit"):
        text = texts[unit]
        # The section header only at a line start: the comment explaining the rule names "[Service]" in prose, and a
        # substring search read that as the section (measured 2026-12-12, the rule's first run).
        service = re.search(r"^\[Service\]", text, re.MULTILINE)
        if service is None:
            continue
        for match in re.finditer(r"^OnFailure=", text, re.MULTILINE):
            if match.start() > service.start():
                problems.append(f"{unit}: OnFailure= sits in [Service]; systemd ignores it there -- move it to [Unit]")
    return problems


def rule_deploy_order(texts):
    """The deploy ships and verifies without restarting a session; the restart is the ops action's job.

    Two measurements made this rule. The preflight's socket check has nothing to read on a stopped host, so the deploy
    **starts** the relay (idempotent) and waits for its ports before the check. And a restart is a SIGTERM to a session
    that may hold quotes, which a redeploy inside a window cannot afford -- measured 2026-11-27: `stop-sigterm` timed out
    after 13 s, SIGKILL, and the quotes stayed at the venue with nothing to cancel them. The window timer starts the new
    binary at 13:30, so a deploy needs no restart at all; a hotfix is `ops.yml`'s `restart)` branch, and that branch keeps
    the order: relay, wait, preflight, engine.
    """
    problems = []
    # The activation moved into `deploy/activate.sh`, so the ordering is read there rather than in the SSH string: a
    # script is parsed once and can be run by a reader; a single-quoted argument is parsed twice (and an apostrophe in it
    # once killed the step after its diagnostics -- measured 2026-11-27).
    activation = texts["activate"]
    preflight = activation.find("preflight.sh")
    if preflight < 0:
        problems.append("deploy/activate.sh never runs preflight.sh")
    else:
        relay = activation.rfind("systemctl start", 0, preflight)
        if relay < 0:
            problems.append("deploy/activate.sh runs the preflight without starting the relay: its socket check fails "
                            "on a host that is stopped, and nothing can bring it up")
        elif "wait_for_ports.sh" not in activation[relay:preflight]:
            problems.append("deploy/activate.sh starts the relay and runs the preflight without waiting for the "
                            "sockets: `Type=simple` reports the unit started before it binds")
    deploy = texts["workflow"]
    for verb in ("restart toyquant-relay", "restart toyquant-live"):
        if f"systemctl {verb}" in deploy:
            problems.append(f"deploy.yml runs `systemctl {verb}`: a redeploy must not restart a session that may hold "
                            f"quotes -- the window timer starts the new binary, and a hotfix is `--ops restart`")
    whole = texts["ops_remote"]
    match = re.search(r"(?m)^\s*restart\)\s*$", whole)
    start = match.start() if match else -1
    end = -1
    if start >= 0:
        stop = re.search(r"(?m)^\s*;;\s*$", whole[start:])
        end = start + stop.start() if stop else -1
    if start < 0 or end < 0:
        problems.append("ops_remote.sh has no `restart)` branch to hold to the order")
        return problems
    text = whole[start:end]
    branch = text.find("/opt/toyquant/deploy/preflight.sh")
    if branch < 0:
        problems.append("ops_remote.sh's `restart)` branch never runs the preflight")
        return problems
    relay = text.rfind("systemctl restart toyquant-relay", 0, branch)
    if relay < 0:
        problems.append("ops_remote.sh's `restart)` branch runs the preflight before restarting the relay: its socket "
                        "check fails on a host that is stopped")
    elif "wait_for_ports.sh" not in text[relay:branch]:
        problems.append("ops_remote.sh's `restart)` branch restarts the relay and runs the preflight without waiting "
                        "for the sockets")
    if text.find("systemctl restart toyquant-live", branch) < 0:
        problems.append("ops_remote.sh's `restart)` branch never restarts toyquant-live after the preflight")
    return problems


def rule_unit_reload(texts):
    """The bootstrap asks the manager whether it loaded what it was handed, instead of trusting one `daemon-reload`.

    Measured 2026-11-27: four unit files written, one `daemon-reload`, `enable` accepted the names, and the next
    `systemctl restart` answered `Unit toyquant-relay.service not found` -- while the same query minutes later reported
    `LoadState=loaded`. A reload that missed a file it was just given has to be retried by name, not read as a missing
    unit by the deploy's third command.
    """
    bootstrap = texts["bootstrap"]
    # `find`, not `rfind`: the failure message quotes `systemctl daemon-reload` as the operator's next step, and the
    # question is what happens after the *reload*, not after the sentence that names it.
    reload_at = bootstrap.find("systemctl daemon-reload")
    if reload_at < 0:
        return ["deploy/bootstrap_server.sh never runs systemctl daemon-reload"]
    problems = []
    if "LoadState" not in bootstrap[reload_at:]:
        problems.append("deploy/bootstrap_server.sh reloads systemd and never asks whether the manager loaded the units")
    if "did not load" not in bootstrap[reload_at:]:
        problems.append("deploy/bootstrap_server.sh's reload check does not name the unit it could not load")
    if "*@)" not in bootstrap[reload_at:]:
        problems.append("deploy/bootstrap_server.sh asks `LoadState` of a template unit, which has none of its own: "
                        "skip the `*@` names, or the bootstrap fails on `toyquant-notify@` for ever")
    if "LoadState" not in texts["workflow"]:
        problems.append("deploy.yml restarts the units without asking whether the manager loaded them: the bootstrap's "
                        "`loaded` and the next systemctl call's `not found` were one second apart on 2026-11-27")
    return problems


def rule_gate_patrol(texts):
    """The control-plane patrol ships, is armed and is clocked in UTC, and it reuses the unit's own gate lines.

    A scheduled (24/7) seat's `ExecCondition=` gates run at one start and never again; the patrol is what keeps them
    meaningful while the seat runs, and its degrade is the SIGHUP sidecar (`apply=now`), not a second configuration.
    A patrol the package omits, the bootstrap never arms, or whose timer has no zone is a control plane that exists in a
    document only; a patrol that copies the gate arguments instead of reading the unit's lines is two gates that will
    drift -- so both are checked here.
    """
    problems = []
    workflow = texts["workflow"]
    for needed in ("deploy/toyquant-gate-patrol.service", "deploy/toyquant-gate-patrol.timer", "deploy/gate_patrol.py"):
        if needed not in workflow:
            problems.append(f"deploy.yml's package step does not ship {needed}")
    bootstrap = texts["bootstrap"]
    if "toyquant-gate-patrol.timer" not in bootstrap or "systemctl enable --now toyquant-gate-patrol.timer" not in bootstrap:
        problems.append("deploy/bootstrap_server.sh does not install and enable the patrol timer")
    # The timer's `Unit=` is the service: `enable --now` fails when the unit it triggers is not installed (measured
    # 2026-12-07, the first Phase-A deploy stopped on exactly this).
    if "toyquant-gate-patrol.service" not in bootstrap:
        problems.append("deploy/bootstrap_server.sh installs the patrol timer and not its service: `enable --now` fails "
                        "when the unit the timer triggers is missing")
    calendar = [line for line in texts["patrol_timer"].splitlines() if line.startswith("OnCalendar=")]
    if not calendar:
        problems.append("deploy/toyquant-gate-patrol.timer has no OnCalendar line")
    elif not calendar[0].rstrip().endswith((" UTC", " GMT")):
        problems.append("deploy/toyquant-gate-patrol.timer fires on the host's clock: name the zone")
    if "gate_patrol.py" not in texts["patrol_unit"]:
        problems.append("deploy/toyquant-gate-patrol.service does not run deploy/gate_patrol.py")
    if "ExecCondition=" not in texts["patrol_script"] or "GATE_TOOLS" not in texts["patrol_script"]:
        problems.append("deploy/gate_patrol.py does not read the unit's own gate lines: the gates must be single-sourced")
    if "apply=now" not in texts["patrol_script"]:
        problems.append("deploy/gate_patrol.py does not write the SIGHUP sidecar with apply=now: a degrade would wait "
                        "for the next boundary")
    return problems


def rule_schedule_sidecar(texts):
    """Phase 2 (lane B, V2 §3.1): the hot-reload names must agree.

    The unit's `ExecReload` runs the tracked `deploy/reload_config.sh`; that script runs the reader's `--write-reload`
    (the v2 complete hot snapshot) into the unit's own `StateDirectory` and SIGHUPs the unit's `MainPID`; the operator's
    `--ops reload-config` runs the same script with `--owner-go` and `--mode`; and the patrol keeps writing the v1
    schedule-only sidecar (`apply=now`). A sidecar outside StateDirectory is a write the unit's user cannot make, a
    script still writing v1 is a resize the engine would ignore, and a script that never signals is a reload that
    silently does nothing."""
    unit = texts["live_unit_at"]
    reload = texts["reload_config"]
    problems = []
    if "Environment=TOYQUANT_SEAT=%i" not in unit:
        problems.append("deploy/toyquant-live@.service does not set `Environment=TOYQUANT_SEAT=%i`: the engine's HALTED "
                        "lock and the SIGHUP sidecar have no seat to name")
    if not re.search(r"^ExecReload=.*reload_config\.sh", unit, re.MULTILINE):
        problems.append("deploy/toyquant-live@.service's ExecReload does not run deploy/reload_config.sh: the v2 snapshot "
                        "and its argument handling would be an inline copy that drifts from the operator's path")
    if "--write-reload" not in reload:
        problems.append("deploy/reload_config.sh never runs live_config.py --write-reload: the v2 complete hot snapshot "
                        "is never written")
    if "write-schedule" in reload:
        problems.append("deploy/reload_config.sh still writes the v1 schedule-only sidecar: a size/open-policy reload "
                        "would be ignored by the v2 engine path")
    if "kill -HUP" not in reload:
        problems.append("deploy/reload_config.sh never signals the engine (`kill -HUP`): the snapshot would wait for a "
                        "restart")
    if "MainPID" not in reload:
        problems.append("deploy/reload_config.sh does not read the unit's MainPID: a HUP sent to a guess is a signal "
                        "nobody receives")
    for flag in ("--owner-go", "--intent", "--mode"):
        if flag not in reload:
            problems.append(f"deploy/reload_config.sh does not accept {flag}: the operator's approval gate or mode "
                            f"could not be passed through")
    state = re.search(r"^StateDirectory=(\S+)", unit, re.MULTILINE)
    expected = "/var/lib/" + state.group(1) if state else ""
    if not state:
        problems.append("deploy/toyquant-live@.service names no StateDirectory for the sidecar")
    else:
        default = re.search(r"STATE_DIR=\$\{STATE_DIR:-([^}]+)\}", reload)
        if not default:
            problems.append("deploy/reload_config.sh's STATE_DIR default is not written as ${STATE_DIR:-...}")
        elif not (default.group(1).rstrip("/") == expected or default.group(1).startswith(expected + "/")):
            problems.append(f"deploy/reload_config.sh writes the sidecar under {default.group(1)}, outside the unit's "
                            f"StateDirectory ({expected}): the unit's user cannot write it")
        if 'out="$STATE_DIR/schedule-$SEAT.txt"' not in reload:
            problems.append("deploy/reload_config.sh does not write $STATE_DIR/schedule-$SEAT.txt: the engine reads "
                            "schedule-<seat>.txt from the same StateDirectory")
    # The runtime state JSON (S5) is the health check's input, and it has the same two properties as the sidecar: the
    # unit names it (the seat's trading configuration must not), and it lives inside the unit's StateDirectory, because
    # a write outside it is a file the unit's user cannot create. The tool's own convention is the third name: the seat
    # is read from `runtime-<seat>.json`, which is what `runtime-%i.json` produces.
    json_path = re.search(r"--runtime-json=(\S*?runtime-%i\.json)", unit)
    if not json_path:
        problems.append("deploy/toyquant-live@.service names no `--runtime-json=.../runtime-%i.json`: the health "
                        "comparison has no state file to read")
    elif state and not json_path.group(1).startswith("/var/lib/" + state.group(1) + "/"):
        problems.append(f"the unit writes the runtime state to {json_path.group(1)}, outside its StateDirectory "
                        f"(/var/lib/{state.group(1)}): the unit's user cannot write it")
    health = (TOOLS_LIVE / "health_schedule.py").read_text()
    if "runtime-" not in health:
        problems.append("tools/live/health_schedule.py no longer derives the seat from the runtime-<seat>.json name")
    if "config_hash" not in health or "drain" not in health:
        problems.append("tools/live/health_schedule.py does not cross-check the runtime hot config/drain against the "
                        "v2 sidecar: a reload that changed memory but not the runtime JSON would pass health")
    # The operator's reload-config action runs the same tracked script with the approval token and operator mode, and the
    # workflow offers and ships it. The patrol stays on the v1 table.
    ops = texts["ops_workflow"]
    remote = texts["ops_remote"]
    if "- reload-config" not in ops:
        problems.append("ops.yml does not offer the reload-config action (the operator's approved hot reload)")
    if "reload-config)" not in remote or "toyquant-reload-config.sh" not in remote:
        problems.append("ops_remote.sh's reload-config action does not run the tracked reload_config.sh")
    else:
        start = remote.find("reload-config)")
        branch = remote[start:remote.find("\n  ;;", start)] if "reload-config)" in remote else ""
        if "--owner-go" not in branch or "--mode" not in branch:
            problems.append("ops_remote.sh's reload-config branch does not pass --owner-go/--mode to reload_config.sh: "
                            "the reader's upsize gate and the operator mode could not be reached")
    if "deploy/reload_config.sh" not in ops:
        problems.append("ops.yml never sends deploy/reload_config.sh: the reload-config action would run a file the "
                        "host does not have")
    if "version=2" in texts["patrol_script"]:
        problems.append("deploy/gate_patrol.py writes the v2 sidecar: the patrol stays on the v1 schedule-only table "
                        "(apply=now to the row in force)")
    return problems


def rule_ssh_quoting(texts):
    """A remote script handed to `ssh` inside single quotes may not contain a single quote of its own.

    The quote ends the argument, so ssh receives a truncated command plus new words, and the step exits with a bare code
    and **no output at all** -- the exact signature measured 2026-11-27, when `echo "reports '$states'"` inside the
    deploy's single-quoted script failed a whole deploy in 0.3 s. The fix is double quotes inside the script; this rule is
    the one that says so before a dispatch does.
    """
    problems = []
    for name in ("workflow", "ops_workflow"):
        for match in re.finditer(r"ssh .*?'\n(.*?)\n\s*'", texts[name], re.S):
            body = match.group(1)
            if "'" in body:
                line = body[:body.index("'")].count("\n") + 2
                where = FILES[name].rsplit("/", 1)[-1]
                problems.append(f"{where}: the single-quoted ssh script has a single quote on its script line {line}, "
                                f"which ends the quoting: use double quotes inside it")
    return problems


def rule_preflight_isolation(texts):
    """The preflight's own engine run must not dial the relay's real order endpoint.

    The relay's order channel serves exactly one client: measured 2026-11-27, the preflight ran its engine against the
    real `--venue-endpoint`, the relay accepted it, the check's engine exited, the order channel ended with it, and thirty
    seconds later the session failed `waited 30s and nothing listens on 127.0.0.1:8766`. Reachability is the sixth check's
    question; this one is about the program starting.
    """
    preflight = texts["preflight"]
    problems = []
    if "ws 127.0.0.1:1" not in preflight:
        problems.append("deploy/preflight.sh no longer runs the engine against 127.0.0.1:1")
    if "--venue-endpoint=127.0.0.1:1" not in preflight:
        problems.append("deploy/preflight.sh runs the engine with the relay's real order endpoint: that takes the order "
                        "channel's single client and leaves the session without one")
    return problems


def rule_preflight_fatal(texts):
    """A red preflight stops the activation: a deploy may not report a host that cannot open a window.

    Measured 2026-11-27: `preflight: FAIL nothing listens on 127.0.0.1:8765` was printed twice by two deploys that both
    reported success. The preflight is a *verdict* only if the script acts on it, so the call has to sit inside a guard
    that exits -- printing the failure and carrying on to the report is the shape this rule refuses, and it is the one
    the 2026-11-27 log shows.
    """
    activation = texts["activate"]
    call = activation.find("deploy/preflight.sh")
    if call < 0:
        # `deploy_order` already refuses the missing call, with its own reason; two rules for one defect read as two.
        return []
    line_start = activation.rfind("\n", 0, call) + 1
    line_end = activation.find("\n", call)
    line = activation[line_start:line_end if line_end >= 0 else len(activation)].strip()
    if "if !" not in line:
        return [f"deploy/activate.sh runs the preflight unguarded (`{line}`): its failure is a message beside a green "
                f"deploy, and a host that cannot open a window reports success"]
    close = activation.find("\nfi", call)
    if close < 0 or "exit" not in activation[call:close]:
        return ["deploy/activate.sh's preflight guard prints its failure and carries on: the guard has to exit, or the "
                "deploy still reports a host that cannot open a window"]
    # The half the first version of this rule missed: exiting on a red preflight is only half a verdict, because the tar
    # has already replaced the binary -- the 12:30 timer would start an unproven program unless the previous one goes
    # back. `--no-restart` is required with it: between windows a rollback that restarted the session would open a window
    # outside the registered hours.
    block = activation[call:close]
    missing = [token for token in ("rollback.sh", "--refuse", "--no-restart") if token not in block]
    if missing:
        return [f"deploy/activate.sh exits on a red preflight without putting the previous binary back (missing "
                f"{', '.join(missing)}): the window timer would start the release that failed its own check"]
    return []


def rule_gate_condition(texts):
    """A liquidity gate is an `ExecCondition=`, never an `ExecStartPre=`.

    Measured on this host, twice, before the gate existed: a unit whose start-pre check returned non-zero is `Failed`, the
    manager reads `degraded`, and the failure path (the notifier, the rollback) fires -- for a market that is simply closed
    for the season. `ExecCondition=` is the line with the right semantics: 1-254 skips the start and marks nothing, 255
    fails. So the gate's *presence* on an `ExecStartPre=` line is a defect, and it is checked by name rather than by a
    reader noticing the unit colour.
    """
    problems = []
    for name in ("live_unit_at",):
        if "liquidity_gate.py" not in texts[name]:
            problems.append(f"{FILES[name]}: no `ExecCondition=` names tools/live/liquidity_gate.py; a seat whose "
                            f"instrument is in a dead season has no gate at all")
            continue
        for line in texts[name].splitlines():
            if "liquidity_gate.py" not in line:
                continue
            if not line.strip().startswith("ExecCondition="):
                problems.append(f"{FILES[name]}: the liquidity gate is on `{line.split('=', 1)[0]}=`; a gate that says "
                                f"'not tonight' must be an `ExecCondition=`, or systemd marks the unit failed and the host "
                                f"degraded for a market that is only closed")
    return problems


def rule_report_clock(texts):
    """Every timer names its zone, and the daily mail's interval is the window rather than a rolling day.

    The window is 13:30-15:30 UTC; the operator is in Hong Kong (21:30-23:30) and the host is located in Tokyo
    (22:30-00:30, which crosses midnight) while its clock is `Etc/UTC` (measured 2026-11-27). A host-local `OnCalendar`
    therefore means whatever the host's clock happens to say -- and a rolling `--since -24h` reports a day that is not the
    session's. The zone in the line is what makes the file mean one moment wherever it runs.
    """
    problems = []
    timers = (("report_timer", "deploy/toyquant-report.timer"),
              ("calendar_timer", "deploy/toyquant-calendar.timer"),
              ("guard_timer", "deploy/toyquant-guard.timer"))
    for name, where in timers:
        calendar = [line for line in texts[name].splitlines() if line.startswith("OnCalendar=")]
        if not calendar:
            problems.append(f"{where} has no OnCalendar line")
        elif not calendar[0].rstrip().endswith((" UTC", " GMT")):
            problems.append(f"{where} fires on the host's own clock: name the zone (e.g. "
                            f"`OnCalendar=*-*-* 16:15:00 UTC`), because the window crosses the host's midnight")
    report = texts["daily_report"]
    if '"--utc"' not in report:
        problems.append("deploy/daily_report.py reads the journal without `--utc`: its lines then carry the host's clock")
    if '"--until"' not in report:
        problems.append("deploy/daily_report.py has no `--until`: a rolling `--since -24h` is not the window")
    return problems


def rule_timer_install(texts):
    """Every timer the package ships is installed by the bootstrap, by name.

    A unit loop that appends `.service` cannot install `x.timer`: measured 2026-11-27, the window timers were in the list,
    the bootstrap looked for `toyquant-window-start.timer.service`, printed "missing from the bundle", `enable --now`
    answered `Unit file ... does not exist`, and `list-timers` was empty -- the window would not have opened itself. The
    report and calendar timers are installed by a literal `install` line; the seat's window timers are installed by the
    loop that names the template and writes `$unit.timer`.
    """
    bootstrap = texts["bootstrap"]
    installs = "\n".join(line for line in bootstrap.splitlines() if "install " in line)
    problems = []
    for name in ("toyquant-report.timer", "toyquant-calendar.timer"):
        if name not in installs:
            problems.append(f"deploy/bootstrap_server.sh has no `install` line for {name}: a packaged timer the bootstrap "
                            f"does not install is a moment the host does not have")
    if "toyquant-window-start@ toyquant-window-stop@" not in bootstrap:
        problems.append("deploy/bootstrap_server.sh has no loop over `toyquant-window-start@ toyquant-window-stop@`: "
                        "the seat's window timers are packaged but never installed")
    return problems


# The directory `daily_report.py` writes its one row into, named once: the report's `--ledger` default and the unit's
# `ReadWritePaths=` are the two ends of one coupling, and the rule below reads both.
LEDGER_DIR = "/opt/toyquant/data/runtime"
# The notifier's mail-state directory, which the report now writes its `.last` epoch into (2027-01-02).
NOTIFY_STATE_DIR = "/var/lib/toyquant/notify"


def rule_report_sandbox(texts):
    """A unit that writes a file has to name the path, because `ProtectSystem=strict` makes everything else read-only.

    Measured 2026-11-27, the first live window's mail: `daily_report.py` appended its ledger row, the write failed with
    `Read-only file system` (the unit sandboxes the whole filesystem and named no `ReadWritePaths=`), `append_ledger`
    caught it as it was written to, and the mail went out unchanged -- the ledger the series is built on started empty
    and the only trace was a stderr line in a timer's journal, which nobody reads. The rule holds both ends of the
    coupling: the directory the report writes, and the line the unit allows.
    """
    problems = []
    unit = texts["report_unit"]
    if "ProtectSystem=strict" not in unit and "ProtectSystem=full" not in unit:
        return problems
    writable = [line for line in unit.splitlines() if line.startswith("ReadWritePaths=")]
    if not writable:
        problems.append("deploy/toyquant-report.service protects the filesystem and names no `ReadWritePaths=`: "
                        f"the ledger row `daily_report.py` appends under {LEDGER_DIR} cannot be written")
    elif LEDGER_DIR not in writable[0]:
        problems.append(f"deploy/toyquant-report.service allows `{writable[0].strip()}` and not {LEDGER_DIR}: "
                        "the report's ledger row is written under that directory")
    if LEDGER_DIR not in texts["daily_report"]:
        problems.append(f"deploy/daily_report.py no longer names {LEDGER_DIR}: one of the two moved and the other "
                        "did not, so the unit's `ReadWritePaths=` and the report's ledger disagree")
    report = texts["daily_report"]
    if "record_report_mail(" in report or "notify.mark_sent(" in report:
        writable_paths = "\n".join(writable)
        if "StateDirectory=toyquant" not in unit and NOTIFY_STATE_DIR not in writable_paths:
            problems.append("deploy/toyquant-report.service syncs the report mail to the notifier's `.last` state "
                            f"under {NOTIFY_STATE_DIR} but grants no writable path for it: add "
                            "StateDirectory=toyquant (the notifier's own declaration)")
        if "toyquant-report.service.report" not in report:
            problems.append("deploy/daily_report.py syncs the report mail under no `.report` key: its `.last` file "
                            "would be read as a start or failure alert, not a routine report mail")
    return problems


def rule_report_identity(texts):
    """The report reads the session's journal, so the account that runs it has to be able to see one.

    `journalctl -u toyquant-live` needs `systemd-journal` membership, and the report has two lives: the timer, inside a
    unit that grants the group with `SupplementaryGroups=`, and a one-off run from the ops menu, which inherits nothing.
    Measured 2026-11-27, three ways: plain `sudo -u toyquant` wrote a `sessions=0` row about a session whose numbers were
    in the journal, `sg` asked for the group's password and answered `Invalid password`, and `sudo -g` was refused by the
    host's NOPASSWD rules (`a password is required`). So the account itself is a member, added by the bootstrap, and the
    unit names the group as well -- both ends are checked here.
    """
    problems = []
    if "systemd-journal" not in texts["report_unit"]:
        problems.append("deploy/toyquant-report.service does not carry `SupplementaryGroups=systemd-journal`: the report "
                        "reads the session's journal and the service account may not be in that group")
    if "usermod -aG systemd-journal" not in texts["bootstrap"]:
        problems.append("deploy/bootstrap_server.sh does not `usermod -aG systemd-journal` the service user: a one-off "
                        "report run then sees an empty journal and writes a row that is a zero, not a measurement")
    return problems


def rule_deploy_start(texts):
    """A deploy that starts a unit clears its failed state first; a rewritten unit is unloaded in the manager's eyes.

    Measured 2026-11-27, five deploys in a row: `systemctl show -p LoadState` answered `loaded` and the next `systemctl
    start` answered `Unit toyquant-relay.service not found` twelve milliseconds later, while the ops menu's restart
    branch -- which begins with `reset-failed` -- brought the same host up on the first try. The sequence now lives in
    `deploy/activate.sh`, so this rule reads that file: the reload, the state clear and the start are one script.
    """
    activation = texts["activate"]
    start = activation.find("systemctl start")
    if start < 0:
        return ["deploy/activate.sh never starts a unit, so a deploy ships files nobody activates"]
    reset = activation.find("reset-failed")
    if reset < 0 or reset > start:
        return ["deploy/activate.sh starts a unit without clearing its state first: a rewritten unit that is failed in "
                "the manager answers `Unit ... not found` to `start` while `show` says loaded (measured 2026-11-27), so "
                "`systemctl reset-failed` goes immediately before it"]
    if activation.find("daemon-reload") < 0:
        return ["deploy/activate.sh starts a unit without a `daemon-reload` before it: the file the bootstrap just "
                "wrote is not in the manager's view yet"]
    return []


def rule_rollback_latch(texts):
    """A red health check on a running session rolls back once and leaves a latch the next deploy reads.

    Measured 2026-11-28: `deploy.yml` said in a comment that it does not roll back by itself, so a release that would not
    come up left the host on the new binary with the operator as the only recovery -- and the same dispatch could be sent
    again an hour later with nothing on the host to stop it. The card's Cut 1 is the pair of facts this reads: the
    activation rolls back and names the latch, and the workflow refuses a release the latch names.
    """
    activation, workflow, rollback = texts["activate"], texts["workflow"], texts["rollback"]
    problems = []
    if "check_health.sh" in activation and "rollback.sh" not in activation:
        problems.append("deploy/activate.sh runs the health check and never rolls back: a release that will not come up "
                        "leaves the host on the new binary with a person as the only recovery")
    if "rollback.sh" in activation and "reverted_release" not in activation:
        problems.append("deploy/activate.sh rolls back without naming `reverted_release`: the next deploy has nothing "
                        "to compare the release against")
    if "reverted_release" not in rollback:
        problems.append("deploy/rollback.sh never writes `reverted_release`, so a reverted release leaves no record")
    if "reverted_release" in rollback and "reverted_release" not in workflow:
        problems.append("deploy.yml never reads `reverted_release`: a release this host rolled back from can be "
                        "re-dispatched unchanged, which is a revert that is immediately re-deployed")
    if "--seat" not in rollback:
        problems.append("deploy/rollback.sh has no `--seat`: a rollback of one seat would restart every active "
                        "engine (the other seat's running process in the blast radius)")
    if "--seat" in rollback and "is-active" not in rollback:
        problems.append("deploy/rollback.sh --seat does not refuse an inactive seat: it would open a window outside the "
                        "registered hours instead of leaving the binary restored for the next start")
    if "--seat" in rollback and ("position" not in rollback or "pending" not in rollback):
        problems.append("deploy/rollback.sh --seat restarts a seat without checking the venue position/pending: a "
                        "restart over an open position or resting order orphans fills")
    return problems


def rule_light_path(texts):
    """The config-only path ships the registered kinds of file, and never a program.

    Cut 2. The allowlist has one home -- `deploy/release_path.py` -- and this rule holds it to the registered host-config
    directories (`config/`, `journald/`, `logrotate/`, `needrestart/`), `*.service`, `*.timer` and `*.env.example`. A
    wider list is how a change that *needs* a binary would travel without the audit; and a `deploy-light` job that copies
    the program is the same defect with the audit skipped, which is why the second half reads the job's own lines rather
    than its name.
    """
    problems = []
    classifier = texts["release_path"]
    for needed in ('"config/"', '"deploy/journald/"', '"deploy/logrotate/"', '"deploy/needrestart/"',
                   "\\.(service|timer)$", "\\.env\\.example$"):
        if needed not in classifier:
            problems.append(f"deploy/release_path.py does not carry `{needed}`: the allowlist must be the card's six paths, "
                            "written in one place")
    if "PROGRAM" not in classifier:
        problems.append("deploy/release_path.py has no refusal for a program path: a file named `toy_quant` or `x.py` "
                        "would be classified light")
    workflow = texts["workflow"]
    start = workflow.find("deploy-light:")
    if start < 0:
        problems.append("deploy.yml has no `deploy-light` job, so the classifier's answer has no path to travel")
        return problems
    for line in workflow[start:].splitlines():
        if line.strip().startswith("#"):
            continue
        for program in ("toy_quant", "out/build"):
            if program in line:
                problems.append(f"the light path touches `{program}`: it ships configuration files and never the program")
    return problems


def rule_state_dir(texts):
    """A record path under `/var/lib` needs the unit to declare that directory -- and no record path belongs under the program.

    Measured 2026-11-28: the live leg wrote no per-order record at all, so a two-hour window left one summary line. The fix
    writes `/var/lib/toyquant/live_orders.csv`, and `/var/lib/toyquant` is not writable by `User=toyquant` unless systemd is
    told the directory is the unit's, which is what `StateDirectory=` does. Without it the session cannot open the file, and a
    path under `/opt/toyquant` instead would be **replaced by the next deploy** -- the record of a run deleted by the deploy
    that followed it, which is the one failure mode a record exists to rule out.
    """
    record = yaml_pairs(texts["live_yaml"]).get(("engine", "record_orders"), "")
    if not record:
        return []
    if not record.startswith("/var/lib/"):
        return [f"engine.record_orders is {record}: the session writes it, so it belongs under /var/lib where the unit's "
                f"StateDirectory= owns it -- anything under the program's own tree is replaced by the next deploy"]
    owner = record.split("/")[3]
    if f"StateDirectory={owner}" not in texts["live_unit_at"]:
        return [f"the template writes {record} and {owner}'s unit declares no StateDirectory={owner}: systemd creates that "
                f"directory owned by User= only when the unit names it, so without it the session cannot open its record"]
    return []


def rule_record_path(texts):
    """`--ops record` reads the file the session writes, and the two spellings are one path.

    Measured 2026-11-30: the post-only split and the per-fill edge needed the record's own rows, and the ops menu could
    only summarise them, so the dump was built. Its path is written in two places -- the template's `engine.record_orders`
    (the engine appends `_orders.csv` to it) and the action's `RECORD=` line -- and a pair that drifts is an action reading
    a file nothing writes, whose refusal at run time reads like a window that never traded.
    """
    ops = texts["ops_remote"]
    if "record)" not in ops:
        return []
    record = yaml_pairs(texts["live_yaml"]).get(("engine", "record_orders"), "")
    if not record:
        return ["ops_remote.sh offers the `record` action and the live template names no `engine.record_orders`: the "
                "action would read a path no session writes"]
    problems = []
    expected = f"{record}_orders.csv"
    if expected not in ops:
        problems.append(f"ops_remote.sh's `record` action does not read `{expected}`: that is the template's "
                        f"`engine.record_orders` with the recorder's own suffix, and another path is a file no session "
                        f"writes")
    seat = f"{record.rsplit('/', 1)[0]}/live-${{SEAT}}_orders.csv"
    if seat not in ops:
        problems.append(f"ops_remote.sh's `record` action does not aim at a seat's record (`{seat}`): a seat writes its "
                        f"own prefix, so an action without it answers only for seat 1")
    return problems


def rule_needrestart(texts):
    """An unattended upgrade must not restart a trading session; Ubuntu 24.04's needrestart would.

    Measured 2026-12-15 06:25:25Z: the unattended `sudo` upgrade ran the APT hook, needrestart restarted
    `toyquant-live@up` and `@nes` (the engines exited their relays), and two `[ToyQuant OK]` start mails arrived; on
    2026-12-13 06:24:48Z the `libstdc++6` upgrade's hook restarted DNA, whose port wait lost the race with the relay's
    restart and failed the unit into an alarm. The exemption is one tracked drop-in, installed by the bootstrap and
    packaged by the deploy; the rule holds the three together and refuses a whole-hash assignment, which would drop the
    distribution's own override_rc entries.
    """
    problems = []
    conf = texts["needrestart_conf"]
    if "override_rc" not in conf or "qr(^toyquant-)" not in conf:
        problems.append("deploy/needrestart/toyquant.conf does not set an override_rc for qr(^toyquant-): needrestart "
                        "would still restart a trading unit after an unattended upgrade")
    if "$nrconf{override_rc} = {" in conf:
        problems.append("deploy/needrestart/toyquant.conf assigns the whole override_rc hash: that drops the "
                        "distribution's own exemptions; add one key with `$nrconf{override_rc}->{...} = 0`")
    if "/etc/needrestart/conf.d/toyquant.conf" not in texts["bootstrap"]:
        problems.append("deploy/bootstrap_server.sh never installs deploy/needrestart/toyquant.conf into "
                        "/etc/needrestart/conf.d: the exemption would live only in the tree")
    if "deploy/needrestart/toyquant.conf" not in texts["workflow"]:
        problems.append("deploy.yml never packages deploy/needrestart/toyquant.conf: the bootstrap would find no file "
                        "to install")
    return problems


def rule_alert_triage(texts):
    """Alert triage is one command over a durable archive, not five tails over a mailbox.

    Measured 2026-12-15: two start mails took 10 ops dispatches and ~40 minutes to a root cause because the mail was not
    stored, no one-command reader existed, each read paid 67-103 s of host self-tests, and the cause was spread over six
    log files. This rule holds the archive, the reader, the ops action, the dispatch verb and the read-only predeploy
    together: a change to one without the others makes triage answer wrongly or not at all.
    """
    problems = []
    ops = texts["ops_workflow"]
    remote = texts["ops_remote"]
    notify = texts["notify_py"]
    triage = texts["alert_triage"]
    dispatcher = texts["dispatcher"]
    predeploy = texts["predeploy"]
    if "alerts.jsonl" not in notify:
        problems.append("deploy/notify.py does not write alerts.jsonl: a mail with no archive exists only in the mailbox")
    if "alerts.jsonl" not in triage:
        problems.append("deploy/alert_triage.py does not read alerts.jsonl: triage cannot see what was mailed")
    if "/var/lib/toyquant/notify" not in notify or "/var/lib/toyquant/notify" not in triage:
        problems.append("deploy/notify.py and deploy/alert_triage.py do not share the /var/lib/toyquant/notify archive "
                        "directory: the reader would look where the writer never writes")
    if "deploy/alert_triage.py" not in ops:
        problems.append("ops.yml never ships deploy/alert_triage.py: the triage action would run the last deploy's copy, "
                        "or none at all")
    if "triage)" not in remote or "toyquant-alert-triage.py" not in remote:
        problems.append("ops_remote.sh's triage action does not run toyquant-alert-triage.py")
    if "deploy/alert_triage.py" not in texts["workflow"]:
        problems.append("deploy.yml never packages deploy/alert_triage.py: the host's deploy copy would lag the reader")
    if "cmd_triage" not in dispatcher:
        problems.append("tools/ops/dispatch_deploy.sh has no triage verb: the saved report and the one-command entry "
                        "point are missing")
    if "alert_triage.py --self-test" not in predeploy:
        problems.append("tools/ops/predeploy.sh never self-tests deploy/alert_triage.py")
    if "read-only dispatch" not in predeploy:
        problems.append("tools/ops/predeploy.sh has no read-only path that skips the host self-tests: every alert read "
                        "would still cost 67-103 s")
    return problems


def rule_phase3_adopt(texts):
    """Phase 3 (stateless Exchange-SSOT start): the adopted start is one chain, and each link has a defect the others
    cannot see.

    The relay answers an instrument-scoped `PENDING_INST` and a mark-carrying `POSITION_FULL` while the old
    `PENDING`/`POSITION` answers keep their exact meaning; the engine's adapter keeps the two new answers in their own
    state; the start sequence probes the relay read-only before any cancel, cancels only this instrument's ids, requires
    pending 0 and two stable q reads, reads the opening equity, bounds the position and adopts; the application branches
    adopted vs flat with the HALTED/dirty/flock preconditions and leaves the flat path otherwise unchanged; the config
    keys default to flat/refuse and are refused on a replay; the ops guard reads the seat's `starting_position` and names
    `--ops seat-start` as the adopted route while staying fail-closed on any open/unknown venue state; `start_seat`
    refuses an adopted start over a dirty/HALTED lock before touching a unit and prints a read-only venue report;
    `verify_seat` and `health_schedule` read the adoption markers. A key added to one side and not the other is the
    drift this rule exists to catch.
    """
    problems = []
    relay = texts["relay_py"]
    if "PENDING_INST" not in relay or "POSITION_FULL" not in relay:
        problems.append("tools/live/venue_relay.py does not answer both PENDING_INST and POSITION_FULL: the adopted "
                        "start's relay protocol is missing")
    if 'row.get("instId") != inst_id' not in relay:
        problems.append("tools/live/venue_relay.py's instrument-scoped pending read does not filter rows by instId: a "
                        "venue that ignored the query parameter would hand this seat another seat's orders to cancel")
    if "cancel-all" in relay:
        problems.append("tools/live/venue_relay.py names a cancel-all: the adopted start never cancels account-wide")
    venue = texts["live_venue_cpp"]
    if "PENDING_INST" not in venue or "POSITION_FULL" not in venue:
        problems.append("src/lines/live_venue.cpp does not parse both PENDING_INST and POSITION_FULL: the adapter would "
                        "drop the adopted start's answers")
    if "pending_inst_" not in venue or "position_full_" not in venue:
        problems.append("src/lines/live_venue.cpp keeps the new answers in no separate state: the account-wide PENDING "
                        "and the instrument-scoped PENDING_INST must not share a set")
    driver = texts["live_venue_driver_cpp"]
    for needle, why in (
        ("relay-lacks-pending-inst", "does not refuse an old/unanswering relay before any cancel"),
        ("position-over-bound", "does not refuse an over-bound adopted position (default refuse)"),
        ("refresh_pending_inst", "does not probe/confirm instrument-scoped pending"),
        ("cancel_order", "does not cancel the instrument's pending ids"),
        ("refresh_position_full", "does not read POSITION_FULL"),
        ("refresh_equity", "does not read the opening equity at adoption"),
        ("step=position-adopt", "does not log the [START] step=position-adopt line"),
    ):
        if needle not in driver:
            problems.append(f"src/app/live_venue_driver.cpp {why} (`{needle}` missing)")
    if "/cancel-all-orders" in driver:
        problems.append("src/app/live_venue_driver.cpp names /cancel-all-orders: the adopted start cancels only this "
                        "instrument's ids")
    app = texts["application"]
    for needle, why in (
        ('starting_position == "venue-adopted"', "does not branch on the adopted key"),
        ("halted_lock_present", "does not refuse an adopted start on a present HALTED lock before any cancel"),
        ("StartFlock", "does not hold an exclusive start lock against a concurrent adopted start"),
        ("adopt_start_position", "does not seed the session from the adoption"),
    ):
        if needle not in app:
            problems.append(f"src/app/application.cpp {why} (`{needle}` missing)")
    if "close_out_on_stop_requested(cfg_" not in app:
        problems.append("src/app/application.cpp does not ask `close_out_on_stop_requested`: the D8 split (stop is "
                        "cancel-only by default; a boundary close keeps the legacy master) would regress")
    config = texts["app_config_h"]
    if 'starting_position = "flat"' not in config or 'adopt_over_cap = "refuse"' not in config:
        problems.append("src/app/app_config.h does not default starting_position=flat / adopt_over_cap=refuse: the "
                        "adopted start must be opt-in and a flat run bit-identical")
    schema = texts["params_schema"]
    if "engine.starting_position:" not in schema or "engine.adopt_over_cap:" not in schema:
        problems.append("config/params_schema.yaml does not declare engine.starting_position and engine.adopt_over_cap: "
                        "a live file could not carry the adopted start")
    if "venue-adopted" not in schema or "[refuse, drain]" not in schema:
        problems.append("config/params_schema.yaml does not restrict the two adopted keys to flat|venue-adopted and "
                        "refuse|drain")
    reader = texts["live_config"]
    if "engine.starting_position=venue-adopted" not in reader or "engine.adopt_over_cap=drain" not in reader:
        problems.append("tools/live/live_config.py does not refuse the adopted-start couplings (venue-adopted needs "
                        "live orders and starting_cash=venue; drain needs venue-adopted)")
    ops = texts["ops_remote"]
    if "rg_starting_position" not in ops or "starting_position=venue-adopted" not in ops:
        problems.append("deploy/ops_remote.sh does not read the seat's starting_position or name the adopted route: the "
                        "restart guard's refusal would not tell an adopted seat to use --ops seat-start")
    if "restart_open_guard" not in ops:
        problems.append("deploy/ops_remote.sh lost the fail-closed restart guard")
    start = texts["start_seat"]
    if "adopted_precheck" not in start or "starting_position_of" not in start:
        problems.append("deploy/start_seat.sh has no adopted-start precheck: a dirty/HALTED lock or the venue state would "
                        "only be discovered in the engine's journal")
    if "HALTED lock" not in start or "dirty lock" not in start:
        problems.append("deploy/start_seat.sh's adopted precheck does not name the HALTED/dirty locks it refuses on")
    verify = texts["verify_seat"]
    if "starting_position_mode" not in verify or "adoption=venue-adopted" not in verify:
        problems.append("deploy/verify_seat.sh does not print the adoption markers: a carried window would read as flat")
    health = texts["health_schedule"]
    if "starting_position_mode" not in health or "adopted_drain" not in health:
        problems.append("tools/live/health_schedule.py does not read the adoption markers or the adopted-drain hold")
    # The pre-Phase-2 guard and the host-side exact wall (independent-review M3/M4/N1): a v2 sidecar written by a reader
    # that does not check the engine's config_version would be read as schedule-only by an old engine, and a reader
    # scp'd to /tmp must find the shipped seat manifests (or fail safely) rather than crash on a shallow __file__.
    reload_cfg = texts["reload_config"]
    if "config_version" not in reload_cfg:
        problems.append("deploy/reload_config.sh does not check the engine's config_version: a v2 sidecar would be "
                        "written for a pre-Phase-2 engine that reads it as schedule-only")
    if "--now" not in reload_cfg:
        problems.append("deploy/reload_config.sh does not pass `--now`: the reader resolves window overrides/wall at "
                        "minute 0 instead of the current UTC clock")
    if "config/seats" not in texts["workflow"]:
        problems.append("deploy.yml does not ship config/seats: the host reader cannot price the opening clip exactly "
                        "(only the target-notional floor)")
    if "engine-predates-v2-reload" not in reader or "/opt/toyquant/config/seats" not in reader:
        problems.append("tools/live/live_config.py lacks the old-engine refusal or the deployed-manifest fallback: "
                        "the /tmp reader path used by --ops reload-config would either downgrade or crash")
    return problems


RULES = (("env_names", rule_env_names), ("template_keys", rule_template_keys), ("endpoints", rule_endpoints),
         ("ordering", rule_ordering), ("stop_window", rule_stop_window), ("stop_close_out", rule_stop_close_out),
         ("restart_and_hold", rule_restart_and_hold),
         ("bundled", rule_bundled),
         ("coupling", rule_coupling), ("notify_refs", rule_notify_refs), ("deploy_order", rule_deploy_order),
         ("unit_reload", rule_unit_reload), ("ssh_quoting", rule_ssh_quoting),
         ("preflight_isolation", rule_preflight_isolation), ("preflight_fatal", rule_preflight_fatal),
         ("gate_condition", rule_gate_condition), ("report_clock", rule_report_clock),
         ("timer_install", rule_timer_install), ("report_sandbox", rule_report_sandbox),
         ("report_identity", rule_report_identity), ("deploy_start", rule_deploy_start),
         ("seat_template", rule_seat_template),
         ("timer_schedule_exclusion", rule_timer_schedule_exclusion),
         ("calendar", rule_calendar),
         ("ops_actions", rule_ops_actions),
         ("ops_step_ceiling", rule_ops_step_ceiling),
         ("record_path", rule_record_path),
         ("needrestart", rule_needrestart),
         ("alert_triage", rule_alert_triage),
         ("rollback_latch", rule_rollback_latch), ("light_path", rule_light_path),
         ("state_dir", rule_state_dir), ("schedule_sidecar", rule_schedule_sidecar),
         ("gate_patrol", rule_gate_patrol), ("phase3_adopt", rule_phase3_adopt))

FILES = {"env": ".env.example",
         "live_yaml": "config/live.example.yaml",
         "relay_py": "tools/live/venue_relay.py",
         "live_unit_at": "deploy/toyquant-live@.service",
         "relay_unit_at": "deploy/toyquant-relay@.service",
         "seat_env_example": "deploy/live-seat.env.example",
         "notify_unit": "deploy/toyquant-notify@.service",
         "guard_unit": "deploy/toyquant-guard.service",
         "guard_timer": "deploy/toyquant-guard.timer",
         "workflow": ".github/workflows/deploy.yml",
         "ops_workflow": ".github/workflows/ops.yml",
         "ops_remote": "deploy/ops_remote.sh",
         "window_timers": "deploy/window_timers.sh",
         "patrol_unit": "deploy/toyquant-gate-patrol.service",
         "patrol_timer": "deploy/toyquant-gate-patrol.timer",
         "patrol_script": "deploy/gate_patrol.py",
         "bootstrap": "deploy/bootstrap_server.sh",
         "needrestart_conf": "deploy/needrestart/toyquant.conf",
         "preflight": "deploy/preflight.sh",
         "start_seat": "deploy/start_seat.sh",
         "check_health": "deploy/check_health.sh",
         "report_timer": "deploy/toyquant-report.timer",
         "calendar_timer": "deploy/toyquant-calendar.timer",
         "daily_report": "deploy/daily_report.py",
         "calendar": "deploy/calendar.yaml",
         "report_unit": "deploy/toyquant-report.service",
         "activate": "deploy/activate.sh",
         "rollback": "deploy/rollback.sh",
         "release_path": "deploy/release_path.py",
         "notify_py": "deploy/notify.py",
         "alert_triage": "deploy/alert_triage.py",
         "dispatcher": "tools/ops/dispatch_deploy.sh",
         "predeploy": "tools/ops/predeploy.sh",
         "shutdown_h": "src/lines/session_shutdown.h",
         # Phase 2 (lane B) / D8: the reload body the unit's ExecReload runs, and the engine's close-out split defaults
         # and call sites the stop-assumption rule reads.
         "reload_config": "deploy/reload_config.sh",
         "app_config": "src/app/app_config.h",
         "application": "src/app/application.cpp",
         "l2_session": "src/app/l2_session.cpp",
         "close_out_ctrl": "src/app/close_out_controller.cpp",
         # Phase 3 (stateless Exchange-SSOT start) and the D8 stop/close split: the files the adopted-start and stop
         # rules read beyond those above.
         "close_out_h": "src/app/close_out_controller.h",
         "app_config_h": "src/app/app_config.h",
         "live_venue_cpp": "src/lines/live_venue.cpp",
         "live_venue_driver_cpp": "src/app/live_venue_driver.cpp",
         "params_schema": "config/params_schema.yaml",
         "live_config": "tools/live/live_config.py",
         "verify_seat": "deploy/verify_seat.sh",
         "health_schedule": "tools/live/health_schedule.py"}


def read_tree(root):
    """The files the rules read, by logical name. A missing one is an error naming it, never a silent skip."""
    texts = {}
    for name, relative in FILES.items():
        path = Path(root) / relative
        if not path.is_file():
            raise SystemExit(f"check_deploy: {relative} is missing")
        texts[name] = path.read_text()
    return texts


def evaluate(texts):
    problems = []
    for name, rule in RULES:
        problems.extend(f"{name}: {problem}" for problem in rule(texts))
    return problems


CLEAN = {
    "env": "TOYQUANT_API_KEY=k\nTOYQUANT_API_SECRET=s\nTOYQUANT_PASSPHRASE=p\nRELAY_INSTRUMENT=BTC-USDT-SWAP\n"
           "RELAY_MARKET_LISTEN=127.0.0.1:8765\nRELAY_ORDER_LISTEN=127.0.0.1:8766\n"
           "RELAY_ORDER_VENUE=wss://wspap.okx.com:443/ws/v5/private?brokerId=9999\nRELAY_ORDER_LIVE=0\n",
    "live_yaml": "engine:\n  symbol: BTC-USDT-SWAP\n  strategy: active_l2\n  live_orders: true\n"
                 "  record_orders: /var/lib/toyquant/live\n"
                 "link:\n  market_endpoint: 127.0.0.1:8765\n  venue_endpoint: 127.0.0.1:8766\n"
                 "  venue_max_orders: 20\n  venue_max_notional: 500\n  venue_orders_per_second: 5\n",
    "relay_py": "\n".join(f'os.environ["{name}"]' for name in (
        "TOYQUANT_API_KEY", "TOYQUANT_API_SECRET", "TOYQUANT_PASSPHRASE", "RELAY_INSTRUMENT",
        "RELAY_MARKET_LISTEN", "RELAY_ORDER_LISTEN", "RELAY_ORDER_VENUE", "RELAY_ORDER_LIVE")) + "\n"
        "# PENDING_INST POSITION_FULL (Phase 3)\n"
        'if inst_id and row.get("instId") != inst_id: continue\n',
    "live_unit_at": "[Unit]\nAfter=toyquant-relay@%i.service\nRequires=toyquant-relay@%i.service\n"
                    "OnFailure=toyquant-notify@%n.service\n[Service]\n"
                    "EnvironmentFile=-/etc/toyquant/live.env\nEnvironmentFile=-/etc/toyquant/live-%i.env\n"
                    "Environment=TOYQUANT_SEAT=%i\n"
                    "TimeoutStopSec=25\nKillSignal=SIGTERM\nRestart=on-failure\nStateDirectory=toyquant\n"
                    "ExecReload=/bin/bash /opt/toyquant/deploy/reload_config.sh %i\n"
                    "ExecCondition=/usr/bin/python3 /opt/toyquant/tools/live/liquidity_gate.py"
                    " --config /etc/toyquant/live-%i.yaml --floor-usd 5000000\n"
                    "ExecStartPre=/bin/bash -c 'python3 /opt/toyquant/tools/live/live_config.py --check"
                    " /etc/toyquant/live-%i.yaml'\n"
                    "ExecStartPre=/usr/bin/python3 /opt/toyquant/tools/live/calendar_gate.py"
                    " --config /etc/toyquant/live-%i.yaml --calendar /etc/toyquant/calendar.yaml\n"
                    "ExecStartPre=/bin/bash /opt/toyquant/deploy/wait_for_seat_ports.sh\n"
                    "ExecStart=/bin/bash -c 'exec /opt/toyquant/toy_quant ws "
                    "--runtime-json=/var/lib/toyquant/runtime-%i.json'\n",
    "relay_unit_at": "[Unit]\nBefore=toyquant-live@%i.service\nOnFailure=toyquant-notify@%n.service\n[Service]\n"
                     "EnvironmentFile=/etc/toyquant/live.env\nEnvironmentFile=/etc/toyquant/live-%i.env\n"
                     "ExecStart=/usr/bin/python3 /opt/toyquant/tools/live/venue_relay.py\n",
    "seat_env_example": "RELAY_INSTRUMENT=NES-USDT-SWAP\nRELAY_CONTRACT_SIZE=10\nRELAY_TICK_SIZE=0.0001\n"
                        "RELAY_MARKET_LISTEN=127.0.0.1:8767\nRELAY_ORDER_LISTEN=127.0.0.1:8768\n",
    "notify_unit": "[Service]\nExecStart=/usr/bin/python3 /opt/toyquant/deploy/notify.py --unit %i\n",
    "guard_unit": "[Unit]\nOnFailure=toyquant-notify@%n.service\n[Service]\n"
                  "ExecStart=/bin/bash /opt/toyquant/deploy/reject_guard_seats.sh\n",
    "guard_timer": "[Timer]\nOnCalendar=*-*-* *:0/10:00 UTC\nUnit=toyquant-guard.service\n",
    "workflow": "install -m 0755 toy_quant; install tools/live/live_config.py tools/live/venue_relay.py;"
                " install tools/live/liquidity_gate.py;"
                " deploy/toyquant-gate-patrol.service deploy/toyquant-gate-patrol.timer deploy/gate_patrol.py;"
                " install tools/live/calendar_gate.py tools/live/venue_context.py tools/live/health_schedule.py;"
                " install deploy/calendar.yaml;"
                " install deploy/seat_inventory.sh; install deploy/seat_ready.py; install deploy/seat_files.py; install deploy/start_seat.sh;"
                " install deploy/reload_config.sh; install config/seats/up.yaml;"
                " install deploy/window_timers.sh;"
                " install tools/live/sync_venue_calendar.py deploy/toyquant-calendar.service deploy/toyquant-calendar.timer;"
                " install config/liquidity_floors.json; install config/params_schema.yaml; install config/account_policy.yaml;"
                " reverted_release; deploy-light:\n  run: rsync config\n"
                "install deploy/toyquant-notify@.service deploy/toyquant-report.service deploy/toyquant-report.timer; "
                "install deploy/toyquant-relay@.service deploy/toyquant-live@.service "
                "deploy/toyquant-window-start@.timer deploy/toyquant-window-stop@.service "
                "deploy/toyquant-window-stop@.timer deploy/live-seat.env.example; install deploy/wait_for_seat_ports.sh; "
                "install deploy/seat_files.py; install deploy/report_seats.sh; "
                "install deploy/notify.py deploy/daily_report.py deploy/preflight.sh deploy/check_health.sh "
                "deploy/wait_for_ports.sh deploy/bootstrap_server.sh deploy/rollback.sh deploy/journald/toyquant.conf "
                "deploy/logrotate/toyquant deploy/needrestart/toyquant.conf deploy/alert_triage.py; install deploy/reject_guard_seats.sh deploy/toyquant-guard.service deploy/toyquant-guard.timer\n"
                "states=$(systemctl show -p LoadState --value toyquant-relay toyquant-live)\n"
                "sudo systemctl reset-failed toyquant-relay\n"
                "sudo systemctl start toyquant-relay\n"
                "sudo bash /opt/toyquant/deploy/wait_for_ports.sh 127.0.0.1:8765 127.0.0.1:8766\n"
                "sudo bash /opt/toyquant/deploy/preflight.sh\n"
                "if systemctl is-active --quiet toyquant-live; then sudo bash /opt/toyquant/deploy/check_health.sh; fi\n"
                "ssh host '\nset -euo pipefail\necho hello\n'\n",
    "ops_workflow": "- seats\n- seat-start\n- retire-seat\n- orders\n- record\n- fills\n- profile\n- unlock\n- cancel\n- verify\n- reload-config\n- triage\n"
                    "      - name: Send\n        run: |\n          scp deploy/ops_remote.sh host:/tmp/toyquant-ops-remote.sh\n"
                    "          scp deploy/alert_triage.py host:/tmp/toyquant-alert-triage.py\n"
                    "          scp deploy/reload_config.sh host:/tmp/toyquant-reload-config.sh\n"
                    "      - name: Run the action\n        run: |\n"
                    "          ssh host 'bash /tmp/toyquant-ops-remote.sh'\n",
    "ops_remote": "case \"$ACTION\" in\n"
                  "  stop)\n  sudo systemctl stop toyquant-live@$SEAT toyquant-relay@$SEAT\n"
                  "  echo hold\n  probe pending; probe position\n  ;;\n"
                  "  flatten)\n  sudo env INST_ID=x python3 /tmp/toyquant-okx-probe.py flatten\n  ;;\n"
                  "  reload-config)\n  sudo -u toyquant env bash /tmp/toyquant-reload-config.sh --seat \"$SEAT\""
                  " --apply \"$APPLY\" --owner-go \"$OWNER_GO\" --mode \"$MODE\" --intent \"$INTENT\"\n  ;;\n"
                  "  restart)\n"
                  "  sudo systemctl restart toyquant-relay\n"
                  "  sudo bash /opt/toyquant/deploy/wait_for_ports.sh 127.0.0.1:8765 127.0.0.1:8766\n"
                  "  sudo bash /opt/toyquant/deploy/preflight.sh\n"
                  "  sudo systemctl restart toyquant-live\n"
                  "  ;;\n"
                  "  seats)\n  sudo bash /tmp/toyquant-seat-inventory.sh\n  ;;\n"
                  "  profile)\n  sudo bash /tmp/toyquant-install-profile.sh \"$SEAT\" /tmp/toyquant-profile.yaml\n  ;;\n"
                  "  seat-start)\n  sudo bash /tmp/toyquant-start-seat.sh \"$SEAT\"\n  ;;\n"
                  "  verify)\n  sudo bash /tmp/toyquant-verify-seat.sh \"$SEAT\"\n  ;;\n"
                  "  retire-seat)\n  sudo bash /tmp/toyquant-retire-seat.sh --seat \"$SEAT\"\n  ;;\n"
                  "  orders)\n  sudo python3 /tmp/toyquant-order-summary.py --file x\n  ;;\n"
                  "  record)\n  RECORD=/var/lib/toyquant/live_orders.csv\n"
                  "  if [ -n \"${SEAT:-}\" ]; then RECORD=\"/var/lib/toyquant/live-${SEAT}_orders.csv\"; fi\n"
                  "  sudo bash /tmp/toyquant-record-window.sh \"$SEAT\" \"$SINCE\" \"$UNTIL\"\n"
                  "  ;;\n"
                  "  cancel)\n  sudo env INST_ID=x python3 /tmp/toyquant-okx-probe.py cancel\n  ;;\n"
                  "  fills)\n  sudo env INST_ID=x python3 /tmp/toyquant-okx-probe.py fills a b\n  ;;\n"
                  "  seat)\n  sudo bash /tmp/toyquant-window-timers.sh \"$SEAT\"\n  ;;\n"
                  "  triage)\n  sudo python3 /tmp/toyquant-alert-triage.py --lines 25\n  ;;\n"
                  "  unlock)\n  sudo bash /tmp/toyquant-unlock-seat.sh \"$SEAT\"\n  ;;\n"
                  "# rg_starting_position restart_open_guard\n"
                  "# starting_position=venue-adopted -> --ops seat-start\n",
    "patrol_unit": "[Service]\nExecStart=/usr/bin/python3 /opt/toyquant/deploy/gate_patrol.py\n",
    "patrol_timer": "[Timer]\nOnCalendar=*-*-* *:*:00 UTC\nUnit=toyquant-gate-patrol.service\n",
    "patrol_script": "#!/usr/bin/env python3\n# reads the unit's ExecCondition= / ExecStartPre= gate lines (GATE_TOOLS)\n"
                     "def sidecar(): return 'apply=now'\n",
    "window_timers": "has_schedule() { grep -qE '^schedule:' \"$etc/live-$1.yaml\"; }\n"
                     "apply_seat() { if has_schedule \"$1\"; then remove_seat \"$1\"; else sync_seat \"$1\"; fi; }\n",
    "bootstrap": "systemctl daemon-reload\n"
                 "bash \"$REPO_DIR/deploy/window_timers.sh\" \"$seat\"\n"
                 "usermod -aG systemd-journal toyquant\n"
                 "install -m 0640 deploy/calendar.yaml /etc/toyquant/calendar.yaml\n"
                 "install -m 0644 deploy/toyquant-report.timer /etc/systemd/system/\n"
                 "for unit in toyquant-window-start@ toyquant-window-stop@; do install \"$unit.timer\"; done\n"
                 "install -m 0644 deploy/toyquant-calendar.timer /etc/systemd/system/\n"
                 "install -m 0644 deploy/toyquant-gate-patrol.service /etc/systemd/system/\n"
                 "install -m 0644 deploy/toyquant-gate-patrol.timer /etc/systemd/system/\n"
                 "systemctl enable --now toyquant-gate-patrol.timer\n"
                 "install -m 0644 \"$REPO_DIR/deploy/needrestart/toyquant.conf\" /etc/needrestart/conf.d/toyquant.conf\n"
                 "state=$(systemctl show -p LoadState --value toyquant-relay)\n"
                 "case \"$unit\" in *@) continue ;; esac\n"
                 "echo \"bootstrap: systemd did not load toyquant-relay\"\n",
    "preflight": "startup=$(engine ws 127.0.0.1:1 --venue-endpoint=127.0.0.1:1)\n",
    "start_seat": 'start() {\n'
                  '  if [ "$("$SYSTEMCTL" is-active "$UNIT_PREFIX@$seat")" = "active" ]; then\n'
                  '    "$SYSTEMCTL" stop "$UNIT_PREFIX@$seat" || true\n  fi\n'
                  '  "$SYSTEMCTL" stop "$RELAY_PREFIX@$seat" 2>/dev/null || true\n'
                  '  "$SYSTEMCTL" start "$RELAY_PREFIX@$seat" || true\n'
                  '  wait_relay_ready "$seat" "$envfile" || relay_ready=0\n'
                  '  if [ "$relay_ready" = 1 ]; then "$SYSTEMCTL" start "$UNIT_PREFIX@$seat" || true; fi\n}\n'
                  'wait_relay_ready() { wait_ports_bin() { [ -n "${WAIT_PORTS_BIN:-}" ] && printf "%s" "$WAIT_PORTS_BIN" || printf "%s" /opt/toyquant/deploy/wait_for_ports.sh; }; }\n'
                  'starting_position_of() { :; }\nadopted_precheck() { :; }\n'
                  'adopted_precheck "$seat" "$yaml" "$envfile" || return $?\n'
                  '# dirty lock / HALTED lock refusal before any unit is touched\n',
    "check_health": 'seat_held_inactive() {\n  [ -f "$ETC_DIR/stopped-$seat" ] || return 1\n'
                    '  [ "$(systemctl is-active "toyquant-live@$seat")" != active ] || return 1\n'
                    '  [ "$(systemctl is-active "toyquant-relay@$seat")" != active ] || return 1\n}\n'
                    'for seat in $seats; do\n  if seat_held_inactive "$seat"; then\n'
                    '    ok "seat $seat is held stopped (pair inactive): its sockets are not checked"\n    continue\n  fi\n'
                    '  if wait_listening "$endpoint" "$WAIT_LISTEN_S"; then ok; else fail "nothing listens"; fi\ndone\n',
    "report_timer": "[Timer]\nOnCalendar=*-*-* 16:15:00 UTC\nPersistent=true\n",
    "report_unit": "[Service]\nUser=toyquant\nSupplementaryGroups=systemd-journal\nProtectSystem=strict\nReadWritePaths=-/opt/toyquant/data/runtime\nStateDirectory=toyquant\n",
    "activate": "systemctl daemon-reload\nsystemctl reset-failed toyquant-relay toyquant-live || true\n"
                "systemctl start toyquant-relay\nbash \"$REPO_DIR/deploy/wait_for_ports.sh\" 127.0.0.1:8765 127.0.0.1:8766\n"
                "if ! bash \"$REPO_DIR/deploy/preflight.sh\"; then\n"
                "  bash \"$REPO_DIR/deploy/rollback.sh\" --refuse \"$RELEASE\" --no-restart\n  echo preflight red\n  exit 1\nfi\n"
                "if systemctl is-active --quiet toyquant-live; then\n"
                "  bash \"$REPO_DIR/deploy/check_health.sh\" || bash \"$REPO_DIR/deploy/rollback.sh\" --refuse \"$RELEASE\"\n"
                "  echo \"reverted_release\"\n"
                "fi\n",
    "rollback": "install -m 0755 \"$PROGRAM.prev\" \"$PROGRAM\"\n"
                "printf '%s\\n' \"$REFUSE\" > /opt/toyquant/data/runtime/reverted_release\n"
                "--seat) SEAT=${2} ;; --no-restart) ;;\n"
                "systemctl is-active --quiet \"toyquant-live@$SEAT\" || exit 1\n"
                "position pending ok flat_verdict(); systemctl restart \"$unit\"\n",
    "release_path": "LIGHT_PREFIXES = (\"config/\", \"deploy/journald/\", \"deploy/logrotate/\", \"deploy/needrestart/\")\n"
                    "LIGHT_UNIT = re.compile(r\"^deploy/[A-Za-z0-9_.@-]+\\.(service|timer)$\")\n"
                    "LIGHT_ENV = re.compile(r\"^deploy/[A-Za-z0-9_.@-]+\\.env\\.example$\")\n"
                    "PROGRAM = re.compile(r\"toy_quant\")\n",
    "calendar_timer": "[Timer]\nOnCalendar=*-*-* 01:00:00 UTC\nPersistent=true\n",
    "daily_report": "run([\"journalctl\", \"-u\", UNIT, \"--since\", start, \"--until\", end, \"--utc\"])\n"
                    "LEDGER = \"/opt/toyquant/data/runtime/window_ledger.csv\"\n"
                    "REPORT_MAIL_STATE_KEY = \"toyquant-report.service.report\"\n"
                    "record_report_mail(result)\n",
    "calendar": "tokens:\n  - instrument: BTC-USDT-SWAP\n    date: 2026-12-24\n"
                "macro:\n  - name: CPI\n    date: 2026-12-10\n    time: \"08:30\"\n    verified: true\n",
    "shutdown_h": "std::uint64_t deadline_ms{10'000};\n",
    # Phase 2 (lane B) / D8: the tracked reload body and the close-out split defaults/call sites.
    "reload_config": "#!/usr/bin/env bash\nSEAT=\"\"\nSTATE_DIR=${STATE_DIR:-/var/lib/toyquant}\n"
                     "out=\"$STATE_DIR/schedule-$SEAT.txt\"\n"
                     "grep -q '\"config_version\"' \"$runtime\" || exit 1\n"
                     "now_hm=$(date -u +%H:%M)\n"
                     "args=(--check \"$cfg\" --write-reload \"$out\" --resolve-window --now \"$now_hm\")\n"
                     "[ -n \"$OWNER_GO\" ] && args+=(--owner-go \"$OWNER_GO\")\n"
                     "[ -n \"$INTENT\" ] && args+=(--intent \"$INTENT\")\n"
                     "[ -n \"$MODE\" ] && args+=(--mode \"$MODE\")\n"
                     "mainpid=$(\"$SYSTEMCTL\" show -p MainPID --value \"toyquant-live@$SEAT\")\n"
                     "kill -HUP \"$mainpid\"\n",
    "app_config": "  bool close_out_on_stop = false;\n  bool close_out_on_boundary = true;\n",
    "l2_session": "if (boundary.close_out && close_out_ != nullptr && close_out_on_boundary_requested(cfg_, from_reload)) {}\n",
    "close_out_ctrl": "bool close_out_on_stop_requested(const AppConfig& cfg, bool live) { return live && cfg.close_out_on_stop; }\n"
                      "bool close_out_on_boundary_requested(const AppConfig& cfg, bool from_reload) { return !from_reload && cfg.close_out_on_boundary; }\n",
    "needrestart_conf": "# keep the trading units out of needrestart's automatic set\n"
                        "$nrconf{override_rc}->{qr(^toyquant-)} = 0;\n",
    "notify_py": "STATE_DIR = '/var/lib/toyquant/notify'\nALERT_FILE = 'alerts.jsonl'\n",
    "alert_triage": "ALERT_LOG = Path('/var/lib/toyquant/notify/alerts.jsonl')\n",
    "dispatcher": "cmd_triage() { :; }\n# triage saves the report\n",
    "predeploy": "check alert_triage.py --self-test\n# read-only dispatch skips host self-tests\n",
    # Phase 3 (stateless Exchange-SSOT start) and the D8 stop/close split (see rule_phase3_adopt).
    "close_out_h": "bool close_out_on_stop_requested(const AppConfig& cfg, bool live_enabled);\n"
                   "bool close_out_on_boundary_requested(const AppConfig& cfg, bool live_enabled);\n",
    "app_config_h": '    std::string starting_position = "flat";\n    std::string adopt_over_cap = "refuse";\n',
    "application": 'const bool adopted_start = cfg_.starting_position == "venue-adopted";\n'
                   'if (halted_lock_present(halted_lock)) { /* refuse */ }\nStartFlock start_lock;\n'
                   'if (!start_lock.acquire(path, error)) { /* refuse */ }\n'
                   'if (close_out_on_stop_requested(cfg_, live)) close_out.close_out(true);\n'
                   'session.adopt_start_position(adopted.q_units, adopted.mark_px, adopted.avg_px, ts, adopted.drain);\n',
    "live_venue_cpp": '// PENDING_INST POSITION_FULL\nstd::unordered_set<uint64_t> pending_inst_;\n'
                      'std::int64_t position_full_units_{0};\n',
    "live_venue_driver_cpp": '// relay-lacks-pending-inst position-over-bound\n'
                             '// refresh_pending_inst cancel_order refresh_position_full refresh_equity\n'
                             '// [START] step=position-adopt\n',
    "params_schema": "  engine.starting_position:\n    range: {values: [flat, venue-adopted]}\n"
                     "  engine.adopt_over_cap:\n    range: {values: [refuse, drain]}\n",
    "live_config": "engine.starting_position=venue-adopted\nengine.adopt_over_cap=drain\n"
                   "engine-predates-v2-reload /opt/toyquant/config/seats\n",
    "verify_seat": 'for key in ("starting_position_mode",): print(key)\n'
                   'print("  adoption=venue-adopted")\n',
    "health_schedule": 'starting_position_mode = state.get("starting_position_mode", "flat")\n'
                       'adopted_drain = state.get("adopted_drain")\n',
}


def self_test():
    """Every rule fires on its own defect and stays quiet on the clean copy: a check nobody has seen fail is a wish."""
    assert evaluate(CLEAN) == [], evaluate(CLEAN)
    # The two 2026-12-18 alert/lifecycle fixes: start_seat's active restart must not race the relay, and check_health's
    # socket loop must skip a held inactive seat. Each defect must fire its own rule on the otherwise clean fixture.
    bad_restart = dict(CLEAN, start_seat=CLEAN["start_seat"].replace(
        '"$SYSTEMCTL" stop "$UNIT_PREFIX@$seat"', ""))
    assert any(p.startswith("restart_and_hold:") for p in evaluate(bad_restart)), evaluate(bad_restart)
    bad_race = dict(CLEAN, start_seat=CLEAN["start_seat"].replace(
        '"$SYSTEMCTL" start "$UNIT_PREFIX@$seat"', '"$SYSTEMCTL" restart "$RELAY_PREFIX@$seat"'))
    assert any("restart" in p for p in evaluate(bad_race) if p.startswith("restart_and_hold:")), evaluate(bad_race)
    bad_hold = dict(CLEAN, check_health=CLEAN["check_health"].replace("seat_held_inactive", "seat_not_held"))
    assert any(p.startswith("restart_and_hold:") for p in evaluate(bad_hold)), evaluate(bad_hold)
    defects = {
        "env_names": ("env", "RELAY_TYPO_NAME=1\n"),
        "template_keys": ("live_yaml", "  not_a_setting: 1\n"),
        "endpoints": ("live_yaml", None),  # handled below: a value, not an appended line
        "ordering": ("live_unit_at", ""),
        "stop_window": ("live_unit_at", ""),
        "bundled": ("workflow", ""),
        "coupling": ("env", "RELAY_ORDER_LIVE=1\n"),
        "notify_refs": ("live_unit_at", ""),
    }
    def check(rule_name, mutate, needle):
        texts = dict(CLEAN)
        mutate(texts)
        problems = dict(RULES)[rule_name](texts)
        assert any(needle in problem for problem in problems), (rule_name, problems)

    check("env_names", lambda t: t.update(env=t["env"] + "RELAY_TYPO_NAME=1\n"), "RELAY_TYPO_NAME")
    check("template_keys", lambda t: t.update(live_yaml=t["live_yaml"] + "  not_a_setting: 1\n"),
          "not_a_setting")
    check("endpoints", lambda t: t.update(live_yaml=t["live_yaml"].replace("8766", "9000")), "link.venue_endpoint")
    check("ordering", lambda t: t.update(live_unit_at=t["live_unit_at"].replace("Requires=", "X=")), "Requires=")
    check("ordering", lambda t: t.update(live_unit_at=t["live_unit_at"].replace("live_config.py --check", "live_config.py noop")), "no ExecStartPre running")
    check("stop_window", lambda t: t.update(live_unit_at=t["live_unit_at"].replace("TimeoutStopSec=25",
                                                                              "TimeoutStopSec=5")), "close-out")
    check("bundled", lambda t: t.update(workflow=t["workflow"].replace("preflight.sh", "gone.sh")), "preflight.sh")
    check("coupling", lambda t: t.update(env=t["env"].replace("RELAY_ORDER_LIVE=0", "RELAY_ORDER_LIVE=1")), "demo host")
    check("notify_refs", lambda t: t.update(live_unit_at=t["live_unit_at"].replace(
        "toyquant-notify@%n.service", "somebody-else@%n.service")), "not the notifier template")
    # The section too: systemd reads `OnFailure=` only in [Unit], and the guard unit carried it in [Service] for a year
    # with the alarm silently ignored (measured 2026-12-12).
    check("notify_refs", lambda t: t.update(guard_unit=t["guard_unit"].replace(
        "OnFailure=toyquant-notify@%n.service\n", "").replace(
        "[Service]\n", "[Service]\nOnFailure=toyquant-notify@%n.service\n")), "sits in [Service]")
    # The needrestart exemption: Ubuntu 24.04 restarts affected services after an unattended upgrade, so the drop-in must
    # exclude every toyquant-* unit, add only that key and be installed and shipped.
    check("needrestart", lambda t: t.update(needrestart_conf=t["needrestart_conf"].replace(
        "qr(^toyquant-)", "qr(^other-)")), "does not set an override_rc")
    check("needrestart", lambda t: t.update(needrestart_conf=t["needrestart_conf"].replace(
        "$nrconf{override_rc}->{", "$nrconf{override_rc} = {")), "whole override_rc")
    check("needrestart", lambda t: t.update(bootstrap=t["bootstrap"].replace(
        "/etc/needrestart/conf.d/toyquant.conf", "/tmp/toyquant.conf")), "never installs")
    check("needrestart", lambda t: t.update(workflow=t["workflow"].replace(
        "deploy/needrestart/toyquant.conf", "deploy/needrestart/gone.conf")), "never packages")
    # Alert triage is one command over a durable archive: the notifier writes it, the reader reads it, the workflow ships
    # it, the dispatcher saves it, and a read skips the host self-tests. Each link is a defect the others cannot see.
    check("alert_triage", lambda t: t.update(notify_py=t["notify_py"].replace("alerts.jsonl", "mail.log")),
          "does not write alerts.jsonl")
    check("alert_triage", lambda t: t.update(notify_py=t["notify_py"].replace(
        "/var/lib/toyquant/notify", "/tmp/notify")), "do not share")
    check("alert_triage", lambda t: t.update(alert_triage=t["alert_triage"].replace("alerts.jsonl", "mail.log")),
          "does not read alerts.jsonl")
    check("alert_triage", lambda t: t.update(ops_workflow=t["ops_workflow"].replace(
        "deploy/alert_triage.py", "deploy/gone.py")), "never ships")
    check("alert_triage", lambda t: t.update(ops_remote=t["ops_remote"].replace(
        "toyquant-alert-triage.py", "/tmp/gone.py")), "does not run toyquant-alert-triage.py")
    check("alert_triage", lambda t: t.update(workflow=t["workflow"].replace(
        "deploy/alert_triage.py", "deploy/gone.py")), "never packages")
    check("alert_triage", lambda t: t.update(dispatcher=t["dispatcher"].replace(
        "cmd_triage", "cmd_gone")), "no triage verb")
    check("alert_triage", lambda t: t.update(predeploy=t["predeploy"].replace(
        "alert_triage.py --self-test", "true")), "never self-tests")
    check("alert_triage", lambda t: t.update(predeploy=t["predeploy"].replace(
        "read-only dispatch", "full dispatch")), "no read-only path")
    # The record's path: a template that writes one under `/var/lib` needs the unit to declare that directory, and a path
    # under the program's own tree is refused outright because the next deploy replaces it.
    check("state_dir", lambda t: t.update(live_unit_at=t["live_unit_at"].replace("StateDirectory=toyquant\n", "")),
          "declares no StateDirectory")
    check("state_dir", lambda t: t.update(live_yaml=t["live_yaml"].replace(
        "/var/lib/toyquant/live", "/opt/toyquant/live")), "replaced by the next deploy")
    # `--ops record` reads the file the session writes: a drifted path is an action reading a file nothing produces, and
    # a record action with no seat form answers only for seat 1.
    check("record_path", lambda t: t.update(ops_remote=t["ops_remote"].replace(
        "RECORD=/var/lib/toyquant/live_orders.csv", "RECORD=/var/lib/toyquant/orders.csv")), "does not read")
    check("record_path", lambda t: t.update(ops_remote=t["ops_remote"].replace(
        "if [ -n \"${SEAT:-}\" ]; then RECORD=\"/var/lib/toyquant/live-${SEAT}_orders.csv\"; fi\n", "")),
          "does not aim at a seat")
    check("record_path", lambda t: t.update(live_yaml=t["live_yaml"].replace(
        "  record_orders: /var/lib/toyquant/live\n", "")), "names no `engine.record_orders`")
    # A preflight whose failure is a message rather than a verdict: measured 2026-11-27, two deploys printed
    # `preflight: FAIL nothing listens on 127.0.0.1:8765` and both were green. Both halves are refused -- the unguarded
    # call, and a guard that prints and then carries on to the report, which is the same thing with more words.
    check("preflight_fatal", lambda t: t.update(activate=t["activate"].replace(
        "if ! bash \"$REPO_DIR/deploy/preflight.sh\"", "bash \"$REPO_DIR/deploy/preflight.sh\"")),
        "runs the preflight unguarded")
    check("preflight_fatal", lambda t: t.update(activate=t["activate"].replace("  exit 1\n", "")),
          "prints its failure and carries on")
    # The other half: exiting without restoring the previous binary leaves the 12:30 timer to start the release that just
    # failed its own check, and a rollback that restarted the session between windows would open one outside the hours.
    check("preflight_fatal", lambda t: t.update(activate=t["activate"].replace(
        "  bash \"$REPO_DIR/deploy/rollback.sh\" --refuse \"$RELEASE\" --no-restart\n", "")),
        "without putting the previous binary back")
    check("preflight_fatal", lambda t: t.update(activate=t["activate"].replace(" --no-restart", "")),
          "missing --no-restart")
    # A gate that says "not tonight" must not be a failed unit: `ExecCondition` skips it, `ExecStartPre` fails it.
    check("gate_condition", lambda t: t.update(live_unit_at=t["live_unit_at"].replace(
        "ExecCondition=/usr/bin/python3 /opt/toyquant/tools/live/liquidity_gate.py",
        "ExecStartPre=/usr/bin/python3 /opt/toyquant/tools/live/liquidity_gate.py")),
        "must be an `ExecCondition=`")
    # The ordering defect this rule was written for: the preflight before the relay's restart, which is what a stopped
    # host fails on. Dropping the restart line is the smallest edit that reproduces it.
    check("deploy_order", lambda t: t.update(activate=t["activate"].replace(
        "systemctl start toyquant-relay\n", "")), "without starting the relay")
    # The other half: a redeploy that restarts the engine is the thing the rule refuses.
    check("deploy_order", lambda t: t.update(workflow=t["workflow"] + "sudo systemctl restart toyquant-live\n"),
          "must not restart a session that may hold")
    # Cut 1 of the deploy card: an activation that checks health and never rolls back, and a workflow that cannot see the
    # latch. Both are the defect the card names, and the second is what an immediate re-dispatch looks like.
    check("rollback_latch", lambda t: t.update(activate=t["activate"].replace("rollback.sh", "something.sh")),
          "never rolls back")
    check("rollback_latch", lambda t: t.update(workflow=t["workflow"].replace("reverted_release", "elsewhere")),
          "never reads")
    # Cut 2: an allowlist wider than the card's six, and a light path that copies the program.
    check("light_path", lambda t: t.update(release_path=t["release_path"].replace('"config/", ', "")),
          "does not carry")
    check("light_path", lambda t: t.update(workflow=t["workflow"].replace("run: rsync config",
                                                                         "run: rsync config toy_quant")),
          "touches")
    # The ops action had the same defect, and it is the way an operator starts a stopped host: the rule reads both.
    check("deploy_order", lambda t: t.update(ops_remote=t["ops_remote"].replace(
        "sudo systemctl restart toyquant-relay\n", "", 1)), "runs the preflight before restarting the relay")
    # A reload that is trusted rather than asked: the bootstrap drops its `LoadState` question.
    check("unit_reload", lambda t: t.update(bootstrap=t["bootstrap"].replace(
        "LoadState", "SomethingElse")), "never asks whether the manager loaded")
    # A quote inside the single-quoted script: the deploy that exited 1 with no output at all.
    check("ssh_quoting", lambda t: t.update(workflow=t["workflow"].replace(
        "echo hello", "echo it's broken")), "single quote")
    # The control-plane patrol: shipped, armed, zoned, and reading the unit's own gate lines.
    check("gate_patrol", lambda t: t.update(workflow=t["workflow"].replace("deploy/gate_patrol.py", "")), "does not ship")
    check("gate_patrol", lambda t: t.update(bootstrap=t["bootstrap"].replace(
        "systemctl enable --now toyquant-gate-patrol.timer", "")), "install and enable")
    check("gate_patrol", lambda t: t.update(patrol_timer=t["patrol_timer"].replace(" UTC", "")), "host's clock")
    check("gate_patrol", lambda t: t.update(bootstrap=t["bootstrap"].replace(
        "install -m 0644 deploy/toyquant-gate-patrol.service /etc/systemd/system/\n", "")), "and not its service")
    check("gate_patrol", lambda t: t.update(patrol_unit=t["patrol_unit"].replace("gate_patrol.py", "other.py")),
          "does not run")
    check("gate_patrol", lambda t: t.update(patrol_script=t["patrol_script"].replace("ExecCondition=", "")),
          "single-sourced")
    check("gate_patrol", lambda t: t.update(patrol_script=t["patrol_script"].replace("apply=now", "")), "apply=now")
    # S8-7: the scheduled seat has no timer clock -- the script consults the schedule and both callers use the script.
    check("timer_schedule_exclusion", lambda t: t.update(window_timers=t["window_timers"].replace(
        "grep -qE '^schedule:'", "grep -qE '^noschedule:'")), "does not consult")
    check("timer_schedule_exclusion", lambda t: t.update(bootstrap=t["bootstrap"].replace(
        "bash \"$REPO_DIR/deploy/window_timers.sh\" \"$seat\"", "")), "bootstrap_server.sh")
    check("timer_schedule_exclusion", lambda t: t.update(ops_remote=t["ops_remote"].replace(
        "/tmp/toyquant-window-timers.sh", "/tmp/something-else.sh")), "--ops seat")
    # The SIGHUP sidecar's three names: the seat the engine reads and the directory the unit's own user can write.
    check("schedule_sidecar", lambda t: t.update(live_unit_at=t["live_unit_at"].replace(
        "Environment=TOYQUANT_SEAT=%i", "")), "does not set `Environment=TOYQUANT_SEAT=%i`")
    check("schedule_sidecar", lambda t: t.update(reload_config=t["reload_config"].replace(
        "STATE_DIR=${STATE_DIR:-/var/lib/toyquant}", "STATE_DIR=${STATE_DIR:-/tmp}")),
        "outside the unit's StateDirectory")
    check("schedule_sidecar", lambda t: t.update(live_unit_at=t["live_unit_at"].replace(
        "ExecReload=", "XExecReload=")), "does not run deploy/reload_config.sh")
    # The health check's input: a unit that names no runtime state has nothing to compare a schedule against, and one
    # that writes it outside its StateDirectory cannot write it at all.
    check("schedule_sidecar", lambda t: t.update(live_unit_at=t["live_unit_at"].replace(
        "--runtime-json=", "--runtime-jsonX=")), "no `--runtime-json")
    check("schedule_sidecar", lambda t: t.update(live_unit_at=t["live_unit_at"].replace(
        "/var/lib/toyquant/runtime-%i.json", "/tmp/runtime-%i.json")), "outside its StateDirectory")
    # The preflight's own engine run dialling the real order endpoint: it takes the relay's single client.
    check("preflight_isolation", lambda t: t.update(preflight=t["preflight"].replace(
        "--venue-endpoint=127.0.0.1:1", "--venue-endpoint=127.0.0.1:8766")), "single client")
    # The report's clock: a host-local timer fires inside a window that crosses the host's midnight.
    check("report_clock", lambda t: t.update(report_timer=t["report_timer"].replace("16:15:00 UTC", "00:15:00")),
          "host's own clock")
    check("report_clock", lambda t: t.update(daily_report=t["daily_report"].replace('"--until"', '"-n"')),
          "rolling `--since -24h`")
    check("report_clock", lambda t: t.update(report_timer=t["report_timer"].replace(" UTC", "")),
          "deploy/toyquant-report.timer fires on the host's own clock")
    # The calendar's daily fetch is a clock too: a timer without a zone fires at whatever the host's clock says.
    check("report_clock", lambda t: t.update(calendar_timer=t["calendar_timer"].replace(" UTC", "")),
          "deploy/toyquant-calendar.timer fires on the host's own clock")
    # A timer that is packaged and named but never installed: the bootstrap's unit loop looked for `.timer.service`.
    check("timer_install", lambda t: t.update(bootstrap=t["bootstrap"].replace(
        "for unit in toyquant-window-start@ toyquant-window-stop@; do install \"$unit.timer\"; done\n", "")),
        "no loop over `toyquant-window-start@ toyquant-window-stop@`")
    # The sandbox: a report unit that writes a file behind `ProtectSystem=strict` and does not name it. Measured
    # 2026-11-27, the first live window's ledger row was never written for exactly this reason.
    check("report_sandbox", lambda t: t.update(report_unit=t["report_unit"].replace("ReadWritePaths", "X")),
          "no `ReadWritePaths=`")
    check("report_sandbox", lambda t: t.update(report_unit=t["report_unit"].replace("data/runtime", "data/elsewhere")),
          "and not /opt/toyquant/data/runtime")
    check("report_sandbox", lambda t: t.update(daily_report=t["daily_report"].replace("data/runtime", "data/x")),
          "one of the two moved")
    # 2027-01-02: the report mail syncs to the notifier's `.last` state; the unit must grant that path and the key
    # must be the `.report` kind (a `.service` key would read as a failure alert).
    check("report_sandbox", lambda t: t.update(report_unit=t["report_unit"].replace(
        "StateDirectory=toyquant\n", "")), "grants no writable path")
    check("report_sandbox", lambda t: t.update(daily_report=t["daily_report"].replace(
        "toyquant-report.service.report", "toyquant-report.service")), "no `.report` key")
    # The identity half: the report reads a journal the service account cannot see on its own.
    check("report_identity", lambda t: t.update(report_unit=t["report_unit"].replace(
        "SupplementaryGroups=systemd-journal\n", "")), "SupplementaryGroups=systemd-journal")
    check("report_identity", lambda t: t.update(bootstrap=t["bootstrap"].replace(
        "usermod -aG systemd-journal", "usermod")), "does not `usermod -aG systemd-journal`")
    # The deploy's start and the state the rewrite leaves behind: dropping the line is the smallest edit that
    # reproduces five red deploys in a row (measured 2026-11-27).
    # The ordering and the state clear moved into `deploy/activate.sh`; both rules read that file now.
    check("deploy_order", lambda t: t.update(activate=t["activate"].replace(
        "wait_for_ports.sh", "nothing.sh")), "without waiting for the sockets")
    check("deploy_start", lambda t: t.update(activate=t["activate"].replace(
        "systemctl reset-failed toyquant-relay toyquant-live || true\n", "")), "without clearing its state first")
    check("seat_template", lambda t: t.update(live_unit_at=t["live_unit_at"].replace(
        "/etc/toyquant/live-%i.yaml", "/etc/toyquant/live.yaml")),
          "does not name /etc/toyquant/live-%i.yaml")
    check("seat_template", lambda t: t.update(seat_env_example=t["seat_env_example"].replace(
        "RELAY_ORDER_LISTEN", "RELAY_ORDER_PORT")), "does not set RELAY_ORDER_LISTEN")
    check("seat_template", lambda t: t.update(seat_env_example=t["seat_env_example"] +
                                              "TOYQUANT_API_KEY=k\n"), "carries a credential")
    check("seat_template", lambda t: t.update(relay_unit_at=t["relay_unit_at"].replace(
        "EnvironmentFile=/etc/toyquant/live.env\nEnvironmentFile=/etc/toyquant/live-%i.env\n",
        "EnvironmentFile=/etc/toyquant/live-%i.env\n")), "instead of the shared credentials")
    # The calendar: a gate on one unit and not the other, a host file nothing seeds, and a row the reader refuses --
    # the three ways a calendar is present and protects nothing.
    check("calendar", lambda t: t.update(live_unit_at=t["live_unit_at"].replace("calendar_gate.py", "nothing.py")),
          "never runs the calendar gate")
    check("calendar", lambda t: t.update(bootstrap=t["bootstrap"].replace("calendar.yaml", "elsewhere")),
          "never seeds")
    check("calendar", lambda t: t.update(calendar=t["calendar"].replace("    date: 2026-12-10\n", "")),
          "reader accepts")
    # The ops action: an action offered in the choices and a case that runs another script is a dispatch that prints
    # nothing and exits 0 -- the shape a round trip reads as "the host is fine".
    check("ops_actions", lambda t: t.update(ops_remote=t["ops_remote"].replace(
        "toyquant-seat-inventory.sh", "nothing.sh")), "does not run seat_inventory.sh")
    # GitHub's per-step expression limit: the inline body that crossed it on 2026-12-01 made every dispatch a 422.
    check("ops_step_ceiling", lambda t: t.update(ops_workflow=t["ops_workflow"].replace(
        "          ssh host 'bash /tmp/toyquant-ops-remote.sh'\n",
        "          ssh host '" + "x" * 22000 + "'\n")), "expression limit")
    # Phase 2 (lane B): the v2 reload path and the D8 stop assumptions. Each defect is caught by its own rule.
    check("schedule_sidecar", lambda t: t.update(reload_config=t["reload_config"].replace(
        "--write-reload", "--write-schedule")), "write-reload")
    check("schedule_sidecar", lambda t: t.update(reload_config=t["reload_config"].replace(
        "kill -HUP", "true")), "never signals the engine")
    check("schedule_sidecar", lambda t: t.update(reload_config=t["reload_config"].replace("--owner-go", "")),
          "--owner-go")
    check("schedule_sidecar", lambda t: t.update(reload_config=t["reload_config"].replace(
        "MainPID", "PidGuess")), "MainPID")
    check("schedule_sidecar", lambda t: t.update(ops_workflow=t["ops_workflow"].replace(
        "- reload-config\n", "")), "reload-config action")
    check("schedule_sidecar", lambda t: t.update(ops_remote=t["ops_remote"].replace(
        "toyquant-reload-config.sh", "nothing.sh")), "does not run the tracked reload_config.sh")
    check("schedule_sidecar", lambda t: t.update(ops_remote=t["ops_remote"].replace(
        "--owner-go \"$OWNER_GO\" --mode \"$MODE\"", "")), "--owner-go/--mode")
    check("bundled", lambda t: t.update(workflow=t["workflow"].replace(
        " install deploy/reload_config.sh;", "")), "reload_config.sh")
    check("schedule_sidecar", lambda t: t.update(patrol_script=t["patrol_script"] + "# version=2\n"),
          "v2 sidecar")
    check("ops_actions", lambda t: t.update(ops_remote=t["ops_remote"].replace(
        "  reload-config)", "  reload-x)")), "reload-config")
    # D8: a clean stop is cancel-only by default; only the split switches decide, and a reload never flattens.
    check("stop_close_out", lambda t: t.update(app_config=t["app_config"].replace(
        "close_out_on_stop = false", "close_out_on_stop = true")), "close_out_on_stop")
    check("stop_close_out", lambda t: t.update(app_config=t["app_config"].replace(
        "close_out_on_boundary = true", "close_out_on_boundary = false")), "close_out_on_boundary")
    check("stop_close_out", lambda t: t.update(application=t["application"].replace(
        "close_out_on_stop_requested", "close_out")), "close_out_on_stop_requested")
    check("stop_close_out", lambda t: t.update(l2_session=t["l2_session"].replace(
        "close_out_on_boundary_requested(cfg_, from_reload)", "close_out_on_boundary_requested(cfg_, false)")),
          "from_reload")
    check("stop_close_out", lambda t: t.update(ops_remote=t["ops_remote"].replace(
        "  echo hold\n  probe pending; probe position\n", "  echo hold\n  probe pending\n")),
          "does not print the position and pending")
    check("stop_close_out", lambda t: t.update(ops_remote=t["ops_remote"].replace(
        "  echo hold\n  probe pending; probe position\n", "  echo hold\n  flatten now\n  probe pending; probe position\n")),
          "stop branch flattens")
    # Phase 3 (stateless Exchange-SSOT start): each link of the adopted-start chain has a defect the others cannot see.
    check("phase3_adopt", lambda t: t.update(relay_py=t["relay_py"].replace("PENDING_INST", "PENDING")),
          "does not answer both PENDING_INST and POSITION_FULL")
    check("phase3_adopt", lambda t: t.update(reload_config=t["reload_config"].replace("config_version", "x")),
          "config_version")
    check("phase3_adopt", lambda t: t.update(workflow=t["workflow"].replace("config/seats", "config/other")),
          "config/seats")
    check("rollback_latch", lambda t: t.update(rollback=t["rollback"].replace("--seat", "x")),
          "no `--seat`")
    check("phase3_adopt", lambda t: t.update(relay_py=t["relay_py"].replace('row.get("instId") != inst_id', "False")),
          "does not filter rows by instId")
    check("phase3_adopt", lambda t: t.update(live_venue_driver_cpp=t["live_venue_driver_cpp"].replace(
        "position-over-bound", "x")), "over-bound")
    check("phase3_adopt", lambda t: t.update(live_venue_driver_cpp=t["live_venue_driver_cpp"].replace(
        "refresh_pending_inst", "x")), "instrument-scoped pending")
    check("phase3_adopt", lambda t: t.update(application=t["application"].replace("halted_lock_present", "x")),
          "HALTED lock")
    check("phase3_adopt", lambda t: t.update(app_config_h=t["app_config_h"].replace('"refuse"', '"drain"')),
          "starting_position=flat / adopt_over_cap=refuse")
    check("phase3_adopt", lambda t: t.update(live_config=t["live_config"].replace(
        "engine.adopt_over_cap=drain", "x")), "adopted-start couplings")
    check("phase3_adopt", lambda t: t.update(ops_remote=t["ops_remote"].replace("rg_starting_position", "x")),
          "adopted route")
    check("phase3_adopt", lambda t: t.update(start_seat=t["start_seat"].replace("adopted_precheck", "x")),
          "no adopted-start precheck")
    check("phase3_adopt", lambda t: t.update(verify_seat=t["verify_seat"].replace("starting_position_mode", "x")),
          "adoption markers")
    check("phase3_adopt", lambda t: t.update(health_schedule=t["health_schedule"].replace("adopted_drain", "x")),
          "adopted-drain")
    del defects
    print(f"check_deploy self-test OK ({len(RULES)} rule(s), each on a defect and on the clean copy)")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("root", nargs="?", default=str(Path(__file__).resolve().parents[2]),
                        help="the repository root (default: the tree this file is in)")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    problems = evaluate(read_tree(args.root))
    for problem in problems:
        print(f"check_deploy: {problem}", file=sys.stderr)
    if problems:
        print(f"check_deploy: {len(problems)} problem(s)", file=sys.stderr)
        return 1
    print(f"check_deploy: OK ({len(RULES)} rule(s) over {len(FILES)} files)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
