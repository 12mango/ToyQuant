#!/usr/bin/env python3
"""Check the claims the documents make about the code, in prose.

`tools/gate/check_docs.py` verifies the numbers in marked blocks. Prose is not in a block, so nothing checked
it, and a paragraph still described "three queue interpretations" a day after the fourth was added. The
claims worth checking mechanically are the ones with a single source of truth in the code:

  * every `--flag` a document mentions exists in one of the binaries' parsers, and every flag the main
    binary accepts is documented;
  * every queue model is mentioned, and no document names a model that does not exist;
  * every path under `tools/` a document refers to exists;
  * every file under `tools/` is named in `docs/TOOLS.md`, the page a reader with a filename looks it up in;
  * every `.svg` include sits inside a `<figure>`, because a bare one is not a Markdown block;
  * a `--name=value` flag is not written with a space in a command, which the parser refuses;
  * the tree's file and line counts, the size table's entries and the test-binary count are counted again
    here rather than trusted.

What it does not check is the other half of a counted claim: a figure that describes a past run, a timing,
or a ratio between two numbers that were never measured against each other. The list above is the part with
a single source of truth that a program can read.

Usage:
    python3 tools/gate/lint_prose.py docs                     # every document under a directory
    python3 tools/gate/lint_prose.py docs/PERFORMANCE.md ...   # or the documents named
"""

import argparse
import re
import sys
from pathlib import Path

FLAG_LITERAL = re.compile(r'"(--[\w-]+)=?"')
# The live keys' flag strings are declared in the schema and generated into the build, so the parser
# source no longer carries them; the declaration is the file this lint reads.
PARAM_FLAG = re.compile(r'^\s+flag:\s+"(--[\w-]+)"', re.MULTILINE)
MODEL_ENUM = re.compile(r"enum class QueueModel[^}]*\{(?P<body>[^}]*)\}", re.DOTALL)
MODEL_NAME_CASE = re.compile(r'case QueueModel::\w+:\s*\n\s*return "(\w+)"')
DOCUMENTED_FLAG = re.compile(r"`(--[\w-]+)")
# A tool path may now name a subdirectory -- `tools/legacy/udp_sender.py` -- so `/` is part of the
# character class. Without it a moved tool's path silently stopped being checked, which is the one
# failure this line exists to prevent.
TOOL_PATH = re.compile(r"\b(tools/[\w/]+\.(?:sh|py))\b")
SOURCE_FILE = re.compile(r"\.(?:h|cpp)$")
# A tool is a script someone runs, not every file in the directory: `lib.sh` is sourced and still has to be named,
# a `__pycache__` entry is not a tool at all.
TOOL_FILE = re.compile(r"\.(?:sh|py|c)$")
# An SVG include on its own is not a Markdown block, so the wrapper is part of the contract, not a style choice: see
# `svg_include_problems`.
SVG_INCLUDE = re.compile(r'--8<--\s+"[^"]+\.svg"')
# A bash fence is where a command a reader copies lives, and a prefix flag is the one the parser reads only as
# `--name=value`.
BASH_BLOCK = re.compile(r"```bash[ \t]*\n(.*?)```", re.DOTALL)
FLAG_TOKEN = re.compile(r"(--[\w-]+)")
# The tree's size as the documents state it, and the two shorter ways the same claim is made. Each pattern
# is required to match: a checker that goes quiet because a sentence was reworded is worse than no checker,
# because it is still believed.
SIZE_BREAKDOWN = re.compile(r"(\d[\d,]*) files, ([\d,]+) lines: (.+)")
BREAKDOWN_ENTRY = re.compile(r"`([\w/]+)` ([\d,]+)")
SOURCE_LINE_CLAIM = re.compile(r"is ([\d,]+) lines of source")
TEST_BINARY_CLAIM = re.compile(r"(\d+) (?:unit-)?test binaries")
TEST_TARGET = re.compile(r"^\s*add_toy_test\((\w+)\)", re.MULTILINE)
# A Mermaid block renders in the browser and nowhere the gate can look, so a typo in the diagram type is a blank
# box on the published site and a green build. These are the types Mermaid 11 draws, and only the first word of
# the block is read: that is where the type lives, and it is the part a hand edit gets wrong. `%%` lines are
# Mermaid's own comments and carry no type.
MERMAID_BLOCK = re.compile(r"```mermaid[ \t]*\n(.*?)```", re.DOTALL)
RAW_DETAILS = re.compile(r"^\s*<details\b", re.MULTILINE)
# The three pages a reader arrives at: the site's home, the guide's index, and the quickstart. Legacy L1 commands on
# these pages have to be folded -- the rule and its reason are in the check below.
FRONT_DOOR_PAGES = {"index.md", "USER_GUIDE.md", "01-getting-started.md"}
FOLD_OPEN = re.compile(r"^\s*/// details\b")
FOLD_CLOSE = re.compile(r"^\s*///\s*$")
LEGACY_COMMAND = re.compile(r"\btoy_quant (?:csv|udp|replay)\b")
MERMAID_TYPES = {
    "flowchart", "graph", "sequencediagram", "classdiagram", "statediagram", "statediagram-v2", "erdiagram",
    "journey", "gantt", "pie", "quadrantchart", "xychart-beta", "requirementdiagram", "gitgraph", "mindmap",
    "timeline", "sankey-beta", "block-beta", "packet-beta", "architecture-beta", "c4context",
}


def usage_text(source):
    """The body of `print_usage`, which is the binary's own help.

    Empty when it cannot be found, and the caller reports that rather than skipping: a check that goes quiet
    when a function is renamed is still believed, which is worse than no check.
    """
    lines = source.splitlines()
    starts = [index for index, line in enumerate(lines) if line.startswith("void print_usage")]
    ends = [index for index, line in enumerate(lines) if line.startswith("bool parse_config")]
    if not starts or not ends:
        return ""
    return "\n".join(lines[starts[0]:ends[0]])


