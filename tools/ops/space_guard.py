#!/usr/bin/env python3
"""Project-wide disk guard for ToyQuant: C: floor, silent automatic reclaim of closed runs, and a testable alert path.

The failures this replaces:
  * 2026-12-21: the only timer was `research/polymarket_capture/space_guard.sh`, a Polymarket-pilot guard that reclaimed
    the pilot's archived cuts and logged `C_free` every 15 minutes.  OKX research runs, their orders/logs, stale
    worktrees and closed-line scan cuts grew the WSL `ext4.vhdx` 475 -> 536 GB in four hours while C: fell from ~75 GB
    to 4.4 GB and the PC rebooted.  Nothing reclaimed them, nothing alerted, and the owner had to run a manual prune.
  * 2026-12-27/28: the guard ran every 10 minutes and reclaimed 0 because it only removed heavy files inside runs of
    completed non-protected windows; it never removed a whole old closed `out/windows/<name>`.  C: fell 23 -> 1.9 GB
    and WSL crashed at 02:31 HKT; the manual cleanup freed ~140 GB.  This version adds whole-run reclaim, raises the
    thresholds to OK 80 / WARN 60 / STOP HEAVY 40 / EMERGENCY 25 GB and makes automatic space management silent.

The design here is project-wide and conservative:
  * monitor C: free, WSL free/used and the WSL VHDX allocated vs apparent size;
  * reclaim regenerable heavy material: `orders_orders.csv`/`log.txt`/`*.log` inside run directories of completed,
    non-protected windows; old closed-line `cuts/scan` files; stale linked-worktree build directories; partial/tmp
    files.  Tables, reports, arms JSON, fills, manifest/index, live records, `out/runtime`, current lines' cuts, the
    protected windows and all `data/v2` are protected by policy;
  * **whole-run reclaim**: when C: free is below `whole_window_reclaim_below_gb` (50 GB, a separate floor from the
    80 GB log/prune `reclaim_below`), delete whole old closed `out/windows/<name>` directories -- and, if named,
    well-scoped old P1 heavy replay dirs from `research_heavy_globs` -- oldest first, until C: free reaches
    `reclaim_target_gb` (100 GB) or no candidate is left.  The never-delete windows (`p3-*`, `poly-*`,
    `okx-iteration-screening`, and the active research windows `aeon-*`, `up-*`, `nes-*`, `pi-*`), the protected roots
    (`data/**`, `out/runtime/**`, `out/jobs/**`, `out/build/**`, `cuts/up-live-full/**`, `cuts/poly/**`), a live
    process/open file and a 7-day age floor are honored.  `pinned_windows` (policy list + `{out}/runtime/pinned_windows.txt`,
    written by a release/research run) are never reclaimed in any tier.  `protect_windows` and windows holding
    protected paths (`lat250`) are immune in the normal tier; when C: free is below `emergency_reclaim_below_gb`
    (35 GB, the emergency tier), old protected windows older than `emergency_protected_age_days` (7 days) may be
    reclaimed too, except the never-delete list;
  * **the 2026-12-30 08:10:21Z incident**: C: free was 75.0 GB (69.8 GiB), below the old 80 GB `reclaim_below` and
    2-day floor, and the guard deleted `out/windows/aeon-2026-12-28` (767,885,312 B) while the Round-2/3 recent6
    cuts were in use; C: free did not move (WSL VHDX).  This version separates the whole-window floor (50 GB), raises
    the age floor to 7 days and makes the active research windows never-delete; the timer also passes `--protect`
    for them as a belt-and-braces when an older policy file is in place;
  * keep the Polymarket reclaim working by calling its existing script;
  * enforce the C: floor before heavy runs via `run_guarded.sh` (`ensure`): OK >= 80 GB, WARN 60-80, STOP HEAVY < 60
    (hard stop at < 40), EMERGENCY < 25; reclaim runs first when below 80;
  * **silent**: automatic space management sends no mail, no desktop file and no balloon (`--no-alert` in the timer
    unit and `cmd_ensure`; `alerts_enabled: false` in policy suppresses delivery even if a caller passes `--alert`).
    `--test-alert` remains an explicit manual delivery test.  Reclaim lines, plans and actions go to
    `out/runtime/space_guard.log`, with a manifest in `out/runtime/space_guard_actions-<UTC>.json`;
  * the WSL VHDX is sparse with discard, so freeing blocks returns C: space without a manual compact; the guard records
    the before/after C: free and VHDX allocation to prove it.

Usage:
  tools/ops/space_guard.py status [--json] [--top]
  tools/ops/space_guard.py reclaim [--dry-run|--apply] [--alert|--no-alert] [--no-poly] [--c-free-override-gb N]
  tools/ops/space_guard.py ensure [--heavy|--light] [--no-reclaim] [--c-free-override-gb N]
  tools/ops/space_guard.py --test-alert [--c-free-override-gb N] [--no-popup]
  tools/ops/space_guard.py --self-test
  bash tools/ops/run_guarded.sh --heavy -- <command ...>

Policy lives in `tools/ops/space_guard_policy.json` (thresholds, target, ages, protected/never-delete windows, protect
globs, research heavy globs, heavy/keep names); `--policy FILE` replaces it and `--protect GLOB` adds one protect pattern
for this run.
"""
from __future__ import annotations

import argparse
import fnmatch
import glob
import json
import os
import shutil
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "lib"))
import roots  # noqa: E402

POLICY_FILE = Path(__file__).with_name("space_guard_policy.json")
DEFAULT_POLICY = {
    "thresholds_gb": {"ok": 80, "warn": 60, "stop_heavy": 40, "emergency": 25, "reclaim_below": 80},
    "reclaim_target_gb": 100,
    "whole_window_age_days": 2.0,
    "emergency_reclaim_below_gb": 35,
    "emergency_protected_age_days": 7.0,
    "age_hours": 3.0,
    "active_minutes": 15,
    "min_heavy_mb": 5,
    "scan_cut_age_days": 3,
    "protect_windows": ["okx-archetypes", "okx-p1-reanchor", "okx-highprice-ev-fu2", "okx-p0-hardcode-v2",
                        "okx-mech-fills", "poly-*", "p3-*", "okx-iteration-screening"],
    "never_delete_windows": ["p3-*", "poly-*", "okx-iteration-screening"],
    "research_heavy_globs": ["{repo}/research/iteration_*/P1/up_profit",
                             "{repo}/research/iteration_*/P1/trend_gate",
                             "{repo}/research/iteration_*/P1/volref",
                             "{repo}/research/iteration_*/P1/multiwindow"],
    "alerts_enabled": False,
    "protect": ["{repo}/out/runtime/**", "{repo}/out/jobs/**", "{repo}/out/build/**", "{out}/runtime/**",
                "{out}/jobs/**", "{out}/cuts/up-live-full/**", "{out}/cuts/gate/**", "{out}/cuts/poly/**",
                "{data}/**"],
    "heavy_names": ["orders_orders.csv", "orders.csv", "log.txt", "*.log", "*.out", "stdout", "stderr",
                    "*.tmp", "*.part", "*.partial", "*.inprogress"],
    "keep_names": ["*arms*.json", "*report*.md", "*report*.json", "*table*.csv", "*fills*.csv", "*summary*.json",
                   "*meta*.json", "runs_index.csv", "manifest*.csv", "*.png", "*.svg", "*.pdf"],
    "prune_scan_cuts": True,
    "prune_stale_worktree_builds": True,
    "windows_desktop_glob": "/mnt/c/Users/*/Desktop",
    "vhdx_glob": "/mnt/c/Users/*/AppData/Local/Packages/CanonicalGroupLimited.Ubuntu*/LocalState/ext4.vhdx",
}
ALERT_COOLDOWN_S = 1800
ALERT_ARCHIVE = "space_guard_alerts.jsonl"
LOG_NAME = "space_guard.log"
TIMER_LOG_NAME = "space_guard.timer.log"
STATE_NAME = "space_guard_state.json"
# The guard writes a line every five minutes and the timer appends the unit's journal to space_guard.timer.log; keep
# one generation of each so the runtime directory is bounded (the 2026-12-30 02:15Z read: space_guard.log 2.1 MB,
# space_guard.timer.log 1.4 MB, both growing without limit). Rotation runs at the start of a pass and before an append.
LOG_ROTATE_BYTES = 4 * 1024 * 1024


def load_policy(path: Path | None, extra_protect: list[str] | None, repo: Path, out_root: Path,
                data_root: Path, tmp_root: Path) -> dict:
    policy = json.loads(json.dumps(DEFAULT_POLICY))
    if path:
        with open(path, encoding="utf-8") as handle:
            policy.update(json.load(handle))
    if extra_protect:
        policy["protect"] = list(policy.get("protect", [])) + list(extra_protect)
    policy["_repo"] = str(repo)
    policy["_out"] = str(out_root)
    policy["_data"] = str(data_root)
    policy["_tmp"] = str(tmp_root)
    return policy


def expand_pattern(pattern: str, policy: dict) -> str:
    return (pattern.replace("{repo}", policy["_repo"]).replace("{out}", policy["_out"])
            .replace("{data}", policy["_data"]).replace("{tmp}", policy["_tmp"]).replace("{home}", str(Path.home())))


def protected(path: Path, policy: dict) -> bool:
    """True when policy protects this path (or it is a lat250 resume directory)."""
    text = str(path)
    if "/lat250/" in text or text.endswith("/lat250"):
        return True
    for pattern in policy.get("protect", []):
        if fnmatch.fnmatch(text, expand_pattern(pattern, policy)):
            return True
    return False


def protected_window(name: str, policy: dict) -> bool:
    return any(fnmatch.fnmatch(name, pattern) for pattern in policy.get("protect_windows", []))


def never_delete_window(name: str, policy: dict) -> bool:
    """Current/active lines whose whole window directory is never reclaimed, not even in the emergency tier."""
    return any(fnmatch.fnmatch(name, pattern) for pattern in policy.get("never_delete_windows", []))


def pinned_window_patterns(out_root: Path, policy: dict) -> list[str]:
    """Patterns that hold a window against whole-tree reclaim.

    Two sources: `pinned_windows` in the policy, and the untracked hold file `{out}/runtime/pinned_windows.txt` (one
    glob per line, `#` comments) that a release/research run writes while it still needs a cut. Measured 2026-12-30:
    `space_guard` deleted `out/windows/aeon-2026-12-28` (733 MiB) at 08:10:21Z while the Round-2 recent6 cuts were in
    use; a name list in a tracked file cannot be owned by the run that needs the tree, so the hold file is the
    prevention half (raise the window high-watermark and the age floor are the other half).
    """
    patterns = list(policy.get("pinned_windows", []) or [])
    path = out_root / "runtime" / "pinned_windows.txt"
    try:
        for line in path.read_text(encoding="utf-8").splitlines():
            line = line.split("#", 1)[0].strip()
            if line:
                patterns.append(line)
    except OSError:
        pass
    return patterns


def pinned_window(name: str, out_root: Path, policy: dict) -> bool:
    return any(fnmatch.fnmatch(name, pattern) for pattern in pinned_window_patterns(out_root, policy))


def is_whole_tree_kind(kind: str) -> bool:
    """True for the whole-directory actions: window, window-emergency, research-heavy, research-emergency."""
    return kind.startswith("window") or kind.startswith("research-")


