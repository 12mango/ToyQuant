# Live operations

The four checklists a live window is run by. This page is not the plan
([Roadmap](ROADMAP.md)) and not the method ([Tools](TOOLS.md)); it is what an
operator or a fresh session does, in order, with the command that does it. Every
command below exists in `tools/ops/`; a command that is not on this page is not
part of a standard action.

## When an alert arrives (one command)

A phone mail, a failed unit or an unexplained restart is triaged by **one read-only dispatch**, not by five journal
tails:

| step | command | what it answers |
|---|---|---|
| the whole picture | `bash tools/ops/dispatch_deploy.sh triage` | the alert archive (what was mailed, and whether it was a start notice or a failure alarm), failed units now, package-driven restarts from unattended-upgrades/needrestart and the packages they upgraded, unit state, the needrestart exemption, and the journal tails of the units that alerted -- saved to `out/runtime/triage-<UTC>.txt` |
| a past window | `bash tools/ops/dispatch_deploy.sh triage --since <ISO> --until <ISO>` | the same picture bounded to the window (default: the last 24 hours) |
| the raw slice | `bash tools/ops/dispatch_deploy.sh run --ops journal --since <ISO> --until <ISO>` | every unit, apt and sudo/ssh row behind the report, for a clean stop with no package cause |
| the calendar context | the `-- calendar and gate maintenance` block in `triage`; `bash tools/ops/dispatch_deploy.sh run --ops verify --seat <seat>` | each seat's `calendar_gate --status` line (`status=open` or `status=closed until=<UTC> reason=...`): a seat closed by a venue maintenance window is expected to sit standby/degraded, and `--ops restart` / `--ops seat-start` refuse until the reopen hour instead of starting into the gate |

The notifier appends every attempted mail to `/var/lib/toyquant/notify/alerts.jsonl` (unit, event, subject, body and
send result); the report's `-- diagnosis` is deterministic: a `[ToyQuant OK] ... 启动` mail is a start notice, not a
failure alarm; a package-driven restart names the upgraded packages and whether the needrestart exemption held (`-r l`
puts exempt units under "Service restarts being deferred"); a clean stop with no package agent points at the sudo/ssh
rows in `journal`. If the archive is absent (the host's notifier predates the archive), triage says so and falls back to
the `.last` mail times; a deploy installs the notifier that writes it. **Two 2026-12-29 alerts are now handled at the source:** a guard failure on a seat degraded to standby by a venue maintenance window (`health_schedule: skew_bps 10 != 0.0`) was a false mismatch -- the engine's runtime `skew_bps` is the strategy's steady A-S skew (10), while a standby row carries 0 and the seat is not quoting -- so `health_schedule.py` compares `skew_bps` on ACTIVE rows only (the standby row's size, inventory and spread still bind, and an active-row skew drift still fails); and `triage` prints the calendar status block, while `restart`/`seat-start` refuse a closed calendar before touching a unit (2026-12-29 07:09Z: a restart inside the 08:00-08:20Z copy-trading maintenance hit the unit's gate, the start limit and 5 h of downtime).

**Dispatch cost (measured 2026-12-30 02:27–02:55 HKT, load ~20–65 from the P0/P1 jobs, and idle at the end):** a full predeploy (deploy / every self-test) **145.6–183 s** (the tool header's 2026-12-15 measurement: 67–103 s); a read-only dispatch **2 s idle / 13.4 s loaded** (static checks only, plus the reader's own fast self-test: triage 6.0 s, verify <1 s); a mutating `--ops` action **~27–37 s** loaded (static checks + the self-tests of the scripts that action ships and runs: seat -> seat_files 10.6 + window_timers 0.9; seat-start -> start_seat 2.0; verify -> verify_seat <1; profile -> install_profile 51.9, measured 72.5 s). `--full-predeploy` or `TOYQUANT_PREDEPLOY_FULL=1` forces the whole set for a dispatch; an unmapped action keeps it by default. The static checks, `check_deploy` and its self-test, `lint_prose`, `check_links` and the dirty-tree refusal run in every mode.

## When C: is filling / before a heavy run

The workspace's project-wide disk guard runs every 5 minutes (`toyquant-space-guard.timer`, installed by
`deploy/local/install_workspace_timers.sh`): it reclaims regenerable heavy run materials and, when C: free is below
80 GB, whole old closed `out/windows/<name>` dirs oldest-first until C: free reaches 100 GB or no candidate remains; it
keeps the Polymarket reclaim working and is **silent** -- no mail, no Desktop file, no balloon (owner decision
2026-12-28; policy `alerts_enabled: false` is the backstop). The guard is the whole project's, not the Polymarket
pilot's -- the 2026-12-21 incident grew the WSL VHDX 475 -> 536 GB in four hours while C: fell to 4.4 GB and the old
pilot-only timer neither reclaimed OKX artifacts nor alerted; the 2026-12-27/28 fill (C: 23 -> 1.9 GB, WSL crash) showed
the 10-minute guard reclaimed 0 because it never removed a whole old closed run.

