#!/usr/bin/env python3
"""Verify that the numbers a document quotes are still what the code produces.

A document that quotes replay output is a claim about the code, and this project's claims are its
product. Hand-copied numbers drift: one already did, a "thirty times per fill" that a re-measurement
turned into ten. The comparison tables are therefore emitted by `tools/sweep/compare_runs.sh --markdown`,
which wraps them in a comment block carrying the exact command and the values it produced:

    <!-- toyquant:check
    run: l2_replay data/... 0 active_l2 1 conservative --fast-validation
    then: submitted_orders=406 trade_reports=1 captured_edge_per_unit_ticks=2.5
    -->

`--render` is the block's only writer: it runs each `run:` and rewrites that block's `then:` from what the run prints
now, leaving a block alone (and naming it) when the run cannot produce a field the `then:` names. A hand edit is what
`--check` exists to catch.

This runs each `run:` and fails when any `then:` value has moved. Only marked blocks are checked, so
historical prose is left alone and a table is checked exactly when someone decided it should be.

A block may also name the binary it runs, which is how a benchmark that is not the main binary is checked
at all:

    <!-- toyquant:check
    binary: ring_bench
    run: 200000 1
    then: messages=200000 checksum=15483742669132917760
    -->

The name is resolved relative to the binary the gate passes in, so it follows `--binary` and the preset
that binary came from. A block whose command exits non-zero fails, because a binary that crashed printed
none of the values the block is about.

A block may also name a `tool:` instead of a `run:`, which is how a number a Python tool derives is checked
rather than trusted:

    <!-- toyquant:check
    tool: python3 tools/study/pnl_interval.py --window btc-months
    then: n=5 mean=-1.87368 includes_zero=0
    -->

The line is executed with this interpreter, and the binary the gate passed in is appended to it as
`--binary <path>`, so a tool that replays windows follows the preset like a `run:` does. The interpreter and
the script's path are checked before the run, because a tool whose name moved should say so rather than
report a missing field.

A block that reads data files may name them, and then it is cached by their identity:

    <!-- toyquant:check
    tool: python3 tools/study/window_sigma.py --days ... --cap-usd 40
    inputs: data/v2/crypto/NES-USDT-SWAP/okx_trades_*.csv
    then: [SIGMA] days=27 ...
    -->

`inputs:` takes comma-separated globs. The first run executes the command and stores the fields it
printed under a key built from the command, the size and mtime of every matched input and of every
file the command names; a later run whose key is unchanged reuses those fields and prints `cached`
rather than spending the minutes again. Measured 2026-12-01: the B2 sigma block reads 654 MB of
trades and cost about two minutes on every `docs` and `fast` run, for a number that moves only when a
tape or the tool does -- and a changed input changes the key, so the cache cannot hide a drift.

Usage:
    python3 tools/gate/check_docs.py docs/PERFORMANCE_HISTORY.md [more.md ...]
"""

import argparse
import glob
import hashlib
import json
import re
import shlex
import subprocess
import sys
from pathlib import Path

# Cut 4: a block's `inputs:` pattern is written against the checkout (`data/v2/...`), because that is
# how the document writes it, but the tape it matches is read from the resolved input root. The cache
# key has to follow the same root or a moved `data/` turns every block into a miss.
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
import roots  # noqa: E402

MARKER = "<!-- toyquant:check"
END = "-->"
FIELD_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)=([^\s]+)")


def check_blocks(text):
    """Yields (line_number, [(command, {field: value}), ...]) for every marked block.

    Parsed line by line rather than with one regex over the whole file: the block spans lines, the
    obvious pattern was not matching what it looked like it should, and a marker line is easier to
    read than a pattern that has to be debugged.
    """
    lines = text.splitlines()
    index = 0
    while index < len(lines):
        if lines[index].strip() != MARKER:
            index += 1
            continue
        body = []
        cursor = index + 1
        while cursor < len(lines) and lines[cursor].strip() != END:
            body.append(lines[cursor])
            cursor += 1
        yield index + 1, parse_block(body), body
        index = cursor + 1


def parse_block(body):
    """(kind, command, {field: value}, binary, inputs) in the order the block lists them.

    `binary:` is sticky for the runs that follow it, because a block describes one thing: a benchmark
    named once at the top rather than repeated on every line of it.

    `kind` is "run" for the binary and "tool" for a `tool:` line, which is executed by this interpreter
    instead. It is carried in the tuple rather than inferred later because the two are launched differently
    and a block is allowed to hold both.
    """
    runs = []
    command = None
    binary = None
    inputs = ()
    kind = "run"
    for raw_line in body:
        line = raw_line.strip()
        if line.startswith("binary:"):
            binary = line[len("binary:") :].strip()
        elif line.startswith("inputs:"):
            inputs = tuple(part.strip() for part in line[len("inputs:") :].split(",") if part.strip())
        elif line.startswith("tool:"):
            if command is not None:
                runs.append((kind, command, {}, binary, inputs))
            kind = "tool"
            command = line[len("tool:") :].strip()
        elif line.startswith("run:"):
            if command is not None:
                runs.append((kind, command, {}, binary, inputs))
            kind = "run"
            command = line[len("run:") :].strip()
        elif line.startswith("then:") and command is not None:
            runs.append((kind, command, dict_of(line[len("then:") :]), binary, inputs))
            command = None
    if command is not None:
        runs.append((kind, command, {}, binary, inputs))
    return runs