def is_heavy_name(name: str, policy: dict) -> bool:
    if any(fnmatch.fnmatch(name, pattern) for pattern in policy.get("keep_names", [])):
        return False
    return any(fnmatch.fnmatch(name, pattern) for pattern in policy.get("heavy_names", []))


def alloc_bytes(path: Path) -> int:
    """Allocated bytes (st_blocks), not apparent size: sparse files and VHDX only free what they hold."""
    try:
        return path.stat().st_blocks * 512
    except OSError:
        return 0


def tree_alloc(path: Path) -> int:
    if not path.exists():
        return 0
    if path.is_file():
        return alloc_bytes(path)
    total = 0
    for base, _dirs, files in os.walk(path, followlinks=False):
        for name in files:
            total += alloc_bytes(Path(base) / name)
    return total


@dataclass
class TreeInfo:
    """One tree's allocated/apparent bytes, newest file mtime, and whether it holds a policy-protected path."""
    alloc: int = 0
    apparent: int = 0
    newest: float = 0.0
    protected_content: bool = False


def _tree_info(path: Path, policy: dict) -> TreeInfo:
    """Walk a whole-tree reclaim candidate once: size, age and protected descendants (e.g. `lat250`).

    Age is the newest file mtime, matching the run-level rule (`_recent`); directory mtimes are not used because
    creating an old file's parent directory today would make the tree look recent.  An empty directory uses its own
    mtime, so a freshly created empty directory is not reclaimed.  Symlinks are not followed.
    """
    info = TreeInfo()
    try:
        st = path.lstat()
    except OSError:
        return info
    if not path.is_dir() or path.is_symlink():
        info.alloc, info.apparent, info.newest = st.st_blocks * 512, st.st_size, st.st_mtime
        info.protected_content = protected(path, policy)
        return info
    info.newest = 0.0
    info.protected_content = protected(path, policy)
    for base, dirs, files in os.walk(path, followlinks=False):
        base_path = Path(base)
        if protected(base_path, policy):
            info.protected_content = True
        for name in dirs:
            if protected(base_path / name, policy):
                info.protected_content = True
        for name in files:
            child = base_path / name
            try:
                st = child.lstat()
            except OSError:
                continue
            info.alloc += st.st_blocks * 512
            info.apparent += st.st_size
            if st.st_mtime > info.newest:
                info.newest = st.st_mtime
            if protected(child, policy):
                info.protected_content = True
    if info.newest == 0.0:
        info.newest = st.st_mtime  # an empty directory: use its own mtime so a fresh empty dir is not reclaimed
    return info


def free_gb(path: str | Path) -> float | None:
    try:
        usage = shutil.disk_usage(path)
        return round(usage.free / 1e9, 1)
    except OSError:
        return None


def vhdx_info(policy: dict) -> dict:
    matches = sorted(Path("/").glob(policy.get("vhdx_glob", "").lstrip("/"))) if policy.get("vhdx_glob") else []
    if not matches:
        return {"path": None, "alloc_gb": None, "apparent_gb": None}
    vhdx = matches[0]
    try:
        st = vhdx.stat()
        return {"path": str(vhdx), "alloc_gb": round(st.st_blocks * 512 / 1e9, 1),
                "apparent_gb": round(st.st_size / 1e9, 1)}
    except OSError:
        return {"path": str(vhdx), "alloc_gb": None, "apparent_gb": None}


def snapshot(policy: dict, c_override: float | None = None) -> dict:
    c_free = c_override if c_override is not None else free_gb("/mnt/c")
    try:
        wsl = shutil.disk_usage("/")
        wsl_free, wsl_used = round(wsl.free / 1e9, 1), round(wsl.used / 1e9, 1)
    except OSError:
        wsl_free = wsl_used = None
    vhdx = vhdx_info(policy)
    level = level_of(c_free, policy)
    # `free_gb` is decimal GB, while `df -h` prints GiB: 72.5 GB here is 67.5 GiB there. Report both so the owner's
    # "C > 70G" (`df`) and the guard's thresholds (decimal GB) cannot be read as a disagreement.
    c_free_gib = round(c_free * 1e9 / (1024 ** 3), 1) if c_free is not None else None
    return {"ts": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "c_free_gb": c_free,
            "c_free_gib": c_free_gib,
            "wsl_free_gb": wsl_free, "wsl_used_gb": wsl_used, "vhdx_alloc_gb": vhdx["alloc_gb"],
            "vhdx_apparent_gb": vhdx["apparent_gb"], "vhdx": vhdx["path"], "level": level}


def level_of(c_free: float | None, policy: dict) -> str:
    """The guard level, aligned with `ensure`: >= ok, warn below ok, stop below warn, emergency below emergency.

    With the 2026-12-28 thresholds (ok 80, warn 60, stop_heavy 40, emergency 25): >= 80 ok, 60-80 warn, 25-60 stop,
    < 25 emergency.  `stop_heavy` is the heavy-run hard floor used by `ensure`; the level's "stop" band starts at
    `warn`, because a heavy run is already refused below `warn` (60 GB).
    """
    t = policy["thresholds_gb"]
    if c_free is None:
        return "unknown"
    if c_free < t["emergency"]:
        return "emergency"
    if c_free < t["warn"]:
        return "stop"
    if c_free < t["ok"]:
        return "warn"
    return "ok"


def top_consumers(policy: dict, limit: int = 8) -> list[dict]:
    """The largest directories under the output/cuts/window roots and the data root (actual allocated bytes)."""
    targets = [Path(policy["_out"]), Path(policy["_out"]) / "windows", Path(policy["_out"]) / "cuts",
               Path(policy["_data"]) / "v2" / "crypto", Path(policy["_repo"]) / "out"]
    rows = []
    for target in targets:
        if not target.exists():
            continue
        try:
            proc = subprocess.run(["du", "-xk", "--max-depth=1", str(target)], capture_output=True, text=True,
                                  timeout=25)
        except (OSError, subprocess.SubprocessError):
            continue
        for line in proc.stdout.splitlines():
            parts = line.split("\t", 1)
            if len(parts) != 2:
                continue
            try:
                kb = int(parts[0])
            except ValueError:
                continue
            path = parts[1].strip()
            if path == str(target):
                continue
            rows.append({"path": path, "gb": round(kb / 1024 / 1024, 1)})
    best: dict[str, dict] = {}
    for row in rows:
        if row["path"] not in best or row["gb"] > best[row["path"]]["gb"]:
            best[row["path"]] = row
    return sorted(best.values(), key=lambda r: r["gb"], reverse=True)[:limit]


def active_paths(out_root: Path, repo_out: Path, extra_roots: list[Path] | None = None) -> list[Path]:
    """Absolute paths a live process holds (cwd, argv, open fds) under the managed roots."""
    result: set[Path] = set()
    roots = [str(out_root), str(repo_out)] + [str(root) for root in (extra_roots or [])]
    for proc in Path("/proc").iterdir():
        if not proc.name.isdigit():
            continue
        pid = int(proc.name)
        if pid == os.getpid():
            continue
        candidates: list[str] = []
        try:
            raw = (proc / "cmdline").read_bytes().replace(b"\0", b" ").decode("utf-8", "replace")
            candidates += raw.split()
            candidates.append(os.readlink(proc / "cwd"))
        except OSError:
            pass
        for entry in ("fd",):
            try:
                for fd in (proc / entry).iterdir():
                    try:
                        target = os.readlink(fd)
                    except OSError:
                        continue
                    if target.startswith("/"):
                        candidates.append(target)
            except OSError:
                pass
        for arg in candidates:
            try:
                path = Path(arg)
                if not path.is_absolute():
                    continue
                path = path.resolve(strict=False)
                text = str(path)
                # Strictly *under* a managed root, never the root itself: a parent shell whose argv names the bare
                # output root (a dry-run's `--out-root`, a `du` of the tree) must not mark every window active.
                if any(text.startswith(r + "/") for r in roots):
                    result.add(path)
            except OSError:
                continue
    return sorted(result)


def _under_any(path: Path, roots: list[Path]) -> bool:
    text = str(path)
    return any(text == str(root) or text.startswith(str(root) + "/") for root in roots)


def _run_roots(out_root: Path, policy: dict, exclude: list[Path] | None = None) -> list[Path]:
    windows = out_root / "windows"
    if not windows.is_dir():
        return []
    found: list[Path] = []
    for window in sorted(p for p in windows.iterdir() if p.is_dir()):
        if (exclude and _under_any(window, exclude)) or protected_window(window.name, policy) \
                or protected(window, policy):
            continue
        for base, dirs, _files in os.walk(window, followlinks=False):
            base_path = Path(base)
            dirs[:] = [d for d in dirs if not protected(base_path / d, policy)]
            if base_path.name == "runs" or base_path.name.startswith("runs_"):
                for child in sorted(base_path.iterdir()):
                    if child.is_dir() and not protected(child, policy):
                        found.append(child)
    return found


@dataclass
class Action:
    path: str
    kind: str
    reason: str
    bytes_alloc: int
    bytes_apparent: int


@dataclass
class Plan:
    actions: list[Action] = field(default_factory=list)
    skipped: list[str] = field(default_factory=list)
    freed_alloc: int = 0
    freed_apparent: int = 0

    def add(self, path: Path, kind: str, reason: str, alloc: int | None = None,
            apparent: int | None = None) -> None:
        if alloc is None:
            a = alloc_bytes(path)
            if path.is_dir() and not path.is_symlink():
                a = tree_alloc(path)
            try:
                apparent = path.stat().st_size
            except OSError:
                apparent = 0
        else:
            a = alloc
            if apparent is None:
                try:
                    apparent = path.stat().st_size
                except OSError:
                    apparent = 0
        self.actions.append(Action(str(path), kind, reason, a, apparent))
        self.freed_alloc += a
        self.freed_apparent += apparent


def _recent(path: Path, cutoff: float) -> bool:
    try:
        return path.stat().st_mtime > cutoff
    except OSError:
        return True


def _under_active(path: Path, active: list[Path]) -> bool:
    text = str(path)
    return any(str(a) == text or str(a).startswith(text + "/") or text.startswith(str(a) + "/") for a in active)


@dataclass
class WholeCandidate:
    path: Path
    kind: str
    reason: str
    alloc: int
    apparent: int
    newest: float