def counted_source(root):
    """Files and lines per directory, with `lines/legacy` counted on its own.

    Lines are newlines, which is what `wc -l` counts, because those are the numbers the documents already
    carry. A checker that disagreed with how the figure was measured would be a checker nobody trusts.
    """
    counts = {}
    for path in sorted(root.rglob("*")):
        if not path.is_file() or not SOURCE_FILE.search(path.name):
            continue
        parts = path.relative_to(root).parts
        if "legacy" in parts:
            key = "legacy"
        elif len(parts) == 1:
            # `src/main.cpp` has no directory of its own, and the size table used to leave it out while the
            # total counted it, which is why the table's entries did not add up to its own total.
            key = "main"
        else:
            key = parts[0]
        entry = counts.setdefault(key, [0, 0])
        entry[0] += 1
        entry[1] += path.read_text().count("\n")
    return counts


def tool_inventory_problems(root, page):
    """Every tool file against the page that is meant to name it.

    A reader who has a filename in a marked block and no entry in `docs/TOOLS.md` has to grep the tree, which is the
    search `docs/MAP.md`'s "find the tool behind a number" row sends them here to avoid. Only the path is required, not
    a description: what a tool prints changes with every measurement, that it exists does not, and a checker that read
    prose would be a checker nobody keeps green.
    """
    problems = []
    for path in sorted(root.rglob("*")):
        if not path.is_file() or not TOOL_FILE.search(path.name) or "__pycache__" in path.parts:
            continue
        if str(path) not in page:
            problems.append(f"{path} is in the tree and docs/TOOLS.md has no line for it")
    return problems


def svg_include_problems(path, text):
    """Every `.svg` include against the block wrapper that makes it render.

    Python-Markdown closes the paragraph after a line that starts with `<svg>`, so a bare include reaches the browser
    as `<p><svg></p>` followed by a paragraph per `<text>` element: the figure is in the source, the build is green,
    and the page has no figure. That is how `charge.svg` was rendered until it was wrapped. `<figure>` is block level,
    so it passes through whole, and this check is the only thing that can see the difference -- neither the prose
    lint's other rules nor `mkdocs build --strict` can.
    """
    lines = text.splitlines()
    problems = []
    for number, line in enumerate(lines, start=1):
        if not SVG_INCLUDE.search(line):
            continue
        before = next((lines[index].strip() for index in range(number - 2, -1, -1) if lines[index].strip()), "")
        after = next((lines[index].strip() for index in range(number, len(lines)) if lines[index].strip()), "")
        if before != "<figure>" or after != "</figure>":
            problems.append(f"{path}:{number}: an SVG include without a <figure> wrapper, so Markdown splits it")
    return problems


def spaced_prefix_flag_problems(path, text, declared):
    """A `--name=value` flag written with a space, in a command a reader would copy.

    The parser reads the prefix form only, so `--record-orders /tmp/x` is not a flag and not its argument: the run
    stops with "optional replay flags must be ...", which a reader meets as a wall rather than as an error. Only bash
    fences are read, and a comment line is skipped, because a document may name a flag in prose without a value.
    """
    problems = []
    for block in BASH_BLOCK.findall(text):
        for line in block.splitlines():
            if line.strip().startswith("#"):
                continue
            for flag in FLAG_TOKEN.findall(line):
                if flag + "=" in declared and re.search(re.escape(flag) + r"(?:\s|$)", line):
                    problems.append(f"{path}: `{flag}` is written with a space and the parser accepts only "
                                    f"`{flag}=`; the command fails as a reader copies it")
    return problems