| step | command | what it answers |
|---|---|---|
| is the guard alive? | `systemctl --user list-timers toyquant-space-guard.timer`; `tail -5 ~/tq-roots/out/runtime/space_guard.log` | next fire and the last C:/WSL/VHDX line (`C_free=<GB>GB (<GiB>GiB)`, `vhdx_alloc=`, `level=`; `level` is `ok` >= 80, `warn` 60-80, `stop` 25-60, `emergency` < 25). `C_free` is decimal GB, `df` prints GiB: 72.5 GB = 67.5 GiB, so the 70G red line in `df` is 75 GB here; both units are printed since 2026-12-30 |
| what is filling C:? | `python3 tools/ops/space_guard.py status --top` | C: free, WSL used/free, VHDX allocated vs apparent, and the largest `out/`, `windows/`, `cuts/` and data directories |
| what would be reclaimed? | `python3 tools/ops/space_guard.py reclaim --dry-run` | every path the policy would delete and the GB (default is a dry run; `--apply` deletes); add `--c-free-override-gb 79` to simulate the high-watermark or `34.9` for the emergency tier without touching the disk |
| run a heavy batch safely | `bash tools/ops/run_guarded.sh --heavy -- <command>` | reclaim first (silently) when C: < 80 GB; OK >= 80 GB, WARN 60-80 GB, STOP HEAVY below 60 GB (refused, exit 75; hard stop below 40 GB), EMERGENCY below 25 GB; `TQ_GUARD_FORCE=1` overrides a refusal loudly. Keep C: above 70 GB |
| test the alert path | `python3 tools/ops/space_guard.py --test-alert` | the explicit manual delivery test: an archive row in `space_guard_alerts.jsonl` and mail if `deploy/notify.py`'s SMTP is configured (Desktop file disabled 2026-12-24: `windows_desktop_glob` is empty; automatic runs send nothing) |

The guard protects `lat250` resume directories, the active/protected windows (`okx-archetypes`, `okx-p1-reanchor`,
`okx-highprice-ev-fu2`, `okx-p0-hardcode-v2`, `okx-mech-fills`, `poly-*`, `p3-*`, `okx-iteration-screening`),
`out/runtime`, `out/jobs`, `out/build`, live records, current-line cuts (`cuts/up-live-full`, `cuts/poly`) and all
`data/v2`; it skips anything a live process holds open or that changed recently (2-day whole-window age, 15-minute run
age). `never_delete_windows` (`p3-*`, `poly-*`, `okx-iteration-screening`) are never deleted; below 35 GB (emergency)
old protected windows older than 7 days become eligible. The WSL VHDX is sparse with discard, so freed blocks return to
C: without a manual compact -- the apply line prints the before/after C: free and VHDX allocation. The guard's own two
logs are bounded (one `.1` generation past 4 MB) and are **excluded from the EOD lake sync** (`eod_sync.sh` syncs the
runtime root without `space_guard.log`, `space_guard.timer.log`, `space_guard.lock`, `space_guard_state.json`): rclone
kept catching the log mid-rewrite on 2026-12-29 15:40Z and exhausted five retries. To change the policy, edit
`tools/ops/space_guard_policy.json` and dry-run.