def _whole_reclaim_candidates(repo: Path, out_root: Path, c_free_gb: float | None, active: list[Path],
                              policy: dict, plan: Plan) -> list[WholeCandidate]:
    """Old closed whole trees eligible for reclaim, before the target budget is applied.

    Normal tier (C_free >= emergency_reclaim_below_gb): unprotected `out/windows/<name>` dirs older than
    `whole_window_age_days`, plus `research_heavy_globs` dirs older than the same age.
    Emergency tier (C_free < emergency_reclaim_below_gb): additionally, windows protected by `protect_windows` or
    containing protected paths (`lat250`) older than `emergency_protected_age_days`; the never-delete windows stay
    excluded in every tier.  `c_free_gb is None` disables whole-tree reclaim: an unreadable C: is not a reason to
    delete a tree.
    """
    if c_free_gb is None:
        plan.skipped.append("whole-tree reclaim skipped: C: free unreadable")
        return []
    thresholds = policy["thresholds_gb"]
    # Whole-tree reclaim has its own high-watermark: the 80 GB `reclaim_below` also lets ordinary logs/cuts be
    # pruned, but deleting a research window is irreversible evidence loss while the machine still has tens of GB
    # free. 2026-12-30 08:10:21Z: C_free 75.0 GB (69.8 GiB) was below 80 GB and `aeon-2026-12-28` was deleted; the
    # owner's 10:20 HKT rule (no 70G disk gate; disk must not veto or delete research evidence) puts whole-tree
    # reclaim below a separate floor. Set whole_window_reclaim_below_gb in the policy; default keeps reclaim_below.
    window_below = float(policy.get("whole_window_reclaim_below_gb", thresholds.get("reclaim_below", 80)))
    if c_free_gb >= window_below:
        plan.skipped.append(
            f"whole-tree reclaim skipped: C_free {c_free_gb}GB >= {window_below:g}GB whole-window high-watermark")
        return []
    emergency_below = float(policy.get("emergency_reclaim_below_gb", 35))
    emergency = c_free_gb < emergency_below
    normal_age = float(policy.get("whole_window_age_days", 7.0)) * 86400
    emergency_age = float(policy.get("emergency_protected_age_days", 7.0)) * 86400
    now = time.time()
    candidates: list[WholeCandidate] = []

    def add_candidate(path: Path, protected_tree: bool, info: TreeInfo, kind_prefix: str,
                      label: str) -> None:
        if info.alloc <= 0:
            plan.skipped.append(f"empty whole-tree candidate {path}")
            return
        if protected_tree:
            if not emergency:
                plan.skipped.append(f"protected whole-tree candidate {path}")
                return
            if now - info.newest < emergency_age:
                plan.skipped.append(f"protected whole-tree candidate too young for emergency {path}")
                return
            kind = f"{kind_prefix}-emergency"
            reason = (f"{label} older than {emergency_age / 86400:g}d, reclaimed in C: emergency "
                      f"(C_free {c_free_gb}GB < {emergency_below:g}GB)")
        else:
            if now - info.newest < normal_age:
                plan.skipped.append(f"recent whole-tree candidate {path}")
                return
            kind = kind_prefix
            reason = (f"{label} older than {normal_age / 86400:g}d; C_free {c_free_gb}GB below "
                      f"{thresholds.get('reclaim_below', 80)}GB high-watermark")
        if _under_active(path, active):
            plan.skipped.append(f"active whole-tree candidate {path}")
            return
        candidates.append(WholeCandidate(path, kind, reason, info.alloc, info.apparent, info.newest))

    windows = out_root / "windows"
    if windows.is_dir():
        for window in sorted(p for p in windows.iterdir() if p.is_dir()):
            name = window.name
            if never_delete_window(name, policy):
                plan.skipped.append(f"never-delete window {name}")
                continue
            if pinned_window(name, out_root, policy):
                plan.skipped.append(f"pinned window {name}")
                continue
            protected_tree = protected_window(name, policy) or protected(window, policy)
            if protected_tree and not emergency:
                plan.skipped.append(f"protected window {name}")
                continue
            if protected_tree and _under_active(window, active):
                plan.skipped.append(f"active window {name}")
                continue
            info = _tree_info(window, policy)
            # `lat250` (and any custom protect glob under the window) makes the tree protected even when its name is
            # not in protect_windows: immune in the normal tier, emergency-eligible only when old enough.
            protected_tree = protected_tree or info.protected_content
            add_candidate(window, protected_tree, info, "window", "old closed window directory")

    seen: set[str] = set()
    for pattern in policy.get("research_heavy_globs", []) or []:
        for match in sorted(glob.glob(expand_pattern(pattern, policy))):
            path = Path(match)
            if str(path) in seen or not path.is_dir() or path.is_symlink():
                continue
            seen.add(str(path))
            protected_tree = protected(path, policy)
            if protected_tree and not emergency:
                plan.skipped.append(f"protected research tree {path}")
                continue
            info = _tree_info(path, policy)
            protected_tree = protected_tree or info.protected_content
            add_candidate(path, protected_tree, info, "research-heavy", "old research heavy replay directory")
    return candidates


def collect_plan(repo: Path, out_root: Path, data_root: Path, tmp_root: Path, policy: dict,
                 apply_mode: bool = False, c_free_gb: float | None = None) -> Plan:
    plan = Plan()
    now = time.time()
    age_cutoff = now - float(policy.get("age_hours", 3.0)) * 3600
    partial_cutoff = now - 1.0 * 3600
    active = active_paths(out_root, repo / "out", [repo / "research"])
    min_heavy = int(float(policy.get("min_heavy_mb", 5)) * 1024 * 1024)
    keep = policy.get("keep_names", [])

    # 0. Whole old closed run directories: when C: is below the high-watermark, oldest-first until the target free
    #    space or no candidate.  The never-delete windows and the emergency tier are enforced in the helper.
    whole_candidates = _whole_reclaim_candidates(repo, out_root, c_free_gb, active, policy, plan)
    selected_paths: list[Path] = []
    if whole_candidates:
        need = max(0.0, (float(policy.get("reclaim_target_gb", 100)) - float(c_free_gb)) * 1e9)
        freed = 0
        for candidate in sorted(whole_candidates, key=lambda c: (c.newest, str(c.path))):
            if freed >= need:
                break
            plan.add(candidate.path, candidate.kind, candidate.reason, alloc=candidate.alloc,
                     apparent=candidate.apparent)
            selected_paths.append(candidate.path)
            freed += candidate.alloc

    # 1. Completed runs: prune heavy orders/logs inside run directories, keeping tables/reports/arms JSON/fills.
    for run_root in _run_roots(out_root, policy, exclude=selected_paths):
        if protected(run_root, policy) or _under_active(run_root, active):
            plan.skipped.append(f"active/protected run {run_root}")
            continue
        files = []
        newest = 0.0
        for base, _dirs, names in os.walk(run_root, followlinks=False):
            for name in names:
                path = Path(base) / name
                if path.is_symlink():
                    continue
                try:
                    newest = max(newest, path.stat().st_mtime)
                    files.append(path)
                except OSError:
                    continue
        if newest > now - float(policy.get("active_minutes", 15)) * 60:
            plan.skipped.append(f"recent run {run_root}")
            continue
        for path in files:
            if protected(path, policy):
                continue
            name = path.name
            if any(fnmatch.fnmatch(name, pattern) for pattern in keep):
                continue
            if not is_heavy_name(name, policy):
                continue
            try:
                st = path.stat()
            except OSError:
                continue
            threshold = partial_cutoff if name.endswith((".tmp", ".part", ".partial", ".inprogress")) else age_cutoff
            if st.st_mtime > threshold:
                continue
            if st.st_size < min_heavy and not name.endswith((".tmp", ".part", ".partial", ".inprogress")):
                continue
            plan.add(path, "run-heavy", "completed run heavy orders/log; tables/reports/arms JSON kept")

    # 2. Stale partial directories (named in-progress) outside protected windows.
    if policy.get("prune_partial_dirs", True):
        windows = out_root / "windows"
        if windows.is_dir():
            for window in windows.iterdir():
                if not window.is_dir() or protected_window(window.name, policy) or protected(window, policy):
                    continue
                if _under_any(window, selected_paths):
                    continue
                for base, dirs, _files in os.walk(window, followlinks=False):
                    base_path = Path(base)
                    dirs[:] = [d for d in dirs if not protected(base_path / d, policy)]
                    for name in list(dirs):
                        path = base_path / name
                        if _under_any(path, selected_paths):
                            dirs.remove(name)
                            continue
                        if name in ("runs", "runs_prefix") or name.startswith("runs_"):
                            continue
                        if any(tag in name.lower() for tag in ("partial", ".tmp", "_tmp", "inprogress")):
                            if _recent(path, partial_cutoff) or _under_active(path, active):
                                continue
                            if tree_alloc(path) > 0:
                                plan.add(path, "partial-dir", "stale partial/incomplete run directory")
                            dirs.remove(name)

    # 3. Closed-line scan cuts (universe scans, 2026-12-13); protected cuts stay out by policy.
    scan = out_root / "cuts" / "scan"
    if policy.get("prune_scan_cuts", True) and scan.is_dir() and not protected(scan, policy):
        scan_cutoff = now - float(policy.get("scan_cut_age_days", 3)) * 86400
        for base, _dirs, names in os.walk(scan, followlinks=False):
            for name in names:
                path = Path(base) / name
                if path.is_symlink() or protected(path, policy) or _under_any(path, selected_paths):
                    continue
                try:
                    st = path.stat()
                except OSError:
                    continue
                if st.st_mtime <= scan_cutoff:
                    plan.add(path, "scan-cut", "closed-line scan cut cache older than retention")

    # 4. Stale linked-worktree build directories (branch merged into main, clean, not in use).
    if policy.get("prune_stale_worktree_builds", True):
        repo_out = repo / "out"
        for candidate in sorted(repo_out.iterdir()) if repo_out.is_dir() else []:
            if candidate.name == "build" or not candidate.is_dir() or not (candidate / ".git").exists():
                continue
            build = candidate / "out" / "build"
            # Check the build directory itself as well as the worktree root: a protect pattern like
            # `{repo}/out/deployc1work/**` matches the children and not the worktree directory, so before
            # 2026-12-24 the candidate was planned and then refused at delete time ("protected at delete time"),
            # which made every timer tick exit 1 (282/295 actions from 12-21 to 12-24 carried that failure).
            if protected(candidate, policy) or protected(build, policy) or _under_active(candidate, active) \
                    or _under_any(candidate, selected_paths):
                plan.skipped.append(f"active/protected worktree {candidate}")
                continue
            if not build.is_dir() or _recent(build, age_cutoff):
                continue
            try:
                clean = subprocess.run(["git", "-C", str(candidate), "status", "--porcelain"],
                                       capture_output=True, text=True, timeout=10).stdout.strip() == ""
                merged = subprocess.run(["git", "-C", str(candidate), "merge-base", "--is-ancestor", "HEAD", "main"],
                                        capture_output=True, timeout=10).returncode == 0
            except (OSError, subprocess.SubprocessError):
                clean = merged = False
            if clean and merged:
                plan.add(build, "worktree-build", "stale merged worktree build directory")

    # 5. Small tmp/partial files under the scratch root.
    if tmp_root.is_dir():
        for base, _dirs, names in os.walk(tmp_root, followlinks=False):
            for name in names:
                path = Path(base) / name
                if path.suffix in (".tmp", ".part", ".partial") and not protected(path, policy) \
                        and not _under_any(path, selected_paths):
                    if not _recent(path, age_cutoff):
                        plan.add(path, "tmp", "stale scratch file")
    return plan


def remove_path(path: Path) -> bool:
    try:
        if path.is_dir() and not path.is_symlink():
            shutil.rmtree(path)
        else:
            path.unlink(missing_ok=True)
        return True
    except OSError:
        return False


