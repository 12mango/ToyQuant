#!/usr/bin/env python3
"""Write `config/params_schema.yaml`: the one declaration of the live keys, and the C++ generated from it.

A live key is not one fact in one file. Its *name, flag, type, range, group, live-file role* are the schema's own
declaration; its *default* is still the C++ `AppConfig` member initializer (the struct is not generated yet); and
`quadrant`, `kind`, `authority`, `unit`, `evidence_ref` and `derived_from` remain in `config/param_registry.json`,
where the classification is authored. The stages moved in that order:

  * Stage 1 made the schema a mirror, generated from all three places;
  * Stage 2 made it the file `tools/live/live_config.py` reads at run time;
  * Stage 3 makes it the declaration the C++ is generated from: `--cpp` writes the flag -> member parse table, the
    range checks (carrying the parser's own refusal sentence, kept in the YAML as the comment on the line) and the
    `--help` paragraphs whose every flag is a live key. The hand-written `key ==` branches are gone.

The authored fields are `name`, `flag`, `type`, `range`, `group`, `live_tunable`, `live_required`, `position` (the
positional order `ws` reads), `cpp_field`, and the live-file couplings `live_refused`, `requires` and
`required_with`. A positional key's range still comes from the other site that refuses a bad value (a path, an
endpoint, the strategy name), named in its comment; `default` is read from the member so a struct initializer that
drifts from the file fails the gate.

`--write` rewrites the file and `--check` refuses drift by re-rendering and comparing. `--cpp <header>` writes the
generated C++ and is what the build's custom command calls. `tools/gate/check_params.py --schema` is the gate: it
reconciles the file against the C++ member defaults, the generated entries and the registry, key by key.

    python3 tools/gate/params_schema_gen.py --write
    python3 tools/gate/params_schema_gen.py --check
    python3 tools/gate/params_schema_gen.py --cpp out/build/linux-debug/generated/app_config_gen.h
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCHEMA = ROOT / "config" / "params_schema.yaml"
REGISTRY = ROOT / "config" / "param_registry.json"
HEADER = ROOT / "src" / "app" / "app_config.h"
CPP = ROOT / "src" / "app" / "app_config.cpp"

REGISTRY_FIELDS = ("quadrant", "kind", "authority", "unit", "evidence_ref")
# Engine-decouple Phase A lifecycle metadata: every key carries `okx_status` (active/cold/deprecated); cold/deprecated
# keys carry `reopen_conditions`; conditional keys carry `applies_when` (the role/precedence the conflict lint reads).
OKX_FIELDS = ("okx_status", "applies_when", "reopen_conditions")
# The fields one row carries, in the order the file writes them. The first block is declared here; the rest is derived.
ROW_FIELDS = ("name", "type", "default", "range", "group", "live_tunable", "live_required", "position", "flag",
              "cpp_field", "live_refused", "requires", "required_with",
              "quadrant", "kind", "authority", "unit", "evidence_ref", "derived_from",
              "okx_status", "applies_when", "reopen_conditions")

INTEGER_TYPES = ("uint64_t", "int64_t", "std::size_t", "size_t", "uint16_t", "int")
TYPE_MAP = {
    "uint64_t": "integer",
    "int64_t": "integer",
    "std::size_t": "integer",
    "size_t": "integer",
    "uint16_t": "integer",
    "int": "integer",
    "double": "number",
    "bool": "boolean",
    "std::string": "string",
    "QueueModel": "enum",
}
# A C++ member's type is not always the value's type: a USD field may also take the word `venue`, and the wind-down's
# clock is stored as minutes from midnight.
TYPE_OVERRIDES = {
    "engine.starting_cash": "number_or_word",
    "engine.wind_down_end": "clock",
    "engine.strategy": "enum",
}
# A positional key's reader carries no value check: its range is the other site that refuses a bad value, and the
# comment keeps "where did this come from" answerable. A flag's range is declared in its own row since Stage 3.
KEY_RANGES = {
    "link.market_endpoint": (
        {"pattern": "host:port", "port_min": 1, "port_max": 65535},
        'app_config.cpp ws: "ws endpoint must be host:port" and "ws port must be an integer from 1 to 65535"'),
    "engine.symbol": (
        {"min_length": 1},
        'app_config.cpp ws: "ws symbol cannot be empty"'),
    "engine.quantity_scale": (
        {"min": 1},
        'app_config.cpp ws: "quantity scale must be a positive integer"'),
    "engine.queue_model": (
        {"values": ["conservative", "prorata", "lumpy", "optimistic"]},
        'app_config.cpp ws: "queue model must be conservative, prorata, lumpy, or optimistic"'),
}
# The couplings the live reader evaluates, authored with the row that carries them. They are declarations of a relation
# between keys, not a second copy of the allowlist; `live_config.validate` is the evaluator.
COUPLING_FIELDS = ("live_refused", "requires", "required_with")


def read(path):
    return path.read_text(encoding="utf-8")


def read_schema():
    """The authored rows: `name`, `flag`, `group`, the two live booleans, the position, the C++ member and couplings."""
    try:
        import yaml
    except ImportError:  # pragma: no cover -- the gate and CI both carry PyYAML
        raise SystemExit("params_schema_gen: needs PyYAML (python3 -c 'import yaml')")
    if not SCHEMA.exists():
        raise SystemExit(f"params_schema_gen: {SCHEMA} does not exist; the schema is the source this generator fills")
    data = yaml.safe_load(read(SCHEMA))
    if not isinstance(data, dict) or data.get("schema") != 1:
        raise SystemExit(f"params_schema_gen: {SCHEMA} is not a schema: 1 document")
    rows = data.get("params")
    if not isinstance(rows, dict) or not rows:
        raise SystemExit(f"params_schema_gen: {SCHEMA} has no non-empty `params` mapping")
    return rows


def registry():
    data = json.loads(read(REGISTRY))
    if not isinstance(data, dict) or not data:
        raise SystemExit(f"params_schema_gen: {REGISTRY} is not a non-empty object")
    return data


def cpp_header(header_text=None):
    """The `AppConfig` members: name -> {type, default, literal, implicit}."""
    lines = (header_text or read(HEADER)).splitlines()
    start = next((i for i, line in enumerate(lines) if line.startswith("struct AppConfig")), None)
    if start is None:
        raise SystemExit(f"params_schema_gen: {HEADER} has no `struct AppConfig`")
    fields = {}
    depth = 0
    for number in range(start, len(lines)):
        line = lines[number]
        depth += line.count("{") - line.count("}")
        if depth != 1 or number == start:
            continue
        match = re.match(r"\s+(?:const\s+)?([A-Za-z_][\w:<>]*)\s+([A-Za-z_]\w*)\s*(?:=\s*(.+?))?;\s*(?://.*)?$",
                         line)
        if not match:
            continue
        cpp_type, name, literal = match.group(1), match.group(2), match.group(3)
        fields[name] = {
            "type": cpp_type,
            "literal": literal.strip() if literal else None,
            "line": number + 1,
        }
    return fields


def strategy_names(cpp_text=None):
    text = cpp_text or read(CPP)
    match = re.search(r"kStrategyNames = \{(.*?)\};", text, re.S)
    if not match:
        raise SystemExit(f"params_schema_gen: {CPP} has no kStrategyNames array")
    return re.findall(r'"([^"]+)"', match.group(1))


def cpp_default(cpp_type, literal, name):
    if literal is None:
        if cpp_type == "std::string":
            return ""
        raise SystemExit(f"params_schema_gen: AppConfig::{name} has no initializer and no implicit default")
    if cpp_type == "std::string":
        if len(literal) < 2 or literal[0] != '"' or literal[-1] != '"':
            raise SystemExit(f"params_schema_gen: AppConfig::{name} has a non-literal string default {literal!r}")
        return literal[1:-1]
    if cpp_type in INTEGER_TYPES:
        return int(literal)
    if cpp_type == "double":
        return float(literal)
    if cpp_type == "bool":
        if literal not in ("true", "false"):
            raise SystemExit(f"params_schema_gen: AppConfig::{name} has a non-bool default {literal!r}")
        return literal == "true"
    if cpp_type == "QueueModel":
        return literal.split("::")[-1].lower()
    raise SystemExit(f"params_schema_gen: AppConfig::{name} is a {cpp_type}, which this generator cannot type")


def build():
    """The whole rows: the declared fields, with type/default/range and the classification filled in from their sources."""
    specs = registry()
    declared = read_schema()
    cpp_text = read(CPP)
    fields = cpp_header()
    declared_raw = read_declared_rows()
    rows = {}
    positions = {}
    for key in sorted(declared):
        row = declared[key]
        section, dot, name = key.partition(".")
        if not dot or not section or not name:
            raise SystemExit(f"params_schema_gen: {key!r} is not `section.name`")
        if key not in specs:
            raise SystemExit(f"params_schema_gen: {key} is a live key the registry does not classify")
        flag = row.get("flag")
        if not isinstance(flag, str):
            raise SystemExit(f"params_schema_gen: {key} has no `flag`; a positional declares `flag: ''`")
        cpp_field = row.get("cpp_field")
        if not cpp_field:
            raise SystemExit(f"params_schema_gen: {key} has no `cpp_field`")
        if cpp_field not in fields:
            raise SystemExit(f"params_schema_gen: {key} maps to AppConfig::{cpp_field}, which does not exist")
        for field in ("live_tunable", "live_required"):
            if not isinstance(row.get(field), bool):
                raise SystemExit(f"params_schema_gen: {key}: {field} is {row.get(field)!r}, not true/false")
        cpp_type = fields[cpp_field]["type"]
        declared_type = TYPE_OVERRIDES.get(key, TYPE_MAP.get(cpp_type))
        if declared_type is None:
            raise SystemExit(f"params_schema_gen: {key} has C++ type {cpp_type}, which has no schema type")
        default = cpp_default(cpp_type, fields[cpp_field]["literal"], cpp_field)
        position = row.get("position")
        if flag:
            if position is not None:
                raise SystemExit(f"params_schema_gen: {key} is a flag and the schema gives it position {position}")
            # Stage 3 flips the direction: this row's parse table, value range and refusal sentence are generated
            # into C++ (`--cpp`), so the row is the declaration and the header is the copy. `type` and `default`
            # are still read from the AppConfig member above -- the struct itself is not generated yet -- and
            # `check_params --schema` proves the generated entry writes that member. The range's source comment is
            # kept verbatim from the file so `--write` stays idempotent.
            value_range = row.get("range")
            range_source = declared_raw.get(key, {}).get("_comments", {}).get("range")
            if value_range is None or not range_source:
                raise SystemExit(f"params_schema_gen: {key} has no `range` and source comment")
        else:
            if not isinstance(position, int):
                raise SystemExit(f"params_schema_gen: {key} is positional and has no integer `position`")
            if position in positions:
                raise SystemExit(f"params_schema_gen: {key} and {positions[position]} both claim position {position}")
            positions[position] = key
            if key == "engine.strategy":
                value_range = {"values": strategy_names(cpp_text)}
                range_source = 'app_config.cpp: kStrategyNames, "unsupported strategy name"'
            elif key in KEY_RANGES:
                value_range, range_source = KEY_RANGES[key]
            else:
                raise SystemExit(f"params_schema_gen: positional {key} has no range source")
        for field in COUPLING_FIELDS:
            value = row.get(field)
            if value is None:
                continue
            if not isinstance(value, str) or not value:
                raise SystemExit(f"params_schema_gen: {key}: {field} is {value!r}, not a non-empty string")
            if field in ("requires", "required_with") and value not in declared:
                raise SystemExit(f"params_schema_gen: {key}: {field} names {value}, which the schema does not declare")
        if declared_type == "boolean":
            value_range = {"values": [True, False]}
            range_source = "the flag's presence: it is a switch, not an argument"
        if value_range is None:
            raise SystemExit(f"params_schema_gen: {key}'s parse branch has a refusal this generator cannot read into "
                             f"a range")
        rows[key] = {
            "name": key,
            "type": declared_type,
            "default": default,
            "range": value_range,
            "group": section,
            "live_tunable": row["live_tunable"],
            "live_required": row["live_required"],
            "position": position if not flag else None,
            "flag": flag,
            "cpp_field": cpp_field,
            "live_refused": row.get("live_refused"),
            "requires": row.get("requires"),
            "required_with": row.get("required_with"),
            "quadrant": specs[key]["quadrant"],
            "kind": specs[key]["kind"],
            "authority": specs[key]["authority"],
            "unit": specs[key]["unit"],
            "evidence_ref": specs[key]["evidence_ref"],
            "derived_from": specs[key].get("derived_from"),
            "okx_status": specs[key].get("okx_status"),
            "applies_when": specs[key].get("applies_when"),
            "reopen_conditions": specs[key].get("reopen_conditions"),
            "_default_source": f"app_config.h: {cpp_field} = {fields[cpp_field]['literal']}"
                               if fields[cpp_field]["literal"] is not None
                               else f"app_config.h: {cpp_field} (default-constructed empty)",
            "_range_source": range_source,
            "_tunable_source": "the tool's SETTABLE is this field" if row["live_tunable"]
                               else "not live-tunable",
        }
    if sorted(positions) != list(range(1, len(positions) + 1)):
        raise SystemExit(f"params_schema_gen: the positional positions are {sorted(positions)}, not 1..{len(positions)}")
    extra = sorted(set(specs) - set(declared))
    if extra:
        raise SystemExit(f"params_schema_gen: the registry classifies keys the schema does not declare: {', '.join(extra)}")
    return rows


def scalar(value):
    if value is True:
        return "true"
    if value is False:
        return "false"
    if isinstance(value, int):
        return str(value)
    if isinstance(value, float):
        return repr(value)
    text = str(value)
    if text == "":
        return "''"
    if re.fullmatch(r"[A-Za-z0-9_./+:%-]+", text) and not text.startswith("-"):
        return text
    return json.dumps(text, ensure_ascii=False)


def range_scalar(value_range):
    parts = []
    for name in ("min", "max", "exclusive_min", "exclusive_max", "min_length", "port_min", "port_max"):
        if name in value_range:
            parts.append(f"{name}: {scalar(value_range[name])}")
    if "pattern" in value_range:
        parts.append(f"pattern: {scalar(value_range['pattern'])}")
    if "values" in value_range:
        parts.append("values: [" + ", ".join(scalar(item) for item in value_range["values"]) + "]")
    if "special_values" in value_range:
        parts.append("special_values: [" + ", ".join(scalar(item) for item in value_range["special_values"]) + "]")
    return "{" + ", ".join(parts) + "}"


HEADER_TEXT = """\
# The live parameters, one row a key: what a live file may carry, and how the engine's parser reads it.
#
# `python3 tools/gate/params_schema_gen.py --write` writes this file and `--check` refuses drift; a key is declared, never
# invented: `name`, `flag`, `group`, `live_tunable`, `live_required`, `position`, `cpp_field` and the couplings
# (`live_refused`, `requires`, `required_with`) are the declaration this file owns, `type`/`default`/`range` are derived
# from the AppConfig member and the parse branch in src/app/app_config.*, and
# quadrant/kind/authority/unit/evidence_ref/derived_from from config/param_registry.json. `range` constrains a *named*
# value; `default` is what the engine holds when the flag is absent, which is often 0/"" ("off") and outside a positive
# range. `live_tunable` is what the tool's `SETTABLE` is; `live_required` is what a live file must name.
#
# `tools/live/live_config.py` reads this file at run time: its allowlist, flags, switches, required keys, positional
# order and couplings are these rows. Since 2026-12-02 the C++ parser is generated from it too
# (`params_schema_gen.py --cpp`), so the schema is the one declaration the runtime, the docs and the engine read;
# `--check` still holds every derived field to its source, and `check_params --schema` proves every row against the
# C++ side and the registry.
schema: 1
params:
"""


def render(rows):
    lines = [HEADER_TEXT.rstrip("\n")]
    for key in sorted(rows):
        row = rows[key]
        lines.append(f"  {key}:")
        lines.append(f"    name: {key}")
        lines.append(f"    type: {scalar(row['type'])}")
        lines.append(f"    default: {scalar(row['default'])}  # {row['_default_source']}")
        lines.append(f"    range: {range_scalar(row['range'])}  # {row['_range_source']}")
        lines.append(f"    group: {scalar(row['group'])}")
        lines.append(f"    live_tunable: {scalar(row['live_tunable'])}  # {row['_tunable_source']}")
        lines.append(f"    live_required: {scalar(row['live_required'])}")
        if row.get("position") is not None:
            lines.append(f"    position: {scalar(row['position'])}")
        flag = scalar(row["flag"])
        lines.append(f"    flag: {flag}" if row["flag"] else "    flag: ''  # positional in ws mode")
        lines.append(f"    cpp_field: {scalar(row['cpp_field'])}")
        for field in COUPLING_FIELDS:
            if row.get(field):
                lines.append(f"    {field}: {scalar(row[field])}")
        for field in REGISTRY_FIELDS:
            lines.append(f"    {field}: {scalar(row[field])}")
        if row["derived_from"]:
            lines.append(f"    derived_from: {scalar(row['derived_from'])}")
        for field in OKX_FIELDS:
            if row.get(field):
                lines.append(f"    {field}: {scalar(row[field])}")
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------------------------------------------------------
# Stage 3: the C++ parse table, range checks and `--help` paragraphs generated from the schema.
#
# A row with an empty `flag` is positional: `parse_config` reads it from argv by position, ordered by the schema's
# `position`, so its reader stays hand-written. Every other row emits one entry below -- its flag string, the member it
# writes, its range check carrying the parser's own refusal sentence, and the `--help` paragraph for the keys whose
# paragraph names only live flags. The schema is read here with a small stdlib reader rather than PyYAML because this
# generator runs inside the C++ build, which must not depend on a Python package.

# Three flags do not parse like their type: the two integers read with `stream >>` (which accepts a trailing suffix)
# rather than strict `from_chars`, and three refusals the branch records and then keeps parsing. They are pinned here,
# in one place, because the schema carries a type and a range but not an extraction.
FLAG_UINT_STREAM = frozenset({"engine.depth_ladder_max", "engine.wind_down_skew_minutes"})
# `--usd-cap-k` keeps the strict full-spelling double reader its replay branch had (`4abc` is refused, not read as 4);
# every other generated double keeps the historical `stream >>` form.
FLAG_STRICT_DOUBLE = frozenset({"engine.usd_cap_k"})
FLAG_NON_FATAL = frozenset({"engine.amend_deadband_ticks", "engine.pause_ticks_per_second",
                            "engine.pause_bps_per_second"})
# `--ws-seconds` was the one branch that streamed straight into the member, so a value that parses but is refused
# (a negative) stays in `AppConfig` when the parse returns false. Kept, because the parse result is the measurement.
FLAG_DIRECT_PARSE = frozenset({"engine.ws_seconds"})
# One distance in two units: the second of the pair refuses while the first is set, whichever order they arrive in.
_BASE_SPREAD_CONFLICT = ("--base-spread-ticks and --quote-distance-bps set one distance in two units; name one")
FLAG_CONFLICTS = {
    "engine.base_spread_ticks": ("base_spread_bps", _BASE_SPREAD_CONFLICT),
    "engine.quote_distance_bps": ("base_spread_ticks", _BASE_SPREAD_CONFLICT),
}
# A live session's wall clock, refused in a file replay before the value is read.
FLAG_MODE_GUARD = {
    "engine.ws_seconds": ("AppMode::WebSocket",
                          "--ws-seconds is a ws flag: it bounds a live session, which a file replay does not need"),
}
# The reasons a generated check exists, where the hand-written branch carried one. They moved here with the flag
# strings so the generated entry is the one place a reader of the parser meets the flag and its rationale.
FLAG_NOTES = {
    "engine.starting_cash": (
        "The cash the account starts with. It is also the exposure ceiling and the baseline the live venue-equity",
        "[RECON] compares against, which is why a live run against an account that already holds a balance has to",
        "pass that balance here: the replay default of 1000 is an assumption, not the venue's number."),
    "engine.post_only": (
        "Add-liquidity-only, which the venue enforces rather than the strategy: an order that would trade on arrival is",
        "cancelled instead, so a quote that arrived after the market went through it pays nothing rather than the taker",
        "rate. It has no value, because there is nothing to say beyond \"on\"."),
    "engine.close_out": (
        "Close the position at the end of the input, at the touch, and report what the exit cost. Nothing sets it by",
        "default: a run that stops with a position has marked it rather than closed it, and that is what the recorded",
        "numbers describe."),
    "engine.close_out_cross_bps": (
        "How far through the touch a live close may cross. 0 is the in-process touch; a live venue needs a band because",
        "its book is not the market leg's last snapshot."),
    "engine.flatten_reduce_only": (
        "Mark the flatten order reduce-only in replay, as it already is on a live venue, so a global --post-only",
        "override does not cancel it before it can cross, and deliver the close that runs after the feed has ended at",
        "the last book so it fills under order latency. Off by default: every recorded run's settled numbers keep the",
        "EOD-bid convention."),
    "engine.quote_distance_bps": (
        "The quote distance as an economic distance rather than a tick count, and the one-sided retreat at high",
        "inventory."),
    "engine.live_orders": (
        "The live order leg: ADR 0005 decision 3's second opt-in, the socket it reaches, and the adapter's own cap. The",
        "cap is a required companion rather than a default, because decision 4 puts a bound below the strategy's",
        "controls and a live leg with no bound is the case that decision forbids."),
    "link.venue_orders_per_second": (
        "The adapter's rate bound, beside its session cap: the cap bounds what a run may place, this bounds how fast,",
        "which is the shape of the risk a strategy that replaces its quotes actually carries."),
    "engine.record_orders": (
        "Where a run writes the order leg -- what went out and what came back -- as <prefix>_orders.csv."),
}
# `--help` paragraphs whose every flag is a live key. The text was the hand-written paragraph in `print_usage`, moved
# here so it is emitted beside the table it documents; the label is the paragraph's own opening word, and the keys are
# what it documents (checked against the schema below). Mixed paragraphs -- a live flag sharing a line with a
# hand-written one -- stay in `app_config.cpp`, because moving them would move a field this stage does not generate.
HELP_PARAGRAPHS = {
    'end of session': (
        ('engine.close_out', 'engine.close_out_cross_bps', 'engine.flatten_reduce_only'),
        (
            "   end of session: --close-out flattens whatever the run is holding at the end of the input, at the touch, and prints [WIND-DOWN] with the half spread and the taker fee the exit cost in basis points. Without it a run that stops with a position has marked it at the last midpoint rather than closed it, and its [PNL] is that mark. --close-out-cross-bps=N puts the closing IOC N basis points through the midpoint, which a live venue needs because its book is not the market leg's last snapshot. --flatten-reduce-only marks the flatten order reduce-only in replay as it already is on a live venue, so a global --post-only override does not cancel it before it can cross, and it delivers the close that runs after the feed has ended at the last book, because that order's arrival is one order latency past the tape's last event and a replay has no later event to advance it with; off by default, so recorded runs keep their EOD-bid settle convention. --close-out-on-stop closes a live clean stop/SIGTERM after the cancel machine (default false: stop is cancel-only, the operator flattens explicitly); --close-out-on-boundary keeps the scheduled boundary close-out (default true; a reload or patrol apply=now never closes); the legacy --close-out remains the replay end-of-feed close and the boundary master\n"
        ),
    ),
    'order leg': (
        ('engine.record_orders', 'engine.log_queue_book', 'engine.log_shadow_state'),
        (
            '   order leg: --record-orders=PREFIX writes <prefix>_orders.csv -- every submission, cancel and execution report of the session, in order -- which `RecordedVenue` replays as the venue; without it nothing is written and no number moves. --log-book-queue appends five write-only book-side queue columns (queue_ahead_book, queue_share_book, level_depth_book, sweep_book, order_age_book) to every row, computed from the engine\'s own L2 view and our resting orders; it needs --record-orders, is off by default so the record and every replay are unchanged, and nothing in the strategy reads it. --log-shadow-state appends twelve more write-only V1 observation columns -- the queue tracker (queue_ahead_tracked, queue_share_tracked, level_depth_tracked, sweep_tracked, order_age_tracked), the L1 shadow (fv_shadow_bps, sigma_short_shadow_bps, delta_bps_shadow) and the EV/cancel shadow (ev_keep_shadow_bps, ev_new_shadow_bps, eps_shadow_bps, shadow_decision) -- after those five; it needs --record-orders and --log-book-queue, is off by default (the 19- and 24-column records are byte-identical), nothing in the strategy, matcher or accounting reads it, and the reader accepts 19-, 24- or 36-column files\n'
        ),
    ),
    'live order leg': (
        ('engine.live_orders', 'link.venue_endpoint', 'link.venue_max_orders', 'link.venue_max_notional', 'link.venue_orders_per_second'),
        (
            "   live order leg: --live-orders --venue-endpoint=HOST:PORT --venue-max-orders=N makes the venue the relay's order channel instead of the in-process matcher (l2_replay and ws only); the three are required together, and the cap is the adapter's own, below the strategy's limits. --venue-max-notional=USD adds the cap a reader can price: one order's notional, computed with the accounting's own helper. --venue-orders-per-second=N bounds how fast the session places: the session cap alone leaves a maker that replaces its quotes refused for the rest of the run, and a rate is the shape of that risk. A close is exempt from both caps\n"
        ),
    ),
    'limits': (
        ('engine.max_exposure_usd', 'engine.kill_switch_loss_usd', 'engine.starting_cash',
         'engine.starting_position', 'engine.adopt_over_cap'),
        (
            '   limits: --max-exposure-usd=N is the exposure ceiling the summary measures the run against, enforced rather than reported once it is named, and --kill-switch-loss-usd=N latches when the loss reaches N dollars, closes the position it was holding at the touch and refuses every order after that. --starting-cash=USD is the cash the account starts with (default 1000), which is also that ceiling and the baseline the live venue-equity [RECON] compares against; --starting-cash=venue reads that cash from the account at start, so a balance the tests have moved needs no edit in a file. --starting-position=flat|venue-adopted (ws with --live-orders and --starting-cash=venue only; default flat) adopts the venue position at start after an instrument-scoped cancel loop, two agreeing position reads and the L_max/exposure bound, at the opening equity and adoption mark; --adopt-over-cap=refuse|drain decides whether an over-bound adopted position is refused (default) or adopted closing-side only, never flipped, never flattened\n'
        ),
    ),
    'risk': (
        ('engine.fat_finger_bps', 'engine.max_orders_per_second', 'engine.order_burst'),
        (
            '   risk: --fat-finger-bps=X refuses an order priced more than X basis points from the current midpoint, and --max-orders-per-second=X with --order-burst=N caps submissions with a token bucket; 0 leaves each of them off\n'
        ),
    ),
    'gate': (
        ('engine.markout_cover',),
        (
            "   gate: --markout-cover (l2_replay, active_l2) quotes only where the capture also covers what passive fills at that distance have cost, measured from the venue's prints, and reports [GATE]\n"
        ),
    ),
    'exit': (
        ('engine.reduce_only_exit',),
        (
            "   exit: --reduce-only-exit makes the wind-down's closing side a taker at the touch for what is carried and never more, so the last minutes flatten without opening the other side\n"
        ),
    ),
    'latency': (
        ('link.order_latency_us', 'link.cancel_latency_us'),
        (
            "   latency: --order-latency-us=N and --cancel-latency-us=N hold an order or a cancel for N microseconds of the market's own clock before the venue sees it, which is what being slow costs and the one part of the order lifecycle a replay can model directly\n"
        ),
    ),
}


# The two flags whose value needs a validator the generic table cannot express: the schedule's UTC-day tiling
# (`parse_schedule`) and the runtime state file's absolute path. Their rows still declare the flag -- the docs, the
# allowlist, the type and the live keys derive from the row -- but the flag-to-member table leaves them to their
# hand-written branch, which is the one reader. Without this set the generated entry and the branch would both parse the
# same token, and the schema check caught it on 2026-12-07: `--schedule` and `--runtime-json` still had hand-written
# branches while the table claimed them.
HAND_WRITTEN_FLAG_KEYS = frozenset({"engine.schedule", "engine.runtime_json"})


def generated_flag_keys(rows):
    """The schema keys whose parse table is generated: every flag row whose value the table can own, in schema order."""
    return sorted(key for key, row in rows.items() if row.get("flag") and key not in HAND_WRITTEN_FLAG_KEYS)


def _comment_cut(text):
    """`field: value  # comment` -> (value text, comment text or None), the comment cut outside quotes."""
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
        if char == "#" and (index == 0 or text[index - 1] in " \t"):
            return "".join(out).strip(), text[index + 1:].strip()
        out.append(char)
    return "".join(out).strip(), None


def _split_top(text):
    """Split a comma list outside `[...]` and quotes."""
    parts = []
    start = 0
    depth = 0
    quote = None
    for index, char in enumerate(text):
        if quote:
            if char == quote:
                quote = None
            continue
        if char in "\"'":
            quote = char
        elif char == "[":
            depth += 1
        elif char == "]":
            depth -= 1
        elif char == "," and depth == 0:
            parts.append(text[start:index])
            start = index + 1
    parts.append(text[start:])
    return [part for part in (item.strip() for item in parts) if part]


def _scalar_value(text):
    text = text.strip()
    if text in ("''", '""'):
        return ""
    if len(text) >= 2 and text[0] == '"' and text[-1] == '"':
        try:
            return json.loads(text)
        except ValueError:
            return text[1:-1]
    if len(text) >= 2 and text[0] == "'" and text[-1] == "'":
        return text[1:-1]
    if text in ("true", "false"):
        return text == "true"
    if re.fullmatch(r"-?\d+", text):
        return int(text)
    if re.fullmatch(r"-?\d+\.\d+", text):
        return float(text)
    return text


def _parse_range(text):
    """`{min: 0}` -> {'min': 0}; the schema writes every range inline, which is the shape read here."""
    text = text.strip()
    if len(text) < 2 or text[0] != "{" or text[-1] != "}":
        raise SystemExit(f"params_schema_gen: range {text!r} is not an inline {{...}} mapping")
    value_range = {}
    for part in _split_top(text[1:-1]):
        name, colon, value = part.partition(":")
        if not colon:
            raise SystemExit(f"params_schema_gen: range item {part!r} is not `name: value`")
        value = value.strip()
        if value.startswith("[") and value.endswith("]"):
            value_range[name.strip()] = [_scalar_value(item) for item in _split_top(value[1:-1])]
        else:
            value_range[name.strip()] = _scalar_value(value)
    return value_range


def read_declared_rows():
    """The schema as the C++ generator reads it: one row a key, its fields and their source comments. Stdlib only."""
    rows = {}
    current = None
    in_params = False
    for number, raw in enumerate(read(SCHEMA).splitlines(), start=1):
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
                raise SystemExit(f"params_schema_gen: {SCHEMA.name}:{number}: bad or duplicate key {key!r}")
            rows[key] = {"_comments": {}}
            current = key
            continue
        if indent == 4 and ":" in stripped and current is not None:
            body, comment = _comment_cut(stripped)
            field, _, value = body.partition(":")
            field = field.strip()
            value = value.strip()
            rows[current][field] = _parse_range(value) if field == "range" else _scalar_value(value)
            if comment:
                rows[current]["_comments"][field] = comment
            continue
        raise SystemExit(f"params_schema_gen: {SCHEMA.name}:{number}: cannot read {stripped!r}")
    for key, row in rows.items():
        if row.get("name") != key:
            raise SystemExit(f"params_schema_gen: {SCHEMA.name}: {key}: name is {row.get('name')!r}")
        for field in ("type", "range", "group", "live_tunable", "live_required", "flag", "cpp_field"):
            if field not in row:
                raise SystemExit(f"params_schema_gen: {SCHEMA.name}: {key}: missing {field}")
    return rows


def _flag_kind(key, row):
    declared = row["type"]
    if declared == "boolean":
        return "switch"
    if declared == "string":
        return "string"
    if declared == "clock":
        return "clock"
    if declared == "number_or_word":
        return "number_or_word"
    if declared == "integer":
        return "uint_stream" if key in FLAG_UINT_STREAM else "unsigned"
    if declared == "number":
        return "double"
    raise SystemExit(f"params_schema_gen: {key} is a {declared}, which the C++ table cannot parse")


def _refusal(key, comments):
    quoted = re.findall(r'"([^"]*)"', comments.get(key, {}).get("range", ""))
    if not quoted:
        raise SystemExit(f"params_schema_gen: {key} has no refusal sentence in its range comment")
    return quoted[0]


def _float_literal(value):
    return repr(float(value))


def _range_checks(key, row, variable="parsed"):
    """The C++ value checks the schema's range asks for, in the order the hand-written branch applied them."""
    value_range = row["range"]
    kind = _flag_kind(key, row)
    checks = []
    if kind in ("unsigned", "uint_stream"):
        if "min" in value_range:
            minimum = int(value_range["min"])
            if minimum == 1:
                checks.append(f"{variable} == 0")
            elif minimum != 0:
                checks.append(f"{variable} < {minimum}")
        if "max" in value_range:
            checks.append(f"{variable} > {int(value_range['max'])}")
    elif kind in ("double", "number_or_word"):
        if "min" in value_range:
            checks.append(f"{variable} < {_float_literal(value_range['min'])}")
        if "exclusive_min" in value_range:
            checks.append(f"!({variable} > {_float_literal(value_range['exclusive_min'])})")
        if "max" in value_range:
            checks.append(f"{variable} > {_float_literal(value_range['max'])}")
        if "exclusive_max" in value_range:
            checks.append(f"!({variable} < {_float_literal(value_range['exclusive_max'])})")
    return checks