## Before the open (T-15 minutes)

| check | command | what a pass looks like |
|---|---|---|
| the tree itself | `bash tools/ops/tq.sh status` | `HEAD` and the handoff agree, `queue: 0`, `roots` ok, `registry` 0 uncovered, `live template: ok` |
| every seat on the host | `bash tools/ops/dispatch_deploy.sh run --ops seats` | one line a seat: ceiling, both ports, the unit, the ceiling sum against the equity, each active seat's **live venue vs runtime-ledger position** (`status=ok`; a mismatch warns, the runtime state being the last heartbeat's, and an inactive seat is skipped), and the **session-cap usage** (warn at 80% of `max_orders`, which latches the seat off for the process) |
| this seat's pair | `bash tools/ops/dispatch_deploy.sh run --ops status --seat <seat>` | the seat's unit `active`, `NRestarts=0`, `[RECON] ... status=ok` |
| would it start | `bash tools/ops/dispatch_deploy.sh run --ops seat-probe --seat <seat>` | the last `[START] step=...` is the session line; the probe refuses inside 13:25-15:35 UTC by design |
| this seat after any change | `bash tools/ops/dispatch_deploy.sh run --ops verify --seat <seat>` | one read: units `active` + `NRestarts=0`, `check_health.sh`, the calendar (`status=open`), `health_schedule: OK`, the runtime fields, the inventory sum, and one `VERIFY: seat=<seat> OK ...` line; a closed calendar or inactive unit fails it by name |
| the venue's band | the probe's own line | the book's mid inside the venue's price band, not at its edge |

> The one failure this checklist exists for: a seat quoting the production book at
> a venue whose band belongs to another market. Every placement comes back
> `sCode=51006`, the fill column stays empty, and the journal is the only place it
> says why. Read the band before the open, not at the close.

## After the close (T+10 minutes)

| step | command | what it must reconcile |
|---|---|---|
| the window's row | `bash tools/ops/dispatch_deploy.sh window --seat <seat>` | submissions, cancels, post-only declines, rate-limited, refresh and pause counts; a no-seat `window` on a templated host refuses and names the seats |
| the venue's fills | `bash tools/ops/dispatch_deploy.sh run --ops fills --seat <seat> --since <ISO> --until <ISO>` | one CSV row a fill and a `net_contracts` summary, read from the venue because the order record is truncated at the next session start |
| the day's record | `bash tools/ops/dispatch_deploy.sh record --since <ISO> --until <ISO>` | fills, fees, the post-only split, the round trip's p50/p90/p99 |
| the report | `bash tools/ops/dispatch_deploy.sh run --ops report --at <ISO>` | the ledger row's `window_start_utc` names the window the record spans; a window that held more than one session (a mid-window restart) sums the sessions' `[PNL]`/`[PORTFOLIO]`/`[EXECUTION]` summaries, and the `sessions` column says how many. A printed summary whose session began before the window is excluded from the row (its end-state block with it) and named in the `mixed_session` column; the verdict still fails `session_started_before` for it, so the row is `INCOMPLETE` with the old session's numbers out (2026-12-30, after UP 12-29 booked a 61-hour session's 2,123 fills a second time). Starts are found once per window: an in-window `[START]` line answers its summary and the rest share one journal scan; each seat is bounded at 90 s inside the report unit's 300 s and prints a timing line. The `fills` floor follows the window's length (`max(3, ceil(20 x h / 24))`: 24 h -> 20, 15 h -> 13, 6 h -> 5, 3 h -> 3; a zero-trade window still fails) and the verdict prints the floor it used; a short scheduled night window (NES 00:01-06:00) is judged on 5 maker fills, not 20. A row PASSes only when its fills/net are the window's order-record rows or a printed session summary whose session began inside the window (`session_started_before`), and a synthesized tail needs the record slice covering it (`coverage`); attribution/coverage-only failures read `INCOMPLETE` (mail `[ALERT]`, subject `| INCOMPLETE (failed: ...)`), not PASS. The adapter's own `[VENUE] rate_limited` is a clause of its own: the latest real `[VENUE]` line is allowed `min(order_burst, max(0, max_orders_per_second + order_burst - venue_orders_per_second))` refusals in the window -- 4 at the live profiles (20/s, burst 4, adapter 20/s) = one two-sided re-quote -- and more fails `adapter_rate_limited`. A real `[VENUE]` line carrying the field is preferred; a scheduled ACTIVE->STANDBY close has no process-end line and is stamped from the boundary heartbeat's `venue_rate_limited_delta` window sum (the run's own `venue_orders_per_second`/`risk_orders_per_second`/`risk_order_burst` facts), and a pre-split line or an older heartbeat carrying no counter is an explicit `n/a` |

