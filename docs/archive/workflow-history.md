# Workflow history

This page is the case file behind `.clinerules`. It records, for each failure that cost a session time, the rule it
produced, the date, the sequence and the numbers, because a rule without its case is re-argued every session.
The rules file carries the rule; this page carries the case. It is public documentation, and nothing here names an
account, a size, a seat or a machine path.

## The two front doors

The rule: both front doors carry the same three parts and neither is a byte-identical copy of the other, because
their media differ.

The published site's home is `docs/index.md`, because `mkdocs.yml` maps `Home` to it, and the repository page is
`README.md`. A reader arrives at one or the other. A change had been made to `README.md`, and the documentation
front door was called done; the review that found it had to visit the published site to see it. The site home has
a navigation tree beside it, so it points at `docs/MAP.md` for the routing table; the repository page has no
navigation, so it carries that table itself. Duplicating what the medium already provides is the redundancy the
rule is about.

## A time named in its zone

The rule: a time is named in its zone, and the host's zone is measured rather than assumed.

The host is *located* in Tokyo and runs `Etc/UTC` (`timedatectl`, measured 2026-11-27), the operator is in Hong
Kong, and the window is named in UTC: 13:30-15:30 = 21:30-23:30 HKT = 22:30-00:30 JST. A daily report keyed on a
host-local `00:15` and a rolling `--since=-24h` mailed nine hours after the close, with the window split across
two reports, and nothing in the tree said which clock it meant. That is why a timer carries `OnCalendar=... UTC`,
a journal read carries `--since=@<epoch> --until=@<epoch> --utc`, and `check_deploy.py`'s thirteenth and
fourteenth rules refuse a timer without a zone and a packaged timer the bootstrap never installs.

The clock a reply names is the one measured in that same breath. Measured twice on 2026-11-30: the session read
`13:29Z` for "close minus two hours" by adding the local offset from memory, then dispatched the close's ledger
at `14:39Z` against a `15:30Z` close -- a full hour early, so the run returned a mid-window snapshot and the reply
had already called it a ledger. A reply that names a time, and any dispatch gated on one, runs `date -u` in the
same command.

## Screening thresholds

The rule: a screening threshold says which of four kinds it is, or it is not a threshold.

The four kinds are physical (a venue's tick, lot size or fee), analytic (a closed-form statistic with its
citation), an exogenous risk boundary the owner declares before the run (`alpha`, the survival leverage `L_max`,
the trial count `N`, the capital base `Cap`), and a power requirement -- the sample a test needs to distinguish
the effect it looks for, which follows from the standard error and the declared `alpha` and is the only honest
form of a fill floor. A number that fits none of the four is an opinion wearing a decimal point: refuse it, and
refuse it whichever of us proposed it -- "it looked right" is not a source.

Two limits travel with the page (`docs/METHODOLOGY_SCREENING.md`, arithmetic in `tools/study/significance.py`).
The funnel's hurdle is `sqrt(1/(T-1))` times the expected maximum of `N` trials, and `N` is the participation
ratio of the trials' correlation matrix (`N_eff = N^2 / sum c_ij^2`), not a count anyone picks: measured
2026-11-29 over 53 series it is **8**, the live window reads DSR **0.456** and fails, and `12:30-14:30` reads
0.961 and passes. A marginal test taken at weight zero admits a negative-Sharpe candidate, which is why the
verdict needs `max(0, rho * SR_P)` and a finite position. The live window's -1.30 skew is **one day**
(2026-11-26, 104 contracts carried into the close while every hour inside it made money), so "this window is
worse" is not what the distribution says.

## A column is read from its writer

The rule: a column's meaning is read from its writer, not from the number's size.

`sweep_summary.py` prints `fills=` and the value is `fills_median` -- a per-day median, not a month's total -- so
a 28-day row can read "28 fills" and hold some 780 of them. Reading that column as a total turned NES's
22-of-28-positive month into "one fill a day" on 2026-11-30, and the same session read `pos=` (also a median) as
a peak and argued about a cap the run never approached. The check is one line:
`grep -n 'median\|sum(' <the tool that printed the line>`.

## The data audit

The rule: `data/` is input, never output, and it is audited rather than remembered.

Seven `Zone.Identifier` sidecars from a browser download sat beside the archives until 2026-11-27.
`python3 tools/fetch/data_inventory.py` classifies every file (symbol, kind, day, size) and reports what a run
would discover the hard way -- a partial download, a day with only one of the two files, the same day in two
layouts, an unreadable gzip, days past the retention -- and it never deletes without `--prune=<rule>`, which
names the rule and prints every path. An orphan is evidence and an old day is an archival decision, so neither is
ever pruned by a script; anything the audit cannot classify is listed for exactly that reason.

## Extend before you create

The rule: extend before you create, and the commit says which file was extended or why none could be.

The tree carries **55 GB of generated material against 6.7 MB of source** (`data/` 42 GB in 1,145 files, `out/`
13 GB in 3,528) with **110 files under `tools/`**. The failure this exists for is measurable: fixing one
mislabelled counter (`post_only`) meant editing **seven pages**, because one fact was written in seven places.

## Editing documents and tables

The rule: a document edit is anchored on a line inside the section, never on the section's first line; a table row
is anchored on the row after it; and a heading is included in the replacement verbatim.

Measured twice on 2026-11-25, both times while inserting a new section in front of an existing one: the anchor
was the old section's opening sentence, the heading went with it, and the damage was only visible on reading the
file back. Earlier in one session, three edits replaced a row's opening text and left two rows merged (the
`docs/TOOLS.md` table twice, and a studies section whose first sentence went with the heading).

Measured again **three times on 2026-11-30**, every one of them while *inserting* a row into a change log
(`docs/ROADMAP.md` twice, `CHANGELOG.md` once -- where the heading went): an insert's old text is the **first line
of the row or section below it**, and quoting only that line's opening is what merges them. And **five more times
the same day**, including three headings that a paragraph replacement ate (`docs/ROADMAP.md` twice -- the L2 card
and the parameter card -- and `CHANGELOG.md` once): a replacement whose old text *is* a heading deletes it, so the
new text must end with that heading verbatim. The region is read back, with `awk -F'|' 'NF!=5'` on the table as
the one-second check that every row still has its columns.

## Registered runs and drivers

The rule: a run's exit status, its driver and its command string are part of the measurement.

Measured 2026-11-28: a column added to a sweep row and not to the tool's `COLUMNS` made every day raise, the tool
exited 1 on its first day, and the driver still echoed `exit=0` -- it printed `$?` without propagating it, so four
arms "succeeded" with a CSV holding one header line each. The tell is an artifact that is present but empty: a CSV
with a header and no rows, a log with a start and no end. The same session, the same class: `submitted` and
`cancels` went into the row dict and not into the CSV's `COLUMNS`, and `DictWriter` raises on an unknown key at
the first day, inside a driver that hid it.