def apply_plan(plan: Plan, out_root: Path, policy: dict, log) -> dict:
    removed, failed, freed = 0, [], 0
    runtime = out_root / "runtime"
    runtime.mkdir(parents=True, exist_ok=True)
    repo = Path(policy["_repo"])
    stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    manifest = runtime / f"space_guard_actions-{stamp}.json"
    rows = []
    for action in plan.actions:
        path = Path(action.path)
        whole_window = action.kind.startswith("window")
        if protected(path, policy):
            failed.append({"path": str(path), "error": "protected at delete time"})
            continue
        # Current/active lines are never reclaimed, even in the emergency tier; re-read the policy name lists here
        # because the plan may have been built before a policy edit or a symlinked rename.
        if whole_window and never_delete_window(path.name, policy):
            failed.append({"path": str(path), "error": "never-delete window at delete time"})
            continue
        # A pin written while the plan was being built (or a policy edit) holds the window at delete time too.
        if whole_window and pinned_window(path.name, out_root, policy):
            failed.append({"path": str(path), "error": "pinned window at delete time"})
            continue
        if action.kind == "window" and protected_window(path.name, policy):
            failed.append({"path": str(path), "error": "protected window at delete time"})
            continue
        # Re-check active/open before every delete: a run may have started during the scan.  The scan covers the
        # output roots and `research/` for the well-scoped research heavy globs.
        if _under_active(path, active_paths(out_root, repo / "out", [repo / "research"])):
            failed.append({"path": str(path), "error": "became active"})
            continue
        if remove_path(path):
            removed += 1
            freed += action.bytes_alloc
            rows.append({"path": action.path, "kind": action.kind, "reason": action.reason,
                         "bytes_alloc": action.bytes_alloc, "bytes_apparent": action.bytes_apparent})
            log(f"space deleted {action.kind} {action.bytes_alloc}B {action.path}")
        else:
            failed.append({"path": str(path), "error": "remove failed"})
    payload = {"ts": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "removed": removed,
               "freed_alloc_bytes": freed, "failed": failed, "deleted": rows}
    try:
        manifest.write_text(json.dumps(payload, indent=1) + "\n", encoding="utf-8")
    except OSError as error:
        log(f"space WARN could not write manifest {manifest}: {error}")
    return {"removed": removed, "freed_alloc": freed, "failed": failed, "manifest": str(manifest)}


def run_poly_reclaim(repo: Path, apply_mode: bool, log) -> str:
    script = repo / "research" / "polymarket_capture" / "space_guard.sh"
    if not script.exists():
        return "poly reclaim: research lane absent"
    if not apply_mode:
        return "poly reclaim: dry run (not invoked)"
    try:
        proc = subprocess.run(["bash", str(script), "reclaim"], cwd=str(repo), capture_output=True, text=True,
                              timeout=180)
    except (OSError, subprocess.SubprocessError) as error:
        return f"poly reclaim: failed ({error})"
    tail = (proc.stdout.strip().splitlines() or [""])[-1]
    return f"poly reclaim: exit={proc.returncode} {tail}"


def _log_line(out_root: Path, text: str, echo: bool = True) -> None:
    import re
    line = f"space {text}" if re.match(r"^\d{4}-\d{2}-\d{2}T", text) else f"space {snapshot_ts()} {text}"
    try:
        runtime = out_root / "runtime"
        runtime.mkdir(parents=True, exist_ok=True)
        rotate_log(runtime / LOG_NAME)
        with open(runtime / LOG_NAME, "a", encoding="utf-8") as handle:
            handle.write(line + "\n")
    except OSError:
        pass
    if echo:
        print(line)


def snapshot_ts() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def _alert_text(snap: dict, policy: dict, action_note: str, top: list[dict], test: bool = False) -> str:
    lines = []
    if test:
        lines.append("ToyQuant SPACE GUARD TEST ALERT (this is a delivery test, not a disk emergency)")
    else:
        lines.append(f"ToyQuant SPACE ALERT [{snap['level'].upper()}] C: free {snap['c_free_gb']} GB "
                     f"(floor: warn < {policy['thresholds_gb']['warn']}, stop heavy < "
                     f"{policy['thresholds_gb']['stop_heavy']}, emergency < {policy['thresholds_gb']['emergency']})")
    lines += [f"time: {snap['ts']}",
              f"C: free {snap['c_free_gb']} GB; WSL used {snap['wsl_used_gb']} GB / free {snap['wsl_free_gb']} GB; "
              f"VHDX allocated {snap['vhdx_alloc_gb']} GB vs apparent {snap['vhdx_apparent_gb']} GB",
              f"action: {action_note}"]
    if top:
        lines.append("top consumers:")
        lines += [f"  {row['gb']:>6.1f} GB  {row['path']}" for row in top]
    lines += ["",
              "automatic reclaim runs every 5 min via toyquant-space-guard.timer; heavy runs should be started with:",
              "  bash tools/ops/run_guarded.sh --heavy -- <command>",
              "manual look: python3 tools/ops/space_guard.py status --top",
              f"log: {policy['_out']}/runtime/{LOG_NAME}",
              "The WSL VHDX is sparse with discard; freeing blocks returns C: space without a manual compact."]
    return "\n".join(lines) + "\n"


def _desktop_dir(policy: dict, override: str | None) -> Path | None:
    if override:
        path = Path(override)
        path.mkdir(parents=True, exist_ok=True)
        return path
    # An empty pattern means "no Desktop channel": `Path.glob("")` raises in Python 3.14, so return before
    # globbing (2026-12-24: the desktop was disabled by emptying the policy key and the guard died on it).
    pattern = (policy.get("windows_desktop_glob") or "").strip()
    if not pattern:
        return None
    for candidate in sorted(Path("/").glob(pattern.lstrip("/"))):
        if candidate.is_dir():
            try:
                probe = candidate / ".toyquant_space_probe"
                probe.write_text("probe\n", encoding="utf-8")
                probe.unlink(missing_ok=True)
                return candidate
            except OSError:
                continue
    return None


def _popup(text: str, log, no_popup: bool) -> str:
    if no_popup:
        return "popup skipped"
    powershell = Path("/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe")
    if not powershell.exists():
        return "popup unavailable (no powershell)"
    title = "ToyQuant disk space"
    body = text.replace("\r", "").replace("\n", " | ")
    body = "".join(ch if 32 <= ord(ch) < 127 else "?" for ch in body)[:900]
    script = (
        "Add-Type -AssemblyName System.Windows.Forms; Add-Type -AssemblyName System.Drawing; "
        "$n = New-Object System.Windows.Forms.NotifyIcon; "
        "$n.Icon = [System.Drawing.SystemIcons]::Warning; $n.Visible = $true; "
        f"$n.ShowBalloonTip(15000, '{title}', \"{body}\", [System.Windows.Forms.ToolTipIcon]::Warning); "
        "Start-Sleep -Seconds 3; $n.Dispose()"
    )
    try:
        proc = subprocess.run([str(powershell), "-NoProfile", "-Sta", "-Command", script],
                              capture_output=True, text=True, timeout=20)
    except (OSError, subprocess.SubprocessError) as error:
        return f"popup failed ({error})"
    if proc.returncode != 0:
        return f"popup failed (exit {proc.returncode})"
    return "popup shown"


def _mail(text: str, repo: Path) -> str:
    try:
        if not (repo / "deploy" / "notify.py").exists():
            return "mail not configured"
        deploy = str(repo / "deploy")
        if deploy not in sys.path:
            sys.path.insert(0, deploy)
        import notify  # type: ignore
        settings = notify.load_settings()
        if not settings.get("SMTP_HOST") or not settings.get("NOTIFY_TO"):
            return "mail not configured"
        subject = "ToyQuant SPACE ALERT -- C: free below floor"
        result = notify.send(subject, text, settings)
        return result
    except Exception as error:  # noqa: BLE001 - an alert must never crash the guard
        return f"mail failed ({error})"