def dict_of(text):
    """First occurrence wins, matching how compare_runs.sh reads a line."""
    values = {}
    for field, value in FIELD_RE.findall(text):
        values.setdefault(field, value)
    return values



ROOT = Path(__file__).resolve().parents[2]
CACHE_PATH = roots.out("gate", "check_docs-cache.json")


def _mapped(token):
    """A block keeps its checkout-relative spelling; the run resolves a `data/` or `out/` token onto the root that owns it.

    The `inputs:` glob is mapped already, but the command's own arguments were not: a block whose line reads
    `close_cost.py --depth data/v2/...` found no such path once the root moved (measured 2026-12-01, the relocation's
    ten mismatches). The build tree is the exception and stays literal -- `out/build/...` is the binary the gate itself
    runs, and `TQ_OUT_DIR` deliberately does not carry it.
    """
    if token.startswith("out/build/"):
        return token
    for prefix, root in (("data/", roots.data_dir()), ("out/", roots.out_dir())):
        if token.startswith(prefix):
            return str(root / token[len(prefix):])
    return token


def _input_path(pattern):
    """`data/...` and `out/...` name the two generated roots; any other pattern is relative to the checkout."""
    for prefix, root in (("data/", roots.data_dir()), ("out/", roots.out_dir())):
        if pattern.startswith(prefix):
            return root / pattern[len(prefix):]
    return ROOT / pattern


def cache_key(argv, inputs):
    """A key over the command, every file it names, and every input the block lists.

    Size and mtime rather than a content hash: the inputs here are 654 MB of trade tapes, and hashing them would cost
    the minutes this cache exists to save. A tape is re-fetched by writing a new file, so its mtime moves; a tool that
    changed moves too, because the script is one of the files the command names.
    """
    parts = [argv[0], *argv[1:]]
    for token in argv:
        path = Path(token)
        if path.is_file():
            stat = path.stat()
            parts.append(f"{path}:{stat.st_size}:{stat.st_mtime_ns}")
    for pattern in inputs:
        matched = sorted(glob.glob(str(_input_path(pattern))))
        if not matched:
            return None
        for name in matched:
            stat = Path(name).stat()
            parts.append(f"{name}:{stat.st_size}:{stat.st_mtime_ns}")
    return hashlib.sha256("|".join(parts).encode()).hexdigest()


def load_cache():
    try:
        return json.loads(CACHE_PATH.read_text())
    except (OSError, ValueError):
        return {}


def save_cache(cache):
    CACHE_PATH.parent.mkdir(parents=True, exist_ok=True)
    CACHE_PATH.write_text(json.dumps(cache, indent=0, sort_keys=True) + "\n")


def expand(documents):
    """A directory argument becomes every markdown file under it, for the reason `lint_prose.py` gives: a glob that is
    exactly two levels deep stops covering the tree the first time a section is split into its own subdirectory."""
    expanded = []
    for path in documents:
        expanded.extend(sorted(path.rglob("*.md")) if path.is_dir() else [path])
    return expanded


def observe_run(kind, command, binary, main_binary):
    """One block's run, as the field dict the check compares; None when it cannot run.

    The same launch the check makes, without the cache: a render has to read what the tree prints *now*, and a cached
    reading is exactly what a stale `then:` already carries.
    """
    if kind == "tool":
        argv = [_mapped(token) for token in shlex.split(command)]
        if argv and argv[0] in ("python3", "python"):
            argv = argv[1:]
        if not argv or not Path(argv[0]).exists():
            return None
        argv = [sys.executable] + argv
        if "--binary" not in argv:
            argv += ["--binary", str(main_binary)]
        completed = subprocess.run(argv, capture_output=True, text=True)
    else:
        executable = main_binary if binary is None else main_binary.parent / binary
        if not executable.exists():
            return None
        completed = subprocess.run([str(executable)] + [_mapped(token) for token in shlex.split(command)],
                                   capture_output=True, text=True)
    if completed.returncode != 0:
        return None
    return dict_of(completed.stdout + completed.stderr)