Measured 2026-11-28: the NES cell was launched at 07:22 and `tools/sweep/up_ten_contract_cell.sh` gained
`--debounce=<ms>` four minutes later; bash re-reads a script as it executes, so the shifted lines landed mid-file
and the run's tail died with `line 92: $1: unbound variable` -- at a line that holds a comment in the file being
read, which is the tell. The CSV it had already written was fine, so the run looked broken and was not. And a
chain of runs is stopped at its loop, not at its child: killing one arm's python inside a `for ms in ...` let the
loop start the next arm beside the re-launched job, so two sweeps shared one cuts directory -- the tool's own
refusal names the pid that holds the lock, and that message is how the stray was found.

Measured 2026-11-28: the cell script expanded `BASE="…--advance-debounce-ms=$DEBOUNCE…"` beside
`DEBOUNCE=${DEBOUNCE:-40000}` and parsed `--debounce=<ms>` forty lines later, so the debounce ladder ran one arm
four times -- the four CSVs agreed to the digit, and that is what caught it. A lever that changes nothing on a
moving book is a bug until a one-day two-value smoke shows the flag moving a number (40000 ms fills 51 times,
250 ms 168).

Measured 2026-11-27: a cell described by reference -- "the frozen ten-contract cell with `--settle-residual`" --
spent a session finding that the two flags which make it the recorded cell are `--extra-layers=1` and
`--settle-slippage-ticks=1`; the previous driver lived in `/tmp`, one wipe from gone.

## Gate tiers and their costs

The rule: match the check to what changed, and treat the full gate as a commit-time cost rather than a per-edit
one.

Measured on 2026-11-16 with nothing else running, and these are the numbers the header of `verify_l2.sh` carries:
tier 0 is 3 s, `code` 26 s, `full` 26 s, `asan` 6 s of tests plus 4 s of replay once the sanitizer tree exists
(632 s when it does not), and `fast` 70 s to 1 min 50 s across two runs -- a spread wide enough that the rule is
the range, not a number. Re-measured on 2026-11-25, after the burst section gained two full-day probe runs,
`fast` read 2 min 16 s, 1 min 43 s and 1 min 33 s. A pinned whole-day tool run costs about 15 s of gate by the
tool's own standalone time, so pinning one is a decision about every later commit rather than a free check. The
document half is almost all two pages -- part 3 of the performance history at 65 s and part 4 at 44 s -- so the
whole set costs ~107 s here while a named page costs seconds. Running `fast` after every edit "to be safe" is the
anti-pattern: two minutes to learn nothing about the line just written, and a log long enough to bury the failure
that matters.

Tier 0 exists because a red unit test once passed a gate that only compared replay output. The tiers also refuse a
stale build (2026-11-26, twice in one session): `verify_l2.sh` compares the newest artifact in the build directory
against `src/` and `tests/` and stops with the file names and `run: bash .run.sh build`, because a gate that
judges a binary older than its sources reports a behaviour change that is really a missing build -- which is
exactly how a red tier0 was read as a test defect while it was a test that had never been compiled.

Measured 2026-11-27, six tasks in one session: `fast` ran twice on two of them, and both extra runs were
predictable -- a change under `src/` moved the size table (32,776 to 32,840) and a new tool-owned flag was missing
from the prose lint's allowlist.

## Sizing, units and clocks

The rule: a flag that names its unit is read twice, a per-tick figure is converted before it is quoted, a duration
is added in the clock's unit, and `/tmp` has a size.

Measured 2026-11-25: a five-point grid labelled "0 to 80 ms" was five runs at 0 to 80 us, so every conclusion
drawn from it was about zero latency and the table looked clean because there was no delay in it.
`tools/sweep/okx_maker_baseline.py` now warns below one millisecond.

On 2026-11-25 the profile page, the changelog and two tool docstrings said "one tick is half a basis point" for a
day, because a tick *looks* small. `0.0001` on a `0.19` instrument is **5.2 bps**, not half of one, and the
difference is the whole answer to "can a fee be paid". The venue's own `tickSz` beside the spread in ticks is the
cheap cross-check: `okx_spread_screen.py` reports both, and the two agreed on 5.2 to 5.4 while the prose
disagreed with them both.

Measured 2026-11-28 UTC, four defects of one class, each invisible because every fixture was microseconds or a
hand-set number. The risk bucket divided a millisecond timestamp by a constant 1e6 (148 tokens in a two-hour
window instead of 144,000, which read as "the strategy wants 23 orders a second" when it wanted 1.59).
`MatchingEngine` added `--order-latency-us=<us>` raw, so the cell's "10 ms" arm was ten seconds and its "100 ms"
arm a hundred. The volatility halt divided the same way. And `clock_units_per_second` returned milliseconds for a
*microsecond* epoch (`ts >= 1e11` is true of 1.7e15 too), so every duration on the Deribit sources came out a
thousand times short.

Measured 2026-11-26: a fourteen-symbol, seven-day sweep costs about **1.5 GB of cut a symbol** and filled the
7.7 GB tmpfs, and the two symbols that ran last died with **exit 120 and a completely empty log** -- the
interpreter could not flush its own traceback either. That pair is the tell for a full `/tmp` rather than a
traceback.

## Polling and detached runs

The rule: a heavy run is detached, registered and closed by the tool that consumes its output; polling is a file
read of a new artifact; and a lost completion is read back rather than retyped.

Measured 2026-11-28, when the host restarted and `/tmp/tq` went with it, taking five jobs' logs: a reboot ends
every detached run without a word. The state to avoid is the one the rule was written from -- three fetches and
two sweeps running, each with a log, none of them with a named consumer.

Read with the file tools, write with a redirection, and never wait in the foreground: the shell on this host
loses a command's completion often enough that a `grep` costs a second call to read its redirected output --
dozens of times in one session -- while `read_files` and `search_codebase` are never lost. Two `sleep 150` calls
cost five minutes of wall clock in a session that a single edit would have covered.

Measured 2026-11-23: a live session started from the tool's terminal with `tools/gate/detach.sh` ran to
completion in the background while the tool's shell executed **nothing** for twenty minutes -- the command
printed its log path and returned, and the tool never saw it end, so every later command was dropped. The
session's own numbers were unaffected; only the loop was lost.

Measured 2026-11-17: a `build` that finished in 16 s was reported "still running" for the tool's 300 s budget,
and a bare `git log` was still in `less` hours later, holding `pts/10`.

Measured 2026-11-28: 28 file days of OKX trades moved 7.44 GB in about 70 minutes and 21 depth days moved 210 MB
in about 12, both through `bash tools/gate/detach.sh <name> <seconds> -- …` with **one flushed line per day**
(`flush=True`), so progress was a file read rather than a guess. Two lessons were paid for in that session: the
first 28-day fetch printed nothing until it finished, and a 21-day depth fetch was started while the owner was
waiting for an answer.