def send_alert(snap: dict, policy: dict, action_note: str, top: list[dict], out_root: Path, repo: Path,
               log, test: bool = False, force: bool = False, desktop_override: str | None = None,
               no_popup: bool = False) -> dict:
    """Deliver one alert: Desktop file + Windows balloon + archive + optional mail, with cooldown.

    Automatic space management is silent (owner decision 2026-12-28): `alerts_enabled: false` in the policy suppresses
    every automatic delivery, even when a caller passes `--alert`.  `test=True` is the explicit manual `--test-alert`
    path and still exercises delivery.
    """
    if not test and not policy.get("alerts_enabled", True):
        log(f"ALERT suppressed level={snap['level']} c_free={snap['c_free_gb']}GB: alerts disabled by policy "
            "(silent space management; no mail/desktop)")
        return {"delivered": False, "channels": [], "text": "", "note": "alerts disabled by policy"}
    runtime = out_root / "runtime"
    runtime.mkdir(parents=True, exist_ok=True)
    state_path = runtime / STATE_NAME
    try:
        state = json.loads(state_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        state = {}
    now = time.time()
    last = float(state.get("last_alert_epoch", 0))
    last_level = state.get("last_alert_level", "")
    level = "test" if test else snap["level"]
    deliver = test or force or level in ("warn", "stop", "emergency")
    if deliver and not test and not force and level == last_level and now - last < ALERT_COOLDOWN_S:
        deliver = False
        note = f"alert suppressed by {ALERT_COOLDOWN_S}s cooldown (last {last_level})"
    else:
        note = ""
    text = _alert_text(snap, policy, action_note, top, test=test)
    desktop = _desktop_dir(policy, desktop_override)
    channels = []
    status_file = desktop / ("ToyQuant_SPACE_ALERT_TEST.txt" if test else "ToyQuant_SPACE_STATUS.txt") if desktop else None
    if desktop:
        try:
            if test:
                (desktop / "ToyQuant_SPACE_ALERT_TEST.txt").write_text(text, encoding="utf-8")
                channels.append(f"desktop-test:{desktop / 'ToyQuant_SPACE_ALERT_TEST.txt'}")
            else:
                (desktop / "ToyQuant_SPACE_STATUS.txt").write_text(text, encoding="utf-8")
                alert_file = desktop / "ToyQuant_SPACE_ALERT.txt"
                if deliver:
                    alert_file.write_text(text, encoding="utf-8")
                    channels.append(f"desktop-alert:{alert_file}")
                elif not deliver and not alert_file.exists():
                    pass
                if level == "ok" and alert_file.exists():
                    alert_file.unlink(missing_ok=True)
                    channels.append("desktop-alert-cleared")
        except OSError as error:
            channels.append(f"desktop failed ({error})")
    if deliver and not note:
        channels.append(_popup(text, log, no_popup))
        channels.append(_mail(text, repo))
        try:
            with open(runtime / ALERT_ARCHIVE, "a", encoding="utf-8") as handle:
                handle.write(json.dumps({"ts": snap["ts"], "level": level, "c_free_gb": snap["c_free_gb"],
                                         "channels": channels, "message": text}, ensure_ascii=False) + "\n")
        except OSError:
            pass
        state.update({"last_alert_epoch": now, "last_alert_level": level})
        try:
            state_path.write_text(json.dumps(state, indent=1) + "\n", encoding="utf-8")
        except OSError:
            pass
    if test or deliver:
        log(f"ALERT level={level} c_free={snap['c_free_gb']}GB channels={'; '.join(channels) or 'none'}"
            + (f" ({note})" if note else ""))
    return {"delivered": bool(deliver and not note), "channels": channels, "text": text, "note": note}


def rotate_log(path: Path, limit: int = LOG_ROTATE_BYTES) -> bool:
    """Keep one old generation of a guard log: over `limit`, move it to `<name>.1` (replacing the previous one)."""
    try:
        if path.is_file() and path.stat().st_size > limit:
            os.replace(path, path.with_name(path.name + ".1"))
            return True
    except OSError:
        pass
    return False


def rotate_guard_logs(out_root: Path) -> None:
    """Bound the two logs the guard owns. Called at the start of a pass (the timer log is the unit's stdout append, so
    rotating it before any line is printed keeps the new generation clean)."""
    runtime = out_root / "runtime"
    rotate_log(runtime / LOG_NAME)
    rotate_log(runtime / TIMER_LOG_NAME)


def write_log_line(out_root: Path, snap: dict, extra: str = "", echo: bool = True) -> None:
    gib = f" ({snap['c_free_gib']}GiB)" if snap.get("c_free_gib") is not None else ""
    _log_line(out_root,
              f"{snap['ts']}: C_free={snap['c_free_gb']}GB{gib} WSL_free={snap['wsl_free_gb']}GB "
              f"WSL_used={snap['wsl_used_gb']}GB vhdx_alloc={snap['vhdx_alloc_gb']}G "
              f"vhdx_apparent={snap['vhdx_apparent_gb']}G level={snap['level']}"
              + (f" {extra}" if extra else ""), echo=echo)


def _lock(out_root: Path):
    import fcntl
    runtime = out_root / "runtime"
    runtime.mkdir(parents=True, exist_ok=True)
    handle = open(runtime / "space_guard.lock", "w", encoding="utf-8")
    try:
        fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        handle.close()
        return None
    return handle


def cmd_status(args, policy, out_root, repo, data_root, tmp_root) -> int:
    snap = snapshot(policy)
    top = top_consumers(policy) if args.top else []
    write_log_line(out_root, snap, "status", echo=not args.json)
    if args.json:
        print(json.dumps({"snapshot": snap, "top": top}, indent=1))
    elif top:
        for row in top:
            print(f"  {row['gb']:>6.1f} GB  {row['path']}")
    return 0


def _print_plan(plan: Plan, out_root: Path) -> None:
    for action in plan.actions:
        print(f"  would delete {action.bytes_alloc / 1e9:7.2f} GB [{action.kind}] {action.path}")
    print(f"plan: {len(plan.actions)} action(s), {plan.freed_alloc / 1e9:.2f} GB allocated "
          f"({plan.freed_apparent / 1e9:.2f} GB apparent); protected/active skips: {len(plan.skipped)}")


def cmd_reclaim(args, policy, out_root, repo, data_root, tmp_root) -> int:
    lock = _lock(out_root)
    if lock is None:
        print("space_guard: another reclaim is running; skipping")
        return 0
    try:
        before = snapshot(policy, args.c_free_override_gb)
        write_log_line(out_root, before, "reclaim-start")
        poly_note = run_poly_reclaim(repo, bool(args.apply), lambda text: _log_line(out_root, text))
        if poly_note:
            _log_line(out_root, poly_note)
        # The whole-window budget uses C: free measured after the poly reclaim has run (a dry run runs none), so the
        # target is not overshot by space poly already returned.
        plan_snap = snapshot(policy, args.c_free_override_gb) if args.apply else before
        plan = collect_plan(repo, out_root, data_root, tmp_root, policy, apply_mode=bool(args.apply),
                            c_free_gb=plan_snap["c_free_gb"])
        whole = sum(1 for action in plan.actions if is_whole_tree_kind(action.kind))
        _print_plan(plan, out_root)
        plan_note = (f"actions={len(plan.actions)} whole={whole} C_free_plan={plan_snap['c_free_gb']}GB "
                     f"target={policy.get('reclaim_target_gb', 100)}GB")
        if not args.apply:
            after = snapshot(policy, args.c_free_override_gb)
            write_log_line(out_root, after, f"reclaim-dry-run would_free={plan.freed_alloc / 1e9:.2f}GB {plan_note}")
            print("space_guard: dry run -- pass --apply to delete")
            return 0
        result = apply_plan(plan, out_root, policy, lambda text: _log_line(out_root, text))
        after = snapshot(policy, args.c_free_override_gb)
        delta_c = (round(after["c_free_gb"] - before["c_free_gb"], 1)
                   if before["c_free_gb"] is not None and after["c_free_gb"] is not None else None)
        write_log_line(out_root, after,
                       f"reclaim-done removed={result['removed']} freed={result['freed_alloc'] / 1e9:.2f}GB "
                       f"whole={whole} C_delta={delta_c:+}GB poly={poly_note.split(':')[0] if poly_note else 'none'}")
        action_note = (f"reclaimed {result['freed_alloc'] / 1e9:.2f} GB from {result['removed']} path(s) "
                       f"(manifest {result['manifest']}); C: {before['c_free_gb']} -> {after['c_free_gb']} GB; "
                       f"{poly_note}")
        top = top_consumers(policy) if (args.alert and after["level"] != "ok") else []
        if args.alert:
            send_alert(after, policy, action_note, top, out_root, repo, lambda text: _log_line(out_root, text))
        write_log_line(out_root, after, action_note)
        return 0 if not result["failed"] else 1
    finally:
        lock.close()


def cmd_ensure(args, policy, out_root, repo, data_root, tmp_root) -> int:
    # A floor check before a heavy run: reclaim first when below the reclaim trigger, unless told not to.  This
    # automatic reclaim is silent (`alert=False`): the wrapper's stdout and space_guard.log carry the verdict, and no
    # mail/desktop/balloon is sent (owner requirement 2026-12-28).
    snap = snapshot(policy, args.c_free_override_gb)
    before = snap
    if not args.no_reclaim and snap["c_free_gb"] is not None and snap["c_free_gb"] < policy["thresholds_gb"]["reclaim_below"]:
        cmd_reclaim(argparse.Namespace(apply=True, alert=False, c_free_override_gb=args.c_free_override_gb,
                                       no_poly=False), policy, out_root, repo, data_root, tmp_root)
        snap = snapshot(policy, args.c_free_override_gb)
    heavy = args.heavy
    c = snap["c_free_gb"]
    t = policy["thresholds_gb"]
    if c is None:
        print("space_guard: C: free is unreadable; refusing heavy work")
        return 30
    if c >= t["ok"]:
        print(f"space_guard: OK C_free={c}GB (>= {t['ok']}GB); proceed")
        return 0
    if c >= t["warn"]:
        print(f"space_guard: WARN C_free={c}GB ({t['warn']}-{t['ok']}GB); proceed with caution")
        return 10
    if heavy and c >= t["stop_heavy"]:
        print(f"space_guard: STOP C_free={c}GB (< {t['warn']}GB warn floor); heavy run refused")
        return 20
    if not heavy and c >= t["stop_heavy"]:
        print(f"space_guard: WARN C_free={c}GB; light work may proceed, heavy runs should wait")
        return 10
    if c >= t["emergency"]:
        print(f"space_guard: STOP C_free={c}GB (< {t['stop_heavy']}GB); heavy run refused")
        return 20 if heavy else 30
    print(f"space_guard: EMERGENCY C_free={c}GB (< {t['emergency']}GB); all heavy work refused")
    return 30


def cmd_test_alert(args, policy, out_root, repo, data_root, tmp_root) -> int:
    snap = snapshot(policy, args.c_free_override_gb)
    if args.c_free_override_gb is not None:
        snap["level"] = level_of(args.c_free_override_gb, policy)
    snap["ts"] = snapshot_ts()
    top = top_consumers(policy) if args.top else []
    note = "delivery test only; no prune was run"
    result = send_alert(snap, policy, note, top, out_root, repo, lambda text: _log_line(out_root, text),
                        test=True, force=True, desktop_override=args.desktop_dir, no_popup=args.no_popup)
    write_log_line(out_root, snap, "alert-test " + "; ".join(result["channels"]))
    print(result["text"])
    return 0


def _write_file(path: Path, content: str, old_hours: float = 24) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    stamp = time.time() - old_hours * 3600
    os.utime(path, (stamp, stamp))


def self_test() -> int:
    import tempfile
    tmp = Path(tempfile.mkdtemp(prefix="tq_space_guard_"))
    children: list[subprocess.Popen] = []

    def spawn(args: list[str], cwd: Path) -> subprocess.Popen:
        proc = subprocess.Popen(args, cwd=str(cwd), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        children.append(proc)
        return proc

    def wait_ready(proc: subprocess.Popen, predicate, label: str) -> None:
        deadline = time.time() + 8.0
        while time.time() < deadline:
            try:
                if predicate():
                    return
            except OSError:
                pass
            time.sleep(0.05)
        raise AssertionError(f"active test process for {label} did not become visible")

    def base_policy(protect_windows: list[str]) -> dict:
        return {
            "thresholds_gb": {"ok": 80, "warn": 60, "stop_heavy": 40, "emergency": 25, "reclaim_below": 80},
            "reclaim_target_gb": 100,
            "whole_window_age_days": 2.0,
            "emergency_reclaim_below_gb": 35,
            "emergency_protected_age_days": 7.0,
            "age_hours": 1, "active_minutes": 15, "min_heavy_mb": 0.00001, "scan_cut_age_days": 1,
            "protect_windows": protect_windows,
            "never_delete_windows": ["p3-*", "poly-*", "okx-iteration-screening"],
            "research_heavy_globs": ["{repo}/research/iteration_*/P1/up_profit",
                                     "{repo}/research/iteration_*/P1/trend_gate",
                                     "{repo}/research/iteration_*/P1/volref",
                                     "{repo}/research/iteration_*/P1/multiwindow"],
            "protect": ["{repo}/out/runtime/**", "{repo}/out/build/**", "{out}/runtime/**", "{out}/jobs/**",
                        "{out}/cuts/up-live-full/**", "{out}/cuts/poly/**", "{data}/**"],
            "heavy_names": DEFAULT_POLICY["heavy_names"], "keep_names": DEFAULT_POLICY["keep_names"],
            "prune_scan_cuts": True, "prune_stale_worktree_builds": True,
            "alerts_enabled": False, "windows_desktop_glob": "",
        }

    def load_pol(name: str, repo: Path, out_root: Path, data_root: Path, tmp_root: Path, policy: dict) -> dict:
        path = tmp / f"{name}.policy.json"
        path.write_text(json.dumps(policy), encoding="utf-8")
        return load_policy(path, None, repo, out_root, data_root, tmp_root)

    def ensure_rc(pol: dict, out_root: Path, repo: Path, data_root: Path, tmp_root: Path, c_free: float,
                  heavy: bool = True, no_reclaim: bool = True) -> int:
        return cmd_ensure(argparse.Namespace(heavy=heavy, no_reclaim=no_reclaim, c_free_override_gb=c_free),
                          pol, out_root, repo, data_root, tmp_root)

    try:
        # 0. The tracked policy contract.  These are the values the 2026-12-28 silent-guard decision names; a drift
        #    here is a guard that silently stops protecting C:.
        tracked = json.loads(POLICY_FILE.read_text(encoding="utf-8"))
        thresholds = tracked["thresholds_gb"]
        assert (thresholds["ok"], thresholds["warn"], thresholds["stop_heavy"], thresholds["emergency"],
                thresholds["reclaim_below"]) == (80, 60, 40, 25, 80), thresholds
        assert tracked.get("reclaim_target_gb") == 100, tracked.get("reclaim_target_gb")
        # 2026-12-30 (R3 draft): whole-tree reclaim has its own 50 GB high-watermark and a 7-day age floor, and a
        # policy or runtime pin holds a window; the 80 GB log threshold must not delete a research window at ~70 GiB.
        assert tracked.get("whole_window_age_days") == 7.0
        assert tracked.get("whole_window_reclaim_below_gb") == 50
        assert "aeon-2026-12-28" in tracked.get("pinned_windows", [])
        assert tracked.get("emergency_reclaim_below_gb") == 35
        assert tracked.get("emergency_protected_age_days") == 7.0
        assert tracked.get("alerts_enabled") is False
        assert tracked.get("windows_desktop_glob") == ""
        for pattern in ("p3-*", "poly-*", "okx-iteration-screening",
                        "aeon-*", "up-*", "nes-*", "pi-*"):
            assert pattern in tracked["protect_windows"], pattern
            assert pattern in tracked["never_delete_windows"], pattern
        assert "aeon-2026-12-28" in tracked.get("pinned_windows", []), tracked.get("pinned_windows")
        for protected_root in ("{out}/runtime/**", "{out}/jobs/**", "{out}/cuts/up-live-full/**",
                               "{out}/cuts/poly/**", "{data}/**"):
            assert protected_root in tracked["protect"], protected_root
        assert len(tracked.get("research_heavy_globs", [])) == 4

        # ---- Scenario A: file-level reclaim, protected roots, thresholds, silence and the manual test alert ----
        repo, out_root, data_root, tmp_root, desktop = (tmp / "a_repo", tmp / "a_out", tmp / "a_data",
                                                         tmp / "a_tmp", tmp / "a_Desktop")
        for path in (repo, out_root, data_root, tmp_root, desktop, out_root / "runtime"):
            path.mkdir(parents=True, exist_ok=True)
        policy_a = base_policy(["protected", "okx-archetypes", "poly-*", "p3-*", "okx-iteration-screening"])
        policy_a["protect"].append("{repo}/out/protectedwork/**")
        pol_a = load_pol("a", repo, out_root, data_root, tmp_root, policy_a)
        # Old closed run: heavy orders/log pruned, table/report/arms/fills kept.
        closed = out_root / "windows" / "closed" / "runs" / "A" / "2026-01-01"
        for name in ("orders_orders.csv", "log.txt", "trades_table.csv", "report.md", "arms.json", "fills.csv"):
            _write_file(closed / name, name + "\n" * 100, old_hours=24)
        # Recent run: kept regardless of name.
        recent_run = out_root / "windows" / "closed" / "runs" / "B" / "2026-01-01"
        _write_file(recent_run / "orders_orders.csv", "x", old_hours=0)
        # Protected window and lat250: kept even when old.
        protected_run = out_root / "windows" / "protected" / "runs" / "C" / "2026-01-01"
        _write_file(protected_run / "log.txt", "x", old_hours=24)
        lat = out_root / "windows" / "closed" / "runs" / "L" / "lat250" / "2026-01-01"
        _write_file(lat / "orders_orders.csv", "x", old_hours=24)
        # Scan cuts: old deleted, recent and protected kept.
        _write_file(out_root / "cuts" / "scan" / "old.jsonl", "x", old_hours=48)
        _write_file(out_root / "cuts" / "scan" / "new.jsonl", "x", old_hours=0)
        _write_file(out_root / "cuts" / "up-live-full" / "old.jsonl", "x", old_hours=48)
        _write_file(out_root / "cuts" / "poly" / "old.jsonl", "x", old_hours=48)
        _write_file(data_root / "v2" / "crypto" / "old.bin", "x", old_hours=48)
        # A well-scoped old P1 heavy replay dir and the report beside it: neither is touched while C: is healthy.
        up_profit_a = repo / "research" / "iteration_2026-01-01" / "P1" / "up_profit"
        _write_file(up_profit_a / "heavy.csv", "x" * 1024, old_hours=72)
        _write_file(up_profit_a.parent / "REPORT.md", "report\n", old_hours=72)
        # A stale worktree build under a protected tree is skipped, never planned-then-refused: the pre-2026-12-24
        # guard added `deployc1work/out/build` and then failed on it at delete time, exiting 1 every timer tick.
        protected_worktree = repo / "out" / "protectedwork"
        _write_file(protected_worktree / "out" / "build" / "CMakeCache.txt", "x", old_hours=24)
        (protected_worktree / ".git").mkdir(parents=True, exist_ok=True)
        plan = collect_plan(repo, out_root, data_root, tmp_root, pol_a, c_free_gb=90.0)
        names = {Path(a.path).name for a in plan.actions}
        assert "orders_orders.csv" in names and "log.txt" in names and "old.jsonl" in names, names
        assert "trades_table.csv" not in names and "report.md" not in names and "arms.json" not in names, names
        assert "fills.csv" not in names and "new.jsonl" not in names and "old.bin" not in names, names
        assert "heavy.csv" not in names, names
        assert not any("protected" in a.path for a in plan.actions), [a.path for a in plan.actions]
        assert not any("lat250" in a.path for a in plan.actions), [a.path for a in plan.actions]
        assert not any("protectedwork" in a.path for a in plan.actions), [a.path for a in plan.actions]
        assert not any("/B/" in a.path for a in plan.actions), [a.path for a in plan.actions]
        assert not any(is_whole_tree_kind(a.kind) for a in plan.actions), \
            [a.path for a in plan.actions]
        # Dry run deletes nothing; apply deletes the planned files only.
        assert cmd_reclaim(argparse.Namespace(apply=False, alert=False, c_free_override_gb=90.0, no_poly=True),
                           pol_a, out_root, repo, data_root, tmp_root) == 0
        assert (closed / "orders_orders.csv").exists(), "dry run deleted"
        assert cmd_reclaim(argparse.Namespace(apply=True, alert=False, c_free_override_gb=90.0, no_poly=True),
                           pol_a, out_root, repo, data_root, tmp_root) == 0
        assert not (closed / "orders_orders.csv").exists() and not (closed / "log.txt").exists()
        assert (closed / "trades_table.csv").exists() and (closed / "report.md").exists()
        assert (closed / "arms.json").exists() and (closed / "fills.csv").exists()
        assert (protected_run / "log.txt").exists() and (lat / "orders_orders.csv").exists()
        assert (out_root / "cuts" / "scan" / "new.jsonl").exists()
        assert not (out_root / "cuts" / "scan" / "old.jsonl").exists()
        assert (out_root / "cuts" / "up-live-full" / "old.jsonl").exists()
        assert (out_root / "cuts" / "poly" / "old.jsonl").exists()
        assert (data_root / "v2" / "crypto" / "old.bin").exists()
        assert (up_profit_a / "heavy.csv").exists() and (up_profit_a.parent / "REPORT.md").exists()
        # Thresholds and the wrapper contract: OK 0, WARN 10, STOP 20, EMERGENCY 30 (heavy), and light work.
        for c_free, expected in ((90.0, 0), (80.0, 0), (79.9, 10), (70.0, 10), (60.0, 10), (59.9, 20), (50.0, 20),
                                 (40.0, 20), (39.9, 20), (30.0, 20), (25.0, 20), (24.9, 30), (12.0, 30)):
            rc = ensure_rc(pol_a, out_root, repo, data_root, tmp_root, c_free)
            assert rc == expected, (c_free, rc, expected)
        for c_free, expected in ((70.0, 10), (59.9, 10), (50.0, 10), (39.9, 30), (30.0, 30), (20.0, 30)):
            rc = ensure_rc(pol_a, out_root, repo, data_root, tmp_root, c_free, heavy=False)
            assert rc == expected, ("light", c_free, rc, expected)
        for c_free, expected in ((95.0, "ok"), (80.0, "ok"), (79.9, "warn"), (60.0, "warn"), (59.9, "stop"),
                                 (40.0, "stop"), (25.0, "stop"), (24.9, "emergency")):
            assert level_of(c_free, pol_a) == expected, (c_free, level_of(c_free, pol_a), expected)
        assert level_of(None, pol_a) == "unknown"
        # Silence: the policy's alerts_enabled false suppresses an automatic alert even when forced; no archive row,
        # no desktop file.  Then the explicit manual --test-alert still exercises delivery.
        snap = snapshot(pol_a, 20.0)
        silent = send_alert(snap, pol_a, "simulated automatic alert under silent policy", [], out_root, repo,
                            lambda text: _log_line(out_root, text), force=True)
        assert silent["delivered"] is False and silent["note"] == "alerts disabled by policy", silent
        assert not (out_root / "runtime" / ALERT_ARCHIVE).exists()
        assert not list(desktop.iterdir())
        rc = cmd_test_alert(argparse.Namespace(c_free_override_gb=12.0, desktop_dir=str(desktop), no_popup=True,
                                               top=False), pol_a, out_root, repo, data_root, tmp_root)
        assert rc == 0
        # An empty windows_desktop_glob means no Desktop channel (and must not crash Path.glob in Python 3.14).
        pol_nod = dict(pol_a)
        pol_nod["windows_desktop_glob"] = ""
        assert _desktop_dir(pol_nod, None) is None
        alert_file = desktop / "ToyQuant_SPACE_ALERT_TEST.txt"
        assert alert_file.exists() and "TEST ALERT" in alert_file.read_text(encoding="utf-8")
        assert "C: free 12.0 GB" in alert_file.read_text(encoding="utf-8")
        assert (out_root / "runtime" / ALERT_ARCHIVE).exists()
        for child in children:
            child.terminate()

        # ---- Scenario B: whole-window reclaim, oldest-first to target, protected/never-delete/active skips ----
        repo, out_root, data_root, tmp_root = (tmp / "b_repo", tmp / "b_out", tmp / "b_data", tmp / "b_tmp")
        for path in (repo, out_root, data_root, tmp_root, out_root / "runtime"):
            path.mkdir(parents=True, exist_ok=True)
        policy_b = base_policy(["protected", "okx-archetypes", "p3-*", "poly-*", "okx-iteration-screening"])
        policy_b["protect"].append("{repo}/out/protectedwork/**")

        def make_window(name: str, size_mb: int, age_hours: float, lat: bool = False) -> Path:
            window = out_root / "windows" / name
            _write_file(window / "data.bin", "x" * (size_mb * 1024 * 1024), old_hours=age_hours)
            if lat:
                _write_file(window / "runs" / "x" / "lat250" / "heavy.bin", "x" * 1024, old_hours=age_hours)
            return window

        up_profit = repo / "research" / "iteration_2026-01-01" / "P1" / "up_profit"
        _write_file(up_profit / "heavy.csv", "x" * (512 * 1024), old_hours=144)
        _write_file(up_profit.parent / "REPORT.md", "report\n", old_hours=144)
        oldest = make_window("oldest", 1, 120)
        _write_file(oldest / "runs" / "A" / "2026-01-01" / "orders_orders.csv", "x" * 100, old_hours=120)
        _write_file(oldest / "runs" / "A" / "2026-01-01" / "report.md", "x" * 100, old_hours=120)
        second = make_window("second", 2, 96)
        third = make_window("third", 4, 72)
        recent = make_window("recent", 1, 24)
        archetypes = make_window("okx-archetypes", 1, 240, lat=True)
        lat_window = make_window("lat-window", 1, 240, lat=True)
        p3 = make_window("p3-2026-12-28", 1, 240)
        poly = make_window("poly-edge", 1, 240)
        screening = make_window("okx-iteration-screening", 1, 240)
        active_cwd = make_window("active-cwd", 1, 240)
        active_fd = make_window("active-fd", 1, 240)
        held = active_fd / "held.bin"
        _write_file(held, "x" * 1024, old_hours=240)
        child_cwd = spawn([sys.executable, "-c", "import time; time.sleep(120)"], active_cwd)
        wait_ready(child_cwd, lambda: os.readlink(f"/proc/{child_cwd.pid}/cwd") == str(active_cwd), "cwd")
        child_fd = spawn([sys.executable, "-c", "import sys, time; f = open(sys.argv[1]); time.sleep(120)",
                          str(held)], tmp)
        wait_ready(child_fd, lambda: any(os.readlink(p) == str(held)
                                         for p in Path(f"/proc/{child_fd.pid}/fd").iterdir()), "open fd")
        # A process sitting in the bare output root is not using any window: it must not mark every window active
        # (the pre-2026-12-28 active scan took the root itself, so a command naming `--out-root` skipped all reclaim).
        child_root = spawn([sys.executable, "-c", "import time; time.sleep(120)"], out_root)
        wait_ready(child_root, lambda: os.readlink(f"/proc/{child_root.pid}/cwd") == str(out_root), "output root cwd")
        r_size, o_size, s_size = tree_alloc(up_profit), tree_alloc(oldest), tree_alloc(second)
        assert r_size > 0 and o_size > 0 and s_size > 0, (r_size, o_size, s_size)
        need = r_size + o_size + s_size // 2
        policy_b["reclaim_target_gb"] = 79.0 + (need + 4096) / 1e9
        pol_b = load_pol("b", repo, out_root, data_root, tmp_root, policy_b)
        plan_b = collect_plan(repo, out_root, data_root, tmp_root, pol_b, c_free_gb=79.0)
        whole_b = [a for a in plan_b.actions if is_whole_tree_kind(a.kind)]
        assert [a.kind for a in whole_b] == ["research-heavy", "window", "window"], [(a.kind, a.path) for a in whole_b]
        assert [Path(a.path).name for a in whole_b] == ["up_profit", "oldest", "second"], [a.path for a in whole_b]
        assert len(plan_b.actions) == len(whole_b), [a.path for a in plan_b.actions]
        assert plan_b.freed_alloc == r_size + o_size + s_size, (plan_b.freed_alloc, r_size, o_size, s_size)
        kept_b = (third, recent, archetypes, lat_window, p3, poly, screening, active_cwd, active_fd)
        for kept in kept_b:
            assert not any(a.path == str(kept) for a in plan_b.actions), kept
        assert any("active whole-tree candidate" in s for s in plan_b.skipped), plan_b.skipped
        assert any("never-delete window p3-2026-12-28" in s for s in plan_b.skipped), plan_b.skipped
        assert any("protected window okx-archetypes" in s for s in plan_b.skipped), plan_b.skipped
        assert any("protected whole-tree candidate" in s for s in plan_b.skipped), plan_b.skipped
        # At C: free 80 (the high-watermark) no whole tree is selected.
        plan_b80 = collect_plan(repo, out_root, data_root, tmp_root, pol_b, c_free_gb=80.0)
        assert not any(is_whole_tree_kind(a.kind) for a in plan_b80.actions), \
            [a.path for a in plan_b80.actions]
        # Dry run deletes nothing; apply deletes the selected whole trees, their run files included, and nothing else.
        assert cmd_reclaim(argparse.Namespace(apply=False, alert=False, c_free_override_gb=79.0, no_poly=True),
                           pol_b, out_root, repo, data_root, tmp_root) == 0
        for path in (up_profit, oldest, second):
            assert path.exists(), f"dry run deleted {path}"
        assert cmd_reclaim(argparse.Namespace(apply=True, alert=False, c_free_override_gb=79.0, no_poly=True),
                           pol_b, out_root, repo, data_root, tmp_root) == 0
        for path in (up_profit, oldest, second):
            assert not path.exists(), path
        for path in kept_b:
            assert path.exists(), path
        assert (up_profit.parent / "REPORT.md").exists(), "sibling P1 report deleted"
        assert not (out_root / "runtime" / ALERT_ARCHIVE).exists(), "automatic reclaim alerted"
        manifests = sorted((out_root / "runtime").glob("space_guard_actions-*.json"))
        assert manifests, "no actions manifest"
        payload = json.loads(manifests[-1].read_text(encoding="utf-8"))
        assert payload["removed"] == 3 and payload["failed"] == [], payload
        assert [row["kind"] for row in payload["deleted"]] == ["research-heavy", "window", "window"], payload
        log_text = (out_root / "runtime" / "space_guard.log").read_text(encoding="utf-8")
        assert "reclaim-done" in log_text and "whole=3" in log_text, log_text
        assert "space deleted window" in log_text and "space deleted research-heavy" in log_text, log_text
        for child in children:
            child.terminate()

        # ---- Scenario B2 (2026-12-30): the tracked whole-window watermark, 7-day age floor, policy/runtime pins ----
        repo, out_root, data_root, tmp_root = (tmp / "b2_repo", tmp / "b2_out", tmp / "b2_data", tmp / "b2_tmp")
        for path in (repo, out_root, data_root, tmp_root, out_root / "runtime"):
            path.mkdir(parents=True, exist_ok=True)
        policy_b2 = dict(base_policy(["okx-archetypes", "p3-*", "poly-*", "okx-iteration-screening"]))
        policy_b2["whole_window_age_days"] = 7.0
        policy_b2["whole_window_reclaim_below_gb"] = 50
        policy_b2["pinned_windows"] = ["aeon-2026-12-28"]
        pol_b2 = load_pol("b2", repo, out_root, data_root, tmp_root, policy_b2)

        def make_b2(name: str, age_hours: float) -> Path:
            window = out_root / "windows" / name
            _write_file(window / "data.bin", "x" * (1024 * 1024), old_hours=age_hours)
            return window

        aeon = make_b2("aeon-2026-12-28", 120)        # pinned by policy; 5 d old
        old_8d = make_b2("old-8d", 192)               # unpinned, 8 d old -> eligible below 50 GB
        other_5d = make_b2("other-5d", 120)           # unpinned, 5 d old -> under the 7-day floor
        pinned_other = make_b2("pinned-other", 192)   # pinned by the runtime hold file
        (out_root / "runtime" / "pinned_windows.txt").write_text("# release hold\npinned-other\n", encoding="utf-8")
        # C: 75.0 GB (69.8 GiB) -- the 2026-12-30 08:10:21Z state: the 80 GB log threshold is crossed, but the new
        # 50 GB whole-window watermark is not, so NO window is selected.
        plan_b2_75 = collect_plan(repo, out_root, data_root, tmp_root, pol_b2, c_free_gb=75.0)
        assert not any(is_whole_tree_kind(a.kind) for a in plan_b2_75.actions), [a.path for a in plan_b2_75.actions]
        assert any("whole-window high-watermark" in note for note in plan_b2_75.skipped), plan_b2_75.skipped
        # C: 49.0 GB: only the unpinned 8-day-old window; the pinned ones and the 5-day-old one stay.
        plan_b2_49 = collect_plan(repo, out_root, data_root, tmp_root, pol_b2, c_free_gb=49.0)
        whole_b2 = [(a.kind, Path(a.path).name) for a in plan_b2_49.actions if is_whole_tree_kind(a.kind)]
        assert whole_b2 == [("window", "old-8d")], whole_b2
        assert any("pinned window aeon-2026-12-28" in note for note in plan_b2_49.skipped), plan_b2_49.skipped
        assert any("pinned window pinned-other" in note for note in plan_b2_49.skipped), plan_b2_49.skipped
        assert any("recent whole-tree candidate" in note and "other-5d" in note for note in plan_b2_49.skipped), \
            plan_b2_49.skipped
        # A pin written between plan and delete holds the tree at delete time too.
        (out_root / "runtime" / "pinned_windows.txt").write_text("pinned-other\nold-8d\n", encoding="utf-8")
        applied = apply_plan(plan_b2_49, out_root, pol_b2, lambda text: None)
        assert applied["removed"] == 0, applied
        assert any(row.get("error") == "pinned window at delete time" for row in applied["failed"]), applied
        assert aeon.exists() and pinned_other.exists() and other_5d.exists() and old_8d.exists()


        # ---- Scenario B3 (2026-12-30 08:10:21Z exact): the TRACKED policy at C_free 75.0 GB, active research windows ----
        repo, out_root, data_root, tmp_root = (tmp / "b3_repo", tmp / "b3_out", tmp / "b3_data", tmp / "b3_tmp")
        for path in (repo, out_root, data_root, tmp_root, out_root / "runtime"):
            path.mkdir(parents=True, exist_ok=True)
        pol_b3 = load_policy(POLICY_FILE, None, repo, out_root, data_root, tmp_root)

        def b3_window(name: str, age_hours: float, lat: bool = False) -> Path:
            window = out_root / "windows" / name
            _write_file(window / "data.bin", "x" * (1024 * 1024), old_hours=age_hours)
            if lat:
                _write_file(window / "runs" / "x" / "lat250" / "heavy.bin", "x" * 1024, old_hours=age_hours)
            return window

        b3_aeon = b3_window("aeon-2026-12-28", 120)      # 5 d old, active research window
        b3_up = b3_window("up-2026-12-28", 120)
        b3_nes = b3_window("nes-2026-12-28", 120)
        b3_pi = b3_window("pi-2026-12-28", 120)
        b3_old = b3_window("old-8d", 192)                 # 8 d old, unpinned, non-research -> eligible below 50 GB
        b3_hold = b3_window("release-hold-2026-12-28", 192)  # runtime-pinned
        b3_recent = b3_window("recent-1d", 24)
        b3_p3 = b3_window("p3-2026-12-28", 240)
        b3_arch = b3_window("okx-archetypes", 240, lat=True)
        (out_root / "runtime" / "pinned_windows.txt").write_text("# release hold\nrelease-hold-*\n", encoding="utf-8")
        # At 75.0 GB (69.8 GiB) -- the exact 08:10:21Z C_free -- the old 80 GB reclaim runs, the tracked 50 GB
        # whole-window floor does not: NO whole-tree is selected and aeon-2026-12-28 survives.
        plan_b3_75 = collect_plan(repo, out_root, data_root, tmp_root, pol_b3, c_free_gb=75.0)
        assert not any(is_whole_tree_kind(a.kind) for a in plan_b3_75.actions), [a.path for a in plan_b3_75.actions]
        assert any("whole-window high-watermark" in note for note in plan_b3_75.skipped), plan_b3_75.skipped
        # At 49.0 GB only the unpinned 8-day-old non-research window is eligible; active research windows, the pinned
        # window, the 1-day window and the protected/never-delete windows survive.
        plan_b3_49 = collect_plan(repo, out_root, data_root, tmp_root, pol_b3, c_free_gb=49.0)
        whole_b3 = [(a.kind, Path(a.path).name) for a in plan_b3_49.actions if is_whole_tree_kind(a.kind)]
        assert whole_b3 == [("window", "old-8d")], whole_b3
        for name in ("aeon-2026-12-28", "up-2026-12-28", "nes-2026-12-28", "pi-2026-12-28"):
            assert any(f"never-delete window {name}" in note for note in plan_b3_49.skipped), plan_b3_49.skipped
        assert any("pinned window release-hold-2026-12-28" in note for note in plan_b3_49.skipped), plan_b3_49.skipped
        assert any("recent whole-tree candidate" in note and "recent-1d" in note for note in plan_b3_49.skipped), \
            plan_b3_49.skipped
        # Emergency tier (34.9 GB, below 35 GB): old protected okx-archetypes (10 d) becomes eligible, the active
        # research windows stay immune (never-delete), the 1-day window stays young.
        plan_b3_35 = collect_plan(repo, out_root, data_root, tmp_root, pol_b3, c_free_gb=34.9)
        whole_b3_35 = sorted(Path(a.path).name for a in plan_b3_35.actions if is_whole_tree_kind(a.kind))
        assert whole_b3_35 == ["okx-archetypes", "old-8d"], whole_b3_35
        for name in ("aeon-2026-12-28", "up-2026-12-28", "nes-2026-12-28", "pi-2026-12-28", "p3-2026-12-28",
                     "recent-1d", "release-hold-2026-12-28"):
            assert name not in whole_b3_35, (name, whole_b3_35)
        # Apply at 49.0 GB deletes only old-8d; aeon-2026-12-28 and the active research windows stay on disk.
        assert cmd_reclaim(argparse.Namespace(apply=True, alert=False, c_free_override_gb=49.0, no_poly=True),
                           pol_b3, out_root, repo, data_root, tmp_root) == 0
        assert not b3_old.exists(), "old-8d should be reclaimed at 49 GB"
        for kept in (b3_aeon, b3_up, b3_nes, b3_pi, b3_hold, b3_recent, b3_p3, b3_arch):
            assert kept.exists(), f"49 GB reclaim deleted {kept}"
        log_b3 = (out_root / "runtime" / "space_guard.log").read_text(encoding="utf-8")
        deleted_b3 = [ln.split("/")[-1] for ln in log_b3.splitlines() if "deleted window" in ln]
        assert "aeon-2026-12-28" not in deleted_b3 and any("old-8d" in x for x in deleted_b3), log_b3
        for child in children:
            child.terminate()

        # ---- Scenario C: emergency tier and the silent `ensure` reclaim path ----
        repo, out_root, data_root, tmp_root = (tmp / "c_repo", tmp / "c_out", tmp / "c_data", tmp / "c_tmp")
        for path in (repo, out_root, data_root, tmp_root, out_root / "runtime"):
            path.mkdir(parents=True, exist_ok=True)
        policy_c = base_policy(["okx-archetypes", "okx-p0-hardcode-v2", "okx-mech-fills", "okx-p1-reanchor",
                                "poly-*", "p3-*", "okx-iteration-screening"])
        pol_c = load_pol("c", repo, out_root, data_root, tmp_root, policy_c)

        def emergency_window(name: str, age_hours: float, lat: bool = False) -> Path:
            window = out_root / "windows" / name
            _write_file(window / "data.bin", "x" * (1024 * 1024), old_hours=age_hours)
            if lat:
                _write_file(window / "runs" / "x" / "lat250" / "heavy.bin", "x" * 1024, old_hours=age_hours)
            return window

        old_protected = emergency_window("okx-p0-hardcode-v2", 192)
        young_protected = emergency_window("okx-mech-fills", 72)
        archetypes = emergency_window("okx-archetypes", 192, lat=True)
        old_lat = emergency_window("old-lat", 192, lat=True)
        young_lat = emergency_window("young-lat", 72, lat=True)
        research_lat = repo / "research" / "iteration_2026-01-01" / "P1" / "trend_gate"
        _write_file(research_lat / "runs" / "x" / "lat250" / "heavy.bin", "x" * 1024, old_hours=192)
        _write_file(research_lat.parent / "REPORT_LAT.md", "report\n", old_hours=192)
        old_closed = emergency_window("old-closed", 120)
        recent = emergency_window("recent", 24)
        p3 = emergency_window("p3-2026-12-28", 240)
        poly = emergency_window("poly-edge", 240)
        screening = emergency_window("okx-iteration-screening", 240)
        active_protected = emergency_window("okx-p1-reanchor", 192)
        child_protected = spawn([sys.executable, "-c", "import time; time.sleep(120)"], active_protected)
        wait_ready(child_protected, lambda: os.readlink(f"/proc/{child_protected.pid}/cwd") == str(active_protected),
                   "protected cwd")
        # Not emergency at 40 and at the 35 boundary: only the unprotected old closed window is eligible.
        for c_free in (40.0, 35.0):
            plan_c = collect_plan(repo, out_root, data_root, tmp_root, pol_c, c_free_gb=c_free)
            whole_c = [(a.kind, Path(a.path).name) for a in plan_c.actions
                       if is_whole_tree_kind(a.kind)]
            assert whole_c == [("window", "old-closed")], (c_free, whole_c)
        # Emergency (< 35): old protected windows (> 7d, including archetypes/lat250) join; young protected, the
        # active protected window and every never-delete window stay.
        plan_c = collect_plan(repo, out_root, data_root, tmp_root, pol_c, c_free_gb=34.9)
        got = {(a.kind, Path(a.path).name) for a in plan_c.actions
               if is_whole_tree_kind(a.kind)}
        expected = {("window-emergency", "okx-p0-hardcode-v2"), ("window-emergency", "okx-archetypes"),
                    ("window-emergency", "old-lat"), ("window", "old-closed"),
                    ("research-heavy-emergency", "trend_gate")}
        assert got == expected, got
        for kept in (young_protected, young_lat, recent, p3, poly, screening, active_protected):
            assert not any(a.path == str(kept) for a in plan_c.actions), kept
        assert any("too young for emergency" in s for s in plan_c.skipped), plan_c.skipped
        assert any("active window okx-p1-reanchor" in s for s in plan_c.skipped), plan_c.skipped
        assert any("never-delete window p3-2026-12-28" in s for s in plan_c.skipped), plan_c.skipped
        # `ensure` at emergency triggers the reclaim silently: no archive row, never-delete/active/young kept,
        # the heavy run is refused (rc 20: C: free is still below the 60 GB warn floor).
        rc = ensure_rc(pol_c, out_root, repo, data_root, tmp_root, 34.9, heavy=True, no_reclaim=False)
        assert rc == 20, rc
        for path in (old_protected, archetypes, old_lat, old_closed, research_lat):
            assert not path.exists(), path
        for path in (young_protected, young_lat, recent, p3, poly, screening, active_protected):
            assert path.exists(), path
        assert (research_lat.parent / "REPORT_LAT.md").exists(), "sibling P1 report deleted"
        assert not (out_root / "runtime" / ALERT_ARCHIVE).exists(), "automatic ensure alerted"
        manifests = sorted((out_root / "runtime").glob("space_guard_actions-*.json"))
        assert manifests, "no emergency manifest"
        payload = json.loads(manifests[-1].read_text(encoding="utf-8"))
        assert payload["removed"] == 5 and payload["failed"] == [], payload
        assert sorted(row["kind"] for row in payload["deleted"]) == ["research-heavy-emergency", "window",
                                                                    "window-emergency", "window-emergency",
                                                                    "window-emergency"], payload
        log_text = (out_root / "runtime" / "space_guard.log").read_text(encoding="utf-8")
        assert "reclaim-done" in log_text and "whole=5" in log_text, log_text
        # 2026-12-30: the guard's own logs are bounded (one old generation kept past LOG_ROTATE_BYTES) and C_free is
        # reported in both units: the guard's decimal GB (72.5) and `df`'s GiB (67.5) are the same space, not a
        # disagreement about the 70G red line.
        with tempfile.TemporaryDirectory() as tmp_log:
            log = Path(tmp_log) / "space_guard.log"
            log.write_bytes(b"x" * (LOG_ROTATE_BYTES + 1))
            assert rotate_log(log) and not log.exists() and log.with_name("space_guard.log.1").exists(), "rotation did not roll the log"
            log.write_bytes(b"small")
            assert not rotate_log(log) and log.exists(), "a small log was rotated"
            assert round(72.5 * 1e9 / (1024 ** 3), 1) == 67.5, "the GB/GiB pair moved"
        print("space_guard self-test OK (policy thresholds 80/60/40/25 & target 100 pinned; whole-window 50 GB/7 d/pins; heavy-file pruning and "
              "protected roots; whole-window oldest-first to target with research-heavy, never-delete/protected/"
              "lat250/active skipped; emergency tier >7d with never-delete/active/young kept; ensure codes 0/10/20/30; "
              "silent automatic paths, manual test alert delivered; manifest and space_guard.log written; logs rotated, "
              "C-free reported in GB and GiB)")
        return 0
    finally:
        for proc in children:
            try:
                proc.terminate()
            except OSError:
                pass
        for proc in children:
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        shutil.rmtree(tmp, ignore_errors=True)


def default_paths(args, repo: Path) -> tuple[Path, Path, Path]:
    out_root = Path(args.out_root).expanduser() if args.out_root else roots.out_dir()
    data_root = Path(args.data_root).expanduser() if args.data_root else roots.data_dir()
    tmp_root = Path(args.tmp_root).expanduser() if args.tmp_root else roots.tmp_dir()
    return out_root, data_root, tmp_root


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", nargs="?", choices=("status", "reclaim", "ensure"), default="status")
    ap.add_argument("--apply", action="store_true", help="reclaim: delete (default is a dry run)")
    ap.add_argument("--dry-run", action="store_true", help="reclaim: preview only (the default)")
    ap.add_argument("--alert", dest="alert", action="store_true", default=True,
                    help="send an alert on WARN/STOP/EMERGENCY (default on for apply)")
    ap.add_argument("--no-alert", dest="alert", action="store_false")
    ap.add_argument("--no-poly", action="store_true", help="skip the Polymarket reclaim")
    ap.add_argument("--heavy", action="store_true", default=True, help="ensure: heavy-work thresholds")
    ap.add_argument("--light", dest="heavy", action="store_false", help="ensure: light-work thresholds")
    ap.add_argument("--no-reclaim", action="store_true", help="ensure: only check, do not reclaim")
    ap.add_argument("--c-free-override-gb", type=float, default=None,
                    help="test-only: evaluate thresholds/alerts against this C: free value")
    ap.add_argument("--json", action="store_true", help="status: JSON output")
    ap.add_argument("--top", action="store_true", help="status/alert: include top space consumers")
    ap.add_argument("--test-alert", action="store_true", help="send a test alert through the real delivery path")
    ap.add_argument("--no-popup", action="store_true", help="alert test: skip the Windows balloon")
    ap.add_argument("--desktop-dir", default=None, help="override the Windows Desktop path (tests)")
    ap.add_argument("--policy", default=None, help="policy JSON (default tools/ops/space_guard_policy.json)")
    ap.add_argument("--protect", action="append", default=None, help="extra protect glob for this run (repeatable)")
    ap.add_argument("--repo", default=str(ROOT), help="repository root (tests)")
    ap.add_argument("--out-root", default=None, help="output root override (tests)")
    ap.add_argument("--data-root", default=None, help="data root override (tests)")
    ap.add_argument("--tmp-root", default=None, help="scratch root override (tests)")
    ap.add_argument("--self-test", action="store_true")
    return ap


def main(argv=None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    repo = Path(args.repo).resolve()
    out_root, data_root, tmp_root = default_paths(args, repo)
    policy_path = Path(args.policy) if args.policy else (POLICY_FILE if POLICY_FILE.exists() else None)
    policy = load_policy(policy_path, args.protect, repo, out_root, data_root, tmp_root)
    if args.test_alert:
        return cmd_test_alert(args, policy, out_root, repo, data_root, tmp_root)
    rotate_guard_logs(out_root)
    if args.command == "status":
        return cmd_status(args, policy, out_root, repo, data_root, tmp_root)
    if args.command == "ensure":
        return cmd_ensure(args, policy, out_root, repo, data_root, tmp_root)
    return cmd_reclaim(args, policy, out_root, repo, data_root, tmp_root)


if __name__ == "__main__":
    sys.exit(main())