def render(documents, main_binary):
    """Rewrite each block's `then:` from what its run prints now; a block that cannot run is left and named.

    A hand edit is what the check exists to catch, so this is the only writer: it never invents a field the `then:`
    does not name, and a run that produced no value for a named field leaves the block alone rather than blanking it.
    """
    changed = 0
    refused = 0
    for document in documents:
        lines = document.read_text().splitlines()
        for marker_line, runs, body in check_blocks("\n".join(lines)):
            pairs = []
            for kind, command, expected, binary, _inputs in runs:
                if not expected:
                    continue
                observed = observe_run(kind, command, binary, main_binary)
                if observed is None:
                    print(f"render: {document}:{marker_line}: {command} did not run; block left alone", file=sys.stderr)
                    refused += 1
                    pairs = []
                    break
                missing = [field for field in expected if field not in observed]
                if missing:
                    print(f"render: {document}:{marker_line}: the run printed no {', '.join(missing)}; block left alone",
                          file=sys.stderr)
                    refused += 1
                    pairs = []
                    break
                pairs.append((expected, observed))
            if not pairs:
                continue
            then_positions = [index for index, line in enumerate(body) if line.strip().startswith("then:")]
            if len(then_positions) != len(pairs):
                print(f"render: {document}:{marker_line}: {len(then_positions)} then: line(s) for {len(pairs)} run(s)",
                      file=sys.stderr)
                refused += 1
                continue
            for (expected, observed), body_index in zip(pairs, then_positions):
                value = " ".join(f"{field}={observed[field]}" for field in expected)
                original = body[body_index]
                indent = original[: len(original) - len(original.lstrip())]
                rewritten = f"{indent}then: {value}"
                absolute = marker_line + body_index  # the marker is lines[marker_line-1]; the body starts after it
                if lines[absolute] != rewritten:
                    lines[absolute] = rewritten
                    changed += 1
        document.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"render: {changed} then: line(s) rewritten, {refused} block(s) left alone")
    return 1 if refused else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("documents", type=Path, nargs="+",
                        help="documents, or directories of them, which are walked for *.md")
    parser.add_argument("--binary", default="out/build/linux-debug/toy_quant")
    parser.add_argument("--render", action="store_true",
                        help="rewrite every block's then: from what its run prints now, the only writer of a block")
    args = parser.parse_args()
    args.documents = expand(args.documents)
    if args.render:
        return render(args.documents, Path(args.binary))

    checked = 0
    cache_hits = 0
    cache = load_cache()
    cache_dirty = False
    failures = []
    main_binary = Path(args.binary)
    for document in args.documents:
        text = document.read_text()
        for line_number, runs, _body in check_blocks(text):
            for kind, command, expected, binary, inputs in runs:
                checked += 1
                observed = None
                if kind == "tool":
                    argv = [_mapped(token) for token in shlex.split(command)]
                    # A tool line is written as `python3 tools/x.py ...`; the interpreter is this one and the
                    # binary the gate passed in follows as a flag, so a tool that replays windows follows the
                    # preset the way a `run:` does rather than replaying with a path written into a document.
                    if argv and argv[0] in ("python3", "python"):
                        argv = argv[1:]
                    if not argv or not Path(argv[0]).exists():
                        failures.append(
                            f"{document}:{line_number}: {argv[0] if argv else command} does not exist, so "
                            f"the block cannot be run"
                        )
                        continue
                    argv = [sys.executable] + argv
                    if "--binary" not in argv:
                        argv += ["--binary", str(main_binary)]
                    key = cache_key(argv[1:], inputs) if inputs else None
                    if key and key in cache:
                        observed = cache[key]
                        cache_hits += 1
                        label = " ".join(argv[1:]) + " (cached)"
                    else:
                        completed = subprocess.run(argv, capture_output=True, text=True)
                        label = " ".join(argv[1:])
                        if completed.returncode != 0:
                            failures.append(
                                f"{document}:{line_number}: {label} exited "
                                f"{completed.returncode}: {completed.stderr.strip()[:200]}"
                            )
                            continue
                        observed = dict_of(completed.stdout + completed.stderr)
                        if key:
                            cache[key] = observed
                            cache_dirty = True
                else:
                    # A block that names a binary gets the one beside the binary the gate passed in, so the
                    # benchmark follows the preset the run is checking rather than a path written into a doc.
                    executable = main_binary if binary is None else main_binary.parent / binary
                    if not executable.exists():
                        failures.append(
                            f"{document}:{line_number}: {executable} is not built, so the block cannot be run"
                        )
                        continue
                    completed = subprocess.run(
                        [str(executable)] + [_mapped(token) for token in shlex.split(command)],
                        capture_output=True, text=True
                    )
                    label = f"{executable} {command}"
                    if completed.returncode != 0:
                        failures.append(
                            f"{document}:{line_number}: {label} exited "
                            f"{completed.returncode}: {completed.stderr.strip()[:200]}"
                        )
                        continue
                    observed = dict_of(completed.stdout + completed.stderr)
                for field, want in expected.items():
                    have = observed.get(field)
                    if have != want:
                        failures.append(
                            f"{document}:{line_number}: {field} is {have!r}, "
                            f"the document says {want!r}"
                        )

    if cache_dirty:
        save_cache(cache)
    for failure in failures:
        print(f"FAIL {failure}")
    print(
        f"checked {checked} recorded run(s) in {len(args.documents)} document(s), "
        f"{cache_hits} cached, {len(failures)} mismatch(es)"
    )
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