Measured 2026-11-25 on this host, deliberately: `seq 1 1000 | sed ...` -- about 10 KB of short lines -- lost its
completion and the tool opened a new terminal, while a single 4000-character line, `sleep 3; echo` and
`sleep 12; echo` all reported normally. The attribution this used to carry -- a `sleep` holding the pty -- was
tested and is **wrong**: the sleeps are fine and the `cat` after them is the leak. That session lost 25
completions and the tool created a terminal per loss (its log reaches `terminal 25`, and `ps` showed fourteen
idle bash processes, each at a prompt with no child), which is exactly what made it read as a wedged shell: the
shell had finished and nothing was holding it. The loss is not limited to big outputs -- two six-line ones went
the same way in the same hour. And an editor-written `docs2.req` was taken while it was still empty, the
daemon's `set --` ran with no arguments, and a bare `status` executed instead of the gate, with no `docs2.out`
to read.

## Queue discipline and artifacts

The rule: a queue row carries the four cells, one heavy job runs at a time, and an artifact's path comes from the
tool's naming rule.

Measured 2026-11-28: the two windows before the ledger existed were read by pasting `[EXECUTION]` and
`[STRATEGY_METRICS]` out of the host's journal, and the number that decided them (`submitted_orders=343`) was
absent, so a session's diagnosis ran on an arithmetic figure of 155,000 that the journal contradicted by a factor
of 450.

Measured 2026-11-29: twenty-two of twenty-six re-records were registered with `--artifact=.../f1_control.csv`
while `up_ten_contract_cell.sh` writes `<arm>.csv`, so every row read `absent` beside an exit of 0 -- the runs
were fine and the registry was wrong, which is the worse way round because it reads as "the queue produced
nothing". The tell to watch for is an artifact column of all `absent` against all-zero exits.

Measured 2026-11-28 UTC on this host -- 8 cores, 15 GB, 6.0 GB free on the 7.7 GB tmpfs -- so the binding
resource is the **tmpfs and not the CPU**. The queue is serial by construction (two sweeps in one cuts directory
is the collision the sweep tool refuses by pid), it runs at `nice 10` so a foreground `fast` is not starved, and
a job whose `--needs-gb=<n>` exceeds what `/tmp` holds is marked `blocked` instead of dying at exit 120 with an
empty log. A foreground gate may run beside it, and a tier0 red that names only `venue_order_session_test` (#23)
while a job is running is the known load-sensitive flake: re-run tier0 alone instead of debugging it.

## The terminal loses a completion

The rule: a command whose completion was not observed is read back from the artifacts, and a terminal that
dropped every later command is left alone rather than typed into.

Measured twice on 2026-11-23 -- once after a live session was typed into the shell, once right after a commit
and a log read -- the tool never saw the last command end, kept waiting for the pty, and **every** command typed
afterwards refused to execute: `bash .run.sh sh ...` printed nothing, and a bare `date > /tmp/x` wrote no file.
The tell is a file the command should have written and did not, so it is checked for with a read rather than a
retype; there is nothing to kill and nothing to retry.

Measured three times on 2026-11-23 (the two above, and one more after a `status` that had succeeded): the shell
integration stops reporting a command's end, the tool waits for the pty, and every later command is dropped while
the work itself runs on. Ruled out by measurement rather than by guess: the pager (the runner exports
`GIT_PAGER=cat`), descriptor inheritance (`run.sh` and `detach.sh` both `setsid` with `</dev/null`), and a stray
child (`ps` showed none in the two cases that were checked). What is left is the completion detector, which the
tree cannot fix. Verified the same day: a `status` request written by an editor rather than a shell executed and
left its log. After an editor restart the daemon is gone (measured 2026-11-25: `bash .run.sh daemon` printed
"started" rather than "refused"), so that one command is the only thing a restart costs.

Measured 2026-11-17: the first command of a session (`git log --oneline -5`) opened `less`, the tool waited its
full 300 s budget, and the pager was still alive when `ps` was read hours later.

The failure the one-bash terminal replaced was a zsh session restored from before the change: oh-my-zsh's prompt
forks subshells and its `[Y/n]` prompt took the first keystroke, so `pgrep` ran as `grep`.

## The one-verb runner

The rule: everything goes through the ignored root runner, one verb at a time, and no pager ever.

On 2026-11-15 a collision between two gates in one tree -- two gates write the same `/tmp` slices and the same
`out/lat` recordings -- produced a `recorder: replaying the recording did not reproduce the run` MISMATCH in one
log and a plain `code OK` in the other, which reads exactly like a real regression.

## A page included in another page

The rule: a page that is also included in another page cannot carry a relative link.

Measured 2026-11-28 UTC, one gate run lost to a link that was correct in the file it was written in:
`docs/L2_FLAGS.md` is inlined into `docs/using/01-getting-started.md`, so a link written for `docs/` is resolved
from `using/` there and `mkdocs build --strict` fails naming the **including** file.

## The handoff copy and the commit

The rule: a commit's path list is derived from `git status`, and a sync is a copy that was checked rather than a
command that ran.

The hook rule exists because of how the previous arrangement failed: it called a script outside the repository
whose default repo was the pre-rename checkout directory, so every commit for ten days wrote
`ERROR: <that directory> is not a git repository` into a log nobody opened and the Drive copy stayed at
`7035823`.

Three commits in one session -- `a99aed0`, `a9b2734`, `07ccb07` -- named their files by hand, missed one each
time, and left a commit that did not build while the gate that approved it was green on the *working tree*: the
includes had moved in the tree and not in the commit.

The hook syncs and pushes as a child of the shell that committed, so the next command typed into that shell kills
it between the manifest and the copy -- observed twice, and what it leaves is an empty `diff.patch` for the change
under review.

Measured 2026-11-28 UTC: `.handoff.md` had grown to **2,989 lines** of per-session blocks, five of them marked
"read this first", and every number in them was already in the tracked documents -- so the history was removed
and the file is **45 lines of state**.

## The publication boundary audit

The rule: a secret, a machine path or a private file that is tracked is a defect, not a preference.

Measured 2026-11-26, when the audit before the boundary table found thirteen machine paths and fifty-one seat
references in tracked files.

## The deploy's four questions

The rule: a deploy answers identity, ordering, failure echo and content, and a deploy that fails twice for the
same reason stops.

Seven deploys failed for seven reasons, and the audit that followed (2026-11-27) found that all seven fit one
frame, written here so the eighth is caught in the tree rather than on the host.

- **Identity** -- the account that writes a file is not the account that reads it. `0640 root:toyquant` written
  by a bootstrap is right; the same file written by hand as `root:root 0640` is a relay whose `EnvironmentFile=`
  fails, and the engine's `-` prefix turns that into silence. The only check that proves it is
  `runuser -u toyquant -- test -r <file>`, which `deploy/preflight.sh` and `deploy/check_health.sh` both run.
- **Ordering** -- `After=` sequences a start and does not prevent one: a unit whose dependency failed still
  starts, so the engine `Requires=` the relay. A check that reads `ss` immediately after `systemctl restart` is a
  race, so both scripts wait for the address with a bound and name the port that never opened; waiting for one
  socket when the engine dials two is the same defect one layer down.
- **Failure echo** -- a check that cannot say *which* port, unit, variable or file failed costs the round trip it
  was written to save. Every message names the thing; `check_health.sh` attaches the failed units' last sixty
  journal lines and `notify.py` mails the same summary, because nobody watches a journal.
- **Content** -- the unit on the host is only as complete as the bundle: every program, unit and template a unit
  names has to be in `deploy.yml`'s package step, or the host runs a unit for a file it never received.

Measured across seven failed deploys in one night: every re-dispatch of the same line cost a round trip and
taught nothing the first log did not already say, because a red deploy is a fact about the tree or the host and
not about the dispatch. The first failure is read (its log names the file, the port, the unit or the variable),
the second is a reproduction with one variable moved, and a third dispatch of the same commit is refused -- today
by the reader saying what would have to differ before it goes out again, and on the host by the
`reverted_release` marker `deploy/rollback.sh` writes and the next deploy reads. The rule is also what makes an
automatic rollback safe: a revert that is immediately re-deployed is a loop with extra steps.

Measured 2026-11-26: the first deploy to a real host crash-looped 35 times and the health check reported
"activating". `-march=native` is a benchmark's flag -- an artifact built on one host and run on another is one
instruction away from `status=4/ILL` -- so the deploy preset sets `TOYQUANT_PORTABLE_BINARY=ON`, and the health
check reads `NRestarts` and `ExecMainStatus`, because systemd's `Failed with result` lines are not severity `err`
and `journalctl -p err` will not show them.

Measured 2026-11-28: the light release path's "install the key" step was copied from the full deploy job without
its `ssh-keyscan` line, so the first config-only dispatch died at `Host key verification failed` inside the
`rsync` -- a red deploy whose cause was one missing line in a copy.

## Guards, units and systemd

The rule: a guard counts what should be running, shell logic lives in a tracked script, and a check that reads a
running process runs after the thing that starts it.

Measured 2026-11-29, preparing the second live seat: `check_health.sh` failed on "one host may run one" and the
live unit's own comment argued the same thing -- both were true of *one instrument* and false of two, so the
first deploy carrying a second seat would have gone red at 13:30 with "two processes run toy_quant". The pattern
is the constant: `-ne 1`, "one host may run one", a socket list written with the first seat's two ports. What
replaced them counts: the number of engines that should be running is `1 + active seat instances`, the relay
count the same, and the addresses come from the unit's own environment through a tracked script rather than from
a line that names seat 1.

Measured 2026-11-27: a regex's `\.` in a unit's Exec line reached bash as a bare dot and every start logged
`Ignoring unknown escape sequences`, while the `$1` and `$)` of a function in the same line depend on two
parsers agreeing about quoting. So a wait, a probe or any other shell logic belongs in a tracked script beside
the unit (`deploy/wait_for_ports.sh`), which `bash -n` and a local run can check; the unit line takes a path and
its arguments.

Measured 2026-11-30: an action branch inlined into `.github/workflows/ops.yml`'s one remote script made *every*
dispatch answer `422 ... Exceeded max expression length 21000` -- `stop` and `flatten` included, so nothing on
the host could be reached -- and the step measured 23,031 characters before the branch and 24,255 after it. An
action's body belongs in a tracked script shipped beside the others (`deploy/record_window.sh`,
`deploy/order_summary.py`), named by `check_deploy.py`'s ops-actions rule.

