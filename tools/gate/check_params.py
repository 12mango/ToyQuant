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
    python3 tools/gate/check_params.py --seats          # the account: peaks, shares, ceilings, audit
    python3 tools/gate/check_params.py --profile profiles/up_c1_as10.yaml --equity 970.79 \\
        --price 0.036 --chain1-k 4 --seats               # the USD-ized cap declaration and the account arithmetic
    python3 tools/gate/check_params.py --self-test

The invariants are arithmetic about a *file*, not about a *session*: they cannot know that the venue's book was thin or
that the feed died. What they can do is refuse the combinations this repository has actually shipped, and name the
failure each one was written from. `--usd-cap-k K` adds the Chain 1 declaration (`L_max,USD = K*N0`, linked stop and
exposure, the equity floor `stop/0.15`, the 750/1.5x account bounds) and, with `--seats`, the manifest/profile/share
chain; `--seats` alone audits that chain without failing on the one pre-existing gap (DNA's 1.5x manifest ceiling).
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
FIELDS = ("quadrant", "kind", "authority", "unit", "evidence_ref", "okx_status")
# Optional lifecycle/role fields: present only when the key needs them (conditional role or cold/deprecated re-open).
OPTIONAL_FIELDS = ("applies_when", "reopen_conditions")
QUADRANTS = ("physical", "analytic", "boundary", "efficacy")
KINDS = ("independent", "derived")
AUTHORITIES = ("OWNER_ONLY", "AGENT_TUNABLE", "SYSTEM")
OKX_STATUSES = ("active", "cold", "deprecated")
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
        extra = sorted(set(spec) - set(FIELDS) - set(OPTIONAL_FIELDS) - {"derived_from"})
        if extra:
            problems.append(f"{key}: {', '.join(extra)} is in the registry and the schema has no field for it, so the "
                            f"runtime would never see it")
        if spec["kind"] == "derived" and spec["unit"] in MONEY_UNITS and not spec.get("derived_from"):
            problems.append(f"{key}: kind=derived in {spec['unit']} without `derived_from`: the formula, not the dollar, "
                            f"is the parameter")
        # Engine-decouple Phase A lifecycle metadata: okx_status is the mechanism's current state (active / cold /
        # deprecated); a cold or deprecated key must say what would re-open it, and a conditional key must state the
        # role/precedence the conflict lint enforces.
        status = spec.get("okx_status")
        if status not in OKX_STATUSES:
            problems.append(f"{key}: okx_status {status!r} is not one of {', '.join(OKX_STATUSES)}")
        if status in ("cold", "deprecated") and not str(spec.get("reopen_conditions") or "").strip():
            problems.append(f"{key}: okx_status={status} needs `reopen_conditions` (what would bring it back)")
        if status == "active" and str(spec.get("reopen_conditions") or "").strip():
            problems.append(f"{key}: an active key should not carry `reopen_conditions`")
        if spec.get("applies_when") is not None and not str(spec.get("applies_when") or "").strip():
            problems.append(f"{key}: applies_when is empty; drop the field or state the role/precedence")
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
        for field in FIELDS + OPTIONAL_FIELDS:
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
    refresh_ticks = number(values, ("engine", "refresh_price_ticks"))
    refresh_bps = number(values, ("engine", "refresh_price_bps"))
    vol_ref_ticks = number(values, ("engine", "as_skew_vol_scale_ref"))
    vol_ref_bps = number(values, ("engine", "as_skew_vol_scale_ref_bps"))

    # The overshoot is the cap plus *every* resting clip behind it -- the primary quote and each extra layer, because the
    # engine's cap check reads the filled position and a sweep can take them all: measured on `w50b`, 69 contracts against
    # a 50 cap. The formula keeps `(1 + extra_layers)`, not `extra_layers`, or it undercounts by one clip.
    # I1 sizes the clip from target notional when `target_notional_usd` is set (owner P1, 2026-12-20); `order_size` is
    # then the fallback, and the real clip at price P is target_notional / (P * ctVal) contracts. The peak takes the
    # larger of the two: at the 0.034 anchor the target clip is 12-13 ct against order_size's 10 ct, so a cap sized on
    # the 70-ct order_size ladder would clip the 76-ct target-notional ladder (2026-12-22, Chain 1 review).
    target_notional = number(values, ("engine", "target_notional_usd"))
    peak_size = size
    if target_notional > 0.0 and price > 0.0 and ct_val > 0.0:
        peak_size = max(size, target_notional / (price * ct_val))
    usd_cap_k = number(values, ("engine", "usd_cap_k"))
    if usd_cap_k > 0.0 and target_notional > 0.0 and price > 0.0 and ct_val > 0.0:
        # Chain 1 live cap: the effective cap is L0_ct(P) = max(1, floor(K*N0/(P*ctVal))) at the reference price, not
        # the profile's inventory_limit placeholder (the live reader omits that flag when usd_cap_k > 0), so the ladder
        # peak is L0_ct + (1 + extra_layers) * effective clip.
        limit = float(max(1, int(usd_cap_k * target_notional / (price * ct_val) + 1e-9)))
    peak_contracts = limit + (1 + layers) * peak_size
    peak_usd = peak_contracts * ct_val * price
    if cap > 0.0 and peak_usd > cap + 1e-9:
        problems.append(f"overshoot: the ladder peaks at {peak_contracts:g} contracts = {peak_usd:.2f} USD and "
                        f"max_exposure_usd is {cap:.2f}: the cap clips the ladder instead of bounding it")
    # The live adapter's per-order notional bound (live_venue.cpp:122-127): an opening order whose notional is above
    # link.venue_max_notional is refused BEFORE the wire and counted only as refused_by_adapter -- invisible to the
    # venue, the fills and the record. The clip is target_notional/(P*ctVal) rounded to whole contracts (order_size
    # when target_notional_usd is unset); round() can land half a contract above N0, and the price drifts on the day,
    # so the check holds the wall to the rounded clip plus its own rounding headroom (0.5*P*ctVal). Measured
    # 2026-12-30: the $50 wall passed every gate on AEON $600/$800/$1000 ($50.33/$66.93/$83.59 max clips) while a
    # live $800 seat would refuse 100% of its opening quotes.
    # OPENING CLIP ONLY: the adapter caps apply only when `!order.reduce_only` (live_venue.cpp:114-128); the reduce-only
    # close path (live_venue.cpp:131-137) sends CLOSE and is deliberately exempt. `invariants` describes an opening
    # quote (target_notional / order_size), so nothing here walls a reduce-only close or a flatten.
    wall = number(values, ("link", "venue_max_notional"))
    if wall > 0.0 and price > 0.0 and ct_val > 0.0:
        clip_ct = (round(target_notional / (price * ct_val)) if target_notional > 0.0 else size)
        clip_usd = clip_ct * price * ct_val
        headroom = 0.5 * price * ct_val
        if clip_usd > wall + 1e-9:
            problems.append(f"adapter wall: opening clip {clip_ct:g} contracts = {clip_usd:.2f} USD > "
                            f"link.venue_max_notional {wall:.2f}: the adapter refuses every opening order before the wire")
        elif clip_usd + headroom > wall + 1e-9:
            problems.append(f"adapter wall: opening clip {clip_usd:.2f} USD fits link.venue_max_notional {wall:.2f} "
                            f"only without rounding headroom (0.5*P*ctVal = {headroom:.2f} -> {clip_usd + headroom:.2f}); "
                            f"a higher price or a rounding step would refuse opening orders")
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
    # The 2026-12-26 tick-regime rulers: each threshold has a tick-count and a bps form, one threshold on two units.
    if refresh_ticks > 0.0 and refresh_bps > 0.0:
        problems.append("mutual exclusion: refresh_price_ticks and refresh_price_bps are one refresh threshold in two "
                        "units -- a profile names one")
    if vol_ref_ticks > 0.0 and vol_ref_bps > 0.0:
        problems.append("mutual exclusion: as_skew_vol_scale_ref and as_skew_vol_scale_ref_bps are one volatility "
                        "reference in two units -- a profile names one")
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


def seat_manifest_problems(name: str, row: dict, equity: float, seats_dir=None, root=None) -> list[str]:
    """The seat's three declarations of one ceiling: the manifest's `ceiling`, the profile's `max_exposure_usd`, and
    `seats_risk.json`'s `share x equity`.

    The share is the declared ceiling over the stated equity, not an independent number: when UP's ceiling changes (a
    Chain 1 K, a resized tier) the share must move with it, or the account's 1.0x and the 750 write-time sum are checked
    against a seat that no longer exists. A synthetic row (the self-test) has no manifest and is skipped; a seat with a
    manifest must satisfy all three.
    """
    seats_dir = SEATS_DIR if seats_dir is None else Path(seats_dir)
    root = ROOT if root is None else Path(root)
    manifest_path = seats_dir / f"{name}.yaml"
    if not manifest_path.is_file():
        return []
    manifest = yaml.safe_load(manifest_path.read_text(errors="replace")) or {}
    problems = []
    ceiling_raw = manifest.get("ceiling")
    if ceiling_raw is None:
        return [f"seat {name}: {manifest_path.name} names no ceiling"]
    ceiling = float(ceiling_raw)
    # A per-window sizing (`window_peaks`) carries one share per window, not a single seat share; its per-window peaks
    # are already checked against their own shares by seat_invariants, so only the manifest/profile equality applies.
    if not row.get("window_peaks"):
        derived = float(row["share"]) * equity
        if abs(derived - ceiling) > 0.011:
            problems.append(
                f"seat {name}: share {row['share']:g} x {equity:.2f} = {derived:.2f} != the manifest ceiling "
                f"{ceiling:.2f} -- the share is the declared ceiling over the equity; re-derive it when the ceiling moves")
    profile_ref = manifest.get("profile")
    profile_path = root / str(profile_ref) if profile_ref else None
    if not profile_path or not profile_path.is_file():
        problems.append(f"seat {name}: manifest profile {profile_ref!r} is not a file")
    else:
        profile = yaml.safe_load(profile_path.read_text(errors="replace")) or {}
        declared = (profile.get("engine") or {}).get("max_exposure_usd")
        if declared is None or abs(float(declared) - ceiling) > 0.011:
            problems.append(
                f"seat {name}: profile {profile_ref} max_exposure_usd {declared} != the manifest ceiling {ceiling:g}; "
                f"the ceiling is declared once and the two copies must be the same number")
    return problems


def seat_audit(path: Path, seats_dir=None, root=None) -> list[str]:
    """Non-failing audit of the declaration chain `manifest ceiling == profile max_exposure_usd == share x equity`.

    Not part of `[SEATS]` because the tree carries one pre-existing gap the account arithmetic already works around
    (2026-12-22): DNA's manifest and profile carry the 2026-12-09 1.5x cell (ceiling 332.52) while its `seats_risk.json`
    row is still the 19/98 cell (share 0.22397, peak 136 -> 221.68), so a strict share check would fail the gate on a
    seat this change does not touch. The note names it without blocking; a Chain 1 seat is held to it by
    `--usd-cap-k` (where it is a problem, not a note).
    """
    data = json.loads(Path(path).read_text())
    equity = float(data["equity_usd"])
    notes = []
    for name in sorted(data["seats"]):
        notes += seat_manifest_problems(name, data["seats"][name], equity, seats_dir=seats_dir, root=root)
    return notes


def seat_invariants(path: Path, max_exposure_ratio: float = 1.0) -> list[str]:
    """The multi-seat ceiling: the shares declare the allocation and each seat's peak fits its share x the equity;
    the account's **max concurrent peak** must fit `max_exposure_ratio x equity` (the policy's max exposure / E), and
    a shortfall is a margin to top up, not a smaller size.

    The owner's 2026-12-06 split (config/seats_risk.json) and the 2026-12-07 time-slice rule. A seat's peak is its
    inventory cap plus the ladder's resting clips, the same shape the single-profile overshoot invariant uses. The
    ratio defaults to 1.0 for callers/tests that predate the 2027-01-03 policy block; `--seats` passes the policy value.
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
    exposure_limit = max_exposure_ratio * equity
    if exposure_limit > 0.0 and peak_usd > exposure_limit + 1e-9:
        problems.append(
            f"the max concurrent peak {peak_usd:.2f} USD at {_clock_text(first)}-{_clock_text(last)} "
            f"({', '.join(names)}) > the {max_exposure_ratio:g}x exposure bound {exposure_limit:.2f} (equity {equity:.2f}); "
            f"margin needed: {peak_usd - exposure_limit:.2f} USD -- top up the equity to at least "
            f"{peak_usd / max_exposure_ratio:.2f} USD rather than cutting a seat's clip/cap")
    return problems


# Chain 1's declared linkage: the 1x anchors are the tree's (L_max,USD = 17.20 at K=4, N0=4.30; stop 32; exposure
# 132.8), so s = 32/17.20 and e = 132.8/17.20 -- the same constants the replay flag carries (`iteration_policy.h`).
USD_CAP_STOP_MULT = 32.0 / 17.20
USD_CAP_EXPOSURE_MULT = 132.8 / 17.20
ACCOUNT_POLICY = ROOT / "config" / "account_policy.yaml"


def policy_limits(policy_path=None):
    """The owner's account-policy thresholds, read from config/account_policy.yaml instead of hardcoded literals.

    `max_exposure_to_equity` (legacy `max_ceiling_to_equity` alias) bounds both the sum of ceilings and the max
    concurrent peak; `single_seat_stop_to_equity` is the per-seat stop clamp (formerly the 0.15 survival-beta
    default); `combined_stop_to_equity` is the stop-sum audit basis (formerly 0.15). Missing new names fall back to
    the legacy names, then to the pre-2027-01-03 defaults (1.0x, 0.15, 0.15) so an older tree keeps its exact check.
    The CLI `--beta` and `--stop-sum-beta` remain explicit overrides for a scenario.
    """
    try:
        policy = yaml.safe_load(Path(policy_path or ACCOUNT_POLICY).read_text(errors="replace")) or {}
    except OSError:
        policy = {}

    def _first(*names, default):
        for name in names:
            if policy.get(name) is not None:
                return float(policy[name])
        return default

    return {
        "max_exposure_to_equity": _first("max_exposure_to_equity", "max_ceiling_to_equity", default=1.0),
        "single_seat_stop_to_equity": _first("single_seat_stop_to_equity", "stop_to_equity", default=0.15),
        "combined_stop_to_equity": _first("combined_stop_to_equity", "stop_sum_to_equity", default=0.15),
    }


def load_profile_values(paths):
    """The layered profile values, through the reader the host's ExecStartPre runs (one parser, one allowlist)."""
    values = {}
    for path in paths:
        values.update(lc.parse(Path(path).read_text(encoding="utf-8"), path))
    return values


def usd_cap_checks(values, k, equity, beta=0.15, seats_path=None, profile_path="", seats_dir=None, root=None,
                  policy_path=None):
    """Chain 1: one declaration, and equity as a feasibility bound rather than a formula for the ceiling.

    `L_max,USD = K * N0` (N0 = engine.target_notional_usd), `kill_switch_loss_usd = s * L_max`,
    `max_exposure_usd = e * L_max`, with s/e from the profile's engine.usd_cap_stop_mult/usd_cap_exposure_mult (defaults
    1.860465 / 7.720930). The equity enters only as the survival bound `stop <= beta * E` (which names the
    equity floor and the top-up), the policy's run-time bound on the ceiling sum and the concurrent peak. With
    `--seats` it also holds the manifest ceiling, the profile's declared ceiling, `seats_risk.json`'s share and the
    account policy's write-time budget to the same number, and returns `(problems, summary)`.
    """
    problems = []
    n0 = number(values, ("engine", "target_notional_usd"))
    stop = number(values, ("engine", "kill_switch_loss_usd"))
    cap = number(values, ("engine", "max_exposure_usd"))
    # Per-profile s/e since research/up-live-keys: the profile's engine.usd_cap_stop_mult / usd_cap_exposure_mult when
    # named, else the 1x K=4 anchor defaults (1.860465 / 7.720930); the linked envelope is stop = s*K*N0, exposure =
    # e*K*N0. A named s/e must be positive; a profile with no s/e behaves exactly as before.
    s = number(values, ("engine", "usd_cap_stop_mult"), USD_CAP_STOP_MULT)
    e = number(values, ("engine", "usd_cap_exposure_mult"), USD_CAP_EXPOSURE_MULT)
    l_max = k * n0
    want_stop = s * l_max
    want_cap = e * l_max
    summary = {"k": k, "n0": n0, "l_max": l_max, "s": s, "e": e, "stop": want_stop, "exposure": want_cap,
               "equity": equity}
    if ("engine", "usd_cap_stop_mult") in values and not (s > 0.0):
        problems.append("usd-cap: engine.usd_cap_stop_mult is the linked stop ratio s and must be > 0")
    if ("engine", "usd_cap_exposure_mult") in values and not (e > 0.0):
        problems.append("usd-cap: engine.usd_cap_exposure_mult is the linked exposure ratio e and must be > 0")
    if n0 <= 0.0:
        problems.append("usd-cap: engine.target_notional_usd is N0 and must be > 0 to size L_max,USD = K*N0")
    else:
        if abs(stop - want_stop) > 0.011:
            problems.append(
                f"usd-cap: kill_switch_loss_usd {stop:.2f} != s*L_max = {want_stop:.2f} "
                f"(s={s:.6f}, L_max = {k:g} * {n0:.2f} = {l_max:.2f})")
        if abs(cap - want_cap) > 0.011:
            problems.append(
                f"usd-cap: max_exposure_usd {cap:.2f} != e*L_max = {want_cap:.2f} "
                f"(e={e:.6f}, L_max = {l_max:.2f})")
    e_min = want_stop / beta if beta > 0.0 else 0.0
    summary.update({"beta": beta, "e_min": e_min, "beta_e": beta * equity, "top_up": e_min - equity})
    if equity <= 0.0:
        problems.append("usd-cap: --equity is needed for the survival bound stop <= beta*E and the top-up arithmetic")
    elif want_stop > beta * equity + 1e-9:
        problems.append(
            f"usd-cap: stop {want_stop:.2f} > beta_eq*E = {beta * equity:.2f} ({beta:g} of {equity:.2f}); equity must be "
            f"at least {e_min:.2f} -- top up {e_min - equity:.2f} USD (the survival bound binds; 1.0x/1.5x do not)")
    if seats_path is not None:
        data = json.loads(Path(seats_path).read_text())
        risk_equity = float(data["equity_usd"])
        seats_dir = SEATS_DIR if seats_dir is None else Path(seats_dir)
        root = ROOT if root is None else Path(root)
        sum_ceilings = 0.0
        matched = None
        for name, row in data["seats"].items():
            manifest = seats_dir / f"{name}.yaml"
            ceiling = None
            if manifest.is_file():
                manifest_values = yaml.safe_load(manifest.read_text(errors="replace")) or {}
                if manifest_values.get("ceiling") is not None:
                    ceiling = float(manifest_values["ceiling"])
                if profile_path and Path(str(manifest_values.get("profile", ""))) == Path(profile_path):
                    matched = name
            if ceiling is None:
                ceiling = (float(row.get("peak_contracts") or 0.0) * float(row.get("ct_val") or 0.0)
                           * float(row.get("mark") or 0.0))
            sum_ceilings += ceiling
        summary["sum_ceilings"] = sum_ceilings
        if matched is None:
            problems.append(f"usd-cap: no config/seats/<seat>.yaml names the profile {profile_path}")
        else:
            manifest = seats_dir / f"{matched}.yaml"
            manifest_values = yaml.safe_load(manifest.read_text(errors="replace")) or {}
            ceiling = float(manifest_values.get("ceiling") or 0.0)
            if abs(ceiling - want_cap) > 0.011:
                problems.append(
                    f"usd-cap: config/seats/{matched}.yaml ceiling {ceiling:.2f} != e*L_max = {want_cap:.2f}; the manifest, "
                    f"the profile and the linked exposure are one declaration")
            # The share is the declared ceiling over the stated equity, and the manifest ceiling is the profile's
            # max_exposure_usd: a Chain 1 seat is held to all three (the pre-existing DNA gap is a note in --seats).
            for problem in seat_manifest_problems(matched, data["seats"][matched], risk_equity, seats_dir=seats_dir,
                                                  root=root):
                problems.append(f"usd-cap: {problem}")
            # The seat's declared peak must cover the Chain 1 ladder at its mark: L0_ct + (1+layers)*target clip.
            risk_row = data["seats"][matched]
            mark = float(risk_row.get("mark") or 0.0)
            seat_ct = float(risk_row.get("ct_val") or 0.0)
            if mark > 0.0 and seat_ct > 0.0 and n0 > 0.0:
                effective_cap = max(1, int(k * n0 / (mark * seat_ct) + 1e-9))
                clip_ct = int(n0 / (mark * seat_ct) + 0.5)
                expected_peak = effective_cap + (1 + int(number(values, ("engine", "extra_layers")))) * clip_ct
                declared_peak = int(float(risk_row.get("peak_contracts") or 0.0) + 0.5)
                if declared_peak < expected_peak - 1:
                    problems.append(
                        f"usd-cap: config/seats_risk.json seat {matched} peak_contracts {declared_peak} is below the "
                        f"Chain 1 peak {expected_peak} ct at mark {mark:g} (L0_ct {effective_cap} + "
                        f"(1+extra_layers)*clip {clip_ct}); the 1.0x peak would be understated -- re-derive it under the "
                        f"A4 guard")
                # The adapter's per-order wall must cover the opening clip at the seat's own mark plus rounding
                # headroom, or every opening order is refused before the wire (live_venue.cpp:122-127).
                # OPENING CLIP ONLY: the adapter wall is exempt for reduce-only closes (live_venue.cpp:114-128 vs
                # 131-137); this checks the opening clip at the seat's mark, never a reduce-only close/flatten.
                wall = number(values, ("link", "venue_max_notional"))
                if wall > 0.0:
                    clip_usd = clip_ct * mark * seat_ct
                    headroom = 0.5 * mark * seat_ct
                    if clip_usd > wall + 1e-9:
                        problems.append(
                            f"usd-cap: adapter wall link.venue_max_notional {wall:.2f} < opening clip {clip_ct} ct = "
                            f"{clip_usd:.2f} USD at mark {mark:g}: the adapter refuses every opening order before the wire")
                    elif clip_usd + headroom > wall + 1e-9:
                        problems.append(
                            f"usd-cap: adapter wall link.venue_max_notional {wall:.2f} covers the opening clip "
                            f"{clip_usd:.2f} USD at mark {mark:g} only without rounding headroom "
                            f"(0.5*P*ctVal -> {clip_usd + headroom:.2f}); a higher price would refuse opening orders")
        policy = yaml.safe_load(Path(policy_path or ACCOUNT_POLICY).read_text()) or {}
        budget = float(policy.get("max_total_ceiling_usd") or 0.0)
        ratio = float(policy.get("max_exposure_to_equity") or policy.get("max_ceiling_to_equity") or 0.0)
        summary.update({"budget": budget, "ratio": ratio})
        if budget > 0.0 and sum_ceilings > budget + 1e-9:
            problems.append(
                f"usd-cap: sum of ceilings {sum_ceilings:.2f} > account_policy max_total_ceiling_usd {budget:.2f} by "
                f"{sum_ceilings - budget:.2f}; the policy's own {ratio:g}x rule at the required equity {e_min:.2f} gives "
                f"{ratio * e_min:.2f} -- re-derive the write-time absolute or keep K=8@1x")
        if equity > 0.0 and ratio > 0.0 and sum_ceilings > ratio * equity + 1e-9:
            problems.append(
                f"usd-cap: sum of ceilings {sum_ceilings:.2f} > the {ratio:g}x run-time bound {ratio * equity:.2f} at "
                f"equity {equity:.2f}")
        if equity > 0.0 and ratio > 0.0:
            timeline = seat_timeline(Path(seats_path))
            limit = ratio * equity
            if timeline["max"][3] > limit + 1e-9:
                problems.append(
                    f"usd-cap: the max concurrent peak {timeline['max'][3]:.2f} (static seats_risk marks) > the "
                    f"{ratio:g}x exposure bound {limit:.2f} at equity {equity:.2f}; top up "
                    f"{timeline['max'][3] - limit:.2f} USD")
    return problems, summary


def usd_cap_line(summary):
    """One `[USD-CAP]` line: the linked envelope, the equity floor/top-up, and (with --seats) the sum and policy."""
    parts = [f"K={summary['k']:g}", f"N0={summary['n0']:.2f}", f"L_max={summary['l_max']:.2f}",
             f"stop={summary['stop']:.2f}", f"exposure={summary['exposure']:.2f}"]
    if summary.get("equity", 0.0) > 0.0:
        parts += [f"equity={summary['equity']:.2f}", f"beta_E={summary['beta_e']:.2f}",
                  f"E_min={summary['e_min']:.2f}", f"top_up={summary['top_up']:+.2f}"]
    if "sum_ceilings" in summary:
        parts += [f"sum_ceilings={summary['sum_ceilings']:.2f}", f"policy={summary['budget']:.2f}"]
        if summary.get("equity", 0.0) > 0.0:
            parts.append(f"{summary['ratio']:g}xE={summary['ratio'] * summary['equity']:.2f}")
    return "[USD-CAP] " + " ".join(parts)


def stop_sum_check(stops, beta, equity, exclude=(), block=False):
    """Audit the account-level sum of seat stops against beta*E (owner policy gap found 2026-12-30).

    `check_params` checks each seat's `stop <= beta*E` but never sums stops; an 8x UP + AEON $400 book can pass every
    gate with sum(stops) 150.77 > beta*E 137.26. This audit is a **warning by default** (it appends one `[STOP-SUM]`
    line and changes no exit status); `--stop-sum-block` turns an excess into a problem. Default basis is the survival beta (0.15 from 2026-12-30; pass 0.07 for the old Policy-B E07 view). `exclude` names retired/stress
    rows (e.g. dna,nes) so the active set can be audited separately; the line names included/excluded seats.
    """
    excluded = set(exclude or ())
    included = {name: float(value) for name, value in stops.items() if name not in excluded}
    total = sum(included.values())
    beta_e = beta * equity
    excess = total - beta_e
    status = "WARN" if excess > 1e-9 else "OK"
    names = ",".join(sorted(included)) or "none"
    excluded_names = ",".join(sorted(excluded)) or "none"
    line = (f"[STOP-SUM] seats={len(included)} stops={total:.2f} beta_E={beta_e:.2f} "
            f"excess={excess:+.2f} status={status} included={names} excluded={excluded_names} "
            f"basis={beta:g} (warning only; --stop-sum-block fails)")
    problems = []
    if block and excess > 1e-9:
        problems.append(
            f"stop-sum: sum of stops {total:.2f} > beta_eq*E = {beta_e:.2f} by {excess:.2f} "
            f"(included={names}; excluded={excluded_names}); top up or reduce -- policy is block")
    return line, problems


def seats_profiles_sweep(seats_path, seats_dir=None, root=None, beta=None, stop_sum_exclude=(),
                         stop_sum_block=False, stop_sum_beta=None):
    """Hold every manifest's profile through the Chain-1 derivation against seats_risk.json.

    2026-12-30 audit: `--seats` trusts `peak_contracts` in the risk row, and `verify_l2` did not run `--profile ...
    --usd-cap-k ... --seats` for each seat, so the 12-29 N860K12 fill (`c953829`) left UP `peak_contracts` at 288 while
    the Chain-1 peak at the declared mark 0.0413 was 291 ct (fixed on main `402e286`) and every commit/deploy gate
    passed. This sweep is the missing gate: for each `config/seats/<name>.yaml` whose profile names `engine.usd_cap_k`,
    it runs the same `usd_cap_checks` as `--profile <p> --usd-cap-k <K> --seats` (manifest ceiling, profile ceiling,
    share, ladder peak at the row's mark, exposure ratio, equity floor); a seat without `usd_cap_k` is skipped by name (its
    window/ceiling still audited by `--seats`). Returns (problems, lines, counts).
    """
    root = Path(root) if root is not None else ROOT
    seats_dir = Path(seats_dir) if seats_dir is not None else root / "config" / "seats"
    seats_path = Path(seats_path)
    try:
        equity = float(json.loads(seats_path.read_text())["equity_usd"])
    except (OSError, KeyError, ValueError, json.JSONDecodeError) as error:
        return [f"seats-profiles: cannot read equity from {seats_path}: {error}"], [], {"seats": 0, "checked": 0,
                                                                                          "skipped": []}
    policy_path = root / "config" / "account_policy.yaml"
    limits = policy_limits(policy_path if policy_path.is_file() else None)
    if beta is None:
        beta = limits["single_seat_stop_to_equity"]
    if stop_sum_beta is None:
        stop_sum_beta = limits["combined_stop_to_equity"]
    manifests = sorted(seats_dir.glob("*.yaml"))
    problems, lines, skipped = [], [], []
    checked = 0
    stops = {}
    for manifest_path in manifests:
        seat = manifest_path.stem
        manifest = yaml.safe_load(manifest_path.read_text(errors="replace")) or {}
        profile_ref = manifest.get("profile")
        profile_path = root / str(profile_ref) if profile_ref else None
        if not profile_ref or not profile_path or not profile_path.is_file():
            problems.append(f"seats-profiles: {seat}: manifest profile {profile_ref!r} is not a file")
            continue
        values = load_profile_values([str(profile_path)])
        k = number(values, ("engine", "usd_cap_k"))
        if not (k > 0.0):
            skipped.append(seat)
            continue
        chain_problems, chain_summary = usd_cap_checks(
            values, k, equity, beta, seats_path=seats_path, profile_path=str(profile_ref), seats_dir=seats_dir,
            root=root, policy_path=policy_path if policy_path.is_file() else None)
        checked += 1
        for problem in chain_problems:
            problems.append(f"{seat}: {problem}")
        if chain_summary is not None:
            stops[seat] = chain_summary.get("stop", 0.0)
            lines.append(f"[{seat}] {usd_cap_line(chain_summary)} ({len(chain_problems)} problem(s))")
    stop_line, stop_problems = stop_sum_check(stops, stop_sum_beta, equity, stop_sum_exclude, stop_sum_block)
    lines.append(stop_line)
    problems.extend(stop_problems)
    return problems, lines, {"seats": len(manifests), "checked": checked, "skipped": skipped}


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
        ("two refresh rulers", {("engine", "refresh_price_ticks"): "1", ("engine", "refresh_price_bps"): "25"},
         "one refresh threshold"),
        ("two volscale references", {("engine", "as_skew_vol_scale_ref"): "5",
                                     ("engine", "as_skew_vol_scale_ref_bps"): "125"}, "one volatility reference"),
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
    assert seat_invariants(seat_path, max_exposure_ratio=2.5) == [], \
        seat_invariants(seat_path, max_exposure_ratio=2.5)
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
    # I1's target-notional clip: at P=0.036, target 4.30 is a ~12 ct clip, so the ladder peaks at 50 + 2*12 = 74 ct, not
    # the 70 ct order_size alone gives; a cap between the two is an overshoot (the order_size-vs-clip gap, 2026-12-22).
    clip_case = {**clean, ("engine", "target_notional_usd"): "4.30", ("engine", "max_exposure_usd"): "26.0"}
    clip_problems = invariants(clip_case, equity=499.17, price=0.036, sigma=0.07455, k=2.0, beta=0.07, ct_val=10.0)
    assert any("overshoot" in problem for problem in clip_problems), clip_problems
    # The adapter wall: a $4 wall under a $4.32 opening clip is refused, a $50 wall is clean.
    wall_low = invariants({**clip_case, ("link", "venue_max_notional"): "4.0"}, equity=499.17, price=0.036,
                          sigma=0.07455, k=2.0, beta=0.07, ct_val=10.0)
    assert any("adapter wall" in problem and "link.venue_max_notional 4.00" in problem
               for problem in wall_low), wall_low
    wall_ok = invariants({**clip_case, ("link", "venue_max_notional"): "50"}, equity=499.17, price=0.036,
                         sigma=0.07455, k=2.0, beta=0.07, ct_val=10.0)
    assert not any("adapter wall" in problem for problem in wall_ok), wall_ok
    # A wall that covers the clip but not its rounding headroom (clip $4.32 + 0.5*P*ctVal $0.18 > $4.40) is named.
    wall_head = invariants({**clip_case, ("link", "venue_max_notional"): "4.40"}, equity=499.17, price=0.036,
                           sigma=0.07455, k=2.0, beta=0.07, ct_val=10.0)
    assert any("adapter wall" in problem and "without rounding headroom" in problem for problem in wall_head), wall_head
    # Chain 1: one declaration (L_max = K*N0, stop = s*L_max, exposure = e*L_max); the equity is the survival bound.
    k12 = {("engine", "target_notional_usd"): "4.30", ("engine", "kill_switch_loss_usd"): "96",
           ("engine", "max_exposure_usd"): "398.4", ("engine", "order_size"): "100000000",
           ("engine", "inventory_limit"): "1500000000", ("engine", "extra_layers"): "1"}
    cprobs, s12 = usd_cap_checks(k12, 12.0, 1371.43, beta=0.07)
    assert cprobs == [], cprobs
    # Owner 2026-12-30: the survival beta is 15%; the default derives E_min = stop/0.15 and beta_E = 0.15*E.
    c15, s15 = usd_cap_checks(k12, 12.0, 1371.43)
    assert c15 == [] and abs(s15["beta"] - 0.15) < 1e-12 and abs(s15["e_min"] - 640.0) < 0.01, (c15, s15)
    assert abs(s12["l_max"] - 51.6) < 1e-9 and abs(s12["e_min"] - 1371.4286) < 0.01, s12
    assert abs(s12["exposure"] - 398.4) < 1e-9 and abs(s12["stop"] - 96.0) < 1e-9, s12
    short = usd_cap_checks(k12, 12.0, 970.79, beta=0.07)[0]
    assert any("> beta_eq*E" in p and "1371.43" in p and "400.64" in p for p in short), short
    assert any("kill_switch_loss_usd" in p for p in usd_cap_checks(
        {**k12, ("engine", "kill_switch_loss_usd"): "32"}, 12.0, 1371.43, beta=0.07)[0])
    assert any("max_exposure_usd" in p for p in usd_cap_checks(
        {**k12, ("engine", "max_exposure_usd"): "132.8"}, 12.0, 1371.43, beta=0.07)[0])
    # The K=4 anchor is the tree's 1x point (L_max 17.20, stop 32, exposure 132.80), which today's profile already is.
    c4, s4 = usd_cap_checks({**k12, ("engine", "kill_switch_loss_usd"): "32",
                            ("engine", "max_exposure_usd"): "132.8"}, 4.0, 970.788, beta=0.07)
    assert c4 == [] and abs(s4["top_up"] - (32.0 / 0.07 - 970.788)) < 0.01 and s4["top_up"] < 0, (c4, s4)
    # The three declarations of one ceiling: manifest ceiling == profile max_exposure_usd == share x equity.
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        seats_dir = root / "config" / "seats"
        seats_dir.mkdir(parents=True)
        (root / "profiles").mkdir()
        (seats_dir / "a.yaml").write_text("instrument: X\nprofile: profiles/a.yaml\nceiling: 132.8\n", encoding="utf-8")
        (root / "profiles" / "a.yaml").write_text("engine:\n  max_exposure_usd: 132.8\n", encoding="utf-8")
        row_a = {"share": 0.13416, "ct_val": 10.0, "peak_contracts": 70, "mark": 0.1897,
                 "window": {"start": "00:00", "stop": "24:00"}}
        assert seat_manifest_problems("a", row_a, 989.8, seats_dir=seats_dir, root=root) == [], \
            seat_manifest_problems("a", row_a, 989.8, seats_dir=seats_dir, root=root)
        assert any("share 0.41" in p for p in seat_manifest_problems(
            "a", dict(row_a, share=0.41), 989.8, seats_dir=seats_dir, root=root))
        (root / "profiles" / "a.yaml").write_text("engine:\n  max_exposure_usd: 398.01\n", encoding="utf-8")
        assert any("398.01" in p for p in seat_manifest_problems("a", row_a, 989.8, seats_dir=seats_dir, root=root))
        # The default --seats audit: a clean single-seat file is silent; a stale share (e.g. DNA's pre-1.5x row) is named
        # without failing the gate.
        one = {"equity_usd": 989.8, "total_share": 0.13416, "seats": {"a": row_a}}
        one_path = root / "one.json"
        one_path.write_text(_json.dumps(one), encoding="utf-8")
        (root / "profiles" / "a.yaml").write_text("engine:\n  max_exposure_usd: 132.8\n", encoding="utf-8")
        assert seat_audit(one_path, seats_dir=seats_dir, root=root) == [], seat_audit(one_path, seats_dir=seats_dir, root=root)
        one["seats"]["a"]["share"] = 0.41
        one_path.write_text(_json.dumps(one), encoding="utf-8")
        assert any("share 0.41" in note for note in seat_audit(one_path, seats_dir=seats_dir, root=root)), seat_audit(one_path, seats_dir=seats_dir, root=root)
        # --seats + --usd-cap-k at a top-up equity: K=12's declaration fits 1.5x and the 1.0x peak, and the policy's 750
        # write-time absolute is the one bound that fails (by 34.72); its own 1.5x rule at E_min is 2057.14.
        (seats_dir / "a.yaml").write_text("instrument: X\nprofile: profiles/a.yaml\nceiling: 398.4\n", encoding="utf-8")
        (root / "profiles" / "a.yaml").write_text("engine:\n  max_exposure_usd: 398.4\n", encoding="utf-8")
        (seats_dir / "b.yaml").write_text("instrument: Y\nprofile: profiles/b.yaml\nceiling: 386.32\n", encoding="utf-8")
        (root / "profiles" / "b.yaml").write_text("engine:\n  max_exposure_usd: 386.32\n", encoding="utf-8")
        chain = {"equity_usd": 1371.43, "total_share": 0.57219, "seats": {
            "a": {"share": 0.29050, "ct_val": 10.0, "peak_contracts": 176, "mark": 0.0344,
                  "window": {"start": "00:00", "stop": "24:00"}},
            "b": {"share": 0.28169, "ct_val": 10.0, "peak_contracts": 193.16, "mark": 0.2,
                  "window": {"start": "06:00", "stop": "18:00"}}}}
        chain_path = root / "seats_risk.json"
        chain_path.write_text(_json.dumps(chain), encoding="utf-8")
        policy = root / "account_policy.yaml"
        policy.write_text("max_total_ceiling_usd: 2057.14\nmax_ceiling_to_equity: 1.5\n", encoding="utf-8")
        cprobs, csum = usd_cap_checks(k12, 12.0, 1371.43, beta=0.07, seats_path=chain_path, profile_path="profiles/a.yaml",
                                     seats_dir=seats_dir, root=root, policy_path=policy)
        assert cprobs == [], cprobs
        assert abs(csum["sum_ceilings"] - 784.72) < 0.01 and abs(csum["budget"] - 2057.14) < 0.01, csum
        cwall = usd_cap_checks({**k12, ("link", "venue_max_notional"): "4.0"}, 12.0, 1371.43, beta=0.07,
                               seats_path=chain_path, profile_path="profiles/a.yaml", seats_dir=seats_dir,
                               root=root, policy_path=policy)[0]
        assert any("adapter wall" in p and "link.venue_max_notional 4.00" in p for p in cwall), cwall
        policy.write_text("max_total_ceiling_usd: 750\nmax_ceiling_to_equity: 1.5\n", encoding="utf-8")
        c750 = usd_cap_checks(k12, 12.0, 1371.43, beta=0.07, seats_path=chain_path, profile_path="profiles/a.yaml",
                             seats_dir=seats_dir, root=root, policy_path=policy)[0]
        assert any("max_total_ceiling_usd 750.00" in p and "34.72" in p and "2057.14" in p for p in c750), c750
        (seats_dir / "a.yaml").write_text("instrument: X\nprofile: profiles/a.yaml\nceiling: 132.8\n", encoding="utf-8")
        cmanifest = usd_cap_checks(k12, 12.0, 1371.43, beta=0.07, seats_path=chain_path, profile_path="profiles/a.yaml",
                                  seats_dir=seats_dir, root=root, policy_path=policy)[0]
        assert any("ceiling 132.80 != e*L_max = 398.40" in p for p in cmanifest), cmanifest
    # Chain 1 live key auto-read: invariants uses L0_ct(P) as the effective cap (the inventory_limit placeholder is not
    # a cap), and usd_cap_checks holds the seat's peak_contracts to L0_ct + (1+extra_layers)*clip.
    import tempfile
    with tempfile.TemporaryDirectory() as scratch:
        root = Path(scratch)
        (root / "config" / "seats").mkdir(parents=True)
        (root / "profiles").mkdir()
        profile = root / "profiles" / "up_v2_c1.yaml"
        profile.write_text(
            "engine:\n  symbol: UP-USDT-SWAP\n  strategy: active_l2\n  target_notional_usd: 4.30\n"
            "  usd_cap_k: 12\n  extra_layers: 1\n"
            "  order_size: 100000000\n  inventory_limit: 50000000000\n  kill_switch_loss_usd: 96\n"
            "  max_exposure_usd: 398.4\n  aging_add_stop_s: 600\n  clip_taper_p: 2\n"
            "  aging_add_stop_mode: soft\nlink:\n  market_endpoint: 127.0.0.1:8765\n", encoding="utf-8")
        values = load_profile_values([str(profile)])
        assert invariants(values, 1371.43, 0.0344, 0.07455, 2.0, 0.07, 10.0) == [], \
            invariants(values, 1371.43, 0.0344, 0.07455, 2.0, 0.07, 10.0)
        (root / "config" / "seats" / "up.yaml").write_text(
            "ceiling: 398.4\nprofile: profiles/up_v2_c1.yaml\n", encoding="utf-8")
        seats = root / "config" / "seats_risk.json"
        base = {"equity_usd": 1371.43, "seats": {"up": {
            "share": 398.4 / 1371.43, "peak_contracts": 176, "mark": 0.0344, "ct_val": 10.0,
            "window": {"start": "00:00", "stop": "24:00"}}}}
        seats.write_text(json.dumps(base), encoding="utf-8")
        policy = root / "config" / "account_policy.yaml"
        policy.write_text("max_total_ceiling_usd: 2057.14\nmax_ceiling_to_equity: 1.5\n", encoding="utf-8")
        args = dict(seats_path=seats, profile_path="profiles/up_v2_c1.yaml",
                    seats_dir=root / "config" / "seats", root=root, policy_path=policy)
        probs, summary = usd_cap_checks(values, 12.0, 1371.43, 0.07, **args)
        assert probs == [], probs
        assert abs(summary["stop"] - 96.0) < 1e-9 and abs(summary["exposure"] - 398.4) < 1e-9, summary
        stale = json.loads(json.dumps(base))
        stale["seats"]["up"]["peak_contracts"] = 70
        seats.write_text(json.dumps(stale), encoding="utf-8")
        probs, _ = usd_cap_checks(values, 12.0, 1371.43, 0.07, **args)
        assert any("peak_contracts 70" in p and "176" in p for p in probs), probs
        bad = load_profile_values([str(profile)])
        bad[("engine", "kill_switch_loss_usd")] = "32"
        probs, _ = usd_cap_checks(bad, 12.0, 1371.43, 0.07, **args)
        assert any("kill_switch_loss_usd 32.00" in p and "96.00" in p for p in probs), probs
        # Native per-profile s/e (research/up-live-keys): s=0.5, e=1.5 at K=12, N0=4.30 -> stop 25.80, exposure 77.40;
        # the manifest ceiling, share and policy move with the native exposure, and a stale 96.00 stop is refused.
        native_profile = root / "profiles" / "up_native.yaml"
        native_profile.write_text(
            "engine:\n  symbol: UP-USDT-SWAP\n  strategy: active_l2\n  target_notional_usd: 4.30\n"
            "  usd_cap_k: 12\n  extra_layers: 1\n  order_size: 100000000\n  inventory_limit: 50000000000\n"
            "  usd_cap_stop_mult: 0.5\n  usd_cap_exposure_mult: 1.5\n  kill_switch_loss_usd: 25.8\n"
            "  max_exposure_usd: 77.4\n  aging_add_stop_s: 600\n  clip_taper_p: 2\n  aging_add_stop_mode: soft\n"
            "link:\n  market_endpoint: 127.0.0.1:8765\n", encoding="utf-8")
        native = load_profile_values([str(native_profile)])
        assert invariants(native, 1371.43, 0.0344, 0.07455, 2.0, 0.07, 10.0) == [], \
            invariants(native, 1371.43, 0.0344, 0.07455, 2.0, 0.07, 10.0)
        (root / "config" / "seats" / "up.yaml").write_text(
            "ceiling: 77.4\nprofile: profiles/up_native.yaml\n", encoding="utf-8")
        native_risk = json.loads(json.dumps(base))
        native_risk["seats"]["up"]["share"] = 77.4 / 1371.43
        seats.write_text(json.dumps(native_risk), encoding="utf-8")
        native_args = dict(args, profile_path="profiles/up_native.yaml")
        probs, summary = usd_cap_checks(native, 12.0, 1371.43, 0.07, **native_args)
        assert probs == [], probs
        assert abs(summary["stop"] - 25.8) < 1e-9 and abs(summary["exposure"] - 77.4) < 1e-9, summary
        assert abs(summary["s"] - 0.5) < 1e-12 and abs(summary["e"] - 1.5) < 1e-12, summary
        stale_stop = dict(native)
        stale_stop[("engine", "kill_switch_loss_usd")] = "96"
        probs, _ = usd_cap_checks(stale_stop, 12.0, 1371.43, 0.07, **native_args)
        assert any("kill_switch_loss_usd 96.00" in p and "25.80" in p for p in probs), probs
        bad_mult = dict(native)
        bad_mult[("engine", "usd_cap_stop_mult")] = "0"
        probs, _ = usd_cap_checks(bad_mult, 12.0, 1371.43, 0.07, **native_args)
        assert any("usd_cap_stop_mult" in p for p in probs), probs
        seats.write_text(json.dumps(base), encoding="utf-8")
        (root / "config" / "seats" / "up.yaml").write_text(
            "ceiling: 398.4\nprofile: profiles/up_v2_c1.yaml\n", encoding="utf-8")
    # engine-decouple Phase A conflict lint: the legal tracked profiles have zero errors/warnings; a silent override, an
    # ignored inventory cap and a deprecated key each name themselves. (nes_v2 is the R6 package and may be untracked.)
    for legal in ("profiles/up_v2_c1.yaml", "profiles/up_v2_c2.yaml", "profiles/up_v2_c2_tick00001.yaml",
                  "profiles/nes_v1.yaml"):
        if (ROOT / legal).is_file():
            values = load_profile_values([legal])
            result = lc.profile_conflicts(values, legal)
            assert not result["errors"] and not result["warnings"], (legal, result)
    conflict = load_profile_values(["profiles/up_v2_c1.yaml"])
    conflict[("engine", "base_spread_ticks")] = "3"
    result = lc.profile_conflicts(conflict, "<conflict>")
    assert any("two units" in e for e in result["errors"]), result
    conflict = load_profile_values(["profiles/up_v2_c1.yaml"])
    conflict[("engine", "inventory_limit")] = "190000000"
    result = lc.profile_conflicts(conflict, "<conflict>")
    assert any("ignored under usd_cap_k" in e for e in result["errors"]), result
    conflict = load_profile_values(["profiles/up_v2_c1.yaml"])
    conflict[("engine", "inventory_shift_ticks")] = "5"
    result = lc.profile_conflicts(conflict, "<conflict>")
    assert any("deprecated" in e for e in result["errors"]), result
    # A derived money parameter with no formula is how a dollar figure outlives the derivation that sized it.
    specs = {"engine.x": {"quadrant": "boundary", "kind": "derived", "authority": "OWNER_ONLY", "unit": "usd",
                          "evidence_ref": "a row", "okx_status": "cold", "reopen_conditions": "a row"}}
    assert any("derived_from" in problem for problem in schema_problems(specs)), schema_problems(specs)
    # Stop-sum audit: warning by default, exclusion names retired rows, --stop-sum-block can fail.
    stop_line, stop_problems = stop_sum_check({"a": 100.0, "b": 50.0}, 0.07, 2000.0)
    assert "stops=150.00 beta_E=140.00 excess=+10.00 status=WARN included=a,b excluded=none" in stop_line, stop_line
    assert stop_problems == [], stop_problems
    stop_line, stop_problems = stop_sum_check({"a": 100.0, "b": 50.0}, 0.07, 2000.0, exclude=("b",))
    assert "stops=100.00 beta_E=140.00 excess=-40.00 status=OK included=a excluded=b" in stop_line, stop_line
    assert stop_problems == [], stop_problems
    _line, stop_problems = stop_sum_check({"a": 100.0, "b": 50.0}, 0.07, 2000.0, block=True)
    assert any("stop-sum: sum of stops 150.00 > beta_eq*E = 140.00 by 10.00" in p for p in stop_problems), stop_problems
    # The 2027-01-03 policy block: thresholds come from config/account_policy.yaml, not literals.
    with tempfile.NamedTemporaryFile("w", suffix=".yaml", delete=False) as fh:
        fh.write("max_total_ceiling_usd: 4967.07\nmax_exposure_to_equity: 2.5\n"
                 "single_seat_stop_to_equity: 0.20\ncombined_stop_to_equity: 0.25\n")
        policy_limits_path = Path(fh.name)
    limits = policy_limits(policy_limits_path)
    assert limits == {"max_exposure_to_equity": 2.5, "single_seat_stop_to_equity": 0.2,
                      "combined_stop_to_equity": 0.25}, limits
    legacy = policy_limits(Path("/nonexistent/account_policy.yaml"))
    assert legacy == {"max_exposure_to_equity": 1.0, "single_seat_stop_to_equity": 0.15,
                      "combined_stop_to_equity": 0.15}, legacy
    # `--seats-profiles`: the sweep that catches a stale peak_contracts (the 2026-12-30 UP 288-vs-291 gap). A synthetic
    # manifest+profile+seats_risk tree: good passes, a peak 5 ct below the Chain-1 ladder is named with the seat.
    with tempfile.TemporaryDirectory() as sweep_tmp:
        sroot = Path(sweep_tmp)
        (sroot / "config" / "seats").mkdir(parents=True)
        (sroot / "profiles").mkdir()
        (sroot / "config" / "seats" / "x.yaml").write_text(
            "instrument: X-USDT-SWAP\nprofile: profiles/x.yaml\nceiling: 7.20\nfloor: 50000\n"
            "ports:\n  market: 8795\n  order: 8796\ncontract_size: 10\ntick_size: 0.00001\nlot_size: 1\n"
            "window:\n  start: \"00:01\"\n  stop: \"24:00\"\nbar: self-test\n")
        (sroot / "profiles" / "x.yaml").write_text(
            "link:\n  market_endpoint: 127.0.0.1:8795\n  venue_endpoint: 127.0.0.1:8796\n  venue_max_notional: 50\n"
            "engine:\n  symbol: X-USDT-SWAP\n  strategy: active_l2\n  target_notional_usd: 0.40\n"
            "  usd_cap_k: 12\n  usd_cap_stop_mult: 0.5\n  usd_cap_exposure_mult: 1.5\n"
            "  kill_switch_loss_usd: 2.40\n  max_exposure_usd: 7.20\n  extra_layers: 1\n"
            "  inventory_limit: 500000000\n  base_spread_ticks: 3\n"
            "schedule:\n  boundary: \"00:00-00:01 standby 0 0 3 0\"\n  day: \"00:01-24:00 active 100000000 500000000 3 10\"\n")
        (sroot / "config" / "account_policy.yaml").write_text(
            "max_total_ceiling_usd: 2956.14\nmax_exposure_to_equity: 1.5\nmax_ceiling_to_equity: 1.5\n"
            "single_seat_stop_to_equity: 0.20\ncombined_stop_to_equity: 0.25\n")
        risk = {"equity_usd": 1970.76, "total_share": 0.0036534,
                "seats": {"x": {"ct_val": 10.0, "mark": 0.0128, "peak_contracts": 43.0, "share": 0.0036534,
                                "window": {"start": "00:01", "stop": "24:00"}, "note": "fixture"}}}
        risk_path = sroot / "config" / "seats_risk.json"
        risk_path.write_text(json.dumps(risk))
        good_problems, good_lines, good_counts = seats_profiles_sweep(
            risk_path, seats_dir=sroot / "config" / "seats", root=sroot)
        assert not good_problems and good_counts == {"seats": 1, "checked": 1, "skipped": []}, (good_problems, good_counts)
        assert any("K=12 N0=0.40 L_max=4.80" in line for line in good_lines), good_lines
        assert any("basis=0.25" in line for line in good_lines), good_lines
        risk["seats"]["x"]["peak_contracts"] = 38.0
        risk_path.write_text(json.dumps(risk))
        stale_problems, _stale_lines, _stale_counts = seats_profiles_sweep(
            risk_path, seats_dir=sroot / "config" / "seats", root=sroot)
        assert any("x: usd-cap:" in problem and "peak_contracts 38 is below the Chain 1 peak 43" in problem
                   for problem in stale_problems), stale_problems
        # `--seats-profiles` wall↔clip at the row's mark (opening clip only): the synthetic clip is 3 ct = $0.384 at
        # mark 0.0128 (headroom 0.5*P*ctVal = $0.064). A wall of $0.20 refuses the clip; a wall of $0.40 covers the
        # clip only without headroom; a $50 wall is clean.
        risk["seats"]["x"]["peak_contracts"] = 43.0
        risk_path.write_text(json.dumps(risk))
        xprofile = sroot / "profiles" / "x.yaml"
        xgood = xprofile.read_text()
        xprofile.write_text(xgood.replace("  venue_max_notional: 50\n", "  venue_max_notional: 0.20\n"))
        low_wall, _lw, _lc = seats_profiles_sweep(risk_path, seats_dir=sroot / "config" / "seats", root=sroot)
        assert any("x: usd-cap: adapter wall" in p and "link.venue_max_notional 0.20" in p and "at mark 0.0128" in p
                   for p in low_wall), low_wall
        xprofile.write_text(xgood.replace("  venue_max_notional: 50\n", "  venue_max_notional: 0.40\n"))
        head_wall, _hw, _hc = seats_profiles_sweep(risk_path, seats_dir=sroot / "config" / "seats", root=sroot)
        assert any("x: usd-cap: adapter wall" in p and "without rounding headroom" in p
                   for p in head_wall), head_wall
        xprofile.write_text(xgood)
        clean_wall, _cw, _cc = seats_profiles_sweep(risk_path, seats_dir=sroot / "config" / "seats", root=sroot)
        assert not clean_wall, clean_wall
    print("check_params self-test OK (the clean profile passes, six mutations each name their invariant, the target-notional "
          "clip, the USD-ized cap declaration and the ceiling/share chain are pinned, a derived dollar without a "
          "formula is refused, the conflict lint passes the legal profiles and names a silent override, an ignored "
          "inventory cap and a deprecated key, and the seat-profile sweep passes a clean tree, names a stale peak and "
          "enforces the opening-clip adapter wall at the row's mark with rounding headroom; reduce-only closes are exempt "
          "by construction; and the stop-sum audit warns, excludes and blocks as named)")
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
    parser.add_argument("--beta", type=float, default=None,
                        help="the equity fraction a session may lose; default reads account_policy single_seat_stop_to_equity (2027-01-03: 20%%; fallback 15%%)")
    parser.add_argument("--ct-val", type=float, default=10.0, help="coins per contract, the venue's ctVal")
    parser.add_argument("--coverage", action="store_true", help="print the keys the registry has not classified")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--seats", nargs="?", const=str(SEATS_RISK), default=None, metavar="JSON",
                        help="check the multi-seat ceiling (config/seats_risk.json by default): each seat's ladder peak "
                             "fits its share x the equity, the share is the manifest ceiling over the equity and the "
                             "manifest ceiling equals the profile's max_exposure_usd, and the account's max concurrent "
                             "peak over the seats' UTC windows (config/seats/<name>.yaml) fits account_policy "
                             "max_exposure_to_equity, with the margin to top up when short")
    parser.add_argument("--usd-cap-k", type=float, default=0.0, metavar="K",
                        help="validate the Chain 1 linked declaration: L_max,USD = K*N0 (N0 = engine.target_notional_usd), "
                             "kill_switch_loss_usd = s*L_max, max_exposure_usd = e*L_max (s/e from engine.usd_cap_stop_mult/usd_cap_exposure_mult, defaults 1.860465/7.720930); needs "
                             "--profile and --equity; with --seats also holds the manifest ceiling, the seats_risk.json "
                             "share and the account policy's exposure/stop thresholds to the same numbers")
    parser.add_argument("--stop-sum-exclude", default="",
                        help="comma list of seat names excluded from the --seats-profiles stop-sum audit (e.g. dna,nes)")
    parser.add_argument("--stop-sum-block", action="store_true",
                        help="turn a sum(stops) > stop-sum-beta*E excess into a check_params problem (default: warning only)")
    parser.add_argument("--stop-sum-beta", type=float, default=None,
                        help="basis of the stop-sum audit; default reads account_policy combined_stop_to_equity (2027-01-03: 25%%; fallback 15%%)")
    parser.add_argument("--seats-profiles", nargs="?", const=str(SEATS_RISK), default=None, metavar="JSON",
                        help="sweep every config/seats/<name>.yaml profile through the Chain-1 derivation (same checks "
                             "as --profile <p> --usd-cap-k <K> --seats: share, ceiling, ladder peak at the row's mark, "
                             "exposure/stop thresholds, equity floor) so a fill cannot leave seats_risk.json's peak stale; seats with "
                             "no engine.usd_cap_k are skipped by name")
    parser.add_argument("--flags-table", action="store_true",
                        help="print the schema as a markdown table the page carries")
    parser.add_argument("--check-document", metavar="PAGE",
                        help="refuse a page whose generated table has drifted from the schema")
    parser.add_argument("--schema", action="store_true",
                        help="prove config/params_schema.yaml against the C++ defaults and parse branches, the registry and "
                             "the runtime reader")
    parser.add_argument("--conflicts", action="store_true",
                        help="engine-decouple conflict lint over --profile YAML: one distance/ruler, inert USD-cap "
                             "placeholders, cold reduce_only_exit, deprecated keys and overlapping guards; exits 1 on "
                             "errors or warnings (the legal profiles have none; annotations are informational)")
    args = parser.parse_args(argv)
    limits = policy_limits()
    beta = args.beta if args.beta is not None else limits["single_seat_stop_to_equity"]
    stop_sum_beta = args.stop_sum_beta if args.stop_sum_beta is not None else limits["combined_stop_to_equity"]
    if args.conflicts:
        if not args.profile:
            parser.error("--conflicts needs --profile YAML")
        total_errors = total_warnings = total_annotations = 0
        for path in args.profile:
            values = load_profile_values([path])
            result = lc.profile_conflicts(values, path)
            for message in result["errors"]:
                print(f"CONFLICT error: {message}")
            for message in result["warnings"]:
                print(f"CONFLICT warning: {message}")
            for message in result["annotations"]:
                print(f"CONFLICT annotation: {message}")
            total_errors += len(result["errors"])
            total_warnings += len(result["warnings"])
            total_annotations += len(result["annotations"])
        print(f"[CONFLICTS] profiles={len(args.profile)} errors={total_errors} warnings={total_warnings} "
              f"annotations={total_annotations}")
        return 1 if (total_errors or total_warnings) else 0
    if args.seats_profiles:
        stop_sum_exclude = [name.strip() for name in args.stop_sum_exclude.split(",") if name.strip()]
        sweep_problems, sweep_lines, sweep_counts = seats_profiles_sweep(
            args.seats_profiles, stop_sum_exclude=stop_sum_exclude, stop_sum_block=args.stop_sum_block,
            beta=beta, stop_sum_beta=stop_sum_beta)
        for line in sweep_lines:
            print(line)
        for problem in sweep_problems:
            print(f"check_params: {problem}", file=sys.stderr)
        skipped = f" skipped_no_usd_cap={','.join(sweep_counts['skipped'])}" if sweep_counts["skipped"] else ""
        print(f"[SEATS-PROFILES] seats={sweep_counts['seats']} checked={sweep_counts['checked']}{skipped} "
              f"problems={len(sweep_problems)}")
        return 1 if sweep_problems else 0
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
        exposure_ratio = limits["max_exposure_to_equity"]
        exposure_limit = exposure_ratio * timeline["equity"]
        print(f"seats: max concurrent peak {peak_usd:.2f} USD ({peak_usd / timeline['equity']:.3f}x of the "
              f"{timeline['equity']:.2f} equity) at {_clock_text(first)}-{_clock_text(last)} "
              f"({', '.join(names) or 'none'}); policy exposure limit {exposure_ratio:g}x = {exposure_limit:.2f} USD")
        if peak_usd > exposure_limit + 1e-9:
            print(f"seats: margin needed: {peak_usd - exposure_limit:.2f} USD -- top up the equity to at least "
                  f"{peak_usd / exposure_ratio:.2f} USD (the {exposure_ratio:g}x exposure bound holds the max concurrent "
                  f"peak, not the sum of the shares)")
        else:
            print(f"seats: inside the {exposure_ratio:g}x exposure bound -- no top-up needed")
        seat_problems = seat_invariants(Path(args.seats), max_exposure_ratio=exposure_ratio)
        for problem in seat_problems:
            print(f"seats: {problem}")
        print(f"[SEATS] {len(seat_problems)} problem(s) in {args.seats}")
        # The declaration chain (manifest ceiling == profile max_exposure_usd == share x equity) is an audit here, not a
        # failure: the tree carries one pre-existing gap (DNA's seats_risk row is the pre-2026-12-09 19/98 cell while its
        # manifest is the 1.5x 332.52 cell). --usd-cap-k turns the same check into a problem for its own seat.
        for note in seat_audit(Path(args.seats)):
            print(f"seats: audit: {note}")
        extra = []
        chain_summary = None
        chain_problems = []
        if args.profile:
            values = load_profile_values(args.profile)
            extra += invariants(values, args.equity, args.price, args.sigma, args.k, beta, args.ct_val)
            profile_k = number(values, ("engine", "usd_cap_k"))
            k = args.usd_cap_k if args.usd_cap_k != 0.0 else profile_k
            if args.usd_cap_k != 0.0 and profile_k > 0.0 and abs(args.usd_cap_k - profile_k) > 1e-9:
                extra.append(f"usd-cap: --usd-cap-k {args.usd_cap_k:g} and profile engine.usd_cap_k {profile_k:g} "
                             f"disagree")
            if args.usd_cap_k < 0.0:
                extra.append("usd-cap: --usd-cap-k must be > 0 (K is a positive multiplier on N0)")
            elif k > 0.0:
                seats_equity = 0.0
                try:
                    seats_equity = float(json.loads(Path(args.seats).read_text())["equity_usd"])
                except (OSError, KeyError, ValueError, json.JSONDecodeError):
                    seats_equity = 0.0
                cap_equity = args.equity if args.equity > 0.0 else seats_equity
                chain_problems, chain_summary = usd_cap_checks(
                    values, k, cap_equity, beta, seats_path=Path(args.seats),
                    profile_path=args.profile[-1])
                extra += chain_problems
        elif args.usd_cap_k != 0.0:
            extra.append("usd-cap: --usd-cap-k needs --profile (the declaration to validate)")
        for problem in extra:
            print(f"check_params: {problem}", file=sys.stderr)
        if chain_summary is not None:
            print(f"{usd_cap_line(chain_summary)} ({len(chain_problems)} problem(s))")
        return 1 if seat_problems or extra else 0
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
    chain_summary = None
    chain_problems = []
    if args.profile:
        values = load_profile_values(args.profile)
        problems += invariants(values, args.equity, args.price, args.sigma, args.k, beta, args.ct_val)
        profile_k = number(values, ("engine", "usd_cap_k"))
        k = args.usd_cap_k if args.usd_cap_k != 0.0 else profile_k
        if args.usd_cap_k != 0.0 and profile_k > 0.0 and abs(args.usd_cap_k - profile_k) > 1e-9:
            problems.append(f"usd-cap: --usd-cap-k {args.usd_cap_k:g} and profile engine.usd_cap_k {profile_k:g} "
                            f"disagree")
        if args.usd_cap_k < 0.0:
            problems.append("usd-cap: --usd-cap-k must be > 0 (K is a positive multiplier on N0)")
        elif k > 0.0:
            chain_problems, chain_summary = usd_cap_checks(values, k, args.equity, beta)
            problems += chain_problems
    elif args.usd_cap_k != 0.0:
        problems.append("usd-cap: --usd-cap-k needs --profile (the declaration to validate)")
    for problem in problems:
        print(f"check_params: {problem}", file=sys.stderr)
    if chain_summary is not None:
        print(f"{usd_cap_line(chain_summary)} ({len(chain_problems)} problem(s))")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
