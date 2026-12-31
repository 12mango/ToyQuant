#!/usr/bin/env python3
"""Turn the live configuration into the engine's command line, and refuse anything it does not know.

The live settings live in `config/live.yaml`, which is ignored: a symbol list and a size are a trading decision, and a
public repository has no business carrying one. `config/live.example.yaml` is the tracked template, and it holds nothing
but the demo endpoint and a size that costs almost nothing.

This tool exists so the template is not a second copy of the flags that nothing reads. It parses the small subset of
YAML the file uses -- `key: value` pairs, one level of `section:` nesting, `#` comments -- and prints the flags the engine
takes, refusing an unknown key by name rather than ignoring it: a typo in a live config that is silently dropped is a run
that trades something other than what its file says.

Usage:
    python3 tools/live/live_config.py --flags config/live.yaml
    python3 tools/live/live_config.py --check config/live.example.yaml
"""

import argparse
import hashlib
import json
import os
import shutil
import sys
from datetime import datetime, timezone
from pathlib import Path

# The one declaration of what a live file may carry. `config/params_schema.yaml` is generated from the C++ defaults, the
# parse branches and `config/param_registry.json`, and this reader trusts that file at run time: the allowlist, the
# flags, the switch set, the required keys, the positional order and the live couplings are all derived from it below,
# rather than written a second time here. The host runs this tool with a bare `python3`, so the generated file is read by
# the small subset parser below instead of PyYAML; `tools/gate/check_params.py --schema` parses the same file with
# PyYAML and compares the two readings, so a parser that drifts is a red gate rather than a live file that suddenly
# reads differently.
#
# Why the keys are what they are, kept beside the reader that must not lose the reason:
#
#   * `engine.ws_seconds` bounds the session's own life: a live window started at the open with `ws_seconds: 7200` ends
#     itself at the close and exits 0, and `Restart=on-failure` then leaves it down. The engine's `wind_down_*` is the
#     gentler half of the same end.
#   * `engine.pause_ticks_per_second` and `engine.pause_bps_per_second` are one halt on two rulers, and the engine
#     refuses a command line that names both; a seat file carries one or the other, never both (6 ticks a second is
#     31.6 bps/s on UP and 9 bps/s on a 1.5-bps-tick contract).
#   * `engine.reduce_only_exit` is the wind-down's closing leg as a reduce-only taker: the exit policy, not a size. The
#     seat that measured it is NES's (2026-12-01: +3.07 bps on the settled line against the passive walk).
#   * `engine.record_orders` is the per-order record -- a submission's `ts` and its ack's `ts` are the round trip, and
#     without them a window leaves one summary line and no distribution (Tier 1 #8, 2026-11-28). It is an absolute path
#     prefix the service account writes; the engine appends `_orders.csv`.
#   * `engine.live_orders` makes the venue a socket instead of the in-process matcher, and `link.venue_*` are part of it:
#     the engine refuses them without it (`--venue-endpoint ... part of --live-orders`), and on a host that is a unit
#     that exits 1 and is restarted every five seconds. Missing this key was the third deploy's failure (2026-11-27),
#     with both relay sockets listening and nothing to place an order with.
#   * `engine.order_burst` is the burst bucket beside the rate. It became reachable from this file on 2026-11-28, when
#     the order-budget card named it as one of the four values the next window needs.
#   * `engine.starting_cash` is US dollars or the one word `venue`, which reads the account's equity at start and
#     therefore needs `engine.live_orders` -- a rehearsal has no account to ask.
#   * `link.snapshot_out` is in the engine's flags but refused in a live file: this reader always emits a `ws` command
#     line, and a `ws` session reconciles against the venue, not against a snapshot's clock (2026-11-27).
#
# The authority rows are what make a delegation visible: `--set` writes exactly the rows whose `live_tunable` is true.
# `AGENT_KEYS` is the `AGENT_TUNABLE` rows (the instrument's own: a debounce, a ladder cap, a latency, the session's own
# length). `OWNER_DELEGATED` is an `OWNER_ONLY` row the owner has handed over -- the order-budget trio on 2026-11-28,
# the clip and the ceiling on 2026-11-30 (`w50b`: ten contracts into fifty, `--extra-layers=1`, a 160 USD cap), and the
# brake, which is a *derived* boundary (`k * Cap_eff * sigma_win <= L_stop <= beta_eq * E`) rather than a tuning knob.
# Undoing a delegation is one edit to that row's `live_tunable`; a key added later is denied until the row says so.

def _schema_path() -> Path:
    """The schema this reader runs on. In the tree it is `config/params_schema.yaml` beside the reader; the ops workflow
    ships the reader to `/tmp` and the schema to `/tmp/toyquant-params-schema.yaml`, named by TOYQUANT_LIVE_SCHEMA
    (measured 2026-12-06: `parents[2]` on `/tmp/toyquant-live-config.py` raised IndexError and broke `set-key` and the
    `arm-seat` check); the deployed `/opt/toyquant` copy is the last fallback."""
    named = os.environ.get("TOYQUANT_LIVE_SCHEMA", "").strip()
    if named:
        return Path(named)
    here = Path(__file__).resolve()
    for parent in here.parents:
        candidate = parent / "config" / "params_schema.yaml"
        if candidate.exists():
            return candidate
    deployed = Path("/opt/toyquant/config/params_schema.yaml")
    if deployed.exists():
        return deployed
    raise SystemExit(f"live_config: cannot find config/params_schema.yaml from {here}; name TOYQUANT_LIVE_SCHEMA")


SCHEMA_PATH = _schema_path()


def _pair(key):
    """`engine.order_size` -> the `(section, key)` pair the live file parses into."""
    section, _, name = key.partition(".")
    return (section, name)


def _truthy(value):
    return str(value).strip().lower() in ("true", "yes", "on", "1")


def _schema_value(text):
    """One `field: value  # comment` value: a quote-aware comment cut, then a JSON string unquoted if it is one."""
    out = []
    quote = None
    escaped = False
    for index, char in enumerate(text):
        if quote:
            out.append(char)
            if escaped:
                escaped = False
            elif char == "\\":
                escaped = True
            elif char == quote:
                quote = None
            continue
        if char in "\"'":
            quote = char
            out.append(char)
            continue
        # A `#` inside a quoted evidence_ref is data; a `#` after whitespace is the generator's source comment.
        if char == "#" and (index == 0 or text[index - 1] in " \t"):
            break
        out.append(char)
    value = "".join(out).strip()
    if len(value) >= 2 and value[0] == '"' and value[-1] == '"':
        try:
            return json.loads(value)
        except ValueError:
            return value[1:-1]
    if len(value) >= 2 and value[0] == "'" and value[-1] == "'":
        return value[1:-1]
    return value


def load_schema(text=None, source=None):
    """The generated schema's rows, keyed by `section.name`; a shape this reader cannot read exits naming the file.

    The host has python3 and no PyYAML, and this file is generated: one row a key at two spaces, one `field: value` at
    four. That is the whole format read here; a hand-written nested document is refused by line rather than guessed at.
    """
    source = source or str(SCHEMA_PATH)
    if text is None:
        try:
            text = SCHEMA_PATH.read_text(encoding="utf-8")
        except OSError as error:
            raise SystemExit(f"live_config: cannot read the parameter schema {source}: {error}")
    rows = {}
    current = None
    in_params = False
    for number, raw in enumerate(text.splitlines(), start=1):
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        indent = len(raw) - len(raw.lstrip(" "))
        if indent == 0:
            in_params = stripped == "params:"
            current = None
            continue
        if not in_params:
            continue
        if indent == 2 and stripped.endswith(":"):
            key = stripped[:-1].strip()
            if not key or key in rows:
                raise SystemExit(f"live_config: {source}:{number}: bad or duplicate key {key!r}")
            rows[key] = {}
            current = key
            continue
        if indent == 4 and ":" in stripped and current is not None:
            field, _, value = stripped.partition(":")
            rows[current][field.strip()] = _schema_value(value)
            continue
        if indent > 4:
            continue  # a nested mapping this reader does not need (the generator writes ranges inline)
        raise SystemExit(f"live_config: {source}:{number}: cannot read {stripped!r}")
    if not rows:
        raise SystemExit(f"live_config: {source} declares no parameters")
    for key, row in rows.items():
        if row.get("name") != key:
            raise SystemExit(f"live_config: {source}: {key}: name is {row.get('name')!r}")
        missing = [field for field in ("type", "group", "live_tunable", "live_required", "flag", "authority")
                   if field not in row]
        if missing:
            raise SystemExit(f"live_config: {source}: {key}: missing {', '.join(missing)}")
        for field in ("live_tunable", "live_required"):
            if row[field] not in ("true", "false"):
                raise SystemExit(f"live_config: {source}: {key}: {field} is {row[field]!r}, not true/false")
            row[field] = row[field] == "true"
        if "position" in row:
            try:
                row["position"] = int(row["position"])
            except ValueError:
                raise SystemExit(f"live_config: {source}: {key}: position is {row['position']!r}, not an integer")
    return rows


def derive(rows):
    """The runtime structures from the schema rows: the allowlist and everything `parse`/`validate`/`--set` consult."""
    flags = {}
    switches = set()
    agent_keys = set()
    owner_delegated = set()
    ws_refused = {}
    requires = {}
    required_with = {}
    positionals = []
    for key, row in rows.items():
        section, dot, name = key.partition(".")
        if not dot or not section or not name:
            raise SystemExit(f"live_config: schema key {key!r} is not `section.name`")
        pair = (section, name)
        flags[pair] = row["flag"]
        if row["type"] == "boolean":
            switches.add(pair)
        if row["authority"] == "AGENT_TUNABLE":
            agent_keys.add(key)
        if row["authority"] == "OWNER_ONLY" and row["live_tunable"]:
            owner_delegated.add(key)
        if row.get("live_refused"):
            ws_refused[pair] = row["live_refused"]
        if row.get("requires"):
            requires[key] = row["requires"]
        if row.get("required_with"):
            required_with[key] = row["required_with"]
        if row["flag"] == "":
            positionals.append((row.get("position"), pair))
    positions = sorted(position for position, _ in positionals)
    if positions != list(range(1, len(positionals) + 1)):
        raise SystemExit(f"live_config: schema: the positional positions are {positions}, not 1..{len(positionals)}")
    positional_all = tuple(pair for _, pair in sorted(positionals))
    for key, dependency in list(requires.items()) + list(required_with.items()):
        if dependency not in rows:
            raise SystemExit(f"live_config: schema: {key} names {dependency}, which is not a parameter")
    required = tuple(pair for pair in positional_all if rows[f"{pair[0]}.{pair[1]}"]["live_required"]) + \
        tuple(sorted(_pair(key) for key in rows if _pair(key) not in positional_all and rows[key]["live_required"]))
    return {
        "flags": flags,
        "switches": switches,
        "agent_keys": agent_keys,
        "owner_delegated": owner_delegated,
        "settable": {key for key, row in rows.items() if row["live_tunable"]},
        "positional": positional_all,
        "positional_optional": tuple(pair for pair in positional_all if pair not in required),
        "required": required,
        "ws_refused": ws_refused,
        "requires": requires,
        "required_with": required_with,
    }


SCHEMA_ROWS = load_schema()
_DERIVED = derive(SCHEMA_ROWS)
FLAGS = _DERIVED["flags"]
SWITCHES = _DERIVED["switches"]
AGENT_KEYS = _DERIVED["agent_keys"]
OWNER_DELEGATED = _DERIVED["owner_delegated"]
# What `--set` may change: the instrument's own keys and the ones the owner delegated. Anything else is refused by name.
SETTABLE = _DERIVED["settable"]

# Engine-decouple Phase A: keys the registry marks deprecated (currently inventory_shift_ticks). `--set` refuses them by
# name with the deprecation reason, and the conflict lint refuses a profile that carries one.
DEPRECATED = frozenset(key for key, row in SCHEMA_ROWS.items() if row.get("okx_status") == "deprecated")

# The keys that are positional in `ws` mode, in the order the engine reads them (`position` in the schema): the relay's
# market-data endpoint, the symbol, then the strategy, and -- only when the file names them -- the clip scale and the
# queue model. `REQUIRED` is the subset a live file must carry at all.
POSITIONAL = tuple(pair for pair in _DERIVED["positional"] if pair in _DERIVED["required"])
POSITIONAL_OPTIONAL = _DERIVED["positional_optional"]
REQUIRED = _DERIVED["required"]
# The couplings the engine enforces, carried by the schema rows (`live_refused`, `requires`, `required_with`).
WS_REFUSED = _DERIVED["ws_refused"]
REQUIRES = _DERIVED["requires"]
REQUIRED_WITH = _DERIVED["required_with"]

# A profile that writes a default value must produce the same command line as one that omits it: the engine treats
# 0 (usd_cap_k/aging_add_stop_s/clip_taper_p) and `hard` (aging_add_stop_mode) as off/default, so the reader does not
# emit them. This keeps a defaults-writing profile from handing the engine an argv that differs from the arm it names.
DEFAULT_OFF = {("engine", "usd_cap_k"): "zero", ("engine", "aging_add_stop_s"): "zero",
               ("engine", "clip_taper_p"): "zero", ("engine", "aging_add_stop_mode"): "hard",
               # research/up-live-keys: the promoted clocks/budget/skew and per-profile s/e are skipped at their
               # defaults so a defaults-writing profile gives the same argv as one that omits them.
               ("engine", "aging_add_stop_clock"): "wall", ("engine", "aging_budget_clock"): "wall",
               ("engine", "aging_budget_tick_scale"): "linear",
               ("engine", "aging_add_stop_tick_scale"): "empty",
               ("engine", "aging_budget_u_s"): "zero", ("engine", "aging_budget_taper_min"): "zero",
               ("engine", "aging_budget_taper_p"): "number:2.0",
               ("engine", "aging_activity_short_s"): "number:60.0",
               ("engine", "aging_activity_median_s"): "number:900.0",
               ("engine", "aging_activity_lo"): "number:0.25",
               ("engine", "aging_activity_hi"): "number:4.0",
               ("engine", "aging_add_stop_max_s"): "number:1800.0",
               ("engine", "as_skew_ticks"): "zero",
               ("engine", "usd_cap_stop_mult"): "number:1.8604651162790697",
               ("engine", "usd_cap_exposure_mult"): "number:7.720930232558141",
               # Phase 3 defaults: a profile that writes `starting_position: flat` / `adopt_over_cap: refuse` produces
               # the same argv as one that omits them; the engine's absent-flag defaults are these exact words.
               ("engine", "starting_position"): "flat", ("engine", "adopt_over_cap"): "refuse"}


def _off_value(name, value) -> bool:
    """Whether this key carries its default/off value (0 for the numerics, `hard`/`wall`/`linear`, or the exact
    numeric default the engine holds when the flag is absent)."""
    rule = DEFAULT_OFF.get(name)
    if rule is None:
        return False
    text = str(value).strip()
    if rule == "zero":
        try:
            return float(text) == 0.0
        except ValueError:
            return False
    if rule == "empty":
        return text == ""
    if rule.startswith("number:"):
        try:
            return float(text) == float(rule[len("number:"):])
        except ValueError:
            return False
    return text == rule


def _positive(values, pair) -> bool:
    """A numeric key is 'on' when present and > 0 (a missing/zero key is off)."""
    try:
        return float(str(values.get(pair, "0")).strip()) > 0.0
    except ValueError:
        return False


def _window_minutes(session: str, source="<text>") -> int:
    """`session_HHMM` -> the window's start in UTC minutes; a malformed name is refused where it is read."""
    stamp = session[len("session_"):] if session.startswith("session_") else ""
    if len(stamp) != 4 or not stamp.isdigit():
        raise ValueError(f"{source}: {session!r} is not `session_HHMM` (the window's start, e.g. session_1230)")
    hours, minutes = int(stamp[:2]), int(stamp[2:])
    if hours > 23 or minutes > 59:
        raise ValueError(f"{source}: {session!r} names no UTC clock")
    return hours * 60 + minutes


def resolve_window(values, now=None):
    """The live file at the current UTC clock: the base with the matching session's overrides applied.

    A per-session sizing is a `window_overrides:` section in the seat's profile: each key is
    `<session_HHMM>.<engine key>`, naming the window's start and the flag it replaces (e.g.
    `session_1230.order_size: 200000000`). The latest session whose start is not after the current UTC minute wins;
    before the first one the base file stands. One live file and one render stay, and the size is resolved at the
    unit's start, so a restart inside the same window gets the same size.
    """
    base = {pair: value for pair, value in values.items() if pair[0] != "window_overrides"}
    windows = {}
    for (section, key), value in values.items():
        if section != "window_overrides":
            continue
        session, _, engine_key = key.partition(".")
        windows.setdefault(session, {})[engine_key] = value
    if not windows:
        return base
    if now is None:
        now = datetime.now(timezone.utc)
    now_minutes = now.hour * 60 + now.minute
    eligible = [session for session in windows if _window_minutes(session) <= now_minutes]
    if not eligible:
        return base
    chosen = max(eligible, key=_window_minutes)
    merged = dict(base)
    for engine_key, value in windows[chosen].items():
        merged[("engine", engine_key)] = value
    return merged