A window whose record is empty is a finding, not a quiet day: `--ops orders
--seat <seat>` prints the record's counts by kind and by reason. The engine
truncates its order record at every session start, so the unit's last
`ExecStartPre` rotates the previous session aside first
(`/var/lib/toyquant/record-archive/`, the 30 newest sessions and a 2 GB cap a
seat): a record read late is looked up there, and `--ops fills` reads the venue
when the fills are older than the archive.

## Promoting a profile or a new instrument

**The fast path (2026-12-30; 2026-12-29 AEON launch took ~6 writes + ~5 reads; a sizing fill took 2 writes + ~6 reads):**

| what | before (2026-12-29) | now (one read each) |
|---|---|---|
| sizing fill (profile + seat ceiling + seats_risk) | `--ops seat` -> `--ops restart` -> status, health, seats, tail-logs, orders, account (8 dispatches) | **`--ops seat --seat <s>` -> `--ops restart --seat <s>` -> `--ops verify --seat <s>`** (3; verify replaces 5-6 reads) |
| new scheduled seat | `--ops seat` -> `--ops stop` -> `--ops set-env` x2 -> deploy -> `--ops seat-start` -> 5-6 reads (11-12 dispatches) | **`--ops seat --seat <s>`** (renders the two env facts from the manifest, writes the new-seat hold) -> **deploy** -> **`--ops seat-start --seat <s>`** -> **`--ops verify --seat <s>`** (4; 3 dispatches + the deploy that was already required) |
| each dispatch's local predeploy | 145.6–183 s full self-tests (67–103 s on 12-15) | read 2 s idle / 13.4 s loaded; write ~27–37 s (only the scripts the action ships/runs) |

1. Put the profile in the tree (`profiles/<instrument>_v1.yaml`) and, for a new seat, its manifest
   (`config/seats/<seat>.yaml`). A new seat's manifest should name `order_inst_code: <OKX instIdCode>` and
   `exposure_cap_source: profile|share`: `--ops seat` then renders `RELAY_ORDER_INST_CODE` and `EXPOSURE_CAP_SOURCE` into
   `live-<seat>.env` itself, instead of two `--ops set-env` dispatches after the render (the 2026-12-29 AEON launch did
   those by hand). A seat whose manifest omits them keeps its existing env lines -- the writer never drops a line it does
   not own. A manifest field also has to be valid: `order_inst_code` digits, `exposure_cap_source` `profile` or `share`
   (`check_seats` names a bad value).
