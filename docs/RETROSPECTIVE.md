# Retrospective

This is the record of what this project tried, what each attempt cost, why the ones that failed failed, and what is
left. It exists because the value of a negative result is the reason for it, and because the same wrong turns are
cheap to repeat: every row below is a question that has been answered and no longer needs asking -- and the frontier
map near the end says which of them could still be asked *differently*, what that would cost, and what would have to
change before it is worth asking at all.

## What the project was asking

Whether a personal account executed by a program can quote both sides of a market and earn the spread. The engine,
the gates and the pre-registration discipline in `docs/ROADMAP.md` exist to answer that with numbers rather than with
opinions, and the answer now has a shape: **the quoting earns money, and the inventory it must carry decides the
outcome by an order of magnitude.**

## The order the gates fire in

A quote is closed at the first gate it fails, and the gates are asked in this order because the next one is only worth
asking if the one before it passed. `tools/study/viability.py` encodes the same order and fails the gate if a recorded
line names a different one as binding.

```mermaid
flowchart LR
    Q["a quoting line"] --> F{"one fill's capture<br/>covers the fee?"}
    F -->|"no"| X1["closed on the fee:<br/>crypto perpetuals,<br/>micro E-mini, SPY"]
    F -->|"yes"| P{"a window's capture<br/>covers its position sigma?"}
    P -->|"no"| X2["closed on the position:<br/>US large caps"]
    P -->|"yes"| A{"are there enough<br/>prints a window?"}
    A -->|"no"| X3["closed on the actions:<br/>options, 15 days and out"]
    A -->|"yes"| C["carry: does a month<br/>pay back the round trip?"]
    C --> X4["closed on payback:<br/>0 of 12 months"]
```

Two closures sit outside that chain because they are not quotes: the options line at one day to expiry is set aside by
a **restriction** written before it was measured, and the low-turnover reversion rule is closed on the **sign** of its
own payoff rather than on a cost.

## The dead ends, what each cost, and why

| attempt | what it cost | why it ended |
|---|---:|---|
| Crypto perpetuals (Deribit, Binance, OKX) | free archives | a fee of 2.57 ticks against 0.088 ticks captured a fill — and the ratio holds on each of the five free sample days, where the capture runs 0.035 to 0.462 ticks and 0.353 at most at equal half hours, so the best day still earns 18% of the fee and the best equal-time day 14%. The fee is a multiple of the edge, and no lever moves a ratio like that |
| Micro E-mini futures | 0.97 USD | a commission of about half a tick against 0.0131 ticks captured, which is the same wall one market over |
| SPY, the window that started the fee question | 0.36 USD | capture 0.268 ticks against a 0.35 fee, and the latency gate then killed it: 1 ms of order latency took +262 USD to +1.89, and 5 ms took it to -1143 |
| The latency gate itself | free | a personal account does not control its round trip, so this is a structural ceiling rather than a parameter |
| The fee arrangements, to four decimal places | free | the four arrangements differ by 0.28 of a tick and this system's noise is 30: the precision mattered for the **sign** and for nothing else |
| The kill-switch threshold sweep, four thresholds | free | two would have shown the same thing: no threshold paid on the sample, and a dollar threshold against a varying notional is a control on size |
| Top of book as a cheap substitute for ten levels | free | measured against the same window it halves the fills, 1182 against 2324, because a one level book has nothing left when its touch is taken; the real saving was the window length, not the schema |
| Recording our own feed instead of buying history | free, in calendar time | correct in principle and slower than the question needed; it stays the default once a live line exists |
| The commission-only screen rule | 0.52 USD | it ranked a symbol by a fee that is a fifth of what the account is charged, so AAPL passed a rule that the account's own schedule then failed it on |
| The Avellaneda and Stoikov shift, first attempt | free | the shift was given in ticks against a one-tick quote spacing, so a six-tick shift was six half spreads: a unit error, recorded rather than hidden |
| The same shift, at the scale the model asks for | free | it made both columns worse at every width, which closed the quote-placement axis |
| A MES hedge of a MU inventory | free | MES explains 9.4 percent of MU's one second variance, so the hedge removes 8 percent of the inventory term at the horizon a fill lives on against 61 percent at five minutes: the common factor is slower than a quote |
| Reading a table by its sums | free | the summed ratio read as a sevenfold improvement where the dispersion said twenty percent, because the mean of the position term is not its risk |
| A passive entry for the trend line (`--trend-entry=side=own`) | free, five replays on tracked data | the fill is adversely selected: the markout is -0.75, -0.33, -0.29 and -0.05 ticks on four of five runs (+0.76 on TSLA), and the gross is -0.45 to -0.79 bps of maker notional on every name against 2.2 to 3.2 bps of fee, 37 to 53 percent of it the per-order floor. The bar registered before the run (net +2 bps, markout +4 bps, three windows) fails on the two signs; the third is a data condition -- one tracked session per name -- and cannot flip a sign the fee already fixes |
| `SSV-USDT-SWAP`, the screen's third-ranked capture | free archives, one portal download | **the actions gate, not the fee**: at one tick it captures +2.65 bps closed on 4 of 6 days and fills **14 times a window** against the 30 the bar asks, because the tape carries 5,000 to 22,000 prints a day where NES carries 450,000. A wide book with no prints cannot be quoted, whatever its half-spread |
| `CT-USDT-SWAP`, the fine-tick branch's first instrument | free archives, one portal download | **its tick is 0.76 bps**: 14 bps of distance is eighteen ticks against a book eight ticks wide, so it fills 2 to 12 times a window at 14 bps and 0 to 4 at 28. The branch's last test is the two high-turnover representatives, `PROS` (1.43 bps a tick) and `BLUR` (1.08) |

## The rules that came out of it

1. **Cost the venue before tuning the strategy.** A fee that is a multiple of the edge cannot be optimised away, and
   neither can a spread that is one tick wide.
2. **Separate the edge from the position before reading any result.** Every window here that looked profitable looked
   profitable because of the position, and the one that looked like a pass on the fee was one.
3. **Pre-register the scope as well as the rule.** A rule that does not say which size it applies to produces two
   true readings and no decision, which is what the eight-window campaign found.
4. **A sum is not a measure.** What decides whether an edge is measurable is the dispersion of the term it competes
   with, not the sum of either.
5. **Unverified facts are labelled.** The account's schedule is read from pages rather than from a statement and the
   minimum per order is reported rather than confirmed, and both are marked where they are used.
6. **Print the interval, and read the range before it.** "Below thirty fills is not a conclusion" was a rule this
   campaign applied by hand, and a rule applied by hand is applied by mood. The tool that now applies it showed the
   mean of five monthly windows pinned inside 1.9 bps while the draws themselves spanned 2.75 and fell in order: an
   interval says how well the mean is known, not whether the population is one thing, and the second question was
   the one being asked.

## What is established

* The quoting margin -- capture less markout less every fee including the minimum per order -- is **positive in
  sixteen of sixteen rows**, eight MU windows at two sizes, averaging 940.59 USD a window at the pinned size against
  AAPL's -181.
* The position term that competes with it has a per window standard deviation of about 10588 USD, so separating the
  edge at two standard deviations needs about **506 windows**, two years of daily two-hour sessions.
* **No quoting parameter moves that ratio by more than twenty percent.** Distance from the touch, quote width, the
  inventory shift, size, the exposure cap, the kill switch and the fee schedule have all been swept.
* Five markets have therefore been falsified with numbers: crypto perpetuals, the micro E-mini, SPY and the US large
  cap equities, and in each case the reason is the ratio of the fee and the spread to the inventory's own move. The
  fifth is the demo account measured live, below.
