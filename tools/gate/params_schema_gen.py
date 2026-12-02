#!/usr/bin/env python3
"""Write `config/params_schema.yaml`: the one declaration of the live keys, and the C++ side filled in around it.

A live key is not one fact in one file. Its *name, flag, authority and live-file role* are the schema's own declaration;
its *type, default and legal range* are still the C++ `AppConfig` member and the `parse_config` branch that validates
them; and `quadrant`, `kind`, `authority`, `unit`, `evidence_ref` and `derived_from` remain in
`config/param_registry.json`, where the classification is authored. The stages move in that order:

  * Stage 1 made the schema a mirror, generated from all three places;
  * Stage 2 makes it the file `tools/live/live_config.py` reads at run time, so the authored fields are declared here
    and the generator fills in the C++ side around them rather than owning the key set;
  * Stage 3 will generate the C++ from this file and retire the last hand-written branch.

The authored fields are `name`, `flag`, `group`, `live_tunable`, `live_required`, `position` (the positional order `ws`
reads), `cpp_field`, and the live-file couplings `live_refused`, `requires` and `required_with`. Everything else is
derived: `type` from the member's C++ type, `default` from its initializer, `range` from the parser's refusal sentence
(kept in the YAML as the comment that says where the range came from), and the five classification fields from the
registry. A key whose branch carries no value check (a path, an endpoint, the strategy name) takes its range from the
other validation site that does check it, named in the same comment.

The generator is deterministic and idempotent: `--write` rewrites the file, `--check` refuses drift by re-rendering and
comparing. `tools/gate/check_params.py --schema` is the gate: it reconciles the file against the C++ defaults and parse
branches and the registry, key by key, and prints every difference.

    python3 tools/gate/params_schema_gen.py --write
    python3 tools/gate/params_schema_gen.py --check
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
# The fields one row carries, in the order the file writes them. The first block is declared here; the rest is derived.
ROW_FIELDS = ("name", "type", "default", "range", "group", "live_tunable", "live_required", "position", "flag",
              "cpp_field", "live_refused", "requires", "required_with",
              "quadrant", "kind", "authority", "unit", "evidence_ref", "derived_from")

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
# Keys whose C++ branch has no value check: the range is the other site that refuses a bad value. The comment is what
# keeps "where did this come from" answerable, since the branch itself says nothing.
KEY_RANGES = {
    "engine.record_orders": (
        {"pattern": "absolute_path"},
        "live_config.py validate: a record prefix the service account writes is absolute"),
    "link.snapshot_out": (
        {"pattern": "path"},
        "app_config.cpp stores any path; live_config.WS_REFUSED refuses it in a live file"),
    "link.venue_endpoint": (
        {"pattern": "host:port", "min_length": 1},
        "app_config.cpp live_orders: the relay's order channel is named, not guessed"),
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
# `error = "..."` sentences, in the order they must be tried, as a range. Each rule returns the range or None; the
# sentences are the parser's own, so a change to a legal range changes this table's match or fails the build.
RANGE_RULES = (
    (r"queue model must be", lambda m, cpp: KEY_RANGES["engine.queue_model"][0]),
    (r"ws endpoint must be host:port", lambda m, cpp: KEY_RANGES["link.market_endpoint"][0]),
    (r"unsupported strategy name", lambda m, cpp: {"values": strategy_names(cpp)}),
    (r"HH:MM", lambda m, cpp: {"pattern": "HH:MM"}),
    (r"or `venue`", lambda m, cpp: {"exclusive_min": 0, "special_values": ["venue"]}),
    (r"between 1 and 20", lambda m, cpp: {"min": 1, "max": 20}),
    (r"between 1 and 60", lambda m, cpp: {"min": 1, "max": 60}),
    (r"above 0 and at most 1", lambda m, cpp: {"exclusive_min": 0, "max": 1}),
    (r"greater than 0 and at most 1", lambda m, cpp: {"exclusive_min": 0, "max": 1}),
    (r"at least one tick", lambda m, cpp: {"min": 1}),
    (r"a negative distance is not a distance", lambda m, cpp: {"min": 0}),
    (r"must not be negative", lambda m, cpp: {"min": 0}),
    (r"speed in ticks a second", lambda m, cpp: {"min": 0}),
    (r"speed in basis points a second", lambda m, cpp: {"min": 0}),
    (r"non-negative integer", lambda m, cpp: {"min": 0}),
    (r"non-negative number", lambda m, cpp: {"min": 0}),
    (r"positive number of orders", lambda m, cpp: {"min": 1}),
    (r"positive integer", lambda m, cpp: {"min": 1}),
    (r"must be a positive number", lambda m, cpp: {"exclusive_min": 0}),
    (r"above zero", lambda m, cpp: {"exclusive_min": 0}),
)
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


def flag_constants(cpp_text=None):
    """flag -> the C++ constant that carries it (`--order-size` -> `kOrderSizePrefix`)."""
    text = cpp_text or read(CPP)
    return {m.group(2).rstrip("="): m.group(1)
            for m in re.finditer(r'constexpr std::string_view\s+(\w+)\s*=\s*"([^"]*)";', text)}


def branch_text(cpp_text, constant):
    """The `else if` block that parses one constant, or None."""
    lines = cpp_text.splitlines()
    pattern = re.compile(r"else if \((?:flag == " + constant + r"|flag\.compare\(0, " + constant +
                         r"\.size\(\), " + constant + r"\) == 0)\)")
    starts = [i for i, line in enumerate(lines) if pattern.search(line)]
    if not starts:
        return None
    start = starts[0]
    if "{" not in lines[start]:
        if start + 1 >= len(lines) or lines[start + 1].strip() != "{":
            return lines[start].strip()
        start += 1
    depth = 0
    for number in range(start, len(lines)):
        depth += lines[number].count("{") - lines[number].count("}")
        if depth == 0 and "}" in lines[number]:
            return "\n".join(lines[start:number + 1])
    return None


def branch_messages(block):
    """Every `error = "..."` sentence in a block, its string literals joined."""
    messages = []
    for match in re.finditer(r'error\s*=\s*((?:"(?:[^"\\]|\\.)*"\s*)+);', block, re.S):
        message = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', match.group(1)))
        messages.append(message)
    return messages


def range_of(messages, cpp_text):
    """Translate the parser's own refusal sentence into a range. Every sentence that is a value check must match."""
    for message in messages:
        for pattern, build in RANGE_RULES:
            if re.search(pattern, message):
                return build(message, cpp_text), f'app_config.cpp: "{message}"'
    return None, None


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
    constants = flag_constants(cpp_text)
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
            constant = constants.get(flag)
            if constant is None:
                raise SystemExit(f"params_schema_gen: {flag} has no C++ constant in {CPP.name}")
            block = branch_text(cpp_text, constant)
            if block is None:
                raise SystemExit(f"params_schema_gen: {flag} has no parse branch in {CPP.name}")
            if key in KEY_RANGES:
                value_range, range_source = KEY_RANGES[key]
            else:
                value_range, range_source = range_of(branch_messages(block), cpp_text)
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
# order and couplings are these rows. Until Stage 3 generates the C++ from it, `--check` holds every derived field to
# its source, and `python3 tools/gate/check_params.py --schema` proves every row against the C++ side and the registry.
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
    return "\n".join(lines) + "\n"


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
    args = parser.parse_args(argv)
    return write() if args.write else check()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