2. For a sizing change: update **both** the profile (`target_notional_usd` / `usd_cap_k` / stop and exposure mults) and
   the manifest `ceiling` (1.5 x L_max) and `config/seats_risk.json` row (peak / share / total_share / note) and
   `config/account_policy.yaml` note; run the static battery
   (`check_seats --check`, `check_params --seats-profiles`, `check_params --profile <p> --usd-cap-k <K> --seats`,
   `check_params --seats`, `--conflicts --profile <p>`, `check_config.sh <changed>`, `live_config.py --check <p>`,
   `check_deploy.py`) and commit. **`--seats-profiles` is the gate that catches a stale `peak_contracts`:** `--seats`
   trusts the risk row, so on 2026-12-30 the 12-29 UP fill passed `--seats`, commit and deploy with
   `peak_contracts 288` while the Chain-1 peak at the declared mark 0.0413 was 291 ct (`402e286` fixed the row;
   `verify_l2` now runs the sweep at commit/deploy, and `check_params --seats-profiles` on main prints
   `[SEATS-PROFILES] seats=4 checked=3 skipped_no_usd_cap=nes problems=0`, UP 291 included). The account/β arithmetic
   for a ramp is `research/iteration_2026-12-28/DEPLOY_LEDGER/DEPLOY_LEDGER_1229.md` (task-48); the signer states the
   active set before GO.
3. `--ops seat --seat <s>` renders the config and env from the manifest, refuses a port collision, a non-perpetual
   instrument, a ceiling above the account policy, backs up what was there, and -- **only for a newly listed scheduled
   seat** -- writes `/etc/toyquant/stopped-<s>` (the new-seat hold: the guard skips a held inactive seat, so no dark-seat
   alarm can fire while the deploy/start is in flight; `--ops seat-start` clears it on success, `--ops stop` still works
   for a manual hold, and a re-render of an already-listed seat never writes one).
4. New seat: commit+push+sync -> `--ops seat --seat <s>` -> one `deploy` (ships the floor row, runs `seat_ready`, enables
   the units) -> `--ops seat-start --seat <s>` (repairs file identity, stops/starts in the deterministic order, refuses a
   closed calendar before touching a unit) -> `--ops verify --seat <s>`. Sizing fill of a live seat:
   commit+push+sync -> `--ops seat --seat <s>` -> `--ops restart --seat <s>` -> `--ops verify --seat <s>`.
   `--ops restart` and `--ops seat-start` now run `calendar_gate.py --status` first: inside a maintenance window they
   print `calendar closed for <s>: status=closed until=<UTC> reason=...`, touch no unit, keep the old process/hold, and
   exit 3 -- retry at or after the `until` hour. A restart inside the 2026-12-29 08:00-08:20Z copy-trading maintenance
   failed the unit's `ExecStartPre`, hit the start limit and left UP down from 07:09Z to 12:31Z.
5. Rollback a fill: point the profile/ceiling/risk back (or `git revert <fill>`), push/sync, `--ops seat --seat <s>` (and
   `--ops restart --seat <s>` if running), then `--ops verify --seat <s>`; a seat rollback is
   `--ops stop/cancel/flatten --seat <s>`, `--ops retire-seat --seat <s>` plus the tracked revert. **No dispatch is
   needed for a profile-only rollback of a running seat beyond `--ops seat` + `--ops restart`; no binary rebuild is
   needed for any sizing/MTM/center change.**
6. Enable the timer/units **last**, and only after the probe above passed: a scheduled all-day seat has no window timer
   (`window_timers.sh` removes them); the deploy's bootstrap enables `toyquant-relay@<s>` and `toyquant-live@<s>`.
   **Do not use `--ops arm-seat` for a scheduled all-day seat** (it restarts the window timers); its verb is
   `--ops seat-start`.
7. **Predeploy modes**: a reader runs static checks only; a mutating `--ops` action self-tests the scripts it ships and
   runs; a deploy runs all self-tests; `--full-predeploy` / `TOYQUANT_PREDEPLOY_FULL=1` forces the whole set for any
   dispatch. An unmapped action keeps the full set. `--no-predeploy` is unchanged.
8. **After a WSL reboot**, `/tmp` is empty; run worktree gates with `TQ_DATA_DIR` exported to the data root (`$HOME/tq-roots/data` on this host),
   and remove a 0-byte `/tmp/depth_200k_base.csv` / `/tmp/depth_2m.csv` before re-running `verify_l2.sh` (a 0-byte slice
   makes `ensure_slices` skip it, `[ -f ]` only; measured 2026-12-29 09:09Z).

