#!/usr/bin/env python3
"""The parameter registry and the coupling invariants that single-value checks let drift.

A live parameter is written in four places -- a C++ flag, `live_config.py`'s allowlist, a markdown table and the host's
`live.yaml` -- and every one of them validates a *value*. Three failures in one day were all *combinations*: a `$6` stop
under a `$160` exposure cap it could not survive one window of, a seat with `extra_layers` off that was meant to run the
cell's two-sided ladder, and a halt or a jump trigger configured on incompatible rulers. This tool is the machine half
of the answer:

  * **the registry** (`config/param_registry.json`) is the one place a parameter's `quadrant`, `kind`, `authority`, `unit`
    and `evidence_ref` are written, and every key the live config can carry must appear in it;
  * **the schema** (`config/params_schema.yaml`) is the declaration `tools/live/live_config.py` reads at run time: its
    keys, `flag`, `group`, `live_tunable`, `live_required`, positional order and couplings. `type`, `default` and `range`
    are generated from the C++ `AppConfig` defaults and parse branches, and the classification fields are the registry's
    copy; `--schema` holds all of them to their sources, key by key, and also parses the file a second time with the
    runtime reader's own parser so a reader that drifts is red;
  * **the invariants** below are relations between parameters, evaluated against a concrete profile;
  * **the authority cross-check** holds the registry to the schema's derived `SETTABLE`, so a delegation cannot exist in
    one file and not the other.

    python3 tools/gate/check_params.py                       # registry + coverage + authority
    python3 tools/gate/check_params.py --schema              # the schema against all three sources, key by key
    python3 tools/gate/check_params.py --profile profiles/up_w50b_v1.yaml \\
        --equity 499.17 --price 0.218 --sigma 0.07455
    python3 tools/gate/check_params.py --self-test

The invariants are arithmetic about a *file*, not about a *session*: they cannot know that the venue's book was thin or
that the feed died. What they can do is refuse the five combinations this repository has actually shipped, and name the
failure each one was written from.
"""
import argparse
import json
import re
import sys
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "live"))
import live_config as lc  # noqa: E402  (the allowlist and the parser, one implementation)

REGISTRY = ROOT / "config" / "param_registry.json"
SCHEMA = ROOT / "config" / "params_schema.yaml"
FIELDS = ("quadrant", "kind", "authority", "unit", "evidence_ref")
QUADRANTS = ("physical", "analytic", "boundary", "efficacy")
KINDS = ("independent", "derived")
AUTHORITIES = ("OWNER_ONLY", "AGENT_TUNABLE", "SYSTEM")
# A derived key whose unit is money must name its formula: otherwise the materialised dollar is the only record of how it
# was arrived at, which is exactly how a `$6` outlived the cap it was sized against.
MONEY_UNITS = ("usd",)