def _cpp_literal(text):
    return json.dumps(text, ensure_ascii=True)


def render_cpp(rows):
    """The generated header: one table entry a live flag, its range check, and the live `--help` paragraphs."""
    keys = generated_flag_keys(rows)
    comments = {key: row.get("_comments", {}) for key, row in read_declared_rows().items()}
    out = [
        "// Generated by tools/gate/params_schema_gen.py --cpp from config/params_schema.yaml.",
        "// The flag -> member parse table, the value ranges and the live `--help` paragraphs. Edit the schema,",
        "// or this generator's policy table, and regenerate; a hand edit here is overwritten by the next build.",
        "#pragma once",
        "",
        "#include <array>",
        "#include <charconv>",
        "#include <cstddef>",
        "#include <cstdint>",
        "#include <ostream>",
        "#include <sstream>",
        "#include <string>",
        "#include <string_view>",
        "#include <system_error>",
        "",
        '#include "app/app_config.h"',
        "",
        "namespace app_config_gen",
        "{",
        "enum class SetResult",
        "{",
        "    Accepted,",
        "    Refused,",
        "    // The hand-written branch recorded this refusal and kept parsing; it is preserved rather than silently",
        "    // promoted to a fatal one, because a command line that parsed before still parses.",
        "    ErrorSet,",
        "};",
        "",
        "struct LiveFlag",
        "{",
        "    std::string_view flag;",
        "    bool takes_value;",
        "    std::size_t index;",
        "};",
        "",
        "inline bool parse_unsigned_value(std::string_view text, uint64_t& result)",
        "{",
        "    if (text.empty()) return false;",
        "    const char* begin = text.data();",
        "    const char* end = begin + text.size();",
        "    const auto parsed = std::from_chars(begin, end, result);",
        "    return parsed.ec == std::errc{} && parsed.ptr == end;",
        "}",
        "",
        "inline bool stream_int(std::string_view text, int& result)",
        "{",
        "    std::istringstream stream{std::string(text)};",
        "    return static_cast<bool>(stream >> result);",
        "}",
        "",
        "inline bool stream_uint(std::string_view text, uint64_t& result)",
        "{",
        "    std::istringstream stream{std::string(text)};",
        "    return static_cast<bool>(stream >> result);",
        "}",
        "",
        "inline bool stream_double(std::string_view text, double& result)",
        "{",
        "    std::istringstream stream{std::string(text)};",
        "    return static_cast<bool>(stream >> result);",
        "}",
        "",
        "inline bool parse_double_value(std::string_view text, double& result)",
        "{",
        "    if (text.empty()) return false;",
        "    const char* begin = text.data();",
        "    const char* end = begin + text.size();",
        "    const auto parsed = std::from_chars(begin, end, result);",
        "    return parsed.ec == std::errc{} && parsed.ptr == end;",
        "}",
        "",
        "inline constexpr std::array<LiveFlag, " + str(len(keys)) + "> kLiveFlags = {{",
    ]
    value_flags = []
    for index, key in enumerate(keys):
        row = rows[key]
        flag = row["flag"]
        if not isinstance(flag, str) or not flag:
            raise SystemExit(f"params_schema_gen: {key} declares a non-string flag")
        # The schema writes the flag without its argument separator (`--order-size`); a boolean is a bare switch and
        # every other type takes `=VALUE`, which is the form the hand-written constants used.
        if row["type"] == "boolean":
            takes_value = False
            cli_flag = flag
        else:
            takes_value = True
            cli_flag = flag if flag.endswith("=") else flag + "="
        out.append("    {" + _cpp_literal(cli_flag) + ", " + ("true" if takes_value else "false") + ", " +
                   str(index) + "u},")
        if takes_value:
            value_flags.append(cli_flag)
    # The lookup walks the table in schema order and matches a value flag by prefix, so one value flag being a prefix
    # of another would silently route the longer argument to the shorter entry. A duplicate is the same failure.
    if len(set(value_flags)) != len(value_flags):
        raise SystemExit("params_schema_gen: two live flags are the same command-line form")
    for index, first in enumerate(value_flags):
        for second in value_flags[index + 1:]:
            if first.startswith(second) or second.startswith(first):
                raise SystemExit(f"params_schema_gen: {first} and {second} overlap as prefixes")
    out += [
        "}};",
        "",
        "inline const LiveFlag* find_live_flag(std::string_view argument)",
        "{",
        "    for (const LiveFlag& entry : kLiveFlags)",
        "    {",
        "        if (entry.takes_value)",
        "        {",
        "            if (argument.size() >= entry.flag.size() &&",
        "                argument.substr(0, entry.flag.size()) == entry.flag)",
        "                return &entry;",
        "        }",
        "        else if (argument == entry.flag)",
        "        {",
        "            return &entry;",
        "        }",
        "    }",
        "    return nullptr;",
        "}",
        "",
        "inline SetResult apply_live_flag(const LiveFlag& entry, AppConfig& cfg, std::string_view argument,",
        "                                 std::string& error)",
        "{",
        "    const std::string_view value =",
        "        entry.takes_value ? argument.substr(entry.flag.size()) : std::string_view{};",
        "    switch (entry.index)",
        "    {",
    ]
    for index, key in enumerate(keys):
        row = rows[key]
        kind = _flag_kind(key, row)
        field = row["cpp_field"]
        guard = FLAG_MODE_GUARD.get(key)
        conflict = FLAG_CONFLICTS.get(key)
        result = "SetResult::ErrorSet" if key in FLAG_NON_FATAL else "SetResult::Refused"
        for note in FLAG_NOTES.get(key, ()):
            out.append(f"    // {note}")
        out.append(f"    // {key}")
        out.append(f"    case {index}:")
        out.append("    {")
        if kind == "switch":
            out.append(f"        cfg.{field} = true;")
        elif kind == "string":
            # A string flag's `values` range is its allowlist: a hand-written closed set (e.g. hard|soft) is checked
            # here, where it is refused by name, so a profile cannot hand the engine an unknown mode.
            allowed_values = row.get("range", {}).get("values")
            if allowed_values:
                message = _refusal(key, comments)
                mismatches = " && ".join(f"value != {_cpp_literal(str(v))}" for v in allowed_values)
                out.append(f"        if ({mismatches})")
                out.append("        {")
                out.append(f"            error = {_cpp_literal(message)};")
                out.append(f"            return {result};")
                out.append("        }")
            out.append(f"        cfg.{field} = std::string(value);")
        else:
            if guard is not None:
                mode, message = guard
                out.append(f"        if (cfg.mode != {mode})")
                out.append("        {")
                out.append(f"            error = {_cpp_literal(message)};")
                out.append("            return SetResult::Refused;")
                out.append("        }")
            if kind == "clock":
                message = _refusal(key, comments)
                out += [
                    "        const std::size_t colon = value.find(':');",
                    "        int hour = -1;",
                    "        int minute = -1;",
                    "        if (colon == std::string_view::npos ||",
                    "            !stream_int(value.substr(0, colon), hour) ||",
                    "            !stream_int(value.substr(colon + 1), minute) || hour < 0 || hour > 23 ||",
                    "            minute < 0 || minute > 59)",
                    "        {",
                    f"            error = {_cpp_literal(message)};",
                    f"            return {result};",
                    "        }",
                    f"        cfg.{field} = static_cast<double>(hour * 60 + minute);",
                ]
            elif kind == "number_or_word":
                message = _refusal(key, comments)
                out += [
                    "        if (value == \"venue\")",
                    "        {",
                    "            cfg.starting_cash_from_venue = true;",
                    "            return SetResult::Accepted;",
                    "        }",
                    "        double parsed = 0.0;",
                    "        if (!stream_double(value, parsed)" +
                    "".join(" || " + check for check in _range_checks(key, row)) + ")",
                    "        {",
                    f"            error = {_cpp_literal(message)};",
                    f"            return {result};",
                    "        }",
                    f"        cfg.{field} = parsed;",
                ]
            elif kind == "double" and key in FLAG_DIRECT_PARSE:
                message = _refusal(key, comments)
                target = f"cfg.{field}"
                condition = f"!stream_double(value, {target})" + "".join(
                    " || " + check for check in _range_checks(key, row, target))
                out.append(f"        if ({condition})")
                out.append("        {")
                out.append(f"            error = {_cpp_literal(message)};")
                out.append(f"            return {result};")
                out.append("        }")
            else:
                message = _refusal(key, comments)
                if kind == "unsigned":
                    failure = "!parse_unsigned_value(value, parsed)"
                    declaration = "        uint64_t parsed = 0;"
                    assignment = f"        cfg.{field} = static_cast<decltype(cfg.{field})>(parsed);"
                elif kind == "uint_stream":
                    failure = "!stream_uint(value, parsed)"
                    declaration = "        uint64_t parsed = 0;"
                    assignment = f"        cfg.{field} = static_cast<decltype(cfg.{field})>(parsed);"
                else:
                    failure = ("!parse_double_value(value, parsed)" if key in FLAG_STRICT_DOUBLE
                               else "!stream_double(value, parsed)")
                    declaration = "        double parsed = 0.0;"
                    assignment = f"        cfg.{field} = parsed;"
                condition = failure + "".join(" || " + check for check in _range_checks(key, row))
                out.append(declaration)
                out.append(f"        if ({condition})")
                out.append("        {")
                out.append(f"            error = {_cpp_literal(message)};")
                out.append(f"            return {result};")
                out.append("        }")
                if conflict is not None:
                    other, message = conflict
                    out.append(f"        if (cfg.{other} > 0.0)")
                    out.append("        {")
                    out.append(f"            error = {_cpp_literal(message)};")
                    out.append("            return SetResult::Refused;")
                    out.append("        }")
                out.append(assignment)
        out.append("        return SetResult::Accepted;")
        out.append("    }")
    out += [
        "    }",
        "    return SetResult::Refused;",
        "}",
        "",
        "inline void print_live_help(std::string_view section, std::ostream& out)",
        "{",
    ]
    first = True
    for label, (documented, text) in HELP_PARAGRAPHS.items():
        missing = [key for key in documented if key not in rows]
        if missing:
            raise SystemExit(f"params_schema_gen: help paragraph {label!r} names {missing}, which the schema does not")
        if ')TQHELP"' in text:
            raise SystemExit(f"params_schema_gen: help paragraph {label!r} closes the raw string delimiter")
        prefix = "    if" if first else "    else if"
        first = False
        out.append(f"{prefix} (section == {_cpp_literal(label)})")
        out.append('        out << R"TQHELP(' + text + ')TQHELP";')
    out += [
        "}",
        "}  // namespace app_config_gen",
        "",
    ]
    return "\n".join(out)