def parse(text, source="<text>"):
    """The (section, key) -> value mapping, or a `ValueError` naming the line."""
    values = {}
    section = ""
    for number, raw in enumerate(text.splitlines(), start=1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        key, colon, value = line.partition(":")
        if not colon:
            raise ValueError(f"{source}:{number}: '{line}' is not `key: value`")
        key = key.strip()
        value = value.strip().strip('"').strip("'")
        if not value:
            section = key
            continue
        if section == "schedule":
            # A schedule row: `<row name>: <HH:MM>-<HH:MM> <mode> <clip units> <cap units> <spread ticks> <skew bps>`.
            # The row's parameters are the engine's own units (the same the --order-size/--inventory-limit flags take);
            # the tiling is validated in `flags` so a gap is refused where the file is read, not on the host.
            if key not in FLAGS and not key.startswith("schedule_"):
                values[("schedule", key)] = value
                continue
        if section == "window_overrides":
            session, dot, engine_key = key.partition(".")
            if not dot or not session.startswith("session_") or not engine_key:
                raise ValueError(f"{source}:{number}: '{key}' is not `<session_HHMM>.<engine key>` under "
                                 f"window_overrides")
            _window_minutes(session, source)
            if ("engine", engine_key) not in FLAGS:
                raise ValueError(f"{source}:{number}: '{engine_key}' is not a live setting this engine takes")
            values[("window_overrides", key)] = value
            continue
        name = (section, key)
        if name not in FLAGS:
            where = f"{section}.{key}" if section else key
            raise ValueError(f"{source}:{number}: '{where}' is not a live setting this engine takes")
        values[name] = value
    missing = [f"{section_name}.{key}" for section_name, key in REQUIRED if (section_name, key) not in values]
    if missing:
        raise ValueError(f"{source}: missing {', '.join(missing)}")
    return values


def validate(values, source="<text>"):
    """The couplings the engine enforces, checked where the file is read rather than on the host.

    The rows' `live_refused`, `requires` and `required_with` fields are the declarations; this function is the evaluator.
    `--venue-endpoint` and its three neighbours are *part of* `--live-orders`: the engine refuses them without it, and on a
    host that refusal is a unit that exits 1 and is restarted every five seconds. Measured 2026-11-27, the third deploy:
    both relay sockets listening, `ExecMainStatus=1`, `MainPID=0`, and the sentence that explained it sitting in the
    journal unread because nothing in the report quoted the program's own words. One refusal here is cheaper than that.
    """
    live = _truthy(values.get(("engine", "live_orders"), "false"))
    refused = [f"{section}.{key}" for (section, key) in WS_REFUSED if (section, key) in values]
    if refused:
        pair = next(name for name in WS_REFUSED if f"{name[0]}.{name[1]}" in refused)
        raise ValueError(f"{source}: {', '.join(refused)} cannot be part of a live file: {WS_REFUSED[pair]}")
    named = []
    for key, dependency in REQUIRES.items():
        if _pair(key) not in values:
            continue
        dep_row = SCHEMA_ROWS.get(dependency, {})
        dep_value = values.get(_pair(dependency))
        # A boolean dependency is 'on' when truthy (the venue leg); a numeric one (usd_cap_k -> target_notional_usd)
        # is satisfied when > 0; any other only when present. A 0/off dependent key does not demand its dependency.
        if dep_row.get("type") == "boolean":
            satisfied = _truthy(dep_value if dep_value is not None else "false")
        elif dep_row.get("type") in ("number", "integer"):
            try:
                satisfied = float(str(dep_value).strip()) > 0.0 if dep_value is not None else False
            except ValueError:
                satisfied = False
        else:
            satisfied = dep_value is not None
        dependent_row = SCHEMA_ROWS.get(key, {})
        if dependent_row.get("type") in ("number", "integer"):
            try:
                if float(str(values.get(_pair(key), "0")).strip()) <= 0.0:
                    continue
            except ValueError:
                pass
        if not satisfied:
            named.append(key)
    if named:
        dependency = REQUIRES[named[0]]
        dep_row = SCHEMA_ROWS.get(dependency, {})
        if dep_row.get("type") in ("number", "integer"):
            raise ValueError(f"{source}: {', '.join(named)} needs {dependency} > 0 (part of "
                             f"{FLAGS[_pair(dependency)]}): add `{dependency}: <value>`, or remove {', '.join(named)}")
        raise ValueError(f"{source}: {', '.join(named)} is part of {FLAGS[_pair(dependency)]}: add `{dependency}: true`, "
                         f"or remove the venue keys (the engine refuses an endpoint that reaches no venue)")
    for dependency in dict.fromkeys(REQUIRED_WITH.values()):
        if not _truthy(values.get(_pair(dependency), "false")):
            continue
        missing = [key for key, need in REQUIRED_WITH.items() if need == dependency and _pair(key) not in values]
        if missing:
            raise ValueError(f"{source}: {dependency} needs {', '.join(missing)}: the relay's order channel is named, "
                             f"not guessed, and the adapter's own cap is the limit ADR 0005 decision 4 asks for")
    # The opening balance is US dollars, or the one word `venue` -- which makes the engine read it off the account at
    # start instead of from this file. Refused here rather than on the host, where it is a unit that exits 1 and is
    # restarted: the engine's own sentence would be the first line of a journal nobody reads.
    cash = values.get(("engine", "starting_cash"))
    if cash is not None:
        word = cash.strip().lower()
        if word == "venue":
            if not live:
                raise ValueError(f"{source}: engine.starting_cash is `venue`, which reads the account's equity -- and "
                                 f"that needs engine.live_orders: true (a rehearsal has no account to ask)")
        else:
            try:
                positive = float(word) > 0.0
            except ValueError:
                positive = False
            if not positive:
                raise ValueError(f"{source}: engine.starting_cash is US dollars or `venue` (the account's own equity "
                                 f"at start); '{cash}' is neither")
    # Phase 3 (stateless Exchange-SSOT start): `starting_position: venue-adopted` needs the live order leg and the
    # venue's own equity as the opening basis -- refused here so a seat file that names it without either dies at
    # `--check` (the unit's ExecStartPre) instead of in a restart loop on the host. `adopt_over_cap: drain` is
    # owner-only and only means something with the adopted start; it is never a default and never automatic.
    start_pos = values.get(("engine", "starting_position"))
    if start_pos is not None and str(start_pos).strip() not in ("flat", "venue-adopted"):
        raise ValueError(f"{source}: engine.starting_position must be flat or venue-adopted, got {start_pos!r}")
    over_cap = values.get(("engine", "adopt_over_cap"))
    if over_cap is not None and str(over_cap).strip() not in ("refuse", "drain"):
        raise ValueError(f"{source}: engine.adopt_over_cap must be refuse or drain, got {over_cap!r}")
    if start_pos is not None and str(start_pos).strip() == "venue-adopted":
        if not live:
            raise ValueError(f"{source}: engine.starting_position=venue-adopted adopts the venue's position at start, "
                             f"which needs engine.live_orders: true (a rehearsal has no account to adopt from)")
        if str(cash or "").strip().lower() != "venue":
            raise ValueError(f"{source}: engine.starting_position=venue-adopted opens the ledger on the venue's own "
                             f"equity read at adoption, so it needs engine.starting_cash: venue")
    if over_cap is not None and str(over_cap).strip() == "drain":
        if start_pos is None or str(start_pos).strip() != "venue-adopted":
            raise ValueError(f"{source}: engine.adopt_over_cap=drain only applies to "
                             f"engine.starting_position: venue-adopted; a flat start never adopts a position to drain")
    # The record's prefix is a path the service account writes, so it is absolute: a relative one would land in the unit's
    # WorkingDirectory, which is the program's own directory and is replaced by the next deploy -- so the record would be
    # deleted by the deploy that was supposed to preserve it.
    record = values.get(("engine", "record_orders"))
    if record is not None and not record.strip().startswith("/"):
        raise ValueError(f"{source}: engine.record_orders is a path prefix the session writes, so it is absolute "
                         f"('/var/lib/toyquant/live'); '{record}' is not")
    # The schedule block's tiling is validated **here**, not only in `flags()`: `--check` is the unit's ExecStartPre and
    # the deploy's profile gate, and a gapped table that passes there fails at ExecStart (the unit exits 1 into a restart
    # loop) one round trip later. Measured 2026-12-08: a gap between two rows passed `--check` and was refused only by
    # `--flags`.
    if any(section == "schedule" for section, _ in values):
        rows = schedule_rows(values)
        # D2: a row's sixth field is the A-S time-decay skew in bps. A live seat has no finite-session clock (the
        # --session-start/--wind-down-end pair is replay-CLI only), so a non-zero row skew needs the constant-tau
        # switch; otherwise the engine refuses the command at ExecStart (a restart loop) and the row would be inert.
        if any(float(row[6]) > 0.0 for row in rows) and not _truthy(values.get(("engine", "as_skew_steady"), "false")):
            raise ValueError(f"{source}: a schedule row with skew > 0 activates the A-S time-decay skew; a live seat "
                             f"needs engine.as_skew_steady: true (the finite-session clock is replay-CLI only), or skew "
                             f"0 on every row")
    # A schedule and the ws length are two window mechanisms, and a seat that carried both would end its own 24/7
    # session in the middle of a scheduled ACTIVE row: the schedule owns the clock, `ws_seconds` ends the process.
    if any(section == "schedule" for section, _ in values) and ("engine", "ws_seconds") in values:
        raise ValueError(f"{source}: engine.ws_seconds and the schedule block are two window mechanisms; a scheduled "
                         f"seat's clock is its schedule, so it cannot also end its own session")
    # One halt on two rulers: the engine refuses a command line naming both, so a seat file carrying both positive
    # values would pass `--check` and die at ExecStart (a restart loop). Refuse it where the file is read; a zero on
    # the unused ruler is the engine's off sentinel and does not name a second ruler.
    pause_ticks = values.get(("engine", "pause_ticks_per_second"))
    pause_bps = values.get(("engine", "pause_bps_per_second"))
    if pause_ticks is not None and pause_bps is not None:
        try:
            both_positive = float(pause_ticks) > 0.0 and float(pause_bps) > 0.0
        except ValueError:
            both_positive = False
        if both_positive:
            raise ValueError(f"{source}: engine.pause_ticks_per_second and engine.pause_bps_per_second are one halt "
                             f"on two rulers: name one, because the engine refuses a command line that names both")
    # Chain 1 live-enablement keys (ops/up-live-usd-cap): the numeric arms are non-negative, the soft-age mode is an
    # allowlist, and a usd_cap_k seat declares its linked envelope (stop = s*K*N0, exposure = e*K*N0 within 0.01) --
    # refused here, where the unit's ExecStartPre and the install/profile gate read the file, not on the host.
    for name in ("engine.usd_cap_k", "engine.aging_add_stop_s", "engine.clip_taper_p"):
        if _pair(name) in values:
            try:
                numeric = float(str(values[_pair(name)]).strip())
            except ValueError:
                raise ValueError(f"{source}: {name} is a number, got {values[_pair(name)]!r}")
            if numeric < 0.0:
                raise ValueError(f"{source}: {name} must not be negative (0 = off), got {values[_pair(name)]!r}")
            if name == "engine.clip_taper_p" and numeric > 8.0:
                raise ValueError(f"{source}: {name} must be at most 8 (the engine refuses a larger taper exponent), "
                                 f"got {values[_pair(name)]!r}")
    mode = values.get(("engine", "aging_add_stop_mode"))
    if mode is not None:
        if str(mode).strip() not in ("hard", "soft"):
            raise ValueError(f"{source}: engine.aging_add_stop_mode must be hard or soft, got {mode!r}")
        if str(mode).strip() == "soft":
            for name in ("engine.aging_add_stop_s", "engine.clip_taper_p"):
                try:
                    positive = float(str(values.get(_pair(name), "0")).strip()) > 0.0
                except ValueError:
                    positive = False
                if not positive:
                    raise ValueError(f"{source}: engine.aging_add_stop_mode=soft needs {name} > 0 "
                                     f"(the age threshold and the taper exponent)")
    # research/up-live-keys: the promoted NES-native clocks, activity clock, position-time budget and tick-scaled
    # A-S ruler.  Refused here (ExecStartPre / install gate) rather than on the host, where a unit exits 1 into a
    # restart loop: values and enums, the parent each parameter needs, the quote distance the tick clocks read, and
    # the budget's position cap.
    def _number(key, default=None):
        raw = values.get(_pair(key), default)
        if raw is None:
            return None
        try:
            return float(str(raw).strip())
        except ValueError:
            raise ValueError(f"{source}: {key} is a number, got {raw!r}")

    def _text(key):
        raw = values.get(_pair(key))
        return None if raw is None else str(raw).strip()

    s = _number("engine.usd_cap_stop_mult", 32.0 / 17.20)
    e = _number("engine.usd_cap_exposure_mult", 132.8 / 17.20)
    # s/e are "named" only when they differ from the 1x anchor default: a profile that writes the default values is
    # the same as one that omits them (the reader skips the default flags and the engine holds the same numbers).
    stop_mult_given = ("engine", "usd_cap_stop_mult") in values and abs(s - 32.0 / 17.20) > 1e-12
    exposure_mult_given = ("engine", "usd_cap_exposure_mult") in values and abs(e - 132.8 / 17.20) > 1e-12
    if not (s > 0.0):
        raise ValueError(f"{source}: engine.usd_cap_stop_mult is the linked stop ratio s and must be > 0, got {s!r}")
    if not (e > 0.0):
        raise ValueError(f"{source}: engine.usd_cap_exposure_mult is the linked exposure ratio e and must be > 0, "
                         f"got {e!r}")
    for key, floor, label in (("engine.aging_budget_u_s", 0.0, "non-negative"),
                              ("engine.aging_budget_taper_min", 0.0, "non-negative"),
                              ("engine.as_skew_ticks", 0.0, "non-negative")):
        value = _number(key, 0.0)
        if floor == 0.0 and value < 0.0:
            raise ValueError(f"{source}: {key} must be {label}, got {values.get(_pair(key))!r}")
    for key in ("engine.aging_budget_taper_p", "engine.aging_activity_short_s", "engine.aging_activity_median_s",
                "engine.aging_activity_lo", "engine.aging_activity_hi", "engine.aging_add_stop_max_s"):
        default = {"engine.aging_budget_taper_p": 2.0, "engine.aging_activity_short_s": 60.0,
                   "engine.aging_activity_median_s": 900.0, "engine.aging_activity_lo": 0.25,
                   "engine.aging_activity_hi": 4.0, "engine.aging_add_stop_max_s": 1800.0}[key]
        value = _number(key, default)
        if not (value > 0.0):
            raise ValueError(f"{source}: {key} must be positive, got {values.get(_pair(key))!r}")
    aging_stop_clock = _text("engine.aging_add_stop_clock") or "wall"
    if aging_stop_clock not in ("wall", "activity"):
        raise ValueError(f"{source}: engine.aging_add_stop_clock must be wall or activity, got {aging_stop_clock!r}")
    budget_clock = _text("engine.aging_budget_clock") or "wall"
    if budget_clock not in ("wall", "tick", "activity"):
        raise ValueError(f"{source}: engine.aging_budget_clock must be wall, tick or activity, got {budget_clock!r}")
    budget_tick_scale = _text("engine.aging_budget_tick_scale") or "linear"
    if budget_tick_scale not in ("linear", "sqrt"):
        raise ValueError(f"{source}: engine.aging_budget_tick_scale must be linear or sqrt, got {budget_tick_scale!r}")
    aging_tick_scale = _text("engine.aging_add_stop_tick_scale") or ""
    if aging_tick_scale not in ("", "linear", "sqrt"):
        raise ValueError(f"{source}: engine.aging_add_stop_tick_scale must be linear or sqrt, got {aging_tick_scale!r}")
    activity_used = aging_stop_clock == "activity" or (budget_clock == "activity" and _number("engine.aging_budget_u_s", 0.0) > 0.0)
    activity_keys = ("engine.aging_activity_short_s", "engine.aging_activity_median_s", "engine.aging_activity_lo",
                     "engine.aging_activity_hi")
    activity_defaults = {"engine.aging_activity_short_s": 60.0, "engine.aging_activity_median_s": 900.0,
                         "engine.aging_activity_lo": 0.25, "engine.aging_activity_hi": 4.0}
    activity_given = [key for key in activity_keys
                      if _pair(key) in values and abs(_number(key, activity_defaults[key]) - activity_defaults[key]) > 1e-12]
    if activity_given and not activity_used:
        raise ValueError(f"{source}: {', '.join(activity_given)} configure an activity clock; name "
                         f"engine.aging_budget_clock: activity or engine.aging_add_stop_clock: activity")
    short_s = _number("engine.aging_activity_short_s", 60.0)
    median_s = _number("engine.aging_activity_median_s", 900.0)
    if median_s < short_s:
        raise ValueError(f"{source}: engine.aging_activity_median_s ({median_s:g}) must be >= "
                         f"engine.aging_activity_short_s ({short_s:g})")
    lo = _number("engine.aging_activity_lo", 0.25)
    hi = _number("engine.aging_activity_hi", 4.0)
    if hi < lo:
        raise ValueError(f"{source}: engine.aging_activity_hi ({hi:g}) must be >= engine.aging_activity_lo ({lo:g})")
    quote_distance = _number("engine.quote_distance_bps", 0.0)
    budget_u = _number("engine.aging_budget_u_s", 0.0)
    budget_param_keys = ("engine.aging_budget_taper_p", "engine.aging_budget_taper_min", "engine.aging_budget_clock",
                         "engine.aging_budget_tick_scale")
    budget_given = []
    if ("engine", "aging_budget_taper_p") in values and abs(_number("engine.aging_budget_taper_p", 2.0) - 2.0) > 1e-12:
        budget_given.append("engine.aging_budget_taper_p")
    if ("engine", "aging_budget_taper_min") in values and abs(_number("engine.aging_budget_taper_min", 0.0)) > 1e-12:
        budget_given.append("engine.aging_budget_taper_min")
    if ("engine", "aging_budget_clock") in values and _text("engine.aging_budget_clock") not in (None, "", "wall"):
        budget_given.append("engine.aging_budget_clock")
    if ("engine", "aging_budget_tick_scale") in values and _text("engine.aging_budget_tick_scale") not in (None, "", "linear"):
        budget_given.append("engine.aging_budget_tick_scale")
    if budget_given and not (budget_u > 0.0):
        raise ValueError(f"{source}: {', '.join(budget_given)} need engine.aging_budget_u_s > 0 (the budget size; "
                         f"0 = off)")
    if budget_u > 0.0:
        if not (quote_distance > 0.0) and budget_clock == "tick":
            raise ValueError(f"{source}: engine.aging_budget_clock=tick needs engine.quote_distance_bps > 0 as its "
                             f"d_target")
        if budget_clock != "tick" and budget_tick_scale != "linear":
            raise ValueError(f"{source}: engine.aging_budget_tick_scale only applies with "
                             f"engine.aging_budget_clock: tick")
        if _number("engine.aging_budget_taper_min", 0.0) > 1.0e9:
            raise ValueError(f"{source}: engine.aging_budget_taper_min is a contract count floor and must be small")
        cap_named = (_number("engine.target_notional_usd", 0.0) > 0.0 or
                     _number("engine.inventory_limit", 0.0) > 0.0 or
                     any(section == "schedule" for section, _ in values))
        if not cap_named:
            raise ValueError(f"{source}: engine.aging_budget_u_s needs a position cap to normalize u=|position|/"
                             f"risk_limit(): name engine.target_notional_usd > 0, engine.inventory_limit > 0 or a "
                             f"schedule row")
    aging_stop = _number("engine.aging_add_stop_s", 0.0)
    max_s = _number("engine.aging_add_stop_max_s", 1800.0)
    if aging_stop_clock == "activity" and aging_tick_scale:
        raise ValueError(f"{source}: engine.aging_add_stop_clock=activity and engine.aging_add_stop_tick_scale are two "
                         f"aging clocks; name one")
    if aging_stop_clock == "activity" and not (aging_stop > 0.0):
        raise ValueError(f"{source}: engine.aging_add_stop_clock=activity needs engine.aging_add_stop_s > 0 (the "
                         f"threshold the clock feeds)")
    if aging_tick_scale:
        if not (aging_stop > 0.0):
            raise ValueError(f"{source}: engine.aging_add_stop_tick_scale needs engine.aging_add_stop_s > 0 as its "
                             f"base window tau0")
        if not (quote_distance > 0.0):
            raise ValueError(f"{source}: engine.aging_add_stop_tick_scale needs engine.quote_distance_bps > 0 as its "
                             f"d_target")
        if max_s < aging_stop:
            raise ValueError(f"{source}: engine.aging_add_stop_max_s ({max_s:g}) must be at least "
                             f"engine.aging_add_stop_s ({aging_stop:g}) when engine.aging_add_stop_tick_scale is set")
    if max_s <= 60.0:
        raise ValueError(f"{source}: engine.aging_add_stop_max_s must exceed the 60 s diffusion floor, got {max_s:g}")
    skew_ticks = _number("engine.as_skew_ticks", 0.0)
    if skew_ticks > 0.0:
        if not _truthy(values.get(("engine", "as_skew_steady"), "false")):
            raise ValueError(f"{source}: engine.as_skew_ticks needs a clock: engine.as_skew_steady: true (the 24/7 "
                             f"constant tau; a live file has no session-start/wind-down pair)")
    usd_cap = values.get(("engine", "usd_cap_k"))
    k = 0.0
    if usd_cap is not None:
        try:
            k = float(str(usd_cap).strip())
        except ValueError:
            k = 0.0
    if k > 0.0:
        n0 = float(str(values.get(("engine", "target_notional_usd"), "0")).strip())
        l_max = k * n0
        want_stop, want_cap = s * l_max, e * l_max
        for key, want, formula in (("engine.kill_switch_loss_usd", want_stop, "s*K*N0"),
                                   ("engine.max_exposure_usd", want_cap, "e*K*N0")):
            raw = values.get(_pair(key))
            if raw is None:
                raise ValueError(f"{source}: engine.usd_cap_k={k:g} needs {key} = {formula} = {want:.2f} "
                                 f"(K={k:g}, N0={n0:.2f}); a live profile declares both linked limits")
            try:
                declared = float(str(raw).strip())
            except ValueError:
                raise ValueError(f"{source}: {key} is a number, got {raw!r}")
            if abs(declared - want) > 0.01:
                raise ValueError(f"{source}: {key}={declared:.2f} disagrees with engine.usd_cap_k={k:g}: "
                                 f"{formula} = {want:.2f} (K={k:g}, N0={n0:.2f}, "
                                 f"{'s' if formula.startswith('s') else 'e'}={s if formula.startswith('s') else e:g}); "
                                 f"must match within 0.01")
    elif stop_mult_given or exposure_mult_given:
        raise ValueError(f"{source}: engine.usd_cap_stop_mult/engine.usd_cap_exposure_mult configure "
                         f"engine.usd_cap_k and need engine.usd_cap_k > 0")
    return values


SCHEDULE_MODES = ("active", "reduce_only", "wind_down", "standby")


def profile_conflicts(values, source="<text>"):
    """Engine-decouple Phase A conflict lint: errors, warnings and annotations for a parsed live profile.

    The rules are calibrated so the four legal profiles (`up_v2_c1` 42, `up_v2_c2` 49, `nes_v1` 39, `nes_v2` 38) pass
    with **zero errors and zero warnings**; inert/legal-by-convention pairs are returned as annotations, not warnings:
      * A rulers: `quote_distance_bps` + `base_spread_ticks` is the parser's own refusal (hard error); `delta0_spread`
        + `quote_distance_bps` is a silent override (error); `delta0_spread` + `base_spread_ticks` is legal on NES
        (`base_spread_ticks` is the cold-start/tiling convention, delta0 takes precedence) -> annotation.
      * USD cap: under `usd_cap_k>0` the reader omits `--inventory-limit` and `L0_ct(P)` overrides the schedule-row
        caps; the repo placeholder `inventory_limit: 500000000` (50 ct = unlimited) is inert -> annotation; any other
        inventory_limit is a silently ignored cap -> error. `max_exposure_usd` is a declared ceiling, not a position
        cap -> annotation.
      * `reduce_only_exit: true` without `wind_down_end`+`wind_down_skew_minutes` is cold/inert (engine warning only;
        legal nes_v1 carries it) -> annotation, never error/warning. `wind_down_skew_ticks` with reduce_only_exit is
        inert -> annotation.
      * `inventory_shift_ticks` is deprecated (legacy inventory_aware_l2 only; active_l2 refuses it) -> error.
      * Parser-refused rulers/pairs (pause ticks+bps, jump rulers, extra_layers+max_depth_ratio, q_med without
        own_share, own_share without target_notional, depth_ladder_max without max_depth_ratio) -> errors.
      * Overlapping guards (`l5_guard` + depth-depletion trio) and a min>=max spread dead band -> warnings.
    """
    errors, warnings, notes = [], [], []

    def pair(name):
        section, _, key = name.partition(".")
        return (section, key)

    def present(name):
        return pair(name) in values

    def num(name, default=0.0):
        raw = values.get(pair(name))
        if raw is None:
            return default
        try:
            return float(str(raw).strip())
        except ValueError:
            return default

    def txt(name, default=""):
        raw = values.get(pair(name))
        return default if raw is None else str(raw).strip()

    def on(name):
        return txt(name, "").lower() in ("true", "yes", "on", "1")

    def note(message):
        notes.append(f"{source}: {message}")

    def err(message):
        errors.append(f"{source}: {message}")

    def warn(message):
        warnings.append(f"{source}: {message}")

    # --- A rulers -------------------------------------------------------------------------------------------
    quote = present("engine.quote_distance_bps")
    base = present("engine.base_spread_ticks")
    delta0 = on("engine.delta0_spread")
    if quote and base:
        err("engine.quote_distance_bps and engine.base_spread_ticks set one A distance in two units; the engine refuses "
            "the pair -- name one")
    if delta0 and quote:
        err("engine.delta0_spread and engine.quote_distance_bps are two A rulers; delta0 silently takes precedence -- "
            "name one")
    if delta0 and base:
        note("engine.base_spread_ticks is the cold-start/tiling convention on NES; engine.delta0_spread takes precedence "
             "(legal, inert for the quote width)")
    if quote and not base:
        note("A ruler: engine.quote_distance_bps (max(2, round(bps/tick_bps)) ticks; schedule-row spread stays tiling)")
    # --- halt / jump rulers ---------------------------------------------------------------------------------
    if num("engine.pause_ticks_per_second", 0.0) > 0.0 and num("engine.pause_bps_per_second", 0.0) > 0.0:
        err("engine.pause_ticks_per_second and engine.pause_bps_per_second are one halt in two units; name one")
    jump_rulers = sum(1 for name in ("engine.jump_ticks", "engine.jump_bps", "engine.jump_bps_per_tick")
                      if num(name, 0.0) > 0.0)
    if jump_rulers > 1:
        err("engine.jump_ticks / engine.jump_bps / engine.jump_bps_per_tick are one trigger on three rulers; name one")
    # The tick-regime-hardening rulers (2026-12-26): each has a tick-count form and a physical bps form, and naming
    # both leaves the run silently reading one. A profile that carries a tick-count form without its bps form is
    # legal (the live 0.0001 profiles do) and only becomes a problem at a tick change, which is the audit's subject.
    if num("engine.refresh_price_ticks", 0.0) > 0.0 and num("engine.refresh_price_bps", 0.0) > 0.0:
        err("engine.refresh_price_ticks and engine.refresh_price_bps are one refresh threshold in two units; name one")
    if num("engine.as_skew_vol_scale_ref", 0.0) > 0.0 and num("engine.as_skew_vol_scale_ref_bps", 0.0) > 0.0:
        err("engine.as_skew_vol_scale_ref and engine.as_skew_vol_scale_ref_bps are one volatility reference in two "
            "units; name one")
    # --- ladder / share / guard pairs -----------------------------------------------------------------------
    if num("engine.extra_layers", 0.0) > 0.0 and num("engine.max_depth_ratio", 0.0) > 0.0:
        err("engine.extra_layers and engine.max_depth_ratio both build a ladder; the engine refuses the pair")
    if present("engine.depth_ladder_max") and num("engine.depth_ladder_max", 0.0) > 0.0 and \
            num("engine.max_depth_ratio", 0.0) <= 0.0:
        err("engine.depth_ladder_max sets the rungs of engine.max_depth_ratio and needs max_depth_ratio > 0")
    if num("engine.own_share_cap", 0.0) > 0.0 and num("engine.target_notional_usd", 0.0) <= 0.0:
        err("engine.own_share_cap needs engine.target_notional_usd > 0")
    if present("engine.q_med_window_sec") and abs(num("engine.q_med_window_sec", 60.0) - 60.0) > 1e-12 and \
            num("engine.own_share_cap", 0.0) <= 0.0:
        err("engine.q_med_window_sec configures engine.own_share_cap and needs own_share_cap > 0")
    # --- deprecated key -------------------------------------------------------------------------------------
    for name in sorted(DEPRECATED):
        if present(name):
            err(f"{name} is deprecated: active_l2 refuses it (legacy inventory_aware_l2 only); remove it from the profile "
                f"({SCHEMA_ROWS[name].get('reopen_conditions', 'see registry')})")
    # --- USD cap placeholders and the declared ceiling ------------------------------------------------------
    k = num("engine.usd_cap_k", 0.0)
    if k > 0.0:
        if present("engine.inventory_limit"):
            limit = num("engine.inventory_limit", 0.0)
            if abs(limit - 500000000.0) < 1e-6:
                note("engine.inventory_limit=500000000 is the inert placeholder under usd_cap_k (reader omits "
                     "--inventory-limit; L0_ct(P) is the position cap)")
            else:
                err(f"engine.inventory_limit={limit:g} is ignored under usd_cap_k={k:g} (the reader omits it and "
                    f"L0_ct(P) is the cap); remove it or use the 500000000 placeholder")
        if any(section == "schedule" for section, _ in values):
            note("schedule-row clip/cap fields are inert under usd_cap_k (L0_ct(P) and the USD clip override them)")
        if present("engine.usd_cap_stop_mult") or present("engine.usd_cap_exposure_mult"):
            s = num("engine.usd_cap_stop_mult", 32.0 / 17.20)
            e = num("engine.usd_cap_exposure_mult", 132.8 / 17.20)
            note(f"native per-profile ruler s={s:g}, e={e:g}: stop={s * k * num('engine.target_notional_usd', 0.0):.2f}, "
                 f"exposure={e * k * num('engine.target_notional_usd', 0.0):.2f} (linked to K*N0; manifest/share/policy "
                 f"must be re-derived for this exposure)")
    elif present("engine.inventory_limit") and num("engine.inventory_limit", 0.0) > 0.0:
        note("engine.inventory_limit is the active contract cap (usd_cap_k off)")
    if present("engine.max_exposure_usd"):
        note("engine.max_exposure_usd is the declared exposure ceiling (survival bound + session limit), not a position "
             "cap; the position cap is L0_ct(P) under usd_cap_k")
    # --- cold / inert wind-down and reduce-only --------------------------------------------------------------
    winddown = (present("engine.wind_down_end") and txt("engine.wind_down_end") not in ("", "00:00")
                and num("engine.wind_down_skew_minutes", 0.0) > 0.0)
    if on("engine.reduce_only_exit"):
        if winddown:
            note("engine.reduce_only_exit is active: the wind-down closes reduce-only at the touch (taker path)")
        else:
            note("engine.reduce_only_exit is cold/inert without a wind-down clock (wind_down_end + "
                 "wind_down_skew_minutes); legal in nes_v1, engine only warns")
    if present("engine.wind_down_skew_ticks") and on("engine.reduce_only_exit") and winddown:
        note("engine.wind_down_skew_ticks is inert while reduce_only_exit is on (the taker path replaces the walk)")
    # --- overlapping guards / dead-band warnings -------------------------------------------------------------
    if on("engine.l5_guard") and num("engine.depth_depletion_pct", 0.0) > 0.0 and \
            num("engine.depth_depletion_ticks", 0.0) > 0.0 and num("engine.depth_depletion_ttl_ms", 0.0) > 0.0:
        warn("engine.l5_guard and the depth_depletion trio both retreat/silence the add side; arm one D guard, not two")
    if num("engine.min_spread_ticks", 0.0) > 0.0 and num("engine.max_spread_ticks", 0.0) > 0.0 and \
            num("engine.min_spread_ticks", 0.0) >= num("engine.max_spread_ticks", 0.0):
        warn("engine.min_spread_ticks >= engine.max_spread_ticks is an empty quoting band")
    if num("engine.dyn_budget_hi", 2.0) != 2.0 or num("engine.dyn_budget_lo", 0.25) != 0.25 or \
            num("engine.dyn_budget_vol_ref_bps", 25.94) != 25.94:
        if not on("engine.dyn_budget"):
            warn("engine.dyn_budget_hi/lo/vol_ref_bps are parameters of engine.dyn_budget and are inert while it is off")
    return {"errors": errors, "warnings": warnings, "annotations": notes}


def _clock_minutes(text: str) -> int:
    hour, _, minute = text.partition(":")
    if not hour.isdigit() or not minute.isdigit() or not (0 <= int(hour) <= 24):
        raise ValueError(f"schedule: {text!r} is not HH:MM")
    total = int(hour) * 60 + int(minute)
    if total > 24 * 60 or (total == 24 * 60 and minute != "00"):
        raise ValueError(f"schedule: {text!r} is past 24:00")
    return total


def schedule_rows(values) -> list[tuple[int, int, str, str]]:
    """The schedule rows, sorted, validated as a tiling of the UTC day; a gap or overlap is refused by name."""
    rows = []
    for (section, name), spec in values.items():
        if section != "schedule":
            continue
        parts = spec.split()
        if len(parts) != 6:
            raise ValueError(f"schedule.{name}: expected `<start>-<stop> <mode> <clip> <cap> <spread> <skew>`, "
                             f"got {spec!r}")
        span, mode, clip, cap, spread, skew = parts
        start_text, _, stop_text = span.partition("-")
        start, stop = _clock_minutes(start_text), _clock_minutes(stop_text)
        if stop <= start:
            raise ValueError(f"schedule.{name}: {span!r} does not go forward (24:00 is the day's end)")
        if mode not in SCHEDULE_MODES:
            raise ValueError(f"schedule.{name}: mode {mode!r} is not one of {', '.join(SCHEDULE_MODES)}")
        for label, value in (("clip", clip), ("cap", cap), ("spread", spread), ("skew", skew)):
            try:
                number = float(value)
            except ValueError:
                raise ValueError(f"schedule.{name}: {label} {value!r} is not a number")
            if number < 0:
                raise ValueError(f"schedule.{name}: {label} {value} is negative")
        rows.append((start, stop, mode, clip, cap, spread, skew))
    rows.sort()
    if not rows:
        raise ValueError("schedule: the block is empty")
    if rows[0][0] != 0:
        raise ValueError(f"schedule: the day starts at {rows[0][0] // 60:02d}:{rows[0][0] % 60:02d}, "
                         f"not 00:00 -- a tiling must cover the UTC day from 00:00")
    for (start, stop, *a), (nstart, nstop, *b) in zip(rows, rows[1:]):
        if nstart != stop:
            raise ValueError(f"schedule: row {start // 60:02d}:{start % 60:02d}-{stop // 60:02d}:{stop % 60:02d} "
                             f"ends where the next starts at {nstart // 60:02d}:{nstart % 60:02d} -- a gap or overlap")
    if rows[-1][1] != 24 * 60:
        raise ValueError(f"schedule: the day ends at {rows[-1][1] // 60:02d}:{rows[-1][1] % 60:02d}, "
                         f"not 24:00 -- a tiling must cover the UTC day")
    return rows


def _flag_arguments(values, skip=()):
    """The `--name=value` flags the file carries, minus the keys the caller overrides (the schedule's sizes)."""
    arguments = []
    for name in sorted(FLAGS):
        if name not in values or name in POSITIONAL or name in POSITIONAL_OPTIONAL:
            continue
        if name in skip or _off_value(name, values[name]):
            continue
        value = values[name]
        if name in SWITCHES:
            if value.lower() in ("true", "yes", "on", "1"):
                arguments.append(FLAGS[name])
            continue
        arguments.append(f"{FLAGS[name]}={value}")
    return arguments


def schedule_serialized(rows) -> str:
    """The `--schedule=` argument for the rows: one implementation for the flags and the SIGHUP sidecar."""
    return ";".join(f"{s // 60:02d}:{s % 60:02d}-{e // 60:02d}:{e % 60:02d},{m},{c},{k},{sp},{sk}"
                    for s, e, m, c, k, sp, sk in rows)


def write_schedule(config_path: str, out_path: str) -> str:
    """Write the SIGHUP sidecar the engine swaps on `SIGHUP`: the schedule, its row count and its sha256, atomically."""
    values = parse(Path(config_path).read_text(), config_path)
    rows = schedule_rows(values) if any(section == "schedule" for section, _ in values) else []
    if not rows:
        raise ValueError(f"{config_path}: the config carries no schedule block to write")
    serialized = schedule_serialized(rows)
    digest = hashlib.sha256(serialized.encode()).hexdigest()
    out = Path(out_path)
    staging = out.with_suffix(out.suffix + ".tmp")
    staging.write_text(f"# written by live_config.py --write-schedule\nhash={digest}\nrows={len(rows)}\n"
                       f"schedule={serialized}\n")
    staging.replace(out)
    return f"live_config: wrote {out} rows={len(rows)} hash={digest[:12]}"


# ---------------------------------------------------------------------------------------------------------------
# Phase 2 (lane B, V2 §3.2): the v2 complete hot snapshot. `--write-reload` writes one versioned, hash-verified file
# carrying every hot key and the schedule table; the engine validates it whole-file and applies it at its safe point.
# The canonical payload text and hash are shared with `src/app/hot_config.cpp` so a no-op reload of the running config
# hashes equal and logs `status=nochange` instead of re-applying.
# ---------------------------------------------------------------------------------------------------------------
HOT_PAYLOAD_ORDER = ("rows", "schedule", "mode", "target_notional_usd", "usd_cap_k", "usd_cap_stop_mult",
                     "usd_cap_exposure_mult", "kill_switch_loss_usd", "max_exposure_usd", "inventory_limit",
                     "refresh_price_bps", "refresh_price_ticks", "as_skew_bps", "skew_limit", "linear_skew_off",
                     "as_skew_steady", "as_skew_vol_scale_ref_bps", "as_skew_inward_round")
HOT_ENGINE_KEYS = frozenset(HOT_PAYLOAD_ORDER[3:])       # the engine.* keys of the snapshot (schedule/mode are not yaml keys)
HOT_UPSIZE_FIELDS = ("target_notional_usd", "usd_cap_k", "kill_switch_loss_usd", "max_exposure_usd", "inventory_limit")
HOT_BOOL_FIELDS = frozenset(("linear_skew_off", "as_skew_steady", "as_skew_inward_round"))
HOT_INT_FIELDS = frozenset(("rows", "inventory_limit", "refresh_price_ticks", "skew_limit"))
REFRESH_DEFAULT_TICKS = 2  # the active_l2/flow factory's tick default when no refresh ruler is named


def canonical_number(value) -> str:
    """The one decimal spelling `hot_config.cpp`'s `%.15g` prints, so Python and C++ hash the same text."""
    number = float(value)
    if number == 0.0:
        return "0"
    return format(number, ".15g")


def _truthy_value(raw) -> bool:
    return str(raw).strip().lower() in ("true", "yes", "on", "1")


def hot_snapshot(values, mode="schedule", rows=None) -> dict:
    """The hot payload the yaml renders, in the canonical order: the effective values the engine held from its flags.

    The map is written to match `effective_hot_config_from_app_config` exactly for a yaml that renders flags, so the
    first `--write-reload` after a deploy is a no-op hash match rather than a phantom resize.
    """
    def raw(key):
        return values.get(("engine", key))

    def num(key, default=0.0):
        value = raw(key)
        if value is None:
            return float(default)
        try:
            return float(str(value).strip())
        except ValueError:
            raise ValueError(f"<hot>: engine.{key} is a number, got {value!r}")

    def flag(key):
        value = raw(key)
        return False if value is None else _truthy_value(value)

    if rows is None:
        rows = schedule_rows(values) if any(section == "schedule" for section, _ in values) else []
    if not rows:
        raise ValueError("the config carries no schedule block to write -- a v2 snapshot always carries the full hot table")
    n0 = num("target_notional_usd", 0.0)
    k = num("usd_cap_k", 0.0)
    s = num("usd_cap_stop_mult", 32.0 / 17.20)
    e = num("usd_cap_exposure_mult", 132.8 / 17.20)
    stop = num("kill_switch_loss_usd", 0.0)
    exposure = num("max_exposure_usd", 0.0)
    if k > 0.0:
        l_max = k * n0
        if raw("kill_switch_loss_usd") is None:
            stop = s * l_max
        if raw("max_exposure_usd") is None:
            exposure = e * l_max
        inv = 0  # the reader omits --inventory-limit under usd_cap_k, so the engine holds 0
    else:
        inv_raw = raw("inventory_limit")
        inv = int(round(float(str(inv_raw).strip()))) if inv_raw is not None else 0
    bps = num("refresh_price_bps", 0.0)
    if bps > 0.0:
        ticks = 0
    else:
        t_raw = raw("refresh_price_ticks")
        ticks = int(round(float(str(t_raw).strip()))) if t_raw is not None else 0
        if ticks <= 0:
            ticks = REFRESH_DEFAULT_TICKS
    serialized = schedule_serialized(rows)
    return {
        "rows": len(rows),
        "schedule": serialized,
        "mode": mode,
        "target_notional_usd": n0,
        "usd_cap_k": k,
        "usd_cap_stop_mult": s,
        "usd_cap_exposure_mult": e,
        "kill_switch_loss_usd": stop,
        "max_exposure_usd": exposure,
        "inventory_limit": inv,
        "refresh_price_bps": bps,
        "refresh_price_ticks": ticks,
        "as_skew_bps": num("as_skew_bps", 0.0),
        "skew_limit": int(round(num("skew_limit", 0.0))),
        "linear_skew_off": flag("linear_skew_off"),
        "as_skew_steady": flag("as_skew_steady"),
        "as_skew_vol_scale_ref_bps": num("as_skew_vol_scale_ref_bps", 0.0),
        "as_skew_inward_round": flag("as_skew_inward_round"),
    }


def _hot_field_text(name, value) -> str:
    if name in HOT_BOOL_FIELDS:
        return "true" if value else "false"
    if name in HOT_INT_FIELDS:
        return str(int(value))
    if isinstance(value, str):
        return value
    return canonical_number(value)


def hot_canonical_payload(snapshot: dict) -> str:
    return "".join(f"{name}={_hot_field_text(name, snapshot[name])}\n" for name in HOT_PAYLOAD_ORDER)


def hot_config_hash(snapshot: dict) -> str:
    return hashlib.sha256(hot_canonical_payload(snapshot).encode()).hexdigest()


def _read_reload_file(path: Path):
    """Parse a written sidecar's simple key=value lines (v1 or v2); None when the file is absent or unreadable."""
    try:
        text = Path(path).read_text()
    except OSError:
        return None
    fields = {}
    for line in text.splitlines():
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, _, value = line.partition("=")
        fields[key] = value
    return fields


def _baseline_file(out_path: Path) -> tuple[dict | None, str]:
    """The previous hot config from the v2 sidecar (preferred) or the saved rendered yaml; None when no baseline."""
    previous = _read_reload_file(out_path)
    if previous is not None and previous.get("version") == "2":
        try:
            return {field: (int(float(previous[field])) if field in HOT_INT_FIELDS
                            else (previous[field] == "true" if field in HOT_BOOL_FIELDS
                                  else (previous[field] if isinstance(previous[field], str) and field in ("schedule", "mode")
                                        else float(previous[field]))))
                    for field in HOT_PAYLOAD_ORDER if field in previous}, f"sidecar:{out_path}"
        except (KeyError, TypeError, ValueError):
            pass
    previous_config = out_path.with_suffix(".yaml")
    try:
        prev_values = parse(previous_config.read_text(), str(previous_config))
        if not any(section == "schedule" for section, _ in prev_values):
            return None, "none"
        snap = hot_snapshot(prev_values, mode=(previous or {}).get("mode", "schedule"))
    except (OSError, ValueError):
        return None, "none"
    return snap, f"config:{previous_config}"


def _runtime_path_for_out(out_path: Path) -> Path | None:
    """`/var/lib/toyquant/schedule-<seat>.txt` -> `/var/lib/toyquant/runtime-<seat>.json` (None for another name)."""
    name = out_path.name
    if name.startswith("schedule-") and name.endswith(".txt"):
        return out_path.with_name("runtime-" + name[len("schedule-"):-len(".txt")] + ".json")
    return None


def _baseline_hot(values, out_path: Path, runtime_json: Path | None = None) -> tuple[dict | None, str]:
    """The effective config the engine is running, for the upsize/armed-limit gates and the mode default.

    Preference: the runtime JSON the engine wrote (the actual effective values, including a drain), with
    `inventory_limit` taken from the previous sidecar/yaml when the seat is off the USD cap (the runtime key of that
    name is the schedule row's cap, not the hot field); then the previous v2 sidecar; then the previous rendered yaml.
    `None` means no baseline exists: the reader cannot see an upsize and the engine still refuses one without
    `owner_go`.
    """
    file_baseline, file_source = _baseline_file(out_path)
    candidates = []
    if runtime_json is not None:
        candidates.append(Path(runtime_json))
    derived = _runtime_path_for_out(out_path)
    if derived is not None:
        candidates.append(derived)
    for candidate in candidates:
        try:
            state = json.loads(candidate.read_text())
        except (OSError, ValueError):
            continue
        if isinstance(state, dict) and all(field in state for field in HOT_UPSIZE_FIELDS):
            baseline = {field: float(state[field]) for field in HOT_UPSIZE_FIELDS}
            baseline["mode"] = str(state.get("mode") or "schedule")
            for field in ("refresh_price_bps", "refresh_price_ticks", "as_skew_bps", "skew_limit", "linear_skew_off",
                          "as_skew_steady", "as_skew_vol_scale_ref_bps", "as_skew_inward_round"):
                if field in state:
                    baseline[field] = state[field]
            if float(state.get("usd_cap_k", 0.0)) > 0.0:
                baseline["inventory_limit"] = 0.0
            elif file_baseline is not None and "inventory_limit" in file_baseline:
                baseline["inventory_limit"] = float(file_baseline["inventory_limit"])
            else:
                baseline["inventory_limit"] = float(state.get("inventory_limit", 0.0) or 0.0)
            return baseline, f"runtime:{candidate}"
    return file_baseline, file_source


def _restart_required_diff(values, previous_config: Path, now=None, resolve=False) -> list[str]:
    """Names of restart-required keys that differ from the previously rendered yaml (empty when none or no baseline)."""
    try:
        previous = parse(previous_config.read_text(), str(previous_config))
    except (OSError, ValueError):
        return []
    if resolve:
        previous = resolve_window(previous, now)
    changed = []
    for key in sorted(set(previous) | set(values)):
        section, name = key
        if section == "schedule" or section == "window_overrides":
            continue
        if section == "engine" and name in HOT_ENGINE_KEYS:
            continue
        if previous.get(key) != values.get(key):
            changed.append(f"{section}.{name}" if section else name)
    return changed


def _seat_ct_val(symbol: str, here: Path | None = None):
    """The seat manifest's contract_size for a symbol, when a manifest tree is reachable.

    `--ops reload-config` runs this reader from `/tmp/toyquant-live-config.py`, where `Path(__file__).parents[2]` does
    not exist (an IndexError that killed every operator reload before the sidecar was written). The lookup therefore
    walks the parents it actually has (up to the repo root for `tools/live/live_config.py`), then falls back to the
    deployed bundle's `config/seats` (shipped by the deploy package so the opening-clip wall is exact on the host).
    `here` is a test hook; absent, the module's own file is used.
    """
    file_path = Path(here) if here is not None else Path(__file__)
    candidates = []
    try:
        resolved = file_path.resolve()
    except OSError:
        resolved = file_path
    for depth in range(0, 4):
        try:
            candidates.append(resolved.parents[depth] / "config" / "seats")
        except IndexError:
            break
    candidates.append(Path("/opt/toyquant/config/seats"))
    for seats in candidates:
        try:
            paths = sorted(seats.glob("*.yaml"))
        except OSError:
            continue
        for path in paths:
            fields = {}
            try:
                text = path.read_text()
            except OSError:
                continue
            for line in text.splitlines():
                if line.lstrip().startswith("#") or ":" not in line:
                    continue
                key, _, value = line.partition(":")
                fields.setdefault(key.strip(), value.split("#", 1)[0].strip())
            if fields.get("instrument") == symbol and fields.get("contract_size"):
                try:
                    return float(fields["contract_size"])
                except ValueError:
                    continue
    return None


def _wall_check(values, snapshot: dict, *, mark=None, ct_val=None, now=None, resolve=False) -> None:
    """The adapter wall against the opening clip (Phase A's wall<->clip rule): a reload may not make every opening
    quote a refusal. Exact at a known mark + contract value; the target-notional bound when the mark is unknown."""
    wall_raw = values.get(("link", "venue_max_notional"))
    if wall_raw is None:
        return
    try:
        wall = float(str(wall_raw).strip())
    except ValueError:
        raise ValueError(f"link.venue_max_notional is a number, got {wall_raw!r}")
    if not (wall > 0.0):
        return
    n0 = float(snapshot["target_notional_usd"])
    if mark is not None and ct_val is not None and mark > 0.0 and ct_val > 0.0:
        if n0 > 0.0:
            clip_ct = round(n0 / (mark * ct_val))
        else:
            rows = schedule_rows(values) if any(section == "schedule" for section, _ in values) else []
            minute = (now.hour * 60 + now.minute) if now is not None else 0
            clip_units = 0.0
            for start, stop, _mode, clip, *_rest in rows:
                if start <= minute < stop:
                    clip_units = float(clip)
                    break
            clip_ct = clip_units / (ct_val * 1e6) if ct_val > 0 else 0.0
        clip_usd = clip_ct * mark * ct_val
        headroom = 0.5 * mark * ct_val
        if clip_usd > 0.0 and clip_usd + headroom > wall + 1e-9:
            raise ValueError(f"clip-over-wall: opening clip {clip_ct:g} contracts = {clip_usd:.2f} USD + rounding "
                             f"headroom {headroom:.2f} > link.venue_max_notional {wall:.2f}: the adapter would refuse "
                             f"every opening order")
        return
    if n0 > wall + 1e-9:
        raise ValueError(f"clip-over-wall: target_notional_usd {n0:g} > link.venue_max_notional {wall:g} "
                         f"(no mark to price the rounded clip; the target notional is its own floor)")


def _runtime_engine_supports_v2(out: Path, runtime_json: Path | None) -> None:
    """Refuse a v2 snapshot when the running engine's runtime JSON predates the v2 hot fields.

    A pre-Phase-2 engine parses the same sidecar path as v1 (schedule only) and would silently ignore every hot key; the
    engine's `config_version` is written by the Phase 2 binary at every runtime write. An existing runtime JSON without
    it is therefore an old engine (or the old process's file before its first new heartbeat): refuse by name rather than
    write a snapshot that would be read as schedule-only. No runtime file at all is an offline/development call and is
    allowed; the host sequence (`reload_config.sh`) also requires the file and refuses when it is missing.
    """
    candidates = [runtime_json] if runtime_json is not None else []
    derived = _runtime_path_for_out(out)
    if derived is not None:
        candidates.append(derived)
    for candidate in candidates:
        if candidate is None:
            continue
        try:
            state = json.loads(Path(candidate).read_text())
        except (OSError, ValueError):
            continue
        if isinstance(state, dict) and "config_version" not in state:
            raise ValueError(f"engine-predates-v2-reload: {candidate} has no config_version (the running engine predates "
                             f"Phase 2; a v2 sidecar would be read as schedule-only) -- deploy the combined release first")


def write_reload(config_path: str, out_path: str, *, owner_go: str = "", intent: str | None = None,
                 mode: str | None = None, source: str = "operator", apply: str = "now", at: str | None = None,
                 previous_config: str | None = None, runtime_json: str | None = None, ct_val: float | None = None,
                 mark: float | None = None, resolve: bool = False, now=None) -> str:
    """Write the v2 complete hot snapshot atomically, with every gate the reader can apply before the engine sees it.

    Gates, in order: parse/validate the yaml; derive the canonical hot payload (hash shared with the engine); refuse a
    restart-required change since the previously rendered yaml; refuse to disable an armed limit; require
    `--owner-go` + `source=operator` for any upsize; refuse a stale `at`; check the opening clip against the adapter
    wall when the mark is known; and write temp+rename plus the rendered-yaml baseline the next diff reads.
    """
    config_path = str(config_path)
    out = Path(out_path)
    values = parse(Path(config_path).read_text(), config_path)
    if resolve:
        values = resolve_window(values, now)
    validate(values, config_path)
    rows = schedule_rows(values) if any(section == "schedule" for section, _ in values) else []
    if not rows:
        raise ValueError(f"{config_path}: the config carries no schedule block to write")
    if at is None:
        at = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    try:
        at_dt = datetime.strptime(at, "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=timezone.utc)
    except ValueError:
        raise ValueError(f"--at {at!r} is not a UTC `YYYY-MM-DDTHH:MM:SSZ` instant")
    runtime = Path(runtime_json) if runtime_json else None
    _runtime_engine_supports_v2(out, runtime)
    baseline, baseline_source = _baseline_hot(values, out, runtime)
    if mode is None:
        mode = str(baseline.get("mode", "schedule")) if baseline else "schedule"
    if mode not in ("schedule", "active", "drain"):
        raise ValueError(f"--mode {mode!r} is not one of schedule, active, drain")
    if apply not in ("now", "boundary"):
        raise ValueError(f"--apply {apply!r} is not now or boundary")
    if source not in ("operator", "patrol", "test"):
        raise ValueError(f"--source {source!r} is not operator, patrol or test")
    snapshot = hot_snapshot(values, mode=mode, rows=rows)
    if intent is None:
        size_changed = baseline is not None and any(
            abs(float(baseline.get(f, 0.0)) - float(snapshot[f])) > 1e-12 for f in HOT_UPSIZE_FIELDS)
        if baseline is not None and mode != baseline.get("mode", "schedule") and not size_changed:
            intent = "mode"
        elif size_changed:
            intent = "resize"
        else:
            intent = "none"
    if intent not in ("resize", "mode", "quote", "rollback", "none"):
        raise ValueError(f"--intent {intent!r} is not resize, mode, quote, rollback or none")
    schedule_hash = hashlib.sha256(snapshot["schedule"].encode()).hexdigest()
    config_hash = hot_config_hash(snapshot)

    # 1. restart-required diff against the last rendered yaml (explicit --previous-config or the saved sibling copy).
    previous_yaml = Path(previous_config) if previous_config else out.with_suffix(".yaml")
    changed_restart = _restart_required_diff(values, previous_yaml, now=now, resolve=resolve)
    if changed_restart:
        raise ValueError("restart-required:" + ",".join(changed_restart) +
                         " changed since the last rendered config; only a process restart applies it (the hot reload "
                         "refuses to pretend otherwise)")

    # 2. cannot disable an armed limit, and the upsize gate, against the running baseline.
    owner_go = (owner_go or "").strip()
    if baseline is not None:
        for field, label in (("kill_switch_loss_usd", "kill-switch"), ("max_exposure_usd", "max-exposure")):
            try:
                old = float(baseline.get(field, 0.0))
            except (TypeError, ValueError):
                old = 0.0
            if old > 0.0 and float(snapshot[field]) <= 0.0:
                raise ValueError(f"cannot-disable-{label}: {field} is armed at {old:g} in the running config; a reload "
                                 f"may tighten a limit, never disable it")
        if float(baseline.get("usd_cap_k", 0.0)) > 0.0 and float(snapshot["usd_cap_k"]) <= 0.0:
            raise ValueError("cannot-disable-usd-cap: usd_cap_k is armed in the running config; a reload may not "
                             "switch the USD cap off")
        upsized = [field for field in HOT_UPSIZE_FIELDS
                   if float(snapshot[field]) > float(baseline.get(field, 0.0)) + 1e-9]
        if upsized:
            if not owner_go:
                raise ValueError("upsize-needs-owner-go:" + ",".join(upsized) +
                                 " increased; pass --owner-go TOKEN (the owner's approval)")
            if source != "operator":
                raise ValueError(f"upsize-needs-operator-source:source={source}: an upsize is an operator action")
    # 3. stale `at`: strictly newer than the sidecar the engine last took (the previous file's at).
    previous_sidecar = _read_reload_file(out)
    if previous_sidecar is not None and previous_sidecar.get("at"):
        try:
            previous_at = datetime.strptime(previous_sidecar["at"], "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=timezone.utc)
        except ValueError:
            previous_at = None
        if previous_at is not None:
            if at_dt <= previous_at:
                raise ValueError(f"stale-at: at={at} <= the sidecar's at={previous_sidecar['at']}; wait for the next "
                                 f"second or pass a newer --at")
    # 4. the adapter wall against the opening clip.
    effective_mark = mark
    if effective_mark is None and runtime is not None:
        try:
            effective_mark = float(json.loads(runtime.read_text()).get("mid", 0.0))
        except (OSError, ValueError, TypeError):
            effective_mark = None
    if effective_mark is None:
        runtime_derived = _runtime_path_for_out(out)
        if runtime_derived is not None:
            try:
                state = json.loads(runtime_derived.read_text())
                effective_mark = float(state.get("mid", 0.0)) if isinstance(state, dict) else None
            except (OSError, ValueError, TypeError):
                effective_mark = None
    effective_ct = ct_val if ct_val is not None else _seat_ct_val(str(values.get(("engine", "symbol"), "")))
    _wall_check(values, snapshot, mark=effective_mark, ct_val=effective_ct, now=now, resolve=resolve)

    # 5. render + atomic write. The baseline yaml copy is the next reload's restart-required diff. It is always the
    # sibling `<out>.yaml`, never an explicit `--previous-config` (that is a read-only comparison source; overwriting it
    # would rewrite a tracked profile).
    lines = ["# written by live_config.py --write-reload", "version=2", f"at={at}", f"source={source}",
             f"intent={intent}", f"owner_go={owner_go}", f"apply={apply}", f"config_hash={config_hash}",
             f"schedule_hash={schedule_hash}", hot_canonical_payload(snapshot).rstrip("\n")]
    staging = out.with_suffix(out.suffix + ".tmp")
    staging.write_text("\n".join(lines) + "\n")
    staging.replace(out)
    baseline_yaml = out.with_suffix(".yaml")
    yaml_staging = baseline_yaml.with_suffix(baseline_yaml.suffix + ".tmp")
    yaml_staging.write_text(Path(config_path).read_text())
    yaml_staging.replace(baseline_yaml)
    changed_parts = []
    for field in HOT_PAYLOAD_ORDER:
        if baseline is None or field not in baseline:
            continue
        old_text = _hot_field_text(field, baseline[field])
        new_text = _hot_field_text(field, snapshot[field])
        if old_text != new_text:
            changed_parts.append(f"{field}:{old_text}->{new_text}")
    changed_text = ",".join(changed_parts)
    return (f"live_config: wrote {out} version=2 rows={len(rows)} config_hash={config_hash} "
            f"schedule_hash={schedule_hash[:12]} mode={mode} intent={intent} "
            f"owner_go={'set' if owner_go else '-'} baseline={baseline_source}"
            + (f" changed={changed_text}" if changed_text else ""))


def flags(values):
    """The engine's arguments, one a line: the positionals first, then `--name=value` -- the two forms the parser reads.
    A switch is a bare flag when true and absent when false."""
    validate(values)
    # A usd_cap_k seat's cap is recomputed per view as L0_ct(P) = K*N0/(P*ctVal); the profile's inventory_limit is only
    # the install_profile/fallback placeholder, so the reader does not pass it as `--inventory-limit` (the engine
    # refuses the CLI pairing and the schedule-row cap is overridden by the USD cap). Off (K=0) the old argv stands.
    skip = (("engine", "inventory_limit"),) if _positive(values, ("engine", "usd_cap_k")) else ()
    rows = schedule_rows(values) if any(section == "schedule" for section, _ in values) else []
    if rows:
        # The schedule supersedes the single `engine.order_size`/`inventory_limit` pair: the flags carry the table as
        # one argument, `start-stop,mode,clip,cap,spread,skew` rows joined by `;`, which the engine parses itself.
        serialized = ";".join(
            f"{s // 60:02d}:{s % 60:02d}-{e // 60:02d}:{e % 60:02d},{m},{c},{k},{sp},{sk}"
            for s, e, m, c, k, sp, sk in rows)
        return [values[name] for name in POSITIONAL] +                [values[name] for name in POSITIONAL_OPTIONAL if name in values] +                [f"--schedule={serialized}"] + _flag_arguments(values, skip=skip)
    arguments = [values[name] for name in POSITIONAL]
    # The optional positionals come straight after the strategy and before any flag, because that is the order `ws` reads.
    arguments.extend(values[name] for name in POSITIONAL_OPTIONAL if name in values)
    arguments.extend(_flag_arguments(values, skip=skip))
    return arguments


def self_test():
    # The allowlist is the schema, so the reader of that file is itself under test: a five-row document with a flag, a
    # switch, two positionals (one required), a refused key and a required-with coupling, and the derivations that follow
    # from the rows rather than from anything written below them.
    schema_sample = """
schema: 1
params:
  engine.alpha:
    name: engine.alpha
    type: integer
    range: {min: 0}  # a range this reader does not need
    group: engine
    live_tunable: true
    live_required: false
    flag: "--alpha"
    cpp_field: alpha
    authority: AGENT_TUNABLE
  engine.beta:
    name: engine.beta
    type: boolean
    range: {values: [true, false]}
    group: engine
    live_tunable: false
    live_required: false
    flag: "--beta"
    cpp_field: beta
    authority: OWNER_ONLY
  engine.first:
    name: engine.first
    type: string
    range: {min_length: 1}
    group: engine
    live_tunable: false
    live_required: true
    position: 1
    flag: ''  # positional in ws mode
    cpp_field: first
    authority: SYSTEM
  link.second:
    name: link.second
    type: string
    range: {pattern: host:port}
    group: link
    live_tunable: false
    live_required: false
    position: 2
    flag: ''  # positional in ws mode
    cpp_field: second
    authority: SYSTEM
  link.refused:
    name: link.refused
    type: string
    range: {pattern: path}
    group: link
    live_tunable: false
    live_required: false
    flag: "--refused"
    cpp_field: refused
    live_refused: "a replay writes it, a live window does not"
    authority: SYSTEM
  link.venue:
    name: link.venue
    type: string
    range: {pattern: host:port}
    group: link
    live_tunable: false
    live_required: false
    flag: "--venue"
    cpp_field: venue
    requires: engine.fleet
    required_with: engine.fleet
    authority: SYSTEM
  engine.fleet:
    name: engine.fleet
    type: boolean
    range: {values: [true, false]}
    group: engine
    live_tunable: false
    live_required: false
    flag: "--fleet"
    cpp_field: fleet
    authority: SYSTEM
"""
    rows = load_schema(schema_sample, "sample schema")
    derived = derive(rows)
    assert derived["flags"][("engine", "alpha")] == "--alpha", derived["flags"]
    assert derived["switches"] == {("engine", "beta"), ("engine", "fleet")}, derived["switches"]
    assert derived["positional"] == (("engine", "first"), ("link", "second")), derived["positional"]
    assert derived["positional_optional"] == (("link", "second"),), derived["positional_optional"]
    assert derived["required"] == (("engine", "first"),), derived["required"]
    assert derived["settable"] == {"engine.alpha"}, derived["settable"]
    assert derived["agent_keys"] == {"engine.alpha"} and not derived["owner_delegated"], derived["agent_keys"]
    assert derived["ws_refused"] == {("link", "refused"): "a replay writes it, a live window does not"}
    assert derived["requires"] == {"link.venue": "engine.fleet"}, derived["requires"]
    assert derived["required_with"] == {"link.venue": "engine.fleet"}, derived["required_with"]
    # A positional with no position, and a key that names a coupling to a row that does not exist, are refused by name
    # rather than read as zero or silently ignored.
    for bad, expect in (("params:\n  engine.bad:\n    name: engine.bad\n    type: string\n    group: engine\n"
                         "    live_tunable: false\n    live_required: true\n    flag: ''\n    cpp_field: x\n"
                         "    authority: SYSTEM\n", "positions"),
                        (schema_sample.replace("requires: engine.fleet", "requires: engine.nope"), "engine.nope")):
        try:
            derive(load_schema(bad, "bad schema"))
        except SystemExit as error:
            assert expect in str(error), (expect, str(error))
        else:
            raise AssertionError(f"a bad schema was accepted: {expect}")

    sample = """
# a live configuration, with the demo endpoint and a size that costs nothing
engine:
  symbol: UP-USDT-SWAP
  strategy: active_l2
  base_spread_ticks: 3
  post_only: true
  max_orders_per_second: 8
  order_burst: 1
  order_size: 10000000
  inventory_limit: 100000000
  max_exposure_usd: 200
link:
  market_endpoint: 127.0.0.1:8765
  order_latency_us: 10000
"""
    values = parse(sample, "sample")
    # A per-session sizing: the `window_overrides` block resolves by the UTC clock -- the latest session whose start is
    # not after now wins, before the first one the base file stands, and a malformed window or key is refused by name.
    windowed = sample + ("\nwindow_overrides:\n  session_1230.order_size: 200000000\n"
                         "  session_1230.inventory_limit: 1000000000\n")
    parsed = parse(windowed, "windowed")
    before = flags(resolve_window(parsed, datetime(2026, 12, 7, 9, 30, tzinfo=timezone.utc)))
    after = flags(resolve_window(parsed, datetime(2026, 12, 7, 13, 0, tzinfo=timezone.utc)))
    assert "--order-size=10000000" in before and "--order-size=200000000" not in before, before
    assert "--order-size=200000000" in after and "--inventory-limit=1000000000" in after, after
    # The schedule block: a tiling of the UTC day serialized into one `--schedule=` argument, and the refusals a
    # control plane must make where the file is read (a gap, a start after 00:00, an unknown mode, a malformed row).
    # The day row carries a non-zero A-S skew, so the 24/7 seat carries the constant-tau switch (D2: a live seat has no
    # finite-session clock; the engine and `validate` refuse row skew without it).
    scheduled = (sample.replace("  post_only: true\n", "  post_only: true\n  as_skew_steady: true\n") +
                 "\nschedule:\n  night: \"00:00-09:00 standby 0 0 3 0\"\n"
                 "  day: \"09:00-24:00 active 150000000 750000000 3 25\"\n")
    schedule_flags = flags(parse(scheduled, "scheduled"))
    assert any(f == "--schedule=00:00-09:00,standby,0,0,3,0;09:00-24:00,active,150000000,750000000,3,25"
               for f in schedule_flags), schedule_flags
    for bad, expect in (
        ("schedule:\n  a: \"00:00-09:00 active 1 1 3 0\"\n  b: \"10:00-24:00 active 1 1 3 0\"\n", "gap or overlap"),
        ("schedule:\n  a: \"09:00-24:00 active 1 1 3 0\"\n", "00:00"),
        ("schedule:\n  a: \"00:00-09:00 nope 1 1 3 0\"\n  b: \"09:00-24:00 active 1 1 3 0\"\n", "not one of"),
        ("schedule:\n  a: \"00:00-09:00 active 1 1 3\"\n  b: \"09:00-24:00 active 1 1 3 0\"\n", "expected"),
    ):
        try:
            flags(parse(sample + "\n" + bad, "bad-schedule"))
        except ValueError as error:
            assert expect in str(error), (expect, str(error))
        else:
            raise AssertionError(f"{bad!r} was accepted")
    # The tiling is refused by the *validation* path too (`--check`), not only by `flags`: a gapped table must not pass
    # the unit's ExecStartPre and fail at ExecStart.
    try:
        validate(parse(sample + "\nschedule:\n  a: \"00:00-09:00 active 1 1 3 0\"\n  b: \"10:00-24:00 active 1 1 3 0\"\n",
                       "gapped"))
    except ValueError as error:
        assert "gap or overlap" in str(error), str(error)
    else:
        raise AssertionError("a gapped schedule passed validate()")
    # The schedule and the ws length are two window mechanisms: a scheduled seat cannot also end its own 24/7 session
    # inside an ACTIVE row. The refusal is by name, where the file is read.
    try:
        validate({("schedule", "day"): "00:00-24:00 active 1 1 3 0", ("engine", "ws_seconds"): "14400"})
    except ValueError as error:
        assert "two window mechanisms" in str(error), str(error)
    else:
        raise AssertionError("a schedule with ws_seconds was accepted")
    # D2: a non-zero schedule-row skew needs the A-S clock; a live seat has only the constant-tau switch, since the
    # finite-session clock is replay-CLI only. Refused where the file is read, on the same pattern as the other couplings.
    try:
        validate({("schedule", "day"): "00:00-24:00 active 1 1 3 10"})
    except ValueError as error:
        assert "as_skew_steady" in str(error), str(error)
    else:
        raise AssertionError("a schedule row with skew > 0 and no A-S clock was accepted")
    validate({("schedule", "day"): "00:00-24:00 active 1 1 3 10", ("engine", "as_skew_steady"): "true"})
    # One halt on two rulers: both positive is refused where the file is read (`--check`), not left to ExecStart; a
    # zero on the unused ruler is the engine's off sentinel and is allowed.
    validate({("engine", "pause_ticks_per_second"): "6", ("engine", "pause_bps_per_second"): "0"})
    try:
        validate({("engine", "pause_ticks_per_second"): "6", ("engine", "pause_bps_per_second"): "60"})
    except ValueError as error:
        assert "one halt on two rulers" in str(error), str(error)
    else:
        raise AssertionError("both pause rulers were accepted")
    for bad in ("window_overrides:\n  session_9.order_size: 1\n", "window_overrides:\n  session_1230.nope: 1\n"):
        try:
            parse(bad, "bad-window")
        except ValueError as error:
            assert "session_" in str(error) or "nope" in str(error), (bad, str(error))
        else:
            raise AssertionError(f"{bad!r} was accepted")
    assert values[("engine", "symbol")] == "UP-USDT-SWAP", values
    produced = flags(values)
    # The three positionals first, in the order `ws` reads them.
    assert produced[:3] == ["127.0.0.1:8765", "UP-USDT-SWAP", "active_l2"], produced
    assert "--base-spread-ticks=3" in produced, produced
    assert "--post-only" in produced, produced
    assert "--order-latency-us=10000" in produced, produced
    # The burst bucket beside the rate: a key that existed only as a command-line flag until 2026-11-28, so the reader has
    # to emit it or the order-budget card cannot be applied from this file at all.
    assert "--max-orders-per-second=8" in produced, produced
    assert "--order-burst=1" in produced, produced
    # A false switch is absent, not `--post-only false`, which the engine does not accept.
    values[("engine", "post_only")] = "false"
    assert "--post-only" not in flags(values), flags(values)
    # engine.linear_skew_off (87th key, owner C1_as10 deployment): a live switch, emitted bare when true and absent when
    # false; the engine's own reader accepts it on the ws/live surface.
    values[("engine", "linear_skew_off")] = "true"
    assert "--linear-skew-off" in flags(values), flags(values)
    values[("engine", "linear_skew_off")] = "false"
    assert "--linear-skew-off" not in flags(values), flags(values)
    del values[("engine", "linear_skew_off")]
    # The live order leg is one decision across five keys, and the coupling is checked here rather than on a host: the
    # engine refuses `--venue-endpoint` without `--live-orders`, which on a host is a unit that exits 1 and is restarted.
    values[("link", "venue_endpoint")] = "127.0.0.1:8766"
    try:
        flags(values)
    except ValueError as error:
        assert "engine.live_orders" in str(error), str(error)
    else:
        raise AssertionError("an endpoint without live_orders was accepted")
    values[("engine", "live_orders")] = "true"
    try:
        flags(values)
    except ValueError as error:
        assert "link.venue_max_orders" in str(error), str(error)
    else:
        raise AssertionError("live_orders without the adapter's cap was accepted")
    values[("link", "venue_max_orders")] = "20"
    assert "--live-orders" in flags(values), flags(values)
    assert "--venue-endpoint=127.0.0.1:8766" in flags(values), flags(values)
    # The opening balance is a number or the word `venue`, and `venue` needs the live leg: it reads the account, and a
    # rehearsal has none. A typo is refused by name here rather than by a unit that exits 1 on the host.
    values[("engine", "starting_cash")] = "venue"
    assert "--starting-cash=venue" in flags(values), flags(values)
    values[("engine", "starting_cash")] = "98.5"
    assert "--starting-cash=98.5" in flags(values), flags(values)
    for bad, expect in (("1o00", "starting_cash"), ("0", "starting_cash"), ("-5", "starting_cash")):
        values[("engine", "starting_cash")] = bad
        try:
            flags(values)
        except ValueError as error:
            assert expect in str(error), (bad, str(error))
        else:
            raise AssertionError(f"starting_cash {bad!r} was accepted")
    values[("engine", "starting_cash")] = "venue"
    values[("engine", "live_orders")] = "true"
    del values[("engine", "starting_cash")]
    # `venue` in a rehearsal: no live leg and no venue keys, so the refusal is the cash one and not the endpoint one.
    rehearsal = {("link", "market_endpoint"): "127.0.0.1:8765", ("engine", "symbol"): "UP-USDT-SWAP",
                 ("engine", "strategy"): "active_l2", ("engine", "starting_cash"): "venue"}
    try:
        flags(rehearsal)
    except ValueError as error:
        assert "starting_cash" in str(error), str(error)
    else:
        raise AssertionError("`venue` without the live leg was accepted")
    try:
        values[("link", "snapshot_out")] = "data/runtime/live-snapshot.json"
        flags(values)
    except ValueError as error:
        assert "snapshot_out" in str(error), str(error)
    else:
        raise AssertionError("a snapshot_out was accepted for a live file")
    del values[("link", "snapshot_out")]
    # An unknown key is refused with its name, and a missing required one names itself.
    for bad, expect in (
        ("engine:\n  symboll: UP\n", "engine.symboll"),
        ("engine:\n  symbol: UP\n", "engine.strategy"),
        ("oops\n", "not `key: value`"),
    ):
        try:
            parse(bad, "bad")
        except ValueError as error:
            assert expect in str(error), (expect, str(error))
        else:
            raise AssertionError(f"{bad!r} was accepted")
    # `--set` edits one line of a file it does not own, so its own tests are the allowlist, the refusal by name, and the
    # backup. A temp copy of the sample stands in for the operator's file.
    import tempfile
    with tempfile.TemporaryDirectory() as directory:
        target = f"{directory}/live.yaml"
        with open(target, "w", encoding="utf-8") as handle:
            handle.write(sample)
        assert "--order-latency-us=20000" not in flags(parse(open(target, encoding="utf-8").read())), "sample"
        message = set_key(target, "link.order_latency_us=20000")
        assert "was 10000" in message, message
        assert "--order-latency-us=20000" in flags(parse(open(target, encoding="utf-8").read())), "the edit did not land"
        assert any(name.startswith("live.yaml.") for name in __import__("os").listdir(directory)), "no backup"
        for refused, expect in (("engine.starting_cash=100", "is the operator's"),
                                ("engine.not_a_key=1", "not a live setting")):
            try:
                set_key(target, refused)
            except ValueError as error:
                assert expect in str(error), (refused, str(error))
            else:
                raise AssertionError(f"{refused} was accepted")
        # The size pair is the owner's whole decision since his second instruction of 2026-11-30: the clip *and* the
        # ceiling land together, and what is still refused beside them is the loss limit -- a size decision never needs
        # one, so the two sets stay apart and a later delegation cannot quietly carry the brake with it.
        assert "order_size: 10000000" in open(target, encoding="utf-8").read()
        message = set_key(target, "engine.order_size=100000000,engine.inventory_limit=500000000")
        assert "was 10000000" in message, message
        resized = open(target, encoding="utf-8").read()
        assert "order_size: 100000000" in resized and "inventory_limit: 500000000" in resized, resized
        assert "max_exposure_usd: 200" in resized, resized
        message = set_key(target, "engine.max_exposure_usd=160")
        assert "was 200" in message, message
        # The order-budget card is one edit or none: the keys the owner delegated land together, in one write and one
        # backup, because half of them is a file that describes a session nobody registered.
        before_backups = [name for name in __import__("os").listdir(directory) if name.startswith("live.yaml.")]
        message = set_key(target, "engine.max_orders_per_second=20,engine.order_burst=4")
        after_backups = [name for name in __import__("os").listdir(directory) if name.startswith("live.yaml.")]
        assert len(after_backups) == len(before_backups) + 1, (before_backups, after_backups)
        assert "max_orders_per_second = 20 (was 8)" in message, message
        applied = flags(parse(open(target, encoding="utf-8").read()))
        for expected in ("--max-orders-per-second=20", "--order-burst=4"):
            assert expected in applied, (expected, applied)
        # ... and one assignment that is refused writes nothing at all.
        with open(target, encoding="utf-8") as handle:
            before_text = handle.read()
        try:
            set_key(target, "engine.order_burst=8,engine.starting_cash=100")
        except ValueError as error:
            assert "is the operator's" in str(error), str(error)
        else:
            raise AssertionError("a mixed assignment was accepted")
        with open(target, encoding="utf-8") as handle:
            assert handle.read() == before_text, "a refused assignment still wrote the file"
        # A key the operator's file does not carry yet is refused unless the caller says `--add`: the order-budget card's
        # `order_burst` line is exactly that case on a host that has never carried it, and "a new key is a decision" is the
        # reason the refusal exists -- so the decision is a flag, not an accident of what the file happened to contain.
        try:
            set_key(target, "engine.ws_seconds=7200")
        except ValueError as error:
            assert "add it by hand" in str(error), str(error)
        else:
            raise AssertionError("an absent key was appended without --add")
        set_key(target, "engine.ws_seconds=7200", add=True)
        added = flags(parse(open(target, encoding="utf-8").read()))
        assert "--ws-seconds=7200" in added, added
        # ... and once it is there, a plain set replaces it, so `--add` is not a permanent mode.
        set_key(target, "engine.ws_seconds=5400")
        assert "--ws-seconds=5400" in flags(parse(open(target, encoding="utf-8").read())), "the replace failed"
    # The SIGHUP sidecar: the reader's --write-schedule output is the `--schedule=` argument plus its sha256, and the
    # engine parses the same line with the same rules. A missing config is refused by name.
    scheduled = """link:
  market_endpoint: 127.0.0.1:8767
engine:
  symbol: NES-USDT-SWAP
  strategy: active_l2
schedule:
  r1: "00:00-06:00 standby 0 0 3 0"
  r2: "06:00-09:00 active 10000000 190000000 3 0"
  r3: "09:00-24:00 standby 0 0 3 0"
"""
    import tempfile as _tempfile
    with _tempfile.TemporaryDirectory() as _tmp:
        _cfg = Path(_tmp) / "live.yaml"
        _cfg.write_text(scheduled)
        _out = Path(_tmp) / "schedule-nes.txt"
        write_schedule(str(_cfg), str(_out))
        _lines = dict(line.split("=", 1) for line in _out.read_text().splitlines() if "=" in line)
        assert _lines["schedule"] == ("00:00-06:00,standby,0,0,3,0;06:00-09:00,active,10000000,190000000,3,0;"
                                      "09:00-24:00,standby,0,0,3,0"), _lines
        assert _lines["rows"] == "3"
        assert len(_lines["hash"]) == 64
        assert not (_out.with_suffix(".txt.tmp")).exists()
        try:
            write_schedule(str(Path(_tmp) / "missing.yaml"), str(Path(_tmp) / "x.txt"))
        except (OSError, ValueError):
            pass
        else:
            raise AssertionError("a missing config was accepted")
    # Chain 1 / A1 v3.1 live enablement: the four live keys emit flags, the defaults are not emitted, a usd_cap_k seat
    # omits --inventory-limit (with or without a schedule), and the linked envelope / soft coupling are refused by name
    # where the file is read.
    a1 = {("link", "market_endpoint"): "127.0.0.1:8765", ("engine", "symbol"): "UP-USDT-SWAP",
          ("engine", "strategy"): "active_l2",
          ("engine", "target_notional_usd"): "4.30", ("engine", "usd_cap_k"): "12",
          ("engine", "kill_switch_loss_usd"): "96", ("engine", "max_exposure_usd"): "398.4",
          ("engine", "inventory_limit"): "500000000", ("engine", "aging_add_stop_s"): "600",
          ("engine", "clip_taper_p"): "2", ("engine", "aging_add_stop_mode"): "soft"}
    validate(a1)
    a1_flags = flags(a1)
    for expected in ("--usd-cap-k=12", "--kill-switch-loss-usd=96", "--max-exposure-usd=398.4",
                     "--aging-add-stop-s=600", "--clip-taper-p=2", "--aging-add-stop-mode=soft"):
        assert expected in a1_flags, (expected, a1_flags)
    assert "--inventory-limit=500000000" not in a1_flags, a1_flags
    a1_sched = dict(a1)
    a1_sched[("schedule", "day")] = "00:00-24:00 active 100000000 500000000 3 10"
    a1_sched[("engine", "as_skew_steady")] = "true"
    sched_flags = flags(a1_sched)
    assert "--inventory-limit=500000000" not in sched_flags, sched_flags
    assert any(f.startswith("--schedule=") for f in sched_flags), sched_flags
    # A defaults-writing profile produces the same argv as one that omits the default keys.
    base_pos = {("link", "market_endpoint"): "127.0.0.1:8765", ("engine", "symbol"): "UP-USDT-SWAP",
                ("engine", "strategy"): "active_l2"}
    defaults = {**base_pos, ("engine", "usd_cap_k"): "0", ("engine", "aging_add_stop_s"): "0",
                ("engine", "clip_taper_p"): "0", ("engine", "aging_add_stop_mode"): "hard"}
    assert flags(defaults) == flags(base_pos)
    assert not any(f.startswith(("--usd-cap-k", "--aging-add-stop", "--clip-taper-p")) for f in flags(defaults))

    def refuses(candidate, needle):
        try:
            validate(candidate)
        except ValueError as error:
            assert needle in str(error), (needle, str(error))
        else:
            raise AssertionError(f"{needle!r} was accepted")

    base_a1 = {key: value for key, value in a1.items()
               if key not in (("engine", "kill_switch_loss_usd"), ("engine", "max_exposure_usd"))}
    refuses(base_a1, "kill_switch_loss_usd")
    refuses({**a1, ("engine", "kill_switch_loss_usd"): "32"}, "kill_switch_loss_usd")
    refuses({**a1, ("engine", "max_exposure_usd"): "132.8"}, "max_exposure_usd")
    refuses({**a1, ("engine", "target_notional_usd"): "0"}, "target_notional_usd")
    refuses({**a1, ("engine", "aging_add_stop_mode"): "maybe"}, "aging_add_stop_mode")
    refuses({key: value for key, value in a1.items() if key != ("engine", "aging_add_stop_s")}, "aging_add_stop_s")
    refuses({key: value for key, value in a1.items() if key != ("engine", "clip_taper_p")}, "clip_taper_p")
    refuses({**a1, ("engine", "usd_cap_k"): "-1"}, "usd_cap_k")
    refuses({**a1, ("engine", "clip_taper_p"): "9"}, "clip_taper_p")
    # The four keys are profile/install-only: `--set` refuses each by name (live_tunable: false).
    import tempfile as _tempfile
    with _tempfile.TemporaryDirectory() as _tmp:
        _cfg = Path(_tmp) / "live.yaml"
        _cfg.write_text("engine:\n  symbol: UP-USDT-SWAP\n  strategy: active_l2\n", encoding="utf-8")
        for assignment in ("engine.usd_cap_k=12", "engine.aging_add_stop_s=600",
                           "engine.clip_taper_p=2", "engine.aging_add_stop_mode=soft",
                           "engine.usd_cap_stop_mult=0.5", "engine.usd_cap_exposure_mult=1.5",
                           "engine.aging_budget_u_s=600", "engine.aging_budget_taper_p=3",
                           "engine.aging_budget_taper_min=1",
                           "engine.refresh_price_bps=25", "engine.as_skew_vol_scale_ref_bps=125",
                           "engine.depth_shift_bps=50"):
            try:
                set_key(str(_cfg), assignment)
            except ValueError as error:
                assert "is the operator's" in str(error), (assignment, str(error))
            else:
                raise AssertionError(f"set_key accepted {assignment}")
    # 2026-12-26 tick-regime hardening: the bps rulers are profile/install-only flags, emitted from the profile and
    # refused beside their tick-count twins (one threshold in two units). The staged UP c2 profile carries them.
    tick_hard = {**base_pos, ("engine", "target_notional_usd"): "4.30", ("engine", "usd_cap_k"): "12",
                 ("engine", "usd_cap_stop_mult"): "0.5", ("engine", "usd_cap_exposure_mult"): "1.5",
                 ("engine", "kill_switch_loss_usd"): "25.8", ("engine", "max_exposure_usd"): "77.4",
                 ("engine", "inventory_limit"): "500000000", ("engine", "quote_distance_bps"): "50",
                 ("engine", "layer_step_bps"): "25", ("engine", "refresh_price_bps"): "25",
                 ("engine", "jump_bps"): "38", ("engine", "as_skew_vol_scale_ref_bps"): "125",
                 ("engine", "depth_shift_bps"): "50", ("engine", "as_skew_steady"): "true"}
    validate(tick_hard)
    th_flags = flags(tick_hard)
    for expected in ("--quote-distance-bps=50", "--layer-step-bps=25", "--refresh-price-bps=25",
                     "--jump-bps=38", "--as-skew-vol-scale-ref-bps=125", "--depth-shift-bps=50"):
        assert expected in th_flags, (expected, th_flags)
    for bad_needle, extra in (
        ("one refresh threshold", {"engine": {"refresh_price_ticks": "1"}}),
        ("one volatility reference", {"engine": {"as_skew_vol_scale_ref": "5"}}),
    ):
        candidate = {**tick_hard}
        for section, entries in extra.items():
            for key, value in entries.items():
                candidate[(section, key)] = value
        result = profile_conflicts(candidate, "<tick-hard>")
        assert any(bad_needle in e for e in result["errors"]), (bad_needle, result)
    # research/up-live-keys: per-profile s/e + promoted clocks/activity/budget/tick-skew emit flags, validate their
    # parents, and keep the defaults-writing argv equal to the omitted one.
    live_keys = {**base_pos, ("engine", "target_notional_usd"): "4.30", ("engine", "usd_cap_k"): "12",
                 ("engine", "usd_cap_stop_mult"): "0.5", ("engine", "usd_cap_exposure_mult"): "1.5",
                 ("engine", "kill_switch_loss_usd"): "25.8", ("engine", "max_exposure_usd"): "77.4",
                 ("engine", "inventory_limit"): "500000000", ("engine", "quote_distance_bps"): "15",
                 ("engine", "aging_add_stop_s"): "600", ("engine", "aging_add_stop_clock"): "activity",
                 ("engine", "aging_activity_short_s"): "60", ("engine", "aging_activity_median_s"): "300",
                 ("engine", "aging_activity_lo"): "0.5", ("engine", "aging_activity_hi"): "2.0",
                 ("engine", "aging_budget_u_s"): "600", ("engine", "aging_budget_taper_p"): "2",
                 ("engine", "aging_budget_taper_min"): "1", ("engine", "aging_budget_clock"): "activity",
                 ("engine", "as_skew_ticks"): "10", ("engine", "as_skew_steady"): "true"}
    validate(live_keys)
    lk_flags = flags(live_keys)
    for expected in ("--usd-cap-k=12", "--usd-cap-stop-mult=0.5", "--usd-cap-exposure-mult=1.5",
                     "--kill-switch-loss-usd=25.8", "--max-exposure-usd=77.4",
                     "--aging-add-stop-clock=activity", "--aging-activity-median-s=300",
                     "--aging-budget-u-s=600", "--aging-budget-taper-min=1", "--aging-budget-clock=activity",
                     "--as-skew-ticks=10", "--as-skew-steady"):
        assert expected in lk_flags, (expected, lk_flags)
    assert "--inventory-limit=500000000" not in lk_flags, lk_flags
    # s/e defaults are skipped; a defaults-writing profile gives the omitted argv.
    lk_defaults = {**base_pos, ("engine", "usd_cap_k"): "0", ("engine", "aging_add_stop_clock"): "wall",
                   ("engine", "aging_budget_u_s"): "0", ("engine", "aging_budget_taper_p"): "2",
                   ("engine", "aging_budget_taper_min"): "0", ("engine", "aging_budget_clock"): "wall",
                   ("engine", "aging_budget_tick_scale"): "linear",
                   ("engine", "aging_add_stop_tick_scale"): "", ("engine", "aging_add_stop_max_s"): "1800",
                   ("engine", "aging_activity_short_s"): "60", ("engine", "aging_activity_median_s"): "900",
                   ("engine", "aging_activity_lo"): "0.25", ("engine", "aging_activity_hi"): "4.0",
                   ("engine", "as_skew_ticks"): "0", ("engine", "usd_cap_stop_mult"): "1.8604651162790697",
                   ("engine", "usd_cap_exposure_mult"): "7.720930232558141"}
    assert flags(lk_defaults) == flags(base_pos), (flags(lk_defaults), flags(base_pos))
    refuses({**live_keys, ("engine", "kill_switch_loss_usd"): "96"}, "25.80")
    refuses({**live_keys, ("engine", "max_exposure_usd"): "398.4"}, "77.40")
    refuses({**live_keys, ("engine", "usd_cap_stop_mult"): "0"}, "usd_cap_stop_mult")
    refuses({key: value for key, value in live_keys.items() if key != ("engine", "usd_cap_k")}, "usd_cap_k")
    refuses({**live_keys, ("engine", "aging_budget_clock"): "activity",
             ("engine", "aging_budget_u_s"): "0"}, "aging_budget_u_s")
    refuses({**live_keys, ("engine", "aging_activity_lo"): "0.5", ("engine", "aging_budget_clock"): "wall",
             ("engine", "aging_add_stop_clock"): "wall"}, "activity clock")
    tick_case = {k: v for k, v in live_keys.items() if k != ("engine", "quote_distance_bps")}
    tick_case[("engine", "aging_budget_clock")] = "tick"
    refuses(tick_case, "quote_distance_bps")
    skew_case = {k: v for k, v in live_keys.items() if k != ("engine", "as_skew_steady")}
    refuses(skew_case, "as_skew_steady")
    tick_max = {k: v for k, v in live_keys.items() if k != ("engine", "aging_add_stop_clock")}
    tick_max[("engine", "aging_add_stop_tick_scale")] = "linear"
    tick_max[("engine", "aging_add_stop_max_s")] = "300"
    refuses(tick_max, "aging_add_stop_max_s")
    refuses({**live_keys, ("engine", "aging_add_stop_tick_scale"): "linear"}, "two aging clocks")
    refuses({**live_keys, ("engine", "aging_add_stop_s"): "0", ("engine", "aging_budget_u_s"): "0",
             ("engine", "aging_budget_taper_p"): "2", ("engine", "aging_budget_taper_min"): "0",
             ("engine", "aging_budget_clock"): "wall"}, "aging_add_stop_s")
    # engine-decouple Phase A conflict lint: the three legal tracked profiles have zero errors/warnings, inert/legal
    # pairs are annotations only, and each hard conflict names itself.
    for legal in ("profiles/up_v2_c1.yaml", "profiles/up_v2_c2.yaml", "profiles/up_v2_c2_tick00001.yaml",
                  "profiles/nes_v1.yaml"):
        path = Path(__file__).resolve().parents[2] / legal
        if path.is_file():
            result = profile_conflicts(parse(path.read_text(), str(path)), legal)
            assert not result["errors"] and not result["warnings"], (legal, result)
            assert result["annotations"], (legal, "the legal profiles carry inert/role annotations")
    def conflict(**overrides):
        base = {("engine", "symbol"): "UP-USDT-SWAP", ("engine", "strategy"): "active_l2",
                ("engine", "target_notional_usd"): "4.30", ("engine", "usd_cap_k"): "12",
                ("engine", "inventory_limit"): "500000000", ("engine", "max_exposure_usd"): "77.4"}
        for key, value in overrides.items():
            section, _, name = key.partition("__")
            base[(section, name)] = value
        return profile_conflicts(base, "<lint>")
    ok = conflict()
    assert not ok["errors"] and not ok["warnings"], ok
    assert any("inert placeholder" in a for a in ok["annotations"]), ok["annotations"]
    assert any("declared exposure ceiling" in a for a in ok["annotations"]), ok["annotations"]
    for overrides, needle in (
        ({"engine__quote_distance_bps": "15", "engine__base_spread_ticks": "3"}, "two units"),
        ({"engine__delta0_spread": "true", "engine__quote_distance_bps": "15"}, "two A rulers"),
        ({"engine__inventory_limit": "190000000"}, "ignored under usd_cap_k"),
        ({"engine__inventory_shift_ticks": "5"}, "deprecated"),
        ({"engine__pause_ticks_per_second": "6", "engine__pause_bps_per_second": "100"}, "one halt"),
        ({"engine__jump_bps": "12", "engine__jump_ticks": "4"}, "one trigger"),
        ({"engine__refresh_price_ticks": "1", "engine__refresh_price_bps": "25"}, "one refresh threshold"),
        ({"engine__as_skew_vol_scale_ref": "5", "engine__as_skew_vol_scale_ref_bps": "125"}, "one volatility reference"),
        ({"engine__extra_layers": "1", "engine__max_depth_ratio": "0.001"}, "both build a ladder"),
        ({"engine__own_share_cap": "1000000", "engine__target_notional_usd": "0"}, "own_share_cap needs"),
        ({"engine__q_med_window_sec": "120"}, "q_med_window_sec"),
        ({"engine__depth_ladder_max": "5"}, "depth_ladder_max"),
    ):
        result = conflict(**overrides)
        assert result["errors"] and any(needle in e for e in result["errors"]), (overrides, result)
    legal_pairs = conflict(engine__delta0_spread="true", engine__base_spread_ticks="3",
                           engine__quote_distance_bps=None)
    # delta0 + base is legal on NES (annotation), reduce_only_exit without a clock is cold/inert (annotation only)
    nos = conflict(engine__delta0_spread="true", engine__base_spread_ticks="3", engine__reduce_only_exit="true")
    assert not nos["errors"] and not nos["warnings"], nos
    assert any("cold-start/tiling" in a for a in nos["annotations"]), nos["annotations"]
    assert any("cold/inert without a wind-down clock" in a for a in nos["annotations"]), nos["annotations"]
    winddown = conflict(engine__reduce_only_exit="true", engine__wind_down_end="23:30",
                        engine__wind_down_skew_minutes="20")
    assert not winddown["errors"] and not winddown["warnings"], winddown
    assert any("active: the wind-down closes reduce-only" in a for a in winddown["annotations"]), winddown["annotations"]
    for overrides, needle in (
        ({"engine__l5_guard": "true", "engine__depth_depletion_pct": "0.5",
          "engine__depth_depletion_ticks": "2", "engine__depth_depletion_ttl_ms": "1000"}, "both retreat"),
        ({"engine__min_spread_ticks": "4", "engine__max_spread_ticks": "4"}, "empty quoting band"),
        ({"engine__dyn_budget_hi": "3"}, "inert while it is off"),
    ):
        result = conflict(**overrides)
        assert not result["errors"] and result["warnings"], (overrides, result)
        assert any(needle in w for w in result["warnings"]), (overrides, result)
    assert "engine.inventory_shift_ticks" in DEPRECATED, DEPRECATED
    try:
        set_key(str(_cfg), "engine.inventory_shift_ticks=5")
    except ValueError as error:
        assert "deprecated" in str(error), str(error)
    else:
        raise AssertionError("set_key accepted the deprecated inventory_shift_ticks")
    # --- Phase 2 (lane B): the v2 complete hot snapshot (`--write-reload`) and its reader-side gates ---
    hot_cfg = """link:
  market_endpoint: 127.0.0.1:8765
  venue_endpoint: 127.0.0.1:8766
  venue_max_orders: 200000
  venue_orders_per_second: 20
  venue_max_notional: 50
engine:
  symbol: UP-USDT-SWAP
  strategy: active_l2
  live_orders: true
  target_notional_usd: 10.75
  usd_cap_k: 12
  usd_cap_stop_mult: 0.1827907
  usd_cap_exposure_mult: 1.5
  kill_switch_loss_usd: 23.58
  max_exposure_usd: 193.5
  inventory_limit: 500000000
  refresh_price_bps: 7
  linear_skew_off: true
  as_skew_steady: true
  as_skew_vol_scale_ref_bps: 32
  close_out: true
schedule:
  boundary: "00:00-00:01 standby 0 0 3 0"
  day: "00:01-24:00 active 100000000 500000000 3 10"
"""
    def hot_fields(path):
        return dict(line.split("=", 1) for line in Path(path).read_text().splitlines() if "=" in line)

    def hot_refuses(config, out, expect, **kwargs):
        try:
            write_reload(str(config), str(out), **kwargs)
        except ValueError as error:
            assert expect in str(error), (expect, str(error))
        else:
            raise AssertionError(f"{expect!r} was accepted")

    with _tempfile.TemporaryDirectory() as _hot:
        _dir = Path(_hot)
        p = _dir / "live.yaml"
        p.write_text(hot_cfg)
        out = _dir / "schedule-up.txt"
        summary = write_reload(str(p), str(out), at="2026-12-31T01:05:00Z")
        f = hot_fields(out)
        assert f["version"] == "2" and f["rows"] == "2" and f["mode"] == "schedule", f
        assert len(f["config_hash"]) == 64 and len(f["schedule_hash"]) == 64
        assert f["schedule_hash"] == hashlib.sha256(f["schedule"].encode()).hexdigest()
        # The snapshot's hash is the canonical payload's, and the fields equal what the flags give the engine.
        snap = hot_snapshot(parse(p.read_text(), str(p)))
        assert f["config_hash"] == hot_config_hash(snap), f
        assert f["target_notional_usd"] == "10.75" and f["inventory_limit"] == "0", f
        assert f["refresh_price_bps"] == "7" and f["refresh_price_ticks"] == "0", f
        assert f["as_skew_bps"] == "0" and f["linear_skew_off"] == "true", f
        assert f["as_skew_vol_scale_ref_bps"] == "32" and f["as_skew_inward_round"] == "false", f
        assert f["owner_go"] == "" and f["apply"] == "now" and f["source"] == "operator", f
        assert "baseline=none" in summary and "intent=none" in summary, summary
        assert not (out.with_suffix(".txt.tmp")).exists() and out.with_suffix(".yaml").exists()
        # `at` must be strictly newer than the sidecar last written: a second write at the same clock is refused.
        hot_refuses(p, out, "stale-at", at="2026-12-31T01:05:00Z")
        # Newer at, same config: no change, same hash, no `changed=` list.
        again = write_reload(str(p), str(out), at="2026-12-31T01:06:00Z")
        assert f"config_hash={f['config_hash']}" in again and "intent=none" in again and "changed=" not in again, again
        # A runtime JSON without config_version is a pre-Phase-2 engine: the v2 writer refuses rather than write a
        # snapshot the old engine would read as schedule-only.
        old_runtime = Path(str(out) + ".old-runtime.json")
        old_runtime.write_text('{"regime": "active", "mid": 0.05}\n')
        try:
            write_reload(str(p), str(out), runtime_json=str(old_runtime), at="2026-12-31T01:06:30Z")
        except ValueError as error:
            assert "engine-predates-v2-reload" in str(error), str(error)
        else:
            raise AssertionError("a v2 sidecar was written over an old-engine runtime JSON")
        new_runtime = Path(str(out) + ".new-runtime.json")
        new_runtime.write_text('{"regime": "active", "mid": 0.05, "config_version": 2}\n')
        write_reload(str(p), str(out), runtime_json=str(new_runtime), at="2026-12-31T01:06:35Z")
        old_runtime.unlink()
        new_runtime.unlink()
        # Mode-only change needs no owner-go: drain arms, active releases, and the intent is `mode`.
        write_reload(str(p), str(out), at="2026-12-31T01:07:00Z", mode="drain")
        assert hot_fields(out)["mode"] == "drain"
        assert "intent=mode" in write_reload(str(p), str(out), at="2026-12-31T01:08:00Z", mode="active")
        # N1 (review): the reader is scp'd to /tmp by --ops reload-config; a shallow __file__ must not IndexError in
        # the seat-manifest lookup, and a manifest tree beside the tool must still resolve.
        import tempfile as _tempfile
        with _tempfile.TemporaryDirectory() as _scratch:
            _root = Path(_scratch)
            (_root / "config" / "seats").mkdir(parents=True)
            (_root / "config" / "seats" / "up.yaml").write_text("instrument: UP-USDT-SWAP\ncontract_size: 10\n")
            assert _seat_ct_val("UP-USDT-SWAP", here=_root / "tools" / "live" / "live_config.py") == 10.0
        # A shallow path must not raise; on a host with the deployed bundle the /opt/toyquant/config/seats fallback
        # answers, on a dev checkout no manifest is reachable (None). No symbol -> None either way.
        assert _seat_ct_val("NO-SUCH-SYMBOL", here=Path("/tmp/toyquant-live-config.py")) is None
        assert _seat_ct_val("UP-USDT-SWAP", here=Path("/tmp/toyquant-live-config.py")) in (None, 10.0)
        assert hot_fields(out)["mode"] == "active"
        try:
            write_reload(str(p), str(out), at="2026-12-31T01:09:00Z", mode="standby")
        except ValueError as error:
            assert "schedule, active, drain" in str(error), str(error)
        else:
            raise AssertionError("mode=standby was accepted by --write-reload")
        # Upsize: N0/stop/exposure increased together (linked envelope); owner-go and operator source are required.
        upsized = (hot_cfg.replace("target_notional_usd: 10.75", "target_notional_usd: 34.4")
                   .replace("kill_switch_loss_usd: 23.58", "kill_switch_loss_usd: 75.456")
                   .replace("max_exposure_usd: 193.5", "max_exposure_usd: 619.2"))
        p.write_text(upsized)
        hot_refuses(p, out, "upsize-needs-owner-go:target_notional_usd,kill_switch_loss_usd,max_exposure_usd",
                    at="2026-12-31T01:10:00Z", mode="schedule")
        hot_refuses(p, out, "upsize-needs-operator-source", at="2026-12-31T01:10:00Z", mode="schedule",
                    owner_go="TOK", source="patrol")
        up_summary = write_reload(str(p), str(out), at="2026-12-31T01:10:00Z", mode="schedule", owner_go="TOK")
        fu = hot_fields(out)
        assert fu["owner_go"] == "TOK" and fu["target_notional_usd"] == "34.4", fu
        assert "intent=resize" in up_summary and "target_notional_usd:10.75->34.4" in up_summary, up_summary
        # Downsize needs no owner-go and is a `resize`.
        p.write_text(hot_cfg)
        down = write_reload(str(p), str(out), at="2026-12-31T01:11:00Z", mode="schedule")
        assert hot_fields(out)["target_notional_usd"] == "10.75" and "intent=resize" in down, down
        # The wall: an opening clip over link.venue_max_notional is refused when a mark prices it, and by the
        # target-notional floor before a mark exists.
        big = (hot_cfg.replace("target_notional_usd: 10.75", "target_notional_usd: 60")
               .replace("kill_switch_loss_usd: 23.58", "kill_switch_loss_usd: 131.609304")
               .replace("max_exposure_usd: 193.5", "max_exposure_usd: 1080"))
        p.write_text(big)
        hot_refuses(p, out, "clip-over-wall: target_notional_usd 60", at="2026-12-31T01:12:00Z",
                    mode="schedule", owner_go="TOK")
        hot_refuses(p, out, "clip-over-wall: opening clip", at="2026-12-31T01:12:00Z", mode="schedule",
                    owner_go="TOK", mark=0.02468, ct_val=10.0)
        # A restart-required key changed in the yaml is refused by name (only a restart applies it).
        restart = hot_cfg.replace("close_out: true", "close_out: false")
        p.write_text(restart)
        hot_refuses(p, out, "restart-required:engine.close_out", at="2026-12-31T01:13:00Z", mode="schedule")
        # The v1 writer is unchanged: no version= line, same hash/rows/schedule shape.
        old = _dir / "schedule-old.txt"
        write_schedule(str(_dir / "live.yaml"), str(old))
        assert "version=" not in old.read_text(), old.read_text()

    # K=0 seats: the reader's default refresh ruler, the armed-limit gate, and disabling the USD cap.
    k0_cfg = """link:
  market_endpoint: 127.0.0.1:8765
  venue_endpoint: 127.0.0.1:8766
  venue_max_orders: 200000
  venue_orders_per_second: 20
engine:
  symbol: NES-USDT-SWAP
  strategy: active_l2
  live_orders: true
  target_notional_usd: 8.6
  inventory_limit: 100000000
  kill_switch_loss_usd: 20
  max_exposure_usd: 100
  close_out: true
schedule:
  day: "00:00-24:00 active 100000000 100000000 3 0"
"""
    with _tempfile.TemporaryDirectory() as _hot:
        _dir = Path(_hot)
        p = _dir / "live.yaml"
        p.write_text(k0_cfg)
        out = _dir / "schedule-nes.txt"
        write_reload(str(p), str(out), at="2026-12-31T02:00:00Z")
        f = hot_fields(out)
        # Neither ruler named: the snapshot carries the factory's tick default, never 0/0 (which would freeze refresh).
        assert f["refresh_price_bps"] == "0" and f["refresh_price_ticks"] == "2", f
        assert f["usd_cap_k"] == "0" and f["inventory_limit"] == "100000000", f
        p.write_text(k0_cfg.replace("kill_switch_loss_usd: 20", "kill_switch_loss_usd: 0")
                     .replace("max_exposure_usd: 100", "max_exposure_usd: 0"))
        hot_refuses(p, out, "cannot-disable-kill-switch", at="2026-12-31T02:01:00Z")
        # Disabling the USD cap is refused even when stop/exposure are kept as independent limits.
        cap_cfg = (k0_cfg.replace("target_notional_usd: 8.6", "target_notional_usd: 10.75")
                   .replace("inventory_limit: 100000000", "inventory_limit: 500000000")
                   .replace("kill_switch_loss_usd: 20", "kill_switch_loss_usd: 23.58")
                   .replace("max_exposure_usd: 100", "max_exposure_usd: 193.5"))
        # (a baseline with an armed USD cap first)
        p.write_text(cap_cfg.replace("  target_notional_usd: 10.75\n",
                                     "  target_notional_usd: 10.75\n  usd_cap_k: 12\n"
                                     "  usd_cap_stop_mult: 0.1827907\n  usd_cap_exposure_mult: 1.5\n"))
        out2 = _dir / "schedule-up.txt"
        write_reload(str(p), str(out2), at="2026-12-31T02:00:00Z")
        p.write_text(cap_cfg)
        hot_refuses(p, out2, "cannot-disable-usd-cap", at="2026-12-31T02:01:00Z")

    # The tracked live profiles render a valid v2 snapshot with a deterministic hash.
    for legal in ("profiles/up_v2_c2_85d_bps_pathb_n1075.yaml", "profiles/aeon_p2_400.yaml"):
        path = Path(__file__).resolve().parents[2] / legal
        if not path.is_file():
            continue
        with _tempfile.TemporaryDirectory() as _hot:
            p = Path(_hot) / "live.yaml"
            p.write_text(path.read_text())
            out = Path(_hot) / "schedule-seat.txt"
            write_reload(str(p), str(out), at="2026-12-31T01:05:00Z")
            first = hot_fields(out)["config_hash"]
            out.unlink()
            (Path(_hot) / "schedule-seat.yaml").unlink()
            write_reload(str(p), str(out), at="2026-12-31T01:05:00Z")
            assert hot_fields(out)["config_hash"] == first == hot_config_hash(
                hot_snapshot(parse(p.read_text(), str(p)))), legal

    # Phase 3 (stateless Exchange-SSOT start): the two adopted-start keys are parsed, their defaults are omitted from
    # the argv (a defaults-writing profile gives the same command line as one that omits them), `drain` reaches the
    # command line only when written, and the couplings the engine refuses are refused at `--check`.
    adopted = """
link:
  market_endpoint: 127.0.0.1:8765
  venue_endpoint: 127.0.0.1:8766
  venue_max_orders: 20
engine:
  symbol: UP-USDT-SWAP
  strategy: active_l2
  live_orders: true
  starting_cash: venue
  order_size: 10000000
  inventory_limit: 100000000
  max_exposure_usd: 200
  starting_position: venue-adopted
  adopt_over_cap: refuse
"""
    adopted_flags = flags(parse(adopted, "adopted"))
    assert "--starting-position=venue-adopted" in adopted_flags, adopted_flags
    assert not any(f.startswith("--adopt-over-cap") for f in adopted_flags), adopted_flags
    flat_omitted = adopted.replace("  starting_position: venue-adopted\n", "").replace("  adopt_over_cap: refuse\n", "")
    flat_written = flat_omitted.replace("  max_exposure_usd: 200\n",
                                        "  max_exposure_usd: 200\n  starting_position: flat\n  adopt_over_cap: refuse\n")
    assert flags(parse(flat_omitted, "flat-omitted")) == flags(parse(flat_written, "flat-written")), \
        "a defaults-writing profile produced a different argv"
    assert not any(f.startswith(("--starting-position", "--adopt-over-cap"))
                   for f in flags(parse(flat_omitted, "flat-omitted")))
    drain_flags = flags(parse(adopted.replace("adopt_over_cap: refuse", "adopt_over_cap: drain"), "drain"))
    assert "--adopt-over-cap=drain" in drain_flags, drain_flags
    for bad, needle in (
        (adopted.replace("  live_orders: true\n", ""), "live_orders"),
        (adopted.replace("  starting_cash: venue\n", "  starting_cash: 1000\n"), "starting_cash: venue"),
        (adopted.replace("starting_position: venue-adopted", "starting_position: flat")
                .replace("adopt_over_cap: refuse", "adopt_over_cap: drain"), "only applies"),
        (adopted.replace("venue-adopted", "carried"), "starting_position must be"),
        (adopted.replace("adopt_over_cap: refuse", "adopt_over_cap: flatten"), "adopt_over_cap must be"),
    ):
        try:
            flags(parse(bad, "bad adopted"))
        except ValueError as error:
            assert needle in str(error), (needle, str(error))
        else:
            raise AssertionError(f"a bad adopted-start file was accepted: {needle}")
    print("self-test OK")
    return 0


def set_key(path, assignment, add=False):
    """Set one key, or several as `a=1,b=2`, in place and atomically -- with a backup, and everything else refused.

    The file is the operator's, so this does not rewrite it as YAML: it replaces the line that carries each key and keeps
    that line's comment and indentation. A key that is not in `SETTABLE` is refused by name (a size, a loss limit or the
    seat is a trading decision), an unknown key is refused by `parse`, and the result is put through the same couplings the
    engine would enforce before anything is written. The old file is kept as `<path>.<UTC stamp>`.

    Several keys at once, because one of them landing and another being refused is a file that describes a session nobody
    registered: the card's four budget values are one edit or none, and the write happens after every check has passed.
    """
    assignments = []
    for part in assignment.split(","):
        name, equal, value = part.partition("=")
        name, value = name.strip(), value.strip()
        if not equal or not name or not value:
            raise ValueError(f"`{part.strip()}` is not KEY=VALUE")
        section, _, key = name.partition(".")
        if (section, key) not in FLAGS and (section, key) not in POSITIONAL and (section, key) not in POSITIONAL_OPTIONAL:
            raise ValueError(f"{name} is not a live setting this engine takes")
        if name in DEPRECATED:
            raise ValueError(f"{name} is deprecated: active_l2 refuses it (legacy inventory_aware_l2 only); --set does not "
                             f"write a dead key -- remove it from the file by hand if present "
                             f"({SCHEMA_ROWS[name].get('reopen_conditions', 'see registry')})")
        if name not in SETTABLE:
            raise ValueError(f"{name} is the operator's, not the instrument's: this tool sets only "
                             f"{', '.join(sorted(SETTABLE))}")
        assignments.append((section, key, name, value))
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    values = parse(text, path)
    previous = {name: values.get((section, key), "(absent)") for section, key, name, _ in assignments}
    for section, key, _, value in assignments:
        values[(section, key)] = value
    validate(values, path)
    lines = text.splitlines()
    for section, key, name, value in assignments:
        current = ""
        replaced = False
        for index, raw in enumerate(lines):
            code, has_comment, comment = raw.partition("#")
            stripped = code.strip()
            if not stripped:
                continue
            if not raw.startswith((" ", "\t")):
                current = stripped.split(":", 1)[0].strip()
                continue
            if current == section and stripped.startswith(key + ":"):
                indent = raw[: len(raw) - len(raw.lstrip())]
                lines[index] = f"{indent}{key}: {value}" + (f"    #{comment}" if has_comment else "")
                replaced = True
                break
        if not replaced:
            if not add:
                raise ValueError(f"{path} has no `{key}` under `{section}:` to replace; add it by hand, so a new key is a "
                                 f"decision -- or pass --add to append it under its section")
            current = ""
            last = None
            indent_used = "  "
            for index, raw in enumerate(lines):
                stripped = raw.split("#", 1)[0].strip()
                if not stripped:
                    continue
                if not raw.startswith((" ", "\t")):
                    current = stripped.split(":", 1)[0].strip()
                    continue
                if current == section:
                    last = index
                    indent_used = raw[: len(raw) - len(raw.lstrip())]
            if last is None:
                raise ValueError(f"{path} has no `{section}:` section to add `{key}` under")
            stamp_note = datetime.now(timezone.utc).strftime("%Y-%m-%d")
            lines.insert(last + 1, f"{indent_used}{key}: {value}    # set by --set on {stamp_note}")
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    # The stamp has one-second resolution, so two edits inside the same second would share a name and the second would
    # overwrite the first backup -- which is the one thing a backup must not do (measured by the self-test, 2026-11-28).
    backup = f"{path}.{stamp}"
    suffix = 1
    while os.path.exists(backup):
        backup = f"{path}.{stamp}-{suffix}"
        suffix += 1
    shutil.copy2(path, backup)
    with open(path, "w", encoding="utf-8") as handle:
        handle.write("\n".join(lines) + "\n")
    changed = "; ".join(f"{name} = {value} (was {previous[name]})" for _, _, name, value in assignments)
    return f"{path}: {changed}; the previous file is {backup}"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--set", metavar="KEY=VALUE[,KEY=VALUE]",
                        help="set the keys the instrument owns or the owner delegated (engine.order_burst=4"
                             ",link.venue_max_orders=3000), atomically; refuses every other key by name")
    parser.add_argument("--add", action="store_true",
                        help="append a --set key whose line is absent under its section, with the date in a comment; "
                             "without it an absent key is refused, because a new key is a decision")
    parser.add_argument("--file", metavar="FILE", help="the file --set edits (a copy is kept beside it)")
    parser.add_argument("--flags", metavar="FILE", help="print the engine's arguments for this file, one a line")
    parser.add_argument("--check", metavar="FILE", help="parse the file and say whether it is a live configuration")
    parser.add_argument("--conflicts", metavar="FILE",
                        help="engine-decouple conflict lint: errors, warnings and annotations for a profile "
                             "(exits 1 on errors or warnings; annotations alone exit 0)")
    parser.add_argument("--resolve-window", action="store_true",
                        help="apply the window_overrides block for the UTC clock (the unit's start does; a derivation "
                             "tool leaves the file as written)")
    parser.add_argument("--write-schedule", metavar="OUT", default=None,
                        help="write the SIGHUP sidecar (hash/rows/schedule) the engine swaps on SIGHUP; needs --check FILE")
    parser.add_argument("--write-reload", metavar="OUT", default=None,
                        help="Phase 2: write the v2 complete hot snapshot (version=2, envelope, config/schedule hashes, "
                             "all hot keys, schedule) the engine validates and applies whole-file; needs --check FILE")
    parser.add_argument("--owner-go", metavar="TOKEN", default="",
                        help="the owner's approval token; required by --write-reload for any upsize (N0/K/stop/exposure/"
                             "inventory_limit) and recorded in the [CONFIG_RELOAD] cut-over line")
    parser.add_argument("--intent", choices=("resize", "mode", "quote", "rollback", "none"), default=None,
                        help="the reload's intent recorded in the envelope (default: derived from the change)")
    parser.add_argument("--mode", choices=("schedule", "active", "drain"), default=None,
                        help="the operator mode the snapshot carries (default: the running config's mode, else schedule); "
                             "`drain` arms the reduce-only latch, `active`/`schedule` releases it")
    parser.add_argument("--source", choices=("operator", "patrol", "test"), default="operator",
                        help="who wrote the snapshot (default operator); an upsize needs source=operator")
    parser.add_argument("--apply", choices=("now", "boundary"), default="now",
                        help="apply the snapshot at the engine's next safe point (now, the default) or at the next row "
                             "boundary")
    parser.add_argument("--at", metavar="UTC", default=None,
                        help="the snapshot's UTC clock `YYYY-MM-DDTHH:MM:SSZ` (default: now); must be strictly newer "
                             "than the sidecar the engine last took")
    parser.add_argument("--previous-config", metavar="FILE", default=None,
                        help="the previously rendered yaml for the restart-required diff (default: the saved "
                             "<out>.yaml baseline beside the sidecar)")
    parser.add_argument("--runtime-json", metavar="FILE", default=None,
                        help="the engine's runtime JSON for the upsize/armed-limit baseline and the wall mark "
                             "(default: runtime-<seat>.json beside the sidecar)")
    parser.add_argument("--ct-val", type=float, default=None,
                        help="the contract value (contract_size*multiplier) for the exact wall check (default: the "
                             "seat manifest's contract_size for the symbol)")
    parser.add_argument("--mark", type=float, default=None,
                        help="the current mark for the wall check (default: the runtime JSON's mid)")
    parser.add_argument("--now", metavar="HH:MM",
                        help="resolve window_overrides at this UTC clock (the default: now) -- the deploy's check of "
                             "both session windows without waiting for the clock")
    arguments = parser.parse_args()
    if arguments.self_test:
        return self_test()
    if arguments.set:
        if not arguments.file:
            parser.error("--set needs --file: the file it edits")
        try:
            print(set_key(arguments.file, arguments.set, add=arguments.add))
        except (OSError, ValueError) as error:
            print(f"Error: {error}", file=sys.stderr)
            return 1
        return 0
    if not arguments.flags and not arguments.check and not arguments.conflicts and not arguments.write_reload:
        parser.error("name --flags FILE, --check FILE or --conflicts FILE")
    if arguments.write_reload and not arguments.check:
        parser.error("--write-reload needs --check FILE: the config it snapshots")
    target = arguments.flags or arguments.check or arguments.conflicts
    try:
        with open(target, encoding="utf-8") as handle:
            values = parse(handle.read(), target)
    except (OSError, ValueError) as error:
        # A missing file is an error that names it, and an unknown key names itself: neither is a table of zeros.
        print(f"Error: {error}", file=sys.stderr)
        return 1
    if arguments.write_schedule:
        try:
            print(write_schedule(arguments.check, arguments.write_schedule))
        except (OSError, ValueError) as error:
            print(f"Error: {error}", file=sys.stderr)
            return 2
        return 0
    now = None
    if arguments.now:
        hours, _, minutes = arguments.now.partition(":")
        try:
            now = datetime.now(timezone.utc).replace(hour=int(hours), minute=int(minutes), second=0, microsecond=0)
        except (TypeError, ValueError):
            print(f"Error: --now {arguments.now!r} is not a UTC HH:MM", file=sys.stderr)
            return 2
    if arguments.write_reload:
        try:
            print(write_reload(arguments.check, arguments.write_reload, owner_go=arguments.owner_go,
                               intent=arguments.intent, mode=arguments.mode, source=arguments.source,
                               apply=arguments.apply, at=arguments.at, previous_config=arguments.previous_config,
                               runtime_json=arguments.runtime_json, ct_val=arguments.ct_val, mark=arguments.mark,
                               resolve=bool(arguments.resolve_window), now=now))
        except (OSError, ValueError) as error:
            print(f"Error: {error}", file=sys.stderr)
            return 2
        return 0
    # The window resolution is opt-in: the unit's own start asks for it (the clock there is the window's), while a tool
    # that reads a profile for a derivation or a check (install_profile's inventory, the seat render's checks) sees the
    # file as written -- the base keys -- never a window that happens to contain the tool's own run time.
    if arguments.resolve_window:
        values = resolve_window(values, now)
    if arguments.conflicts:
        result = profile_conflicts(values, target)
        for message in result["errors"]:
            print(f"CONFLICT error: {message}", file=sys.stderr)
        for message in result["warnings"]:
            print(f"CONFLICT warning: {message}", file=sys.stderr)
        for message in result["annotations"]:
            print(f"CONFLICT annotation: {message}")
        print(f"{target}: conflicts errors={len(result['errors'])} warnings={len(result['warnings'])} "
              f"annotations={len(result['annotations'])}")
        return 1 if (result["errors"] or result["warnings"]) else 0
    if arguments.check:
        # `--check` is the one-command question "is this file a live configuration", so it runs the couplings too: a file
        # that parses and would be refused by the engine on the host is not a live configuration.  The conflict lint
        # (engine-decouple Phase A) runs too: errors refuse the file; warnings are printed (the legal profiles have none).
        try:
            validate(values, target)
        except ValueError as error:
            print(f"Error: {error}", file=sys.stderr)
            return 1
        result = profile_conflicts(values, target)
        if result["errors"]:
            for message in result["errors"]:
                print(f"Error: {message}", file=sys.stderr)
            return 1
        for message in result["warnings"]:
            print(f"warning: {message}", file=sys.stderr)
        print(f"{target}: {len(values)} setting(s), a live configuration")
        return 0
    try:
        printed = flags(values)
    except ValueError as error:
        # The couplings are validated inside `flags`, so this is where a file that parses but would be refused on the host
        # becomes one sentence instead of a unit that exits 1 and is restarted every five seconds.
        print(f"Error: {error}", file=sys.stderr)
        return 1
    print("\n".join(printed))
    return 0

if __name__ == "__main__":
    sys.exit(main())
