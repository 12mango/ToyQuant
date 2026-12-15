# Starting a new session

A fresh conversation must not re-learn the project. This page is the boot card: run the brief, read the handoff, then
open the one file that owns the task. It is short on purpose -- the detail lives beside the thing it explains.

## The boot (about a minute)

1. `bash tools/ops/resume.sh` -- the tree's position (HEAD, origin, dirty), the handoff's state block, the live seats,
   the private lane's newest ledger rows and pages, the queue, and where the numbers are. Read-only, exits nonzero on a
   dirty tree or an open failure.
2. Read `.handoff.md` (it is a card: state, the last round's result, the open items -- not the history).
3. Open this page's task table below and the one file it names. Do not read the tree end to end.
4. Before the first edit, read the matching section of `AGENTS.md` (the working rules) -- a rule paid for by a failure
   keeps its date, sequence and tell.

## Where a task lives

| the task | the owner file | the first command |
|---|---|---|
| how the project works, what a line closes | `docs/MAINLINE.md`, `docs/MAP.md` | read only |
| an alert arrived (mail, failed unit, unexplained restart) | `docs/LIVE_OPS.md` ("When an alert arrives"), `deploy/alert_triage.py` | `bash tools/ops/dispatch_deploy.sh triage` |
| the live seat: deploy, restart, halt, promote a profile | `docs/LIVE_OPS.md` | `tools/ops/dispatch_deploy.sh run` (deploy) |
| one host action (seat render, reload, cleanup, timers, report) | `.github/workflows/ops.yml`'s action list | `tools/ops/dispatch_deploy.sh run --ops <action>` |
| a quality gate | `tools/gate/verify_l2.sh` | `bash .run.sh smoke|code|docs <pages>|fast` |
| the data: what exists, where, how to fetch or repair it | `docs/DATA.md`, `tools/fetch/` | `--skip-existing` fetch, named day range |
| a replay or a window study | `docs/TOOLS.md`, `research/` (ignored lane) | `tools/study/dataset.py`, `replay.py` |
| the research records (ledger, pages, candidates) | `private/docs/research/` (ignored) | `python3 research/ledger.py check` |
| the reviewer bundle and the handoff | `tools/export/push_windows.sh` | the commit hook runs it |
| the browser-free GitHub loop | `tools/ops/dispatch_deploy.sh` | `run`, `status`, `logs --failed` |

## The traps a new session re-learns the hard way

| the trap | the tell |
|---|---|
| a gate is piped into `grep`/`tail` and its status is the filter's | the rule is "run it bare, then read the exit"; re-run bare if in doubt |
| `bash .run.sh <verb>` returns at once | the result is `/tmp/tq/<verb>.exit` and `.out`; absent means still running |
| an unknown engine flag is silently ignored | a run that "tunes" nothing; check the flag against `--help` or the schema (`config/params_schema.yaml`) |
| `out/` is never evidence, `data/` is input | a number quoted from `out/` cannot be re-derived; a moved `data/` breaks every cut |
| the research lane is ignored by git | anything under `private/` or `research/` never enters a commit; docs cannot link it |
| the live binary is frozen unless the owner says otherwise | a `src/` change is committed and gated, and deployed only through `dispatch_deploy.sh` |
| a missing input is an error that names the file | never a table of zeros; a silent skip is a bug |
| a heavy run is detached and closed by its artifact | name the artifact and the resume command before starting it |

## The two lanes

| lane | carries | the rule |
|---|---|---|
| core (tracked) | `src/`, `tests/`, `deploy/`, `tools/`, `config/`, `docs/` | every rule in `AGENTS.md` applies; a change runs its gate and is committed, pushed and synced |
| research (ignored) | `research/` drivers, `private/` records, `out/` artifacts | no maintenance debt; a number a page quotes needs its driver in the tree (promotion to `tools/study/`) |

## When the brief and the handoff disagree

The brief reads the tree and the private files; the handoff is written by the last session. If they disagree, the tree
wins and the handoff is stale -- read `git log -1` and the export manifest, then trust the files over the prose.