### The exposure ceiling: declared in the profile, or derived from share

`deploy/install_profile.sh` writes the installed `max_exposure_usd` from one of two owners,
named by the seat env's `EXPOSURE_CAP_SOURCE` (the shared `live.env` is the fallback; the
default is `share`):

| value | ceiling written to `/etc/toyquant/live-<seat>.yaml` | when |
|---|---|---|
| `share` (default) | `round(equity x EXPOSURE_SHARE, 2)` read at install; the profile's `max_exposure_usd` is replaced | a leverage-share backstop seat (the 2026-12-06 split) |
| `profile` | the tracked profile's `max_exposure_usd` verbatim; no equity is read and `EXPOSURE_SHARE` is named as ignored | a seat whose ceiling is a declared risk envelope |

Under `profile` the equity is a feasibility bound, not a formula for the ceiling: the stop must
fit `0.15 x E` (equity floor `stop / 0.15`), the ceiling sum must fit both
`max_total_ceiling_usd` and `1.5 x E`, and the concurrent peak must fit `E`. The
`--seats-profiles` stop-sum audit uses the same survival beta by default (`--stop-sum-beta`,
0.15 from 2026-12-30; pass 0.07 for the old Policy-B E07 view); it warns by default and
`--stop-sum-block` is the opt-in failure. The share in
`config/seats_risk.json` is the manifest ceiling over the stated equity; the manifest and the
profile must carry the same ceiling. `tools/gate/check_params.py --seats` audits that chain (it
names a stale share without failing), and the Chain 1 USD-ized cap is a live declaration since
`ops/up-live-usd-cap`: `engine.usd_cap_k` (`K`, `OWNER_ONLY`, profile/install-only -- not
`--set`-tunable) with `engine.target_notional_usd` (`N0`), and the linked
`kill_switch_loss_usd = s x K x N0` and `max_exposure_usd = e x K x N0`; since `research/up-live-keys`
the ratios are per-profile live keys `engine.usd_cap_stop_mult` (`s`) and `engine.usd_cap_exposure_mult`
(`e`), defaulting to the 1x K=4 anchor (`s = 1.860465`, `e = 7.720930`) and leaving every existing
profile bit-identical when absent. A native profile can declare its own envelope, e.g. `s=0.5`,
`e=1.5` at K=12, N0=4.30 -> stop `$25.80`, exposure `$77.40`. The live reader (`tools/live/live_config.py`) emits the cap flags and the profile's s/e, omits
`--inventory-limit` (the profile's `inventory_limit` is only the install/fallback placeholder;
the engine recomputes `L0_ct(P) = max(1, floor(K x N0 / (P x ctVal)))` each view), and refuses a
profile whose linked stop/exposure disagrees with `s*K*N0`/`e*K*N0` by more than `0.01`; the
engine accepts an explicit `--kill-switch-loss-usd`/`--max-exposure-usd` under `--usd-cap-k` only
on the same `0.01` equality and refuses a mismatch naming both values. `check_params --profile`
(no `--usd-cap-k` needed) or `--seats` reads `engine.usd_cap_k` automatically: it checks the
linked envelope, the equity floor/top-up, the manifest/profile/share chain and a seat's
`peak_contracts` against `L0_ct + (1+extra_layers)*clip`, and prints `[USD-CAP]`.
`deploy/seat_ready.py` (pre-window, and its `--linkage` mode called by `deploy/check_health.sh`)
refuses an installed `live-<seat>.yaml` whose linked stop/exposure/`target_notional_usd` is
missing or disagrees. The A1 v3.1 size-skew keys `engine.aging_add_stop_s` (0 = off, `age600` =
600), `engine.clip_taper_p` (0 = off; SK1/SK2 p=2) and `engine.aging_add_stop_mode` (`hard`
default / `soft` = SK2; soft needs S>0 and P>0) are live keys on the same profile/install basis.
The UP final-switch clocks are live keys since `research/up-live-keys` too, all profile/install-only
or agent-tunable and default-off/neutral: `engine.aging_add_stop_clock=wall|activity`, the activity
parameters `engine.aging_activity_short_s=60`/`aging_activity_median_s=900`/`aging_activity_lo=0.25`/
`aging_activity_hi=4.0` (rate `r = clamp(short/median, lo, hi)` scaling the aging/budget clock),
`engine.aging_add_stop_tick_scale=linear|sqrt` with `engine.aging_add_stop_max_s=1800`, the
position-time budget `engine.aging_budget_u_s` (0 = off; `b = integral u d(clock)`), `aging_budget_taper_p=2`,
`aging_budget_taper_min` (contracts floor, 0 = none), `aging_budget_clock=wall|tick|activity`,
`aging_budget_tick_scale=linear|sqrt`, and the tick-scaled A-S ruler `engine.as_skew_ticks` (needs an A-S
clock such as `as_skew_steady: true`). The diffusion threshold, min-adverse conjunction and min-s floor stay
replay-only. `live_config.validate` and `seat_ready --linkage` refuse a missing parent/input before the window
(tick clocks without `quote_distance_bps`, budget parameters without `aging_budget_u_s`, activity parameters
without an activity clock, etc.); `check_params` and `seat_ready` read the profile's s/e.
Do not arm a seat whose profile declares that cap until `check_params` and the pre-window
`seat_ready` check are clean and the installed `max_exposure_usd` equals the declared ceiling.
Cutover order for a USD-cap seat is **deploy first** (the shipped binary, `live_config.py`,
`params_schema.yaml` and `seat_ready`/`check_health` must carry the new keys; a deploy leaves
running sessions alone and its health check finds the old `live-<seat>.yaml` without
`usd_cap_k` clean), then `--ops set-env --seat <s> --key EXPOSURE_CAP_SOURCE --value profile`,
`--ops profile --seat <s> --profile <the v2 profile>`, and `--ops restart --seat <s>`. Rollback
after the deploy is the env/profile plus a restart (C1_as10's default argv is byte-identical),
not a script revert.

## Emergency halt

| step | command | the state it leaves |
|---|---|---|
| stop the seat | `bash tools/ops/dispatch_deploy.sh run --ops stop --seat <seat>` | the engine answers SIGTERM by cancelling what it holds; the action then prints the position it left |
| cancel what is resting | `bash tools/ops/dispatch_deploy.sh run --ops cancel --seat <seat>` | every order the venue still lists is cancelled; the pending read after it is the verification, and `answers=0` means nothing rested |
| close what is left | `bash tools/ops/dispatch_deploy.sh run --ops flatten --seat <seat>` | one `reduceOnly` market order per open side, then the position and the equity |
| read the record | `bash tools/ops/dispatch_deploy.sh run --ops orders --seat <seat>` | the last rows with their refusal reasons, which is the evidence the halt decision is made on |

> A halt is an action by a person. Do not restart the seat by hand to "see if it
> works"; a restart inside a window starts a second session with its own
> `[RECON]` and splits one day's record into two.

A venue maintenance window is a fourth state to read before acting: `triage`'s calendar block and `--ops verify` say
`calendar: status=closed until=<UTC> reason=...`, the guard accepts a degraded standby seat (skew is a strategy fact,
not a row fact; see above), and `stop`/`restart`/`seat-start` refuse a closed calendar before touching a unit. Do not
read a maintenance standby as a stalled seat or force a restart into it.

A stop writes an operator **hold** (`/etc/toyquant/stopped-<seat>`, the stop's UTC epoch and action): the rejection
guard treats a held, inactive scheduled seat as a stop somebody chose rather than a dark seat, so the 10-minute guard
tick does not mail a dark-seat alarm while the seat is down on purpose. The hold excuses inactivity only -- a held seat
that is running is checked as usual, and the hold is spent as soon as the unit starts again (a window-start timer can
bring a seat up without an ops action, so a hold must not outlive that start). `--ops seat-start --seat <seat>` and
`--ops arm-seat` clear the hold on a successful start; `--ops retire-seat` drops it with the seat.