def expand(documents):
    """A directory argument becomes every markdown file under it.

    The gate used to pass `docs/*.md docs/*/*.md`, which is exactly two levels deep. The day a section was split into a
    subdirectory of its own, the lint silently stopped reading those pages: "no problem" meant "not checked", and nine
    documented flags went missing at once while every tier stayed green. A directory cannot narrow that way, so the
    callers pass `docs` and this walks it.
    """
    expanded = []
    for path in documents:
        expanded.extend(sorted(path.rglob("*.md")) if path.is_dir() else [path])
    return expanded


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("documents", type=Path, nargs="+",
                        help="documents, or directories of them, which are walked for *.md")
    parser.add_argument("--config", type=Path, default=Path("src/app/app_config.cpp"),
                        help="the main binary's parser, whose flags the documents have to cover")
    parser.add_argument("--params", type=Path, default=Path("config/params_schema.yaml"),
                        help="the live parameters whose flags are generated into the build")
    # The benchmark driver has a parser of its own, and a documented `--timeline` failed this check the
    # moment it grew one. Documents may mention this parser's flags; they do not have to cover all of them,
    # because the driver's own `--help` is the list and `docs/USER_GUIDE.md` points at it -- a paragraph per
    # tuning knob would be a second list to keep in step.
    parser.add_argument("--driver-config", type=Path,
                        default=Path("src/app/strategy_benchmark_main.cpp"))
    # The queue models live beside the enum, not in the engine that switches on them.
    parser.add_argument("--types", type=Path, default=Path("src/common/types.h"))
    # The counted claims: the tree the size figures describe, and the build that says how many test binaries
    # the gate runs.
    parser.add_argument("--source", type=Path, default=Path("src"))
    parser.add_argument("--cmake", type=Path, default=Path("CMakeLists.txt"))
    args = parser.parse_args()
    args.documents = expand(args.documents)

    config = args.config.read_text()
    types = args.types.read_text()
    # Every flag literal in the parser, however it is matched: a prefix constant and a plain comparison
    # both end up as the same string, and looking for the constants alone missed the plain ones.
    declared = {flag for flag in FLAG_LITERAL.findall(config)}
    if args.params.exists():
        declared |= {flag for flag in PARAM_FLAG.findall(args.params.read_text())}
    else:
        problems.append(f"{args.params} does not exist, so the live keys' flags are unchecked")
    mentioned = declared | {flag for flag in FLAG_LITERAL.findall(args.driver_config.read_text())}
    models = {name.lower() for name in MODEL_NAME_CASE.findall(types)}
    if not declared or not models:
        print("FAIL could not read the flags or the queue models out of the source")
        return 1

    text = "\n".join(path.read_text() for path in args.documents)
    problems = []

    # A live page may not state a count the tree produces: a file count, a line count, the keys, the tests, the
    # milestones. Those numbers drift (the size table moved three times in one day), so the rule is that they arrive in a
    # checked block or the checked size row, and the ROADMAP and the archive -- the log, whose numbers are history --
    # keep theirs. The tables here are prose too: `docs/TOOLS.md`'s "50 live keys" was one of these until it was
    # rephrased to point at the tool that prints the number.
    dynamic = re.compile(r"\b(\d[\d,]{0,6})\s+(files|lines|live keys|keys|test binaries|test executables|"
                         r"milestones|documents)\b")
    for document in args.documents:
        if document.name in ("ROADMAP.md", "ROADMAP_INDEX.md") or "archive" in document.parts:
            continue
        in_block = False
        in_fence = False
        for number, line in enumerate(document.read_text().splitlines(), 1):
            stripped = line.strip()
            if stripped.startswith("<!-- toyquant:check"):
                in_block = True
                continue
            if in_block:
                if stripped.startswith("-->"):
                    in_block = False
                continue
            if stripped.startswith("```"):
                in_fence = not in_fence
                continue
            if in_fence or "**Size**" in line:
                continue
            match = dynamic.search(line)
            if match:
                problems.append(f"{document}:{number}: '{match.group(0)}' is a count the tree produces; put it in a "
                                f"checked block, or name the tool that prints it")

    for flag in sorted(declared - {"--help"}):
        if f"`{flag}" not in text:
            problems.append(f"{flag} is accepted by the code and not mentioned in any document")
    for flag in sorted({m for m in DOCUMENTED_FLAG.findall(text)} - mentioned):
        # Flags of the Python tools and of the strategies are documented and are not this parser's, and
        # --help is the one flag every binary has without saying so. `docs/DATA.md` joined the linted set
        # when it moved into `docs/`, and it documents the fetchers, which is where the last three come
        # from: `fetch_iex_hist.py` walks a pcap it refuses to download, so the tool's own interface is
        # the only place those flags are named.
        if flag not in {"--order-size", "--inventory-limit", "--queue-model", "--min-trades-per-second",
                        "--download", "--input", "--pretty-px", "--help",
                        "--verify", "--sample", "--self-test",
                        # `tools/study/pnl_interval.py` replays the free sample days and summarises one field of the
                        # run; these name which field and how to scale it, so they are the tool's flags, not the
                        # engine's. `--window` chooses the series and is the same tool's.
                        "--window-field", "--window-scale", "--window",
                        # The calendar gate, the context reader and the sweep join: their flags are named in the
                        # inventory in `docs/TOOLS.md`, and none of them belongs to the engine. `--calendar` and the
                        # two window flags are the gate's (a file and a window it is asked about); `--row`/`--csv`/
                        # `--json` are the context reader's three output shapes; `--sweep`/`--cache`/`--fetch`/`--out`/
                        # `--allow-missing` are the join's. A document that names them is describing a tool, and the
                        # rule below would otherwise read them as undocumented engine flags.
                        "--calendar", "--window-minutes", "--window-start", "--window-end", "--date",
                        "--list", "--days", "--row", "--csv", "--json",
                        "--sweep", "--cache", "--fetch", "--out", "--allow-missing",
                        # `tools/live/blackout_gate.py` owns this one: print the same verdict for a past window's open
                        # (the 12-03 backfill that skips). It is the owner's N = 1 insurance gate, named in
                        # `docs/TOOLS.md` and in the private studies record, not an engine flag.
                        "--at",
                        # `tools/gate/check_params.py`'s seat mode: the tree's 1.0x authority is the tool's
                        # (`check_params.py --seats`), not an engine flag; a document naming it describes the gate.
                        "--seats",
                        # The sweep's cut cache and its disk guard, and the cell's halt passthrough: three flags of the
                        # measurement tools rather than of the engine. `--cuts`/`--min-free-gb` are
                        # `okx_maker_baseline.py`'s (where the cuts go, and how much free space refuses a run), and
                        # `--pause` is `up_ten_contract_cell.sh`'s name for the engine's own halt setting.
                        "--cuts", "--min-free-gb", "--pause",
                        # The admission ruler's four: which file is the baseline, which are candidates, which fill
                        # floor, and the risk ruler's gamma. All four are `tools/study/window_admission.py`'s.
                        "--baseline", "--candidate", "--kind", "--gamma",
                        # `tools/live/live_config.py --set` (the operator's key editor), `deploy/seat_ready.py
                        # --linkage` (its pre-window/check_health linkage mode) and the engine-decouple conflict lint
                        # (`live_config.py`/`check_params.py --conflicts`) are tool flags, not engine flags.
                        "--set", "--linkage", "--conflicts",
                        # `deploy/start_seat.sh`'s repair-only switch: it fixes the two files' identity and reports,
                        # and starts nothing -- the action's dry half, named in the tool's own inventory line.
                        "--no-start",
                        # `deploy/reload_config.sh` and `tools/live/live_config.py`'s hot-reload writer: the v2
                        # sidecar flags, the owner's upsize token and the operator mode. None is an engine flag; the
                        # engine reads the sidecar the writer produces, and a document naming them describes the
                        # reload sequence.
                        "--write-reload", "--write-schedule", "--owner-go", "--intent", "--mode",
                        # `deploy/order_summary.py`'s three: which record, which instrument's rows, and how many rows to
                        # print last. The record is a file the tool reads, not a run the engine makes.
                        "--file", "--symbol", "--tail",
                        # `deploy/reject_guard.py`'s bounded scan (2026-12-18): the guard reads a multi-day all-day
                        # record from its recent tail when it exceeds 32 MiB; a guard-tool input, not an engine flag.
                        "--tail-rows",
                        # `tools/live/close_cost.py`'s quantity: how many contracts the wind-down had to take out, which
                        # is the size the day's book is walked for. The tool's flag, not the engine's -- a run sizes its
                        # orders from its own position, and this names a number a reader asks about after the fact.
                        # Its ladder mode adds three more (2026-11-30): how often to sample the book, the quantities to
                        # walk for, and the concession to the mid that counts as "could have been taken out". They are
                        # the same tool's reading of one archive, and no engine run is told about any of them.
                        "--quantity", "--every", "--ladder", "--budget-bps",
                        # `deploy/order_summary.py --rows`, `tools/live/record_dump.py --from-log/--save` and the
                        # `dispatch_deploy.sh` verb that drives them: the record's dump names its own switches, and none
                        # of them is something the engine accepts.
                        "--rows", "--from-log", "--save", "--curve", "--end-mid",
                        # The seat's own name, on `dispatch_deploy.sh`'s verbs and on the `--ops` actions that take one
                        # (`seat`, `seat-start`, `orders`, `record`, `tail-logs`): a tool's input, not the engine's --
                        # a seat is a unit and a pair of files, and no run of the binary is told about one.
                        "--seat",
                        # The calendar's fetch and audit: where the auto layers go, whether to compare the public feed,
                        # which directory to merge, and the audit mode. All four are `tools/live/` flags, not the
                        # engine's -- the engine reads a calendar through the gate, never directly.
                        "--out-dir", "--cross-check", "--calendar-dir", "--audit",
                        # `tools/ops/window_ledger.py`'s second table: the three context columns beside the window.
                        # It is the reader's own switch, and the engine has no such option.
                        "--context",
                        # Flags of the venue relay rather than of the engine's parser. They are named in
                        # its own --help and in the roadmap, and the relay is the tool that owns them:
                        # `--ping-seconds` and `--drop-after-seconds` are the keepalive test hooks, and the
                        # order channel's four are its listener, its simulated venue and what that venue
                        # writes and caps.
                        "--ping-seconds", "--drop-after-seconds",
                        # The market leg's channel choice and its raw-frame capture: the relay owns both, and the
                        # live guide names them for the stream-resolution note (audit 2026-12-26).
                        "--books-channel", "--capture",
                        "--order-listen", "--simulate-orders", "--order-cap", "--order-capture",
                        # The private route's endpoint. A flag of the relay, not of the engine: the document
                        # that names it is the live guide, and the relay is the tool that dials it.
                        "--order-venue",
                        # The venue's own name for the instrument the replay runs on. Also the relay's: it is
                        # the layer that translates the engine's symbol into what the venue knows, and the
                        # sandbox run cannot be described without it.
                        "--instrument",
                        # The private route's record of what crossed and the type its subscription asks for. Both
                        # are the relay's: the first exists because a dropped answer looked like a silent venue,
                        # and the second because the venue's two order surfaces want different tokens.
                        "--order-dump", "--order-inst-type",
                        # The placement route's two switches: a login with no subscription (what the business
                        # endpoint can have) and the venue's internal contract code its order operation demands.
                        "--order-no-subscribe", "--order-inst-code",
                        # The placement surface the demo venue actually accepts, and the base url it lives at:
                        # its websocket trade operation answers 50026 and its REST endpoint places the order.
                        "--order-rest",
                        # The demo public stream, named once instead of typed as a URL. A flag of the relay's market
                        # leg, and the live page is where a run that mixes it with the live stream is refused.
                        "--venue-demo",
                        # The market leg's endpoint itself, which the relay owns and the live page names beside
                        # `--venue-demo`: one of the two says where the market leg dials, and the shorthand says
                        # which venue that is for a demo account.
                        "--venue",
                        # The tunnel the relay dials when the venue is only reachable through one. A flag of the
                        # relay's, not the engine's: it names a host:port that both legs and the placement route go
                        # through, and the engine never opens a connection to the venue itself.
                        "--proxy",
                        # The order leg's grid and the engine's scale. The relay owns them for the same reason it owns
                        # `--instrument`: the engine's units are not the venue's contracts, and only the venue layer
                        # knows how many of one make the other.
                        "--contract-size", "--quantity-scale", "--tick-size", "--lot-size",
                        # The order leg's reconnect hook, the private channel's twin of `--drop-after-seconds`: it closes
                        # and reopens the venue connection on a timer so the re-login and the re-subscription run against
                        # a venue that has no reason to drop one. Named in the live page with the run it produced.
                        "--order-drop-after-seconds",
                        # The order leg's frame dump: every frame both ways into one file, credentials masked. It is the
                        # relay's flag rather than the engine's -- the file exists to explain a session that heard
                        # nothing, and the live page is where it is described.
                        "--order-dump",
                        # `tools/export/bundle.py` owns these: it writes the two bundles a reader who cannot clone the
                        # tree is given, checks a bundle's manifest against the tree, and syncs into the folder a
                        # client uploads from. The tool is manual; its `--self-test` is what proves the check fires.
                        "--emit", "--check", "--out", "--sync", "--since",
                        # `tools/sweep/compare_runs.sh` owns this one: it is what turns a comparison into a table and
                        # the marked block beside it, and the tools page is where it is described.
                        "--markdown",
                        # `tools/live/record_stats.py` owns these two: the upper bound of the one window a record is read
                        # over (beside `--since`) and the wind-down's own window, split out of the session's fills
                        # because the 2026-11-29 close was one 7-contract taker fill inside the same 56 the session
                        # counted, and a number that adds it to the round trips is a number of two different questions.
                        "--until", "--close-window", "--day",
                        # `tools/study/cascade_probe.py` owns the next six: what the burst is (a band of the day's own
                        # volume distribution), which side of the move the trade takes, whether the condition is the
                        # trade tape or the book thinning, the two numbers that condition is stated with, and the day
                        # list that makes the multi-day test one command. They are the study's arguments rather than the
                        # engine's knobs, and the studies record names them.
                        "--condition", "--momentum", "--vacuum-fraction", "--trailing-seconds", "--depth-file",
                        "--days",
                        # `tools/sweep/okx_maker_baseline.py` owns this one: it sets `--order-latency-us` and
                        # `--cancel-latency-us` together so a sweep can ask one latency question across a window. The
                        # engine still takes the two halves separately; the studies record names the tool's spelling.
                        "--latency-us",
                        # `tools/study/okx_spread_screen.py` owns these two: how far behind the touch the quoting rule
                        # rests, and the fee that distance has to clear. They turn the venue's two ticker columns --
                        # half-spread in bps and spread in ticks -- into the basis points a fill is actually paid, which
                        # is the column the instrument choice lives on rather than the width ranking.
                        "--quote-ticks", "--min-capture-bps",
                        # `tools/study/okx_spread_screen.py` owns this one too: it re-derives a screen's table from an
                        # archived sample instead of polling the venue, which is what makes a quoted screen checkable
                        # after the window it was taken in has closed.
                        "--read",
                        # `tools/study/benchmark_l2_strategies.py` owns this one: the benchmark's legacy row, which is
                        # opt-in because the class it builds lives under `src/strategy/maker/legacy/` and has no pinned
                        # run, so a row for it beside the mainline would read as a mainline option.
                        "--include-legacy",
                        # `tools/sweep/okx_maker_baseline.py` owns this one: the fill rule a row is read under. Every
                        # cell in the studies record names it, because the two models disagree about the fill count and
                        # the conclusion has to be readable without guessing which one produced it.
                        "--models",
                        # `tools/sweep/okx_maker_baseline.py` owns this one: the line under the table. The maker is the
                        # default and the two non-maker lines run on the same cut and the same columns, so the strategy
                        # name is part of a row's provenance rather than a second tool.
                        "--strategy",
                        # `tools/study/okx_quote_share.py` owns this one: the size of one order in engine units, which is
                        # what turns the book's depth and the window's flow into the two ratios a size ladder is read on.
                        "--order-units",
                        # `tools/study/sweep_summary.py` owns these two: the dispersion gate a sweep's median is read
                        # under -- the leave-one-out median and the worst day's multiple of it -- which archived the BLUR
                        # size ladder. They are the summary tool's arguments rather than the engine's knobs, and both the
                        # studies record and `docs/TOOLS.md` name them.
                        "--gate", "--worst-multiple",
                        # `tools/study/window_regimes.py` owns these two: which arm's per-day rows a set of market buckets
                        # is joined with, and which instrument's tape folder they are cut from. They are the edit that makes
                        # a second month one re-run, and `docs/TOOLS.md` names both.
                        "--rows", "--folder",
                        # `tools/study/leader_state_out_of_sample.py` owns this one: cut the days and stop, without running
                        # the analysis. It is the mode that makes the preparation checkable on its own -- a full /tmp is a
                        # failure with no message -- and `docs/TOOLS.md` names it with the tool.
                        "--prepare-only",
                        # `tools/gate/check_leaks.py` owns these three: the migration's progress report and its
                        # enforcement switch. The boundary rules themselves are not flags; these are how a reader asks
                        # what the deny-list still finds and how the gate tightens once the count is zero.
                        "--audit", "--strict", "--self-test",
                        # `deploy/notify.py` owns these two: the unit a failure mail is about and the switch that prints
                        # the mail instead of sending it. Both are in the live page's command block, because the way an
                        # operator checks that alerting works without waiting for a crash is `--dry-run`, and it is the
                        # notifier's flag rather than the engine's.
                        "--dry-run", "--unit",
                        # `tools/fetch/okx_depth_align.py` owns this one: the seconds it waits for an archive the operator
                        # is dropping in by hand overnight. It is in `docs/TOOLS.md` and the changelog because the wait is
                        # the tool's whole reason to exist, and it is a fetch tool's flag rather than the engine's.
                        "--watch",
                        # `tools/live/live_config.py` owns these two: the unit's start resolves a profile's
                        # `window_overrides` block by the UTC clock with `--resolve-window`, and `--now` names that clock
                        # for a check of both session windows without waiting for them. Both are in `docs/TOOLS.md`
                        # with the tool; neither is an engine flag.
                        "--resolve-window", "--now",
                        # `tools/live/health_schedule.py` owns these two: the HALTED lock's directory and the seat
                        # when it cannot be read from the state file's own name. They are in `docs/TOOLS.md` with the
                        # tool; neither is an engine flag.
                        "--lock-dir", "--seat",
                        # `tools/fetch/data_inventory.py` owns these three: the deletion rule (the only mode that
                        # removes anything), the gzip check that walks a file, and the retention the report measures
                        # against. They are in `docs/TOOLS.md` because the audit is the tool's whole job.
                        "--prune", "--check-archives", "--keep-days",
                        # `tools/ops/dispatch_deploy.sh` owns this one: the workflow choice (`--ops stop` dispatches the
                        # ops menu instead of the deploy). It is in `docs/TOOLS.md` because the two workflows are one
                        # loop, and it is the tool's flag rather than the engine's.
                        "--ops",
                        # The three `set-key` inputs the same dispatcher carries: a setting or a zipped list of them, and
                        # the switch that appends a key the operator's file has never carried. They are the dispatch's
                        # flags rather than the workflow's, and `docs/TOOLS.md` names them with the tool.
                        "--key", "--value", "--add",
                        # The release-path classifier's diff base, carried by the same dispatcher: a dispatch has no
                        # `before`, so the base is named on the command line or the classifier answers `full`.
                        "--base-sha",
                        # The study readers `book_lead_lag.py`, `okx_fill_profile.py`, `okx_halfhour_profile.py`,
                        # `okx_tape_toxicity.py` and `okx_quote_share.py` own these three: the archive directory, the
                        # trade tape and the reader's own root. They are named in the ROADMAP change log because their
                        # defaults moved onto the data-root resolver, and they are the tools' flags rather than the
                        # engine's.
                        "--archives", "--trades", "--root",
                        # `tools/study/screen_spread.py` owns this one: the directory its screen result is cached in.
                        # It is named in the ROADMAP change log because its default moved onto the resolver.
                        "--cache-dir",
                        # `tools/study/significance.py` owns these three: the series a funnel is shown, the folder it
                        # scans instead, and the trial book whose rows name the series it reads. They are named in the
                        # ROADMAP change log because the funnel now takes N from the book.
                        "--series", "--folder", "--ledger",
                        # `tools/live/venue_relay.py` owns this one: whether the order leg places real orders.
                        # It is named in the ROADMAP change log because the relay refuses an unnamed env.
                        "--order-live",
                        # `tools/gate/check_params.py` owns these three: the rendered table, its page check, and the
                        # schema reconciliation against the registry, the live reader and the C++ defaults.
                        "--flags-table", "--check-document", "--schema",
                        # `significance.py` also owns this one: the file the trial book is written to.
                        "--book-out",
                        # `tools/sweep/up_ten_contract_cell.sh` owns these two: which seat the ten-contract cell runs on
                        # and that instrument's tick. They are in `docs/TOOLS.md` because the seat rule ranks two
                        # instruments on one cell, and the recorded defaults are UP's.
                        "--symbol", "--tick",
                        # `tools/sweep/okx_maker_baseline.py` owns this one: the inventory cap the cell's `CAP` env
                        # becomes. A ROADMAP row names the arm's cap with it, and it is the sweep's flag, not the
                        # engine's (the engine's own form is `--inventory-limit`).
                        "--inv-limit",
                        # `tools/study/sweep_summary.py` and `significance.py` own these two: the L4 gate's
                        # turnover tape and its floor, which condition a summary and a DSR on the days the gate
                        # opens. The engine has no such flag; the names are the tools'.
                        "--turnover", "--floor-usd",
                        # `deploy/seat_inventory.sh` owns this one: the seat's facts mode, which the live page and
                        # the ROADMAP name when they say a per-seat action asks the seat rather than the shared file.
                        "--facts",
                        # `tools/fetch/data_inventory.py` owns this one: the manifest writer the TOOLS row names.
                        "--write-manifest",
                        # `tools/study/roadmap_index.py` owns this one: the index's regenerator, named in its TOOLS row.
                        "--write",
                        # The same cell's suppression, as the knob a ladder varies (`--debounce 40000 5000 1000 250`).
                        # It is the script's flag and not the engine's -- the engine's own form is
                        # `--advance-debounce-ms` -- and it is named in the frontier map as an arm a reopen can move.
                        "--debounce",
                        # `tools/study/significance.py` owns these two: the significance level and the number of
                        # independent candidates the multiple-testing hurdle is taken over. Both are the owner's
                        # declared inputs rather than defaults, and the methodology page names them as such.
                        "--alpha", "--trials",
                        # The same tool's left-tail report: which days carry the skew, and what the skew is when one is
                        # removed. Named in the methodology page as the way the ranking disagreement is read.
                        "--tails",
                        # `tools/study/market_density.py` owns this one: the Stage 0b density floor its TOOLS row
                        # names, a report threshold and not the engine's flag.
                        "--min-rate",
                        # The same tool's sensitivity escape hatch: a trial count forced by hand, so the default (the
                        # correlation matrix's participation ratio) can be shown not to be doing the deciding.
                        "--explicit-trials",
                        # `tools/export/push_windows.sh` owns this one: rclone's checksum mode, which is how the
                        # reviewer's copy is compared by content rather than by size. It is named in `docs/TOOLS.md`
                        # because the upload's whole check is that flag, and it is rclone's flag, not the engine's.
                        "--checksum",
                        # `tools/ops/predeploy.sh` is called by that same dispatcher, so its off switch is the
                        # dispatcher's flag too: a deploy that skips the local preflight says so on the command line.
                        "--no-predeploy",
                        # The same script's read-only mode: a reader dispatch keeps the static predeploy and skips the
                        # 67-103 s host self-tests. The dispatcher sets it for a reader action; a by-hand run names it.
                        "--read-only",
                        # The dispatcher's escape hatch for the action-scoped predeploy (2026-12-30): an ops write runs
                        # the self-tests of the scripts its action ships and runs; this flag (or
                        # TOYQUANT_PREDEPLOY_FULL=1) restores the whole set for that dispatch. The dispatcher's flag,
                        # not the engine's, and named in `docs/LIVE_OPS.md` with the fast path.
                        "--full-predeploy",
                        # The predeploy's action-scoped mode (`--action NAME`, or TOYQUANT_PREDEPLOY_ACTION) and its
                        # plan printer (`--plan`, which lists the chosen checks and runs none); both are the
                        # dispatcher/predeploy's flags and are named with the fast path in `docs/LIVE_OPS.md`.
                        "--action", "--plan",
                        # `tools/live/calendar_gate.py` owns this one: the one-line restart precheck (`status=open` or
                        # `status=closed until=... reason=...`; exit 3 closed) that `start_seat.sh` and `--ops restart`
                        # read before touching a unit. Named in `docs/TOOLS.md` with the tool, not an engine flag.
                        "--status",
                        # The readers' line-count cap: `--ops tail-logs/journal/triage` and the `dispatch_deploy.sh`
                        # writer that carries it. A reader's own switch, never the engine's.
                        "--lines",
                        # `deploy/daily_report.py` owns these two: the window a mail reports on, named once in UTC so
                        # the host's zone cannot reinterpret it. They are in the live page and the changelog because the
                        # report's whole subject is that interval, and they are the report's flags rather than the
                        # engine's -- the engine's own clock is `--wind-down-end`, minutes of the UTC day.
                        "--window-start", "--window-end",
                        # `tools/ops/window_ledger.py` owns these two: the series printed a row a window, and the
                        # cumulative-fills line that says how far the live sample is from 300 to 500 fills. Both are in
                        # `docs/TOOLS.md` because the count is the reason the tool exists.
                        "--table", "--progress",
                        # The same tool's two pull flags: reading the CSV out of an `--ops ledger` job log, and writing
                        # the rebuilt rows under the tree. Named in `docs/TOOLS.md` and in the live page, because the
                        # window's numbers reaching this tree without a journal paste is what they are for.
                        "--from-log", "--save",
                        # `tools/ops/jobq.sh` owns these: a job's four cells (its artifact, the tool that consumes it,
                        # the bar that closes it) and the two knobs that make the queue safe on this host (how much
                        # `/tmp` a job may need, and running the runner in the foreground for its self-test). Named in
                        # `docs/TOOLS.md` with the tool.
                        "--artifact", "--consumer", "--bar", "--needs-gb", "--foreground",
                        # The same queue's consumer hook: the command that reads a finished job's artifact and leaves one
                        # line as `<name>.verdict`. Named in `docs/TOOLS.md`; it is how a job whose product is a table
                        # costs one line to read.
                        "--verdict",
                        # The queue's cloud tail: a command run **detached** after a successful job (the Google Drive
                        # lane's rclone upload), so a multi-gigabyte copy never blocks the next job. Named in
                        # `docs/TOOLS.md`.
                        "--post-hook",
                        # `tools/ops/resume.sh` owns this one: print the whole handoff and the whole queue instead of the
                        # state block and the unfinished rows. Named with the tool in `docs/TOOLS.md`.
                        "--full",
                        # `tools/sweep/okx_maker_baseline.py` owns these two: the UTC clock times the day's slice is cut
                        # between. `up_ten_contract_cell.sh` passes them through as `--start`/`--end` and
                        # `tools/sweep/window_grid.sh` moves them, which is Tier 1 #9. Named in `docs/TOOLS.md`.
                        "--start",
                        "--end",
                        # `tools/sweep/window_grid.sh` owns these two: which arm of the cell a slot is measured on, and
                        # which slots the grid visits. Both are named in `docs/TOOLS.md` with the tool.
                        "--windows",
                        "--arm",
                        # `tools/study/sweep_summary.py` owns this one: the risk-aversion coefficient its CE column uses,
                        # registered by the owner in `docs/ROADMAP.md` (0.02 per bps) and named with the tool in
                        # `docs/TOOLS.md`. A caller can pass 0 to leave the column off.
                        "--gamma",
                        # `tools/fetch/fetch_okx_depth.py` owns this one: the disk floor a window of 400-level archives
                        # may not cross (10-30 MB a day on a small instrument, 434-523 MB on BTC). Named in
                        # `docs/DATA.md` with the fetcher and `docs/ROADMAP.md` with the 252-archive window it guards.
                        "--min-free-gb",
                        # `tools/fetch/prefetch_windows.sh` owns this one: which of its three blocks to run, because a
                        # prefetch of three questions is re-run one question at a time.
                        "--block",
                        # `tools/fetch/fetch_okx_trades.py` owns these six: the window shape of its one fetch (first
                        # day, last day, the gap between days because the endpoint rate-limits, the folder a window
                        # lands in, resuming a window, and keeping the venue-wide zip). They are in `docs/DATA.md`
                        # because the archive's own properties -- a seven-day request cap and a whole-venue file per
                        # day -- are what those flags exist for.
                        "--from", "--to", "--pause", "--output-dir", "--skip-existing", "--keep-zip",
                        # `tools/fetch/fetch_okx_index.py` owns these two: the candle size the index is
                        # fetched at and the single day form. Both are named in `docs/TOOLS.md` with the
                        # tool, and `--bar` is the venue's own name (`1m`, `5m`, `1H`) rather than a guess.
                        "--bar", "--date",
                        # `tools/study/fill_basis_asymmetry.py` owns these three: which index a fill is joined
                        # to, which swap's record and cut are read, and the day that splits a sample into two
                        # halves for a sign check. Named in `docs/TOOLS.md` with the tool.
                        "--index", "--follower", "--split",
                        # `deploy/daily_report.py` also owns this one: the report with the row written and the mail
                        # printed rather than sent, which is how a window the timer missed is backfilled and how the
                        # write path is checked without mailing the operator a second copy.
                        # `tools/study/window_sigma.py` owns `--k` (the multiples of sigma the noise bound is printed at),
                        # and `tools/gate/check_params.py` owns the six inputs its invariants need: the profile it reads,
                        # and the account and market facts the bounds are evaluated against. Both are study/gate tools'
                        # knobs rather than engine flags, which is the only kind this list may carry.
                        "--k", "--profile", "--equity", "--price", "--sigma", "--beta", "--ct-val",
                        # `tools/gate/check_params.py` also owns this one: the per-seat profile sweep against
                        # seats_risk.json (the 2026-12-30 stale-peak gate; the same derivation as --profile/--usd-cap-k,
                        # run for every config/seats manifest). Named in docs/TOOLS.md and docs/LIVE_OPS.md with the tool.
                        "--seats-profiles",
                        # `tools/gate/check_params.py` owns the stop-sum audit knobs: `--stop-sum-beta` (default 15%
                        # survival beta; 0.07 for the old E07 view) and `--stop-sum-block` (opt-in hard failure; the
                        # default is WARN). Named in docs/LIVE_OPS.md with the tool.
                        "--stop-sum-beta", "--stop-sum-block",
                        # `tools/live/liquidity_gate.py` owns this one: the turnover floor a live season must clear. It is a
                        # seat's exogenous constant (the owner's, like `Cap`) and not a measurement knob, and the gate
                        # refuses a missing one as a failure rather than as a skip.
                        # `tools/study/window_sigma.py` also owns `--cap-usd`: the fully-loaded notional the noise bound is
                        # quoted against, which is a property of the window being measured rather than of the engine.
                        # `deploy/relay_restart_guard.py` owns this one: the explicit maintenance marker that lets the
                        # guarded relay restart during DNA's sleep without the venue-flat probe and the new-code
                        # comparison -- never outside DNA's sleep, so it cannot bypass the quiet window itself. Named
                        # in `docs/TOOLS.md` with the tool and its all-day amendment.
                        # `tools/ops/disk_guard.py`-style tool-owned flags: `--self-test-prune` is the prune mode's
                        # self-test, named in docs/TOOLS.md with the tool's maintenance half.
                        # `tools/ops/space_guard.py` and `run_guarded.sh` own these: the reclaim apply/dry switch, the
                        # alert delivery test and its simulated level, the heavy/light floor and strict-warn modes,
                        # the no-reclaim/no-poly/no-popup test and selector switches, and the alert switch itself
                        # (`--no-alert` is the silent automatic path, `--alert` only opts in when the policy also
                        # sets `alerts_enabled`; the owner asked for silent space management on 2026-12-28).
                        # Named in docs/TOOLS.md and docs/LIVE_OPS.md with the tools; they are operator/guard knobs,
                        # not engine flags.
                        "--floor-usd", "--cap-usd", "--force-maintenance", "--self-test-prune",
                        "--apply", "--test-alert", "--c-free-override-gb", "--light", "--strict-warn",
                        "--heavy", "--no-reclaim", "--no-poly", "--no-popup", "--protect", "--desktop-dir",
                        "--alert", "--no-alert"}:
            problems.append(f"{flag} is mentioned in a document and is not a flag the binary accepts")
    for model in sorted(models):
        if model not in text.lower():
            problems.append(f"queue model {model} exists and is not mentioned in any document")
    # Every flag the parser takes is named in its own help text. The check above says the documents cover
    # the flags; it says nothing about what a user gets from `--help`, and eleven flags were missing from it
    # -- `--trace-order`, the two risk limits, the two latency knobs and the rest of what the L2 path takes
    # -- every one of them written up in a document and none of them discoverable from the binary.
    usage = usage_text(config)
    try:
        import params_schema_gen as params_generator
        usage += "".join(text for _, text in params_generator.HELP_PARAGRAPHS.values())
    except ImportError:  # pragma: no cover -- the file is tracked beside this one
        problems.append("cannot import tools/gate/params_schema_gen.py for the generated help text")
    if not usage:
        problems.append(f"could not find the usage text in {args.config}")
    else:
        for flag in sorted(declared):
            if flag.rstrip("=") not in usage:
                problems.append(f"{flag} is accepted by the binary and missing from its own --help text")
    for name in sorted(set(TOOL_PATH.findall(text))):
        if not Path(name).exists():
            problems.append(f"{name} is referenced by a document and does not exist")
    # The other direction: a tool the tree has and the page does not name. `docs/TOOLS.md` is where a reader with a
    # filename looks it up, and it named ten of the fifty-five files before this check existed -- `compare_runs.sh`,
    # the tool the marked-block convention itself quotes, among the missing. Counting the directory is what makes the
    # page an index rather than a list of the tools each sweep happened to touch.
    inventory = Path("docs/TOOLS.md")
    if inventory.exists():
        problems.extend(tool_inventory_problems(Path("tools"), inventory.read_text()))

    # The counts. They are hand-copied into prose, nothing else reads them, and one drifted for a whole
    # commit before anyone noticed: the CLI change added ninety-eight lines to `app` while the size table
    # still said 4120. This is the part of the documents that says how big the repository is, so it is
    # measured here instead of believed.
    counts = counted_source(args.source)
    if not counts:
        problems.append(f"no source files found under {args.source}")
    total_files = sum(entry[0] for entry in counts.values())
    total_lines = sum(entry[1] for entry in counts.values())
    size_problems_before = len(problems)  # so the hint below prints only when this block found something

    size = SIZE_BREAKDOWN.search(text)
    if size is None:
        problems.append("no document states the size of the tree as '<files> files, <lines> lines: ...'")
    else:
        if int(size.group(1).replace(",", "")) != total_files:
            problems.append(
                f"a document states {size.group(1)} source files and the tree has {total_files}")
        if int(size.group(2).replace(",", "")) != total_lines:
            problems.append(
                f"a document states {size.group(2)} source lines and the tree has {total_lines}")
        entries = {name: int(value.replace(",", ""))
                   for name, value in BREAKDOWN_ENTRY.findall(size.group(3))}
        for name, stated in sorted(entries.items()):
            measured = counts.get(name)
            if measured is None:
                problems.append(f"the size table names `{name}` and the tree has no such directory")
            elif measured[1] != stated:
                problems.append(f"`{name}` has {measured[1]} lines and the size table states {stated}")
        for name in sorted(set(counts) - set(entries)):
            problems.append(f"the tree has `{name}` and the size table leaves it out")
        if sum(entries.values()) != total_lines:
            problems.append(f"the size table's entries add up to {sum(entries.values())} and the total "
                            f"states {total_lines}")
    # The fix for every line above is one row, and the counts are already in hand: print it rather than leaving the
    # reader to re-type eleven numbers. Measured 2026-11-27: a sixty-four-line change cost a two-minute gate run because
    # the total moved and the message said only that it had.
    if len(problems) > size_problems_before:
        ordered = ", ".join(f"`{name}` {entry[1]:,}" for name, entry in sorted(counts.items()))
        print(f"prose: the size row should read: | **Size** | {total_files} files, {total_lines:,} lines: {ordered} |")

    for stated in SOURCE_LINE_CLAIM.findall(text):
        if int(stated.replace(",", "")) != total_lines:
            problems.append(f"a document states {stated} source lines and the tree has {total_lines}")
    test_targets = TEST_TARGET.findall(args.cmake.read_text())
    for stated in TEST_BINARY_CLAIM.findall(text):
        if int(stated) != len(test_targets):
            problems.append(f"a document states {stated} test binaries and the build registers "
                            f"{len(test_targets)}")

    # The figures. The path figures used to live in `docs/_figures/*.mmd` as whole fenced blocks, and the point still
    # holds: the block a reader sees is not in a `.md` file. They are SVG now -- drawn by `tools/study/figure_path.py`
    # and checked in tier 1 -- so this loop only reads a `.mmd` again if someone writes one. Both sets are checked,
    # or the diagrams this check exists for would be exactly the ones it never read.
    figures = sorted(Path("docs/_figures").glob("*.mmd")) if Path("docs/_figures").is_dir() else []
    for path in list(args.documents) + figures:
        document_text = path.read_text()
        for index, block in enumerate(MERMAID_BLOCK.findall(document_text), start=1):
            lines = [line.strip() for line in block.splitlines()
                     if line.strip() and not line.strip().startswith("%%")]
            kind = lines[0].split()[0].lower() if lines else ""
            if kind not in MERMAID_TYPES:
                problems.append(f"{path}: mermaid block {index} starts with '{kind or 'nothing'}', which is "
                                f"not a diagram type Mermaid draws")
        # A raw `<details>` block renders as text, not as a fold: Python-Markdown passes block-level HTML through
        # as HTML, so a table inside one reaches the browser as a paragraph of pipes. The build is green either
        # way -- that is why this is a lint and not a note in the document -- and `/// details | title` is the form
        # that is parsed. The owner found this one by looking at the published page.
        if RAW_DETAILS.search(document_text):
            problems.append(f"{path}: uses a raw <details> block, which renders as text; use `/// details | title`")
        problems.extend(svg_include_problems(path, document_text))
        problems.extend(spaced_prefix_flag_problems(path, document_text, declared))
        # The front doors carry the main line only. The legacy L1 modes still run -- the tier 1 invariants are pinned
        # on them -- but a front door that runs them beside `l2_replay` asks a reader to choose between the
        # queue-modelled path and the one this project exists to argue against (MAINLINE.md, "What to drop, and
        # why"). Inside a fold they are one click away; outside it, a page meant to read in three minutes has a fork.
        if path.name in FRONT_DOOR_PAGES:
            folded = False
            for number, line in enumerate(document_text.splitlines(), start=1):
                if FOLD_OPEN.match(line):
                    folded = True
                elif FOLD_CLOSE.match(line):
                    folded = False
                elif not folded and LEGACY_COMMAND.search(line):
                    problems.append(
                        f"{path}:{number}: runs a legacy L1 mode outside a fold; a front door carries the L2 paths, "
                        f"and a compatibility command belongs inside `/// details`")

    for problem in problems:
        print(f"FAIL {problem}")
    print(
        f"checked {len(mentioned)} flags, {len(models)} queue models and {total_files} source files "
        f"({total_lines} lines) against {len(args.documents)} document(s), {len(problems)} problem(s)"
    )
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
