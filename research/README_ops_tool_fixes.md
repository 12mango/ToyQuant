# `ops/tool-fixes` — review-only branch (two research-tool defects)

Branch `ops/tool-fixes` from `main` at **`05ff806`**, worktree `out/toolfixwork`. **Not merged, not deployed, not
restarted, not pushed**; the running copies in the main working tree (`auto_p0.sh`, `prep_1222.sh`,
`auto_records.sh`, `auto_analyze_p0.sh`) are untouched. `research/` is git-ignored, so the changed scripts, their
tests and this README are force-added onto the branch; apply them to the main-tree `research/` copies only after
review (and only when no driver is running).

| file (tracked on this branch) | change |
|---|---|
| `research/okx_stepA_audit/clean_day_audit.py` | seat-aware engine-pid detection + `--pids`; legacy `detect_pid` kept as fallback |
| `research/okx_stepA_audit/test_clean_day_audit.py` | 12 stdlib `unittest` cases (stubs the sibling auditors; runs without the ignored tree) |
| `research/okx_c1as10_distscale/auto_p0.sh` | `CUT_READY` (ready only) vs `CUT_BUILDABLE`; early full-cut build for `cut_state=buildable`, behind `run_guarded.sh --heavy` |
| `research/okx_c1as10_distscale/test_auto_p0_gate.sh` | temp-root shell test: buildable builds once, ready/missing do not, READY + done markers intact |

## 1. `clean_day_audit.py`: `--ops journal --seat up` printed other seats' lines

`--ops journal --seat <s>` prints every unit's journal plus a "system context" section that repeats other seats'
lines. `detect_pid` counted `I1/HEARTBEAT/I2` pids over the whole slice and took the most common, so on the 12-21
slice (`full_20261222T0709Z.journal_up.log`) it picked NES pid `1457279`: UP reported `beats=0 I1=1843` (NES's I1)
even though UP's current C1_as10 pid `1571915` owns 735 heartbeats in `-- toyquant-live@up.service`.

Resolution order now (returned as `(current, day, source)` by `resolve_pids`, also exposed as `--pids`):

1. explicit `--pids up=PID[,PID];nes=PID` (bare list applies to both seats);
2. the seat status file's current pid (`-- seat <s> runtime state` → `pid=`, or its `-- toyquant-live@<s>` tail);
3. the **latest** pid inside the journal's `-- toyquant-live@<seat>.service` section (a restarted day has several;
   `day` lists all seat pids in the slice);
4. legacy whole-slice most-common `detect_pid` (old behaviour when neither status nor unit section is available).

`engine_pid_detected` remains the current pid (int); additive JSON fields `engine_pids_audited`, `engine_pids_day`,
`engine_pid_source` and the longer `journal.scope` record the seat scope. CLI flags and the printed summary lines
are unchanged.

Real-slice check (inputs copied under test stamp `toolfix_20261222T0709Z`; existing `full_20261222T0709Z` audit dir
untouched; output in `~/tq-roots/out/windows/okx-stepA-audit/toolfix_20261222T0709Z/`):

| seat | before | after | full-day report (`auto_records/reports/full_day_report_20261221.json`) |
|---|---|---|---|
| UP | pid 1457279, beats=0, I1=1843 (NES's) | pid 1571915, **beats=735**, I1=1044, states quoting 717/blocked 15/paused 2/standby 1 | C1_as10 post-cutover 11:48–24:00: n=735, states identical, quote_age p50 81597 / p90 349498 (identical); geometry `mid_n`=2088 raw I1 lines |
| NES | pid 1457279, beats=1444, I1=1843 | unchanged: pid 1457279, beats=1444, I1=1843 | — |

Reconciliation of 1044 vs 2088: the slice prints each UP `[I1]` line twice (once in `toyquant-live@up.service`, once
in the system-context section); `journal_audit.parse` dedupes by `(pid, body)` → 1044 unique I1 samples. The
full-day report does not dedupe I1 (`geometry.mid_n` = 2088 = 2×1044); heartbeats are printed once and agree at 735.

## 2. `auto_p0.sh`: the early full-cut build never fired for `cut_state=buildable`

`readiness()` set `CUT_READY=int(ready_to_build_cut)`, and `make_segment_cut.inspect_segment` sets
`ready_to_build_cut=true` for **both** `ready` and `buildable`. The gate `ARCHIVE_OK=1 && CUT_READY=0` was therefore
dead code; a buildable cut was only built later inside the matrix stage's `prepare_segment` (auto.log 12-22
07:09:48–07:11:59: `archive=1 cut=buildable(1) tape=missing(0) ready=0`, no build).

`readiness()` now emits `CUT_READY=1` only for `cut_state=ready` and `CUT_BUILDABLE=1` for `cut_state=buildable`;
`do_pass` builds when `ARCHIVE_OK=1 && CUT_BUILDABLE=1 && CUT_READY=0`, logs `BUILD <frame>: ...`, refreshes
readiness, then evaluates `READY` / `run_frame_stages` as before. The build runs in the serial flock loop through
`tools/ops/run_guarded.sh --heavy --` and `full_day_cut` keeps its skip-existing check, so a second pass does not
rebuild; `READY` (`ready_to_run`), stage order and the done-marker protocol are unchanged.

## Run the tests

```bash
# in out/toolfixwork (or any checkout of the branch; the unit test needs no ignored deps)
python3 research/okx_stepA_audit/test_clean_day_audit.py -v
bash -n research/okx_c1as10_distscale/auto_p0.sh
bash research/okx_c1as10_distscale/test_auto_p0_gate.sh
# before/after comparison against another copy (read-only, temp root + temp HOME):
AUTO_P0_SCRIPT=/path/to/old/auto_p0.sh bash research/okx_c1as10_distscale/test_auto_p0_gate.sh
```

Real-slice audit: copy `full_record_{up,nes}_<stamp>.csv`, `full_<stamp>.journal_{up,nes}.log`,
`full_<stamp>.status_{up,nes}.log` to `out/runtime/okx-p0/` as `toolfix_*` (with `record_audit.py` and
`journal_audit.py` beside `clean_day_audit.py`; both are ignored, not on this branch), then
`python3 research/okx_stepA_audit/clean_day_audit.py --label toolfix --stamp <stamp>`.