def registry():
    data = json.loads(REGISTRY.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or not data:
        raise SystemExit(f"check_params: {REGISTRY} is not a non-empty object")
    return data


def schema_problems(specs):
    problems = []
    for key, spec in specs.items():
        missing = [field for field in FIELDS if field not in spec]
        if missing:
            problems.append(f"{key}: missing {', '.join(missing)}")
            continue
        for field, allowed in (("quadrant", QUADRANTS), ("kind", KINDS), ("authority", AUTHORITIES)):
            if spec[field] not in allowed:
                problems.append(f"{key}: {field} '{spec[field]}' is not one of {', '.join(allowed)}")
        if not str(spec["unit"]).strip():
            problems.append(f"{key}: unit is empty; a value with no unit is a number without a ruler")
        if not str(spec["evidence_ref"]).strip():
            problems.append(f"{key}: evidence_ref is empty; a parameter change needs an anchor or it is a guess")
        extra = sorted(set(spec) - set(FIELDS) - {"derived_from"})
        if extra:
            problems.append(f"{key}: {', '.join(extra)} is in the registry and the schema has no field for it, so the "
                            f"runtime would never see it")
        if spec["kind"] == "derived" and spec["unit"] in MONEY_UNITS and not spec.get("derived_from"):
            problems.append(f"{key}: kind=derived in {spec['unit']} without `derived_from`: the formula, not the dollar, "
                            f"is the parameter")
    return problems


def authority_problems(specs):
    """Ownership and writability are two facts, and the three-way rule is what keeps a delegation visible.

    `OWNER_ONLY` is who owns the decision; `SETTABLE` is who can write it. A key the owner owns may be writable only
    through a delegation, so the rule is: `AGENT_TUNABLE` is exactly the tool's own keys, an `OWNER_ONLY` key that the
    tool can write must be listed in `OWNER_DELEGATED` (a delegation is a visible line, not an accident), and a `SYSTEM`
    key is never writable. Measured 2026-11-30: `OWNER_DELEGATED` had grown twice in one day with no page saying so.
    """
    problems = []
    for key, spec in specs.items():
        authority = spec.get("authority")
        settable = key in lc.SETTABLE
        if authority == "AGENT_TUNABLE" and key not in lc.AGENT_KEYS:
            problems.append(f"authority: {key} is AGENT_TUNABLE in the registry and not in the tool's AGENT_KEYS")
        if authority == "OWNER_ONLY" and settable and key not in lc.OWNER_DELEGATED:
            problems.append(f"authority: {key} is OWNER_ONLY and settable, yet no delegation names it -- write it into "
                            f"OWNER_DELEGATED, where the hand-over is visible and undoable")
        if authority == "OWNER_ONLY" and not settable and key in lc.OWNER_DELEGATED:
            problems.append(f"authority: {key} is delegated and the tool cannot write it")
        if authority == "SYSTEM" and settable:
            problems.append(f"authority: {key} is SYSTEM and settable; an environment fact is not a setting")
    for key in sorted(lc.SETTABLE):
        if key not in specs:
            problems.append(f"authority: {key} is settable and the registry does not classify it")
    return problems


def coverage(specs):
    """The keys the live config can carry, against the keys the registry classifies."""
    keys = {f"{section}.{name}" for (section, name) in lc.FLAGS}
    return sorted(keys - set(specs)), sorted(set(specs) - keys)


SCHEMA_TYPES = ("integer", "number", "boolean", "string", "enum", "clock", "number_or_word")
SCHEMA_RANGE_KEYS = ("min", "max", "exclusive_min", "exclusive_max", "min_length", "port_min", "port_max", "pattern",
                     "values", "special_values")
SCHEMA_PATTERNS = ("host:port", "HH:MM", "absolute_path", "path")
CPP_INTEGER_TYPES = ("uint64_t", "int64_t", "std::size_t", "size_t", "uint16_t", "int")
CPP_TYPE_SCHEMA = {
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
# A member's C++ type is not always the value's type: a USD field may also take the word `venue`, and the wind-down's
# clock is stored as minutes from midnight.
SCHEMA_TYPE_OVERRIDES = {
    "engine.starting_cash": "number_or_word",
    "engine.wind_down_end": "clock",
    "engine.strategy": "enum",
}


def schema_rows():
    """The generated schema, parsed. PyYAML is a deploy-time dependency already (`predeploy.sh` parses the workflows
    with it); the import is lazy so the rest of this tool runs on a bare interpreter."""
    try:
        import yaml
    except ImportError:  # pragma: no cover -- the host and CI both carry PyYAML
        raise SystemExit("check_params: --schema needs PyYAML (python3 -c 'import yaml')")
    data = yaml.safe_load(SCHEMA.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or data.get("schema") != 1:
        raise SystemExit(f"check_params: {SCHEMA} is not a schema: 1 document")
    rows = data.get("params")
    if not isinstance(rows, dict) or not rows:
        raise SystemExit(f"check_params: {SCHEMA} has no non-empty `params` mapping")
    return rows


def same_value(left, right):
    """Equality that keeps `true` from equalling `1` -- a boolean default that silently became an integer would pass a
    plain `==` and type the switch wrong."""
    if isinstance(left, bool) or isinstance(right, bool):
        return type(left) is type(right) and left == right
    return left == right


def cpp_members():
    """The `AppConfig` members, read independently of the generator: name -> (C++ type, initializer or None)."""
    lines = (ROOT / "src" / "app" / "app_config.h").read_text(encoding="utf-8").splitlines()
    start = next((i for i, line in enumerate(lines) if line.startswith("struct AppConfig")), None)
    if start is None:
        return {}
    members = {}
    depth = 0
    for number in range(start, len(lines)):
        line = lines[number]
        depth += line.count("{") - line.count("}")
        if depth != 1 or number == start:
            continue
        match = re.match(r"\s+(?:const\s+)?([A-Za-z_][\w:<>]*)\s+([A-Za-z_]\w*)\s*(?:=\s*(.+?))?;\s*(?://.*)?$",
                         line)
        if match:
            members[match.group(2)] = (match.group(1), match.group(3).strip() if match.group(3) else None)
    return members


def cpp_default(cpp_type, literal):
    if literal is None:
        return "" if cpp_type == "std::string" else 0
    if cpp_type == "std::string":
        return literal[1:-1] if len(literal) >= 2 and literal[0] == '"' and literal[-1] == '"' else literal
    if cpp_type in CPP_INTEGER_TYPES:
        return int(literal)
    if cpp_type == "double":
        return float(literal)
    if cpp_type == "bool":
        return literal == "true"
    if cpp_type == "QueueModel":
        return literal.split("::")[-1].lower()
    return literal


def schema_structure(rows, specs):
    """The key sets, the classification copy, and the fields the runtime reader parses for itself."""
    problems = []
    params = set(rows)
    for key in sorted(params - set(specs)):
        problems.append(f"schema: {key} is in the schema and not in config/param_registry.json")
    for key in sorted(set(specs) - params):
        problems.append(f"schema: {key} is in config/param_registry.json and not in the schema")
    # The same file read twice: PyYAML here and the runtime reader's own subset parser in live_config. Every field the
    # runtime consults is compared, so a reader that disagrees about a flag or a switch is a red gate rather than a live
    # file that suddenly parses differently.
    runtime = lc.SCHEMA_ROWS
    for key in sorted(set(rows) ^ set(runtime)):
        problems.append(f"schema: {key} is read by {'PyYAML' if key in rows else 'live_config'} and not by the other")
    for key in sorted(params & set(specs)):
        row = rows[key]
        runtime_row = runtime.get(key, {})
        section, name = key.split(".", 1)
        if row.get("name") != key:
            problems.append(f"schema: {key}: name is {row.get('name')!r}")
        if row.get("group") != section:
            problems.append(f"schema: {key}: group is {row.get('group')!r}, the live section is {section!r}")
        for field in ("flag", "live_tunable", "live_required", "position", "live_refused", "requires", "required_with"):
            if row.get(field) != runtime_row.get(field):
                problems.append(f"schema: {key}: {field} is {row.get(field)!r} here and "
                                f"{runtime_row.get(field)!r} to live_config's reader")
        for field in FIELDS:
            if row.get(field) != specs[key].get(field):
                problems.append(f"schema: {key}: {field} is {row.get(field)!r}, the registry says "
                                f"{specs[key].get(field)!r}")
        if row.get("derived_from") != specs[key].get("derived_from"):
            problems.append(f"schema: {key}: derived_from is {row.get('derived_from')!r}, the registry says "
                            f"{specs[key].get('derived_from')!r}")
    return problems


def schema_live_role(rows):
    """The live-file role of each row: positional order, required keys, and the couplings the reader evaluates."""
    problems = []
    positionals = []
    for key in sorted(rows):
        row = rows[key]
        positional = row.get("flag") == ""
        if positional != (row.get("position") is not None):
            problems.append(f"schema: {key}: flag is {row.get('flag')!r} and position is {row.get('position')!r}; a "
                            f"positional declares both and a flag neither")
        if positional:
            position = row.get("position")
            if not isinstance(position, int) or position < 1:
                problems.append(f"schema: {key}: position is {position!r}, not a positive integer")
            else:
                positionals.append(position)
        if row.get("live_required") and not positional:
            problems.append(f"schema: {key}: live_required is true and the key is a flag; `parse` demands it and "
                            f"`flags` would only emit it when present")
        for field in ("requires", "required_with"):
            dependency = row.get(field)
            if dependency is not None and dependency not in rows:
                problems.append(f"schema: {key}: {field} names {dependency}, which is not a parameter")
    if sorted(positionals) != list(range(1, len(positionals) + 1)):
        problems.append(f"schema: the positional positions are {sorted(positionals)}, not 1..{len(positionals)}")
    return problems


def schema_authority(rows, specs):
    """The registry's `authority` and the schema's `live_tunable` are two authored facts about one key; this keeps them
    in step, and keeps a key the registry does not classify out of the tool's settable set."""
    problems = []
    for key in sorted(rows):
        row = rows[key]
        authority = specs[key].get("authority")
        tunable = row.get("live_tunable")
        if authority == "AGENT_TUNABLE" and not tunable:
            problems.append(f"schema: {key} is AGENT_TUNABLE in the registry and not live_tunable")
        if authority == "OWNER_ONLY" and tunable and key not in lc.OWNER_DELEGATED:
            problems.append(f"schema: {key} is OWNER_ONLY and live_tunable, yet no delegation names it -- write the "
                            f"delegation into the row, where the hand-over is visible and undoable")
        if authority == "OWNER_ONLY" and not tunable and key in lc.OWNER_DELEGATED:
            problems.append(f"schema: {key} is delegated and live_tunable is false")
        if authority == "SYSTEM" and tunable:
            problems.append(f"schema: {key} is SYSTEM, yet live_tunable is true; an environment fact is not a setting")
    for key in sorted(lc.SETTABLE):
        if key not in rows:
            problems.append(f"schema: {key} is settable and the schema does not declare it")
    return problems


def branch_scope(cpp_text, constant):
    """The `else if` branch for one constant, plus its single statement when the branch has no braces."""
    lines = cpp_text.splitlines()
    pattern = re.compile(r"else if \((?:flag == " + constant + r"|flag\.compare\(0, " + constant +
                         r"\.size\(\), " + constant + r"\) == 0)\)")
    start = next((i for i, line in enumerate(lines) if pattern.search(line)), None)
    if start is None:
        return ""
    if "{" not in lines[start] and (start + 1 >= len(lines) or lines[start + 1].strip() != "{"):
        return "\n".join(lines[start:start + 3])
    depth = 0
    for number in range(start, len(lines)):
        depth += lines[number].count("{") - lines[number].count("}")
        if depth == 0 and "}" in lines[number]:
            return "\n".join(lines[start:number + 1])
    return "\n".join(lines[start:])


def schema_cpp(rows):
    """The C++ half: the member, its default, and the generated entry or hand-written branch that owns the flag.

    Since Stage 3 a flag's parse table is generated from the schema (`params_schema_gen.py --cpp`), so the proof runs
    the other way for those keys: no hand-written branch may remain, and the generated entry must carry the flag's
    command-line form and write the `AppConfig` member the row names. A positional is still read from argv by
    position, so its reader is not generated.
    """
    problems = []
    cpp = (ROOT / "src" / "app" / "app_config.cpp").read_text(encoding="utf-8")
    members = cpp_members()
    constants = {match.group(2).rstrip("="): match.group(1)
                 for match in re.finditer(r'constexpr std::string_view\s+(\w+)\s*=\s*"([^"]*)";', cpp)}
    literals = {match.group(1): match.group(2)
                for match in re.finditer(r'constexpr std::string_view\s+(\w+)\s*=\s*"([^"]*)";', cpp)}
    try:
        import params_schema_gen as gen
        generated = set(gen.generated_flag_keys(rows))
        generated_source = gen.render_cpp(rows)
    except (ImportError, SystemExit) as exc:
        return [f"schema: cannot render the generated C++ table: {exc}"]
    for key in sorted(rows):
        row = rows[key]
        flag = row.get("flag")
        if flag:
            if key in generated:
                try:
                    entry = gen.cpp_entry_text(rows, key)
                except SystemExit as exc:
                    problems.append(f"schema: {key}: {exc}")
                    continue
                cli = flag if row.get("type") == "boolean" else (flag if flag.endswith("=") else flag + "=")
                index = gen.generated_flag_keys(rows).index(key)
                table_row = next((line for line in generated_source.splitlines() if json.dumps(cli) in line), "")
                if not table_row.endswith(f", {index}u}},"):
                    problems.append(f"schema: {key}: the generated table does not map {cli} to entry {index}")
                if f"case {index}:" not in entry:
                    problems.append(f"schema: {key}: the generated entry is not case {index}")
                if f"cfg.{row.get('cpp_field', '')}" not in entry:
                    problems.append(f"schema: {key}: the generated entry does not write AppConfig::"
                                    f"{row.get('cpp_field')}")
                constant = constants.get(flag)
                if constant is not None and re.search(
                        r"else if \((?:flag == " + constant + r"|flag\.compare\(0, " + constant +
                        r"\.size\(\), " + constant + r"\) == 0)\)", cpp):
                    problems.append(f"schema: {key}: {flag} still has a hand-written parse branch "
                                    f"({constant}); it is generated from this row")
            else:
                constant = constants.get(flag)
                if constant is None:
                    problems.append(f"schema: {key}: {flag} has no C++ constant in src/app/app_config.cpp")
                elif not re.search(r"else if \((?:flag == " + constant + r"|flag\.compare\(0, " + constant +
                                   r"\.size\(\), " + constant + r"\) == 0)\)", cpp):
                    problems.append(f"schema: {key}: {flag} ({constant}) has no parse branch in src/app/app_config.cpp")
                elif not re.search(r"\bcfg\." + re.escape(row.get("cpp_field", "")) + r"\b",
                                   branch_scope(cpp, constant)):
                    problems.append(f"schema: {key}: {flag}'s parse branch does not write AppConfig::"
                                    f"{row.get('cpp_field')}")
                elif row.get("type") == "boolean" and literals.get(constant) != flag:
                    problems.append(f"schema: {key}: a boolean must be a bare switch, yet {constant} is a prefix "
                                    f"({literals.get(constant)!r})")
        elif flag != "":
            problems.append(f"schema: {key}: flag is {flag!r}; a positional key must carry an empty flag")
        field = row.get("cpp_field")
        if field not in members:
            problems.append(f"schema: {key}: cpp_field {field!r} is not an AppConfig member")
            continue
        cpp_type, literal = members[field]
        expected_type = SCHEMA_TYPE_OVERRIDES.get(key, CPP_TYPE_SCHEMA.get(cpp_type))
        if expected_type is None:
            problems.append(f"schema: {key}: AppConfig::{field} is a {cpp_type}, which has no schema type")
        elif row.get("type") != expected_type:
            problems.append(f"schema: {key}: type is {row.get('type')!r}, AppConfig::{field} is a {cpp_type} "
                            f"({expected_type})")
        expected_default = cpp_default(cpp_type, literal)
        if not same_value(row.get("default"), expected_default):
            problems.append(f"schema: {key}: default is {row.get('default')!r}, AppConfig::{field} "
                            f"initialises to {literal if literal is not None else '(empty)'}")
    return problems


def schema_ranges(rows):
    """The rows' own arithmetic: a known type, a known range vocabulary, and a default the range would accept."""
    problems = []
    for key in sorted(rows):
        row = rows[key]
        kind = row.get("type")
        if kind not in SCHEMA_TYPES:
            problems.append(f"schema: {key}: type {kind!r} is not one of {', '.join(SCHEMA_TYPES)}")
            continue
        value_range = row.get("range")
        if not isinstance(value_range, dict) or not value_range:
            problems.append(f"schema: {key}: range is not a non-empty mapping")
            continue
        unknown = sorted(set(value_range) - set(SCHEMA_RANGE_KEYS))
        if unknown:
            problems.append(f"schema: {key}: range has unknown keys {', '.join(unknown)}")
        if "pattern" in value_range and value_range["pattern"] not in SCHEMA_PATTERNS:
            problems.append(f"schema: {key}: pattern {value_range['pattern']!r} is not one of "
                            f"{', '.join(SCHEMA_PATTERNS)}")
        default = row.get("default")
        numeric = (kind in ("integer", "number", "clock") or
                   (kind == "number_or_word" and isinstance(default, (int, float)) and not isinstance(default, bool)))
        if numeric:
            if isinstance(default, bool) or not isinstance(default, (int, float)):
                problems.append(f"schema: {key}: a {kind} default is {default!r}")
            elif default != 0:  # 0 is the engine's "off" value in every one of these fields
                if "exclusive_min" in value_range and not default > value_range["exclusive_min"]:
                    problems.append(f"schema: {key}: default {default!r} is not above {value_range['exclusive_min']}")
                if "min" in value_range and not default >= value_range["min"]:
                    problems.append(f"schema: {key}: default {default!r} is below {value_range['min']}")
                if "max" in value_range and not default <= value_range["max"]:
                    problems.append(f"schema: {key}: default {default!r} is above {value_range['max']}")
        if "min" in value_range and "max" in value_range and value_range["min"] > value_range["max"]:
            problems.append(f"schema: {key}: range min {value_range['min']} is above max {value_range['max']}")
        if kind == "boolean":
            if not isinstance(default, bool) or value_range.get("values") != [True, False]:
                problems.append(f"schema: {key}: a boolean must default to true/false and range over both")
        if kind == "string" and not isinstance(default, str):
            problems.append(f"schema: {key}: a string default is {default!r}")
        if kind == "enum":
            values = value_range.get("values")
            if not isinstance(values, list) or not values:
                problems.append(f"schema: {key}: an enum needs a non-empty values list")
            elif default not in values:
                problems.append(f"schema: {key}: default {default!r} is not one of {values}")
        if kind == "number_or_word":
            if not value_range.get("special_values"):
                problems.append(f"schema: {key}: number_or_word needs special_values")
            elif not isinstance(default, (int, float)) and default not in value_range["special_values"]:
                problems.append(f"schema: {key}: default {default!r} is neither a number nor a special value")
    return problems


def schema_generator(rows):
    """The whole row, against the generator: the type, range and group the two source reads produce. The header and
    comment text is part of the file being generated, so a hand edit anywhere is visible here too."""
    try:
        import params_schema_gen as gen
    except ImportError as exc:  # pragma: no cover -- the file is tracked beside this one
        return [f"schema: cannot import tools/gate/params_schema_gen.py: {exc}"]
    try:
        expected = gen.build()
    except SystemExit as exc:
        return [f"schema: the generator cannot build a schema: {exc}"]
    problems = []
    # The C++ generator reads the file with its own stdlib reader (`--cpp` runs inside the build, which must not
    # depend on PyYAML); the two readings are compared field by field so the emitted table cannot come from a
    # different parse of the same bytes.
    raw = gen.read_declared_rows()
    for key in sorted(set(rows) & set(raw)):
        for field in ("flag", "type", "group", "cpp_field", "live_tunable", "live_required", "position", "range"):
            if not same_value(rows[key].get(field), raw[key].get(field)):
                problems.append(f"schema: {key}: {field} is {rows[key].get(field)!r} here and "
                                f"{raw[key].get(field)!r} to the C++ generator's reader")
    for key in sorted(set(rows) ^ set(raw)):
        problems.append(f"schema: {key} is read by {'PyYAML' if key in rows else 'the C++ generator'} and not by "
                        f"the other")
    for key in sorted(set(rows) | set(expected)):
        if key not in rows:
            problems.append(f"schema: {key} is in the sources and not in the file")
            continue
        if key not in expected:
            problems.append(f"schema: {key} is in the file and the sources do not produce it")
            continue
        for field in gen.ROW_FIELDS:
            if not same_value(rows[key].get(field), expected[key].get(field)):
                problems.append(f"schema: {key}: {field} is {rows[key].get(field)!r}, the sources say "
                                f"{expected[key].get(field)!r}")
    if not problems and SCHEMA.read_text(encoding="utf-8") != gen.render(expected):
        problems.append(f"schema: {SCHEMA.relative_to(ROOT)} is not the text the generator renders; run "
                        f"`params_schema_gen.py --write`")
    return problems


def schema_problems_all(rows, specs):
    problems = schema_structure(rows, specs) + schema_live_role(rows) + schema_authority(rows, specs) + \
        schema_cpp(rows) + schema_ranges(rows) + schema_generator(rows)
    print(f"[SCHEMA] keys={len(rows)} registry={len(specs)} live_config={len(lc.SCHEMA_ROWS)} "
          f"mismatches={len(problems)}")
    return problems




def contracts(units, ct_val):
    """Engine units to contracts: `order_size` is `contracts * ctVal * 1e6`, the rule `docs/using/04-live-and-carry.md`
    states and the relay converts with."""
    return units / (ct_val * 1e6)


def number(values, key, default=0.0):
    try:
        return float(values.get(key, default))
    except (TypeError, ValueError):
        return default


def invariants(values, equity, price, sigma, k, beta, ct_val):
    """The relations a single-value check cannot see, each named after the failure it was written from."""
    problems = []
    size = contracts(number(values, ("engine", "order_size")), ct_val)
    limit = contracts(number(values, ("engine", "inventory_limit")), ct_val)
    layers = number(values, ("engine", "extra_layers"))
    burst = number(values, ("engine", "order_burst"))
    cap = number(values, ("engine", "max_exposure_usd"))
    stop = number(values, ("engine", "kill_switch_loss_usd"))
    ticks = number(values, ("engine", "pause_ticks_per_second"))
    bps = number(values, ("engine", "pause_bps_per_second"))
    jump_ticks = number(values, ("engine", "jump_ticks"))
    jump_bps = number(values, ("engine", "jump_bps"))
    jump_bps_per_tick = number(values, ("engine", "jump_bps_per_tick"))

    # The overshoot is the cap plus *every* resting clip behind it -- the primary quote and each extra layer, because the
    # engine's cap check reads the filled position and a sweep can take them all: measured on `w50b`, 69 contracts against
    # a 50 cap. The formula keeps `(1 + extra_layers)`, not `extra_layers`, or it undercounts by one clip.
    peak_contracts = limit + (1 + layers) * size
    peak_usd = peak_contracts * ct_val * price
    if cap > 0.0 and peak_usd > cap + 1e-9:
        problems.append(f"overshoot: the ladder peaks at {peak_contracts:g} contracts = {peak_usd:.2f} USD and "
                        f"max_exposure_usd is {cap:.2f}: the cap clips the ladder instead of bounding it")
    needed = 2 * (1 + layers)
    if burst > 0.0 and burst < needed:
        problems.append(f"burst: order_burst {burst:g} is below 2*(1+extra_layers) = {needed:g}, so one two-sided "
                        f"re-quote at this layer count cannot leave together")
    if ticks > 0.0 and bps > 0.0:
        problems.append("mutual exclusion: pause_ticks_per_second and pause_bps_per_second are both named -- one "
                        "threshold on two rulers is two rows that cannot be compared")
    # The forced-flow trigger has three rulers too (ticks, bps and the tick-scaled formula): the parser refuses a
    # command line naming two, so a profile naming two would only fail on the host; refuse it where the file is read.
    if sum(value > 0.0 for value in (jump_ticks, jump_bps, jump_bps_per_tick)) > 1:
        problems.append("mutual exclusion: jump_ticks, jump_bps and jump_bps_per_tick are one trigger on three "
                        "rulers -- a profile names one")
    if cap > 0.0 and stop > 0.0:
        if equity > 0.0 and beta > 0.0 and stop > beta * equity + 1e-9:
            problems.append(f"stop clamp: stop {stop:.2f} is above beta_eq*E = {beta * equity:.2f} "
                            f"({beta:g} of {equity:.2f} USDT)")
        floor = k * peak_usd * sigma
        if sigma > 0.0 and stop < floor - 1e-9:
            problems.append(f"stop clamp: stop {stop:.2f} is inside one window's noise at this load "
                            f"({k:g} * {peak_usd:.2f} * {sigma:.5f} = {floor:.2f}), so ordinary movement fires it")
    return problems



SEATS_RISK = ROOT / "config" / "seats_risk.json"
SEATS_DIR = ROOT / "config" / "seats"


def _clock_minutes(clock: str) -> int:
    """A UTC clock string ("06:00") as minutes from midnight."""
    hh, mm = clock.strip().split(":")
    return int(hh) * 60 + int(mm)


def _clock_text(minutes: int) -> str:
    """The reverse, wrapping a window that crosses midnight past 24 h."""
    minutes %= 1440
    return f"{minutes // 60:02d}:{minutes % 60:02d}"


def seat_windows(seat: str, row: dict) -> list[tuple[int, int]] | None:
    """A seat's UTC sessions as (start, stop) minute pairs, from its tracked manifest's window or the row's own.

    The window is a seat fact and lives in `config/seats/<seat>.yaml`; the risk file carries the money. A synthetic row
    (the self-test) may carry its own `window: {start, stop}` so the check is testable without the tree's manifests.
    """
    window = row.get("window")
    if not window:
        manifest = SEATS_DIR / f"{seat}.yaml"
        if manifest.is_file():
            loaded = yaml.safe_load(manifest.read_text(errors="replace")) or {}
            window = loaded.get("window")
    if not isinstance(window, dict) or not window.get("start") or not window.get("stop"):
        return None
    starts = [s.strip() for s in str(window["start"]).split(",") if s.strip()]
    stops = [s.strip() for s in str(window["stop"]).split(",") if s.strip()]
    if len(starts) != len(stops):
        return None
    sessions = []
    for start, stop in zip(starts, stops):
        first, last = _clock_minutes(start), _clock_minutes(stop)
        if last <= first:
            last += 1440  # a window that runs past midnight
        sessions.append((first, last))
    return sessions


def seat_window_peaks(seat: str, row: dict) -> list[tuple[int, int, float, float]]:
    """A seat's (start, stop, peak_contracts, share) per session window.

    The owner's 2026-12-07 per-session sizing: a row may carry `window_peaks` -- one {start, stop, peak_contracts,
    share} per session window, aligned to the seat's manifest sessions -- so the seat's peak and its share can differ
    by window (UP: 15/75 in 09:00-12:00, 20/100 in 12:30-15:30). Without the block, the row's single
    peak_contracts/share apply to every session (the 2026-12-06 shape, every other seat). The manifest's window stays
    the clock the peaks are laid on.
    """
    wps = row.get("window_peaks")
    share = float(row["share"])
    if isinstance(wps, list) and wps:
        out = []
        for wp in wps:
            first, last = _clock_minutes(wp["start"]), _clock_minutes(wp["stop"])
            if last <= first:
                last += 1440
            out.append((first, last, float(wp["peak_contracts"]), float(wp.get("share", share))))
        return out
    sessions = seat_windows(seat, row)
    if not sessions:
        return []
    peak = float(row["peak_contracts"])
    return [(a, b, peak, share) for a, b in sessions]


def seat_timeline(path: Path) -> dict:
    """The seats' peaks laid on the clock: the maximum **concurrent** peak exposure, not the sum of the shares.

    The owner's 2026-12-07 rule: the account's 1.0x is the largest overlapping peak at any instant, so two seats on
    disjoint sessions do not stack; and a seat's peak may differ by session (`window_peaks`), so the slice uses the
    window's own peak. The required equity under the rule is that concurrent peak; when the balance is below it,
    `margin` is the shortfall to top up (the alternative is not a smaller clip/cap).
    """
    data = json.loads(Path(path).read_text())
    equity = float(data["equity_usd"])
    per_window = {name: seat_window_peaks(name, row) for name, row in data["seats"].items()}
    peaks = {}
    for name, wins in per_window.items():
        row = data["seats"][name]
        peaks[name] = max((p * float(row["ct_val"]) * float(row["mark"]) for (_, _, p, _) in wins), default=0.0)
    windows = {name: [(a, b) for (a, b, _, _) in wins] for name, wins in per_window.items()}
    bounds = sorted({t for wins in per_window.values() for (a, b, _, _) in wins for t in (a, b)})
    slices = []
    for first, last in zip(bounds, bounds[1:]):
        if last <= first:
            continue
        names, total = [], 0.0
        for name, wins in per_window.items():
            row = data["seats"][name]
            for (a, b, peak, _) in wins:
                if a <= first and last <= b:
                    names.append(name)
                    total += peak * float(row["ct_val"]) * float(row["mark"])
                    break
        slices.append((first, last, sorted(names), total))
    peak_slice = max(slices, key=lambda row: row[3]) if slices else (0, 0, [], 0.0)
    return {"equity": equity, "peaks": peaks, "windows": windows, "slices": slices, "per_window": per_window,
            "max": peak_slice, "margin": max(0.0, peak_slice[3] - equity)}


def seat_invariants(path: Path) -> list[str]:
    """The multi-seat ceiling: the shares declare the allocation and each seat's peak fits its share x the equity;
    the account's 1.0x is the **max concurrent peak**, and a shortfall is a margin to top up, not a smaller size.

    The owner's 2026-12-06 split (config/seats_risk.json) and the 2026-12-07 time-slice rule. A seat's peak is its
    inventory cap plus the ladder's resting clips, the same shape the single-profile overshoot invariant uses.
    """
    data = json.loads(Path(path).read_text())
    equity = float(data["equity_usd"])
    total = float(data["total_share"])
    problems = []
    shares = {name: float(row["share"]) for name, row in data["seats"].items()}
    named = sum(shares.values())
    if named > total + 1e-9:
        problems.append(f"shares: {named:.3f} > the declared total {total:.3f}")
    timeline = seat_timeline(Path(path))
    for name, wins in timeline["per_window"].items():
        row = data["seats"][name]
        for (a, b, peak, share) in wins:
            peak_usd = peak * float(row["ct_val"]) * float(row["mark"])
            ceiling = share * equity
            if peak_usd > ceiling + 1e-9:
                problems.append(f"seat {name}: the {_clock_text(a)}-{_clock_text(b)} peak {peak_usd:.2f} USD > the "
                                f"share's ceiling {ceiling:.2f} ({share:g} x {equity:.2f})")
    for name, sessions in timeline["windows"].items():
        if not sessions:
            problems.append(f"seat {name}: no UTC window -- a seat with no session cannot be laid on the clock "
                            f"(add window.start/stop to config/seats/{name}.yaml)")
    first, last, names, peak_usd = timeline["max"]
    if timeline["margin"] > 0:
        problems.append(
            f"the max concurrent peak {peak_usd:.2f} USD at {_clock_text(first)}-{_clock_text(last)} "
            f"({', '.join(names)}) > the equity {equity:.2f} (1.0x); margin needed: {timeline['margin']:.2f} USD -- "
            f"top up the equity to at least {peak_usd:.2f} USD rather than cutting a seat's clip/cap")
    return problems


def self_test():
    """A clean profile, and the six mutations that are exactly the failures this file was written from."""
    clean = {("engine", "order_size"): "100000000", ("engine", "inventory_limit"): "500000000",
             ("engine", "extra_layers"): "1", ("engine", "order_burst"): "4",
             ("engine", "max_exposure_usd"): "160", ("engine", "kill_switch_loss_usd"): "24.9",
             ("engine", "pause_ticks_per_second"): "6", ("engine", "pause_bps_per_second"): "0"}
    args = dict(equity=499.17, price=0.218, sigma=0.07455, k=2.0, beta=0.07, ct_val=10.0)
    assert invariants(clean, **args) == [], invariants(clean, **args)
    cases = (
        ("the $6 stop", {("engine", "kill_switch_loss_usd"): "6"}, "inside one window's noise"),
        ("the 120 cap", {("engine", "max_exposure_usd"): "120"}, "max_exposure_usd is 120.00"),
        ("the burst", {("engine", "order_burst"): "2"}, "below 2*(1+extra_layers)"),
        ("two rulers", {("engine", "pause_bps_per_second"): "31.6"}, "both named"),
        ("three jump rulers", {("engine", "jump_bps"): "12", ("engine", "jump_bps_per_tick"): "1.5"}, "three rulers"),
        ("over beta", {("engine", "kill_switch_loss_usd"): "40"}, "above beta_eq*E"),
    )
    for name, mutation, needle in cases:
        problems = invariants({**clean, **mutation}, **args)
        assert any(needle in problem for problem in problems), (name, mutation, problems)
    # the multi-seat ceiling: a clean split, a declared-total violation, a seat peak over its share, two seats on
    # disjoint sessions whose shares sum past 1.0 (allowed -- they never run together), two overlapping seats whose
    # concurrent peak passes the equity (a margin to top up, not a smaller clip/cap), and a seat with no clock.
    import json as _json, tempfile
    def _seat(equity, total, a, b):
        return {"equity_usd": equity, "total_share": total,
                "seats": {"a": a, "b": b}}
    def _row(share, peak, mark, start, stop):
        row = {"share": share, "ct_val": 10.0, "peak_contracts": peak, "mark": mark}
        if start:
            row["window"] = {"start": start, "stop": stop}
        return row
    seat = _seat(1000.0, 0.60, _row(0.40, 50, 0.19, "09:00", "10:00"), _row(0.20, 40, 0.16, "11:00", "12:00"))
    with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False) as fh:
        _json.dump(seat, fh); seat_path = Path(fh.name)
    assert seat_invariants(seat_path) == [], seat_invariants(seat_path)
    assert seat_timeline(seat_path)["max"][3] == 95.0, seat_timeline(seat_path)["max"]
    seat["seats"]["b"]["share"] = 0.30
    seat_path.write_text(_json.dumps(seat))
    assert any("shares" in problem for problem in seat_invariants(seat_path))
    seat["seats"]["b"]["share"] = 0.20; seat["seats"]["a"]["peak_contracts"] = 300
    seat_path.write_text(_json.dumps(seat))
    assert any("seat a" in problem for problem in seat_invariants(seat_path))
    # disjoint sessions: the shares sum to 1.80 and the concurrent peak is still 95 -- no problem
    seat = _seat(1000.0, 1.80, _row(0.90, 50, 0.19, "09:00", "10:00"), _row(0.90, 40, 0.16, "11:00", "12:00"))
    seat_path.write_text(_json.dumps(seat))
    assert seat_invariants(seat_path) == [], seat_invariants(seat_path)
    # overlapping sessions past the equity: the margin line names the top-up, not a smaller size
    seat = _seat(100.0, 1.20, _row(0.60, 50, 0.12, "09:00", "10:00"), _row(0.60, 30, 0.20, "09:30", "10:30"))
    seat_path.write_text(_json.dumps(seat))
    overlap = seat_invariants(seat_path)
    assert any("max concurrent peak 120.00" in problem and "margin needed: 20.00" in problem for problem in overlap), overlap
    # the per-session sizing: a seat's two windows carry different peaks and shares; the slice uses the window's
    # peak, and the share check is per window (the 2026-12-07 UP plan: 15/75 in 09-12, 20/100 in 12:30-15:30).
    up = {"share": 0.546, "ct_val": 10.0, "peak_contracts": 140, "mark": 0.19,
          "window": {"start": "09:00,12:30", "stop": "12:00,15:30"},
          "window_peaks": [{"start": "09:00", "stop": "12:00", "peak_contracts": 105, "share": 0.41},
                           {"start": "12:30", "stop": "15:30", "peak_contracts": 140, "share": 0.546}]}
    dna = _row(0.4554, 136, 0.163, "15:00", "18:00")
    seat = _seat(500.0, 1.0014, up, dna)
    seat_path.write_text(_json.dumps(seat))
    timeline = seat_timeline(seat_path)
    assert abs(timeline["max"][3] - 487.68) < 0.01, timeline["max"]
    assert abs(timeline["peaks"]["a"] - 266.0) < 0.01, timeline["peaks"]
    assert seat_invariants(seat_path) == [], seat_invariants(seat_path)
    up2 = dict(up); up2["window_peaks"] = [up["window_peaks"][0],
                                           {"start": "12:30", "stop": "15:30", "peak_contracts": 140, "share": 0.50}]
    seat = _seat(500.0, 1.0014, up2, dna)
    seat_path.write_text(_json.dumps(seat))
    assert any("seat a" in problem and "12:30-15:30" in problem for problem in seat_invariants(seat_path)), \
        seat_invariants(seat_path)
    # a seat with no window cannot be laid on the clock
    seat = _seat(1000.0, 0.60, _row(0.40, 50, 0.19, None, None), _row(0.20, 40, 0.16, None, None))
    seat_path.write_text(_json.dumps(seat))
    assert sum("no UTC window" in problem for problem in seat_invariants(seat_path)) == 2, seat_invariants(seat_path)
    seat_path.unlink()
    # A derived money parameter with no formula is how a dollar figure outlives the derivation that sized it.
    specs = {"engine.x": {"quadrant": "boundary", "kind": "derived", "authority": "OWNER_ONLY", "unit": "usd",
                          "evidence_ref": "a row"}}
    assert any("derived_from" in problem for problem in schema_problems(specs)), schema_problems(specs)
    print("check_params self-test OK (the clean profile passes, six mutations each name their invariant, and a derived "
          "dollar without a formula is refused)")
    return 0


def flags_table(rows):
    """The schema as a markdown table: one row a key, its unit and who owns it.

    This is the 'rendered' half of the card: the page carries the table, the schema is its source, and
    `--check-document` refuses a page whose rows have drifted from it. The schema's `unit` and `authority` are the
    registry's copy, so the rendered bytes are the ones the registry produced before the schema became the reader's
    source -- `docs/L2_FLAGS.md`'s generated block does not move.
    """
    lines = ["| key | unit | authority |", "|---|---|---|"]
    for key in sorted(rows):
        row = rows[key]
        lines.append(f"| {key} | {row.get('unit', '')} | {row.get('authority', '')} |")
    return lines


def check_document(path, rows):
    """The page's generated section is the schema's table: every row present, and no row the schema lost."""
    problems = []
    text = Path(path).read_text(encoding="utf-8")
    for line in flags_table(rows)[2:]:
        if line not in text:
            problems.append(f"{path}: the rendered table is missing the row {line.strip()}")
    if "| key | unit | authority |" not in text:
        problems.append(f"{path}: the generated table's header is missing")
    return problems


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--profile", action="append", default=[], metavar="YAML",
                        help="a live config or profile to check; repeat to layer them")
    parser.add_argument("--equity", type=float, default=0.0, help="the account's USDT, for the stop's ceiling")
    parser.add_argument("--price", type=float, default=0.0, help="P_ref, the price the notional is priced at")
    parser.add_argument("--sigma", type=float, default=0.0,
                        help="sigma_win as a fraction (tools/study/window_sigma.py prints it)")
    parser.add_argument("--k", type=float, default=2.0, help="the stop's multiple of sigma")
    parser.add_argument("--beta", type=float, default=0.07, help="the equity fraction a session may lose (owner 2026-12-06)")
    parser.add_argument("--ct-val", type=float, default=10.0, help="coins per contract, the venue's ctVal")
    parser.add_argument("--coverage", action="store_true", help="print the keys the registry has not classified")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--seats", nargs="?", const=str(SEATS_RISK), default=None, metavar="JSON",
                        help="check the multi-seat ceiling (config/seats_risk.json by default): each seat's ladder peak "
                             "fits its share x the equity, and the account's 1.0x is the max **concurrent** peak over "
                             "the seats' UTC windows (config/seats/<name>.yaml), with the margin to top up when short")
    parser.add_argument("--flags-table", action="store_true",
                        help="print the schema as a markdown table the page carries")
    parser.add_argument("--check-document", metavar="PAGE",
                        help="refuse a page whose generated table has drifted from the schema")
    parser.add_argument("--schema", action="store_true",
                        help="prove config/params_schema.yaml against the C++ defaults and parse branches, the registry and "
                             "the runtime reader")
    args = parser.parse_args(argv)
    if args.seats:
        timeline = seat_timeline(Path(args.seats))
        for name in sorted(timeline["peaks"]):
            sessions = timeline["windows"].get(name)
            span = ", ".join(f"{_clock_text(a)}-{_clock_text(b)}" for a, b in sessions) if sessions else "no window"
            print(f"seats: {name} peak {timeline['peaks'][name]:.2f} USD ({span})")
        for first, last, names, peak_usd in timeline["slices"]:
            print(f"  slice {_clock_text(first)}-{_clock_text(last)}: {peak_usd:.2f} USD "
                  f"({peak_usd / timeline['equity']:.3f}x) {', '.join(names) or 'none'}")
        first, last, names, peak_usd = timeline["max"]
        print(f"seats: max concurrent peak {peak_usd:.2f} USD ({peak_usd / timeline['equity']:.3f}x of the "
              f"{timeline['equity']:.2f} equity) at {_clock_text(first)}-{_clock_text(last)} "
              f"({', '.join(names) or 'none'})")
        if timeline["margin"] > 0:
            print(f"seats: margin needed: {timeline['margin']:.2f} USD -- top up the equity to at least "
                  f"{peak_usd:.2f} USD (the 1.0x holds the max concurrent peak, not the sum of the shares)")
        else:
            print(f"seats: no top-up needed -- the equity covers the max concurrent peak")
        problems = seat_invariants(Path(args.seats))
        for problem in problems:
            print(f"seats: {problem}")
        print(f"[SEATS] {len(problems)} problem(s) in {args.seats}")
        return 1 if problems else 0
    if args.self_test:
        return self_test()
    if args.flags_table:
        print("\n".join(flags_table(schema_rows())))
        return 0
    specs = registry()
    problems = schema_problems(specs) + authority_problems(specs)
    if args.schema:
        problems += schema_problems_all(schema_rows(), specs)
    if args.check_document:
        problems += check_document(args.check_document, schema_rows())
    uncovered, stale = coverage(specs)
    print(f"[PARAMS] registry={len(specs)} live_keys={len(specs) - len(stale) + len(uncovered)} "
          f"uncovered={len(uncovered)} not_a_live_key={len(stale)}")
    if args.coverage:
        for key in uncovered:
            print(f"  uncovered {key}")
        for key in stale:
            print(f"  not-a-live-key {key}")
    if args.profile:
        values = {}
        for path in args.profile:
            values.update(lc.parse(Path(path).read_text(encoding="utf-8"), path))
        problems += invariants(values, args.equity, args.price, args.sigma, args.k, args.beta, args.ct_val)
    for problem in problems:
        print(f"check_params: {problem}", file=sys.stderr)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