def cpp_entry_text(rows, key):
    """One flag's generated entry, from its schema-key marker to the next one."""
    text = render_cpp(rows)
    marker = f"    // {key}\n"
    if marker not in text:
        raise SystemExit(f"params_schema_gen: {key} has no generated entry")
    start = text.index(marker) + len(marker)
    next_marker = text.find("\n    // ", start)
    end = text.index("\n    }\n    return SetResult::Refused;", start) if next_marker < 0 else next_marker
    return text[start:end]


def write_cpp(path):
    rows = read_declared_rows()
    text = render_cpp(rows)
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    old = target.read_text(encoding="utf-8") if target.exists() else None
    if old == text:
        print(f"params_schema_gen: unchanged ({len(generated_flag_keys(rows))} flag entries, {target})")
        return 0
    target.write_text(text, encoding="utf-8")
    print(f"params_schema_gen: wrote {len(generated_flag_keys(rows))} flag entries to {target}")
    return 0


def check():
    text = read(SCHEMA) if SCHEMA.exists() else ""
    rows = build()
    expected = render(rows)
    if text == expected:
        print(f"params_schema_gen: OK ({len(rows)} keys, {SCHEMA.relative_to(ROOT)})")
        return 0
    import difflib
    diff = list(difflib.unified_diff(text.splitlines(), expected.splitlines(),
                                     fromfile=str(SCHEMA.relative_to(ROOT)), tofile="the sources", lineterm=""))
    for line in diff[:60]:
        print(line)
    if len(diff) > 60:
        print(f"... {len(diff) - 60} more diff lines")
    print(f"params_schema_gen: {SCHEMA.relative_to(ROOT)} is not what the sources produce; run --write")
    return 1


def write():
    rows = build()
    text = render(rows)
    old = read(SCHEMA) if SCHEMA.exists() else None
    if old == text:
        print(f"params_schema_gen: unchanged ({len(rows)} keys, {SCHEMA.relative_to(ROOT)})")
        return 0
    SCHEMA.write_text(text, encoding="utf-8")
    print(f"params_schema_gen: wrote {len(rows)} keys to {SCHEMA.relative_to(ROOT)}")
    return 0


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--write", action="store_true", help="write config/params_schema.yaml from the sources")
    mode.add_argument("--check", action="store_true", help="refuse a file the sources do not produce")
    mode.add_argument("--cpp", metavar="HEADER",
                      help="write the generated C++ parse table, range checks and live `--help` paragraphs")
    args = parser.parse_args(argv)
    if args.cpp:
        return write_cpp(args.cpp)
    return write() if args.write else check()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