Measured 2026-11-27, twice: `deploy/preflight.sh` asks whether the relay's two sockets are open, and the workflow
ran it *before* restarting the relay -- on a host the operator had stopped (`ops stop`) there was nothing
listening, so the job failed at the first check and no deploy could bring the host back up:
`preflight: FAIL nothing listens on 127.0.0.1:8765`. The order is now: restart the relay with the unpacked code,
wait for its ports, run the preflight against that relay, restart the engine, then the health check. And a reload
is not proof of a load: `daemon-reload` can miss a unit file written a moment before it (`enable` accepted the
name while `restart` answered `Unit toyquant-relay.service not found`), so `deploy/bootstrap_server.sh` asks
`LoadState` for every unit it installed, retries the reload, and names the one that did not load.

## A report over a window that never opened

The rule: an empty journal is a SKIP, not a failure, and the schedule is what says a seat is expected -- a unit the
manager does not load and a seat with no window timer are named and skipped, never mailed as an ALERT.

Measured 2026-12-03 15:35 UTC: one timer, one window, three mails. The host's seats file still named a seat whose
unit had been removed in the migration to the templated layout, and a seat that carried no start timer at all, so
the report wrapper ran a mail for each. Their journals were empty, every clause the verdict reads came back
`missing`, and the verdict therefore read FAIL -- with a blank net and a blank residual, because there was no
session to read them from: `[ALERT] ... n/a U | residual:n/a | FAIL`, one of them under the same label as the
day's real PASS mail. The row the report wrote for the removed seat is the tell: `sessions=0` with every other
cell blank and `verdict=FAIL` still queued for a mail. The tree's own `daily_report.py` already returns before
compose on a `sessions=0` row (`skipped (no session); row written, no mail`), but the host's deployed copy
predated that guard -- and its release file was absent, so the mail's build slot read `commit n/a` rather than
naming the revision it ran. Two changes landed: the guard stays the first line (an empty journal must return
before compose), and `report_seats.sh` now asks `LoadState` for seat 1's unit and for the seat's window-start
timer before it reports, so a seats file that names a unit the manager does not load is skipped instead of
mailed. The deploy that carries the guard is the fix -- the guard alone had been in the tree since 2026-12-03
and had never reached the host.

## A release path that starts what the host runs

The rule: the release path starts the units the host actually runs, and a guard counts what should be running rather
than asserting one topology.

Measured 2026-12-04 16:43 UTC: a deploy on a host migrated to the templated layout (one unit per seat) failed at
the preflight, not at the build. The activation tried the plain units, which the manager does not load, then
waited on the seat's ports without ever asking any unit to open them; the preflight's sixth check read
`nothing listens on 127.0.0.1:8765` -- the port the host opens for its window -- so the release was rolled back
and latched. The rebuild itself was healthy: the binary, the config and the engine start were green; the red was
a start nobody issued. The activation now reads the seats file, keeps the seats that carry a window-start timer,
starts each one's relay and waits for the ports that seat's env names. A release path written for one topology
has to be re-read when the host moves to another, and the tell is a rollback whose only failing check is a port
no unit was asked to open.

## 2026-12-06 -- the ops channel's three gaps a page would have caught