* **The demo milestone closed on 2026-11-22: the instrument was proven and the strategy's edge was not there to pay the
  fee.** Three five-minute live windows through the relay and the operator's proxy: gross capture -0.41, +0.92 and
  +1.07 bps of maker notional against 3.36, 3.88 and 3.80 bps charged, net -3.77, -2.95 and -2.73 bps (`net_pnl_usd`
  -23.309, -15.7405, -11.7888). `[PNL]`'s own `breakeven_maker_rate` (-4.09e-05, 9.217e-05, 1.07135e-04) says the same
  in the venue's language: the line needs a maker fee at or below about one basis point, and the demo venue charges two.
  The structural ceiling is lower still, and it is a ratio rather than a window: the half-spread this instrument
  measures is 0.101 bps (the 2026-11-17 window's `[WIND-DOWN] spread_bps`), so a maker that captured a *whole* half-spread
  on every fill would still pay twenty times the fee it collects -- 2.00 / 0.101 = 19.8, and the same table for four
  markets is in [the fee history](performance/history-04-the-fee-is-not-the-wall.md).
  What the same three windows establish about the *infrastructure* is the other half: every fill, cancel, refusal, late
  fill and position reconciled against the venue's own statement at both ends of every session -- worst
  `equity_break_usd=-0.00386365`, one session comparing a nonzero position to the contract (`-1400` against `-1400`), and
  every fault named in a field of its own (`late_fill_reports`, `duplicates`, `refused=1`, `grew=<units>`). A cost
  boundary measured by an instrument that agrees with the venue to a third of a cent is a result, not a failure of the
  measurement.
* **A passive entry does not rescue that line, and the reason is the fill rather than the fee.** Five own-side runs on
  AMD, AAPL and TSLA put the clip inside our own touch, so the fee is the maker rate and `taker_trade_count=0`, and the
  fill probability is the one the queue model grants; the markout after the fill is -0.75, -0.33, -0.29 and -0.05 ticks
  on four of the five (+0.76 on TSLA), and the gross is -0.45 to -0.79 bps on every name against 2.2 to 3.2 bps charged,
  a third to a half of it the 0.35 per-order floor. The bar registered before the run (net +2 bps, markout +4 bps, three
  windows) fails on the two signs, and the third is one tracked session per name, which cannot move them.

* **The equity line is placed in hibernation rather than continued**, and its reasons are numbers rather than a
  shortage of effort: the fee floor binds on seventy-nine percent of order instances, no swept parameter moves the
  ratio by more than twenty percent, and separating a 941 USD capture from a 10,588 USD position term would take five
  hundred and six windows. The C++ core stays as infrastructure; what is closed is the direction.

## The demo line's three decisions, closed (2026-11-22)

| decision | the policy, and why it is the cheap one |
|---|---|
| an exit that did not fill, or a position that grew while it worked | one attempt and stop: `refused=1` or `grew=<units>` says which, the position stays on the ledger, and the operator restarts from a checked account. A re-sizing loop would be a state machine racing a venue that has just shown it is faster than the client |
| a recovery that could not resolve an inherited order | refuse to start: the query is asked again rather than read as "gone", `orders_unknown` counts it, and the run exits non-zero naming the symbol and the count. `tools/live/okx_probe.py` is what the operator checks the account with before the next start |
| a strategy whose gross capture is below the fee | recorded, not tuned: the windows above are the answer to the question the line asked, and a sweep is the wall the four earlier markets hit |

## What is open, and how each would be verified

* ~~Whether a US options venue pays a retail account for adding liquidity.~~ **Measured and closed**, and not on the
  fee: the exchange schedule was read rather than summarised -- a market maker adding liquidity against non-customer flow
  is credited 0.25 USD a contract, a customer order under 100 contracts is free on some routes, and the account's own
  schedule is 0.65 a contract with a 1.00 floor an order -- so the fee axis passed for the first time in this project.
  What closed the venue is the number of times a monthly series trades: 5 to 246 prints in two hours against its own price
  moving tens of dollars a contract, best R_max 56 against the reference of 71
  ([the studies](archive/studies.md)).
* **Whether a crypto venue offers a zero or rebate maker fee at a retail tier.** The recorded venues charge 0.0002,
  which is positive, so a claim of a negative fee needs a named venue, tier and pair before it is used.
* **Which instrument explains an inventory's move at the horizon it is held.** The MES measurement above is one row
  of that table, and a same industry instrument (SMH or SOXX for a memory name, MU options for MU) is the next.
* ~~Whether an options book can be read by this engine at all.~~ **Answered while the venue line was being closed**: a
  single series fits the readers, a chain does not -- it is thousands of instruments on one underlying, and the readers
  take one file at a time. That is a data-contract answer, and it is why the venue closed on activity before anyone
  argued about architecture.

## What this cleanup did not delete, and why

Nothing in `src/` or `tests/` is unused. `src/lines/legacy/` holds the L1 market maker family that
`src/app/strategy_factory.cpp`, `src/app/strategy_benchmark.h`, `src/backtest/` and the CSV and UDP feeds all
include; and each of the six tools that look unreferenced from `docs/` -- `fetch_okx_trades.py`,
`multi_day_check.sh`, `inspect_source.py`, `check_okx_book.py`, `benchmark_replay_windows.py` and `trace_order.sh` --
is documented in `docs/DATA.md` or `docs/USER_GUIDE.md`. What was actually redundant was generated or ignored: a
stale `site/` build of these documents and the working logs under `out/`, both of which stay out of the repository by
construction. Deleting a referenced strategy would break the gates that make every number above re-derivable, which
is the asset this phase produced.

**The second pass, recorded 2026-11-02.** The directory was flat at that point, forty-eight files in one list, and the
reader's problem was not that a tool was dead but that nothing said which tool answered which question. So the tools
are grouped by the kind of thing they do -- `gate/`, `sweep/`, `fetch/`, `study/`, `live/`, `bench/`, `legacy/` --
with `docs/TOOLS.md` as the map, and the two shapes of "cut a slice" became one entry point,
`tools/fetch/slice.py`, with a subcommand for each. One file was deleted: `lf_windows.sh`, which no document, no
other tool and no gate tier named, and which asked the question `equity_schedule_sweep.sh` already asks on the same
windows. The stale `site/` build was deleted again, because a build of these documents that is not rebuilt is a
second, older copy of every number in them.

## The eight lines, and what is left when they are all closed

The project set out to find a market where a personal account's quote pays for itself. It now has eight answers, each
one a number rather than an opinion.

| line | the number that closed it |
|---|---|
| crypto perpetuals, the micro E-mini, SPY | a fee that is a multiple of the spread the venue offers, so a quote cannot pay for itself at any width |
| US large cap equities (MU, MSTR, AMD) | the quoting margin was positive in 16 of 16 windows and the position term was 10,588 USD against 941, which is 506 windows to separate; and the fee floor binds on 79 percent of order instances |
| options at one day to expiry | the spread is payment for tail risk rather than a quoting edge, and the premium can be smaller than the fee floor |
| options from fifteen days out | the fee axis passed for the first time in the project, and the print count then failed: the best of eight classes is R_max 56 against a reference of 71 |
| funding rate carry, BTC, two venues, twelve months | 0 of 12 months clear the level and payback gates, and no run of a positive differential in any month earns the 36 USD round trip |
| a low turnover reversion rule | the sign does not replicate: 4 of MU's 8 windows positive, median net -23.34 cents a share, and the best window earned 149.76 while the worst lost 980.38, so it wins small and loses big |

**Those eight rows are data now, not prose.** `tools/study/viability.py` re-derives every quotient from the inputs the
rows carry, checks that the first gate to fire is the one each line is recorded as binding on, and prints what each
gate rested on. Two things in it are there because the alternative is a lie: a gate that was not measured prints as
`not measured` rather than as a pass, and a bound taken on the most favourable case -- the widest spread, the smallest
position move -- may close a line and is refused if it is ever read as an opening, because the best case passing
proves nothing about the rest. The MU row's 506 windows is not carried as a number of its own either: it is
`(2 x 10,588 / 941)^2`, at the two standard deviations the row names, so it falls out of the same two inputs the gate
is read from. The inputs are in `tests/fixtures/verdicts.json` and tier 1 of `tools/gate/verify_l2.sh` runs it on every
edit.

**Two of those inputs are no longer copies.** `python3 tools/study/viability.py --derive` runs the tools that produced them
and compares what comes back with what the fixture recorded: the low turnover rule over MU's eight windows returns a
median of -23.34 cents a share either way, and `tools/study/venue_ratio.py` over the option series returns 56 prints a fill
as the best of them either way. The option series that second measurement needs were bought again into
`data/v2/options/`, because the first copy lived in `/tmp` and nothing behind it could be re-derived once it was
gone; it cost 0.011938 USD and its print counts and R_max reproduce the table in `docs/ROADMAP.md` row for row. The
campaign is not in the gate, because it needs the archives and takes minutes where the gate runs on every edit.


## The frontier map: what kind of death each closure was

A closure is a boundary with a condition on it, and the condition decides whether the line deserves another hour. The
table above is the verdicts; this one is the same rows read by **why** each stopped, so that a reopen starts from the
assumption instead of from the number. Four kinds are worth telling apart, and the fourth is the one this project paid
for twice.

| line | kind | the assumption it is bound to | the cheapest test, and its trigger |
|---|---|---|---|
| crypto perpetuals, symmetric quoting at retail | arithmetic | a fee of 2.00 bps against a 0.101 bps half-spread, so 19.8 half-spreads of fee per fill | none while the account is retail. Trigger: **a maker fee at or below about 1 bps, or a rebate tier** -- `breakeven_maker_rate` across the recorded windows runs from -4.09e-05 to 1.07135e-04, which is the price of that trigger |
| micro E-mini | arithmetic | a commission of about half a tick against 0.0131 ticks captured a fill | none; the same wall one market over, and the row above is its general form |
| US large cap equities, the position term | arithmetic | 941 USD of capture a window against 10,588 USD of the same window's sigma, which is 506 windows | an instrument that explains the inventory at a fill's horizon: MES removes 8 percent of that term there against 61 percent at five minutes, and the second column of that table is what remains |
| options from fifteen days out | arithmetic | 5 to 264 prints in two hours, so the best `R_max` is 43 against the 71-print reference | a series that trades more at the same expiry; nothing cheap, and the row below is why the cheap alternative was refused |
| options at one to three days | **restriction** | the tail-risk restriction pre-registered before the measurement, `DTE > 15` | reopening is the owner's decision and not a measurement. What it would cost is one series' fill ratio: those are the only expiries clearing `R_max` 71 (254, 203, 113, 111 and 104 prints a fill) |
| funding rate carry, BTC, twelve months | arithmetic | 0 of 12 months clear the level and payback gates; no positive run earns the 36 USD round trip | a month whose differential clears it. The archives are free, so the scan is re-run rather than argued |
| **the wide-spread screen, and the UP instrument** | **method** | one REST read per symbol, ranked by half-spread alone, which read 8.51 bps and missed 10 to 90 percent of the width | the tiered screen: thirty reads twenty seconds apart, a two-tick width floor and a 500,000 USD notional floor, inside one 13:30-15:30 UTC window. Free, and the window is the only gate. **Done 2026-11-25**: the screen ran 13:31-13:40 UTC -- 127 of 555 clear 1.2 bps and 101 clear 2 bps of capture -- the download ranking put its two groups at four and eight, and the ladders measured them: **NES clears the bar at three ticks** (46 fills, closed +9.07 on 5 of 7) and is the second seat, while **SSV** (14 fills at one tick, 5-22 thousand prints a day) and **CT** (eighteen ticks out at 14 bps) are closed, and **OL** joins them on the same wall -- 13 fills a window at three ticks with `fees_bps` exactly 2.00 on all seven days, so what refuses it is turnover rather than rate |
| **the fine-tick deep-book branch** | **method, a small-size cell: it passes at one and ten contracts and fails its own hundred-contract bar** | a tick under 2.5 bps against a book at least four ticks wide, where 7 to 28 bps of distance is ten to forty ticks -- the branch the `--quote-distance-bps` rule exists for | CT is closed at 2 to 12 fills a window. The two representatives were run at their registered distances over the same seven days (2026-11-26): **PROS at ten ticks reads a median of 59 fills** with a closed median of **+5.82** on 4 of 7 and a net of -12.50, and **BLUR at thirteen reads 33 fills, a closed median of +31.74 and a net of +26.12, positive on 5 of 7** -- the only cell in the second pool to clear both the fill floor and the sign. The branch is therefore not written off. What stands between the cell and a seat is **size**: BLUR's maker notional is 0.13 to 1.07 USD a window, one day inside it is -283 bps, so the next run was registered as ten times the size at the same thirteen ticks, keeping a positive closed median on 5 of 7. **That run is done (2026-11-26) and the cell survives it**: at ten times the size BLUR reads a median of **35 fills**, a closed median of **+23.66** and a net of **+12.41**, positive on 5 of 7 both. The capture decays from +31.74 as size should make it decay rather than collapsing, and what is left open is absolute money -- 0.67 to 10.63 USD of notional a window -- and the one day inside the seven that reads -283 bps net on three fills. **A hundred contracts is where it ends, by the bar registered before that run**: 38 fills, a closed median of **+9.32** and a net of **-2.87** -- another 61 percent of capture gone, under the +10 floor the registration named as the line between size cost and luck, with the fee climbing to 2.13-42.84 bps as the quote grows into the prints. So the cell is a **small-size phenomenon**: it earns at one and ten contracts and stops earning at the size where the notional (6.7 to 100 USD a window) is real money. **And the fee lever was then measured (2026-11-26)**: the same ten-tick cell with `--post-only` reads `fees_bps` **2.00 on every day** -- the fee condition the trend line's entry demonstrated -- and the capture collapses with it: a closed median of **-6.06 on 2 of 7** and a median of **29 fills**, under the thirty the seat bar asks. The original cell's +5.82 lived on its taker fills, so the lever the record named is **refused** and PROS stays closed on fee |
| **the toxicity gate at ten contracts** | **method, closed again by a longer sample: the twenty-eight-day advantage was the window** | the state gate on the amend, asked at two thresholds of the jump detector (`--jump-ticks=2`, then the registered `=3`) | the control (`rs_up10.csv`) reads a closed median of **+10.32 on 5 of 7** and a worst net day of **-202.88**; `=2` reads **+2.05 on 4 of 7**, worst **-76.38**; the registered `=3` reads **+0.76 on 4 of 7**, worst **-76.38**, settled **-13.56**, leave-one-out **-6.79** at 44 fills -- the tail clause clears -120 by 43.6 bps and the median clause fails on the day count. The stricter threshold is **dominated** by the looser one: identical on four of seven days, including the worst, which is toxic under both definitions; worse on two of the three that move. The cell and its three arms are `tools/sweep/up_ten_contract_cell.sh`, so the next reader re-runs it instead of rebuilding it from a description. **Re-measured on twenty-eight days (2026-10-30..2026-11-26, 2026-11-28) and the verdict above is contradicted**: `f1_tox2` reads a closed median of **+16.56 on 21 of 28** and `f1_tox3` **+15.35**, both against the control's **+12.27 on 22 of 28**, with the worst day 5.5 bps smaller (-70.00 against -75.19) and the leave-one-out medians higher (16.19 and 14.52 against 11.18) -- so the median looked available from the same lever at this size, and what refused the row was the **fill floor** (35 against 40) at a 44 percent dollar cost (0.2048 against 0.3630 USD a window). The seven-day sample held one tail direction, which is why its "dominated" reading described that week rather than the lever. **Re-measured a second time on the sixty-day arm (2026-09-28..2026-11-26, same day) and the twenty-eight-day advantage does not replicate**: over the 59 days both arms filled, the control reads a closed median of **+17.22 on 44 of 59** with a net of **+14.79** against tox2's **+14.52 on 43 of 59** and **+8.16**, and 0.3097 against 0.1670 USD a window. The month the twenty-eight-day window excludes is what decides it -- 2026-09-28..10-29 reads control **+17.27 on 22 of 31** against tox2 **+9.77 on 22 of 31**, net **+9.56** against **+6.16**, worst day -40.89 against -53.75, worst multiple 2.37 against 5.50 -- so the gate loses capture out of sample and its tail does not improve there either, which makes the twenty-eight-day reading the window rather than the lever. **The row is closed**: what would reopen it is a state gate that beats the control's median on a month its threshold was not chosen in, which is the bar the next candidate is registered against. **The neighbourhood was then measured rather than assumed
(2026-11-28)**: 1, 2, 3 and 4 ticks read +15.33, +14.52, +14.24 and +14.24 closed on 43, 43, 45 and 45 of 59 with 30, 31,
31 and 31 fills, against the control's +17.22 on 44 of 59 -- a **smooth plateau below no gate at all**, so the seven-day
reading was not threshold noise, and the mechanism does not pay at any value of its own parameter. `--jump-ticks` is an
integer, so the parameter's own grid is the neighbourhood and a percentage band is not expressible on it. The throttle arm (`--throttle-adverse-bps=15 --throttle-units=0`) stays refused: +8.10 against +12.27, 20 of 28, and worse on every column. **Re-read at the instrument's own latency (2026-11-29 UTC, twenty-six arms over sixty days at 10 and 100 ms): the plateau is not a plateau.** At 10 ms the three arms `--jump-ticks=2`, `3` and `4` are **byte-identical on every column** (+15.44 closed, 42 of 59, 32 fills, 0.7375 USD) while the control reads +13.03, so the gate beats the control at 10 ms and loses to it at 100 ms (+15.25 to +15.94 against +16.32). Two things follow and one of them is a check, not a finding: either the flow trigger dominates the jump threshold above two ticks, or the flag is not reaching the engine -- and the separation is **one day at two values with `--amend-on-toxicity` on and the flow guard's share counted**, registered here before it runs rather than after. The identical rows are the reason to look at all: three settings that produce one run are either a lever with a dead region or a wiring defect, and the difference matters to the row's kind. |
| **the UP configuration** | **method, closed at zero latency; the fee and the route both bind** | quoting at the touch, where a 2 to 3 tick spread cannot pay 2.00 bps | `--base-spread-ticks=3 --refresh-price-ticks=1 --edge-cover-ticks=1` reads +2.01 to +3.12 closed at zero latency, and the fee rises from 2.00 to 4.5-10.3 bps at 10 ms, 7-16 at 30 and 13-129 at 80, with the capture falling from +2 ticks to +0.05..+0.99 at 10 ms and negative from 30. The measured route is 77 to 118 ms a placement direct (two runs the same day) and 414 through the proxy. What is left is a few-millisecond round trip and the fee tier |
| **the maker's entry gating** | **method, one variant closed and one open** | the decision rather than the delay: a jump cooldown and an asymmetric refresh, both off by default | at 80 ms both fail -- fills fall to 0-4, because every quote there is stale on arrival and there is nothing to save. At 10 ms the cooldown was recorded as killing the flow (**0-1 fills**), and **that row is withdrawn rather than quoted**: the window was multiplied into microseconds against a millisecond clock, so a "40 ms" detector read **forty seconds** (found 2026-11-26 while wiring the toxicity switch; `l2_strategy_test` now pins the millisecond arithmetic). Re-measured through the fixed unit -- a 40 ms window, two ticks, a 500 ms hold -- the same frozen cell fills **30** times a window against its control's **30**, at a closed median of **+6.02 against +5.37** and a worst day of **-53.37 against -66.80**, with one positive day fewer (4 of 7 against 5): a mild tail-narrowing, not a flow killer. **The asymmetric refresh** halves the fills and turns the closed median from -4.61 to **+12.40 on 6 of 7 days**. That is under the thirty-fill floor, and neither widening the clock to eight hours (49-93 fills, median **-1.89**, 3 of 7) nor bringing the closing side in (median +11.41 after 12.40, 4 of 7) reaches the bar -- the two hours are the best part of the session and the skew trades capture for turnover. The open bar stays 30+ fills a window with a positive median on 5 of 7. **The asymmetric refresh's flag was labelling a different rule (found and fixed 2026-11-26).** `--advance-debounce-ms` was turned into microseconds by multiplying by 1000 and compared against the view clock, which is **milliseconds** on an OKX cut (`1794834900007`), so the recorded cell's "40 ms" debounce waited **forty seconds** of book time for the fair price to settle -- which in a moving two-hour book is "the advancing side almost never advances". `common/clock_units.h` now derives the unit from the timestamp's magnitude and both strategies use it, with a test on the OKX clock. The two arms measured on the fixed binary over the same seven days: at the label's 40 ms the cell fills **22 to 54** times a day with a closed median of **+5.37** and a net of **+14.25** on 5 of 7; at the 40000 that the old code was doing it fills **3 to 7** times with a closed median of **+36.40** and a net of **+90.25**, and one day of that arm reads **-582 bps** on three fills. Neither reproduces the recorded +12.40 or +9.83, which is consistent with the record's own statement that the cell is recorded rather than re-derived -- and now with a mechanism attached. Every cell that carried that flag was measured with the 40-second debounce. **The debounce is settled at 40000 (40 s) on both seats (2026-11-26).** Re-measured in the window the wind-down is priced in -- 15:15-15:30, seven days, `--settle-residual` on -- the two settings separate the same way the two-hour window did: at **40 ms** UP's settled median is **+4.62** on 4 of 7 days with 15 to 32 fills and NES's is **+10.14** on the 5 days it left a residual; at **40000** UP reads **+29.64** on 6 of 7 with 4 to 9 fills and NES **+24.70 on 7 of 7** with 6 to 26. The two-hour window says it in the other direction again (22-54 fills at +5.37 closed against 3-7 at +36.40), so the mechanism is not a property of the hour: **suppressing the advancing side is where this data's capture comes from**. The frozen configuration therefore carries `--advance-debounce-ms=40000` **explicitly**, and the label now means what it says because `common/clock_units.h` does the conversion. **And the size it was settled at was then asked (2026-11-26)**: the same cell at **ten contracts** reads **50 fills a day** (against 30), a closed median of **+20.30 on 5 of 7** (the bar: positive on five, at least half the one-contract cell's +5.37), `fees_bps` **2.00 on every day** -- post-only still holds at the larger clip -- and a net median of **+0.73 USD a day** against the one-contract cell's cents, with a tail (one day -202.88 net bps) and the inventory reaching the ten-contract cap. So the suppression is **not paid for in fills** at ten contracts on this window, which is what the open item asked; whether ten is the right size is a different question, and the ladder to twenty already showed the worst day doubling. **And the tail was asked at that size (2026-11-26)**: the same cell with `--wind-down-skew-minutes=15 --wind-down-end=15:30` takes the median absolute residual from **560M to 195M units** and the settled median **from +11.33 to -5.43**, with the closed median falling +10.32 to -2.13 and the net money from **+0.73 to -0.33 USD a day** -- refused again, and this time it costs a real dollar rather than bps of a tiny notional. (The ten-contract control's closed median is **+10.32**; an earlier draft of this row said +20.30, which is the fourth sorted value rather than the median, corrected here.) |
| **multi-layer quoting** | **method, built; it buys fills and gives up capture on the numbers that re-derive** | one passive layer three ticks behind the touch, which a deeper sweep steps over | two layers (three and four ticks) inside the same refresh and the same `--post-only`: at 10 ms with one contract, fills rise from 17 to **26** a window (one day at 37) and the **recorded** closed median from +12.40 to **+26.18** on 5 of 7 days. Two layers at two contracts lifts the count to 29 and drops the median to +4.53, which is the size result again. `max_abs_inventory` goes from 3-9 to 4-10 contracts and reaches the default cap of ten, so the layer is a sized decision. **The two capture numbers are recorded rather than re-derived**: the same flags read 26 fills and **+9.83**, and the one-layer row reads **19 fills and +17.93**. **Archived 2026-11-26**: no flag set in the record produces +26.18 -- the cell's own flags with the debounce at forty *seconds* (the arithmetic of the cooldown defect) re-read the same seven days to the digit as the forty-millisecond arm, so the unit is excluded too -- and the recorded number is deprecated in favour of **+9.83**. With that number the layer buys **fills** (26 against 19) and gives up **capture** (+9.83 against +17.93), which is the opposite of the verdict the recorded table carried |
| **the trading window** | **method, measured over four blocks and closed** | a fixed 13:30-15:30 window, widened to eight hours at the cost of the edge, then -- because the night is denser than the afternoon -- questioned as selection | the half-hour profile first: half spread 4.78-7.10 bps in every bucket, so quiet hours are thin rather than wide, and the flow dies only after 16:00 UTC. Then the same frozen cell over four blocks: 13:30-15:30 gives 26 fills a day with a closed median of **+9.83** (the re-derivation; the recorded +26.18 is archived 2026-11-26 as unreachable) and a net median of **+15.13** on 5 of 7, 08:00-13:30 gives 61-97 fills and a net median of **+4.59** on 4 of 7, 00:00-08:00 gives 51-152 fills and **-16.51** on 2 of 7, 16:00-24:00 gives two fills in eight hours. So the window is not selection -- it is the only block clearing 30 fills with a positive median on 5 of 7 -- and density cannot be the gate that selects it, since 1.5 a second opens the night too. The night's loss is mostly carried inventory (ten contracts -16.51, three -6.80, one -7.20) and the tape's own markout is depth rather than hour -- -0.03 to -2.99 bps over every print, +0.34 to +5.69 over the prints that reached two ticks or more (positive in thirty-one of the forty buckets measured, 00:00-19:30, the two hours +1.21 to +2.11) -- with the deep prints *more* frequent at night (719 at 00:00, 1,153 at 05:00) than in the two hours (410 at 13:30, 733 at 14:30). What differs is our own fill set, +0.71 bps a closed fill against +0.07 in the morning and -0.09 at night, which is the open measurement. The handover is priced now as well: `--settle-residual` puts the residual through the far touch plus a tick with a 5 bps taker fee, which costs 0.73-4.88 bps a day in the two hours and leaves a settled median of **+11.22** on the same 5 of 7, so the window survives the worst case; and the round trips live 0.62-4.37 seconds there against 1.53-10.75 at night, so the time stop a long-dwell diagnosis would have justified had nothing to act on and was not built. Our own fills bucketed by half hour (`okx_fill_profile.py`, from the trade stream every replay writes) close the per-bucket question too: across the night's sixteen buckets the net a bucket moves is **-2.00 to +3.00 contracts** and the share of fills that open a position stays **37-62 per cent**, so the loss is the same churn spread evenly rather than a few bad buckets a gate could switch off |
| **the link** | arithmetic (infrastructure) | 77 to 118 ms a placement on a direct kept-alive tunnel (two runs on 2026-11-25) and 414 through the operator's proxy -- the proxy's upstream is the larger half, and 98 ms of the direct path is Cloudflare reaching the venue's origin; a `post_only` quote at the touch was declined **12 of 12** at a 113 ms round trip, so the quote arrives marketable on every attempt | a colocation beside the venue's matching engine, because 10 ms already costs two to five times the maker fee; `tools/live/okx_probe.py rtt` measures it and costs nothing to re-run |
| **`trend_l2`, the signal line** | **method, the passive entry measured: the fee condition holds and the capture does not** | it pays the **taker** fee on every entry when it crosses: 514 of 514 fills in the pinned window, `fees_paid=2.57` at 5 bps, and `--post-only` on the *crossing* rule declines **1,814 of 1,814** quotes. The family's gross was measured at **+6.09 bps at a 30 s horizon** on BTC with the depth-conditioned variant smaller at +3.40, against a taker round trip of 10 bps of fee alone, so the best net that family reached was **-3.88** | a **maker-first entry, which is built and now measured**: `--trend-entry=side=own[,ticks=N][,max_age=VIEWS][,cooldown=VIEWS]` prices both legs inside the touch -- `entry_price` is one function for entry and exit -- so with `--post-only` the portfolio line reads `taker_trade_count=0`, `fees_paid == maker_fees` and `fees_bps` exactly **2.00 on every day**, which is the fee condition the row asked for, **and the capture does not follow**: on UP over the same seven days the net is -2.00 to -11.28 bps with at most one day positive in any of the three deadbands (max_age 20, 60, 200), against the 4.00 bps a maker round trip costs. The pilot day also showed what the flag alone does: without `--post-only`, 54 of 69 fills are taker (21.26 bps of fee) because the quote is computed at the view's book and arrives ten milliseconds later. What would reopen it is a signal whose gross clears 4.00 bps on the fills a queue grants -- this one reads 0.00 to +2.73 on the days it closes at all. **The signal was then replaced and the bar asked (2026-11-26)**: `--trend-signal=burst` takes the maker's own event -- a mid range of two ticks inside 100 ms of book time, accepted only when the displayed-depth imbalance is 0.5 of one side on the same sign -- holds it 200 views and keeps the framework's three exits, with the entry priced inside the touch so the fee reads exactly 2.00 on every day. Over the same seven days it reads **UP: 8 fills a window, 1 of 7 positive, -5.18 closed** and **NES: 6 fills, 5 of 7 positive, +2.12 closed / +0.12 net** -- the line's best day count in any cell measured, at about half the 4.00 the round trip costs. Neither seat clears it, so **`trend_l2` is sealed as a family** by the owner's instruction and on this number: the signal is not empty (NES says five days of seven) and the framework's capture is still under the fee. One number reopens it -- a seat whose burst fills average above **+4.00 closed** -- and nothing else does |
| **`execution_l2`, the schedule line** | **method, built and unmeasured** | it has no number at all: the only measurement in hand is the fee differential it would trade against -- a maker fill at **2.00 bps** against a taker one at **5** -- and the 83.2 ms amend that would let a resting child follow the book instead of re-crossing 163.1 ms. The tool that would measure it (`--algo=T WAP:N`, `--algo-entry=CROSS\|POST:SECONDS`) has a unit test and no replay | implementation shortfall on a recorded window: the parent's arrival mid against the average fill, split into delay, impact and fee, with the maker share beside it. The trigger is a shortfall whose impact or fee half a passive peg plus an amend would halve; **absent that number the row is not a frontier yet, only a built executor**, **Fixed 2026-11-26, and the cross arm now executes exactly one parent.** Two defects were behind it. A working *crossing* child was pulled and its slice re-sent on the next view, so at a 10 ms order latency the same slice was submitted again while the first was still in flight -- **51 children and 5.1 times the parent**; an IOC now blocks the next child until its own report arrives, which is what `execution_l2_test` pins. And the horizon was compared against the raw view clock, which is **milliseconds** on an OKX cut (`1794834900007`) and microseconds on the Deribit fixtures, so a 7,200-second parent read as an 8.3-day slice interval and sent **one** child; `clock_units_per_second` derives the unit from the timestamp's magnitude. After both: `filled_ratio=1`, 16 to 20 children over the window, and the first IS numbers -- `is_filled_bps` **-20.85** on UP and **-159.08** on NES for 11-16 (favourable to the seller, because the market drifted down over the two hours), `is_fees_bps` **5.0 to 5.4**. **The peg arm cannot be taken with `--post-only`**: its fallback crosses by design and post-only refuses exactly that, so the arm filled **0 of 688 to 708 children** -- it has to run without the flag, which is the next run. Two reporting fields read 0 (`span_seconds`, `complete`) because the summary divided the same raw clock; **fixed 2026-11-26**: the parent's deadline and span now take their unit from the clock (`common/clock_units.h`), so a two-hour parent on a millisecond cut reports `span_seconds=7200 complete=1` where it read `0` and `0` — proven on UP 11-16 through the binary, and pinned by a millisecond-clock case in `pipeline_accounting_test`. Nothing on this line is yet comparable to `--settle-residual`'s 0.73 to 4.88 bps: that number prices the end-of-window residual, while this parent works the whole window, so its result is the window's drift plus the execution. **The last-fifteen-minute arms, in dollars (2026-11-26).** A ten-contract sell worked over 14:45-15:00 -- the window `--settle-residual` prices -- reads, as `net_usd` a day: **UP** crossing +0.4643, +0.2167, +0.1754, +0.2446, -0.1898, +0.5833, -1.1144 (median **+0.2446**, 5 of 7) against posting +0.3649, +0.2157, +0.1674, +0.2121, -0.1918, +0.5813, -1.2253 (median **+0.2121**, 5 of 7); **NES loses on both arms** -- crossing median **-0.4001** on 1 of 7, posting **-0.3793** on 2 of 7. The bps columns read n/a on the pure-crossing days because `fees_bps` divides by the maker notional and a taker-only execution has none, so the comparison with the settle number needs the `[EXECUTION_ALGO]` decomposition, which the sweep does not parse yet: that capture is the next step, and until it exists these dollars are the fifteen minutes' drift plus the execution rather than a shortfall. **The three close-out arms, and the decision to keep `--settle-residual` (2026-11-26).** Ten contracts sold over 15:15-15:30 on both seats. **market+cross** clears its parent on 7 of 7 with `is_total_bps` medians of **11.08** (UP) and **13.33** (NES); **twap:10+cross** also clears on 7 of 7 at **-26.64** and **+21.65**; **twap:10+post:60** -- the passive arm -- **never clears**: 0.5-0.7 of the parent on UP and 0.6-0.8 on NES, because a sixty-second rest at the near touch is not enough queue on these books. Its blended fee does land where the premise said it would -- `is_fees_bps` **1.00 to 3.42** with `maker_share` 0.25 to 1.00 -- so what fails is the **fill guarantee**, not the fee. And the bench the arms had to beat is below all of them: the same window's `--settle-residual` reads **0.40 to 9.19 bps** (median 1.56 on UP, 4.01 on NES), because it crosses the *residual* at the far touch while these arms sell ten contracts through the book. The fourth arm -- peg plus retreat amend -- was built and run on the same window (2026-11-26), and it does not clear the bar either: `--amend-instead-of-cancel` on this line is the resting child's **follow** (a one-tick deadband, both directions, one round trip in place), the same passive arm plus that flag read `filled_ratio` **0.5-0.7 on both seats** against 1.0 required, `is_total_bps` -17.68 on UP and +4.83 on NES, and NES's fee fell to 1.00-2.62 as `maker_share` rose -- so the follow buys price and fee and pays for them in clearance, because every amendment re-queues the child at the back of the level it moves to. So the existing wind-down stays, and what a future arm has to show is a position cleared inside fifteen minutes **and** a cost under one-and-a-half to four bps, which no arm has yet met |
| **burst and trend, the horizon** | **method, tested and closed** | a 30 s horizon against a 10 bps taker round trip, then the same burst with both legs passive and a longer hold | done on the five BTC days on disk: each day's best horizon pays +1.33 to +6.09 bps of gross against the 10 bps toll, so all five net -3.91 to -8.67, and one net cell of the fifteen the three-horizon run prints is positive -- the 2020-04-01 one -- with a negative median on all five. The direction is real and its size is a fraction of the fee, so nothing here is left to try at this cost |
| **the latency column** | **a defect in the instrument** | the replay dropped a cancel that raced its placement, and the collapse it produced was read as a property of the configuration | done, 2026-11-25: the 5 ms row went from 9 fills to 901. What is left is that a two-hour window cannot price one millisecond and above |
| **the leader-state gate (`\|ΔBTC\|`)** | **method, closed on the twenty-one days it was never measured on** | a state gate found on seven BTC days: fills taken while the leader's 3 s return was flat were expected to carry a better markout than the pooled fills, and the direction was supposed not to matter, so the state to gate on was `\|return\|` | the counterfactual on 21 out-of-sample days (2026-10-30..11-26, `tools/study/leader_state_out_of_sample.py`): 2,518 fills, and the flat bucket (`-2..2` bps, 69 percent of them) reads a **mean markout of -0.12** against +1.85 in `-10..-2`, +0.41 in `2..10` and +5.75 and +5.32 in the two tails -- so the flat bucket is the worst of the five and **below the pooled mean**, and the effect **reversed** rather than decayed (in sample the moving buckets' means were -3.2 and -3.7). Dropping the moving fills costs **31 percent** of them, so the second clause fails too. A reopen changes the bucket -- the median column reads +2.16 to +3.08 and separates nothing either -- or the horizon, never the threshold. **The line is then closed outright by the owner's decision of 2026-11-28, on the clock rather than on the sample**: the measured round trip is 77 to 118 ms a placement and 76 to 78 ms a cancel, so a gate whose trigger is BTC's instantaneous state acts on a state that has already turned by the time its cancel reaches the venue -- the same wall the lead-lag row below closes on, reached from the other side. The rerun over corrected records was stopped rather than finished, and no further compute goes to the line; what would reopen it is a cancel round trip shorter than the state's own life, which is a venue question and not a measurement this tree can make |
| **the recording flag** | **a defect in the instrument, cause found and fixed** | `--record-orders` was documented as changing no number, and it changed the run | done, 2026-11-25: the decorator forwarded `process_bbo` and not `process_l2_top`, whose interface default answers `process_bbo`, so an L2 feed arrived at the engine as a BBO feed and the queue accounting never ran -- 207 fills with `queue_ahead_consumed=0` against 123 with 142,572,001,537. With both forwarded (and the six queue queries too) the same day, window, cell and input read **123 fills on both sides** with every queue field equal, and `order_recorder_test` pins the forwards. The hypothesis this row carried -- the recorder stamping untimed reports -- was wrong and is replaced by the measurement |

**What the 2026-11-28 UTC unit fix reaches, and what it does not.** A defect in the instrument does not re-open every row: a
row is contaminated only if its *measurement* passed through one of the four call sites, so the audit is a lookup on the
command each row names. Nothing here was re-run to decide the class -- the evidence is the tool's own arguments
(`tools/sweep/up_ten_contract_cell.sh` defaults `LATENCY=10000`, `tools/study/fill_markout_by_state.py`'s CELL passes
`--order-latency-us=10000`, `okx_maker_baseline.py` defaults `--latency-us=0`) and, for the horizon row, the unit function
itself.

| the row | what its measurement ran through | class |
|---|---|---|
| crypto perpetuals; micro E-mini; the equities position term; options at fifteen days; the funding carry | a fee schedule, print counts and free archives -- no matcher clock | **clean**: arithmetic on a schedule or on data |
| the link, and the post-only decline rate | `tools/live/okx_probe.py rtt` on the host -- 77-118 ms a placement, 12 of 12 quotes declined at 113 ms | **clean**: a wire measurement, and 309 of 343 declined on 2026-11-28 confirms it |
| `tools/study/book_lead_lag.py` | two 400-level archives, returns in bps, a cross-correlation -- no engine | **clean** |
| the wide-spread screen | one REST read a symbol, ranked by half-spread | **clean**; the ladders that followed it are not |
| the leader-state gate | closed by the owner on the link's own 77-118 ms | **clean by decision**; its 2,518-fill measurement is a record, and records are the row below |
| the cell family -- control, the four toxicity arms, the debounce ladder, the A-S ladder, the layer arms, the four window blocks, and both seats | `up_ten_contract_cell.sh`'s default `LATENCY=10000`, which was **ten seconds** | **contaminated** |
| `fill_markout_by_state.py` and everything that reads its `rec_*_orders.csv`: `fill_decomposition`, `fill_basis_asymmetry`, **`gate_latency_counterfactual`** | the same `--order-latency-us=10000` in its CELL | **contaminated**: the counterfactual's 75 ms window is arithmetic on fills a ten-second replay produced, so its window is clean and its fill set is not |
| **`trend_l2`'s horizon on the 2020 BTC days** | `clock_units_per_second` answered milliseconds for a microsecond epoch, so the registered 30 s horizon ran as 30 ms | **contaminated, and this is the row the audit found outside the latency flag** |
| `execution_l2`'s implementation shortfall | a "10 ms" order latency that was ten seconds | **contaminated**: its subject *is* the delay |
| the UP configuration's latency column | arms at "10", "30" and "80 ms" that were 10, 30 and 80 s | **contaminated**: same, and it is the column the row's verdict rests on |
| the maker's entry gating; multi-layer quoting; the trading window | cells at "10 ms" | **contaminated as numbers**; each row's *closure reason* is a comparison of two arms under the same contamination, which is why the owner may hold them without a re-run |
| the latency column; the recording flag | already defects, already fixed | **defect rows**: re-measured, never quoted |


**One row's *mechanism* claim is not independent of the defect, and it is the toxicity gate's.** Its closure rests on "a
smooth plateau below no gate at all" -- every value of `--jump-ticks` reading the same, and all of them below the control.
A saturated execution model produces exactly that shape: when every quote is ten seconds late, no state gate can
differentiate, and the control's own numbers are depressed with theirs. So the plateau is consistent with the defect as
well as with the market. The owner's decision to hold the row stands -- the second month reversed the sign, and a reopen
changes the mechanism -- and what the audit adds is only that the justification is not clean: one arm over seven days at
`--latency-us 10000` (= 10 ms now) would re-derive it if the row is ever reopened for another reason.

**The first check, cheapest and registered here before it runs: the volatility halt's threshold on one window.** The row
that says "every value from 1.0 to 50.0 lands in the same place" was measured on a speed inflated by the old divisor, and the
0.05 s floor capped that at about five times rather than a thousand -- so the *parameter may now be alive* and the row that
read "the threshold carries no information" may be a defect rather than a market property. **The bar**: on the frozen cell
over the same two-hour window, `--pause-ticks-per-second` at 9 (the default), 20 and 50 must separate -- fills or a closed
median that orders them consistently -- for the row to reopen; if all three read within the sample's own spread of each
other *and* of the control, the closure stands and `docs/L2_FLAGS.md`'s "carries little information" is a statement about the
market's gap distribution rather than about a divisor.

**Run 2026-11-28 UTC, the frozen cell over 2026-11-16..22 at 13:30-15:30 UTC with `--latency-us 10000` (10 ms again).** The
parameter is alive and the frozen value is on the right side of it:

| `--pause-ticks-per-second` | fills median | closed median | positive | pauses median |
|---|---:|---:|---:|---:|
| **9** (the frozen default) | 52 | **+16.82** | **6 of 7** | 45 |
| 20 | 49 | +13.85 | 6 of 7 | 8 |
| 50 (about off) | 47 | +11.79 | 5 of 7 | 0 |

Three values in one order, and the pause counts say the lever is what moved them: loosening the halt costs **5.03 bps of
closed median and one positive day**, with the adjacent gaps (2.97 and 2.06 bps) bigger than nothing but inside what a
seven-day sample wobbles. **So the row reopens as a lever whose frozen value is already the best of the three tested**, and
`docs/L2_FLAGS.md`'s "every value from 1.0 to 50.0 lands in the same place" is **refuted rather than provisional**. What the
sample does not say is where the optimum sits between 9 and 20; a lower threshold is a new arm with its own bar, not a
footnote here.

**And the same run is the sensitivity cut.** The `pause=9` arm *is* the frozen control at the real latency, so the same seven
days, same flags, differ from the recorded row in one thing only:

| frozen control, 2026-11-16..22 | fills median | closed median | positive | worst day |
|---|---:|---:|---:|---:|
| recorded 2026-11-27, `--latency-us 10000` = **10 s** | 50 | +10.32 | 5 of 7 | -202.88 bps |
| now, `--latency-us 10000` = **10 ms** | 52 | +16.82 | 6 of 7 | -42.79 bps |

So the family **must** be re-recorded, and in the strategy's favour: the recorded rows were measured on a link a hundred
times slower than the account has, and the level the real one gives is higher, not lower. A reader re-derives both tables with
the cell's own flags -- `bash tools/sweep/up_ten_contract_cell.sh --arm f1_control --days 2026-11-16,...,2026-11-22` for the
second row, and `tools/study/live_knobs_ab.py --days <day> --extra "... --pause-ticks-per-second=N"` for the first -- which is
why nothing here is a pinned block: **these two tables are measured, not pinned**, and the next re-record is where they become
part of a cell.

**The re-record's bar is the cell's own** -- `40 fills or more`, a positive closed median on `5 of 7`, a worst net day at
`-120 bps` or better, the settling convention unchanged, and every arm on the same days it was recorded on. What it is *not*
is a new threshold or a new arm chosen after these numbers were seen. What remains after it, in the order this audit set: the
two seat floors, then the A-S and debounce ladders -- each on the days it was recorded on -- and the record-derived studies
still wait for a reason, because `fill_basis_asymmetry` is a one-month reading that is not a row to quote yet.




**A reopen changes the method, never the margin.** The method is the sampling resolution, the execution mechanism (taker
against passive, a marketable limit), the holding period, the state gate on the entry, or the fee tier -- the five things
the rows above say were changed. Re-running the same window with a different numeric threshold is not a reopen: it is the
window selection this record refuses, and the only thing it reliably produces is a row that looks better. The bar is
registered before the run, in the section that opens the line, the way the passive-entry bar (net +2 bps, markout +4 bps,
three windows) was written before those five replays existed.

**A reopen is one command and one registration row, not a proposal.** Every parameter these rows were measured with is a
flag or a driver default, so re-testing a closed window, seat or ladder is
`bash tools/ops/jobq.sh add <name> --artifact <csv> --consumer "<the tool that reads it>" --bar "<the row's own bar>" --
bash tools/sweep/up_ten_contract_cell.sh --start HH:MM --end HH:MM` and nothing else: the cell's defaults reproduce every
recorded UP row to the digit, `--symbol` and `--tick` move it to another seat, `--debounce` and `--pause` to another arm,
and `tools/study/window_admission.py` reads the verdict off the two CSVs. What the reopen keeps is the **bar**, because a
row re-read without one is the window selection this page refuses -- and one line in a job file is what that costs.

**And a precondition unlocks a row only where it moves that row's own number.** "The executor improved" is not a trigger
by itself. The `12:30-14:30` window was refused on its thin-day share (21.4 percent against the 15 percent floor) and on
`CE(0.02)` (+13.29 against the baseline's +14.75), and nothing in the record binds either clause to the post-only decline
rate: that rate is a live-link figure (12 of 12 declined at a 113 ms round trip) while a window row is a replay figure,
and the cell already carries `--settle-residual --settle-slippage-ticks=1` in its base flags, so these rows were measured
with the settlement convention on and it is not a precondition still outstanding. So a lever that claims to unlock a row
carries the same one-day two-value smoke a new flag carries before a ladder runs -- it shows the number the verdict rests
on moving. A benefit that is only *expected* to move it is a re-run under a new name.

**An arithmetic row is revisited when its trigger fires and not before.** The trigger is a number in the table -- a fee, a
print count, a variance -- so "the market may have changed" is not one. That is what keeps a hard wall from consuming the
compute that a method row can still turn into a measurement.

**The fourth kind is the one to be afraid of.** A defect in the instrument looks exactly like a market boundary until
someone traces it: the latency column closed the equity line on a row that was nine fills and -1143.75 USD, and the row
was the replay discarding the strategy's own cancels. A row of that kind is re-measured, never quoted, and the first
question about any row that looks too clean is which mechanism produced the number rather than which market produced it.

**Three things survive all of them.** The engine: a market data handler, a matching engine, an order state machine, a
queue model and a fee model, re-derived by four gate tiers on every commit. The criteria, which turned out to be the
same three in a fixed order -- **the fee, then the position's own move, then the number of actions a window contains**
-- with the binding one moving down that list on each new venue. And the recipe, which is what the eight lines actually
bought: **one question a step, stated before the step; the measurement named before the money is spent; every claim
re-derived by the binary; and two non-adjacent windows before anything is believed.**

Total spent on data across all eight: **1.27 USD**, of which the funding histories were free.

## What a verdict rests on: the factors, and which of them are measured

A conclusion here is a quotient, and a quotient is only as good as the factors that moved it. The 2026-11-28 iteration on the
wire made that concrete: three of four proposed latency levers turned out to be claims about a segment that is **12 ms of a
77-112 ms round trip**, and the measurement that said so took ten minutes. This is the standing list of the factors a verdict
can rest on, and which of them this tree actually measures.

| factor | what it moves | measured? | what would pin it |
|---|---|---|---|
| the hop to the venue's edge (TCP) | 4.0-4.6 ms of every order and cancel | yes — `probe-venue`, 2026-11-28 13:12 UTC, three samples | nothing; it is 5 percent of the trip |
| the TLS handshake | 8.1-10.7 ms, once per connection and not per order: the order path holds a persistent socket | yes — same run | how long that socket lives, if the relay ever re-dials mid-window |
| the venue's answer after TLS | **64.8-100.0 ms, 85 percent of the trip** | yes — same run | only the venue moves it, so it is a fact to price, not a lever |
| the private order channel against the REST gateway | whether that 65-100 ms is the gateway or the engine behind it | **no** | one day of paired orders over each channel, same sizes, same minutes |
| the engine to the relay, and the relay to the venue | a localhost hop on 8765/8766 plus whatever the relay buffers | **no** | a stamp per order in the relay's log, or `strace -T` on one order |
| the cancel round trip | 76-78 ms, and the race a cancel loses | yes — two runs the same day | nothing; the wind-down is already built around it |
| the rate-limit budget | the 92 percent refusal rate the budget change addressed | yes — per window, from the journal | the next window's refused-to-submitted ratio |
| the host's clock and its zone | the window's boundaries, the report's key, the order of the journal | yes — `probe-venue` 2026-11-28 13:28 UTC on the host: `Timezone=Etc/UTC`, `NTPSynchronized=yes` | nothing; the assumption is now a reading |
| the host's own capacity | two vCPUs, `busy_poll` off, no `cpufreq` node at all, a `virtio_net` NIC at a **1460 MTU** — so the "performance governor" half of the AWS proposal cannot be set on this machine, and polling would spend one of two cores | yes — same run | nothing to pin; what it rules out is the lever |
| **the latency a replay is given** | **10 ms in the cell against 77-118 ms live**, so a gate's worth computed on the cell understates the penalty by an order of magnitude | yes, both sides | a cell run at the measured distribution rather than at one constant |
| **the markout horizon** | 5 quote cycles is **0.54 s** at 2026-11-25's 9.25 views a second, and shorter on a busier day — so a markout is not a fixed horizon | half: the rate was measured for that day | the rate for every day a markout is quoted, and a horizon named in seconds beside it |
| the fill set | the 60 fills a replay counts against the record's 58 maker rows | **no** | the reconciliation, still open |
| the settlement convention | the far touch, one tick past, plus 5 bps: 2.19 bps of cost on 2026-11-25 | the convention is written and single-valued | a second convention on the same days, to show the choice's size |
| the window and its zone | every conclusion is about 13:30-15:30 UTC and nothing else | yes, registered | a second window, named |
| the breadth of a ladder | the A-S median dips at 16 bps between 10 and 25, which says three values cannot separate the mechanism from the noise | yes | more values, or a paired day-level test |

Two of these deserve the emphasis the rest do not.

**The latency a replay is given is the factor that has already changed a verdict.** The leader-state gate was found on seven
days of a cell that models 10 ms, and the counterfactual that closed it ran at 75 ms — closer to the measured 77-118 ms than
the cell ever was. That is not a coincidence: a state whose life is shorter than the round trip cannot be acted on, and a cell
at a tenth of the real latency will happily show it can. So the rule is not "be careful with gates" but the narrower, checkable
one: **a conclusion whose trigger has to travel the round trip must be measured at that round trip**. A cell at a constant the
wire does not have is a conclusion about a market this project does not trade.

**The markout horizon is the factor most likely to be quoted without its unit.** Five quote cycles reads like a fixed horizon
and is not one: at 9.25 views a second it is half a second, on a busy day it is less, and on a quiet one it is more. Every
markout comparison in the retrospective therefore carries the day's rate, or it is comparing two different horizons and
calling the difference a result.


The UP configuration is **frozen**: two structural upgrades (the asymmetric refresh and the second layer) took it to a
closed median of **+9.83 bps on 5 of 7 days at 26 fills a window**, which is the value every re-derivation reads -- the
recorded **+26.18 is archived 2026-11-26 as unreachable from any flag set in the record**, the debounce's unit included --
and a seventh variant on the same seven days would be the window selection this record refuses. The cell's settlement,
priced through the far touch plus a tick with a 5 bps taker fee, reads **+11.22** on the same 5 of 7, so the frozen shape
survives the worst case (the attribution and the archival are in the studies record). The directions below are therefore **either measured and open, or built and
unmeasured**, and each is written here with the measurement already in hand that constrains it and the quotient that would
start it -- because an unconstrained idea is the thing that gets built next for no reason.

| direction | what it would do | what we already measured that binds it | the number that would buy it |
|---|---|---|---|
| **cross-book lead-lag** (BTC's micro-price leads the alt) | pull or skew the quote when the leader jumps, before the sweep arrives | our own round trip is **77 to 118 ms a placement and 76 to 78 ms a cancel** direct (two runs the same day), 414/341 through the proxy. If the lead is the 10-100 ms the literature reports (unmeasured here), it is *shorter than the reaction it would have to beat* and the signal lands after the print that mattered. The two books on disk also share no day -- BTC's 400-level archives are 2024-05-15, 2024-05-20 and 2026-01-07 while UP's are the seven days this record was measured on -- so even the offline test needs one portal download of the leader for a day the follower already has | a measured cancel round trip below the measured lead on this venue, and a replay that shows which prints the gate would have avoided. The leader's depth for one overlapping day is the price of the test. **The lead was measured on 2026-11-28 and the row closes**: over the seven days both books exist for (11-16..11-22, 13:30-15:30 UTC, `tools/study/book_lead_lag.py`) the peak cross-correlation of 100 ms mid returns sits at **0 ms** (0.013, one standard error at 72,000 samples) and at 1 s between 0 and +1 s (0.03), with 0.005-0.011 at our own +78 and +118 ms -- **there is no lead a 76-118 ms reaction could act on**, so the direction is closed as a data-measured no rather than as a data gap. **what reopens it is a state, not a lead**: `tools/study/fill_markout_by_state.py` measured the same seven days per fill and found the fills' own quality conditioned on the leader's move -- the flat bucket (-2..+2 bps of 3 s return) keeps a median markout of **+2.17 bps on 77 percent of the fills** while both moving buckets sit at **0.00** (means -3.16 and -3.72) -- so a `abs(BTC 3 s return)` **volatility state**, not its sign, is the only surviving form of this idea, and it is tested out of sample on twenty-one more days before any engine input is built for it |
| **one-sided quoting at extreme inventory** | stop opening on the heavy side once \|net\| is near the cap, keep only the closing quote | the prize is bounded by the handover it would save: **0.73 to 4.88 bps a day** in the two hours. The nearest measured cousin, `--close-side-ticks=1`, lowered the closed median from +12.40 to +11.41 on 4 of 7 -- the same family, already slightly negative. `max_abs_inventory` reaches 4-10 contracts, so a gate at 6 acts on some days and not others | a candidate whose settlement reads **above 5 bps a day** (DNA reads 0.73 to 7.84), i.e. where the residual rather than the quoting is the leak. The ceiling is the settle number itself. **Measured 2026-11-25 and it fails the registered bar**: at twenty contracts on UP a half-cap retreat takes the worst day from -215.52 to -138.01 bps and three peak inventories down by 400 to 600 contracts, and the medians with it (closed +14.87 to +9.62, net +27.14 to +4.84), so what it buys is the tail and not the average. **Asked again at ten contracts (2026-11-26)**, where the money is real: `--onesided-inventory-frac=0.5` reads 67 fills (control 50), a closed median of +3.24 on 5 of 7 (control +10.32), a worst **net** day of -127.46 against -202.88, a worst **closed** day of -95.84 against -34.12, and a residual median of 370M against 560M. The net tail improves and the residual falls a third, while the closed tail more than doubles and the fills rise by a third -- so the knob **moves the tail from the mark column to the capture column** and the bar's both-columns clause refuses it again, at every size it has been asked. **And the exit-price family is closed at ten contracts (2026-11-26)**: a **conditional** wind-down (`--wind-down-adverse-bps=15`, the skew starting only when the carried position is marked against us) selects the adverse days exactly and is still worse than its control -- closed median **-2.13 on 3 of 7** against +10.32 on 5, worst day **-123.02 against -34.12** -- because the skew sells **into** the run rather than avoiding it, and the carried mark does not predict the tail's direction (11-16 and 11-21 were both marked in our favour; the skew helped one by 13 bps and cost the other 27). What acts on the tail is a state that stops quoting **before** the run -- the toxicity switch took the worst closed day from -66.80 to **-48.67** at one contract, and at ten contracts it takes the worst **net** day from **-202.88 to -76.38** while giving up the median (+10.32 to +2.05 on 4 of 7) -- and it has never held both halves at once, which is the arm registered next |
| **amend instead of cancel and place** | one round trip instead of two, and no loss of queue priority | the queue half of the argument **does not apply here**: `queue_zero_orders` runs 20-40 against 19-37 fills a window, so nearly every quote joins an *empty* level three ticks out and is not queue-limited. The latency half is measured: an amend is **83.2 ms** p50 against cancel+place's **163.1**, applied 12 of 12 with no `sCode` and no decline. **The decision half is now measured in the replay too, and the engine amends in place** (`MatchingEngine::amend_order`): the order keeps its id and re-queues at the back of the level it moves to, so the arms price the mechanism rather than only the choice -- what the replay does not carry is the venue's round trip, which the 83.2 ms measurement beside this supplies. Amending every refresh read **49 fills and -5.92 bps closed** where the same cell's cancels read 26 and +9.83, because an amended quote always sits at the fresh price, at the back of the level that price just cleared. Restricted to a **retreat of at least two ticks** it reads **19 fills and +14.87** with `fees_bps` exactly 2.00 on all seven days; at **one tick** it reads **105 fills and +1.28** with the fee back to 4.45-12.48, which is the symmetric failure returning through the smaller deadband | a setting that clears both halves at once. The two-tick arm holds the fee at the maker rate and starves the count (11 to 34 against the 30-fill floor); the one-tick arm restores the count and pays two to six times the maker fee on the taker leg it re-admits. Until a setting does both, this is a **repricing mechanism whose value is the retreat**, not a seat. **And the peg the amend was wired into `execution_l2` for is measured (2026-11-26)**: the resting child follows the near touch at one tick both ways, and the close-out arm that runs it clears **0.5-0.7** of a ten-contract parent on both seats at `is_total_bps` **-17.68** (UP) and **+4.83** (NES) against the settle bench of 1.56 and 4.01 -- so the follow buys fee and price and pays for them in clearance, and as a close-out it is refused. The direction keeps one open number: the same follow on a schedule whose deadline forces the crossing fallback, where the amend's value would show up as fewer taker fills rather than as a better price |
| **depth in bps, not ticks** | `max(2, ceil(TARGET_BPS / tick_bps))` instead of a fixed 3 ticks, so one rule fits every tick width | **the evidence is already in hand and it is the strongest of the four**: DNA's tick is 7.3 bps, so three ticks is 22 bps out and it fills 7-20 a window; at two ticks it fills 21 and reads +10.37. A fixed tick count is a different economic distance on every instrument. `TARGET_BPS` is a hypothesis -- 12 bps is roughly six fees and half of UP's own 3-tick capture (16.21) -- and not a measured optimum | the first candidate whose `tick_bps` is **below about 2**, where three fixed ticks is worth under 6 bps before toxicity; the screen already reports that column for all 555 instruments. **Built 2026-11-25** as `--quote-distance-bps=D`: at D = 14 it picks 3 ticks on UP and 2 on DNA -- the hand-tuned distances -- and reproduces their fill counts (26 and 21) without either reaching the 30-fill floor, so the trigger this row carries is still the candidate whose `tick_bps` is below about 2 |
| **switching between the amend's two modes on a toxicity state** | use them as two modes rather than a preference: the crossing quote when the book is calm, a two-tick retreat when the sweep rate rises | the two modes are measured on the same cell -- **26 fills and +9.83 with the amend off, 19 and +14.87 with a two-tick retreat**, `fees_bps` 2.00 in both -- so the mode change trades fills for capture and does not touch the fee; `risk_pause_count` fires **513 times in two hours**, which is the state that would select the mode, though that same state has since **failed as a side gate** over fifty-nine days (the control's **+17.22** closed median against the gated arm's **+14.52**, 2026-11-28), so the switch has to be measured as a switch rather than inherited from the gate's premise | the covariance of the two on one window: the switch is worth building only if the calm intervals carry the fills and the swept ones carry the capture, measured as a sum that beats both single-mode cells. **What does not gate it is a venue fee tier**: the fee is a constant in this instrument and the account's 30-day volume is not modelled, so "quote harder to reach a lower tier" has no measurable here, and a direction whose purpose cannot be measured is not registered as one. **Built and measured 2026-11-26** (`--amend-on-toxicity`, the state being a 40 ms mid range past two ticks or the flow past 0.9): the switch lifts the per-fill capture on **all three seats** (UP's closed median +0.37, NES's net +5.16, PROS's closed median +1.39 bps) without losing more than a fifth of the fills, and narrows UP's worst day from -66.80 to -48.67 -- but it **converts no day**: UP's positive closed days fall 5 to 4, NES's stay at 5 with a worse median and worst day, and **PROS stays at 4 of 7** against the five a seat needs. So the row closes as a **per-fill mechanism and not a state selector**: what it is worth is the capture of a fill, and the seat count stays at two |
| **continuous skew at high inventory, on the machinery that is already in the strategy** | shift the quote centre with the position and with the short-window flow instead of the halt's all-or-nothing pause | only **one** of the four knobs is reachable from a run: `--inventory-shift-ticks` is a flag, while the flow guard and the two imbalance shifts are **config fields with no CLI flag**, so the direction is one wiring change away from being measurable rather than one model away. The coarse cousins are measured: the one-sided retreat at twenty contracts takes the worst day from **-215.52 to -138.01** and the closed median from **+14.87 to +9.62**, while the halt earns its place (+9.83 with it against +6.38 without) at 513 pauses in two hours -- so the state is real and the switch is crude | a skew setting whose worst day improves **without** its closed median falling below the two-tick amend arm's +14.87; the bar is the pair, not either half, and the first step is the flag. **Built and measured 2026-11-26**: `--wind-down-skew-minutes=15 --wind-down-end=HH:MM` walks the closing side one tick in at the halfway point and stops the adding side, and on the frozen cell over the same seven days it takes the median absolute residual from **50M and 20M units to zero on both seats** -- so the engine can work its own tail down inside fifteen minutes without a taker cross -- at a settled median of **+6.00 on UP against the control's +12.75** and **-10.24 on NES against +0.51**, with UP's worst day doubling (-66.80 to -151.12). The pair the bar asked for is not met, and the decomposition says what decides it: `net` is `closed` plus the mark on what is carried, this week marked the tail in our favour by about 8.9 bps on UP, and on the mark-free column the arm is **better on UP (+2.76) and worse on NES (-2.93)**. So the flag stays, the frozen configuration does not move, and the number that would buy the direction is a week whose carried position is marked against us -- which is the case the mechanism exists for and which no window on disk supplies |
| **depth-proportional sizing** | size each quote as a share of the displayed depth rather than a fixed count | the decay is measured: BLUR at thirteen ticks reads **+31.74 at one contract, +23.66 at ten, +9.32 at a hundred**, so a fixed count either leaves capacity unused or buys adverse selection. `okx_book_depth.py` reports levels 1 and 2 in contracts and `capacity_table.py` turns capital and breadth into a quote | a rule whose cell keeps the closed median positive on 5 of 7 days at the size it chooses -- and, because sizing to the book is sizing to something a spoofed level can move, the same cell under `conservative` as well as `prorata`. **Built and measured 2026-11-26** (`--max-depth-ratio=F --depth-ladder-max=N`): the bar is met on **BLUR and only on BLUR** -- a 0.15 cap with **one rung** reads a closed median of **+43.76 on 5 of 7** days and a net of +48.16 against the uncapped arm's +9.32 / -2.87, identically under `conservative`, which is **4.7 times** the capture the hundred-contract cell had. The **ladder is refuted on both seats**: four rungs at a tick each put the size behind the quote and BLUR falls to 6 fills and -2.15 while NES at ten contracts goes from +1.45 on four days to -5.87 on one. So the lever is a fine-tick one, and what it does not change is the money (0.67 to 10.63 USD a window on BLUR, one day at -129.65). **And the money was then asked (2026-11-26)**: at **ten times** the hundred-contract notional the same 0.15 single rung reads a closed median of **+17.36 on 4 of 7** against +43.76 on 5 of 7, with fees climbing to 167 bps on its best day -- both halves of the bar fail, and the decay says what the uncapped arm said: **the capture falls faster than the notional grows**. A size between the two (three or five times) is a new registration, not a re-read. **And that registration was then run (2026-11-26)**: three hundred contracts reads a closed median of **+60.91 on 4 of 7** -- **above both endpoints**, one day at **+941 bps on 48 fills** -- so the decay is **not a curve**: the medians at these sizes are carried by single days, the bar's five-day half refuses the arm, and no seat at a thousand contracts follows from a ladder of three medians. What would settle it is a dispersion column beside the median, not a fourth size. **That ruler now exists (2026-11-26)** -- `sweep_summary.py --gate`, the owner's two conditions (the leave-one-out median stays positive, the worst day is within three times the median) with the dominance printed beside them. Under it BLUR archives as follows: the **hundred-contract capped cell is the only one that passes with moderate dominance** (+43.76, leave-one-out +27.47, best day 72 per cent and 3.3x the next, worst 2.96x the median); the three-hundred point passes while **88 per cent of it is one day, 9.2x the next**; and the thousand-contract and uncapped cells **fail the tail condition** (6.82x and 13.91x their medians). The cap's second effect is the one the ladder could not see: it narrows the tail relative to the median, which is why the capped cell passes where the uncapped one cannot. No fourth size is registered |
| **a rotation radar, because small-cap liquidity is seasonal** | re-rank the tradable set on tick width in bps, turnover and depth, and move the seat when a symbol's numbers fall under the bar | the screen exists and has run: 127 of 555 clear 1.2 bps and 101 clear 2 bps, the ranking put its pools at four and eight, and what followed was decisive -- **NES is a seat, UP is the base case, and SSV, OL, CT, PROS, BLUR, DGAI, GRVT, ONE, BABY and ALLO are closed**, each for a named reason (action, fee, or size). So the radar is not a new idea, it is the screen plus a cadence | two samples of the same symbol at least two weeks apart whose verdicts differ -- that is what "seasonal" would mean here, and until a row moves between samples there is nothing to rotate |

**Two of the proposals are already answered by a measurement, and the answers are no.** The hand-over -- give `trend_l2`
the maker's halt state and let the two lines take turns -- is the non-maker table's third row, and the trend line has now
been measured: its passive entry holds `fees_bps` at exactly **2.00** and its capture does not cover the 4.00 bps a maker
round trip costs (net negative on six or seven days of seven in all three deadbands). A state signal that says *when* to
trade does not change the sign of what a trade earns. And the rotation half is already the screen: the ranking has run, and
every symbol it promoted except NES was closed for a named reason, so what remains there is a cadence rather than a model.

### The two non-maker lines: six directions, and the number that would buy each

`trend_l2` and `execution_l2` are the lines beside the maker, and neither has a measurement of its own economics yet -- the
first pays the taker fee on every entry and the second has no shortfall number at all. So they enter this record as
directions under the same rule the table above follows: a direction is written with the measurement already in hand that
constrains it and the number that would buy it, and nothing here is built until that number exists.

**What the signal line actually is, checked against its own code rather than assumed**: an EWMA cross of the midpoint --
fast and slow averages of 10 and 60 views, an entry when the gap exceeds `entry_ticks` and an exit when it falls inside
`exit_ticks` -- with a stop, a time stop and an exit band above it. It does **not** read the depth ladder: `on_l2_market_view`
is there to be handed the view, and the number it takes from it is the mid. That matters for the rows below, because it
means the deep-cancel direction is a *new signal* rather than a setting on this one, and the maker-entry direction is
**already built**: `--trend-entry=side=own[,ticks=N][,max_age=VIEWS][,cooldown=VIEWS]` prices the clip on our own side of
the touch so it rests and pays 2.00 bps, and it is off by default, so no run has ever used it.

| direction | what it would do | what we already measured that binds it | the number that would buy it |
|---|---|---|---|
| **trend: the maker entry that is already built, measured** | rest the entry inside the touch instead of crossing to it, with `max_age` to abandon an entry nobody hit and `cooldown` so a runaway market is not re-quoted at the new price | the entry rule *is* the fee: 514 fills, **all taker** at 5 bps, so a round trip costs 10 bps of fee alone, and `--post-only` on the crossing rule declines 1,814 of 1,814 quotes. `--trend-entry=side=own` changes that rule and has **never been run** | the same signal's gross on the fills a resting entry gets, clearing 2 x 2.00 bps plus the half-spread the post gives away -- against the +6.09 bps a 30 s horizon measured on BTC with the study tool, which is the number this has to beat |
| **trend: deep-cancel and trade-flow-imbalance resonance** | a **second signal**: enter on the far side's deep size withdrawing together with a spike in the short-window aggressive rate, rather than on an EWMA gap of the mid | the data exists and did not this morning -- **14 instruments x 7 days** of 400-level depth and trades on disk -- and the current signal has no depth input at all, which is why this is a new rule and not a tuning | a resonance event whose follow-through exceeds the round trip it pays by a margin that survives both fees, measured on the archived tape with no live leg |
| **trend: sharing the maker's volatility state** | hand `trend_l2` the halt state so the two lines hand over instead of quoting the same book in opposite directions | the state exists, is switchable (`--pause-ticks-per-second`), and is on in every recorded run at 9.0 with `risk_pause_count` **513** across the two hours of 11-16; the maker's own A/B says the halt earns its place, so the state is a real signal rather than an artefact | the covariance of the two lines' fills on one window: the hand-over is worth building only if the taker line's fills are positive exactly where the maker's are negative. **Constrained by the trend line's own measurement (2026-11-26)**: with `--post-only` its passive entry holds `fees_bps` at **2.00 exactly** and its capture does not cover the 4.00 bps a maker round trip costs, so the per-trade sign is negative and *when* it trades cannot change it -- the row reopens when the signal clears 4.00 bps on its own fills |
| **execution: passive pegging, followed with amend** | child orders rest post-only at the touch, follow the book with `amend_order`, and cross only when the schedule falls behind | the fee differential is **2.00 against 5 bps** a side, and the amend is **83.2 ms** against a re-crossing 163.1 | the implementation shortfall split into delay, impact and fee, with the maker share beside it -- the number that says whether the peg or the crossing should carry the order. **Built and measured 2026-11-26, and the peg half is answered**: the follow clears **0.5-0.7** of a ten-contract parent inside the last fifteen minutes on both seats, at `is_total_bps` **-17.68** (UP) and **+4.83** (NES) against the window's settle bench of 1.56 and 4.01, so what it improves is the fee and the price a fill gets, not the guarantee that the parent is done. What stays open is the shortfall of a parent that *clears* -- the crossing arms' `is_filled_bps` and `is_fees_bps` on the same window, which the sweep now parses |
| **execution: liquidity- and toxicity-aware slicing** | size and pace the slices by the far side's displayed depth and the same-side sweep rate | `okx_book_depth.py` already reports level 1 and 2 in contracts, and the archive for fourteen instruments is on disk | the slice size at which the impact of the release stays under the fee the resting slice saves |
| **execution: reused as the maker's close-out** | the Q3 wind-down -- passive for the last ten to fifteen minutes, IOC for the last one -- is a deadline-bounded execution task, so it belongs on this line rather than in the maker | the handover is priced at **0.73 to 4.88 bps a day** by `--settle-residual`, and the passive close already has a measured failure mode: one recorded window filled nothing and grew the position by 10,000 units | a close-out whose cost on the same window beats the settle number `--settle-residual` prints today; that number is the bar, and it is printed by every run. **It waited on the execution line's first defect** -- `--parent=sell:100000000:7200 --algo=twap:10` filled **5.1 times its parent** in 51 child orders -- and that defect is fixed, so the bar was asked on 15:15-15:30 over seven days: the arms that clear the parent pay the taker fee on the whole position (`is_fees_bps` **5.00**), and their `is_total_bps` is that toll plus the window's drift -- `market+cross` 11.08 (UP) and 13.33 (NES), `twap:10+cross` -26.64 on UP and **+21.65** on NES, where the sign is the drift moving through the fee. The arms that pay less -- `twap:10+post:60` at 1.00-3.42 bps and its follow at 1.00-2.62 -- **never clear the parent** (0.5-0.8 of it), while the settle bench crosses only the *residual* and pays the taker fee on a fraction of the position. **So the row closes**: no arm clears the parent at a lower fee, and the number that would reopen it is a passive or pegged arm that does clear inside fifteen minutes -- on these books a queue question rather than a price one |



The question behind a size ladder is whether the quote is *invisible* -- a rounding error that collects a fee-free
measurement -- or whether it is a participant the book has to absorb. Two dimensionless ratios answer the first half of
that, and `tools/study/okx_quote_share.py` measures them from the archive and the tape rather than estimating them:
**one order over the USD resting at the level it joins**, and **our notional over the window's traded notional**. On the
seven days this line was measured on, 13:30-15:30 UTC:

| quantity | day range | median |
|---|---:|---:|
| the market's traded notional in the window | 0.56 to 1.85 M USD | **1.02 M USD** |
| time-weighted USD resting three ticks behind the touch | 259 to 854 USD | **538 USD** |
| at the touch, for scale | 149 to 908 USD | **561 USD** |
| one order, one contract | 1.78 to 2.25 USD | **2.09 USD** |

So one contract is **0.24 to 0.84 per cent of the level it joins (median 0.35)**, and about **0.005 per cent of the flow**.
The line is not merely invisible; it is invisible by two orders of magnitude, which is what a benchmark is for and a
problem for a business.

**The ladder says the ceiling is not the book.** Everything frozen, only the size changed (the position cap scaled with it
so the cap is not the binding constraint):

| contracts per order | one order USD | order / level | fills a day, median | median net bps | **median net USD a day** | our notional / market |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 2.09 | 0.39% | 26 | +15.13 | **+0.13** | 0.005% |
| 5 | 10.4 | 1.93% | 34 | +10.67 | **+0.40** | 0.024% |
| 10 | 20.9 | 3.88% | 37 | +24.11 | **+1.11** | 0.042% |
| 20 | 41.7 | 7.75% | 48 | +28.93 | **+2.44** | 0.081% |

**The dollars scale with the size and the rate does not fall**: twenty times the order pays 19.1 times the median day, so no
absorption break appears anywhere in the tested range and the offline ceiling is *beyond* 20 contracts -- 7.75 per cent of
the level, still under the 10 to 15 per cent at which a quote starts to matter. The limit this instrument does have is its
own turnover: **at twenty contracts the median day pays 2.44 USD** on 825 USD of maker notional in two hours, because the
market only trades about a million dollars there. Scaling cannot fix that, and a volume tier is not reachable from it --
which is the same answer the capacity arithmetic gave about the fee tiers, from the other side.

**Which is why the live stage is reserved rather than built here.** A candidate with a hundred times this turnover is where
"can the book absorb us" and "does someone start picking us off" become different questions, and the escalation ladder
(1x -> 3x -> 5x -> 8x every two to three sessions) belongs to a venue, not to a tape. What it would watch is the three
things a replay cannot show: **the fill notional scaling with the size** (five times the order should bring 4.5 to 5 times
the traded notional; a two-fold answer means someone is stepping in front), **the five-second markout** holding at its
one-contract level (a fall means the flow that reaches a large quote is informed), and the **`post-only` refusal rate**
staying flat (a rise means the book is racing the quote). The end form is the same measurement as a rule:
`size = min(cap, floor(alpha x level_usd / one_order_usd))` with `alpha` set from the ratio above -- 5 per cent of today's
538 USD level is about 13 contracts -- so a thin book shrinks the quote automatically and a deep one lets it out.

**The order the numbers suggest, if one is built at all**: the bps-adaptive depth first, because its evidence is already in
hand and it is one line rather than an architecture; then the inventory gate, whose prize is bounded and known; then the
lead-lag gate, which needs the link below the lead *and* one overlapping day of the leader's depth; and the amend last,
because it is live-only and blocked by the venue rather than by the market. None of them is a reason to touch the frozen
configuration, and a candidate that fails the fill floor -- DNA did, at all three distances -- will not be rescued by any
of the four.