The dispatcher refused `arm-seat` (its `--seat` allowlist drifted from the workflow's action list), the arm-seat's
preflight needs the relay listeners up so two off-window dispatches failed on `nothing listens on 127.0.0.1:8765`, and
`wait`/`logs` default to `deploy.yml` so a read of an `ops.yml` run first reported an old deploy. The host's verbs,
their preconditions and the launch order now live in `private/docs/research/ops-playbook.md` (read first by a new
session), the allowlist carries every seat-scoped action, and `deploy/ops_remote.sh`'s arm-seat case names the
precondition with the measured tell.


## 2026-12-12: a flag wired at one construction site is inert in the route it was built for

**Sequence.** The exit-side quote floor (`--close-floor-ticks`/`--close-floor-frac`) was added to `AppConfig`, the
strategy's `RiskConfig` clamp, the factory mapping and a unit test. The unit test passed, the code gate passed, and the
pre-registered arm table came back **bit-identical to its reference on all four arms** -- a "null result" that was
actually a dead flag.

**Tell.** `L2MarketMakerBaseConfig` is constructed at two places in `src/app/strategy_factory.cpp`; the wiring was
added to the first only, and the replay's `active_l2` route builds through the second. The unit test constructs the
strategy directly, so it cannot see the missing route.

**Rule.** A new flag is wired at **every** construction site of its config struct, and the smoke that proves it is a
one-day replay whose summary differs from the reference on the flag's own lever (`--close-floor-ticks=200`: trade
reports 240 -> 6). An arm table where every row is bit-identical to the reference is a wiring bug, not a result:
before the gate, count the construction sites.

**The same day's control-plane case** (the running session's own dirty lock degraded the seat through the gate
patrol; the guard's schedule-health check fired on the row boundary before the engine's transition). Its form lives in
`private/docs/research/ops-playbook.md`: a gate evaluated while a seat runs must not read the running session's own
lock, and a schedule boundary is not a stall until its grace has passed.

## 2026-12-15 -- an unattended package upgrade restarted the live sessions, and the alert was the restart

**Sequence.** At 06:25:37Z and 06:25:39Z the operator's phone received two `[ToyQuant OK] ... 启动` mails, from
`toyquant-live@up` and `toyquant-live@nes`. No alarm had been sent: the notify state files and the notify unit journal
were clean for the day. The units' own journals showed both engines cleanly stopped at 06:25:25Z (`[SHUTDOWN]
step=done`, `[WIND-DOWN]` residual 0, dirty lock cleared) and restarted 5 s later; the relays logged the engine's order
channel closing and were restarted in the same `systemctl restart` command. DNA, which had started at 06:00Z, was not
touched.

**Tell.** The unit journal's `Stopping` line names no requester, and no sudo/sshd/logind row exists in the window. The
system journal in the same seconds has `apt-daily-upgrade.service` (started 06:24:25Z, finished 06:26:02Z), a
`PackageKit` activation from `/usr/bin/gdbus call --system --dest org.freedesktop.PackageKit` at 06:25:18Z, and
`/var/log/unattended-upgrades/unattended-upgrades.log` naming a `sudo` upgrade at 06:24:50Z. The host has
`needrestart 3.6-7ubuntu4.6` and `/etc/apt/apt.conf.d/99needrestart` runs `apt-pinvoke -m u`: Ubuntu 24.04's
needrestart restarts affected services automatically after an unattended upgrade. Its own line in
`/var/log/unattended-upgrades/unattended-upgrades-dpkg.log` names the exact set:

    Restarting services...
     systemctl restart toyquant-live@nes.service toyquant-live@up.service toyquant-relay@nes.service toyquant-relay@up.service

UP and NES had been running since 2026-12-13 13:31Z, and the 2026-12-14 08:43Z deploy replaced `/opt/toyquant/toy_quant`
under them without restarting a running session; DNA had started at 06:00Z with the current binary, so needrestart did
not select it. The same hook explains the 12-13 06:25Z DNA alarm: the `libstdc++6`/`gcc-14-base`/`libgcc-s1` upgrade at
06:24:20Z produced `Restarting services... systemctl restart multipathd.service toyquant-live@dna.service
toyquant-live@nes.service toyquant-live@up.service toyquant-relay@nes.service toyquant-relay@up.service`, and
`Job for toyquant-live@dna.service failed because the control process exited with error code` -- its port wait lost the
race with the relay's restart and the unit failed once.

**Rule.** A package upgrade must not restart a trading session. A host-side service that is allowed to restart
`toyquant-*` units is a second scheduler beside the operator's `--ops restart` and the window timer. The exemption is a
tracked drop-in, `deploy/needrestart/toyquant.conf`, installed by the bootstrap into `/etc/needrestart/conf.d/`; it adds
one `override_rc` key (`qr(^toyquant-) => 0`) and keeps the distribution's own entries. `check_deploy` holds the drop-in,
the install and the package step together. The host test is `needrestart -r l`, which applies the override and restarts
nothing (the exempt units land under "Service restarts being deferred"); **`-b` is not the test** -- batch mode prints
`NEEDRESTART-SVC` before `override_rc` is consulted, so it listed all six toyquant units even after the drop-in worked.
For the next unexplained clean stop, `--ops journal --since/--until` reads the notify state, the notify instances, the
control plane and seat units, the sudo/ssh/logind rows, the apt units, the needrestart policy and that `-r l` verdict in
one dispatch -- the ops menu had no time-bounded journal read before this day.

## 2026-12-15 (later) -- alert triage becomes one read-only command over a durable archive

**Measured cost before.** The two 06:25Z start notices above took about 89 minutes from the first reply to the verified
deploy: 10 ops dispatches and 2 deploys, with 67-103 s of local predeploy per read (reject_guard ~46 s and
seat_inventory 17-48 s). The first ~20 minutes went to proving the two mails were start notices, not failure alarms,
because `notify.py` kept only one `.last` epoch per unit and the mailbox was the only record; the rest went to adding
journal reads one hypothesis at a time and finding needrestart's restart list in
`/var/log/unattended-upgrades/unattended-upgrades-dpkg.log` rather than the unit journal, the unattended log or the apt
term log. `--ops journal --since/--until` was built during that investigation; this entry is the follow-up refactor.

**What changed.** (1) `deploy/notify.py` appends every attempted mail -- sent, cooldown-suppressed or unconfigured -- as
one JSON line to `/var/lib/toyquant/notify/alerts.jsonl` (time, event, unit, subject, body, send result), rotating at
4 MiB; the mailbox is no longer the only record. (2) `deploy/alert_triage.py` behind `--ops triage` and
`dispatch_deploy.sh triage` is one read-only dispatch: diagnosis bullets first (start notice vs failure alarm,
package-driven restart and its upgraded packages, whether the needrestart exemption held, failed units, a clean stop with
no package agent), then the evidence (archive, failed units, unattended/needrestart restarts, unit state, recent
stops/starts, the journal tails of the alerted units, `needrestart -r l`); the wrapper saves the block under
`out/runtime/triage-<UTC>.txt`. (3) A read-only dispatch keeps only the static predeploy (~5 s) and skips the host
self-tests; a deploy still runs every self-test. `check_deploy`'s `alert_triage` rule holds the archive, reader, ops
action, dispatch verb, saved report and read-only path together.

**The gate found a second, older defect on the way.** The refactor's `fast` run answered `tier1 MISMATCH` with no
reason: `deploy/window_timers.sh --self-test` had flaked on `printf '%s' "$content" | grep -qx` under `set -o pipefail`.
`grep -q` exits at the first match, the builtin `printf` takes SIGPIPE, and `pipefail` reports 141 for a line that
matched; under load the self-test took the error branch (`the drop-in has no OnCalendar= reset`) and reported a failure
on a correct tree. The same pattern sat in `deploy/preflight.sh` (three checks) and `deploy/reject_guard_seats.sh`
(seven self-test assertions); both now use a here-string, which has no upstream process to kill. `predeploy.sh` gained a
static check refusing any `printf ... | grep -q` in a `pipefail` script, so the class cannot return silently.

**Rule.** An alert is a record, not a mailbox: the first read when a mail or a failed unit arrives is
`dispatch_deploy.sh triage`; `--ops journal --since/--until` is the raw slice behind it; and a future conversation reads
the saved report rather than reconstructing what mailed from `.last` and five logs. The archive starts at this deploy;
earlier mail times remain the `.last` fallback.

## 2026-12-15 -- a deliberate stop is a hold, not a dark seat

**The tell.** `[ToyQuant 🚨] GUARD 异常退出 | 持仓: n/a | code=1` every ten minutes, from 16:40Z through 18:01Z: nine
failures of the guard unit in 81 minutes, five mails under the 900 s cooldown. The triage answer was one line of journal:
`stall: <seat> is scheduled to trade but toyquant-live@<seat> is not active -- the seat is dark`. The seat had been
stopped on purpose about seven minutes earlier (a risk-off on a venue funding change) and stayed flat; its profile was
unchanged, so its schedule still said ACTIVE all day.

**Why the guard was right and the state was missing.** The guard's stall check reads the seat's schedule and its unit
state; an inactive unit against an ACTIVE schedule is exactly the dark-seat fault it exists for (the earlier case: a
seat alive in STANDBY for 21.5 hours with nothing mailed). A stop was a `systemctl stop` and a sentence in the session,
so the only persisted state the guard could see was "scheduled, not running". The alarm repeated because `--ops stop`
had no record of the operator's intent.

**What changed.** `--ops stop --seat <s>` now writes an operator hold beside the seat's configuration
(`/etc/toyquant/stopped-<s>`, UTC timestamp and action) after stopping the pair. `deploy/reject_guard_seats.sh` reads it
only when the unit is down: a held inactive seat is named and skipped (scheduled or in-window), while a held seat that
is somehow active is still checked against its schedule and runtime, and the hold is spent once the unit starts again
(a window-start timer starts a seat with no ops action, so a stale hold must not outlive that start and mask a later
crash). `deploy/start_seat.sh` (the `--ops seat-start` action) and `--ops arm-seat` remove the hold only after the unit
is active, so a failed restart leaves the seat held and the start action reports the failure; `--ops retire-seat` drops
the hold with the seat. The guard's self-test, the
start script's self-test and the retire script's self-test pin the held-inactive, held-active, hold-cleared,
failed-start and retirement cases.

**Rule.** A deliberate stop is a persisted hold, not an absence: the operator's intent is written where the guard that
reads the seat's liveness can see it, and a successful start is what clears it. The hold excuses inactivity, never an
active seat's schedule or runtime disagreement.

## 2026-12-18 -- the rejection guard timed out on its own scan; the timeout alarm borrowed a seat's position field

**The tell.** `[ToyQuant 🚨] GUARD 异常退出 | 持仓: n/a | code=15` at 06:31:06Z and 07:11:04Z; `--ops triage` answered
`toyquant-guard.service: Failed with result 'timeout'`, `Main process exited, code=killed, status=15/TERM`, and the
ticks between them finished in **54-59 s** (06:40:54Z, 06:50:54Z, 07:00:59Z) after consuming **28.0-30.6 s CPU**.
The alert's subject carried a seat-shaped `持仓: n/a` for a control-plane unit, so the mail read like a seat crash.

**Root cause was the guard's own work, not a seat.** `deploy/reject_guard.py` read each active seat's order record
**twice** (a `DictReader` pass for reports, then a second pass for orders). The all-day records had grown for days:
the UP record at 07:15Z was **161,970 rows** (101,841 orders, 40,916 reports, 19,213 cancels; 11 `venue:50013` and 2
`venue:51400` rejects -- no rejection storm). Two passes over UP + NES + DNA at ~30k rows/s was ~28-30 s CPU plus
record I/O, so the pass sat on the unit's `TimeoutStartSec=60`; two ticks crossed it and systemd sent SIGTERM, whose
`code=15` the notifier reported as "异常退出".

**What changed.** `reject_guard.py` now one-pass `csv.reader` (180k synthetic rows: old 2.10 s, new 0.14-0.58 s; a
36 MB / 600k-row record with `--tail-rows 200000`: 1.09 s vs old 5.71 s). A record over 32 MiB is scanned from its
recent 200,000-row tail (`--tail-rows`, `GUARD_TAIL_ROWS`), so an all-day record can no longer grow the pass past its
budget; smaller records are read whole (current UP is 12 MB). `toyquant-guard.service` raises `TimeoutStartSec` 60 ->
120 for I/O headroom. `notify.py` no longer puts `持仓: n/a` in a control-plane subject: a non-seat failure is
`[ToyQuant 🚨] GUARD 异常退出 | code=...`, a systemd timeout is `[ToyQuant 🚨] GUARD 超时终止 | code=15`, and the body
names `Result=timeout` and SIGTERM with `当前持仓: n/a (非交易单元，无持仓)`. The notify self-test pins both; the guard
self-test pins the alarm/quiet/hold cases.

**Verified after the deploy (run 50248077276, 07:31Z).** Old-code tick 07:20Z: 55 s wall, 29.70 s CPU. First
new-code tick 07:30Z: 40 s wall, 8.72 s CPU (the deploy's own I/O); next tick 07:40Z: **19 s wall, 8.87 s CPU**, both
`Finished` success. `toyquant-guard.service last=07:11:05Z` was unchanged across both ticks: **no OnFailure mail**.

**Rule.** A periodic read-only alarm must bound both its rows and its time below the unit timeout: scan the recent
window in one pass, keep the timeout above the worst measured pass, and never let a control-plane unit borrow a seat's
position field in the alarm. A guard killed by its own timeout is a guard that is not running.

## 2026-12-18 -- an exhausted session order cap became a silent refusal loop; the cap is now a latch and an alarm

**The tell.** `[HEARTBEAT] state=blocked quote_age_ms=... risk_pause=2549 position=0 fills=62 regime=active
refused_by_adapter=733042`, with `refused_by_adapter` rising about 324/min and the NES order record at **766,004 rows**
(753,970 of them `order` rows) while the relay showed no order after 16:50:31Z on 12-16. The same loop was running on
the second all-day seat at its 20,000-order cap (`refused_by_adapter=109,261` at 08:23Z). `state=blocked` was the
2026-12-11 refusal-storm fold, not a risk pause: `risk_pause` had been flat for 39.5 h and `halted=False`, and
`quote_age_ms` read a median **838 ms** because the pipeline counted a submission before the adapter refused it.

**Root cause was the session budget, then the response to it.** `--venue-max-orders` (4,000 and 20,000) was exhausted by
all-day quoting; every later market view built its quotes, wrote an order-record row and met a purely local refusal
before the wire (`LiveVenue::send_order`), so the refusal emitted no `report` row. The guard counts
`kind=report exec_type=rejected` and saw ~0% rejected; the stall pass saw a live unit, fresh runtime and matching regime;
the daily report read `sessions=0` for a continuous seat's sub-window (no `[PNL]` summary is printed between day-boundary
closes) and suppressed the FAIL mail. The loop therefore had no ceiling and no alarm; its record growth had already
pushed the guard's scan past its 60 s timeout (`eee983e` bounded it).

**What changed.** The adapter latches `session_cap_reached` when `orders_sent` reaches `--venue-max-orders` (cap
refusals counted apart as `cap_refused`), forwards it through the order-path decorators, and the pipeline's
strategy-order loop stops before building or recording another opening order; the session latches `adapter_cap`, holds
the strategy in STANDBY for active rows, holds the position, writes no HALTED lock and does not exit. The scheduled
STANDBY close-out still runs on its boundary (reduce-only closes are exempt from the cap), and staying alive keeps
`Restart=on-failure` from re-arming a fresh budget into the same loop. The heartbeat adds `state=adapter_cap` and
`state=refusing`, `refused_delta`, `risk_paused`, `kill_switch`, `orders_sent` and `max_orders`, and `quote_age_ms`
ages on successful sends; the runtime state JSON carries the latch and counters; `health_schedule` reports them; the
guard reads the runtime JSON (`reject_guard.py --runtime`) and alarms an active latch or a refusal storm while a risk
pause, a standby beat and an off-schedule seat stay quiet; the daily report mails a FAIL when a window has heartbeat or
transition evidence but no `[PNL]` summary, fails `adapter_cap_refused` on a latch even at zero refusals (and reads
`[VENUE] cap_refused` first), and shows a continuous seat's position instead of `残余:n/a`; the guard's failure subject
names the alarm class and seat without borrowing a `持仓` slot. Raising the profiles' caps (`dc4226f`, 200,000) is the
immediate recovery; the latch, the alarms and the report are what make the next cap hit bounded and visible. A restart
opens a fresh session budget by construction, so a cap left too low can be hit again -- bounded and alerted, not a
silent loop.

**Two alert/lifecycle defects travelled with the same fix.** Restarting an active seat on the new cap
(`--ops seat-start --seat up`, 09:00:16Z) mailed a false `OnFailure`: `start_seat.sh` restarted the relay first, which
`Requires=toyquant-relay@%i` turns into a stop of the live unit, and its immediate live restart had its first start
TERMed, so systemd reported a unit failure before the clean start. Separately, `--ops stop --seat <seat>` stops both the
engine and its relay while `check_health.sh` checked every seat's sockets, so a deploy or `--ops health` while a seat
was deliberately held failed on that seat's closed ports. `start_seat.sh` now has one deterministic order -- stop the
engine gracefully if active, stop then start the relay, wait for the relay to be active and listening, then start the
engine (no concurrent `restart`); `check_health.sh` skips the socket checks of a held seat whose pair is inactive and
still fails an unheld dark seat; `check_deploy.py`'s `restart_and_hold` rule, the start script's self-test and the
health script's held-seat simulation pin both. The hold still excuses inactivity only: a held seat with either unit
active is still checked.

**Rule.** A local order budget is a latch and an alarm, never an invisible refusal stream: when the adapter's own cap is
spent, stop building and recording opening orders, keep the existing exits reachable, hold the position, and make the
session, its runtime state, the guard and the report say the same word (`adapter_cap`). A refusal that never reaches
the wire is not a rejection the record can count.

## 2026-12-21 -- a tool call without its required `description` failed before it ran

**The tell.** The tool result read `Error: invalid arguments: missing required property "description"` and the command
did not execute: no clock, no tape listing, no process state. The same call retried with a description then ran and
answered in under a second. The error is cheap to retry and expensive to forget: it hit 12 times in one session.

**Numbers and sequence.** **12 occurrences in one session's visible tool log** (2026-12-21, HKT): 3 during analysis
reads (22:16-22:30), **8 in a 12-minute burst of clock/tape/field checks (23:23-23:35)** -- the retries at 23:23,
23:29, 23:31, 23:33, 23:34 and 23:35 -- and **1 more while this rule was being written down** (23:37), which is the
strongest evidence that the habit, not the intent, is the failure. None changed state; each cost a round trip and left the state read missing in
the step where a fast decision was being made (tape arrival, run progress, field mapping). Earlier the same error
appeared three times in the same session while checking engine fields, the repo/guard state and a frozen prereg.

**Root cause.** The shell call was composed as "run this one-liner now" with only `command`; the tool schema requires
both `description` and `command`. The trigger is the quick repeated poll -- clock, tape, process -- where the same
short command is resent while the previous result is still being read. A validation error is not a failed command and
not a retry prompt: the command never ran, so the evidence is absent rather than negative.

**What changed.** A rule in `.clinerules` section 3: batch repeated state checks into one call; write `description`
before `command`; count validation errors as failed calls in the wrap-up; a recurring missing field is a workflow
defect with a case here. The 2026-12-21 session had no other cause: every one of the 12 calls was a `bash` call with
`command` only.

**Rule.** A tool call is composed with its schema's required fields before it leaves. A validation error is a failed
call, never a retry prompt: the tell is `Error: invalid arguments: missing required property "<field>"` and the command
never running; fix the habit, batch the polling, and count the error.

**Addendum (00:15 HKT 12-22; corrected 15:13 HKT 12-22) -- the rule does not reach an agent already running.** The
rule was committed at 23:37 HKT. The lead logged 0 missing-`description` errors after it through 00:15 HKT, then
**1 at 06:21 HKT** (missing `description` while writing the shutdown record); the session's analysis agent, spawned
before the rule, logged **3 more** at 00:10-00:14 HKT and **1 more at ~00:23 HKT** (its earlier occurrences are outside
the lead's 12; the counts it reported later were 2-4). A rule lands with the context an agent loaded, so the lead relays
it to running agents and counts their validation errors in the same ledger; the 12 above is the lead's count before the
rule, not the session total. The 06:21 error came after this addendum was written, so its ledger line was corrected in
the next tracked change.

## 2026-12-30 -- the 12-29 report row summed a 61-hour session into the day, and the report unit timed out on per-summary journal scans

**The tell.** The UP 12-29 ledger row read `sessions=5`, 2,936 maker / 20 taker fills, fees 3.0813, net -$5.173251,
gross -$2.09195, 44,156 submitted, 41,532 cancels, against the venue's 944 fills (924 maker + 20 taker), $1.454134 fees
and ~-$1.28; its `source` was `mixed` with the note "old_session=post_only_cancels,quote_count,price_refresh_count,
risk_pause_count,equity_usd; unreconciled=capture_ticks(record_tail=5.80098); submitted_orders/cancel_requests=old+
record_tail". The row stayed INCOMPLETE (failed: session_started_before, coverage) and no alarm fired: the numbers were
wrong in the sums, not in the clauses that were read.

**Numbers and sequence.** From the read-only 12-29 journal slice and the order record: the window printed four
`[PNL]`/`[PORTFOLIO]` summaries and `standby_snapshot` synthesized the tail. 01:29:42 was the 12-26T12:24:15 session
ending (2,116 maker + 7 taker fills, fees 1.72765, net -$2.50985; 12-26 late 475 + 12-27 739 + 12-28 ~799 + 12-29
00:00-01:29 111); 07:09:02 was 153 + 1; 19:29:03 was 399 + 2; 20:03:17 was 51 + 8; the record tail (20:35:49-24:00) was
217 + 2. Summing all five = 2,956 fills / 2,936 maker / 20 taker / fees 3.0813 / net -$5.173251; the old session alone
was 2,123 of them. After excluding it the row is 833 fills (820 maker + 13 taker), fees 1.35365, net -$2.663401; the
venue's 12-29 day is 944 fills (111 of them the old session's 12-29 00:00-01:29 part; the remaining 833 match the
in-window sessions in aggregate, with a +5 maker / -7 taker role split at the P2/P3 close-outs). The 12-26 V1 row had
the same shape: 12-25's old summary (62 maker / 4 taker, +$1.29782) stood beside its 475-fill tail and made the row
536 / 5 / net +$1.32715 where the tail alone is 474 / 1 / +$0.029326. The same fire started at 00:09:47Z, reached NES
at 00:11:43Z (UP alone ~115 s) and was killed by `TimeoutStartSec=120` at 00:11:47Z before AEON: each printed summary
ran its own 14-day `journalctl` start scan (five on the UP 12-29 window, each bounded at 25 s).

**Root cause.** `standby_snapshot` kept every printed summary beside the synthesized tail (`mixed`) unless the *last*
summary's session began before the window; `ledger_row` then summed all `[PORTFOLIO]`/`[PNL]`/`[EXECUTION]` lines in
`kept + synthesized` with no per-summary session-start filter. The old-session flag only relabelled counters and
blanked `capture_ticks`; the fills, fees and net stayed in the sums. `summary_session_starts` called the journal once per
summary, so a five-summary window paid five serial 14-day scans.

**What changed.** `standby_snapshot` drops the end-state block of any printed summary whose session began before the
window (`excluded_old`), keeps the in-window printed sessions, and `ledger_row` names the excluded summary in
`mixed_session`; `verdict_of` fails `session_started_before` with "excluded from this row", and `capture_ticks` is the
tail's own (reconciled) instead of blank. `summary_session_starts` reads starts from the window's `[START]` lines and
shares one scan across the uncovered ones; `report_seats.sh` bounds each seat at 90 s (`timeout --kill-after=5`),
continues to the next seat, prints per-seat timing, and its `--self-test` pins timeout/failure/clean runs;
`toyquant-report.service` `TimeoutStartSec=120 -> 300`; `daily_report.py` prints `daily_report: timing ...` on stderr.
Self-test: a 12-29-shaped fixture (old 2,116-fill session + in-window summary + tail) and the clean multi-session
fixture; 5 uncovered summaries -> 1 scan and an in-window `[START]` -> 0 scans. No backfill: the 12-26 and 12-29 rows
keep their numbers and are named here.

**Rule.** A row sums only sessions that began in its window; a printed summary from a session that began earlier is
excluded from the sums and named (never relabelled and kept), and the start evidence is discovered once per window,
not once per summary. A report unit's timeout is a backstop above a per-seat bound, not the budget of the first seat.

## 2026-12-31 -- a worktree commit ran the shared post-commit hook and pushed an offline lane's branch

**The rule it produced.** A worktree shares the repository's `post-commit` hook, and this repository's hook runs
`git push origin <the checked-out branch>` detached. An offline round that must not push therefore disables the
shared hook (or uses `git -c core.hooksPath=/dev/null`) **before the first commit in any worktree**, and a commit in a
worktree is a candidate push whether or not the committer typed one.

**The sequence.** The owner's 2026-12-30 23:50 HKT revision authorized offline Phase 2/3 implementation and forbade,
without a further GO, a live deploy, restart, relay restart, stop/flatten or **push**. Two implementation lanes ran in
git worktrees off the same checkout; worktrees share the common git directory and therefore `.git/hooks/post-commit`.
Lane B committed its Phase 2 result on its branch `phase2`; the hook ran the push in the background and
`/tmp/toyquant-push.log` recorded `2026-12-31T00:38:38+08:00 phase2 status=0 ... * [new branch] phase2 -> phase2`. The
lane did not run `git push`; `main` and every other branch were untouched, the worktree had no `.drive-target` so the
hook's Drive bundle copy failed, and no workflow was triggered (CI runs on `main`/pull requests, the deploy on `v*`
tags or dispatch, the ops workflow on dispatch).

**What changed.** The lead deleted the accidental remote branch (`git push origin --delete phase2`; origin back to
`main` at the pre-round commit), disabled the shared hook (`chmod -x .git/hooks/post-commit`) so no later lane or
integration commit could push, and restored the executable bit at the end of the round. The incident and the
restoration are recorded in the round's report. The next offline round should include the hook disable in its first
step (or run every commit with `-c core.hooksPath=/dev/null`) and re-enable it only after the last local commit; a
remote branch created that way is a push and needs the same undo.

**Class.** This is the "an action's blast radius is wider than the command typed" class: the hook was installed for
the owner's push-on-commit workflow on `main`, and nothing in its text restricts it to `main`. A lane that works in a
worktree inherits the hook with the checkout. The tool's own note (`install_post_commit.sh`) names the push as the
intended behaviour; the gap is that the offline-round instruction named `push` and not the hook that performs it.
